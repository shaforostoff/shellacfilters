/* ========================================
 *  foo_dsp_retune - DSP core
 *
 *  Varispeed: the record turning faster or slower, so speed and pitch move
 *  together. +1 % plays one per cent faster and about 17 cents sharper; there
 *  is no time stretching and nothing that would want it.
 *
 *  What that is in signal terms is resampling at a ratio that the user moves
 *  while it plays. Each output sample is the input evaluated at a fractional
 *  position by a Kaiser-windowed sinc, and the position advances by the ratio
 *  per output sample. Speeding up squeezes the spectrum upwards, so above
 *  unity the kernel's cutoff comes down with the ratio and what would fold
 *  back over Nyquist is filtered out first; slowing down needs no such care.
 *
 *  The kernel is looked up rather than evaluated - a table of one side of it
 *  at 256 points per zero crossing, interpolated linearly - and the weights
 *  are worked out once per output sample and shared by every channel, so a
 *  stereo stream costs about one multiply-add per tap per channel plus the
 *  lookup. At 48 taps that is a few per cent of one 2014 MacBook Air core
 *  at most.
 *
 *  Moving the control glides the ratio rather than stepping it, the way a
 *  platter takes a moment to come up to a new speed, so there is no click and
 *  no sudden jump in pitch.
 *
 *  At 0 % on a whole-sample position the output is the input, copied rather
 *  than filtered, so the DSP sitting in the chain at its default changes
 *  nothing and holds nothing back. Leaving 0 % makes the filter wait for its
 *  half width of look-ahead - at most 30 frames, under a millisecond - which
 *  delays the stream by that much without a gap or a step in it.
 *
 *  No SDK in here, so the tests build without foobar2000.
 * ======================================== */

#ifndef FOO_DSP_RETUNE_CORE_H
#define FOO_DSP_RETUNE_CORE_H

#include <stddef.h>
#include <vector>

namespace retune {

//! The control's range, in per cent of speed. Twenty either way is past any
//! speed error a record could plausibly have - 78s were cut anywhere from 70
//! to 82 rpm, which is -10 % to +5 % against 78 - and wide enough for the
//! turntable's ±8 and ±16 % pitch ranges with room left over.
const double kMinPercent = -20.0;
const double kMaxPercent =  20.0;

//! Speed ratio for a setting: +2 % is 1.02.
double ratioOfPercent(double percent);

//! The pitch change a setting makes, in cents: 1200 log2(ratio).
double centsOfPercent(double percent);

//! The inverse, for stepping the control in whole cents.
double percentOfCents(double cents);

//! What was typed into a field, UTF-8. `centsField` says what a bare number
//! means; a % suffix makes it per cent and c, ct, cent, cents or the cent
//! sign make it cents, whichever field it was typed in. A comma works as the
//! decimal point and U+2212 as a minus; spaces are ignored. False for
//! anything that is not one plain number. Not clamped.
bool parseValue(const char * utf8, bool centsField, double & percentOut);

struct Params {
    float percent;   //!< speed change, kMinPercent..kMaxPercent; 0 is off

    static Params defaults() { Params p; p.percent = 0.0f; return p; }

    //! Clamps into range; anything not a number reads as 0.
    void sanitize();

    bool operator==(const Params & o) const { return percent == o.percent; }
    bool operator!=(const Params & o) const { return !(*this == o); }
};

//! In the sample type of the host: float in 32-bit foobar2000, double in
//! 64-bit 2.x. Instantiated for both in retune_core.cpp.
template <typename Sample>
class ResamplerT {
public:
    //! Zero crossings each side of the kernel at unity. 24 puts the
    //! transition band about 4 kHz wide at 44.1 kHz with the stopband some
    //! 70 dB down, which is to say the passband runs to about 19 kHz.
    enum { kZeros = 24 };

    ResamplerT();

    //! Sets the format and starts empty, at `ratio` already rather than
    //! gliding to it. Allocates; everything after it does not, bar the
    //! buffers growing to the largest chunk they have been handed.
    void configure(unsigned channels, double sampleRate, double ratio);

    //! The ratio to glide to.
    void setRatio(double ratio);

    //! A seek: forgets the history and the glide, keeps the ratio.
    void reset();

    //! `frames` interleaved frames in; whatever output they complete is
    //! appended to `out`, interleaved. Returns the frames appended.
    size_t process(const Sample * in, size_t frames, std::vector<Sample> & out);

    //! End of the stream: emits what is still held, up to the last input
    //! frame, as though silence followed it, then resets.
    size_t drain(std::vector<Sample> & out);

    //! What is held and not yet out, in output frames.
    double latencyFrames() const;

    unsigned channels() const { return m_channels; }
    double   ratio() const    { return m_target; }
    bool     gliding() const  { return m_step != m_target; }

    //! The largest half width any ratio in range needs, in input frames.
    static int maxHalfWidth();

private:
    size_t run(size_t limitFrames, std::vector<Sample> & out);
    void   discardConsumed();

    unsigned           m_channels;
    double             m_rate;
    double             m_target;    //!< ratio asked for
    double             m_step;      //!< ratio in use; glides to m_target
    double             m_glide;     //!< per-sample glide coefficient
    size_t             m_ipos;      //!< centre of the next output: whole frames into m_buf
    double             m_frac;      //!< and the fraction past it, 0..1. Kept apart so a
                                    //!< position is exact however the input was chunked
    size_t             m_frames;    //!< frames held in m_buf
    int                m_hwMax;
    std::vector<Sample> m_buf;      //!< interleaved input history and look-ahead
    std::vector<Sample> m_w;        //!< this output's weights
};

typedef ResamplerT<float>  Resampler;
typedef ResamplerT<double> ResamplerD;

} // namespace retune

#endif // FOO_DSP_RETUNE_CORE_H
