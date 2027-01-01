/* ========================================
 *  foo_dsp_paraeq - a phone running the WO Mic app as the calibration
 *  microphone, over the local network and without WO Mic Client
 *
 *  The protocol is not published; this follows what the PC client was seen to
 *  do (github.com/thiagoneubern/mic, docs/womic-protocol.md).
 *
 *    Control, TCP to the phone's port 8125. Every message either way is
 *    [type u8][payload length u32 BE][payload], and the phone answers with the
 *    type it was sent, the first byte of its payload 0:
 *      0x65  hello        04 06 04 00 00 00
 *      0x66  media setup  02 02 [our UDP port u32 BE]
 *      0x67  start        -
 *      0x69  heartbeat    -   every 500 ms, not answered
 *    Closing the connection stops the phone.
 *
 *    Audio, UDP from the phone, one 20 ms Opus packet (48 kHz mono) each:
 *      [04][00][length u16 BE][sequence u16 BE][phone clock ms u32 BE][05][Opus]
 *
 *  The app does not announce itself, so find() asks every address of the
 *  local network.
 *
 *  The Opus decoder is handed in, which keeps this free of foobar2000. Plain
 *  Winsock, nothing newer than Windows 7 used, or BSD sockets on macOS.
 * ======================================== */

#ifndef FOO_DSP_PARAEQ_WOMIC_CAPTURE_H
#define FOO_DSP_PARAEQ_WOMIC_CAPTURE_H

#include <stddef.h>
#include <stdint.h>

#include <atomic>
#include <chrono>
#include <functional>
#include <string>
#include <thread>
#include <vector>

namespace womic_capture {

//! Looks for phones with the WO Mic app's server running: every address of
//! the private networks this computer is on (the /24 around its own address
//! where the network is larger), and `extra`, a dotted address, if not empty.
//! Takes about two seconds, more where the process may open few files, and
//! keeps asking for half a minute before it returns nobody; gives up early when
//! `cancel` is set. Returns dotted addresses. The phone's microphone is not
//! started.
std::vector<std::string> find(const std::string & extra, const std::atomic<bool> & cancel);

//! Whether `text` is a dotted IPv4 address.
bool isAddress(const std::string & text);

//! find() on a thread of its own, for a window that polls for the outcome.
class Search {
public:
    Search() {}
    ~Search() { stop(); }
    Search(const Search &) = delete;
    void operator=(const Search &) = delete;

    void start(const std::string & address);
    //! Gives up a search under way.
    void stop();
    //! True once for each search that has gone on for a few seconds: time to
    //! offer something else while it continues.
    bool takeSlow();
    //! True once for each search, when it is over.
    bool take(std::vector<std::string> & found);

private:
    std::thread              m_thread;
    std::atomic<bool>        m_cancel{false};
    std::atomic<bool>        m_done{false};
    // The window's side only.
    bool                     m_running = false;
    bool                     m_slow = false;        //!< takeSlow() has said so
    std::chrono::steady_clock::time_point m_started;
    std::vector<std::string> m_found;
};

class Capture {
public:
    //! Decodes one Opus packet to mono at rate(), appended to the vector.
    //! False if the packet was no good.
    typedef std::function<bool(const uint8_t *, size_t, std::vector<float> &)> Decode;

    Capture() {}
    ~Capture() { close(); }
    Capture(const Capture &) = delete;
    void operator=(const Capture &) = delete;

    //! Connects to the phone and starts its microphone. Blocks for a few
    //! seconds at worst, less when `cancel` is set. On failure, `error` says why.
    bool open(const std::string & address, Decode decode, const std::atomic<bool> & cancel,
              std::wstring & error);
    void close();
    bool isOpen() const { return m_open; }

    double   rate() const { return 48000.0; }
    unsigned channels() const { return 1; }

    //! Everything received since the last call, appended to `out`, with silence
    //! where packets were lost so that the timing holds. Also keeps the phone
    //! connected: call it several times a second. False, with the reason in
    //! `error`, when the phone is gone.
    bool read(std::vector<float> & out, std::wstring & error);

private:
    uintptr_t m_control = ~(uintptr_t)0;    //!< SOCKETs, or descriptors
    uintptr_t m_media   = ~(uintptr_t)0;
    uint32_t  m_phone   = 0;                //!< network byte order
    Decode    m_decode;
    std::vector<float> m_pcm;
    bool      m_wsa = false;
    bool      m_open = false;
    bool      m_any = false;                //!< a packet has come
    uint16_t  m_next = 0;                   //!< the sequence number due
    uint32_t  m_lastPacket = 0;             //!< ms, wrapping
    uint32_t  m_lastBeat = 0;
};

} // namespace womic_capture

#endif // FOO_DSP_PARAEQ_WOMIC_CAPTURE_H
