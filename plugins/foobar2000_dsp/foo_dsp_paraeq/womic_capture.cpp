/* ========================================
 *  foo_dsp_paraeq - a phone running the WO Mic app as the calibration
 *  microphone
 *
 *  See womic_capture.h.
 * ======================================== */

// Room in an fd_set for a whole /24 at once. Before winsock2.h.
#define FD_SETSIZE 1024

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>
#include <windows.h>

#include <algorithm>

#include "womic_capture.h"

namespace womic_capture {

namespace {

const u_short kControlPort   = 8125;
const DWORD   kFindMs        = 2000;    //!< a phone's Wi-Fi dozes: the first answer can take a second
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

struct Wsa {
    bool ok;
    Wsa() { WSADATA d; ok = WSAStartup(MAKEWORD(2, 2), &d) == 0; }
    ~Wsa() { if (ok) WSACleanup(); }
};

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
    u_long on = 1;
    ioctlsocket(s, FIONBIO, &on);
    const sockaddr_in a = target(ip);
    if (connect(s, (const sockaddr *)&a, sizeof a) != 0 && WSAGetLastError() != WSAEWOULDBLOCK) {
        closesocket(s);
        return INVALID_SOCKET;
    }
    return s;
}

//! Waits for one socket to become readable, or writable.
bool waitFor(SOCKET s, bool write, DWORD ms, const std::atomic<bool> & cancel)
{
    const DWORD t0 = GetTickCount();
    do {
        if (cancel) return false;
        fd_set f, bad;
        FD_ZERO(&f);
        FD_SET(s, &f);
        FD_ZERO(&bad);
        FD_SET(s, &bad);
        timeval tv = { 0, (long)kSliceMs * 1000 };
        if (select(0, write ? nullptr : &f, write ? &f : nullptr, &bad, &tv) > 0)
            return FD_ISSET(s, &f) != 0;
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
        const int got = recv(s, (char *)p, n, 0);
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
            const uint32_t ip = ntohl(((const sockaddr_in *)u->Address.lpSockaddr)->sin_addr.s_addr);
            const unsigned prefix = std::max<unsigned>(u->OnLinkPrefixLength, 24);
            if (!isPrivate(ip) || prefix > 30) continue;
            own.push_back(htonl(ip));
            const uint32_t hosts = (1u << (32 - prefix)) - 1;
            for (uint32_t h = 1; h < hosts; ++h) out.push_back(htonl((ip & ~hosts) | h));
        }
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
    if (InetPtonA(AF_INET, text.c_str(), &a) != 1) return false;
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

    // In batches that fit an fd_set; one is enough for three networks.
    const size_t kBatch = 1000;
    for (size_t at = 0; at < ips.size() && !cancel; at += kBatch) {
        struct Try { uint32_t ip; SOCKET s; };
        std::vector<Try> pending, open;
        for (size_t i = at; i < std::min(ips.size(), at + kBatch); ++i) {
            const Try t = { ips[i], beginConnect(ips[i]) };
            if (t.s != INVALID_SOCKET) pending.push_back(t);
        }
        const DWORD t0 = GetTickCount();
        while (!pending.empty() && !cancel && GetTickCount() - t0 < kFindMs) {
            fd_set ok, bad;
            FD_ZERO(&ok);
            FD_ZERO(&bad);
            // Straight into the array: FD_SET looks for duplicates each time.
            for (const Try & t : pending) {
                ok.fd_array[ok.fd_count++] = t.s;
                bad.fd_array[bad.fd_count++] = t.s;
            }
            timeval tv = { 0, (long)kSliceMs * 1000 };
            if (select(0, nullptr, &ok, &bad, &tv) <= 0) continue;
            std::vector<Try> rest;
            for (const Try & t : pending) {
                if (FD_ISSET(t.s, &ok)) open.push_back(t);
                else if (FD_ISSET(t.s, &bad)) closesocket(t.s);
                else rest.push_back(t);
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
    return found;
}

bool Capture::open(const std::string & address, Decode decode, const std::atomic<bool> & cancel,
                   std::wstring & error)
{
    close();
    WSADATA d;
    m_wsa = WSAStartup(MAKEWORD(2, 2), &d) == 0;
    if (!m_wsa || !parse(address, m_phone)) { error = L"The phone's address is not valid."; close(); return false; }
    m_decode = std::move(decode);

    // Any free port will do, as the phone is told which. Before the start
    // message, so that the first packet finds it.
    m_media = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    sockaddr_in local = {};
    local.sin_family = AF_INET;
    int len = sizeof local;
    u_long on = 1;
    if (m_media == INVALID_SOCKET || bind(m_media, (const sockaddr *)&local, sizeof local) != 0 ||
        getsockname(m_media, (sockaddr *)&local, &len) != 0 || ioctlsocket(m_media, FIONBIO, &on) != 0) {
        error = L"Could not open a network port for the phone's audio.";
        close();
        return false;
    }
    const int room = 256 * 1024;
    setsockopt(m_media, SOL_SOCKET, SO_RCVBUF, (const char *)&room, sizeof room);

    m_control = beginConnect(m_phone);
    if (m_control == INVALID_SOCKET || !waitFor(m_control, true, kConnectMs, cancel)) {
        error = L"The phone does not answer. Is the WO Mic app started on it, over Wi-Fi? "
                L"If its address has changed, press Find phone.";
        close();
        return false;
    }
    const u_short port = ntohs(local.sin_port);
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
    if (m_wsa) WSACleanup();
    m_wsa = m_open = false;
    m_decode = nullptr;
}

bool Capture::read(std::vector<float> & out, std::wstring & error)
{
    if (!m_open) return false;
    const DWORD now = GetTickCount();

    // Whatever the phone says is dropped; 0 is it hanging up.
    char junk[64];
    const int ctl = recv(m_control, junk, sizeof junk, 0);
    bool gone = ctl == 0 || (ctl < 0 && WSAGetLastError() != WSAEWOULDBLOCK);
    if (!gone && now - m_lastBeat >= kBeatMs) {
        m_lastBeat = now;
        gone = !sendMsg(m_control, kBeatMsg, nullptr, 0);
    }
    if (gone) { error = L"The phone closed the connection."; return false; }

    uint8_t p[2048];
    for (;;) {
        sockaddr_in from = {};
        int len = sizeof from;
        const int n = recvfrom(m_media, (char *)p, sizeof p, 0, (sockaddr *)&from, &len);
        if (n < 0) {
            const int e = WSAGetLastError();
            if (e == WSAEWOULDBLOCK) break;
            if (e == WSAEMSGSIZE || e == WSAECONNRESET) continue;   // about one datagram, now gone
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
                        L"Windows Firewall on this network, then press Start again.";
        return false;
    }
    return true;
}

} // namespace womic_capture
