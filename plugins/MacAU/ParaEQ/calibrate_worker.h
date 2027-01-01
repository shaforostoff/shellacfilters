/* ========================================
 *  foo_dsp_paraeq - what the two calibration windows share: the microphone,
 *  and the thread that measures with it
 *
 *  calibrate_dialog.cpp on Windows and calibrate_window_mac.mm on macOS are
 *  the only ones to include this, one to a build. All text is UTF-8.
 *  calibrate_host.h is what differs between foobar2000 and the Audio Unit,
 *  which compiles a mirror of this file.
 * ======================================== */

#ifndef FOO_DSP_PARAEQ_CALIBRATE_WORKER_H
#define FOO_DSP_PARAEQ_CALIBRATE_WORKER_H

#include "calibrate_host.h"

#include "paraeq_calibrate.h"
#include "womic_capture.h"
#include "womic_decoder.h"
#ifdef _WIN32
#include "wasapi_capture.h"
#else
#include "coreaudio_capture.h"
#endif

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace paraeq_calib {

static const std::string kPhoneId = "womic:";

inline bool is_phone(const std::string & id) { return id.compare(0, kPhoneId.size(), kPhoneId) == 0; }

inline std::string phone_address(const std::string & id) { return id.substr(kPhoneId.size()); }

#ifdef _WIN32

inline std::string  utf8(const std::wstring & s) { return pfc::stringcvt::string_utf8_from_wide(s.c_str()).get_ptr(); }
inline std::wstring wide(const std::string & s)  { return pfc::stringcvt::string_wide_from_utf8(s.c_str()).get_ptr(); }

struct Device {
    std::string id;
    std::string name;
};

inline void listDevices(std::vector<Device> & out, std::string & defaultId)
{
    std::vector<wasapi_capture::Device> devices;
    std::wstring def;
    wasapi_capture::listDevices(devices, def);
    out.clear();
    for (const wasapi_capture::Device & d : devices) out.push_back({ utf8(d.id), utf8(d.name) });
    defaultId = utf8(def);
}

#else

using coreaudio_capture::Device;
using coreaudio_capture::listDevices;

#endif

//! The chosen microphone: a device of this computer, or a phone.
class Mic {
public:
    bool open(const std::string & id, const std::atomic<bool> & cancel, std::string & error)
    {
        close();
        if (is_phone(id)) {
            womic_capture::Capture::Decode decode = womic_decoder(error);
            return decode && m_phone.open(phone_address(id), std::move(decode), cancel, error);
        }
#ifdef _WIN32
        std::wstring why;
        if (m_device.open(wide(id), why)) return true;
        error = utf8(why);
        return false;
#else
        return m_device.open(id, error);
#endif
    }
    void close() { m_device.close(); m_phone.close(); }
    bool isOpen() const { return m_device.isOpen() || m_phone.isOpen(); }
    double rate() const { return m_phone.isOpen() ? m_phone.rate() : m_device.rate(); }
    unsigned channels() const { return m_phone.isOpen() ? m_phone.channels() : m_device.channels(); }
    bool read(std::vector<float> & out, std::string & error)
    {
        if (m_phone.isOpen()) return m_phone.read(out, error);
        if (m_device.read(out)) return true;
        error = "The microphone stopped delivering audio (unplugged or disabled?).";
        return false;
    }

private:
#ifdef _WIN32
    wasapi_capture::Capture    m_device;
#else
    coreaudio_capture::Capture m_device;
#endif
    womic_capture::Capture     m_phone;
};

//! The delay is taken to be at least the host's output buffer less this, which
//! leaves room for a buffer that is not quite full and loses at most a block
//! or two after a seek, while it refills.
const double kSeekMarginSec = 1.0;

class Worker {
public:
    struct Snapshot {
        Result      result;
        double      historySec = 0.0;
        unsigned    outRate = 0;
        bool        capturing = false;
        double      micRate = 0.0;
        unsigned    micChannels = 0;
        std::string error;
        unsigned    serial = 0;     //!< bumps when the result changes
    };

    //! `bufferSec` is the host's output buffer, 0 if not known, which sets how much output
    //! is kept to search.
    explicit Worker(double bufferSec)
        : m_historySec(historyFor(bufferSec)),
          m_minLagSec(bufferSec - kSeekMarginSec)
    {
        tap::open();
        m_thread = std::thread([this] { run(); });
    }

    ~Worker()
    {
        {
            std::lock_guard<std::mutex> lock(m_lock);
            m_quit = true;
            m_cancel = true;
        }
        m_wake.notify_all();
        m_thread.join();
        tap::close();
    }

    void start(const std::string & id)
    {
        std::lock_guard<std::mutex> lock(m_lock);
        m_deviceId = id;
        m_want = true;
        m_cancel = false;
        ++m_request;
        m_snap.error.clear();
        m_wake.notify_all();
    }

    void stop()
    {
        std::lock_guard<std::mutex> lock(m_lock);
        m_want = false;
        m_cancel = true;
        ++m_request;
        m_wake.notify_all();
    }

    //! Takes effect on what has been measured already, running or stopped.
    void setIgnoreNoise(bool on)
    {
        std::lock_guard<std::mutex> lock(m_lock);
        m_ignoreNoise = on;
    }

    //! An error from the UI side - a refused permission - shown as the
    //! worker's own would be.
    void fail(const std::string & error)
    {
        std::lock_guard<std::mutex> lock(m_lock);
        m_snap.error = error;
    }

    void snapshot(Snapshot & out)
    {
        std::lock_guard<std::mutex> lock(m_lock);
        out = m_snap;
    }

private:
    void run()
    {
#ifdef _WIN32
        const HRESULT co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);   // for WASAPI
#endif
        // Created here rather than as a member: it holds several megabytes of
        // transform buffers, and only this thread touches it.
        std::unique_ptr<Analyzer> an(new Analyzer(m_historySec));
        an->setMinLag(m_minLagSec);
        Mic cap;
        std::vector<tap::Segment> segs;
        std::vector<float> mic;
        unsigned seen = 0;
        unsigned outRate = 0;

        for (;;) {
            bool want, ignoreNoise;
            unsigned request;
            std::string id;
            {
                std::unique_lock<std::mutex> lock(m_lock);
                m_wake.wait_for(lock, std::chrono::milliseconds(20),
                                [this, seen] { return m_quit || m_request != seen; });
                if (m_quit) break;
                want = m_want;
                ignoreNoise = m_ignoreNoise;
                request = m_request;
                id = m_deviceId;
            }

            std::string error;
            bool changed = false;
            if (ignoreNoise != an->separate()) {
                an->setSeparate(ignoreNoise);
                changed = true;
            }
            if (request != seen) {
                seen = request;
                cap.close();
                if (want) {
                    an->resetMeasurement();
                    changed = true;
                    if (!cap.open(id, m_cancel, error)) cap.close();
                }
            }

            segs.clear();
            tap::drain(segs);
            for (size_t i = 0; i < segs.size(); ++i) {
                an->feedOutput(segs[i].samples.data(), segs[i].samples.size(), segs[i].rate);
                outRate = segs[i].rate;
            }

            if (cap.isOpen()) {
                mic.clear();
                if (!cap.read(mic, error)) {
                    cap.close();
                } else if (!mic.empty() && an->feedMic(mic.data(), mic.size(), cap.rate())) {
                    changed = true;
                }
            }

            std::lock_guard<std::mutex> lock(m_lock);
            if (changed) {
                m_snap.result = an->result();
                ++m_snap.serial;
            }
            m_snap.historySec  = an->historySec();
            m_snap.outRate     = outRate;
            m_snap.capturing   = cap.isOpen();
            m_snap.micRate     = cap.rate();
            m_snap.micChannels = cap.channels();
            // A start or stop since is newer than what went wrong before it.
            if (!error.empty() && m_request == seen) { m_snap.error = error; m_want = false; }
        }

        cap.close();
        an.reset();
#ifdef _WIN32
        if (SUCCEEDED(co)) CoUninitialize();
#endif
    }

    const double            m_historySec;
    const double            m_minLagSec;
    std::thread             m_thread;
    std::mutex              m_lock;
    std::condition_variable m_wake;
    std::atomic<bool> m_cancel{false};      //!< cuts short a phone being connected
    bool        m_quit = false;
    bool        m_want = false;
    bool        m_ignoreNoise = false;
    unsigned    m_request = 0;
    std::string m_deviceId;
    Snapshot    m_snap;
};

} // namespace paraeq_calib

#endif // FOO_DSP_PARAEQ_CALIBRATE_WORKER_H
