/* ========================================
 *  foo_dsp_retune - the Retune output
 *
 *  The DSP runs a whole output buffer ahead of the speakers, so with a long
 *  buffer (Preferences / Output) the control and the stop button are heard
 *  that long after they are touched. The cure is to change the speed after
 *  the buffer instead of before it, which a DSP cannot do and an output can.
 *
 *  So this registers an output, Retune, with one device for every device of
 *  every other output: "Retune > WASAPI (shared) : Speakers" and so on.
 *  Picked in Preferences / Output, it opens the real device behind it with a
 *  short buffer of its own (kInnerSeconds) and keeps foobar2000's long one
 *  itself, as music not yet resampled. The speed is applied as that music
 *  leaves for the device, so a drag or a stop is heard in about a tenth of a
 *  second, whatever the buffer, and the long buffer still rides out a busy
 *  disk.
 *
 *  While it is open the DSP stands aside and passes everything through: the
 *  setting is still the DSP's, read from the chain, but the work is the
 *  output's. Retune does not have to be in the chain for the output to work:
 *  without it the speed stays at 0 %, and the stop button still works.
 *
 *  A stop needs no seek with it: at a standstill it stops taking music from
 *  its queue and plays silence, so the queue fills and foobar2000 waits, and
 *  a start carries on from the very next sample.
 * ======================================== */

#ifndef FOO_DSP_RETUNE_OUTPUT_H
#define FOO_DSP_RETUNE_OUTPUT_H

namespace retune_output {

//! The buffer the real device behind it is opened with, and so about how long
//! a change takes to be heard.
const double kInnerSeconds = 0.1;

//! A Retune output is open: it applies the speed and the stop, and the DSP
//! passes everything through. Any thread.
bool active();

} // namespace retune_output

#endif // FOO_DSP_RETUNE_OUTPUT_H
