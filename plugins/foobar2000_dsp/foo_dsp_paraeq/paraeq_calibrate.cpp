/* ========================================
 *  foo_dsp_paraeq - room calibration for the Reverb cut band
 *
 *  See paraeq_calibrate.h for what is measured and why.
 * ======================================== */

#include "paraeq_calibrate.h"

#include <algorithm>
#include <math.h>
#include <mutex>
#include <string.h>

#if defined(_M_ARM64) || defined(__aarch64__)
#include <arm_neon.h>
#define PARAEQ_CALIB_NEON 1
#else
#define PARAEQ_CALIB_NEON 0
#endif

namespace paraeq_calib {

namespace {

const double kPi = 3.14159265358979323846;

//! Resampler kernel: zero crossings either side, and table points per
//! crossing. Sixteen crossings under a Blackman window put the stopband past
//! 70 dB, far more than a phone microphone's own noise floor needs.
const int kZeroCrossings = 16;
const int kTablePerCrossing = 512;

//! The search ignores what lies outside this band: footsteps and handling
//! noise below, the resampler's transition above.
const double kSearchBandLoHz = 150.0;
const double kSearchBandHiHz = 3500.0;

//! An output block quieter than this is not compared: the microphone would be
//! hearing the room's own noise. Low, because the digital level says little
//! about the acoustic one - a quiet transfer played loud sits near -50 dBFS
//! RMS after the resampler and is perfectly measurable, and a block that was
//! found in the output at all has music in it.
const double kMinOutputDb = -70.0;

double toDb(double power) { return 10.0 * log10(power + 1e-30); }

// ---------------------------------------------------------------------------
// Fitting a bell to a bump
//
// Subtracting a smooth trend and reading the bump's height and half-height
// width off what is left gets the centre right and the rest wrong: the trend
// is lifted by the bell's own skirts, so a Q 1.5, +6 dB bell measured that way
// comes out at Q 1.9 and +4. Instead the measured curve, two octaves either
// side of the bump, is fitted with the thing that would cancel it - a bell -
// plus a quadratic in log frequency for whatever the loudspeaker and the
// microphone do. The bell's gain enters almost linearly and the quadratic
// exactly, so for each centre and Q those four numbers are one small least
// squares; centre and Q are searched on a grid.
//
// The bell is the analog prototype, which the cookbook design matches well
// below Nyquist and which does not depend on where its centre is, so one
// table of shapes per Q serves every centre. It is smoothed exactly as the
// measurement was, a sixth of an octave either side with Hann weights and
// linearly spaced bins, so a narrow bell is compared with what a narrow bump
// looks like after smoothing rather than with itself.
// ---------------------------------------------------------------------------

const int kFitSpan    = 2 * kGridPerOctave;   //!< fit window, either side
const int kFitShift   = kGridPerOctave / 4;   //!< centre search, either side
const int kCentres    = 2 * kFitShift + 1;
const int kSmoothSpan = kGridPerOctave / 6;   //!< the measurement's smoothing
//! Q 0.7 to 8 in sixths of an octave. Not down to the band's 0.5: a bell two
//! and a half octaves wide inside a four-octave window is indistinguishable
//! from the quadratic beside it, and on a flat cable the fit was found
//! turning the card's own low-end slope into one.
const int kFitQSteps  = 21;
const double kFitQMin = 0.7;

//! A narrow bump sitting on a broad one - a mode on top of a hall's or a
//! loudspeaker's midrange hump - is looked for again against a trend two
//! thirds of an octave either side, and fitted over an octave either side
//! with Q from 1.4 (index 6), where a broader bell is the quadratic's job.
const int kLocalSpan     = 2 * kGridPerOctave / 3;
const int kNarrowFitSpan = kGridPerOctave;
const int kNarrowQIndex  = 6;
const double kNarrowQ    = 1.4;

double fitQ(int i) { return kFitQMin * pow(2.0, i / 6.0); }

//! The largest grid offset bellShape is asked for: the wide fit's window and
//! centre search, plus the smoothing either side.
const int kShapeSpan  = kFitSpan + kFitShift;
const int kShapeReach = kShapeSpan + kSmoothSpan;

struct ShapeTables;
void bellShape(const ShapeTables & t, double q, double gainDb, std::vector<double> & out);

//! The gain the first pass of every fit assumes.
const double kFirstGain = 6.0;

//! Tables for bellShape, the same for every call, and its shapes at kFirstGain.
//! pow, cos and log10 are slow in a 32-bit build, where the C runtime does them
//! without the x64 one's SSE2 code, and the shapes were a block's main cost
//! there.
struct ShapeTables {
    double w2[2 * kShapeReach + 1];          //!< (2^(i/grid))^2, i from -reach
    double smooth[2 * kSmoothSpan + 1];      //!< Hann weight times bin density
    double smoothSum = 0.0;
    std::vector<double> first[kFitQSteps + 1];   //!< by Q index, offsets [-kShapeSpan, kShapeSpan]
    ShapeTables()
    {
        for (int i = -kShapeReach; i <= kShapeReach; ++i) {
            const double w = pow(2.0, (double)i / kGridPerOctave);
            w2[i + kShapeReach] = w * w;
        }
        for (int k = -kSmoothSpan; k <= kSmoothSpan; ++k) {
            const double w = (0.5 + 0.5 * cos(kPi * k / (kSmoothSpan + 1))) * pow(2.0, (double)k / kGridPerOctave);
            smooth[k + kSmoothSpan] = w;
            smoothSum += w;
        }
        for (int i = 0; i <= kFitQSteps; ++i) bellShape(*this, fitQ(i), kFirstGain, first[i]);
    }
};
const ShapeTables & shapeTables()
{
    static const ShapeTables t;
    return t;
}

//! Smoothed bell shape over grid offsets [-kShapeSpan, kShapeSpan], divided by its gain so
//! that the fit's coefficient is the gain in dB. The bell is the analog
//! peaking EQ, whose power gain at w = f / fc is
//! (d + (wA/q)^2) / (d + (w/(Aq))^2) with d = (1 - w^2)^2 and A = 10^(dB/40).
void bellShape(const ShapeTables & t, double q, double gainDb, std::vector<double> & out)
{
    const double A = pow(10.0, gainDb / 40.0);
    const double up = (A / q) * (A / q), down = 1.0 / ((A * q) * (A * q));
    double bell[2 * kShapeReach + 1];       // before smoothing, from offset -kShapeReach
    for (int i = 0; i <= 2 * kShapeReach; ++i) {
        const double x = t.w2[i];
        const double dd = (1.0 - x) * (1.0 - x);
        bell[i] = (dd + x * up) / (dd + x * down);
    }
    out.resize((size_t)(2 * kShapeSpan + 1));
    for (int i = 0; i <= 2 * kShapeSpan; ++i) {
        double s = 0.0;
        for (int k = 0; k <= 2 * kSmoothSpan; ++k) s += t.smooth[k] * bell[i + k];
        out[(size_t)i] = 10.0 * log10(s / t.smoothSum) / gainDb;
    }
}

//! Solves the 4x4 system in place; false if it is singular.
bool solve4(double a[4][5])
{
    for (int c = 0; c < 4; ++c) {
        int p = c;
        for (int r = c + 1; r < 4; ++r) if (fabs(a[r][c]) > fabs(a[p][c])) p = r;
        if (fabs(a[p][c]) < 1e-12) return false;
        if (p != c) for (int k = 0; k < 5; ++k) std::swap(a[p][k], a[c][k]);
        for (int r = 0; r < 4; ++r) {
            if (r == c) continue;
            const double f = a[r][c] / a[c][c];
            for (int k = c; k < 5; ++k) a[r][k] -= f * a[c][k];
        }
    }
    for (int r = 0; r < 4; ++r) a[r][4] /= a[r][r];
    return true;
}

struct BellFit {
    int    centre = 0;      //!< grid index
    double q = 1.0;
    double gainDb = 0.0;
    double sse = 1e300;
};

//! The best bell near grid index `jc`, centred no lower than `cLo` and no
//! higher than `cHi` - the band's range, which a suggestion never leaves.
//! False if no positive bell fits. `span` is the fit window either side and
//! `qMin` the lowest Q index tried.
//!
//! Over the wide window the quadratic may bend down, as loudspeakers and
//! microphones do at the ends, but not up. A broad bell and a bowl under it
//! all but cancel, so the fit could make both as tall as it liked: a hall's
//! hump standing 9 dB over its surroundings was read as 14.
bool fitBell(const std::vector<double> & resp, int jc, int cLo, int cHi, BellFit & best,
             int span = kFitSpan, int qMin = 0, int qMax = kFitQSteps)
{
    const int n = (int)resp.size();
    const int lo = std::max(0, jc - span), hi = std::min(n - 1, jc + span);
    const int c0 = std::max(cLo, jc - kFitShift), c1 = std::min(cHi, jc + kFitShift);
    const int cn = std::max(0, c1 - c0 + 1);
    const ShapeTables & tables = shapeTables();
    std::vector<double> shape;
    best = BellFit();

    // Twice: the shape of a bell changes a little with its gain, so the
    // second pass uses the first pass's gain, over Q near the first answer.
    // The quadratic's part of the normal equations is the same for every
    // centre and Q; only the row and column of the bell change.
    double poly[3][5] = {};
    double us[2 * kFitSpan + 1];            // j's offset from jc in octaves, by j - lo
    for (int j = lo; j <= hi; ++j) {
        const double u = us[j - lo] = (double)(j - jc) / kGridPerOctave;
        const double x[3] = { 1.0, u, u * u };
        for (int p = 0; p < 3; ++p) {
            for (int k = 0; k < 3; ++k) poly[p][k] += x[p] * x[k];
            poly[p][4] += x[p] * resp[(size_t)j];
        }
    }

    double g0 = kFirstGain;
    int qLo = qMin, qHi = qMax;
    for (int pass = 0; pass < 2; ++pass) {
        BellFit found;
        for (int qi = qLo; qi <= qHi; ++qi) {
            const double q = fitQ(qi);
            if (pass > 0) bellShape(tables, q, g0, shape);
            const double * sh = (pass > 0 ? shape : tables.first[qi]).data() + kShapeSpan;

            // The bell's row for every centre at once, the highest first: that
            // way round the centres' shapes lie next to each other, and the
            // loop over them is one the compiler vectorises.
            double s0[kCentres] = {}, s1[kCentres] = {}, s2[kCentres] = {}, ss[kCentres] = {}, sr[kCentres] = {};
            for (int j = lo; j <= hi; ++j) {
                const double u = us[j - lo], uu = u * u, v = resp[(size_t)j];
                const double * at = sh + j - c1;
                for (int i = 0; i < cn; ++i) {
                    const double x = at[i];
                    s0[i] += x;
                    s1[i] += u * x;
                    s2[i] += uu * x;
                    ss[i] += x * x;
                    sr[i] += x * v;
                }
            }
            for (int c = c0; c <= c1; ++c) {
                const int i = c1 - c;
                double a[4][5];
                for (int p = 0; p < 3; ++p) {
                    for (int k = 0; k < 3; ++k) a[p][k] = poly[p][k];
                    a[p][4] = poly[p][4];
                }
                a[0][3] = a[3][0] = s0[i];
                a[1][3] = a[3][1] = s1[i];
                a[2][3] = a[3][2] = s2[i];
                a[3][3] = ss[i];
                a[3][4] = sr[i];
                if (!solve4(a)) continue;
                if (span == kFitSpan && a[2][4] > 0.0) {
                    // A bowl: again with a straight line.
                    const double line[4][5] = {
                        { poly[0][0], poly[0][1], 0.0, s0[i], poly[0][4] },
                        { poly[1][0], poly[1][1], 0.0, s1[i], poly[1][4] },
                        { 0.0, 0.0, 1.0, 0.0, 0.0 },
                        { s0[i], s1[i], 0.0, ss[i], sr[i] } };
                    memcpy(a, line, sizeof a);
                    if (!solve4(a)) continue;
                }
                const double g = a[3][4];
                if (!(g > 0.0)) continue;
                double sse = 0.0;
                for (int j = lo; j <= hi && sse < found.sse; ++j) {
                    const double u = us[j - lo];
                    const double m = a[0][4] + a[1][4] * u + a[2][4] * u * u + g * sh[j - c];
                    sse += (resp[(size_t)j] - m) * (resp[(size_t)j] - m);
                }
                if (sse < found.sse) { found.centre = c; found.q = q; found.gainDb = g; found.sse = sse; }
            }
        }
        if (!(found.sse < 1e300)) return pass > 0;
        best = found;
        g0 = std::max(1.0, std::min(20.0, found.gainDb));
        const int qi = (int)floor(6.0 * log2(found.q / kFitQMin) + 0.5);
        qLo = std::max(qMin, qi - 3);
        qHi = std::min(qMax, qi + 3);
    }
    return true;
}

// ---------------------------------------------------------------------------
// The room apart from the noise
//
// The plain measurement is the microphone's power over the output's, and all
// the microphone hears counts as room. A crowd fills in around a bump and the
// bump reads low: 8 dB reads as 4 with the crowd above the music. But in time
// the two come apart. In one band, frame by frame, the microphone's power is
//
//     y[t] = a x[t] + n
//
// the output's times the room's gain, plus what does not follow the output.
// Fitted over the walk with neither a nor n below zero, a is the room with the
// crowd left out. Power in a band scatters in proportion to itself, so the fit
// is the gamma distribution's: least squares weighted by 1 / fitted^2,
// repeated.
//
// A tail term, y also following the frames before, was tried: a bump that is
// all ringing reads the same without it, music being slow next to a frame, and
// the decay time it gave was anywhere between 0.3 and 3 s in the same room.
// ---------------------------------------------------------------------------

const int kDraws = 24;           //!< see spread()

const int kModelFrame  = 1024;    //!< 128 ms
const int kModelHop    = 512;
const int kModelFrames = (kBlock - kModelFrame) / kModelHop + 1;   //!< of a block
const int kModelBands  = ((int)(5.09 * kGridPerOctave) + 1) / 2 + 1;   //!< every other grid point
//! Floats a block: every band's output frames, then its microphone ones.
const size_t kModelBlock = (size_t)kModelBands * 2 * kModelFrames;

//! Every block's share of each band's normal equations, so that the same fit
//! over some of the blocks, or over blocks drawn twice, is a sum and not
//! another fit.
struct RoomFit {
    struct Sums { double xx, x1, n1, xy, y1; };
    size_t blocks = 0;
    std::vector<Sums> sums;     //!< kModelBands a block

    //! a and n of the sums, neither below zero.
    static void solve(const Sums & s, double & a, double & n)
    {
        const double det = s.xx * s.n1 - s.x1 * s.x1;
        a = det > 1e-9 * s.xx * s.n1 ? (s.xy * s.n1 - s.y1 * s.x1) / det : 0.0;
        n = det > 1e-9 * s.xx * s.n1 ? (s.y1 * s.xx - s.xy * s.x1) / det : -1.0;
        if (a < 0.0) { a = 0.0; n = s.y1 / s.n1; }
        if (n < 0.0) { n = 0.0; a = s.xx > 0.0 ? s.xy / s.xx : 0.0; }
    }

    //! The gains, as power, with block b counted times[b] times. False if the
    //! noise leaves nothing of the music in too many bands; a few are filled
    //! from their neighbours.
    bool gains(const std::vector<double> & times, std::vector<double> & gain) const
    {
        const size_t bands = (size_t)kModelBands;
        gain.assign(bands, 0.0);
        size_t empty = 0;
        for (size_t k = 0; k < bands; ++k) {
            Sums s = {};
            for (size_t b = 0; b < blocks; ++b) {
                if (!(times[b] > 0.0)) continue;
                const Sums & q = sums[b * bands + k];
                s.xx += times[b] * q.xx;
                s.x1 += times[b] * q.x1;
                s.n1 += times[b] * q.n1;
                s.xy += times[b] * q.xy;
                s.y1 += times[b] * q.y1;
            }
            double n = 0.0;
            if (s.n1 > 0.0) solve(s, gain[k], n);
            if (!(gain[k] > 0.0)) ++empty;
        }
        if (empty * 8 > bands) return false;
        for (size_t k = 0; k < bands; ++k) {
            if (gain[k] > 0.0) continue;
            size_t end = k;
            while (end < bands && !(gain[end] > 0.0)) ++end;
            const double lo = k > 0 ? gain[k - 1] : gain[end], hi = end < bands ? gain[end] : lo;
            for (size_t i = k; i < end; ++i)
                gain[i] = lo * pow(hi / lo, (double)(i - k + 1) / (double)(end - k + 1));
        }
        return true;
    }
};

void fitRoom(const std::vector<Block> & blocks, RoomFit & fit)
{
    const size_t bands = (size_t)kModelBands, per = (size_t)kModelFrames;
    fit.blocks = blocks.size();
    fit.sums.assign(fit.blocks * bands, RoomFit::Sums());
    for (size_t band = 0; band < bands; ++band) {
        double meanX = 0.0, meanY = 0.0;
        for (size_t b = 0; b < fit.blocks; ++b) {
            const float * x = blocks[b].frames.data() + band * 2 * per;
            for (size_t t = 0; t < per; ++t) { meanX += x[t]; meanY += x[per + t]; }
        }
        meanX /= (double)(fit.blocks * per);
        meanY /= (double)(fit.blocks * per);
        if (!(meanX > 0.0) || !(meanY > 0.0)) continue;

        double a = 0.5 * meanY / meanX, n = 0.5 * meanY;
        for (int pass = 0; pass < 5; ++pass) {
            RoomFit::Sums all = {};
            for (size_t b = 0; b < fit.blocks; ++b) {
                const float * x = blocks[b].frames.data() + band * 2 * per;
                RoomFit::Sums s = {};
                for (size_t t = 0; t < per; ++t) {
                    const double fitted = 1e-4 * meanY + a * x[t] + n;
                    const double w = 1.0 / (fitted * fitted), wx = w * x[t], y = x[per + t];
                    s.xx += wx * x[t];
                    s.x1 += wx;
                    s.n1 += w;
                    s.xy += wx * y;
                    s.y1 += w * y;
                }
                fit.sums[b * bands + band] = s;
                all.xx += s.xx;  all.x1 += s.x1;  all.n1 += s.n1;  all.xy += s.xy;  all.y1 += s.y1;
            }
            RoomFit::solve(all, a, n);
        }
    }
}

} // anonymous namespace

// ---------------------------------------------------------------------------
// Resampler
// ---------------------------------------------------------------------------

void Resampler::reset(double inRate)
{
    m_in = inRate;
    m_buf.clear();
    m_pos = 0.0;
    if (!(inRate > 0.0)) return;

    m_step = inRate / kRate;
    // Twice the cutoff in cycles per input sample: 0.45 of the output rate when
    // decimating, 0.45 of the input rate otherwise.
    const double scale = 0.9 * std::min(1.0, kRate / inRate);
    // An even number of samples either side, so that the taps come in fours.
    m_side = 2 * (int)ceil(0.5 * kZeroCrossings / scale);
    m_phases = (int)ceil(scale * kTablePerCrossing);

    const int taps = 2 * m_side;
    m_table.assign((size_t)(m_phases + 1) * (size_t)taps, 0.0f);
    for (int p = 0; p <= m_phases; ++p) {
        for (int i = 0; i < taps; ++i) {
            const double u = fabs((double)(i - m_side + 1) - (double)p / m_phases) * scale;
            const double v = u / kZeroCrossings;
            if (v >= 1.0) continue;
            const double sinc = u < 1e-9 ? 1.0 : sin(kPi * u) / (kPi * u);
            const double win  = 0.42 + 0.5 * cos(kPi * v) + 0.08 * cos(2.0 * kPi * v);
            m_table[(size_t)p * (size_t)taps + (size_t)i] = (float)(scale * sinc * win);
        }
    }

    // Silence before the first sample.
    m_buf.assign((size_t)m_side - 1, 0.0f);
    m_pos = (double)(m_side - 1);
}

void Resampler::process(const float * in, size_t n, std::vector<float> & out)
{
    if (!(m_in > 0.0) || n == 0) return;
    m_buf.insert(m_buf.end(), in, in + n);

    const int taps = 2 * m_side;
    for (;;) {
        const int at = (int)m_pos;
        if ((size_t)(at + m_side) >= m_buf.size()) break;
        const double phase = (m_pos - at) * m_phases;
        const int p = (int)phase;
        const float f = (float)(phase - p);

        // The output from the phase below and from the one above.
        const float * x = m_buf.data() + at - m_side + 1;
        const float * lo = m_table.data() + (size_t)p * (size_t)taps, * hi = lo + taps;
#if PARAEQ_CALIB_NEON
        // Four partial sums for each: one waits for its own last add most of the time.
        float32x4_t as[4], bs[4];
        for (int k = 0; k < 4; ++k) as[k] = bs[k] = vdupq_n_f32(0.0f);
        int i = 0;
        for (; i + 16 <= taps; i += 16) {
            for (int k = 0; k < 4; ++k) {
                const float32x4_t v = vld1q_f32(x + i + 4 * k);
                as[k] = vfmaq_f32(as[k], v, vld1q_f32(lo + i + 4 * k));
                bs[k] = vfmaq_f32(bs[k], v, vld1q_f32(hi + i + 4 * k));
            }
        }
        for (; i < taps; i += 4) {
            const float32x4_t v = vld1q_f32(x + i);
            as[0] = vfmaq_f32(as[0], v, vld1q_f32(lo + i));
            bs[0] = vfmaq_f32(bs[0], v, vld1q_f32(hi + i));
        }
        const float a = vaddvq_f32(vaddq_f32(vaddq_f32(as[0], as[1]), vaddq_f32(as[2], as[3])));
        const float b = vaddvq_f32(vaddq_f32(vaddq_f32(bs[0], bs[1]), vaddq_f32(bs[2], bs[3])));
#else
        float a0 = 0.0f, a1 = 0.0f, a2 = 0.0f, a3 = 0.0f, b0 = 0.0f, b1 = 0.0f, b2 = 0.0f, b3 = 0.0f;
        for (int i = 0; i < taps; i += 4) {
            a0 += x[i] * lo[i];          b0 += x[i] * hi[i];
            a1 += x[i + 1] * lo[i + 1];  b1 += x[i + 1] * hi[i + 1];
            a2 += x[i + 2] * lo[i + 2];  b2 += x[i + 2] * hi[i + 2];
            a3 += x[i + 3] * lo[i + 3];  b3 += x[i + 3] * hi[i + 3];
        }
        const float a = a0 + a1 + a2 + a3, b = b0 + b1 + b2 + b3;
#endif
        out.push_back(a + f * (b - a));
        m_pos += m_step;
    }

    const int drop = (int)m_pos - m_side + 1;
    if (drop > 8192) {
        m_buf.erase(m_buf.begin(), m_buf.begin() + drop);
        m_pos -= (double)drop;
    }
}

// ---------------------------------------------------------------------------
// Fft
// ---------------------------------------------------------------------------

void Fft::init(unsigned order)
{
    const size_t n = (size_t)1 << order;
    m_cos.resize(n);
    m_sin.resize(n);
    for (size_t half = 1; half < n; half <<= 1) {
        for (size_t k = 0; k < half; ++k) {
            const double a = kPi * (double)k / (double)half;
            m_cos[half + k] = (float)cos(a);
            m_sin[half + k] = (float)-sin(a);
        }
    }
}

//! Halves first, then the pass that joins them: a piece that fits a cache is
//! finished before the next is touched, where whole passes over the search's
//! transform go out to memory for each.
void Fft::pass(float * re, float * im, size_t n) const
{
    if (n == 4) {
        // No multiplies: the turns are 1 and -i.
        const float ar = re[0] + re[1], ai = im[0] + im[1], br = re[0] - re[1], bi = im[0] - im[1];
        const float cr = re[2] + re[3], ci = im[2] + im[3], dr = re[2] - re[3], di = im[2] - im[3];
        re[0] = ar + cr;  im[0] = ai + ci;
        re[1] = br + di;  im[1] = bi - dr;
        re[2] = ar - cr;  im[2] = ai - ci;
        re[3] = br - di;  im[3] = bi + dr;
        return;
    }
    const size_t half = n / 2;
    pass(re, im, half);
    pass(re + half, im + half, half);
    const float * __restrict wr = m_cos.data() + half, * __restrict wi = m_sin.data() + half;
    float * __restrict ar = re, * __restrict ai = im, * __restrict br = re + half, * __restrict bi = im + half;
    for (size_t j = 0; j < half; ++j) {
        const float tr = br[j] * wr[j] - bi[j] * wi[j];
        const float ti = br[j] * wi[j] + bi[j] * wr[j];
        br[j] = ar[j] - tr;
        bi[j] = ai[j] - ti;
        ar[j] += tr;
        ai[j] += ti;
    }
}

void Fft::run(float * re, float * im, size_t n, bool inverse) const
{
    // Into bit-reversed order. Of an index's bits the top h are a and the
    // bottom h are c turned round, which trade places with c and a turned
    // round; a middle bit, if their number is odd, stays. So each pair is met
    // once, at a < c, with no test to mispredict.
    unsigned bits = 0;
    while (((size_t)1 << bits) < n) ++bits;
    const unsigned h = bits / 2, top = bits - h;
    const size_t side = (size_t)1 << h;
    unsigned short rev[(size_t)1 << (kCorrOrder / 2)];      // no transform is larger
    rev[0] = 0;
    for (size_t i = 1; i < side; ++i) rev[i] = (unsigned short)((rev[i >> 1] >> 1) | ((i & 1) << (h - 1)));
    // Eight a by eight c at a time, differing in their top bits: turned round
    // those are neighbours, so each cache line fetched is used eight times.
    const unsigned low = h > 3 ? h - 3 : 0;
    const size_t tile = (size_t)1 << (h - low), tiles = (size_t)1 << low;
    for (size_t mid = 0; mid < ((size_t)1 << top); mid += side) {
        for (size_t a0 = 0; a0 < tiles; ++a0) {
            for (size_t c0 = 0; c0 < tiles; ++c0) {
                for (size_t s = 0; s < tile; ++s) {
                    const size_t a = (s << low) + a0;
                    for (size_t t = s + (a0 < c0 ? 0 : 1); t < tile; ++t) {
                        const size_t c = (t << low) + c0;
                        const size_t i = (a << top) + mid + rev[c], j = (c << top) + mid + rev[a];
                        std::swap(re[i], re[j]);
                        std::swap(im[i], im[j]);
                    }
                }
            }
        }
    }
    // Backwards is forwards with the two parts changing places.
    if (inverse) std::swap(re, im);
    pass(re, im, n);
}

// ---------------------------------------------------------------------------
// Analyzer
// ---------------------------------------------------------------------------

Analyzer::Analyzer(double historySec)
{
    historySec = std::max(1.0, std::min(kMaxHistorySec, historySec));
    m_hist.assign((size_t)(historySec * kRate), 0.0f);
    m_fft.init(kCorrOrder);
    m_re.resize((size_t)1 << kCorrOrder);
    m_im.resize((size_t)1 << kCorrOrder);
    m_window.resize(kFrame);
    for (int i = 0; i < kFrame; ++i) m_window[(size_t)i] = (float)(0.5 - 0.5 * cos(2.0 * kPi * i / kFrame));
    m_sxx.assign(kBins, 0.0);
    m_syy.assign(kBins, 0.0);
    m_mic.reserve(kBlock * 2);
    m_evidence.assign(m_hist.size() / kEvidenceBin + 1, 0.0);
}

void Analyzer::resetMeasurement()
{
    std::fill(m_sxx.begin(), m_sxx.end(), 0.0);
    std::fill(m_syy.begin(), m_syy.end(), 0.0);
    m_blocks.clear();
    m_result = Result();
    m_mic.clear();
    m_micPeak = 0.0f;
    m_votes.clear();
    std::fill(m_evidence.begin(), m_evidence.end(), 0.0);
    m_evidenceBlocks = 0;
    m_micRs.reset(0.0);
}

void Analyzer::resetAll()
{
    resetMeasurement();
    std::fill(m_hist.begin(), m_hist.end(), 0.0f);
    m_histPos = 0;
    m_histTotal = 0;
    m_outRs.reset(0.0);
}

double Analyzer::historySec() const
{
    const uint64_t n = std::min<uint64_t>(m_histTotal, m_hist.size());
    return (double)n / kRate;
}

void Analyzer::feedOutput(const float * mono, size_t n, double rate)
{
    if (rate != m_outRs.inRate()) m_outRs.reset(rate);
    m_scratch.clear();
    m_outRs.process(mono, n, m_scratch);
    const size_t N = m_hist.size();
    for (size_t i = 0; i < m_scratch.size(); ++i) {
        m_hist[m_histPos] = m_scratch[i];
        if (++m_histPos == N) m_histPos = 0;
    }
    m_histTotal += m_scratch.size();
}

bool Analyzer::feedMic(const float * mono, size_t n, double rate)
{
    if (rate != m_micRs.inRate()) m_micRs.reset(rate);
    for (size_t i = 0; i < n; ++i) m_micPeak = std::max(m_micPeak, fabsf(mono[i]));
    m_scratch.clear();
    m_micRs.process(mono, n, m_scratch);
    m_mic.insert(m_mic.end(), m_scratch.begin(), m_scratch.end());

    bool any = false;
    while (m_mic.size() >= (size_t)kBlock) {
        analyseBlock();
        m_mic.erase(m_mic.begin(), m_mic.begin() + kBlock);
        any = true;
    }
    return any;
}

//! Adds this block's correlation, in m_re, to the evidence, and returns the
//! delay it points at, in samples, or -1 while it points at none.
long Analyzer::evidenceLag(size_t dLo, size_t dHi, double rms)
{
    for (double & v : m_evidence) v *= kEvidenceKeep;
    ++m_evidenceBlocks;

    const size_t zero = m_hist.size() - kBlock;     // the position of no delay
    const double scale = 1.0 / (rms * rms);
    const size_t b0 = (zero - dHi) / kEvidenceBin, b1 = (zero - dLo) / kEvidenceBin;
    for (size_t b = b0; b <= b1; ++b) {
        double most = 0.0;
        for (size_t lag = b * kEvidenceBin; lag < (b + 1) * kEvidenceBin; ++lag) {
            if (lag > zero || zero - lag < dLo || zero - lag > dHi) continue;
            const double v = m_re[zero - lag];
            most = std::max(most, v * v);
        }
        m_evidence[b] += std::min(most * scale, kEvidenceCap);
    }
    if (m_evidenceBlocks < kMinEvidenceBlocks || b1 < b0 + 100) return -1;

    // Three bins together: the walk crosses from one to the next.
    std::vector<double> & sum = m_evidenceSum;
    sum.assign(m_evidence.size(), 0.0);
    size_t best = b0 + 1;
    for (size_t b = b0 + 1; b < b1; ++b) {
        sum[b] = m_evidence[b - 1] + m_evidence[b] + m_evidence[b + 1];
        if (sum[b] > sum[best]) best = b;
    }
    const size_t guard = (size_t)(kTrackSec * kRate) / kEvidenceBin;
    double s = 0.0, ss = 0.0;
    size_t cnt = 0;
    for (size_t b = b0 + 1; b < b1; ++b) {
        if (b + guard >= best && b <= best + guard) continue;
        s += sum[b];
        ss += sum[b] * sum[b];
        ++cnt;
    }
    if (cnt < 50) return -1;
    const double mean = s / (double)cnt;
    const double dev = sqrt(std::max(0.0, ss / (double)cnt - mean * mean));
    if (!(sum[best] - mean > kMinEvidence * dev)) return -1;
    return (long)(best * kEvidenceBin + kEvidenceBin / 2);
}

void Analyzer::analyseBlock()
{
    Result & r = m_result;
    ++r.blocks;

    const float * y = m_mic.data();
    double ey = 0.0;
    for (int i = 0; i < kBlock; ++i) ey += (double)y[i] * y[i];
    r.micDb = toDb(ey / kBlock);
    r.micClipped = m_micPeak >= 0.999f;
    m_micPeak = 0.0f;
    r.confidence = 0.0;
    r.lagSec = -1.0;
    r.outDb = -200.0;

    const size_t N = m_hist.size();
    const size_t M = (size_t)1 << kCorrOrder;
    const size_t valid = (size_t)std::min<uint64_t>(m_histTotal, N);
    if (valid < (size_t)kBlock || r.micDb < kMinMicDb) return;

    // History, oldest first, in the real part; the block in the imaginary
    // part. One transform gives both spectra.
    float * re = m_re.data();
    float * im = m_im.data();
    for (size_t i = m_histPos; i < N; ++i) *re++ = m_hist[i];
    for (size_t i = 0; i < m_histPos; ++i) *re++ = m_hist[i];
    re = m_re.data();
    std::fill(re + N, re + M, 0.0f);
    for (size_t i = 0; i < (size_t)kBlock; ++i) im[i] = y[i];
    std::fill(im + kBlock, im + M, 0.0f);
    m_fft.run(re, im, M, false);

    // GCC-PHAT: the cross spectrum with its magnitude divided out, so every
    // frequency votes equally on the delay and loud bass does not smear the
    // peak. Bins either side of the useful band are left out.
    const size_t kLo = (size_t)ceil(kSearchBandLoHz * M / kRate);
    const size_t kHi = (size_t)floor(kSearchBandHiHz * M / kRate);
    double magSum = 0.0;
    for (size_t k = kLo; k <= kHi; ++k) {
        const size_t kc = M - k;
        const double hr = 0.5 * (re[k] + re[kc]), hi = 0.5 * (im[k] - im[kc]);
        const double yr = 0.5 * (im[k] + im[kc]), yi = -0.5 * (re[k] - re[kc]);
        magSum += sqrt((hr * hr + hi * hi) * (yr * yr + yi * yi));
    }
    if (!(magSum > 0.0)) return;
    const double eps = 1e-3 * magSum / (double)(kHi - kLo + 1);

    re[0] = im[0] = 0.0f;
    re[M / 2] = im[M / 2] = 0.0f;
    for (size_t k = 1; k < M / 2; ++k) {
        const size_t kc = M - k;
        float gr = 0.0f, gi = 0.0f;
        if (k >= kLo && k <= kHi) {
            const double hr = 0.5 * (re[k] + re[kc]), hi = 0.5 * (im[k] - im[kc]);
            const double yr = 0.5 * (im[k] + im[kc]), yi = -0.5 * (re[k] - re[kc]);
            const double cr = hr * yr + hi * yi;     // H * conj(Y)
            const double ci = hi * yr - hr * yi;
            const double w = 1.0 / (sqrt((hr * hr + hi * hi) * (yr * yr + yi * yi)) + eps);
            gr = (float)(cr * w);
            gi = (float)(ci * w);
        }
        re[k] = gr;  im[k] = gi;
        re[kc] = gr; im[kc] = -gi;
    }
    m_fft.run(re, im, M, true);

    // re[d] now holds the correlation of the block with the history from d
    // on. The block must lie inside what has been kept, and at least the
    // minimum delay back from the newest output.
    const size_t dLo = N - valid;
    const size_t minLag = (size_t)(m_minLagSec * kRate);
    if (N < (size_t)kBlock + minLag || N - (size_t)kBlock - minLag < dLo + 1000) return;
    const size_t dHi = N - (size_t)kBlock - minLag;
    size_t best = dLo;
    double bestAbs = -1.0;
    for (size_t d = dLo; d <= dHi; ++d) {
        const double a = fabsf(re[d]);
        if (a > bestAbs) { bestAbs = a; best = d; }
    }
    const size_t guard = (size_t)(0.02 * kRate);
    double ss = 0.0;
    size_t cnt = 0;
    for (size_t d = dLo; d <= dHi; ++d) {
        if (d + guard >= best && d <= best + guard) continue;
        ss += (double)re[d] * re[d];
        ++cnt;
    }
    if (cnt < 100 || !(ss > 0.0)) return;
    const double rms = sqrt(ss / (double)cnt);
    r.confidence = bestAbs / rms;

    // A fair peak votes for its delay. Until the votes agree only a clear
    // peak is taken; after, the block is taken at its peak near that delay.
    const long lagOf = (long)(N - kBlock) - (long)best;
    if (r.confidence >= kVoteConfidence) {
        m_votes.push_back(lagOf);
        if (m_votes.size() > (size_t)kMaxVotes) m_votes.erase(m_votes.begin());
    }
    // Once the votes agree, a peak elsewhere is not believed however tall:
    // music repeats itself, and a phrase seconds away can out-score a blurred
    // copy of the right one.
    const long win = (long)(kTrackSec * kRate);
    int most = 0;
    long agreed = 0;
    for (long v : m_votes) {
        int c = 0;
        long sum = 0;
        for (long w : m_votes) if (labs(w - v) <= win) { ++c; sum += w; }
        if (c > most) { most = c; agreed = sum / c; }
    }
    // What all the blocks add up to goes before the votes once it is clear. It
    // hears the blocks too weak to vote, and it lets go of a delay that has
    // moved, where the old one's votes outnumber the new one's for half a
    // minute.
    const long evidence = evidenceLag(dLo, dHi, rms);
    if (evidence >= 0) {
        agreed = evidence;
        int c = 0;
        for (long v : m_votes) if (labs(v - agreed) <= win) ++c;
        most = std::max(c, kMinVotes);
    }
    r.agreeing = most;
    r.lockedLagSec = most >= kMinVotes ? (double)agreed / kRate : -1.0;
    if (most < kMinVotes) {
        if (r.confidence < kMinConfidence) return;
    } else {
        const long centre = (long)(N - kBlock) - agreed;
        const long a = std::max((long)dLo, centre - win), b = std::min((long)dHi, centre + win);
        if (a > b) return;
        double nearAbs = -1.0;
        for (long d = a; d <= b; ++d) {
            const double v = fabsf(re[(size_t)d]);
            if (v > nearAbs) { nearAbs = v; best = (size_t)d; }
        }
        r.confidence = nearAbs / rms;
        if (r.confidence < kTrackConfidence) return;
    }

    r.lagSec = (double)(N - (best + (size_t)kBlock)) / kRate;

    // The matched stretch of output.
    double ex = 0.0;
    for (size_t i = 0; i < (size_t)kBlock; ++i) {
        const double v = m_hist[(m_histPos + best + i) % N];
        ex += v * v;
    }
    r.outDb = toDb(ex / kBlock);
    if (r.outDb < kMinOutputDb) return;

    // Welch spectra of both, summed over the block.
    std::vector<double> bx(kBins, 0.0), by(kBins, 0.0);
    for (int f0 = 0; f0 + kFrame <= kBlock; f0 += kHop) {
        for (int i = 0; i < kFrame; ++i) {
            const float w = m_window[(size_t)i];
            re[i] = w * m_hist[(m_histPos + best + (size_t)(f0 + i)) % N];
            im[i] = w * y[f0 + i];
        }
        m_fft.run(re, im, kFrame, false);
        for (int k = 0; k < kBins; ++k) {
            const int kc = (kFrame - k) & (kFrame - 1);
            const double hr = 0.5 * (re[k] + re[kc]), hi = 0.5 * (im[k] - im[kc]);
            const double yr = 0.5 * (im[k] + im[kc]), yi = -0.5 * (re[k] - re[kc]);
            bx[(size_t)k] += hr * hr + hi * hi;
            by[(size_t)k] += yr * yr + yi * yi;
        }
    }

    // Each block counts once whatever its loudness, so a quiet passage at one
    // end of the room weighs as much as a loud one at the other.
    double tx = 0.0;
    for (int k = 0; k < kBins; ++k) tx += bx[(size_t)k];
    if (!(tx > 0.0)) return;
    for (int k = 0; k < kBins; ++k) {
        m_sxx[(size_t)k] += bx[(size_t)k] / tx;
        m_syy[(size_t)k] += by[(size_t)k] / tx;
    }
    m_blocks.emplace_back();
    Block & kept = m_blocks.back();
    kept.spectra.resize(2 * kBins);
    for (int k = 0; k < kBins; ++k) {
        kept.spectra[(size_t)k] = (float)(bx[(size_t)k] / tx);
        kept.spectra[(size_t)(kBins + k)] = (float)(by[(size_t)k] / tx);
    }
    keepFrames(best, kept.frames);

    ++r.matched;
    updateResponse();
}

namespace {

//! What one set of summed spectra says: the response, its trend, the bumps.
struct Shape {
    std::vector<double> frequency, responseDb, trendDb;
    int  peaks = 0;
    Peak peak[kMaxPeaks];
    bool broadTaller = false;   //!< the last peak is broad and out-tops the narrow ones
};

bool near(const Peak & a, const Peak & b, double octaves)
{
    return fabs(log2(a.frequency / b.frequency)) < octaves;
}

//! The response grid's frequencies, each one's smoothing weights over the
//! bins, and the trends' Hann kernels: all fixed, so worked out once rather
//! than with a log2 and a cos per bin three times a block.
struct GridTables {
    int n = 0;
    std::vector<double> frequency;
    std::vector<int> k0;                     //!< first bin of each grid point
    std::vector<size_t> w0;                  //!< where its weights start
    std::vector<double> weight;              //!< bins k0.. of every point, in turn
    std::vector<double> wideKernel, localKernel;   //!< offsets -span..span
    int cLo = 0, cHi = 0;                    //!< the band's range: nothing outside it is ever suggested
    GridTables()
    {
        n = (int)floor(log2(kGridHiHz / kGridLoHz) * kGridPerOctave) + 1;
        frequency.resize((size_t)n);
        k0.resize((size_t)n + 1);
        w0.resize((size_t)n + 1);
        // A sixth of an octave, Hann-weighted in log frequency, power averaged.
        const double binHz = kRate / kFrame;
        const double halfOct = 1.0 / 6.0;
        for (int j = 0; j < n; ++j) {
            const double f = kGridLoHz * pow(2.0, (double)j / kGridPerOctave);
            const int a = std::max(1, (int)ceil(f * pow(2.0, -halfOct) / binHz));
            const int b = std::min(kBins - 1, (int)floor(f * pow(2.0, halfOct) / binHz));
            frequency[(size_t)j] = f;
            k0[(size_t)j] = a;
            w0[(size_t)j] = weight.size();
            for (int k = a; k <= b; ++k) {
                const double v = log2(k * binHz / f) / halfOct;
                weight.push_back(0.5 + 0.5 * cos(kPi * v));
            }
        }
        w0[(size_t)n] = weight.size();
        kernel(2 * kGridPerOctave, wideKernel);
        kernel(kLocalSpan, localKernel);
        cHi = n - 1;
        while (frequency[(size_t)cLo] < kSearchLoHz) ++cLo;
        while (frequency[(size_t)cHi] > kSearchHiHz) --cHi;
    }
    static void kernel(int span, std::vector<double> & out)
    {
        out.resize((size_t)(2 * span + 1));
        for (int d = -span; d <= span; ++d)
            out[(size_t)(d + span)] = 0.5 + 0.5 * cos(kPi * (double)d / (span + 1));
    }
};
//! fitRoom()'s bands: every other grid point, smoothed as the grid is, over the
//! wider bins of a shorter frame.
struct BandTable {
    int k0[kModelBands];
    size_t w0[kModelBands + 1];
    std::vector<double> weight;
    BandTable()
    {
        const double binHz = kRate / kModelFrame, halfOct = 1.0 / 6.0;
        for (int b = 0; b < kModelBands; ++b) {
            const double f = kGridLoHz * pow(2.0, 2.0 * b / kGridPerOctave);
            const int lo = std::max(1, (int)ceil(f * pow(2.0, -halfOct) / binHz));
            const int hi = std::min(kModelFrame / 2, (int)floor(f * pow(2.0, halfOct) / binHz));
            k0[b] = lo;
            w0[b] = weight.size();
            for (int k = lo; k <= hi; ++k) weight.push_back(0.5 + 0.5 * cos(kPi * log2(k * binHz / f) / halfOct));
        }
        w0[kModelBands] = weight.size();
    }
};

const GridTables & gridTables()
{
    static const GridTables t;
    return t;
}

void findBumps(Shape & r);

void spectraResponse(const double * sxx, const double * syy, std::vector<double> & responseDb)
{
    const GridTables & g = gridTables();
    const int n = g.n;
    responseDb.resize((size_t)n);

    for (int j = 0; j < n; ++j) {
        const int k0 = g.k0[(size_t)j];
        const size_t w0 = g.w0[(size_t)j], w1 = g.w0[(size_t)j + 1];
        double sx = 0.0, sy = 0.0;
        for (size_t i = w0; i < w1; ++i) {
            const int k = k0 + (int)(i - w0);
            const double w = g.weight[i];
            sx += w * sxx[k];
            sy += w * syy[k];
        }
        responseDb[(size_t)j] = toDb(sy) - toDb(sx);
    }
}

void analyseSpectra(const double * sxx, const double * syy, Shape & r)
{
    spectraResponse(sxx, syy, r.responseDb);
    r.frequency = gridTables().frequency;
    r.trendDb.resize(r.frequency.size());
    findBumps(r);
}

//! The response a RoomFit says, with block b counted times[b] times.
bool roomResponse(const RoomFit & fit, const std::vector<double> & times, std::vector<double> & responseDb)
{
    std::vector<double> gain;
    if (!fit.gains(times, gain)) return false;
    const int n = gridTables().n;
    responseDb.resize((size_t)n);
    for (int j = 0; j < n; ++j) {
        const size_t a = (size_t)(j / 2), b = std::min((size_t)kModelBands - 1, a + (size_t)(j & 1));
        responseDb[(size_t)j] = 0.5 * (toDb(gain[a]) + toDb(gain[b]));
    }
    return true;
}

bool analyseRoom(const RoomFit & fit, const std::vector<double> & times, Shape & r)
{
    if (!roomResponse(fit, times, r.responseDb)) return false;
    r.frequency = gridTables().frequency;
    r.trendDb.resize(r.frequency.size());
    findBumps(r);
    return true;
}

//! How much each bump of `full` moves when the walk is made up again out of
//! its own blocks, drawn at random and some of them twice: what another walk
//! of the same length might have said. Only the bump's own bell is fitted
//! again, at its Q; where none fits, the draw counts as no height.
template<typename Response>
void spread(size_t blocks, Shape & full, const Response & response)
{
    const GridTables & g = gridTables();
    double sum[kMaxPeaks] = {}, sq[kMaxPeaks] = {}, oct[kMaxPeaks] = {}, octSq[kMaxPeaks] = {};
    int seen[kMaxPeaks] = {};
    std::vector<double> times(blocks), resp;
    uint64_t rng = 88172645463325252ull;
    for (int d = 0; d < kDraws; ++d) {
        std::fill(times.begin(), times.end(), 0.0);
        for (size_t b = 0; b < blocks; ++b) {
            rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17;
            times[(size_t)((rng >> 16) % blocks)] += 1.0;
        }
        if (!response(times, resp)) continue;
        for (int i = 0; i < full.peaks; ++i) {
            const Peak & p = full.peak[i];
            const int centre = (int)floor(log2(p.frequency / kGridLoHz) * kGridPerOctave + 0.5);
            const int qi = std::max(0, std::min((int)kFitQSteps, (int)floor(6.0 * log2(p.q / kFitQMin) + 0.5)));
            BellFit fit;
            if (!fitBell(resp, centre, g.cLo, g.cHi, fit, p.q < kNarrowQ ? kFitSpan : kNarrowFitSpan, qi, qi)) continue;
            const double o = (double)(fit.centre - centre) / kGridPerOctave;
            sum[i] += fit.gainDb;  sq[i] += fit.gainDb * fit.gainDb;
            oct[i] += o;           octSq[i] += o * o;
            ++seen[i];
        }
    }
    for (int i = 0; i < full.peaks; ++i) {
        Peak & p = full.peak[i];
        const double m = sum[i] / kDraws;
        p.heightSd = sqrt(std::max(0.0, sq[i] / kDraws - m * m));
        const double o = oct[i] / std::max(1, seen[i]);
        p.octaveSd = sqrt(std::max(0.0, octSq[i] / std::max(1, seen[i]) - o * o));
    }
}

//! Widens `p`'s spread to at least how far one half of the walk, measured on
//! its own, puts the same bump. spread() draws two-second blocks as if each
//! were news, and fits one bell at one Q; but neighbouring blocks share the
//! music and the spot, and another walk may fit a narrow bell where this one
//! fitted a wider one beside it. Between separate minutes of the same song in
//! a hall, spread() alone covered as few as a third of the changes in
//! frequency; with this, about nine in ten. Returns how tall the half has it.
double widenByHalf(Peak & p, const Shape & half)
{
    const bool broad = p.q < kNarrowQ;
    const Peak * same = nullptr;
    for (int i = 0; i < half.peaks; ++i) {
        const Peak & h = half.peak[i];
        if ((h.q < kNarrowQ) != broad || !near(h, p, 1.0 / 3.0)) continue;
        if (!same || fabs(log2(h.frequency / p.frequency)) < fabs(log2(same->frequency / p.frequency))) same = &h;
    }
    double frequency = p.frequency, height = 0.0;
    if (same) {
        frequency = same->frequency;
        height = same->heightDb;
    } else {
        // Not among the half's bumps: what is there at that place, if anything.
        const GridTables & g = gridTables();
        const int centre = (int)floor(log2(p.frequency / kGridLoHz) * kGridPerOctave + 0.5);
        BellFit fit;
        if (fitBell(half.responseDb, centre, g.cLo, g.cHi, fit, broad ? kFitSpan : kNarrowFitSpan, broad ? 0 : kNarrowQIndex)) {
            frequency = g.frequency[(size_t)fit.centre];
            height = fit.gainDb;
        }
    }
    p.octaveSd = std::max(p.octaveSd, fabs(log2(frequency / p.frequency)));
    p.heightSd = std::max(p.heightSd, fabs(height - p.heightDb));
    return height;
}

void findBumps(Shape & r)
{
    const GridTables & g = gridTables();
    const int n = g.n;

    // The trend: Hann smoothing two octaves either side, re-run with bumps
    // weighted down so that the one being looked for does not lift its own
    // baseline. It finds the bumps and is drawn; their size comes from the fit.
    auto robustTrend = [&](int span, std::vector<double> & trend) {
        const std::vector<double> & kern = span == kLocalSpan ? g.localKernel : g.wideKernel;
        std::vector<double> wt((size_t)n, 1.0);
        trend.resize((size_t)n);
        for (int pass = 0; pass < 4; ++pass) {
            for (int j = 0; j < n; ++j) {
                double s = 0.0, sw = 0.0;
                for (int i = std::max(0, j - span); i <= std::min(n - 1, j + span); ++i) {
                    const double k = kern[(size_t)(i - j + span)];
                    s  += k * wt[(size_t)i] * r.responseDb[(size_t)i];
                    sw += k * wt[(size_t)i];
                }
                trend[(size_t)j] = s / sw;
            }
            for (int i = 0; i < n; ++i) {
                const double e = std::max(0.0, r.responseDb[(size_t)i] - trend[(size_t)i]);
                wt[(size_t)i] = 1.0 / (1.0 + e * e);
            }
        }
    };
    robustTrend(2 * kGridPerOctave, r.trendDb);
    std::vector<double> localTrend;
    robustTrend(kLocalSpan, localTrend);

    const int cLo = g.cLo, cHi = g.cHi;
    double off = 0.0;
    for (int j = cLo; j <= cHi; ++j) off += r.trendDb[(size_t)j];
    off /= cHi - cLo + 1;
    for (int j = 0; j < n; ++j) {
        r.responseDb[(size_t)j] -= off;
        r.trendDb[(size_t)j] -= off;
        localTrend[(size_t)j] -= off;
    }

    // Bumps: local maxima of an excess inside the band's range, each fitted
    // with a bell. Against the wide trend first, with the full range of Q:
    // that finds lone resonances, narrow or broad, and sizes them right.
    // Then against the local trend, Q 1.4 and up: that finds the narrow ones
    // standing on a broad hump, which the wide fit swallows into one low-Q
    // bell. A narrow bump is what the room rings at and what the Reverb cut
    // is for, so narrow bumps rank first; the broadest bell is still offered,
    // and leaves the answer unsure, when it is taller than every narrow one.
    struct Cand { Peak pk; bool broad; };
    std::vector<Cand> cands;
    auto scan = [&](const std::vector<double> & trend, int span, int qMin) {
        std::vector<double> e((size_t)n);
        for (int j = 0; j < n; ++j) e[(size_t)j] = r.responseDb[(size_t)j] - trend[(size_t)j];
        for (int j = std::max(1, cLo); j <= std::min(n - 2, cHi); ++j) {
            const double em = e[(size_t)j - 1], e0 = e[(size_t)j], ep = e[(size_t)j + 1];
            if (!(e0 >= em && e0 > ep) || e0 < 1.0) continue;

            Peak pk;
            pk.frequency = r.frequency[(size_t)j];
            pk.heightDb = e0;

            // Width at half height, in octaves, as a fallback should the fit
            // find no bell; one side stands in for the other if it runs off.
            const double half = 0.5 * pk.heightDb;
            double left = -1.0, right = -1.0;
            for (int i = j; i > 0; --i) {
                if (e[(size_t)i - 1] <= half) {
                    const double t = (e[(size_t)i] - half) / (e[(size_t)i] - e[(size_t)i - 1]);
                    left = ((double)(j - i) + t) / kGridPerOctave;
                    break;
                }
            }
            for (int i = j; i + 1 < n; ++i) {
                if (e[(size_t)i + 1] <= half) {
                    const double t = (e[(size_t)i] - half) / (e[(size_t)i] - e[(size_t)i + 1]);
                    right = ((double)(i - j) + t) / kGridPerOctave;
                    break;
                }
            }
            if (left < 0.0 && right < 0.0) left = right = 1.0;
            else if (left < 0.0) left = right;
            else if (right < 0.0) right = left;
            const double bw = std::max(left + right, 0.05);
            pk.q = 1.0 / (2.0 * sinh(0.5 * log(2.0) * bw));

            // That is only a first guess: a bell's skirts reach well past its
            // half-height points, and the trend follows them, so a broad bump
            // reads low and narrow. The fit asks the question directly.
            // A fitted bell far taller than the bump that can be seen is the
            // fit explaining the trend's curvature rather than the bump, and
            // the first guess stands.
            BellFit fit;
            if (fitBell(r.responseDb, j, cLo, cHi, fit, span, qMin) && fit.gainDb <= 2.0 * e0 + 1.0) {
                pk.frequency = r.frequency[(size_t)fit.centre];
                pk.q = fit.q;
                pk.heightDb = fit.gainDb;
            }
            if (qMin > 0) pk.q = std::max(kNarrowQ, pk.q);
            pk.q = std::max(0.5, std::min(8.0, pk.q));
            pk.q = floor(pk.q * 10.0 + 0.5) / 10.0;
            pk.frequency = std::max(kSearchLoHz, std::min(kSearchHiHz, pk.frequency));
            pk.gainDb = -floor(std::min(pk.heightDb, 12.0) * 2.0 + 0.5) / 2.0;
            cands.push_back(Cand{ pk, pk.q < kNarrowQ });
        }
    };
    scan(r.trendDb, kFitSpan, 0);
    scan(localTrend, kNarrowFitSpan, kNarrowQIndex);

    std::sort(cands.begin(), cands.end(), [](const Cand & a, const Cand & b) {
        if (a.broad != b.broad) return !a.broad;
        return a.pk.heightDb > b.pk.heightDb;
    });

    // Narrow bumps, tallest first, one per third of an octave; then the
    // tallest broad one if it out-tops them, in the last place if need be.
    // Narrow bumps too small to suggest do not stand in front of a broad hump
    // that is tall enough: the hump comes first and they follow it (a Köln
    // milonga: 356 and 511 Hz at +2.3 dB on a 504 Hz Q 0.7 hump of +9.6 dB).
    r.peaks = 0;
    r.broadTaller = false;
    if (cands.empty()) return;
    const Cand * broad = nullptr;
    for (const Cand & c : cands) if (c.broad && (!broad || c.pk.heightDb > broad->pk.heightDb)) broad = &c;
    const bool narrowWeak = cands.front().broad || cands.front().pk.heightDb < kMinSuggestDb;
    const bool broadFirst = broad && narrowWeak && broad->pk.heightDb >= kMinSuggestDb;
    const bool showBroad = broad && (cands.front().broad || broad->pk.heightDb > cands.front().pk.heightDb);
    if (broadFirst) r.peak[r.peaks++] = broad->pk;
    const int narrowSlots = showBroad && !broadFirst ? kMaxPeaks - 1 : kMaxPeaks;
    for (const Cand & c : cands) {
        if (c.broad || r.peaks >= narrowSlots) continue;
        bool dup = false;
        for (int k = 0; k < r.peaks; ++k) if (r.peak[k].q >= kNarrowQ && near(c.pk, r.peak[k], 1.0 / 3.0)) dup = true;
        if (!dup) r.peak[r.peaks++] = c.pk;
    }
    if (showBroad && !broadFirst) {
        r.broadTaller = r.peaks > 0;
        r.peak[r.peaks++] = broad->pk;
    }
}

} // anonymous namespace

//! The block's band powers, frame by frame, the matched output's from `best` on.
void Analyzer::keepFrames(size_t best, std::vector<float> & frames)
{
    static const BandTable table;
    frames.resize(kModelBlock);
    const size_t N = m_hist.size();
    float * re = m_re.data();
    float * im = m_im.data();
    for (int t = 0; t < kModelFrames; ++t) {
        const size_t f0 = (size_t)(t * kModelHop);
        for (int i = 0; i < kModelFrame; ++i) {
            const float w = m_window[(size_t)i * 2];
            re[i] = w * m_hist[(m_histPos + best + f0 + (size_t)i) % N];
            im[i] = w * m_mic[f0 + (size_t)i];
        }
        m_fft.run(re, im, kModelFrame, false);
        double px[kModelFrame / 2 + 1], py[kModelFrame / 2 + 1];
        for (int k = 0; k <= kModelFrame / 2; ++k) {
            const int kc = (kModelFrame - k) & (kModelFrame - 1);
            const double hr = 0.5 * (re[k] + re[kc]), hi = 0.5 * (im[k] - im[kc]);
            const double yr = 0.5 * (im[k] + im[kc]), yi = -0.5 * (re[k] - re[kc]);
            px[k] = hr * hr + hi * hi;
            py[k] = yr * yr + yi * yi;
        }
        for (int b = 0; b < kModelBands; ++b) {
            double sx = 0.0, sy = 0.0;
            for (size_t i = table.w0[b]; i < table.w0[b + 1]; ++i) {
                const int k = table.k0[b] + (int)(i - table.w0[b]);
                sx += table.weight[i] * px[k];
                sy += table.weight[i] * py[k];
            }
            float * p = frames.data() + (size_t)b * 2 * kModelFrames;
            p[t] = (float)sx;
            p[kModelFrames + t] = (float)sy;
        }
    }
}

void Analyzer::setSeparate(bool on)
{
    if (on == m_separate) return;
    m_separate = on;
    updateResponse();
}

void Analyzer::updateResponse()
{
    Result & r = m_result;
    if (r.matched < 3) return;

    Shape full;
    RoomFit fit;
    bool separate = false;
    if (m_separate) {
        fitRoom(m_blocks, fit);
        separate = analyseRoom(fit, std::vector<double>(fit.blocks, 1.0), full);
        if (separate && (int)fit.blocks >= kMinBlocks)
            spread(fit.blocks, full, [&](const std::vector<double> & times, std::vector<double> & resp) { return roomResponse(fit, times, resp); });
    } else {
        analyseSpectra(m_sxx.data(), m_syy.data(), full);
        const size_t blocks = m_blocks.size();
        std::vector<double> sx, sy;
        if ((int)blocks >= kMinBlocks)
            spread(blocks, full, [&](const std::vector<double> & times, std::vector<double> & resp) {
                sx.assign((size_t)kBins, 0.0);
                sy.assign((size_t)kBins, 0.0);
                for (size_t b = 0; b < blocks; ++b) {
                    if (!(times[b] > 0.0)) continue;
                    const float * p = m_blocks[b].spectra.data();
                    for (size_t k = 0; k < (size_t)kBins; ++k) { sx[k] += times[b] * p[k]; sy[k] += times[b] * p[kBins + k]; }
                }
                spectraResponse(sx.data(), sy.data(), resp);
                return true;
            });
    }

    // With the noise taken out the curve is the truer one and the rougher one,
    // and some of its bumps are chance. Those do not survive the draws.
    r.unsteady = m_separate && !separate;
    if (separate && (int)fit.blocks >= kMinBlocks) {
        int kept = 0;
        for (int i = 0; i < full.peaks; ++i) {
            if (full.peak[i].heightDb >= kMinSteady * full.peak[i].heightSd) full.peak[kept++] = full.peak[i];
            else if (full.peak[i].heightDb >= kMinSuggestDb) r.unsteady = true;
        }
        if (kept < full.peaks) full.broadTaller = false;
        full.peaks = kept;
    }
    r.frequency.swap(full.frequency);
    r.responseDb.swap(full.responseDb);
    r.trendDb.swap(full.trendDb);
    r.peaks = full.peaks;
    for (int i = 0; i < full.peaks; ++i) r.peak[i] = full.peak[i];

    r.sure = true;
    r.contested = false;
    r.options = 0;

    // Each half of the walk on its own. Half the data is noisier, and a half
    // has been seen to fit a bump the whole walk does not have. Its main bump
    // counts only if the whole walk found it too, and is then offered with the
    // whole walk's numbers.
    Peak halfMain[2];           // the half's own reading
    int halfTop[2];             // and which of the whole walk's bumps it is
    double reading[2][kMaxPeaks] = {};      // how tall each half has each of them
    int halves = 0;
    const size_t blocks = m_blocks.size();
    if (r.peaks > 0 && (int)blocks >= kMinBlocks) {
        for (int h = 0; h < 2; ++h) {
            Shape s;
            if (separate) {
                std::vector<double> times(fit.blocks, 0.0);
                for (size_t b = 0; b < fit.blocks; ++b) if ((b < fit.blocks / 2) == (h == 0)) times[b] = 1.0;
                if (!analyseRoom(fit, times, s)) continue;
            } else {
                const size_t b0 = h == 0 ? 0 : blocks / 2, b1 = h == 0 ? blocks / 2 : blocks;
                std::vector<double> sx((size_t)kBins, 0.0), sy((size_t)kBins, 0.0);
                for (size_t b = b0; b < b1; ++b) {
                    const float * p = m_blocks[b].spectra.data();
                    for (int k = 0; k < kBins; ++k) { sx[(size_t)k] += p[k]; sy[(size_t)k] += p[kBins + k]; }
                }
                analyseSpectra(sx.data(), sy.data(), s);
            }
            for (int i = 0; i < r.peaks; ++i) reading[h][i] = widenByHalf(r.peak[i], s);
            if (s.peaks == 0 || s.peak[0].heightDb < kMinSuggestDb) continue;
            int match = -1;
            for (int i = 0; i < r.peaks && match < 0; ++i)
                if (near(s.peak[0], r.peak[i], 1.0 / 3.0)) match = i;
            if (match < 0) continue;
            halfMain[halves] = s.peak[0];
            halfTop[halves++] = match;
        }

        // A bump that may as well be half its height or double is not worth
        // cutting yet, and is held back until more walking pins it down. But
        // a bump that is one half's main one and missing from the other is the
        // room differing from end to end, if the other half has a main one of
        // its own: it is offered still, after those that hold all through.
        int order[kMaxPeaks], kept = 0, ends[kMaxPeaks], endCount = 0;
        double held = 0.0;
        for (int i = 0; i < r.peaks; ++i) {
            const Peak & p = r.peak[i];
            if (repeatDb(p) < kMaxRepeat * p.heightDb) { order[kept++] = i; continue; }
            const bool end = halves == 2 && halfTop[0] != halfTop[1]
                && ((i == halfTop[0] && reading[1][i] < kMinSuggestDb) || (i == halfTop[1] && reading[0][i] < kMinSuggestDb));
            if (end) ends[endCount++] = i;
            else held = std::max(held, p.heightDb);
        }
        for (int i = 0; i < endCount; ++i) order[kept++] = ends[i];
        // What is left may start with a narrow bump too small to suggest, in
        // front of one that is not: as in findBumps(), that one leads.
        for (int i = 1; i < kept && r.peak[order[0]].heightDb < kMinSuggestDb; ++i)
            if (r.peak[order[i]].heightDb >= kMinSuggestDb) std::rotate(order, order + i, order + i + 1);

        if (held >= kMinSuggestDb) r.unsteady = true;
        r.contested = kept > 0 && held >= kAmbiguousRatio * r.peak[order[0]].heightDb;
        if (full.broadTaller) {
            const int * broad = std::find(order, order + kept, r.peaks - 1);
            full.broadTaller = broad != order && broad != order + kept;
        }
        Peak was[kMaxPeaks];
        std::copy(r.peak, r.peak + kMaxPeaks, was);
        for (int i = 0; i < kept; ++i) r.peak[i] = was[order[i]];
        r.peaks = kept;
        int n = 0;
        for (int h = 0; h < halves; ++h) {
            const int at = (int)(std::find(order, order + kept, halfTop[h]) - order);
            if (at == kept) continue;
            halfMain[n] = halfMain[h];
            halfTop[n++] = at;
        }
        halves = n;
        if (endCount > 0) r.sure = false;
    }
    if (r.peaks == 0) return;
    const Peak & top = r.peak[0];

    // Two ways of being unsure which bump is the room's main one. A runner-up
    // nearly as tall: the measurement cannot rank them. Or the two halves of
    // the walk each pointing somewhere else: the answer depends on where in
    // the room one stands, and a static cut has to be a compromise chosen by
    // ear.
    if (r.peaks > 1 && r.peak[1].heightDb >= kAmbiguousRatio * top.heightDb) r.sure = false;
    // A broad hump taller than the narrow bump on it: a cut for the bump or
    // one for the hump are different things, and only the ear can choose.
    if (full.broadTaller) r.sure = false;
    for (int h = 0; h < halves; ++h)
        if (halfTop[h] != 0 && !near(halfMain[h], top, kAgreeOctaves)) r.sure = false;

    r.option[r.options++] = top;
    if (r.sure) return;
    // A broad bell is a different cut from a narrow one beside it, so it is
    // never dropped for being near one.
    auto broad = [](const Peak & p) { return p.q < kNarrowQ; };
    auto offer = [&](const Peak & p) {
        if (r.options >= kMaxPeaks) return;
        for (int k = 0; k < r.options; ++k)
            if (broad(p) == broad(r.option[k]) && near(p, r.option[k], 1.0 / 3.0)) return;
        r.option[r.options++] = p;
    };
    // The halves' choices first, then the rest of the whole walk's bumps.
    for (int h = 0; h < halves; ++h) offer(r.peak[halfTop[h]]);
    for (int i = 1; i < r.peaks; ++i) offer(r.peak[i]);
}

// ---------------------------------------------------------------------------
// Tap
// ---------------------------------------------------------------------------

namespace tap {

std::atomic<int> g_open(0);

namespace {

//! The ring, written by pushMono() and read by drain(). Samples are numbered
//! from the start of the process: s_write is how many were ever pushed, and
//! sample k lives at s_ring[k & kMask]. A rate change is a record of the
//! number of the first sample at the new rate, in a ring of its own, written
//! before that sample is.
const unsigned kOrder   = 20;
const size_t   kSize    = (size_t)1 << kOrder;
const size_t   kMask    = kSize - 1;
const size_t   kChanges = 64;

struct Change {
    uint64_t at;
    unsigned rate;
};

float                 s_ring[kSize];
std::atomic<uint64_t> s_write(0);
Change                s_change[kChanges];
std::atomic<uint64_t> s_changes(0);
std::atomic_flag      s_pushing = ATOMIC_FLAG_INIT;
unsigned              s_pushRate = 0;     //!< the pushing side's, under s_pushing

//! The drain's side, under s_drain. It keeps at most half the ring behind
//! the writer, so the stretch it copies is not the one being overwritten
//! unless half a million samples go in during the copy.
std::mutex s_drain;
uint64_t   s_read       = 0;
uint64_t   s_changeRead = 0;
unsigned   s_readRate   = 0;

//! Puts the drain level with the writer: what was pushed so far is dropped,
//! and the rate is the last one recorded.
void catchUp()
{
    const uint64_t changes = s_changes.load(std::memory_order_acquire);
    s_read = s_write.load(std::memory_order_acquire);
    s_changeRead = changes;
    s_readRate = changes > 0 ? s_change[(changes - 1) % kChanges].rate : 0;
}

} // anonymous namespace

void open()
{
    std::lock_guard<std::mutex> lock(s_drain);
    if (g_open.fetch_add(1) == 0) catchUp();
}

void close()
{
    g_open.fetch_sub(1);
}

void pushMono(const float * mono, size_t n, unsigned rate)
{
    if (n == 0 || rate == 0) return;
    if (s_pushing.test_and_set(std::memory_order_acquire)) return;

    uint64_t w = s_write.load(std::memory_order_relaxed);
    if (rate != s_pushRate) {
        const uint64_t k = s_changes.load(std::memory_order_relaxed);
        s_change[k % kChanges].at = w;
        s_change[k % kChanges].rate = rate;
        s_changes.store(k + 1, std::memory_order_release);
        s_pushRate = rate;
    }
    // At most a ring's worth: the rest would only overwrite itself.
    if (n > kSize) { mono += n - kSize; n = kSize; }
    const size_t at = (size_t)(w & kMask);
    const size_t first = std::min(n, kSize - at);
    memcpy(s_ring + at, mono, first * sizeof(float));
    memcpy(s_ring, mono + first, (n - first) * sizeof(float));
    s_write.store(w + n, std::memory_order_release);

    s_pushing.clear(std::memory_order_release);
}

void drain(std::vector<Segment> & out)
{
    std::lock_guard<std::mutex> lock(s_drain);

    // Changes first, then samples: a change is published before the samples
    // it is about, so every sample read below has its rate recorded already.
    const uint64_t changes = s_changes.load(std::memory_order_acquire);
    const uint64_t w = s_write.load(std::memory_order_acquire);

    if (changes - s_changeRead > kChanges) s_changeRead = changes - kChanges;
    if (w - s_read > kSize / 2) s_read = w - kSize / 2;

    while (s_read < w) {
        // The rate in force at s_read, and where it next changes.
        uint64_t end = w;
        while (s_changeRead < changes) {
            const Change & c = s_change[s_changeRead % kChanges];
            if (c.at > s_read) { end = std::min<uint64_t>(c.at, w); break; }
            s_readRate = c.rate;
            ++s_changeRead;
        }
        if (end <= s_read) break;

        const size_t n = (size_t)(end - s_read);
        if (s_readRate != 0) {
            if (out.empty() || out.back().rate != s_readRate) {
                out.push_back(Segment());
                out.back().rate = s_readRate;
            }
            std::vector<float> & v = out.back().samples;
            const size_t at = (size_t)(s_read & kMask);
            const size_t first = std::min(n, kSize - at);
            v.insert(v.end(), s_ring + at, s_ring + at + first);
            v.insert(v.end(), s_ring, s_ring + (n - first));
        }
        s_read = end;
    }
}

} // namespace tap

} // namespace paraeq_calib
