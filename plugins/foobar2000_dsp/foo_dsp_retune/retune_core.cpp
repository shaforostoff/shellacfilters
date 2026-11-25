/* ========================================
 *  foo_dsp_retune - DSP core
 *
 *  See retune_core.h for what this is and why it is built the way it is.
 * ======================================== */

#include "retune_core.h"

#include <math.h>
#include <string.h>

namespace retune {

namespace {

const double kPi = 3.14159265358979323846;

//! Table points per zero crossing. Linear interpolation between them is
//! within 2e-5 of the true kernel, about -94 dB, which is below the window's
//! own stopband; the table is 24 kB, which stays in a 2014 core's L2.
const int kL = 256;

const int kTableLen = Resampler::kZeros * kL;

//! The window. 7 trades the 70 dB stopband against the transition width
//! that 24 zero crossings allow.
const double kBeta = 7.0;

//! Where the passband ends, as a fraction of Nyquist, before the ratio has
//! its say. Below 1 so that the -6 dB point sits under Nyquist rather than on
//! it: the little that leaks there is in the top half-kilohertz, where a 78
//! has nothing to leak.
const double kCut = 0.96;

//! Glide time constant, in seconds: a quick motor rather than a heavy platter.
const double kGlideSeconds = 0.04;

double besselI0(double x) {
    // Power series; converges fast for the arguments a window asks for.
    double sum = 1.0, term = 1.0;
    const double q = x * x * 0.25;
    for (int k = 1; k < 64; ++k) {
        term *= q / ((double)k * (double)k);
        sum += term;
        if (term < sum * 1e-17) break;
    }
    return sum;
}

//! One side of the windowed sinc, sampled at x = i / kL zero crossings, with
//! two zeros past the end so the interpolation never needs a bounds check
//! inside the support.
const float * kernel() {
    static const std::vector<float> table = [] {
        std::vector<float> t((size_t)kTableLen + 2, 0.0f);
        const double i0b = besselI0(kBeta);
        for (int i = 0; i < kTableLen; ++i) {
            const double x = (double)i / kL;
            const double sinc = (i == 0) ? 1.0 : sin(kPi * x) / (kPi * x);
            const double u = x / Resampler::kZeros;
            const double w = besselI0(kBeta * sqrt(1.0 - u * u)) / i0b;
            t[(size_t)i] = (float)(sinc * w);
        }
        return t;
    }();
    return table.data();
}

double clampRatio(double r) {
    const double lo = ratioOfPercent(kMinPercent);
    const double hi = ratioOfPercent(kMaxPercent);
    if (r != r) return 1.0;
    if (r < lo) return lo;
    if (r > hi) return hi;
    return r;
}

//! Cutoff, as a fraction of the input's Nyquist, for a ratio.
inline double cutFor(double step) {
    return step > 1.0 ? kCut / step : kCut;
}

inline int halfWidthFor(double cut) {
    return (int)ceil((double)Resampler::kZeros / cut);
}

} // anonymous namespace

double ratioOfPercent(double percent) { return 1.0 + percent / 100.0; }

double centsOfPercent(double percent) {
    return 1200.0 * log(ratioOfPercent(percent)) / log(2.0);
}

double percentOfCents(double cents) {
    return (pow(2.0, cents / 1200.0) - 1.0) * 100.0;
}

void Params::sanitize() {
    if (!(percent == percent)) percent = 0.0f;
    if (percent < (float)kMinPercent) percent = (float)kMinPercent;
    if (percent > (float)kMaxPercent) percent = (float)kMaxPercent;
}

int Resampler::maxHalfWidth() {
    return halfWidthFor(cutFor(ratioOfPercent(kMaxPercent)));
}

Resampler::Resampler()
    : m_channels(0), m_rate(44100.0), m_target(1.0), m_step(1.0), m_glide(0.0),
      m_ipos(0), m_frac(0.0), m_frames(0), m_hwMax(maxHalfWidth())
{
    kernel();   // build the table here rather than on the audio thread
}

void Resampler::configure(unsigned channels, double sampleRate, double ratio) {
    m_channels = channels;
    m_rate = (sampleRate > 0.0) ? sampleRate : 44100.0;
    m_glide = 1.0 - exp(-1.0 / (kGlideSeconds * m_rate));
    m_target = clampRatio(ratio);
    m_w.assign((size_t)(2 * m_hwMax + 2), 0.0f);
    m_buf.assign((size_t)(m_hwMax * 4 + 8192) * channels, 0.0f);
    reset();
}

void Resampler::setRatio(double ratio) {
    m_target = clampRatio(ratio);
}

void Resampler::reset() {
    m_step = m_target;
    // History of silence ahead of the first frame, so the first output is
    // centred on the first input frame and nothing is lost at the start.
    m_frames = (size_t)m_hwMax;
    const size_t n = m_frames * m_channels;
    if (m_buf.size() < n) m_buf.resize(n);
    if (n) memset(&m_buf[0], 0, n * sizeof(float));
    m_ipos = (size_t)m_hwMax;
    m_frac = 0.0;
}

double Resampler::latencyFrames() const {
    const double held = (double)m_frames - (double)m_ipos - m_frac;
    return held > 0.0 ? held / m_step : 0.0;
}

size_t Resampler::process(const float * in, size_t frames, std::vector<float> & out) {
    if (m_channels == 0) return 0;
    if (frames) {
        const size_t need = (m_frames + frames) * m_channels;
        if (m_buf.size() < need) m_buf.resize(need);
        memcpy(&m_buf[m_frames * m_channels], in, frames * m_channels * sizeof(float));
        m_frames += frames;
    }
    const size_t n = run((size_t)-1, out);
    discardConsumed();
    return n;
}

size_t Resampler::drain(std::vector<float> & out) {
    if (m_channels == 0) return 0;
    const size_t end = m_frames;
    const size_t pad = (size_t)m_hwMax + 1;
    const size_t need = (m_frames + pad) * m_channels;
    if (m_buf.size() < need) m_buf.resize(need);
    memset(&m_buf[m_frames * m_channels], 0, pad * m_channels * sizeof(float));
    m_frames += pad;
    const size_t n = run(end, out);
    reset();
    return n;
}

size_t Resampler::run(size_t limitFrames, std::vector<float> & out) {
    const unsigned ch = m_channels;
    const size_t start = out.size();

    // Room for every output the held frames could make, so the loop writes
    // through a pointer rather than growing the vector a frame at a time.
    {
        const double held = (double)m_frames - (double)m_ipos - m_frac;
        const double slowest = (m_step < m_target) ? m_step : m_target;
        const size_t most = held > 0.0 ? (size_t)(held / slowest) + 2 : 0;
        out.resize(start + most * ch);
    }
    const size_t capacity = (out.size() - start) / ch;

    const float * const T = kernel();
    float * const w = m_w.data();
    size_t produced = 0;

    while (produced < capacity) {
        const size_t ip = m_ipos;
        if (ip >= limitFrames) break;
        const double frac = m_frac;

        float * const o = &out[start + produced * ch];

        if (frac == 0.0 && m_step == 1.0 && m_target == 1.0) {
            // Unity on a whole frame: the input, untouched.
            if (ip >= m_frames) break;
            memcpy(o, &m_buf[ip * ch], ch * sizeof(float));
        } else {
            const double cut = cutFor(m_step);
            const int hw = halfWidthFor(cut);
            if (ip + (size_t)hw >= m_frames) break;

            const int taps = 2 * hw;
            const double scale = cut * kL;
            const float fcut = (float)cut;
            for (int k = 0; k < taps; ++k) {
                const double t = (double)(k - hw + 1) - frac;
                const double x = (t < 0.0 ? -t : t) * scale;
                const int i = (int)x;
                float v = 0.0f;
                if (i < kTableLen) {
                    const float f = (float)(x - (double)i);
                    v = T[i] + f * (T[i + 1] - T[i]);
                }
                w[k] = v * fcut;
            }

            const float * p = &m_buf[(ip - (size_t)hw + 1) * ch];
            if (ch == 2) {
                float a0 = 0.0f, a1 = 0.0f;
                for (int k = 0; k < taps; ++k) {
                    a0 += w[k] * p[2 * k];
                    a1 += w[k] * p[2 * k + 1];
                }
                o[0] = a0; o[1] = a1;
            } else if (ch == 1) {
                float a = 0.0f;
                for (int k = 0; k < taps; ++k) a += w[k] * p[k];
                o[0] = a;
            } else {
                for (unsigned c = 0; c < ch; ++c) {
                    float a = 0.0f;
                    for (int k = 0; k < taps; ++k) a += w[k] * p[(size_t)k * ch + c];
                    o[c] = a;
                }
            }
        }

        ++produced;
        m_frac += m_step;
        const double whole = floor(m_frac);
        m_ipos += (size_t)whole;
        m_frac -= whole;

        if (m_step != m_target) {
            m_step += (m_target - m_step) * m_glide;
            const double d = m_target - m_step;
            if (d < 1e-9 && d > -1e-9) m_step = m_target;
        }
    }

    out.resize(start + produced * ch);
    return produced;
}

void Resampler::discardConsumed() {
    const size_t ip = m_ipos;
    if (ip <= (size_t)m_hwMax) return;
    size_t drop = ip - (size_t)m_hwMax;
    if (drop > m_frames) drop = m_frames;
    const size_t keep = m_frames - drop;
    if (keep) memmove(&m_buf[0], &m_buf[drop * m_channels], keep * m_channels * sizeof(float));
    m_frames = keep;
    m_ipos -= drop;
}

} // namespace retune
