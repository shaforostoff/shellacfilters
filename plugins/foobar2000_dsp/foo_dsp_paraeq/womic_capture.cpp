/* ========================================
 *  foo_dsp_paraeq - a phone running the WO Mic app as the calibration
 *  microphone
 *
 *  See womic_capture.h.
 * ======================================== */

#ifdef _WIN32

// Room in an fd_set for a whole /24 at once. Before winsock2.h.
#define FD_SETSIZE 1024

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>
#include <windows.h>

#else

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <net/if_types.h>
#include <netinet/in.h>
#include <poll.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <unistd.h>

#endif

#include <algorithm>
#include <chrono>

#include "womic_capture.h"

#ifndef _WIN32
// The few Winsock names used below.
typedef uintptr_t SOCKET;
typedef uint32_t  DWORD;
static const SOCKET INVALID_SOCKET = ~(SOCKET)0;
static int closesocket(SOCKET s) { return ::close((int)s); }
static DWORD GetTickCount()
{
    return (DWORD)std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}
#endif

namespace womic_capture {

namespace {

const uint16_t kControlPort  = 8125;
const DWORD   kFindMs        = 2000;    //!< a phone's Wi-Fi dozes: the first answer can take a second
const DWORD   kRoundMs       = 500;     //!< a round of the search takes at least this
const DWORD   kSlowMs        = 5000;    //!< an awake phone has been found by then
const DWORD   kGiveUpMs      = 30000;   //!< see find()
const DWORD   kConnectMs     = 3000;
const DWORD   kReplyMs       = 1500;
const DWORD   kBeatMs        = 500;
const DWORD   kSilentMs      = 5000;    //!< no packets for this long is a lost phone
const DWORD   kSliceMs       = 50;      //!< how often a wait looks at `cancel`
const size_t  kHeader        = 11;      //!< ahead of the Opus data
const size_t  kPacketSamples = 960;
const int     kMaxGap        = 250;     //!< packets, 5 s: what kSilentMs lets through

const uint8_t kHelloMsg = 0x65, kMediaMsg = 0x66, kStartMsg = 0x67, kBeatMsg = 0x69;
const uint8_t kHello[6] = { 4, 6, 4, 0, 0, 0 };

//! A network one of this computer's adapters is on.
struct Net {
    uint32_t ip;        //!< this computer's address, host byte order
    unsigned prefix;
};

//! What a wait found out about a socket.
enum State { kWaiting, kReady, kFailed };

#ifdef _WIN32

struct Wsa {
    bool ok;
    Wsa() { WSADATA d; ok = WSAStartup(MAKEWORD(2, 2), &d) == 0; }
    ~Wsa() { if (ok) WSACleanup(); }
};

bool setNonBlocking(SOCKET s)
{
    u_long on = 1;
    return ioctlsocket(s, FIONBIO, &on) == 0;
}

//! Whether the last call failed only because it would have had to wait.
bool wouldBlock() { return WSAGetLastError() == WSAEWOULDBLOCK; }

//! Whether the last receive failed over one datagram, now gone.
bool lostDatagram() { const int e = WSAGetLastError(); return e == WSAEMSGSIZE || e == WSAECONNRESET; }

//! How many connections to try at once: what fits an fd_set, which is enough
//! for three networks.
size_t batchSize() { return 1000; }

//! Waits up to kSliceMs for any of the sockets, at most batchSize(), to become
//! readable, or to connect.
void waitSlice(const std::vector<SOCKET> & s, bool connecting, std::vector<State> & state)
{
    state.assign(s.size(), kWaiting);
    fd_set ok, bad;
    FD_ZERO(&ok);
    FD_ZERO(&bad);
    // Straight into the array: FD_SET looks for duplicates each time.
    for (SOCKET x : s) {
        ok.fd_array[ok.fd_count++] = x;
        bad.fd_array[bad.fd_count++] = x;
    }
    timeval tv = { 0, (long)kSliceMs * 1000 };
    if (select(0, connecting ? nullptr : &ok, connecting ? &ok : nullptr, &bad, &tv) <= 0) return;
    for (size_t i = 0; i < s.size(); ++i)
        state[i] = FD_ISSET(s[i], &ok) ? kReady : FD_ISSET(s[i], &bad) ? kFailed : kWaiting;
}

std::vector<Net> networks()
{
    std::vector<Net> out;
    ULONG size = 32 * 1024;
    std::vector<uint64_t> buf;
    ULONG err = ERROR_BUFFER_OVERFLOW;
    for (int i = 0; i < 4 && err == ERROR_BUFFER_OVERFLOW; ++i) {
        buf.resize(size / 8 + 1);
        err = GetAdaptersAddresses(AF_INET, GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER,
                                   nullptr, (IP_ADAPTER_ADDRESSES *)buf.data(), &size);
    }
    if (err != NO_ERROR) return out;

    for (const IP_ADAPTER_ADDRESSES * a = (IP_ADAPTER_ADDRESSES *)buf.data(); a; a = a->Next) {
        if (a->OperStatus != IfOperStatusUp) continue;
        // Wired and Wi-Fi only, which leaves out most VPNs.
        if (a->IfType != IF_TYPE_ETHERNET_CSMACD && a->IfType != IF_TYPE_IEEE80211) continue;
        for (const IP_ADAPTER_UNICAST_ADDRESS * u = a->FirstUnicastAddress; u; u = u->Next) {
            out.push_back({ ntohl(((const sockaddr_in *)u->Address.lpSockaddr)->sin_addr.s_addr),
                            u->OnLinkPrefixLength });
        }
    }
    return out;
}

#else

struct Wsa { bool ok = true; };     // nothing to start up

bool setNonBlocking(SOCKET s)
{
    // Writing to a connection the phone has closed must not raise SIGPIPE,
    // which would end foobar2000.
    const int on = 1;
    setsockopt((int)s, SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof on);
    return fcntl((int)s, F_SETFL, O_NONBLOCK) == 0;
}

bool wouldBlock() { return errno == EWOULDBLOCK || errno == EINPROGRESS; }

bool lostDatagram() { return errno == EINTR; }

//! An application may have only 256 files open unless it has raised that, and
//! the search must leave foobar2000 enough to go on playing.
size_t batchSize()
{
    rlimit r;
    if (getrlimit(RLIMIT_NOFILE, &r) != 0) return 100;
    return (size_t)std::min<rlim_t>(std::max<rlim_t>(r.rlim_cur / 2, 16), 1000);
}

//! poll(), as an fd_set has no room for a descriptor above 1023.
void waitSlice(const std::vector<SOCKET> & s, bool connecting, std::vector<State> & state)
{
    state.assign(s.size(), kWaiting);
    std::vector<pollfd> f(s.size());
    for (size_t i = 0; i < s.size(); ++i) f[i] = { (int)s[i], (short)(connecting ? POLLOUT : POLLIN), 0 };
    if (poll(f.data(), (nfds_t)f.size(), (int)kSliceMs) <= 0) return;
    for (size_t i = 0; i < s.size(); ++i) {
        if (f[i].revents == 0) continue;
        int err = 0;
        socklen_t len = sizeof err;
        // A connection that failed reads as writable too.
        if (connecting && (getsockopt((int)s[i], SOL_SOCKET, SO_ERROR, &err, &len) != 0 || err != 0 ||
                           (f[i].revents & (POLLERR | POLLHUP | POLLNVAL))))
            state[i] = kFailed;
        else
            state[i] = kReady;
    }
}

std::vector<Net> networks()
{
    std::vector<Net> out;
    ifaddrs * list = nullptr;
    if (getifaddrs(&list) != 0) return out;
    for (const ifaddrs * a = list; a; a = a->ifa_next) {
        if (!a->ifa_addr || a->ifa_addr->sa_family != AF_INET || !a->ifa_netmask) continue;
        if (!(a->ifa_flags & IFF_UP) || !(a->ifa_flags & IFF_RUNNING)) continue;
        // Wired and Wi-Fi only, which leaves out VPNs, and the bridge a phone
        // is on when it uses this Mac's shared connection. The type is in the
        // adapter's link-level entry.
        bool lan = false;
        for (const ifaddrs * l = list; l; l = l->ifa_next)
            if (l->ifa_addr && l->ifa_addr->sa_family == AF_LINK && l->ifa_data && strcmp(l->ifa_name, a->ifa_name) == 0) {
                const u_char type = ((const if_data *)l->ifa_data)->ifi_type;
                lan = type == IFT_ETHER || type == IFT_BRIDGE;
            }
        if (!lan) continue;
        const uint32_t mask = ntohl(((const sockaddr_in *)a->ifa_netmask)->sin_addr.s_addr);
        out.push_back({ ntohl(((const sockaddr_in *)a->ifa_addr)->sin_addr.s_addr),
                        (unsigned)__builtin_popcount(mask) });
    }
    freeifaddrs(list);
    return out;
}

#endif

sockaddr_in target(uint32_t ip)
{
    sockaddr_in a = {};
    a.sin_family = AF_INET;
    a.sin_port = htons(kControlPort);
    a.sin_addr.s_addr = ip;
    return a;
}

//! A non-blocking socket with its connect under way, or INVALID_SOCKET.
SOCKET beginConnect(uint32_t ip)
{
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET) return s;
    setNonBlocking(s);
    const sockaddr_in a = target(ip);
    if (connect(s, (const sockaddr *)&a, sizeof a) != 0 && !wouldBlock()) {
        closesocket(s);
        return INVALID_SOCKET;
    }
    return s;
}

//! Waits for one socket to become readable, or to connect.
bool waitFor(SOCKET s, bool connecting, DWORD ms, const std::atomic<bool> & cancel)
{
    const std::vector<SOCKET> one(1, s);
    std::vector<State> state;
    const DWORD t0 = GetTickCount();
    do {
        if (cancel) return false;
        waitSlice(one, connecting, state);
        if (state[0] != kWaiting) return state[0] == kReady;
    } while (GetTickCount() - t0 < ms);
    return false;
}

bool sendMsg(SOCKET s, uint8_t type, const uint8_t * payload, uint8_t size)
{
    char b[32] = { (char)type, 0, 0, 0, (char)size };
    for (uint8_t i = 0; i < size; ++i) b[5 + i] = (char)payload[i];
    // A few bytes on a connection with nothing queued: they go in one piece.
    return send(s, b, 5 + size, 0) == 5 + size;
}

bool recvAll(SOCKET s, uint8_t * p, int n, DWORD t0, const std::atomic<bool> & cancel)
{
    while (n > 0) {
        const DWORD spent = GetTickCount() - t0;
        if (spent >= kReplyMs || !waitFor(s, false, kReplyMs - spent, cancel)) return false;
        const int got = (int)recv(s, (char *)p, n, 0);
        if (got <= 0) return false;
        p += got;
        n -= got;
    }
    return true;
}

//! Sends a message and checks that the phone accepts it.
bool ask(SOCKET s, uint8_t type, const uint8_t * payload, uint8_t size, const std::atomic<bool> & cancel)
{
    if (!sendMsg(s, type, payload, size)) return false;
    const DWORD t0 = GetTickCount();
    uint8_t h[5], body[64];
    if (!recvAll(s, h, 5, t0, cancel) || h[0] != type) return false;
    const uint32_t len = (uint32_t)h[1] << 24 | (uint32_t)h[2] << 16 | (uint32_t)h[3] << 8 | h[4];
    return len >= 1 && len <= sizeof body && recvAll(s, body, (int)len, t0, cancel) && body[0] == 0;
}

//! 10/8, 172.16/12 and 192.168/16: only a private network is ever scanned.
bool isPrivate(uint32_t hostOrder)
{
    return (hostOrder >> 24) == 10 || (hostOrder >> 20) == 0xAC1 || (hostOrder >> 16) == 0xC0A8;
}

//! Every address to ask, in network byte order.
std::vector<uint32_t> candidates()
{
    std::vector<uint32_t> out, own;
    for (const Net & n : networks()) {
        const unsigned prefix = std::max<unsigned>(n.prefix, 24);
        if (!isPrivate(n.ip) || prefix > 30) continue;
        own.push_back(htonl(n.ip));
        const uint32_t hosts = (1u << (32 - prefix)) - 1;
        for (uint32_t h = 1; h < hosts; ++h) out.push_back(htonl((n.ip & ~hosts) | h));
    }
    std::sort(out.begin(), out.end());
    out.erase(std::unique(out.begin(), out.end()), out.end());
    out.erase(std::remove_if(out.begin(), out.end(), [&](uint32_t ip) {
        return std::find(own.begin(), own.end(), ip) != own.end(); }), out.end());
    return out;
}

std::string dotted(uint32_t ip)
{
    const uint8_t * b = (const uint8_t *)&ip;
    return std::to_string(b[0]) + "." + std::to_string(b[1]) + "." + std::to_string(b[2]) + "." + std::to_string(b[3]);
}

bool parse(const std::string & text, uint32_t & ip)
{
    in_addr a;
    // Strict: four decimal numbers, unlike inet_addr().
    if (inet_pton(AF_INET, text.c_str(), &a) != 1) return false;
    ip = a.s_addr;
    return true;
}

} // anonymous namespace

bool isAddress(const std::string & text)
{
    uint32_t ip;
    return parse(text, ip);
}

std::vector<std::string> find(const std::string & extra, const std::atomic<bool> & cancel)
{
    std::vector<std::string> found;
    Wsa wsa;
    if (!wsa.ok) return found;

    std::vector<uint32_t> ips = candidates();
    uint32_t typed;
    if (parse(extra, typed)) {
        ips.erase(std::remove(ips.begin(), ips.end(), typed), ips.end());
        ips.insert(ips.begin(), typed);
    }

    const size_t batch = batchSize();
    // A phone not spoken to for a while can sleep through several rounds. And
    // macOS, having asked for an address for 5 s in vain, refuses it at once
    // for the next 20 and only then asks again; kGiveUpMs takes that in.
    const DWORD start = GetTickCount();
    while (found.empty() && !cancel && GetTickCount() - start < kGiveUpMs) {
        const DWORD began = GetTickCount();
        for (size_t at = 0; at < ips.size() && !cancel; at += batch) {
            struct Try { uint32_t ip; SOCKET s; };
            std::vector<Try> pending, open;
            for (size_t i = at; i < std::min(ips.size(), at + batch); ++i) {
                const Try t = { ips[i], beginConnect(ips[i]) };
                if (t.s != INVALID_SOCKET) pending.push_back(t);
            }
            const DWORD t0 = GetTickCount();
            std::vector<SOCKET> sockets;
            std::vector<State> state;
            while (!pending.empty() && !cancel && GetTickCount() - t0 < kFindMs) {
                sockets.clear();
                for (const Try & t : pending) sockets.push_back(t.s);
                waitSlice(sockets, true, state);
                std::vector<Try> rest;
                for (size_t i = 0; i < pending.size(); ++i) {
                    if (state[i] == kReady) open.push_back(pending[i]);
                    else if (state[i] == kFailed) closesocket(pending[i].s);
                    else rest.push_back(pending[i]);
                }
                pending.swap(rest);
            }
            for (const Try & t : pending) closesocket(t.s);
            // Other things use this port too: only what answers the hello counts.
            for (const Try & t : open) {
                if (ask(t.s, kHelloMsg, kHello, sizeof kHello, cancel)) found.push_back(dotted(t.ip));
                closesocket(t.s);
            }
        }
        // With everybody refused at once a round takes no time.
        while (found.empty() && !cancel && GetTickCount() - began < kRoundMs)
            std::this_thread::sleep_for(std::chrono::milliseconds(kSliceMs));
    }
    return found;
}

void Search::start(const std::string & address)
{
    stop();
    m_cancel = false;
    m_done = false;
    m_running = true;
    m_slow = false;
    m_started = std::chrono::steady_clock::now();
    m_thread = std::thread([this, address] {
        try { m_found = find(address, m_cancel); } catch (...) { m_found.clear(); }
        m_done = true;
    });
}

void Search::stop()
{
    m_cancel = true;
    if (m_thread.joinable()) m_thread.join();
    m_running = false;
}

bool Search::takeSlow()
{
    if (!m_running || m_done || m_slow) return false;
    m_slow = std::chrono::steady_clock::now() - m_started >= std::chrono::milliseconds(kSlowMs);
    return m_slow;
}

bool Search::take(std::vector<std::string> & found)
{
    if (!m_running || !m_done) return false;
    stop();
    found.swap(m_found);
    return true;
}

bool Capture::open(const std::string & address, Decode decode, const std::atomic<bool> & cancel,
                   std::wstring & error)
{
    close();
#ifdef _WIN32
    WSADATA d;
    m_wsa = WSAStartup(MAKEWORD(2, 2), &d) == 0;
#else
    m_wsa = true;
#endif
    if (!m_wsa || !parse(address, m_phone)) { error = L"The phone's address is not valid."; close(); return false; }
    m_decode = std::move(decode);

    // Any free port will do, as the phone is told which. Before the start
    // message, so that the first packet finds it.
    m_media = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    sockaddr_in local = {};
    local.sin_family = AF_INET;
    socklen_t len = sizeof local;
    if (m_media == INVALID_SOCKET || bind(m_media, (const sockaddr *)&local, sizeof local) != 0 ||
        getsockname(m_media, (sockaddr *)&local, &len) != 0 || !setNonBlocking(m_media)) {
        error = L"Could not open a network port for the phone's audio.";
        close();
        return false;
    }
    const int room = 256 * 1024;
    setsockopt(m_media, SOL_SOCKET, SO_RCVBUF, (const char *)&room, sizeof room);

    m_control = beginConnect(m_phone);
    if (m_control == INVALID_SOCKET || !waitFor(m_control, true, kConnectMs, cancel)) {
        error = L"The phone does not answer. Is the WO Mic app started on it, over Wi-Fi? "
                L"If its address has changed, press Find phone."
#ifdef __APPLE__
                L" On macOS 15 or later foobar2000 must also be allowed in System Settings, "
                L"Privacy & Security, Local Network."
#endif
                ;
        close();
        return false;
    }
    const uint16_t port = ntohs(local.sin_port);
    const uint8_t media[6] = { 2, 2, 0, 0, (uint8_t)(port >> 8), (uint8_t)port };
    if (!ask(m_control, kHelloMsg, kHello, sizeof kHello, cancel) ||
        !ask(m_control, kMediaMsg, media, sizeof media, cancel) ||
        !ask(m_control, kStartMsg, nullptr, 0, cancel)) {
        error = L"The phone refused the connection. Is WO Mic Client connected to it?";
        close();
        return false;
    }
    m_any = false;
    m_lastPacket = m_lastBeat = GetTickCount();
    m_open = true;
    return true;
}

void Capture::close()
{
    if (m_control != INVALID_SOCKET) closesocket(m_control);
    if (m_media != INVALID_SOCKET) closesocket(m_media);
    m_control = m_media = INVALID_SOCKET;
#ifdef _WIN32
    if (m_wsa) WSACleanup();
#endif
    m_wsa = m_open = false;
    m_decode = nullptr;
}

bool Capture::read(std::vector<float> & out, std::wstring & error)
{
    if (!m_open) return false;
    const DWORD now = GetTickCount();

    // Whatever the phone says is dropped; 0 is it hanging up.
    char junk[64];
    const int ctl = (int)recv(m_control, junk, sizeof junk, 0);
    bool gone = ctl == 0 || (ctl < 0 && !wouldBlock());
    if (!gone && now - m_lastBeat >= kBeatMs) {
        m_lastBeat = now;
        gone = !sendMsg(m_control, kBeatMsg, nullptr, 0);
    }
    if (gone) { error = L"The phone closed the connection."; return false; }

    uint8_t p[2048];
    for (;;) {
        sockaddr_in from = {};
        socklen_t len = sizeof from;
        const int n = (int)recvfrom(m_media, (char *)p, sizeof p, 0, (sockaddr *)&from, &len);
        if (n < 0) {
            if (wouldBlock()) break;
            if (lostDatagram()) continue;
            error = L"The network connection to the phone failed.";
            return false;
        }
        if (from.sin_addr.s_addr != m_phone || (size_t)n <= kHeader || p[0] != 4) continue;

        const uint16_t seq = (uint16_t)(p[4] << 8 | p[5]);
        if (m_any) {
            const int gap = (int16_t)(uint16_t)(seq - m_next);
            // Behind is a late or repeated packet, whose place has been filled.
            if (gap < 0 && gap > -kMaxGap) continue;
            if (gap > 0 && gap <= kMaxGap) out.resize(out.size() + (size_t)gap * kPacketSamples, 0.0f);
        }
        m_any = true;
        m_next = (uint16_t)(seq + 1);
        m_lastPacket = now;

        m_pcm.clear();
        if (!m_decode((const uint8_t *)p + kHeader, (size_t)n - kHeader, m_pcm)) m_pcm.assign(kPacketSamples, 0.0f);
        out.insert(out.end(), m_pcm.begin(), m_pcm.end());
    }

    if (now - m_lastPacket >= kSilentMs) {
        error = m_any ? L"The phone stopped sending audio."
                      : L"The phone is connected but its audio does not arrive. Allow foobar2000 through "
#ifdef _WIN32
                        L"Windows Firewall on this network, then press Start again.";
#else
                        L"the firewall in System Settings, Network, then press Start again.";
#endif
        return false;
    }
    return true;
}

} // namespace womic_capture
