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
 *  Bar the speed: each new track starts at 0 %. The main window's element
 *  puts the setting back to 0 when foobar2000 says a track has begun, but
 *  that is when it is heard, a whole output buffer after this DSP made its
 *  start - which would then have gone out at the old speed, with the glide
 *  to 0 % heard seconds into it. So the DSP goes to 0 % itself at the first
 *  chunk of another track, and keeps there until the next setting comes:
 *  straight away after a seek (a track started by hand), with the usual
 *  glide at a gapless join, where nothing may be dropped.
 *
 *  With "Retune based on tags" on, a new track starts at its RETUNE tag's
 *  speed instead of 0 % - the correction foo_rubato wrote, "-3.95% to A=440
 *  (key Ab to G)" - unless that is under 1 % either way, when it plays as it
 *  is. The first track after playback starts counts as new too; a DSP put in
 *  the chain part way through a track (retune_preset::lastTrack) does not.
 *
 *  A new setting arrives through apply_preset and glides in, so dragging the
 *  control in the main window bends the pitch the way a hand on the platter
 *  would rather than switching it. It crosses from the main thread through a
 *  retune::Mailbox: no lock on the playback side, nor anywhere on it.
 *
 *  The stop button (retune_transport.h) is a small state machine on top:
 *
 *      Running --stop--> RampingDown --standstill--> Stopped
 *         ^                 |   ^                       |
 *         |               start stop                  start
 *         |                 v   |                       |
 *         +--up to speed-- RampingUp <------------------+
 *
 *  A ramp started part way through the other joins its own curve at the
 *  speed the platter has got to (Resampler::rampTo), so it is turned round
 *  without a jump and takes only the rest of its time. Stopped, the
 *  input is held, not dropped, and silence goes out at the rate it comes in;
 *  the start plays the held input out, so the music carries on from where it
 *  stopped. A seek, a format change or the end of playback puts it straight
 *  back to Running - bar the seek of a flushed cancel, which lands on what was
 *  being heard and goes to RampingUp from the speed heard there. For that,
 *  every chunk tells the transport's log how much output there has been, from
 *  where in the input and at what speed.
 *
 *  With the Retune output open (retune_output.h) all of that is the
 *  output's: the DSP lets everything through untouched and leaves the
 *  commands alone.
 * ======================================== */

#include "stdafx.h"

#include "retune_core.h"
#include "retune_output.h"
#include "retune_preset.h"
#include "retune_transport.h"

#include <mutex>
#include <vector>

using retune::Params;

//! In the host's own sample type - float in 32-bit foobar2000, double in
//! 64-bit 2.x - so 0 % is the input to the bit in both.
typedef retune::ResamplerT<audio_sample> Resampler;

namespace {

enum State { kRunning, kRampingDown, kStopped, kRampingUp };

class dsp_retune : public dsp_impl_base_t<dsp_v3> {
public:
    dsp_retune(const dsp_preset & in)
        : m_pending(retune_preset::parse(in))
    {
        m_pending.take(m_params);
        m_track = retune_preset::lastTrack();
        // Presses from before this instance existed are not its business.
        m_seen = retune_transport::seqOf(retune_transport::command());
        // Made for a start from a standstill: spin up from the first chunk.
        if (!retune_output::active())
            m_startPending = retune_transport::takeResume(m_startSpeed);
    }

    ~dsp_retune() { retune_transport::logGone(this); }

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
        // Writers queue here, on their own side; the playback thread never
        // touches this lock.
        std::lock_guard<std::mutex> lock(m_postLock);
        m_pending.post(p);
        return true;
    }

    // -- dsp_impl_base -------------------------------------------------------

    bool on_chunk(audio_chunk * chunk, abort_callback &) override {
        const unsigned channels = chunk->get_channels();
        const unsigned rate     = chunk->get_sample_rate();
        const t_size   frames   = chunk->get_sample_count();
        const audio_sample * data = chunk->get_data();
        if (channels == 0 || rate == 0 || frames == 0 || data == NULL) return true;

        if (retune_output::active()) { standAside(true); return true; }

        // Another track than the last chunk's: it starts at 0 %, or at its
        // RETUNE tag's speed. retune_preset::lastTrack() is left to the main
        // thread, which sets it when the track is heard: no lock here.
        bool trackChanged = false;
        {
            const dsp_track_t track = get_cur_file();
            if (track.is_valid() && track != m_track) {
                trackChanged = true;
                m_track = track;
            }
        }

        // A setting posted since the last chunk ends a new track's own speed;
        // a new track in this chunk starts one again.
        const Params params = currentParams(trackChanged);
        m_setting = retune::ratioOfPercent(params.percent);
        // Nothing held yet - a seek has just been - so no glide is needed.
        if (trackChanged && m_state == kRunning && m_channels != 0 && m_rs.fed() == 0.0)
            m_rs.reset(m_setting);

        if (channels != m_channels || rate != m_rate
            || chunk->get_channel_config() != m_channelConfig)
        {
            // A new format: what the old one still holds goes out in the old
            // format, ahead of this chunk, then the resampler starts afresh.
            drainInto();
            try {
                // Room to hold input at a standstill until the pause lands, a
                // buffer's length after it, with two seconds over for what a
                // stop's slow tail leaves held; and the output vector sized
                // for the most one chunk makes. Nothing after this grows.
                double hold = retune_transport::outputBufferSeconds() + 2.0;
                if (hold < retune::Resampler::kHoldSeconds) hold = retune::Resampler::kHoldSeconds;
                m_rs.configure(channels, (double)rate, m_setting, hold);
                m_rs.reserveOutput(m_out);
            } catch (const std::bad_alloc &) {
                m_channels = 0; m_rate = 0;
                return true;
            }
            m_channels = channels;
            m_rate = rate;
            m_channelConfig = chunk->get_channel_config();
            backToRunning();
            if (m_startPending) {
                m_startPending = false;
                m_full = m_setting;
                m_rs.startFrom(m_startSpeed, m_full, params.startSeconds);
                if (m_rs.ramping()) m_state = kRampingUp;
            }
            startLog();
        }

        followTransport(params);
        if (m_state == kRunning) m_rs.setRatio(m_setting);

        m_out.clear();
        size_t made = m_rs.process(data, frames, m_out);

        if (m_state == kRampingDown && m_rs.stopped()) {
            m_state = kStopped;
            retune_transport::reportStopped(m_seen);
        } else if (m_state == kRampingUp && !m_rs.ramping()) {
            m_state = kRunning;
            m_rs.setRatio(m_setting);
        }

        // Standing still: the input is held, and silence goes out in its
        // place so the output keeps time and the decoder is not run dry.
        if (m_state == kStopped && made == 0) {
            m_out.assign(frames * channels, audio_sample(0));
            made = frames;
        }

        m_made += (double)made;
        logChunk();

        if (made == 0) return false;
        chunk->set_data(m_out.data(), made, channels, rate, m_channelConfig);
        return true;
    }

    void on_endofplayback(abort_callback &) override {
        drainInto();
        backToRunning();
        startLog();
    }

    void on_endoftrack(abort_callback &) override {}

    //! A seek: what is held belongs to audio that is no longer next, and a stop
    //! in progress is over - unless the seek is the transport's own, landing
    //! on what was being heard part way through a stop, when the platter spins
    //! up from the speed it was heard turning.
    void flush() override {
        if (retune_output::active()) { standAside(false); return; }
        double heard = 0.0;
        const bool resume = retune_transport::takeResume(heard);
        backToRunning();
        if (m_channels == 0) {
            // No format yet: the spin-up waits for the first chunk.
            m_startPending = resume;
            m_startSpeed = heard;
            return;
        }
        const Params params = currentParams(false);
        m_setting = retune::ratioOfPercent(params.percent);
        if (resume) {
            m_full = m_setting;
            m_rs.startFrom(heard, m_full, params.startSeconds);
            if (m_rs.ramping()) m_state = kRampingUp;
        } else {
            m_rs.reset(m_setting);
        }
        startLog();
    }

    double get_latency() override {
        return m_rate ? m_rs.latencyFrames() / (double)m_rate : 0.0;
    }

    bool need_track_change_mark() override { return false; }

private:
    //! The settings as this chunk plays them: the newest posted, at the
    //! track's own speed while a new track has had no setting since. The tag
    //! is read from the library, once per track.
    Params currentParams(bool trackChanged) {
        if (m_pending.take(m_params)) m_newTrack = false;
        if (trackChanged) {
            m_newTrack = true;
            m_trackPercent = retune_preset::startPercent(m_track, m_params.fromTags);
        }
        Params p = m_params;
        if (m_newTrack) p.percent = m_trackPercent;
        return p;
    }

    //! Picks up a press of the stop button, if there has been one since the
    //! last look.
    void followTransport(const Params & params) {
        const uint32_t cmd = retune_transport::command();
        const uint32_t seq = retune_transport::seqOf(cmd);
        if (seq == m_seen) return;
        m_seen = seq;

        const double speed = m_rs.speed();
        if (retune_transport::stopOf(cmd)) {
            if (m_state == kRunning || m_state == kRampingUp) {
                if (m_state == kRunning) m_full = speed > 0.0 ? speed : m_setting;
                m_rs.rampTo(0.0, params.stopSeconds, m_full);
                m_state = kRampingDown;
                if (m_rs.stopped()) {
                    m_state = kStopped;
                    retune_transport::reportStopped(m_seen);
                }
            }
        } else if (m_state == kRampingDown || m_state == kStopped) {
            // Up to the setting as it is now, which may have moved meanwhile.
            m_full = m_setting;
            m_rs.rampTo(m_full, params.startSeconds, m_full);
            m_state = m_rs.ramping() ? kRampingUp : kRunning;
        }
    }

    //! The output count starts again with the resampler's input count.
    void startLog() {
        m_made = 0.0;
        retune_transport::logReset(this, (double)m_rate);
        logChunk();
    }

    void logChunk() {
        retune_transport::logChunk(this, m_made, m_rs.position(), m_rs.speed(), m_rs.fed(),
                                   get_latency());
    }

    //! The output has the speed: plays out what is held (at a seek, drops it)
    //! and forgets the format, so a return to the DSP starts afresh.
    void standAside(bool playOut) {
        m_startPending = false;
        if (m_channels == 0) return;
        if (playOut) drainInto();
        m_channels = 0;
        m_rate = 0;
        backToRunning();
        retune_transport::logGone(this);
    }

    void backToRunning() {
        m_state = kRunning;
        m_seen = retune_transport::seqOf(retune_transport::command());
    }

    //! Plays out what is held, as its own chunk ahead of whatever is current.
    void drainInto() {
        if (m_channels == 0) return;
        m_out.clear();
        const size_t made = m_rs.drain(m_out);
        if (made == 0) return;
        audio_chunk * c = insert_chunk(made * m_channels);
        if (c) c->set_data(m_out.data(), made, m_channels, m_rate, m_channelConfig);
    }

    std::mutex               m_postLock;   //!< apply_preset's side only
    retune::Mailbox<Params>  m_pending;    //!< posted by apply_preset, taken by on_chunk and flush

    // The playback thread's own from here down.
    Params m_params;                //!< the newest taken
    bool   m_newTrack = false;      //!< at m_trackPercent for a new track until the next preset
    float  m_trackPercent = 0.0f;   //!< 0, or the RETUNE tag's speed

    dsp_track_t m_track;        //!< the last chunk's, to see another begin

    Resampler                 m_rs;
    std::vector<audio_sample> m_out;
    unsigned m_channels = 0;
    unsigned m_rate = 0;
    unsigned m_channelConfig = 0;

    State    m_state = kRunning;
    uint32_t m_seen = 0;        //!< last transport command acted on
    double   m_setting = 1.0;   //!< the control's ratio
    double   m_full = 1.0;      //!< full speed for the ramp in progress
    double   m_made = 0.0;      //!< output frames since the resampler was last reset
    bool     m_startPending = false;   //!< spin up from m_startSpeed at the first chunk
    double   m_startSpeed = 0.0;
};

static dsp_factory_t<dsp_retune> g_dsp_retune_factory;

} // anonymous namespace
