/* ========================================
 *  foo_dsp_paraeq - room calibration for the Reverb cut band
 *
 *  What it is for. A room that rings at one frequency makes every record sound
 *  as if it had more reverb than it has, and the Reverb cut band is the tool
 *  for taking that frequency down. Which frequency it is depends on the room,
 *  so it is measured there: music plays through the equaliser, a microphone
 *  - a USB one, or a phone streaming through a virtual input device - is
 *  carried slowly through the middle of the room for a minute or two, and the
 *  two are compared.
 *
 *  What is compared. The equaliser's own output, not the file, so the room is
 *  measured as it is being fed: a setting already on the Reverb cut band does
 *  not hide the bump it is cutting, and applying the suggestion twice gives the
 *  same suggestion. foobar2000 runs its DSP chain up to ten seconds ahead of
 *  what is heard, so the output is kept for kHistorySec and each stretch of
 *  microphone signal is looked for in all of it rather than at a guessed
 *  delay. That search runs per block, which also absorbs what a phone over
 *  Wi-Fi does to timing: drift, jitter and the odd resync each cost a block at
 *  most.
 *
 *  What is measured. The power response, microphone over output, per
 *  frequency, summed over every block that was found in the output. Power and
 *  not a complex transfer function, because the microphone is moving: the
 *  phase at one spot means nothing at the next, while the energy average over
 *  the walk is what a listener anywhere in the room hears. It includes the
 *  reverberant tail, which is the point - a mode that rings long collects
 *  more energy than its neighbours and shows up as a bump.
 *
 *  What is suggested. A phone microphone has no calibration, and loudspeakers
 *  are not flat, so the absolute curve is not trusted - only its shape. The
 *  response is smoothed to a sixth of an octave and bumps are found above a
 *  broad trend (Hann, two octaves either side, bumps weighted down). Each
 *  bump is then fitted, two octaves either side, with a bell plus a quadratic
 *  in log frequency for the loudspeaker and microphone; the bell's centre,
 *  Q and gain are the suggestion, since a bell is what will cancel it. Only
 *  the Reverb cut band's range, 200 Hz to 3 kHz, is ever suggested.
 *
 *  When the measurement cannot tell which bump is the main one - a runner-up
 *  nearly as tall, or the two halves of the walk pointing at different
 *  frequencies - it says so and offers up to three, to be chosen by ear.
 *
 *  The block that cannot be matched is dropped: talking, a door, a pause in
 *  playback, a burst of network trouble. Nothing is assumed about the
 *  microphone's sample rate, its channel count or its clock.
 *
 *  No foobar2000 or Win32 dependency, so the tests can drive it with
 *  synthetic rooms.
 * ======================================== */

#ifndef PARAEQ_CALIBRATE_H
#define PARAEQ_CALIBRATE_H

#include <stddef.h>
#include <stdint.h>

#include <algorithm>
#include <atomic>
#include <vector>

namespace paraeq_calib {

//! Both streams are brought to this rate before anything else. The Reverb cut
//! band stops at 3 kHz and the resampler passes 0.45 of the rate, 3.6 kHz, so
//! nothing the suggestion can use is lost, and a 20-second search costs a
//! 2^18-point transform rather than a 2^21-point one.
const double kRate = 8000.0;

//! How much of the equaliser's output is kept to search. foobar2000's output
//! buffer can be ten seconds long; on top of that come a block of microphone
//! signal, the device's latency and a phone's network delay. Twenty seconds
//! covers all of them with room to spare, at 640 KB. A host that knows its
//! buffer can ask for more, up to kMaxHistorySec, which is what the search
//! transform holds with a block beside it.
const double kHistorySec = 20.0;
const double kMaxHistorySec = 30.0;

//! History for a host whose output buffer is `bufferSec` long: the buffer
//! plus eight seconds for the block, the device and a phone's network, never
//! less than kHistorySec nor more than kMaxHistorySec.
inline double historyFor(double bufferSec)
{
    const double h = bufferSec + 8.0;
    return h < kHistorySec ? kHistorySec : (h > kMaxHistorySec ? kMaxHistorySec : h);
}

enum {
    //! Microphone samples per match, 2.05 s. Long enough that music finds
    //! itself unambiguously in twenty seconds of output, short enough that a
    //! walking listener is in one place for it and that clock drift inside it
    //! is a fraction of a sample.
    kBlock = 16384,

    //! Spectral frame and hop, 256 ms and 128 ms. 3.9 Hz bins, so a sixth of
    //! an octave at 200 Hz still spans six of them.
    kFrame = 2048,
    kHop   = 1024,
    kBins  = kFrame / 2 + 1,

    //! log2 of the search transform: history plus one block, rounded up.
    kCorrOrder = 18,

    //! Points per octave of the response grid.
    kGridPerOctave = 48,

    //! Up to this many bumps are reported, largest first.
    kMaxPeaks = 3
};

const double kGridLoHz = 100.0;     //!< response grid, bottom
const double kGridHiHz = 3400.0;    //!< and top, below the resampler's edge
const double kSearchLoHz = 200.0;   //!< where a suggestion may land: the
const double kSearchHiHz = 3000.0;  //!< Reverb cut band's frequency range

//! Matched audio before a suggestion is offered. Ten blocks is about twenty
//! seconds, which is a few positions in the room.
const int kMinBlocks = 10;

//! And before it is called settled, a minute.
const int kSettledBlocks = 30;

//! A block is taken as found when the search peak stands this far above the
//! search's own RMS. Unrelated audio peaks at about 5 over 150 000 lags, but
//! an input that has gone quiet - a muted device, a stalled phone stream -
//! has been seen to reach 12 on whitened noise; real matches through a USB
//! loop and through a simulated room score 30 to 130.
const double kMinConfidence = 15.0;

//! A phone in a hall with several loudspeakers hears each block blurred:
//! arrivals tens of milliseconds apart, its own processing, clipping. A
//! recording of a milonga, against the very file the DJ played, peaked at the
//! right delay in most blocks, but at 7 to 11, never 15. So weaker peaks
//! vote: kMinVotes of them at or above kVoteConfidence, within kTrackSec of
//! each other, fix the delay, and then a block whose peak within kTrackSec
//! of it reaches kTrackConfidence is taken. Chance peaks land anywhere in
//! many seconds of lags, so they do not agree; and over a window of a
//! thousand lags, chance seldom reaches 5.
const double kVoteConfidence  = 7.0;
const double kTrackConfidence = 6.0;    //!< lower lets in blocks that are mostly crowd, and they hide the bump
const double kTrackSec        = 0.06;   //!< walking about, and clocks drifting
const int    kMinVotes        = 3;
const int    kMaxVotes        = 32;     //!< the latest; a seek or a new buffer moves the delay

//! In a loud room most blocks never reach even a vote: a crowd as loud as the
//! music leaves the right delay a little above chance, block after block, and
//! chance somewhere else each time. So the blocks' correlations are also added
//! up, squared, in bins of kEvidenceBin samples, each keeping its highest. The
//! sum forgets with kEvidenceKeep a block, which is about the last ten, so that
//! a delay that has moved is let go of. Three bins together have to stand
//! kMinEvidence deviations over the rest, over kMinEvidenceBlocks or more.
const int    kEvidenceBin       = 32;     //!< 4 ms: a step or two of the walk
const double kEvidenceKeep      = 0.9;
const double kEvidenceCap       = 64.0;   //!< of one block: eight times its RMS, so none decides alone
const double kMinEvidence       = 12.0;
const int    kMinEvidenceBlocks = 4;

//! A microphone block quieter than this is not searched at all: it is a
//! stalled or muted input, not a room.
const double kMinMicDb = -80.0;

//! A bump smaller than this is not offered as a cut. A cabled loop, which is
//! flat, shows bumps up to about 2 dB from the music alone; a room resonance
//! worth taking out stands well above that.
const double kMinSuggestDb = 3.0;

//! With the noise taken out, a bump has to stand this many of its own standard
//! deviations tall. In simulated halls with the crowd 6 dB over the music, real
//! +8 dB bumps stood at 4.8 or more and chance ones at 3.1 or less.
const double kMinSteady = 4.0;

//! A bump whose height another walk may change by this much of itself,
//! repeatDb() over heightDb, is held back. In minutes cut out of thirteen songs
//! in three halls, bumps under 0.6 were mostly gone from the rest of the song
//! one time in twelve, those over 1.2 four times in ten.
const double kMaxRepeat = 0.8;

//! Unsure, and offering several frequencies, when the runner-up bump is at
//! least this fraction of the tallest one's height...
const double kAmbiguousRatio = 0.75;

//! ...or when either half of the walk, measured on its own, puts its tallest
//! bump further than this from the whole walk's, in octaves.
const double kAgreeOctaves = 1.0 / 6.0;

//! Streaming windowed-sinc resampler from any rate to kRate. An output point
//! between two of the table's phases is read off the line between them, so any
//! ratio will do, 44.1 to 8 or a phone's 47 998.6 to 8.
class Resampler {
public:
    void   reset(double inRate);
    double inRate() const { return m_in; }

    //! Appends what `in` completes to `out`. Output lags input by the kernel's
    //! half-width, a few milliseconds, the same for both streams.
    void process(const float * in, size_t n, std::vector<float> & out);

private:
    double m_in   = 0.0;
    double m_step = 1.0;    //!< input samples per output sample
    int    m_side = 0;      //!< input samples either side of an output point
    int    m_phases = 0;    //!< output points the table has between two of them
    double m_pos  = 0.0;    //!< next output, in m_buf's coordinates
    std::vector<float> m_buf;
    std::vector<float> m_table;     //!< 2 * m_side taps a phase, m_phases + 1 of them
};

//! Radix-2 complex FFT, unscaled in both directions, of any power of two from
//! 4 to what init() was given. Single precision: the microphone is the limit.
class Fft {
public:
    void   init(unsigned order);
    void   run(float * re, float * im, size_t n, bool inverse) const;

private:
    void   pass(float * re, float * im, size_t n) const;

    std::vector<float> m_cos, m_sin;    //!< the turns of a pass of 2h points, from h on
};

//! One bump in the response, as Reverb cut settings.
struct Peak {
    double frequency = 0.0;    //!< Hz
    double q         = 1.0;    //!< as the band's Q control means it
    double gainDb    = 0.0;    //!< the suggested setting, negative
    double heightDb  = 0.0;    //!< how far the bump stands above the trend
    double heightSd  = 0.0;    //!< how much heightDb and the frequency, in octaves, would
    double octaveSd  = 0.0;    //!< change from one such walk to another, no less than either
                               //!< half of this one is off; 0 if not worked out
};

//! How far another walk like this one might put a bump, either way: two
//! standard deviations. Not how true it is: what every walk gets wrong alike,
//! such as a crowd that is not ignored, does not show in it.
inline double repeatHz(const Peak & p)
{
    return p.frequency * std::max(0.01, 2.0 * 0.693 * p.octaveSd);     // a grid step is 1.4%
}
inline double repeatDb(const Peak & p) { return std::max(0.1, 2.0 * p.heightSd); }

struct Result {
    int    blocks      = 0;      //!< microphone blocks analysed
    int    matched     = 0;      //!< of which found in the output
    double lagSec      = -1.0;   //!< last match: output written to heard
    double confidence  = 0.0;    //!< last block's search peak over RMS
    double lockedLagSec = -1.0;  //!< the delay the blocks agree on, -1 before they do
    int    agreeing    = 0;      //!< recent blocks that agree on it
    double micDb       = -200.0; //!< last block, RMS dBFS
    double outDb       = -200.0;
    bool   micClipped  = false;  //!< last block reached full scale

    //! The response, once there is enough of it. responseDb is microphone
    //! over output; trendDb is its broad trend. Both are shifted so that
    //! the trend averages 0 dB over the search range, since only the shape
    //! means anything.
    std::vector<double> frequency;
    std::vector<double> responseDb;
    std::vector<double> trendDb;

    //! Every bump found, tallest first.
    int  peaks = 0;
    Peak peak[kMaxPeaks];

    //! A bump tall enough to suggest was left out for not being steady enough
    //! yet, or, with setSeparate(), the noise hides the room altogether.
    bool unsteady = false;

    //! Such a bump could turn out to be the main one.
    bool contested = false;

    //! What is offered as the Reverb cut. One option when the measurement is
    //! sure of the main bump; when it is not, up to three, the tallest first,
    //! to be tried by ear. All between kSearchLoHz and kSearchHiHz.
    bool sure = true;
    int  options = 0;
    Peak option[kMaxPeaks];

    //! The suggestion would come out much the same from more walking: a minute
    //! of it is in, which is a fair part of the room, no bump held back
    //! rivals the main one, and that repeats within a twelfth of an octave and 1.5 dB.
    bool settled() const
    {
        return ready() && sure && !contested && matched >= kSettledBlocks && option[0].octaveSd <= 1.0 / 24.0
            && repeatDb(option[0]) <= 1.5;
    }

    bool ready() const
    {
        return matched >= kMinBlocks && options > 0 && option[0].heightDb >= kMinSuggestDb;
    }
};

//! What is kept of a matched block, 38 KB: its two normalised spectra, kBins
//! each, so the two halves of the walk can be measured apart, and its band
//! powers frame by frame, for fitRoom(). Each block holds its own, so a long
//! walk never moves what it has.
struct Block {
    std::vector<float> spectra, frames;
};

class Analyzer {
public:
    //! `historySec`: how much output to keep, see historyFor().
    explicit Analyzer(double historySec = kHistorySec);

    //! Drops the measurement and keeps the output history, so a new one can
    //! start straight away.
    void resetMeasurement();

    //! The equaliser's output, mono. A rate change restarts the resampler
    //! and nothing else: the history is at kRate whatever came in.
    void feedOutput(const float * mono, size_t n, double rate);

    //! The microphone, mono. Returns true when at least one block completed.
    bool feedMic(const float * mono, size_t n, double rate);

    const Result & result() const { return m_result; }

    //! Seconds of output held, up to the history asked for.
    double historySec() const;

    //! Restart the history too, e.g. after a long gap in the output.
    void resetAll();

    //! The shortest delay a match may have, output written to heard. A host
    //! whose output buffer stays full - foobar2000 in steady playback - never
    //! plays its DSP's output sooner than the buffer length, so a shorter
    //! match is a false one. Set it a little under the buffer: just after a
    //! seek the buffer is still refilling and the true delay is shorter, and
    //! those blocks are better lost than matched wrongly.
    void setMinLag(double sec) { m_minLagSec = sec > 0.0 ? sec : 0.0; }

    //! Leave what does not follow the output - a crowd, a fan - out of the
    //! measurement, see fitRoom() in the .cpp, rather than take all the
    //! microphone hears for the room. Takes effect on what has been measured
    //! already: every block is kept in the form this needs.
    void setSeparate(bool on);
    bool separate() const { return m_separate; }

private:
    void analyseBlock();
    long evidenceLag(size_t dLo, size_t dHi, double rms);
    void updateResponse();
    void keepFrames(size_t best, std::vector<float> & frames);

    Resampler m_outRs, m_micRs;
    std::vector<float> m_scratch;

    double m_minLagSec = 0.0;
    std::vector<float> m_hist;   //!< ring, the history at kRate
    size_t   m_histPos   = 0;    //!< next write
    uint64_t m_histTotal = 0;

    std::vector<float> m_mic;    //!< the block being collected
    float m_micPeak = 0.0f;
    std::vector<long> m_votes;   //!< delays, in samples, of blocks that voted

    std::vector<double> m_evidence;     //!< by delay, kEvidenceBin samples each
    int m_evidenceBlocks = 0;
    std::vector<double> m_evidenceSum;  //!< scratch

    Fft m_fft;
    std::vector<float> m_re, m_im;
    std::vector<float> m_window;

    std::vector<double> m_sxx, m_syy;   //!< kBins, summed over matched blocks

    std::vector<Block> m_blocks;        //!< the matched ones, in order
    bool m_separate = false;

    Result m_result;
};

// ---------------------------------------------------------------------------
// The tap: how the playback thread hands its output to a calibration
// ---------------------------------------------------------------------------

//! Process-wide, because the DSP instance and the window that measures are
//! made by different parts of foobar2000 and do not know about each other.
//! Closed, it costs the playback thread one relaxed atomic load per chunk.
//! Open, a copy into a ring: no lock and no allocation on the playback side,
//! so a host whose render thread is real-time can push from it. The ring is
//! static, 2^20 samples, 22 s at 48 kHz; what the drain has not taken by then
//! is lost, the oldest first. One push at a time: a push that finds another
//! one under way - a second equaliser, in a converter on another thread -
//! drops its chunk rather than wait.
namespace tap {

extern std::atomic<int> g_open;

//! Reference counted: the window opens it and closes it. The first open
//! drops whatever was left over from the last one.
void open();
void close();

inline bool active() { return g_open.load(std::memory_order_relaxed) > 0; }

struct Segment {
    unsigned rate = 0;
    std::vector<float> samples;
};

//! The playback thread's side: wait-free, allocation-free.
void pushMono(const float * mono, size_t n, unsigned rate);

//! Moves everything pushed since the last drain into `out`, oldest first, a
//! Segment per stretch at one rate. Any thread; drains are serialised.
void drain(std::vector<Segment> & out);

//! Interleaved, any sample type, any channel count: averaged to mono.
//! Allocation-free too: the mono mix goes through a buffer on the stack.
template<typename Sample>
void push(const Sample * interleaved, size_t frames, unsigned channels, unsigned rate)
{
    if (channels == 0 || rate == 0) return;
    float buf[1024];
    const float scale = 1.0f / (float)channels;
    while (frames > 0) {
        const size_t n = frames < 1024 ? frames : 1024;
        for (size_t i = 0; i < n; ++i) {
            float s = 0.0f;
            for (unsigned c = 0; c < channels; ++c) s += (float)interleaved[i * channels + c];
            buf[i] = s * scale;
        }
        pushMono(buf, n, rate);
        interleaved += n * channels;
        frames -= n;
    }
}

} // namespace tap

} // namespace paraeq_calib

#endif // PARAEQ_CALIBRATE_H
