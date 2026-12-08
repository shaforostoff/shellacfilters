/* ========================================
 *  foo_dsp_retune - the stop button, main thread half
 *
 *  See retune_transport.h.
 * ======================================== */

#include "stdafx.h"

#include "retune_transport.h"
#include "retune_core.h"
#include "retune_output.h"

#include <atomic>
#include <chrono>
#include <vector>

#ifndef _WIN32
#include <dispatch/dispatch.h>
#endif

namespace retune_transport {

namespace {

std::atomic<uint32_t> g_cmd(0);
std::atomic<uint32_t> g_stoppedSeq(0xFFFFFFFFu);

// The log: written on the audio thread a chunk at a time, read on the main
// thread at a press. The resume: posted on the main thread, taken by the DSP's
// flush. Both lock-free; the audio thread never waits on the main thread.
retune::SharedLog  g_log;
retune::ResumeSlot g_resume;

// Main thread only from here down.
retune::PositionLog g_logCopy;   //!< what a press reads the log into
bool   g_stopping = false;
bool   g_pausedByUs = false;
double g_standstillAt = -1.0;   //!< when the DSP reported it, steady seconds
bool   g_polling = false;

struct entry { listener_fn fn; void * ctx; };
std::vector<entry> g_listeners;

double now() {
    return std::chrono::duration<double>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}

void notify() {
    const std::vector<entry> copy = g_listeners;
    for (const entry & e : copy) e.fn(e.ctx);
}

//! foobar2000's output buffer: how far the DSP runs ahead of the speakers.
double bufferSeconds() {
    double s = 1.0;
    try {
        output_manager::ptr api;
        if (output_manager::tryGet(api)) {
            outputCoreConfig_t cfg = api->getCoreConfig();
            if (cfg.m_buffer_length > 0.0) s = cfg.m_buffer_length;
        }
    } catch (...) {}
    if (s < 0.05) s = 0.05;
    if (s > 10.0) s = 10.0;
    return s;
}

//! How long after the speed changes it is heard: the whole buffer for the
//! DSP, the real device's short one for the Retune output.
double heardAfterSeconds() {
    return retune_output::active() ? retune_output::kInnerSeconds : bufferSeconds();
}

void poll();

// A 50 ms tick while a stop is in progress; nothing otherwise.
#ifdef _WIN32
UINT_PTR g_timer = 0;
void CALLBACK timerProc(HWND, UINT, UINT_PTR, DWORD) { poll(); }
void startPolling() {
    if (g_polling) return;
    g_timer = SetTimer(NULL, 0, 50, &timerProc);
    g_polling = (g_timer != 0);
}
void stopPolling() {
    if (g_timer) KillTimer(NULL, g_timer);
    g_timer = 0;
    g_polling = false;
}
#else
void tick(void *) { if (g_polling) poll(); if (g_polling) dispatch_after_f(dispatch_time(DISPATCH_TIME_NOW, 50 * NSEC_PER_MSEC), dispatch_get_main_queue(), NULL, &tick); }
void startPolling() {
    if (g_polling) return;
    g_polling = true;
    dispatch_after_f(dispatch_time(DISPATCH_TIME_NOW, 50 * NSEC_PER_MSEC),
                     dispatch_get_main_queue(), NULL, &tick);
}
void stopPolling() { g_polling = false; }
#endif

void issue(bool stop) {
    const uint32_t seq = seqOf(g_cmd.load()) + 1;
    g_cmd.store((seq << 1) | (stop ? 1u : 0u));
    g_stopping = stop;
    g_pausedByUs = false;
    g_standstillAt = -1.0;
    if (stop) startPolling(); else stopPolling();
    notify();
}

//! Pauses once the standstill has had time to reach the speakers.
void poll() {
    if (!g_stopping || g_pausedByUs) { stopPolling(); return; }
    const uint32_t seq = seqOf(g_cmd.load());
    if (g_stoppedSeq.load() != seq) return;

    const double t = now();
    if (g_standstillAt < 0.0) { g_standstillAt = t; return; }
    if (t - g_standstillAt < heardAfterSeconds() + 0.15) return;

    playback_control::ptr pc = playback_control::get();
    g_pausedByUs = true;
    stopPolling();
    if (pc->is_playing() && !pc->is_paused()) pc->pause(true);
    notify();
}

//! Undoes the stop by seeking to what is being heard, when the buffer is
//! long enough to be worth it; false to leave it to the plain command.
bool flushedStart() {
    // The Retune output turns round straight away, with nothing to flush.
    if (retune_output::active()) return false;
    const double buffer = bufferSeconds();
    if (buffer < kFlushAboveSeconds) return false;
    playback_control::ptr pc = playback_control::get();
    if (!pc->is_playing() || !pc->playback_can_seek()) return false;
    const double reported = pc->playback_get_position();

    double seekTo = 0.0, speed = 0.0;
    const uint32_t seq = seqOf(g_cmd.load()) + 1;   // the start issue() is about to make
    double rate = 0.0, fed = 0.0, latency = 0.0;
    if (!g_log.snapshot(g_logCopy, rate, fed, latency)) return false;
    if (!retune::cancelPoint(g_logCopy, rate, fed, latency, reported, buffer, seekTo, speed))
        return false;
    g_resume.post(seq, speed, now() + 3.0);
    issue(false);
    pc->playback_seek(seekTo);
    return true;
}

//! The button with nothing playing: a start from a standstill. Stopped, play
//! begins and the DSP - made afresh or flushed for it - spins up from 0.
//! Paused by hand, the buffer still holds music that would play at full speed
//! before any spin-up, so it seeks to where it paused first, which empties
//! it; a stream that cannot seek just carries on. The Retune output needs no
//! seek: it drops the little its device holds as it unpauses, and spins up
//! from the next sample of its queue.
void startFromStandstill() {
    playback_control::ptr pc = playback_control::get();
    const bool paused = pc->is_playing() && pc->is_paused();
    const bool output = retune_output::active();
    double seekTo = -1.0;
    if (paused && !output) {
        if (!pc->playback_can_seek()) { pc->pause(false); return; }
        const double reported = pc->playback_get_position();
        seekTo = reported;
        double heard = reported, speed = 0.0;
        double rate = 0.0, fed = 0.0, latency = 0.0;
        if (g_log.snapshot(g_logCopy, rate, fed, latency)
            && retune::cancelPoint(g_logCopy, rate, fed, latency,
                                   reported, bufferSeconds(), heard, speed))
            seekTo = heard;
    }
    // A stream can take a while to open.
    g_resume.post(seqOf(g_cmd.load()) + 1, 0.0, now() + 10.0);
    issue(false);
    if (paused) {
        if (!output) pc->playback_seek(seekTo);
        pc->pause(false);
    } else {
        pc->start();
    }
}

} // anonymous namespace

uint32_t command() { return g_cmd.load(std::memory_order_acquire); }

void reportStopped(uint32_t seq) { g_stoppedSeq.store(seq, std::memory_order_release); }

double outputBufferSeconds() { return bufferSeconds(); }

void logReset(const void * owner, double rate) { g_log.reset(owner, rate); }

void logChunk(const void * owner, double out, double src, double speed,
              double fed, double latencySeconds) {
    g_log.add(owner, out, src, speed, fed, latencySeconds);
}

void logGone(const void * owner) { g_log.gone(owner); }

bool takeResume(double & speed) {
    return g_resume.take(seqOf(g_cmd.load()), now(), speed);
}

bool stopping() {
    if (g_stopping) return true;
    playback_control::ptr pc = playback_control::get();
    return !pc->is_playing() || pc->is_paused();
}

bool available() { return true; }

void toggle() {
    playback_control::ptr pc = playback_control::get();
    if (!g_stopping) {
        if (pc->is_playing() && !pc->is_paused()) issue(true);
        else startFromStandstill();
    } else {
        if (!flushedStart()) issue(false);
        // Paused by the stop, or by hand during it: either way the start is
        // what the press asked for.
        if (pc->is_playing() && pc->is_paused()) pc->pause(false);
    }
}

void addListener(listener_fn fn, void * ctx) {
    entry e = { fn, ctx };
    g_listeners.push_back(e);
}

void removeListener(listener_fn fn, void * ctx) {
    for (size_t i = 0; i < g_listeners.size(); ++i) {
        if (g_listeners[i].fn == fn && g_listeners[i].ctx == ctx) {
            g_listeners.erase(g_listeners.begin() + i);
            return;
        }
    }
}

namespace {

//! foobar2000's own controls. Play after the stop is a start; a seek, a new
//! start or a stop puts everything back to normal running, with no ramp -
//! the DSP's flush does the same on its side.
class retune_transport_watch : public play_callback_static {
public:
    unsigned get_flags() override {
        return flag_on_playback_starting | flag_on_playback_new_track | flag_on_playback_stop
             | flag_on_playback_seek | flag_on_playback_pause;
    }

    void on_playback_starting(play_control::t_track_command, bool) override { normal(); }
    void on_playback_new_track(metadb_handle_ptr) override { notify(); }
    void on_playback_stop(play_control::t_stop_reason) override { normal(); }
    void on_playback_seek(double) override { normal(); }

    void on_playback_pause(bool paused) override {
        if (!paused && g_stopping) {
            // Play pressed: spin up. Not from inside foobar2000's own
            // callback, though, since that may mean a seek.
            fb2k::inMainThread([] {
                if (g_stopping && !flushedStart()) issue(false);
            });
        } else {
            notify();
        }
    }

    void on_playback_edited(metadb_handle_ptr) override {}
    void on_playback_dynamic_info(const file_info &) override {}
    void on_playback_dynamic_info_track(const file_info &) override {}
    void on_playback_time(double) override {}
    void on_volume_change(float) override {}

private:
    static void normal() {
        if (g_stopping) issue(false);
        else notify();
    }
};

static play_callback_static_factory_t<retune_transport_watch> g_retune_transport_watch_factory;

} // anonymous namespace

} // namespace retune_transport
