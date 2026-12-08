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
 *  lookup. At 64 taps that is a few per cent of one 2014 MacBook Air core
 *  at most.
 *
 *  Moving the control glides the ratio rather than stepping it, the way a
 *  platter takes a moment to come up to a new speed, so there is no click and
 *  no sudden jump in pitch.
 *
 *  At 0 % on a whole-sample position the output is the input, copied rather
 *  than filtered, so the DSP sitting in the chain at its default changes
 *  nothing and holds nothing back. Leaving 0 % makes the filter wait for its
 *  half width of look-ahead - at most 40 frames, about a millisecond - which
 *  delays the stream by that much without a gap or a step in it.
 *
 *  No SDK in here, so the tests build without foobar2000.
 * ======================================== */

#ifndef FOO_DSP_RETUNE_CORE_H
#define FOO_DSP_RETUNE_CORE_H

#include <atomic>
#include <stddef.h>
#include <stdint.h>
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

//! The stop and start ramps' ranges, in seconds. A direct-drive deck starts
//! in about 0.7 and coasts down over a few seconds with the power off.
const double kMinStopSeconds  = 0.25, kMaxStopSeconds  = 8.0;
const double kMinStartSeconds = 0.1,  kMaxStartSeconds = 4.0;

//! The shape of both curves, in units of the ramp's length: with u running
//! 0..1 and E = exp(-kRampCurve u),
//!
//!     stop   speed = (1 + c) E - c,          c = 1 / (exp(k) - 1)
//!     start  speed = (1 - E) / (1 - exp(-k))
//!
//! which are the solutions of  dw/dt = -friction - drag * w  (coasting) and
//! dw/dt = torque - drag * w  (the motor, its torque falling off towards
//! speed). At 2 the stop is at half speed after 28 % of its time and spends
//! the rest coming down from there; the start reaches half speed in 16 %.
//! 0 would be the straight line.
const double kRampCurve = 2.0;

//! Speed along each curve, 0..1 of full, at u = 0..1 of the ramp.
double stopCurve(double u);
double startCurve(double u);

struct Params {
    float percent;        //!< speed change, kMinPercent..kMaxPercent; 0 is off
    float stopSeconds;    //!< full speed to standstill, for the stop button
    float startSeconds;   //!< standstill to full speed
    bool  fromTags;       //!< each new track starts at its RETUNE tag's speed

    static Params defaults() {
        Params p;
        p.percent = 0.0f;
        p.stopSeconds = 3.0f;
        p.startSeconds = 0.7f;
        p.fromTags = false;
        return p;
    }

    //! Clamps into range; anything not a number reads as its default.
    void sanitize();

    bool operator==(const Params & o) const {
        return percent == o.percent && stopSeconds == o.stopSeconds
            && startSeconds == o.startSeconds && fromTags == o.fromTags;
    }
    bool operator!=(const Params & o) const { return !(*this == o); }
};

//! In the sample type of the host: float in 32-bit foobar2000, double in
//! 64-bit 2.x. Instantiated for both in retune_core.cpp.
template <typename Sample>
class ResamplerT {
public:
    //! Zero crossings each side of the kernel at unity. 32 puts the
    //! transition band about 3.5 kHz wide at 44.1 kHz with the stopband some
    //! 90 dB down: flat to 19 kHz, -0.2 dB at 20.
    enum { kZeros = 32 };

    //! The largest chunk configure() sizes for. A bigger one is still taken,
    //! but grows the buffers on the audio thread, once.
    enum { kMaxBlock = 8192 };

    //! The most output one process() call makes, in frames, plus twice the
    //! chunk; what more the input held would make comes out of the calls
    //! after. Four blocks: a block at -20 % makes 1.25 of one, so in steady
    //! running it never binds.
    enum { kMaxOut = 4 * kMaxBlock };

    //! Input held at a standstill that configure() makes room for by default,
    //! in seconds: foobar2000's output buffer, 1 s unless changed, plus what a
    //! stop's slow tail leaves held. Past it the buffer grows, once.
    static constexpr double kHoldSeconds = 3.0;
    //! Stopped, input past this much is let go rather than held.
    static constexpr double kMaxHoldSeconds = 20.0;

    ResamplerT();

    //! Gives `out` room for what one process() or drain() of up to kMaxBlock
    //! frames can append, at any ratio and through any ramp, so a caller that
    //! clears it for every chunk never makes it grow. Allocates: call it at
    //! configure time.
    void reserveOutput(std::vector<Sample> & out) const;

    //! Sets the format and starts empty, at `ratio` already rather than
    //! gliding to it. Allocates; everything after it does not, bar a chunk
    //! over kMaxBlock or a standstill holding more than `holdSeconds` of input
    //! (at most kMaxHoldSeconds), each of which grows the buffer once.
    void configure(unsigned channels, double sampleRate, double ratio,
                   double holdSeconds = kHoldSeconds);

    //! The ratio to glide to.
    void setRatio(double ratio);

    //! A seek: forgets the history, the glide and any ramp, and goes back to
    //! `ratio` straight away.
    void reset(double ratio);
    //! The same at the ratio it was last running at, which after a stop is
    //! the full speed the stop came down from.
    void reset() { reset(m_target > 0.0 ? m_target : (m_gainRef > 0.0 ? m_gainRef : 1.0)); }

    //! The turntable's stop and start. `ratio` 0 is the stop: the platter
    //! coasts from `fullSpeed` to a standstill as one does with the motor off,
    //! losing speed fastest at first, while the drag that grows with speed is
    //! strongest, and lingering at the bottom where only the bearing's
    //! friction is left (stopCurve). Any other `ratio` is the start: the motor
    //! pulls it up fast and eases it into speed (startCurve). `seconds` is the
    //! whole journey, standstill to full speed or back; a ramp begun part way
    //! - a stop turned round, say - joins its curve at the current speed and
    //! takes only the rest of that time. The level follows the speed as a
    //! cartridge's does, relative to `fullSpeed`: half speed, half level. At 0
    //! the resampler is stopped: it makes nothing and holds whatever input it
    //! is handed, up to kMaxHoldSeconds of it, until a start plays it out.
    void rampTo(double ratio, double seconds, double fullSpeed);

    //! A seek that lands part way through a stop being cancelled: forgets the
    //! history like reset(), then starts from `speed` - 0 for a standstill -
    //! up to `ratio`, `seconds` being the whole start as in rampTo.
    void startFrom(double speed, double ratio, double seconds);

    bool stopped() const { return m_step == 0.0 && m_rampLeft == 0; }
    bool ramping() const { return m_rampLeft != 0; }
    double speed() const { return m_step; }

    //! Where in the input the next output is centred, in input frames since
    //! the last configure or reset; fractional.
    double position() const {
        return (double)(m_dropped + m_ipos) - (double)m_hwMax + m_frac;
    }
    //! Input frames handed in since the last configure or reset.
    double fed() const { return (double)(m_dropped + m_frames) - (double)m_hwMax; }

    //! `frames` interleaved frames in; whatever output they complete, up to
    //! kMaxOut + 2 `frames` frames, is appended to `out`, interleaved. Returns the frames
    //! appended.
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
    size_t run(size_t limitFrames, size_t maxOut, std::vector<Sample> & out);
    void   discardConsumed();

    unsigned           m_channels;
    double             m_rate;
    double             m_target;    //!< ratio asked for
    double             m_step;      //!< ratio in use; glides to m_target
    double             m_glide;     //!< per-sample glide coefficient
    size_t             m_rampLeft;  //!< output samples left in a ramp; 0 for none
    double             m_rampE;     //!< exp(-k u) along the ramp's curve
    double             m_rampMul;   //!< what m_rampE is multiplied by each output sample
    double             m_rampA;     //!< speed = m_rampA * m_rampE + m_rampB
    double             m_rampB;
    double             m_gainRef;   //!< full speed for the level; 0 for no level change
    size_t             m_ipos;      //!< centre of the next output: whole frames into m_buf
    double             m_frac;      //!< and the fraction past it, 0..1. Kept apart so a
                                    //!< position is exact however the input was chunked
    size_t             m_frames;    //!< frames held in m_buf
    size_t             m_dropped;   //!< frames let go off the front since the last reset
    int                m_hwMax;
    std::vector<Sample> m_buf;      //!< interleaved input history and look-ahead
    std::vector<Sample> m_w;        //!< weights of the outputs being made, side by side
};

typedef ResamplerT<float>  Resampler;
typedef ResamplerT<double> ResamplerD;

// ---------------------------------------------------------------------------
// Where the speakers are
//
// The DSP runs a whole output buffer ahead of what is heard. To cancel a stop
// by flushing that buffer, the seek has to land on the music being heard at
// the press, at the speed the platter is heard turning - neither of which is
// where the DSP itself has got to. The log keeps, for the output the DSP has
// made lately, which input it came from and how fast it was going; looking up
// the output a buffer-length back answers both.

struct LogPoint {
    double out;     //!< output frames made since the log was cleared
    double src;     //!< the input position (ResamplerT::position) there
    double speed;   //!< and the speed
};

class PositionLog {
public:
    //! Enough for 10 s of buffer in chunks of 128 frames at 48 kHz.
    enum { kCapacity = 4096 };

    PositionLog() : m_ring(kCapacity), m_head(0), m_count(0) {}

    void clear() { m_head = 0; m_count = 0; }

    //! A point after the last; `out` must not go backwards. One at the same
    //! `out` as the last replaces it.
    void add(double out, double src, double speed);

    //! The input position and speed at output `out`, interpolated between the
    //! points either side; false when `out` is outside what is kept.
    bool at(double out, double & src, double & speed) const;

    bool last(LogPoint & p) const;
    size_t size() const { return m_count; }

private:
    const LogPoint & get(size_t i) const {   // 0 = oldest
        return m_ring[(m_head + kCapacity - m_count + i) % kCapacity];
    }
    std::vector<LogPoint> m_ring;
    size_t m_head;   //!< where the next point goes
    size_t m_count;
};

//! The seek that cancels a stop with the buffer flushed. foobar2000 reports
//! the position as the decoder's, less the DSP's latency, less the output
//! buffer, all counted as though output and input time were the same, which
//! a varispeed breaks; so the heard input position is
//!
//!     reported + latency + buffer - (fed - src(out - buffer)) / rate
//!
//! with the DSP's own counts `fed` and `out` (the log's last point) taken at
//! the same moment as `latencySeconds`. `bufferSeconds` is the configured
//! length, which the buffer is at whenever playback is keeping it full. False
//! if the log does not reach that far back, or the answer is not plausible.
bool cancelPoint(const PositionLog & log, double rate, double fed, double latencySeconds,
                 double reportedSeconds, double bufferSeconds,
                 double & seekSeconds, double & speed);

//! The log as the transport shares it: written by the DSP on the audio thread
//! a chunk at a time, read on the main thread at a press. No lock: a write is
//! a few relaxed atomic stores between two counts of a sequence number, and
//! never waits, allocates or calls the system; a read copies the whole log out
//! and tries again if a write landed meanwhile.
//!
//! The last DSP to reset() owns it and the others' add() is ignored. Two DSPs
//! writing at once - a converter running the chain on another thread - are
//! kept apart by a flag: an add() that finds another write under way drops
//! its point rather than wait; reset() and gone(), once per format or seek,
//! wait the few stores it takes.
class SharedLog {
public:
    enum { kCapacity = PositionLog::kCapacity };

    SharedLog();

    // -- the audio thread --
    void reset(const void * owner, double rate);
    void add(const void * owner, double out, double src, double speed,
             double fed, double latencySeconds);
    void gone(const void * owner);

    // -- the main thread --
    //! A consistent copy into `log` (sized already: no allocation), with the
    //! rate and the DSP's counts as of its last point. False with no owner,
    //! or if a write landed during each of `tries` copies.
    bool snapshot(PositionLog & log, double & rate, double & fed, double & latencySeconds,
                  int tries = 16) const;

    //! Snapshots that a write spoiled, since construction.
    unsigned retries() const { return m_retries.load(std::memory_order_relaxed); }

private:
    bool enter(bool wait);
    void leave() { m_writing.store(false, std::memory_order_release); }
    void beginWrite();
    void endWrite();

    struct Slot { std::atomic<double> out, src, speed; };
    Slot                      m_ring[kCapacity];
    std::atomic<uint32_t>     m_seq;       //!< odd while a write is under way
    std::atomic<bool>         m_writing;   //!< one writer at a time
    std::atomic<const void *> m_owner;
    std::atomic<double>       m_rate, m_fed, m_latency;
    std::atomic<size_t>       m_head, m_count;
    mutable std::atomic<unsigned> m_retries;
};

//! The newest value one thread posts for another to pick up: a triple buffer,
//! so neither side takes a lock or waits, and the reader never sees a value
//! half written. One writer at a time and one reader; a caller with several
//! writers serialises them on its own side. For the DSP's settings, which
//! apply_preset posts from the main thread and on_chunk takes.
template <typename T>
class Mailbox {
public:
    explicit Mailbox(const T & v = T()) : m_middle(1u), m_back(2u), m_front(0u) {
        m_slot[0] = m_slot[1] = m_slot[2] = v;
    }

    //! The writer's side: `v` becomes the newest.
    void post(const T & v) {
        m_slot[m_back] = v;
        m_back = m_middle.exchange(m_back | kFresh, std::memory_order_acq_rel) & kIndex;
    }

    //! The reader's side: the newest value in `out`, and true if it arrived
    //! since the last take().
    bool take(T & out) {
        bool fresh = false;
        if (m_middle.load(std::memory_order_relaxed) & kFresh) {
            m_front = m_middle.exchange(m_front, std::memory_order_acq_rel) & kIndex;
            fresh = true;
        }
        out = m_slot[m_front];
        return fresh;
    }

private:
    enum : unsigned { kIndex = 3u, kFresh = 4u };
    T                     m_slot[3];
    std::atomic<unsigned> m_middle;   //!< the slot between, and whether it is newer than the front
    unsigned              m_back;     //!< the writer's
    unsigned              m_front;    //!< the reader's
};

//! The hand-off from a press on the main thread to the DSP's flush that its
//! seek causes: which command it is for, the speed to spin up from, and until
//! when it holds. One atomic word: post() stores it, take() exchanges it.
class ResumeSlot {
public:
    ResumeSlot() : m_word(0), m_until(0.0) {}

    //! The main thread: a start for command `seq` from `speed`, good until
    //! `until` (steady seconds). Replaces any not yet taken.
    void post(uint32_t seq, double speed, double until);

    //! The audio thread: true once per post, with its speed, if it is for
    //! `currentSeq` and `now` is not past its time. Taken either way.
    bool take(uint32_t currentSeq, double now, double & speed);

private:
    std::atomic<uint64_t> m_word;   //!< valid bit, 31 bits of seq, the speed as a float; 0 for none
    std::atomic<double>   m_until;
};

// ---------------------------------------------------------------------------
// Onto a key
//
// A track tagged by foo_rubato carries its key (KEY, or the container's key slot)
// and TUNING, the cents from A=440 its pitches sit at. Dm at -34 cents is a
// D minor 34 cents flat; +34 cents of speed puts it on Dm, -66 cents on C#m.
// Those two are the nearest keys either way, one a speed-up and one a
// slow-down, and are what the panel offers.
// ---------------------------------------------------------------------------

//! A key name as taggers write it: a letter, an optional sharp or flat (#, b,
//! or the Unicode signs) and an optional minor mark (m, min, minor; maj or
//! major for major), case-insensitive past the letter; or Camelot (8A, 8B)
//! or Open Key (1m, 1d). `root` is the pitch class, C = 0.
bool parseKey(const char * utf8, int & root, bool & minor);

//! TUNING: cents from A=440, a comma working as the point; a value in hertz
//! ("432 Hz", or a bare number from 400 to 480) is taken as A at that pitch.
//! False for anything else or past ±1200 cents.
bool parseTuning(const char * utf8, double & centsOut);

//! The name a key is written as here, the spelling foo_rubato uses: Db, Eb, F#,
//! Ab, Bb majors; C#m, Ebm, F#m, G#m, Bbm minors.
const char * keyName(int root, bool minor);

//! One setting that lands the track on a key.
struct KeyStep {
    double cents = 0;       //!< the pitch change, from the track's own speed
    double percent = 0;     //!< the same as the control's setting
    int    root = 0;        //!< the key it lands on
    bool   minor = false;
    bool   a435 = false;    //!< on the key at A=435 rather than A=440
};

//! A=435 against A=440, in cents: -19.79.
double a435Cents();

//! The year in a date tag, or 0: the first four digits in a row from 1800 to
//! 2099, so "1941", "1941-03-12" and "12/03/1941" all give 1941 (foo_rubato's
//! rule).
int yearOfTag(const char * utf8);

//! foo_rubato's share of tango sides still cut at A=435 in `year`, from
//! TangoTunes' hand-set transfer pitches: 0.75 before 1939, falling through
//! the 1939-1944 changeover, 0 from 1945. -1 for an unknown year or 1976 on.
double eraP435(int year);

//! Which A a transfer measured `tuningCents` from A=440 was most likely cut
//! at, as foo_rubato ranks it: the nearest correction, with the year's odds
//! worth up to 45 cents of distance. True for A=435. False - A=440 - for an
//! unknown year, 1945 on, or no A=435 correction within 60 cents.
bool eraA435(double tuningCents, int year);

//! The nearest key above the track's pitch and the nearest below, as
//! settings of the control. A step under half a cent counts as already there,
//! so a track within half a cent of its key gets the semitone either side.
//! `a435` puts the keys at A=435 instead of A=440. False if either is out of
//! the control's range, which only a TUNING far outside ±50 cents could make.
bool keySteps(int root, bool minor, double tuningCents, KeyStep & up, KeyStep & down,
              bool a435 = false);

// ---------------------------------------------------------------------------
// Retune based on tags
//
// foo_rubato writes the correction the user picked as RETUNE: "-1.72% to A=440",
// or "-3.95% to A=440 (key Ab to G)" where it moves the track into the next
// key. With "Retune based on tags" on, each new track starts at that speed.
// ---------------------------------------------------------------------------

//! Corrections smaller than this are left alone: the track plays as it is.
const double kTagMinPercent = 1.0;

//! The speed at the head of a RETUNE tag: a signed number (a comma working as
//! the point, U+2212 as a minus) and a % sign, whatever follows. False for
//! anything else.
bool parseRetuneTag(const char * utf8, double & percentOut);

//! The speed a track starts at from its RETUNE tag: the tag's, or 0 where
//! there is none, it is under kTagMinPercent either way, or out of range.
double tagPercent(const char * retuneTag);

} // namespace retune

#endif // FOO_DSP_RETUNE_CORE_H
