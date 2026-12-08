/* ========================================
 *  foo_dsp_retune - the stop button
 *
 *  A turntable's stop and start: the panel's button brings the speed down to
 *  nothing over the stop time and pauses playback once that has been heard;
 *  pressing it again, or foobar2000's own play or pause, spins it back up
 *  from where it stopped, with nothing skipped. Pressed during the stop, it
 *  turns round and spins up from the speed it had got to.
 *
 *  The ramp itself is the DSP's (dsp_retune.cpp, Resampler::rampTo). What
 *  lives here is the half on the main thread: the command the DSP picks up,
 *  and the pause that follows. The DSP runs a buffer ahead of what is heard -
 *  foobar2000's output buffer, Preferences / Output - and a stop never
 *  flushes it, so the stop is heard that much after the press, and the pause
 *  is issued that much after the DSP reports standstill. The time between is
 *  silence, so a pause that lands a little late costs nothing.
 *
 *  Undoing a stop is different: with a long buffer, waiting it out means a
 *  cancel heard after the record has already stopped, and a start that plays
 *  a buffer of silence first. So above kFlushAboveSeconds of buffer, a cancel
 *  or start seeks to the music being heard (retune::cancelPoint), which
 *  empties the buffer, and the DSP's flush spins up from the speed that was
 *  heard. The seek's own fade (Preferences / Output / Fading) makes a short
 *  dip mid-stop, and nothing at all from a standstill. Below that, or on a
 *  stream that cannot seek, the command simply waits its turn.
 *
 *  With the Retune output open (retune_output.h) none of that is needed: the
 *  speed is applied after the buffer, so commands are heard at once, nothing
 *  seeks, and the pause follows the standstill by the device's short buffer.
 *
 *  One command for the whole process, as there is one playback chain. A
 *  converter running the same chain at the time would follow it too.
 * ======================================== */

#ifndef FOO_DSP_RETUNE_TRANSPORT_H
#define FOO_DSP_RETUNE_TRANSPORT_H

#include <stdint.h>

namespace retune_transport {

//! Buffers shorter than this are short enough to wait out.
const double kFlushAboveSeconds = 0.3;

// -- read and written by the DSP, on the audio thread --------------------------

//! The current command, packed: a sequence number that goes up with every
//! press, and whether it asks for a stop.
uint32_t command();
inline uint32_t seqOf(uint32_t cmd)  { return cmd >> 1; }
inline bool     stopOf(uint32_t cmd) { return (cmd & 1u) != 0; }

//! The DSP has come to a standstill for command `seq`.
void reportStopped(uint32_t seq);

//! Where the speakers are, for a cancel that flushes: the DSP tells the log
//! when it starts counting afresh (a format, a seek), after every chunk how
//! much output it has made, from where in the input and at what speed, and
//! when it goes. `owner` is the DSP instance; the last to start counting owns
//! the log. No lock and no allocation (retune::SharedLog): the press on the
//! main thread copies the log out and never holds up the audio thread.
void logReset(const void * owner, double rate);
void logChunk(const void * owner, double out, double src, double speed,
              double fed, double latencySeconds);
void logGone(const void * owner);

//! Called from the DSP's flush: true, with the speed to spin up from, when
//! the flush is the seek of a flushed cancel rather than one of the user's.
//! One atomic exchange (retune::ResumeSlot).
bool takeResume(double & speed);

//! foobar2000's output buffer, Preferences / Output, in seconds (0.05..10).
//! Asks the core: for the DSP's configure at a format change, not per chunk.
double outputBufferSeconds();

// -- the main thread ------------------------------------------------------------

//! Whether the button reads Start: a stop has been asked for and not yet
//! undone (ramping down, stopped, or paused by it), or nothing is playing, or
//! playback is paused. Pressed then, it spins the record up - from the stop,
//! or from a standstill, starting or unpausing playback.
bool stopping();

//! Whether the button can do anything. Always: there is either something to
//! stop or something to start.
bool available();

//! The button.
void toggle();

//! Told whenever stopping() or available() may have changed. Main thread.
typedef void (*listener_fn)(void * ctx);
void addListener(listener_fn fn, void * ctx);
void removeListener(listener_fn fn, void * ctx);

} // namespace retune_transport

#endif // FOO_DSP_RETUNE_TRANSPORT_H
