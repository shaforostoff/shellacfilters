/* ========================================
 *  foo_dsp_retune - foobar2000 DSP wrapper
 *
 *  The one DSP in this tree whose output is not the length of its input: at
 *  +5 % every 1.05 frames in make one out. So on_chunk replaces the caller's
 *  chunk with whatever the resampler finished rather than editing it in place,
 *  and drops it when that is nothing.
 *
 *  Track boundaries are left alone, like ParaEQ's: a gapless join is one
 *  continuous signal and the record keeps turning across it. End of playback
 *  is the one place the held frames are played out, as though silence
 *  followed; a seek forgets them.
 *
 *  A new setting arrives through apply_preset and glides in, so dragging the
 *  control in the main window bends the pitch the way a hand on the platter
 *  would rather than switching it.
 * ======================================== */

#include "stdafx.h"

#include "retune_core.h"
#include "retune_preset.h"

#include <mutex>
#include <vector>

using retune::Params;

//! In the host's own sample type - float in 32-bit foobar2000, double in
//! 64-bit 2.x - so 0 % is the input to the bit in both.
typedef retune::ResamplerT<audio_sample> Resampler;

namespace {

class dsp_retune : public dsp_impl_base_t<dsp_v3> {
public:
    dsp_retune(const dsp_preset & in) {
        m_pending = retune_preset::parse(in);
    }

    static GUID g_get_guid() { return retune_preset::guid(); }

    static void g_get_name(pfc::string_base & out) { out = "Retune"; }

    static bool g_get_default_preset(dsp_preset & out) {
        retune_preset::make(Params::defaults(), out);
        return true;
    }

    static bool g_have_config_popup() { return true; }

#ifdef _WIN32
    static void g_show_config_popup(const dsp_preset & data, HWND parent,
                                    dsp_preset_edit_callback & callback) {
        retune_config_popup(data, parent, callback);
    }
#else
    static service_ptr g_show_config_popup(fb2k::hwnd_t, dsp_preset_edit_callback_v2::ptr callback) {
        return retune_config_view(callback);
    }
#endif

    // -- dsp_v3 --------------------------------------------------------------

    //! Live settings change, so a drag glides instead of rebuilding the DSP
    //! and dropping what it holds on every step.
    bool apply_preset(const dsp_preset & preset) override {
        if (preset.get_owner() != g_get_guid()) return false;
        const Params p = retune_preset::parse(preset);
        std::lock_guard<std::mutex> lock(m_lock);
        m_pending = p;
        return true;
    }

    // -- dsp_impl_base -------------------------------------------------------

    bool on_chunk(audio_chunk * chunk, abort_callback &) override {
        const unsigned channels = chunk->get_channels();
        const unsigned rate     = chunk->get_sample_rate();
        const t_size   frames   = chunk->get_sample_count();
        const audio_sample * data = chunk->get_data();
        if (channels == 0 || rate == 0 || frames == 0 || data == NULL) return true;

        Params params;
        {
            std::lock_guard<std::mutex> lock(m_lock);
            params = m_pending;
        }
        const double ratio = retune::ratioOfPercent(params.percent);

        if (channels != m_channels || rate != m_rate
            || chunk->get_channel_config() != m_channelConfig)
        {
            // A new format: what the old one still holds goes out in the old
            // format, ahead of this chunk, then the resampler starts afresh.
            drainInto();
            try {
                m_rs.configure(channels, (double)rate, ratio);
            } catch (const std::bad_alloc &) {
                m_channels = 0; m_rate = 0;
                return true;
            }
            m_channels = channels;
            m_rate = rate;
            m_channelConfig = chunk->get_channel_config();
        } else {
            m_rs.setRatio(ratio);
        }

        m_out.clear();
        const size_t made = m_rs.process(data, frames, m_out);
        if (made == 0) return false;
        chunk->set_data(m_out.data(), made, channels, rate, m_channelConfig);
        return true;
    }

    void on_endofplayback(abort_callback &) override { drainInto(); }

    void on_endoftrack(abort_callback &) override {}

    //! A seek: what is held belongs to audio that is no longer next.
    void flush() override {
        if (m_channels) m_rs.reset();
    }

    double get_latency() override {
        return m_rate ? m_rs.latencyFrames() / (double)m_rate : 0.0;
    }

    bool need_track_change_mark() override { return false; }

private:
    //! Plays out what is held, as its own chunk ahead of whatever is current.
    void drainInto() {
        if (m_channels == 0) return;
        m_out.clear();
        const size_t made = m_rs.drain(m_out);
        if (made == 0) return;
        audio_chunk * c = insert_chunk(made * m_channels);
        if (c) c->set_data(m_out.data(), made, m_channels, m_rate, m_channelConfig);
    }

    std::mutex m_lock;
    Params m_pending;   //!< written by apply_preset, read by on_chunk

    Resampler          m_rs;
    std::vector<audio_sample> m_out;
    unsigned m_channels = 0;
    unsigned m_rate = 0;
    unsigned m_channelConfig = 0;
};

static dsp_factory_t<dsp_retune> g_dsp_retune_factory;

} // anonymous namespace
