/* ========================================
 *  foo_dsp_deverb - foobar2000 DSP wrapper
 *
 *  Every track is measured from its file before its first sound goes through,
 *  see deverb_scout.h. The engine runs 35 ms behind, so the tail of a track is
 *  run out of it at the boundary, as in foo_dsp_declick.
 * ======================================== */

#include "stdafx.h"

#include "deverb_core.h"
#include "deverb_preset.h"
#include "deverb_scout.h"

#include "mailbox.h"

#include <algorithm>
#include <memory>

using deverb::Params;
using deverb::Profile;

namespace {

//! Longest a track's start waits for its measurement: well over what one takes
//! (a second or two), short of looking hung. Past it the track starts as it is
//! and the reverb fades out when the answer comes.
const double kMaxWait = 5.0;

class dsp_deverb : public dsp_impl_base_t<dsp_v3> {
public:
    dsp_deverb(const dsp_preset & in) : m_profile(new Profile()) {
        Settings s;
        s.params = deverb_preset::parse(in, &s.bypass);
        m_pending.post(s);
        m_active = s.params;
        m_scout = deverb_scout::Scout::make();
    }

    static GUID g_get_guid() { return deverb_preset::guid(); }
    static void g_get_name(pfc::string_base & out) { out = "Deverb (reverb removal)"; }
    static bool g_get_default_preset(dsp_preset & out) {
        deverb_preset::make(Params::defaults(), out);
        return true;
    }
    static bool g_have_config_popup() { return true; }
    static void g_show_config_popup(const dsp_preset & data, HWND parent,
                                    dsp_preset_edit_callback & callback) {
        deverb_config_popup(data, parent, callback);
    }

    bool apply_preset(const dsp_preset & preset) override {
        if (preset.get_owner() != g_get_guid()) return false;
        Settings s;
        s.params = deverb_preset::parse(preset, &s.bypass);
        m_pending.post(s);
        return true;
    }

    bool on_chunk(audio_chunk * chunk, abort_callback & abort) override {
        const unsigned channels = chunk->get_channels();
        const unsigned rate = chunk->get_sample_rate();
        const t_size frames = chunk->get_sample_count();
        if (channels == 0 || rate == 0 || frames == 0) return true;

        Settings settings;
        m_pending.take(settings);
        const bool newTrack = updateTrack();

        if (settings.bypass) {
            if (!m_bypassed) drain();
            m_bypassed = true;
            return true;
        }
        m_bypassed = false;

        if (channels != m_channels || rate != m_rate) {
            drain();
            m_channels = m_rate = 0;
            try {
                if (!m_engine.configure(rate, channels, settings.params)) return true;
            } catch (std::bad_alloc const &) {
                return true;
            }
            m_channels = channels;
            m_rate = rate;
            m_active = settings.params;
            restart();
            m_engine.setProfile(*m_profile, false);
        } else if (settings.params != m_active) {
            m_engine.setParams(settings.params);
            m_active = settings.params;
        }
        m_config = chunk->get_channel_config();

        if (m_scout && m_waiting) {
            // At the start of a track nothing of it has been heard yet, so the
            // answer is worth waiting for; later it is only looked for.
            const bool got = newTrack ? m_scout->wait(*m_profile, kMaxWait, abort)
                                      : m_scout->take(*m_profile);
            if (got) {
                m_waiting = false;
                m_engine.setProfile(*m_profile, !newTrack);
            }
        }

        const audio_sample * data = chunk->get_data();
        if (data == NULL) return true;
        m_owed += frames;
        process(data, frames);
        return false;      // our own chunks carry the audio
    }

    void on_endofplayback(abort_callback &) override {
        drain();
        m_track.release();
        m_waiting = false;
        if (m_scout) m_scout->stop();
    }

    void on_endoftrack(abort_callback &) override {}

    //! A seek: same record, so what was measured stays.
    void flush() override { restart(); }

    double get_latency() override {
        return (m_rate == 0 || m_bypassed) ? 0.0 : (double)m_owed / (double)m_rate;
    }

    bool need_track_change_mark() override { return false; }

private:
    //! True on the first chunk of a track. The one before it is run out first.
    bool updateTrack() {
        metadb_handle_ptr track;
        get_cur_file(track);
        if (track.get_ptr() == m_track.get_ptr()) return false;
        drain();
        m_track = track;
        *m_profile = Profile();
        if (m_channels != 0) m_engine.setProfile(*m_profile, false);
        m_waiting = false;
        if (m_scout) {
            if (track.is_valid()) {
                const playable_location & loc = track->get_location();
                m_scout->start(loc.get_path(), loc.get_subsong_index());
                m_waiting = true;
            } else {
                m_scout->stop();
            }
        }
        return true;
    }

    //! Runs `frames` through the engine, silence if `data` is null. What comes out,
    //! no more than is owed, goes straight into a chunk of its own.
    void process(const audio_sample * data, size_t frames) {
        deverb::scoped_flush_denormals ftz;
        const size_t hop = (size_t)m_engine.hop();
        const size_t made = ((size_t)m_engine.pending() + frames) / hop * hop;
        size_t left = (size_t)std::min<uint64_t>(made - std::min(m_skip, made), m_owed);
        audio_sample * to = NULL;
        if (left > 0) {
            audio_chunk * out = insert_chunk(left * m_channels);
            out->allocate(left * m_channels);
            out->set_sample_count(left);
            out->set_srate(m_rate);
            out->set_channels(m_channels, m_config);
            to = out->get_data();
            m_owed -= left;
        }
        while (frames > 0) {
            bool ready = false;
            const size_t n = m_engine.push(data, frames, &ready);
            if (data != NULL) data += n * m_channels;
            frames -= n;
            if (!ready) continue;
            // What comes out first after a restart is from before the start.
            const size_t skip = std::min(m_skip, hop), take = std::min(hop - skip, left);
            m_skip -= skip;
            left -= take;
            const double * o = m_engine.out() + skip * m_channels;
            for (size_t i = take * m_channels; i > 0; --i) *to++ = (audio_sample)*o++;
        }
    }

    //! Everything taken in leaves, and the engine is as new.
    void drain() {
        if (m_channels == 0 || m_owed == 0) return;
        const uint64_t hop = m_engine.hop();
        process(NULL, (size_t)((m_owed + m_skip + hop - 1) / hop * hop - m_engine.pending()));
        restart();
    }

    void restart() {
        m_owed = 0;
        if (m_channels == 0) return;
        m_engine.reset();
        m_skip = (size_t)m_engine.latency();
    }

    struct Settings {
        Params params;
        bool   bypass = false;
    };
    rt::SharedMailbox<Settings> m_pending;
    Params m_active;
    bool   m_bypassed = false;

    deverb::Engine m_engine;
    unsigned m_channels = 0, m_rate = 0, m_config = 0;
    uint64_t m_owed = 0;     //!< frames taken in and not yet given back
    size_t   m_skip = 0;     //!< of the engine's output still to drop

    metadb_handle_ptr m_track;
    std::unique_ptr<deverb_scout::Scout> m_scout;
    std::unique_ptr<Profile> m_profile;
    bool m_waiting = false;
};

static dsp_factory_t<dsp_deverb> g_dsp_deverb_factory;

} // anonymous namespace
