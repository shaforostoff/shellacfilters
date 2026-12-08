/* ========================================
 *  foo_dsp_retune - the Retune output
 *
 *  See retune_output.h. The output is foobar2000's own output_impl, which
 *  does the format changes and the end-of-stream bookkeeping; underneath it
 *
 *      write()            appends to the queue: music not yet resampled, up
 *                         to foobar2000's buffer length of it
 *      on_update()        pumps: while the real device wants audio, takes
 *                         from the queue, resamples, hands it on
 *
 *  The pump makes only as much as the device asks for, a little at a time,
 *  so what has been resampled and not yet heard is never more than the
 *  device's own short buffer. Near a standstill a few input frames make a
 *  great deal of output, so it feeds the resampler in proportion to the
 *  speed rather than in fixed blocks.
 *
 *  The stop and start follow the same state machine as the DSP's
 *  (dsp_retune.cpp), on the same commands from retune_transport.
 * ======================================== */

#include "stdafx.h"

#include "retune_output.h"
#include "retune_core.h"
#include "retune_preset.h"
#include "retune_transport.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <functional>
#include <mutex>
#include <vector>

using retune::Params;

typedef retune::ResamplerT<audio_sample> Resampler;

namespace retune_output {

namespace {

std::atomic<int> g_open(0);

// The setting as the chain holds it: written on the main thread whenever the
// chain changes, read by the output on the playback thread.
std::mutex g_paramsLock;
Params     g_params = Params::defaults();

Params currentParams() {
    std::lock_guard<std::mutex> lock(g_paramsLock);
    return g_params;
}

void setParams(const Params & p) {
    std::lock_guard<std::mutex> lock(g_paramsLock);
    g_params = p;
}

// {42DBC1C2-BBB9-49DA-9BF9-9EBBA164426B}
const GUID kOutputGuid =
    { 0x42dbc1c2, 0xbbb9, 0x49da, { 0x9b, 0xf9, 0x9e, 0xbb, 0xa1, 0x64, 0x42, 0x6b } };

// Mixed into every device's id, so none can be another output's own.
// {52AB6320-A4C5-4331-A89C-98942E721233}
const GUID kDeviceSalt =
    { 0x52ab6320, 0xa4c5, 0x4331, { 0xa8, 0x9c, 0x98, 0x94, 0x2e, 0x72, 0x12, 0x33 } };

//! The id of the Retune device in front of `device` of output `output`: a
//! hash of the two, so it stays the same from one run to the next.
GUID wrappedId(const GUID & output, const GUID & device) {
    unsigned char b[48];
    memcpy(b, &kDeviceSalt, 16);
    memcpy(b + 16, &output, 16);
    memcpy(b + 32, &device, 16);
    uint64_t h1 = 14695981039346656037ull, h2 = 0x84222325cbf29ce4ull;
    for (size_t i = 0; i < sizeof(b); ++i) {
        h1 = (h1 ^ b[i]) * 1099511628211ull;
        h2 = (h2 ^ b[sizeof(b) - 1 - i]) * 1099511628211ull;
    }
    GUID g;
    memcpy(&g, &h1, 8);
    memcpy(reinterpret_cast<unsigned char *>(&g) + 8, &h2, 8);
    return g;
}

class device_lister : public output_device_enum_callback {
public:
    explicit device_lister(std::function<void(const GUID &, const char *, size_t)> f) : m_f(f) {}
    void on_device(const GUID & id, const char * name, unsigned len) override { m_f(id, name, len); }
private:
    std::function<void(const GUID &, const char *, size_t)> m_f;
};

//! Every device of every other output, with the name and id it has here.
//! `f` returns false to stop looking.
void forEachWrapped(std::function<bool(const output_entry::ptr &, const GUID & device,
                                       const GUID & ours, const char * name)> f) {
    service_enum_t<output_entry> e;
    output_entry::ptr entry;
    bool more = true;
    while (more && e.next(entry)) {
        GUID id;
        try { id = entry->get_guid(); } catch (...) { continue; }
        if (id == kOutputGuid) continue;
        const bool prefix = (entry->get_config_flags_compat()
                             & output_entry::flag_needs_device_list_prefixes) != 0;
        pfc::string8 head = "Retune > ";
        if (prefix) { head += entry->get_name(); head += " : "; }
        device_lister lister([&](const GUID & dev, const char * name, size_t len) {
            if (!more) return;
            pfc::string8 full = head;
            full.add_string(name, len);
            more = f(entry, dev, wrappedId(id, dev), full.c_str());
        });
        try { entry->enum_devices(lister); } catch (...) {}
    }
}

enum State { kRunning, kRampingDown, kStopped, kRampingUp };

class retune_output_impl : public output_impl {
public:
    retune_output_impl(const GUID & device, double bufferSeconds, bool dither, t_uint32 bitDepth) {
        output_entry::ptr entry;
        GUID inner = pfc::guid_null;
        forEachWrapped([&](const output_entry::ptr & e, const GUID & dev, const GUID & ours,
                           const char *) {
            if (ours != device) return true;
            entry = e;
            inner = dev;
            return false;
        });
        if (entry.is_empty()) throw exception_output_device_not_found();

        m_bufferSeconds = std::max(bufferSeconds, kInnerSeconds);
        entry->instantiate(m_inner, inner, std::min(bufferSeconds, kInnerSeconds), dither, bitDepth);
        if (m_inner.is_empty()) throw exception_output_device_not_found();

        m_seen = retune_transport::seqOf(retune_transport::command());
        ++g_open;
    }

    ~retune_output_impl() { --g_open; }

    // -- output_entry_impl_t ------------------------------------------------

    static void g_enum_devices(output_device_enum_callback & cb) {
        forEachWrapped([&](const output_entry::ptr &, const GUID &, const GUID & ours,
                           const char * name) {
            cb.on_device(ours, name, (unsigned)strlen(name));
            return true;
        });
    }
    static GUID g_get_guid() { return kOutputGuid; }
    static const char * g_get_name() { return "Retune"; }
    static bool g_advanced_settings_query() { return false; }
    static bool g_needs_bitdepth_config() { return true; }
    static bool g_needs_dither_config() { return true; }
    static bool g_needs_device_list_prefixes() { return false; }
    static bool g_supports_multiple_streams() { return false; }
    static bool g_is_high_latency() { return false; }

    // -- output, passed through to the real device ---------------------------

    void pause(bool paused) override {
        if (!paused) {
            // A start from a pause by hand: what the device holds would play at
            // full speed ahead of the spin-up, so it goes, and the spin-up
            // starts with the next sample of the queue.
            double speed = 0.0;
            if (retune_transport::takeResume(speed)) spinUp(speed, true);
        }
        m_inner->pause(paused);
    }

    void volume_set(double v) override { m_inner->volume_set(v); }
    bool is_progressing() override { return m_inner->is_progressing_(); }
    pfc::eventHandle_t get_trigger_event() override { return m_inner->get_trigger_event_(); }

    unsigned get_forced_sample_rate() override {
        output_v3::ptr v3;
        return (v3 &= m_inner) ? v3->get_forced_sample_rate() : 0;
    }
    void get_injected_dsps(dsp_chain_config & dsps) override {
        output_v3::ptr v3;
        if (v3 &= m_inner) v3->get_injected_dsps(dsps);
        else dsps.remove_all();
    }
    unsigned get_forced_channel_mask() override {
        output_v5::ptr v5;
        return (v5 &= m_inner) ? v5->get_forced_channel_mask() : 0;
    }
    void hint_source(fb2k::objRef src) override {
        output_v7::ptr v7;
        if (v7 &= m_inner) v7->hint_source(src);
    }

protected:
    // -- output_impl ----------------------------------------------------------

    void on_update() override { pump(); }

    void write(const audio_chunk & c) override {
        const size_t n = c.get_sample_count() * c.get_channels();
        const audio_sample * p = c.get_data();
        m_in.insert(m_in.end(), p, p + n);
        m_drained = false;
    }

    t_size can_write_samples() override {
        const size_t q = queued();
        return q < m_capacity ? m_capacity - q : 0;
    }

    //! In input frames: the queue, what the resampler holds, and what has been
    //! made and not yet heard counted back at the speed it is going, so the
    //! position foobar2000 shows holds still while the record does.
    t_size get_latency_samples() override {
        if (m_channels == 0) return 0;
        double frames = (double)queued() + std::max(0.0, m_rs.fed() - m_rs.position());
        double out = (double)pendingFrames() + m_inner->get_latency() * (double)m_rate;
        frames += out * m_rs.speed();
        return frames > 0.0 ? (t_size)frames : 0;
    }

    void on_flush() override { forget(); m_inner->flush(); }

    void on_flush_changing_track() override {
        forget();
        output_v2::ptr v2;
        if (v2 &= m_inner) v2->flush_changing_track();
        else m_inner->flush();
    }

    void open(audio_chunk::spec_t const & spec) override {
        m_channels = spec.chanCount;
        m_rate = spec.sampleRate;
        m_mask = spec.chanMask;
        m_capacity = (size_t)ceil(m_bufferSeconds * (double)m_rate);
        const Params p = currentParams();
        m_setting = retune::ratioOfPercent(p.percent);
        // The queue holds the music at a standstill, not the resampler: it is
        // fed in proportion to the speed and not at all when stopped.
        m_rs.configure(m_channels, (double)m_rate, m_setting, 0.0);
        m_in.clear(); m_inPos = 0;
        m_pend.clear(); m_pendPos = 0;
        m_eos = false; m_drained = false; m_innerForced = false;
        m_fresh = true;
        backToRunning();
    }

    void on_force_play() override {
        m_eos = true;
        pump();
    }

private:
    size_t queued() const { return m_channels ? (m_in.size() - m_inPos) / m_channels : 0; }
    size_t pendingFrames() const { return m_channels ? (m_pend.size() - m_pendPos) / m_channels : 0; }

    void backToRunning() {
        m_state = kRunning;
        m_seen = retune_transport::seqOf(retune_transport::command());
    }

    //! A seek: the queue is music that is no longer next.
    void forget() {
        m_in.clear(); m_inPos = 0;
        m_pend.clear(); m_pendPos = 0;
        m_eos = false; m_drained = false; m_innerForced = false;
        m_fresh = true;
        if (m_channels) {
            m_setting = retune::ratioOfPercent(currentParams().percent);
            m_rs.reset(m_setting);
        }
        backToRunning();
    }

    //! Up from `speed`, from the next sample of the queue.
    void spinUp(double speed, bool dropDevice) {
        if (dropDevice) m_inner->flush();
        m_pend.clear(); m_pendPos = 0;
        if (m_channels == 0) { m_startPending = true; m_startSpeed = speed; return; }
        const Params p = currentParams();
        m_setting = retune::ratioOfPercent(p.percent);
        m_full = m_setting;
        m_rs.startFrom(speed, m_full, p.startSeconds);
        m_state = m_rs.ramping() ? kRampingUp : kRunning;
        m_seen = retune_transport::seqOf(retune_transport::command());
    }

    //! The DSP's followTransport, word for word.
    void follow(const Params & params) {
        m_setting = retune::ratioOfPercent(params.percent);
        const uint32_t cmd = retune_transport::command();
        const uint32_t seq = retune_transport::seqOf(cmd);
        if (seq != m_seen) {
            m_seen = seq;
            const double speed = m_rs.speed();
            if (retune_transport::stopOf(cmd)) {
                if (m_state == kRunning || m_state == kRampingUp) {
                    if (m_state == kRunning) m_full = speed > 0.0 ? speed : m_setting;
                    m_rs.rampTo(0.0, params.stopSeconds, m_full);
                    m_state = kRampingDown;
                    settle();
                }
            } else if (m_state == kRampingDown || m_state == kStopped) {
                m_full = m_setting;
                m_rs.rampTo(m_full, params.startSeconds, m_full);
                m_state = m_rs.ramping() ? kRampingUp : kRunning;
            }
        }
        if (m_state == kRunning) m_rs.setRatio(m_setting);
    }

    void settle() {
        if (m_state == kRampingDown && m_rs.stopped()) {
            m_state = kStopped;
            retune_transport::reportStopped(m_seen);
        } else if (m_state == kRampingUp && !m_rs.ramping()) {
            m_state = kRunning;
            m_rs.setRatio(m_setting);
        }
    }

    //! Makes at least `want` frames ready for the device, if the queue has the
    //! music for them; at a standstill they are silence.
    void fill(size_t want) {
        while (pendingFrames() < want) {
            const size_t need = want - pendingFrames();
            if (m_state == kStopped) {
                m_pend.insert(m_pend.end(), need * m_channels, audio_sample(0));
                return;
            }
            const size_t q = queued();
            if (q == 0) {
                if (m_eos && !m_drained) {
                    m_drained = true;
                    m_rs.drain(m_pend);
                    continue;
                }
                return;
            }
            double speed = m_rs.speed();
            if (!(speed > 0.0)) speed = 0.0;
            size_t feed = (size_t)ceil((double)need * speed) + 1;
            if (feed > 1024) feed = 1024;
            if (feed > q) feed = q;
            m_rs.process(&m_in[m_inPos], feed, m_pend);
            m_inPos += feed * m_channels;
            settle();
        }
    }

    void compact() {
        if (m_inPos == m_in.size()) { m_in.clear(); m_inPos = 0; }
        else if (m_inPos > 65536 && m_inPos * 2 > m_in.size()) {
            m_in.erase(m_in.begin(), m_in.begin() + (ptrdiff_t)m_inPos);
            m_inPos = 0;
        }
        if (m_pendPos == m_pend.size()) { m_pend.clear(); m_pendPos = 0; }
    }

    void pump() {
        if (m_channels == 0) return;
        follow(currentParams());

        if (m_fresh && queued() > 0) {
            // First music after a start or a seek: a start from a standstill
            // spins up from here.
            m_fresh = false;
            double speed = 0.0;
            if (m_startPending) { m_startPending = false; spinUp(m_startSpeed, false); }
            else if (retune_transport::takeResume(speed)) spinUp(speed, false);
        }

        const size_t chunk = std::max<size_t>(64, m_rate / 50);   // 20 ms
        for (int guard = 0; guard < 64; ++guard) {
            size_t want = m_inner->update_v2_();
            if (want == 0) break;
            if (want == SIZE_MAX) want = chunk;
            if (want > m_rate) want = m_rate;
            fill(want);
            const size_t have = pendingFrames();
            if (have == 0) {
                // Out of music: at the end of the stream, the device is told so.
                if (m_eos && m_drained && !m_innerForced) {
                    m_innerForced = true;
                    m_inner->force_play();
                }
                break;
            }
            const size_t n = std::min(have, want);
            m_inner->process_samples(audio_chunk_temp_impl(&m_pend[m_pendPos], n,
                                                           m_rate, m_channels, m_mask));
            m_pendPos += n * m_channels;
            compact();
        }
        compact();
    }

    output::ptr m_inner;
    double      m_bufferSeconds = 1.0;

    unsigned m_channels = 0, m_rate = 0, m_mask = 0;
    size_t   m_capacity = 0;   //!< the queue's length, in frames

    std::vector<audio_sample> m_in;     //!< the queue, interleaved
    size_t                    m_inPos = 0;
    std::vector<audio_sample> m_pend;   //!< resampled, not yet with the device
    size_t                    m_pendPos = 0;

    Resampler m_rs;
    State     m_state = kRunning;
    uint32_t  m_seen = 0;
    double    m_setting = 1.0;
    double    m_full = 1.0;

    bool   m_eos = false;           //!< no more music until a flush
    bool   m_drained = false;       //!< the resampler's tail is out
    bool   m_innerForced = false;   //!< and the device told to play it all
    bool   m_fresh = true;          //!< nothing taken from the queue since a start or seek
    bool   m_startPending = false;
    double m_startSpeed = 0.0;
};

static output_factory_t<retune_output_impl> g_retune_output_factory;

//! Keeps the setting in step with the chain.
class retune_output_params : public dsp_config_callback {
public:
    void on_core_settings_change(const dsp_chain_config & chain) override {
        Params p = Params::defaults();
        for (t_size i = 0; i < chain.get_count(); ++i) {
            if (chain.get_item(i).get_owner() == retune_preset::guid()) {
                p = retune_preset::parse(chain.get_item(i));
                break;
            }
        }
        setParams(p);
    }
};

static service_factory_single_t<retune_output_params> g_retune_output_params_factory;

class retune_output_init : public initquit {
public:
    void on_init() override {
        Params p;
        retune_preset::core_read(p);
        setParams(p);
    }
};

static initquit_factory_t<retune_output_init> g_retune_output_init_factory;

} // anonymous namespace

bool active() { return g_open.load(std::memory_order_acquire) > 0; }

} // namespace retune_output
