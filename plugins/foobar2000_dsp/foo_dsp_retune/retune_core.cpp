/* ========================================
 *  foo_dsp_retune - DSP core
 *
 *  See retune_core.h for what this is and why it is built the way it is.
 * ======================================== */

#include "retune_core.h"

#include <math.h>
#include <string.h>

// No multiply-add is fused anywhere in here, so a build gives the same bits on
// every architecture: clang fuses them on AArch64 unless told not to. The sums
// the output rests on are also written a statement apart, for compilers that
// do not know the pragma.
#if defined(__clang__)
#pragma STDC FP_CONTRACT OFF
#endif

#if defined(_M_X64) || defined(__x86_64__) || defined(__SSE2__) || \
    (defined(_M_IX86_FP) && _M_IX86_FP >= 2)
#include <emmintrin.h>
#define RETUNE_SSE2 1
#elif defined(__aarch64__) || defined(_M_ARM64)
#include <arm_neon.h>
#define RETUNE_NEON 1
#endif

namespace retune {

namespace {

const int kZeros = 32;
const double kPi = 3.14159265358979323846;

//! Table points per zero crossing. Linear interpolation between them is
//! within 2e-5 of the true kernel at any one weight; summed over the taps it
//! is below the window's own stopband (512 points measure the same). The
//! table is 32 kB and its pairs copy 64 kB, which stay in a 2014 core's L2.
const int kL = 256;

const int kTableLen = kZeros * kL;

//! The window. 8.6 trades a stopband some 90 dB down against the transition
//! width that 32 zero crossings allow: a tone comes out clean to -100 dB,
//! where 24 crossings and 7 gave -84, at about 1.27x the cost.
const double kBeta = 8.6;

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
            const double u = x / kZeros;
            const double w = besselI0(kBeta * sqrt(1.0 - u * u)) / i0b;
            t[(size_t)i] = (float)(sinc * w);
        }
        return t;
    }();
    return table.data();
}

#if defined(RETUNE_SSE2) || defined(RETUNE_NEON)
//! The same table as neighbours side by side, {T[i], T[i + 1]} at 2i, so one
//! 8-byte load fetches both ends of an interpolation; then {0, 0} pairs, kL of
//! them, past the end. A tap's x is under hw * cut * kL, and hw = ceil(kZeros /
//! cut) is under kZeros / cut + 1, so its index is under kTableLen + kL: the
//! NEON path reads zeros there without a bounds check.
const float * kernelPairs() {
    static const std::vector<float> pairs = [] {
        const float * T = kernel();
        std::vector<float> p((size_t)(kTableLen + kL + 1) * 2, 0.0f);
        for (int i = 0; i < kTableLen; ++i) {
            p[(size_t)i * 2]     = T[i];
            p[(size_t)i * 2 + 1] = T[i + 1];
        }
        return p;
    }();
    return pairs.data();
}
#endif

#ifdef RETUNE_SSE2
inline void storeWeights(float * w, __m128 v) { _mm_storeu_ps(w, v); }
inline void storeWeights(double * w, __m128 v) {
    _mm_storeu_pd(w,     _mm_cvtps_pd(v));
    _mm_storeu_pd(w + 2, _mm_cvtps_pd(_mm_movehl_ps(v, v)));
}

inline void mac2(float * o, const float * w, const float * p, int taps) {
    __m128 a = _mm_setzero_ps();
    for (int k = 0; k < taps; ++k) {
        const __m128 x = _mm_castpd_ps(_mm_load_sd((const double *)(p + 2 * k)));
        a = _mm_add_ps(a, _mm_mul_ps(_mm_set1_ps(w[k]), x));
    }
    _mm_storel_pi((__m64 *)o, a);
}
inline void mac2(double * o, const double * w, const double * p, int taps) {
    __m128d a = _mm_setzero_pd();
    for (int k = 0; k < taps; ++k)
        a = _mm_add_pd(a, _mm_mul_pd(_mm_set1_pd(w[k]), _mm_loadu_pd(p + 2 * k)));
    _mm_storeu_pd(o, a);
}
#endif

#ifdef RETUNE_NEON
inline void storeWeightsNeon(float * w, float32x4_t v) { vst1q_f32(w, v); }
inline void storeWeightsNeon(double * w, float32x4_t v) {
    vst1q_f64(w,     vcvt_f64_f32(vget_low_f32(v)));
    vst1q_f64(w + 2, vcvt_high_f64_f32(v));
}
#endif

//! One output's weights, w[k] for the tap at k - hw + 1 - frac input frames
//! from the centre, already scaled by `fcut`. The SSE2 path does four at a
//! time, so it writes up to three past `taps`; it does every sum in the same
//! precision and order as the plain loop and gives the same bits.
template <typename S>
void kernelWeights(S * w, int taps, int hw, double frac, double scale, float fcut) {
#ifdef RETUNE_SSE2
    const float * const P = kernelPairs();
    const __m128d absMask = _mm_castsi128_pd(_mm_set_epi32(0x7fffffff, -1, 0x7fffffff, -1));
    const __m128d vfrac = _mm_set1_pd(frac), vscale = _mm_set1_pd(scale);
    const __m128d four = _mm_set1_pd(4.0);
    const __m128i last = _mm_set1_epi32(kTableLen - 1), end = _mm_set1_epi32(kTableLen);
    const __m128 vcut = _mm_set1_ps(fcut);
    __m128d k0 = _mm_set_pd((double)(2 - hw), (double)(1 - hw));
    __m128d k1 = _mm_set_pd((double)(4 - hw), (double)(3 - hw));
    for (int k = 0; k < taps; k += 4) {
        const __m128d x0 = _mm_mul_pd(_mm_and_pd(_mm_sub_pd(k0, vfrac), absMask), vscale);
        const __m128d x1 = _mm_mul_pd(_mm_and_pd(_mm_sub_pd(k1, vfrac), absMask), vscale);
        const __m128i i0 = _mm_cvttpd_epi32(x0);
        const __m128i i1 = _mm_cvttpd_epi32(x1);
        const __m128 f = _mm_movelh_ps(_mm_cvtpd_ps(_mm_sub_pd(x0, _mm_cvtepi32_pd(i0))),
                                       _mm_cvtpd_ps(_mm_sub_pd(x1, _mm_cvtepi32_pd(i1))));
        // Past the table the {0, 0} pair at its end makes the weight 0, as
        // the plain loop's bounds check does.
        __m128i ii = _mm_unpacklo_epi64(i0, i1);
        const __m128i over = _mm_cmpgt_epi32(ii, last);
        ii = _mm_or_si128(_mm_andnot_si128(over, ii), _mm_and_si128(over, end));
        const int j0 = _mm_cvtsi128_si32(ii);
        const int j1 = _mm_cvtsi128_si32(_mm_shuffle_epi32(ii, 1));
        const int j2 = _mm_cvtsi128_si32(_mm_shuffle_epi32(ii, 2));
        const int j3 = _mm_cvtsi128_si32(_mm_shuffle_epi32(ii, 3));
        const __m128 lo = _mm_loadh_pi(_mm_castpd_ps(_mm_load_sd((const double *)(P + 2 * j0))),
                                       (const __m64 *)(P + 2 * j1));
        const __m128 hi = _mm_loadh_pi(_mm_castpd_ps(_mm_load_sd((const double *)(P + 2 * j2))),
                                       (const __m64 *)(P + 2 * j3));
        const __m128 a = _mm_shuffle_ps(lo, hi, _MM_SHUFFLE(2, 0, 2, 0));
        const __m128 b = _mm_shuffle_ps(lo, hi, _MM_SHUFFLE(3, 1, 3, 1));
        const __m128 v = _mm_add_ps(a, _mm_mul_ps(f, _mm_sub_ps(b, a)));
        storeWeights(w + k, _mm_mul_ps(v, vcut));
        k0 = _mm_add_pd(k0, four);
        k1 = _mm_add_pd(k1, four);
    }
#elif defined(RETUNE_NEON)
    // Four at a time, step for step the SSE2 path, so the same bits.
    const float * const P = kernelPairs();
    const float64x2_t vfrac = vdupq_n_f64(frac), vscale = vdupq_n_f64(scale);
    const float64x2_t four = vdupq_n_f64(4.0);
    const float32x4_t vcut = vdupq_n_f32(fcut);
    const double k0i[2] = { (double)(1 - hw), (double)(2 - hw) };
    const double k1i[2] = { (double)(3 - hw), (double)(4 - hw) };
    float64x2_t k0 = vld1q_f64(k0i), k1 = vld1q_f64(k1i);
    for (int k = 0; k < taps; k += 4) {
        const float64x2_t x0 = vmulq_f64(vabsq_f64(vsubq_f64(k0, vfrac)), vscale);
        const float64x2_t x1 = vmulq_f64(vabsq_f64(vsubq_f64(k1, vfrac)), vscale);
        const int64x2_t i0 = vcvtq_s64_f64(x0);
        const int64x2_t i1 = vcvtq_s64_f64(x1);
        const float32x4_t f = vcombine_f32(vcvt_f32_f64(vsubq_f64(x0, vcvtq_f64_s64(i0))),
                                           vcvt_f32_f64(vsubq_f64(x1, vcvtq_f64_s64(i1))));
        // Past the table the {0, 0} pairs make the weight 0.
        const float * const q0 = P + 2 * vgetq_lane_s64(i0, 0);
        const float * const q1 = P + 2 * vgetq_lane_s64(i0, 1);
        const float * const q2 = P + 2 * vgetq_lane_s64(i1, 0);
        const float * const q3 = P + 2 * vgetq_lane_s64(i1, 1);
        const float32x4_t lo = vcombine_f32(vld1_f32(q0), vld1_f32(q1));
        const float32x4_t hi = vcombine_f32(vld1_f32(q2), vld1_f32(q3));
        const float32x4_t a = vuzp1q_f32(lo, hi), b = vuzp2q_f32(lo, hi);
        const float32x4_t v = vmulq_f32(vaddq_f32(a, vmulq_f32(f, vsubq_f32(b, a))), vcut);
        storeWeightsNeon(w + k, v);
        k0 = vaddq_f64(k0, four);
        k1 = vaddq_f64(k1, four);
    }
#else
    const float * const T = kernel();
    for (int k = 0; k < taps; ++k) {
        const double t = (double)(k - hw + 1) - frac;
        const double x = (t < 0.0 ? -t : t) * scale;
        const int i = (int)x;
        float v = 0.0f;
        if (i < kTableLen) {
            const float f = (float)(x - (double)i);
            const float d = f * (T[i + 1] - T[i]);   // apart, so never fused
            v = T[i] + d;
        }
        w[k] = (S)(v * fcut);
    }
#endif
}

//! Outputs whose sums run side by side.
const int kBatch = 4;

#ifdef RETUNE_NEON
//! Four stereo outputs' sums, each channel of each one its own serial chain of
//! multiply then add, in tap order: the plain loop's sums, two outputs' left
//! and right to a register. `taps` is even.
inline void mac4x2(float * o[4], const float * const w[4], const float * const p[4], int taps) {
    float32x4_t ab = vdupq_n_f32(0.0f), cd = ab;
    for (int k = 0; k < taps; k += 2) {
        // z0 = {w0[k], w1[k], w0[k+1], w1[k+1]}, z1 the same of w2 and w3.
        const float32x4_t w02 = vcombine_f32(vld1_f32(w[0] + k), vld1_f32(w[2] + k));
        const float32x4_t w13 = vcombine_f32(vld1_f32(w[1] + k), vld1_f32(w[3] + k));
        const float32x4_t z0 = vzip1q_f32(w02, w13), z1 = vzip2q_f32(w02, w13);
        const float32x4_t p0 = vld1q_f32(p[0] + 2 * k), p1 = vld1q_f32(p[1] + 2 * k);
        const float32x4_t p2 = vld1q_f32(p[2] + 2 * k), p3 = vld1q_f32(p[3] + 2 * k);
        const float32x4_t xab0 = vreinterpretq_f32_f64(vzip1q_f64(vreinterpretq_f64_f32(p0), vreinterpretq_f64_f32(p1)));
        const float32x4_t xab1 = vreinterpretq_f32_f64(vzip2q_f64(vreinterpretq_f64_f32(p0), vreinterpretq_f64_f32(p1)));
        const float32x4_t xcd0 = vreinterpretq_f32_f64(vzip1q_f64(vreinterpretq_f64_f32(p2), vreinterpretq_f64_f32(p3)));
        const float32x4_t xcd1 = vreinterpretq_f32_f64(vzip2q_f64(vreinterpretq_f64_f32(p2), vreinterpretq_f64_f32(p3)));
        const float32x4_t wab0 = vzip1q_f32(z0, z0), wab1 = vzip2q_f32(z0, z0);
        const float32x4_t wcd0 = vzip1q_f32(z1, z1), wcd1 = vzip2q_f32(z1, z1);
        ab = vaddq_f32(ab, vmulq_f32(wab0, xab0));
        cd = vaddq_f32(cd, vmulq_f32(wcd0, xcd0));
        ab = vaddq_f32(ab, vmulq_f32(wab1, xab1));
        cd = vaddq_f32(cd, vmulq_f32(wcd1, xcd1));
    }
    vst1_f32(o[0], vget_low_f32(ab)); vst1_f32(o[1], vget_high_f32(ab));
    vst1_f32(o[2], vget_low_f32(cd)); vst1_f32(o[3], vget_high_f32(cd));
}
inline void mac4x2(double * o[4], const double * const w[4], const double * const p[4], int taps) {
    float64x2_t a = vdupq_n_f64(0.0), b = a, c = a, d = a;
    for (int k = 0; k < taps; k += 2) {
        const float64x2_t wa = vld1q_f64(w[0] + k), wb = vld1q_f64(w[1] + k);
        const float64x2_t wc = vld1q_f64(w[2] + k), wd = vld1q_f64(w[3] + k);
        a = vaddq_f64(a, vmulq_laneq_f64(vld1q_f64(p[0] + 2 * k), wa, 0));
        b = vaddq_f64(b, vmulq_laneq_f64(vld1q_f64(p[1] + 2 * k), wb, 0));
        c = vaddq_f64(c, vmulq_laneq_f64(vld1q_f64(p[2] + 2 * k), wc, 0));
        d = vaddq_f64(d, vmulq_laneq_f64(vld1q_f64(p[3] + 2 * k), wd, 0));
        a = vaddq_f64(a, vmulq_laneq_f64(vld1q_f64(p[0] + 2 * k + 2), wa, 1));
        b = vaddq_f64(b, vmulq_laneq_f64(vld1q_f64(p[1] + 2 * k + 2), wb, 1));
        c = vaddq_f64(c, vmulq_laneq_f64(vld1q_f64(p[2] + 2 * k + 2), wc, 1));
        d = vaddq_f64(d, vmulq_laneq_f64(vld1q_f64(p[3] + 2 * k + 2), wd, 1));
    }
    vst1q_f64(o[0], a); vst1q_f64(o[1], b); vst1q_f64(o[2], c); vst1q_f64(o[3], d);
}
#endif

//! One output's sum per channel, `taps` long.
template <typename S>
void macOne(S * o, const S * w, const S * p, unsigned ch, int taps) {
    if (ch == 2) {
#ifdef RETUNE_SSE2
        mac2(o, w, p, taps);    // both channels in one register, same sums
#else
        S a0 = 0, a1 = 0;
        for (int k = 0; k < taps; ++k) {
            const S m0 = w[k] * p[2 * k], m1 = w[k] * p[2 * k + 1];
            a0 += m0; a1 += m1;
        }
        o[0] = a0; o[1] = a1;
#endif
    } else if (ch == 1) {
        S a = 0;
        for (int k = 0; k < taps; ++k) { const S m = w[k] * p[k]; a += m; }
        o[0] = a;
    } else {
        for (unsigned c = 0; c < ch; ++c) {
            S a = 0;
            for (int k = 0; k < taps; ++k) { const S m = w[k] * p[(size_t)k * ch + c]; a += m; }
            o[c] = a;
        }
    }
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
    return (int)ceil((double)kZeros / cut);
}

} // anonymous namespace

double ratioOfPercent(double percent) { return 1.0 + percent / 100.0; }

double centsOfPercent(double percent) {
    return 1200.0 * log(ratioOfPercent(percent)) / log(2.0);
}

double percentOfCents(double cents) {
    return (pow(2.0, cents / 1200.0) - 1.0) * 100.0;
}

bool parseValue(const char * text, bool centsField, double & percentOut) {
    if (text == NULL) return false;

    // Down to plain lower-case ASCII without spaces.
    char buf[64];
    size_t n = 0;
    for (const unsigned char * p = (const unsigned char *)text; *p; ++p) {
        unsigned char c = *p;
        if (c == 0xC2 && p[1] == 0xA0) { ++p; continue; }              // no-break space
        if (c == 0xC2 && p[1] == 0xA2) { ++p; c = 'c'; }               // cent sign
        else if (c == 0xE2 && p[1] == 0x88 && p[2] == 0x92) { p += 2; c = '-'; }  // minus sign
        if (c == ' ' || c == '\t') continue;
        if (c == ',') c = '.';
        if (c >= 0x80 || n + 1 >= sizeof(buf)) return false;
        if (c >= 'A' && c <= 'Z') c = (unsigned char)(c - 'A' + 'a');
        buf[n++] = (char)c;
    }
    buf[n] = 0;

    bool cents = centsField;
    static const char * const centSuffixes[] = { "cents", "cent", "ct", "c" };
    if (n && buf[n - 1] == '%') {
        cents = false;
        --n;
    } else {
        for (const char * s : centSuffixes) {
            const size_t l = strlen(s);
            if (n >= l && memcmp(buf + n - l, s, l) == 0) { cents = true; n -= l; break; }
        }
    }
    if (n == 0) return false;

    // Sign, digits, an optional point and more digits; nothing else. By hand
    // because strtod follows the C locale and takes more than a number.
    size_t i = 0;
    bool neg = false;
    if (buf[i] == '+' || buf[i] == '-') { neg = (buf[i] == '-'); ++i; }
    double v = 0.0;
    int digits = 0;
    while (i < n && buf[i] >= '0' && buf[i] <= '9') { v = v * 10.0 + (buf[i] - '0'); ++i; ++digits; }
    if (i < n && buf[i] == '.') {
        ++i;
        double scale = 0.1;
        while (i < n && buf[i] >= '0' && buf[i] <= '9') {
            v += (buf[i] - '0') * scale; scale *= 0.1; ++i; ++digits;
        }
    }
    if (i != n || digits == 0 || digits > 12) return false;
    if (neg) v = -v;

    if (cents) {
        // Two octaves either way is past any setting; it only keeps pow sane.
        if (v < -2400.0) v = -2400.0;
        if (v >  2400.0) v =  2400.0;
        v = percentOfCents(v);
    }
    percentOut = v;
    return true;
}

void Params::sanitize() {
    const Params d = defaults();
    if (!(percent == percent)) percent = d.percent;
    if (percent < (float)kMinPercent) percent = (float)kMinPercent;
    if (percent > (float)kMaxPercent) percent = (float)kMaxPercent;
    if (!(stopSeconds == stopSeconds)) stopSeconds = d.stopSeconds;
    if (stopSeconds < (float)kMinStopSeconds) stopSeconds = (float)kMinStopSeconds;
    if (stopSeconds > (float)kMaxStopSeconds) stopSeconds = (float)kMaxStopSeconds;
    if (!(startSeconds == startSeconds)) startSeconds = d.startSeconds;
    if (startSeconds < (float)kMinStartSeconds) startSeconds = (float)kMinStartSeconds;
    if (startSeconds > (float)kMaxStartSeconds) startSeconds = (float)kMaxStartSeconds;
}

template <typename S>
int ResamplerT<S>::maxHalfWidth() {
    return halfWidthFor(cutFor(ratioOfPercent(kMaxPercent)));
}

template <typename S>
ResamplerT<S>::ResamplerT()
    : m_channels(0), m_rate(44100.0), m_target(1.0), m_step(1.0), m_glide(0.0),
      m_rampLeft(0), m_rampE(1.0), m_rampMul(1.0), m_rampA(0.0), m_rampB(0.0), m_gainRef(0.0), m_ipos(0), m_frac(0.0), m_frames(0), m_dropped(0),
      m_hwMax(maxHalfWidth())
{
    kernel();   // build the tables here rather than on the audio thread
#if defined(RETUNE_SSE2) || defined(RETUNE_NEON)
    kernelPairs();
#endif
}

template <typename S>
void ResamplerT<S>::configure(unsigned channels, double sampleRate, double ratio,
                              double holdSeconds) {
    m_channels = channels;
    m_rate = (sampleRate > 0.0) ? sampleRate : 44100.0;
    m_glide = 1.0 - exp(-1.0 / (kGlideSeconds * m_rate));
    m_target = clampRatio(ratio);
    m_w.assign((size_t)(2 * m_hwMax + 4) * kBatch, S(0));   // + 4: kernelWeights rounds up
    // Room for a chunk, the kernel's history and look-ahead, and what a
    // standstill holds until the pause lands; held input then plays out of
    // the same buffer a kMaxOut at a time.
    if (!(holdSeconds >= 0.0)) holdSeconds = 0.0;
    if (holdSeconds > kMaxHoldSeconds) holdSeconds = kMaxHoldSeconds;
    const size_t hold = (size_t)(holdSeconds * m_rate);
    m_buf.assign(((size_t)m_hwMax * 4 + kMaxBlock + hold) * channels, S(0));
    reset(m_target);
}

template <typename S>
void ResamplerT<S>::reserveOutput(std::vector<S> & out) const {
    // kMaxOut for process(); a block more for a drain with input held behind it.
    out.reserve((size_t)(kMaxOut + kMaxBlock) * m_channels);
}

template <typename S>
void ResamplerT<S>::setRatio(double ratio) {
    m_target = clampRatio(ratio);
}

template <typename S>
void ResamplerT<S>::rampTo(double ratio, double seconds, double fullSpeed) {
    const double hi = ratioOfPercent(kMaxPercent);
    if (!(ratio >= 0.0)) ratio = 0.0;
    if (ratio > hi) ratio = hi;
    m_target = ratio;
    m_gainRef = fullSpeed > 0.0 ? fullSpeed : 0.0;
    m_rampLeft = 0;

    const double k = kRampCurve;
    const bool down = (ratio == 0.0);
    // The curve's full speed: the stop's from wherever it is now if that is
    // faster (the control moved up meanwhile), the start's the target.
    const double full = down ? (m_step > m_gainRef ? m_step : m_gainRef) : ratio;
    const double total = seconds * m_rate;
    double x = full > 0.0 ? m_step / full : 1.0;
    if (x < 0.0) x = 0.0;
    if (x > 1.0) x = 1.0;

    // Where on the curve the current speed is, as E = exp(-k u).
    double e0, a, b;
    if (down) {
        const double c = 1.0 / (exp(k) - 1.0);
        e0 = (x + c) / (1.0 + c);
        a = (1.0 + c) * full;
        b = -c * full;
    } else {
        const double d = 1.0 - exp(-k);
        e0 = 1.0 - x * d;
        a = -full / d;
        b = full / d;
    }
    const double u0 = e0 > 0.0 ? -log(e0) / k : 1.0;
    const double n = floor((1.0 - u0) * total + 0.5);

    if (!down && m_step >= ratio) {
        // Already there or above it: no start to make, just a glide down.
        m_gainRef = 0.0;
        return;
    }
    if (!(n >= 1.0) || full <= 0.0) {
        m_step = ratio;
        if (!down) m_gainRef = 0.0;
        return;
    }
    m_rampLeft = (size_t)n;
    m_rampE = e0;
    m_rampMul = exp(-k / total);
    m_rampA = a;
    m_rampB = b;
}

double stopCurve(double u) {
    const double k = kRampCurve, c = 1.0 / (exp(k) - 1.0);
    return (1.0 + c) * exp(-k * u) - c;
}

double startCurve(double u) {
    const double k = kRampCurve;
    return (1.0 - exp(-k * u)) / (1.0 - exp(-k));
}

template <typename S>
void ResamplerT<S>::reset(double ratio) {
    m_target = clampRatio(ratio);
    m_step = m_target;
    m_rampLeft = 0;
    m_gainRef = 0.0;
    // History of silence ahead of the first frame, so the first output is
    // centred on the first input frame and nothing is lost at the start.
    m_frames = (size_t)m_hwMax;
    const size_t n = m_frames * m_channels;
    if (m_buf.size() < n) m_buf.resize(n);
    if (n) memset(&m_buf[0], 0, n * sizeof(S));
    m_ipos = (size_t)m_hwMax;
    m_frac = 0.0;
    m_dropped = 0;
}

template <typename S>
void ResamplerT<S>::startFrom(double speed, double ratio, double seconds) {
    reset(ratio);
    const double full = m_target;
    if (!(speed >= 0.0)) speed = 0.0;
    if (speed >= full) return;              // already there: just running
    m_step = speed;
    rampTo(full, seconds, full);
}

template <typename S>
double ResamplerT<S>::latencyFrames() const {
    const double held = (double)m_frames - (double)m_ipos - m_frac;
    // Stopped or nearly, held input has no duration in output terms; count
    // it at full speed, which is what playing it out will take.
    return held > 0.0 ? held / (m_step > 0.25 ? m_step : 1.0) : 0.0;
}

template <typename S>
size_t ResamplerT<S>::process(const S * in, size_t frames, std::vector<S> & out) {
    if (m_channels == 0) return 0;
    // Stopped, input is held for the start; past 20 s of it the host has
    // plainly not paused, and the rest is let go rather than kept forever.
    if (frames && stopped() && (double)m_frames > kMaxHoldSeconds * m_rate) frames = 0;
    if (frames) {
        const size_t need = (m_frames + frames) * m_channels;
        if (m_buf.size() < need) {
            // Standing still past what configure() made room for: straight to
            // the most a standstill holds, so it grows once rather than at
            // every doubling on the way there.
            size_t grow = need;
            if (stopped()) {
                const size_t most = ((size_t)(kMaxHoldSeconds * m_rate) + (size_t)m_hwMax * 4
                                     + kMaxBlock) * m_channels;
                if (grow < most) grow = most;
            }
            m_buf.resize(grow);
        }
        memcpy(&m_buf[m_frames * m_channels], in, frames * m_channels * sizeof(S));
        m_frames += frames;
    }
    // kMaxOut, or twice the chunk for a host handing over bigger ones than
    // kMaxBlock, so that what is held still goes down chunk by chunk.
    const size_t n = run((size_t)-1, kMaxOut + 2 * frames, out);
    discardConsumed();
    return n;
}

template <typename S>
size_t ResamplerT<S>::drain(std::vector<S> & out) {
    if (m_channels == 0) return 0;
    const size_t end = m_frames;
    const size_t pad = (size_t)m_hwMax + 1;
    const size_t need = (m_frames + pad) * m_channels;
    if (m_buf.size() < need) m_buf.resize(need);
    memset(&m_buf[m_frames * m_channels], 0, pad * m_channels * sizeof(S));
    m_frames += pad;
    const size_t n = run(end, (size_t)-1, out);
    reset();
    return n;
}

template <typename S>
size_t ResamplerT<S>::run(size_t limitFrames, size_t maxOut, std::vector<S> & out) {
    const unsigned ch = m_channels;
    const size_t start = out.size();

    // Room for what the held frames make at the slower of the two ratios in
    // play, so the loop writes through a pointer; grown if a ramp towards 0
    // makes more than that, up to maxOut. Past maxOut the input stays held for
    // the next call: near the end of a stop one chunk would otherwise make
    // seconds of output, and so would the start that plays out a standstill.
    {
        const double held = (double)m_frames - (double)m_ipos - m_frac;
        double slowest = (m_step < m_target) ? m_step : m_target;
        if (slowest < 0.25) slowest = 0.25;
        size_t most = held > 0.0 ? (size_t)(held / slowest) + 2 : 0;
        if (most > maxOut) most = maxOut;
        // Past what reserveOutput() gave: half again, so the next chunk of the
        // same size, a few frames of look-ahead longer, fits.
        const size_t need = start + most * ch;
        if (need > out.capacity()) out.reserve(need + need / 2);
        out.resize(need);
    }
    size_t capacity = (out.size() - start) / ch;

    // Up to kBatch outputs' weights are worked out first and their sums then
    // run side by side. Each sum is one serial chain, tap by tap, so four at
    // once keep the units busy where one would leave them waiting on the
    // last add; every sum keeps its order and is never fused, so the bits are
    // the same as one at a time and the same on every architecture.
    const size_t wstride = m_w.size() / kBatch;
    size_t produced = 0;

    for (;;) {
        const S * bp[kBatch];
        size_t bo[kBatch];
        int bt[kBatch];
        int btaps = -1, nb = 0;
        bool same = true, done = false;

        while (nb < kBatch) {
            if (stopped()) { done = true; break; }
            const size_t ip = m_ipos;
            if (ip >= limitFrames) { done = true; break; }
            const double frac = m_frac;

            if (produced == capacity) {
                if (capacity >= maxOut) { done = true; break; }
                capacity = capacity * 2 + 1024;
                if (capacity > maxOut) capacity = maxOut;
                out.resize(start + capacity * ch);
            }
            const size_t oi = start + produced * ch;

            if (frac == 0.0 && m_step == 1.0 && m_target == 1.0 && m_gainRef == 0.0) {
                // Unity on a whole frame: the input, untouched.
                if (ip >= m_frames) { done = true; break; }
                memcpy(&out[oi], &m_buf[ip * ch], ch * sizeof(S));
            } else {
                const double cut = cutFor(m_step);
                const int hw = halfWidthFor(cut);
                if (ip + (size_t)hw >= m_frames) { done = true; break; }

                const int taps = 2 * hw;
                // The level following the speed during a ramp folds into the
                // weights, so it costs nothing per channel.
                double gain = 1.0;
                if (m_gainRef > 0.0 && m_step < m_gainRef) gain = m_step / m_gainRef;
                kernelWeights(&m_w[(size_t)nb * wstride], taps, hw, frac, cut * kL, (float)(cut * gain));
                if (btaps < 0) btaps = taps; else if (taps != btaps) same = false;
                bt[nb] = taps;
                bp[nb] = &m_buf[(ip - (size_t)hw + 1) * ch];
                bo[nb] = oi;
                ++nb;
            }

            ++produced;
            m_frac += m_step;
            const double whole = floor(m_frac);
            m_ipos += (size_t)whole;
            m_frac -= whole;

            if (m_rampLeft) {
                if (--m_rampLeft == 0) {
                    m_step = m_target;
                    if (m_target > 0.0) m_gainRef = 0.0;   // up to speed: level is the music's again
                } else {
                    m_rampE *= m_rampMul;
                    const double up = m_rampA * m_rampE;   // apart, so never fused
                    m_step = up + m_rampB;
                    if (m_step < 0.0) m_step = 0.0;
                }
            } else if (m_step != m_target) {
                const double move = (m_target - m_step) * m_glide;   // never fused
                m_step += move;
                const double d = m_target - m_step;
                if (d < 1e-9 && d > -1e-9) m_step = m_target;
            }
        }

        const S * const w = m_w.data();
        if (nb == kBatch && same && ch <= 2) {
            const S * const w0 = w, * const w1 = w + wstride, * const w2 = w + 2 * wstride, * const w3 = w + 3 * wstride;
            const S * const p0 = bp[0], * const p1 = bp[1], * const p2 = bp[2], * const p3 = bp[3];
            if (ch == 2) {
#ifdef RETUNE_NEON
                S * o4[kBatch] = { &out[bo[0]], &out[bo[1]], &out[bo[2]], &out[bo[3]] };
                const S * const w4[kBatch] = { w0, w1, w2, w3 };
                mac4x2(o4, w4, bp, btaps);
#else
                S a0 = 0, a1 = 0, b0 = 0, b1 = 0, c0 = 0, c1 = 0, d0 = 0, d1 = 0;
                for (int k = 0; k < btaps; ++k) {
                    const S ma0 = w0[k] * p0[2 * k], ma1 = w0[k] * p0[2 * k + 1];
                    const S mb0 = w1[k] * p1[2 * k], mb1 = w1[k] * p1[2 * k + 1];
                    const S mc0 = w2[k] * p2[2 * k], mc1 = w2[k] * p2[2 * k + 1];
                    const S md0 = w3[k] * p3[2 * k], md1 = w3[k] * p3[2 * k + 1];
                    a0 += ma0; a1 += ma1; b0 += mb0; b1 += mb1;
                    c0 += mc0; c1 += mc1; d0 += md0; d1 += md1;
                }
                out[bo[0]] = a0; out[bo[0] + 1] = a1;
                out[bo[1]] = b0; out[bo[1] + 1] = b1;
                out[bo[2]] = c0; out[bo[2] + 1] = c1;
                out[bo[3]] = d0; out[bo[3] + 1] = d1;
#endif
            } else {
                S a = 0, b = 0, c = 0, d = 0;
                for (int k = 0; k < btaps; ++k) {
                    const S ma = w0[k] * p0[k], mb = w1[k] * p1[k];
                    const S mc = w2[k] * p2[k], md = w3[k] * p3[k];
                    a += ma; b += mb; c += mc; d += md;
                }
                out[bo[0]] = a; out[bo[1]] = b; out[bo[2]] = c; out[bo[3]] = d;
            }
        } else {
            for (int j = 0; j < nb; ++j) {
                const S * const wj = w + (size_t)j * wstride;
                macOne(&out[bo[j]], wj, bp[j], ch, bt[j]);
            }
        }
        if (done) break;
    }

    out.resize(start + produced * ch);
    return produced;
}

template <typename S>
void ResamplerT<S>::discardConsumed() {
    const size_t ip = m_ipos;
    if (ip <= (size_t)m_hwMax) return;
    size_t drop = ip - (size_t)m_hwMax;
    if (drop > m_frames) drop = m_frames;
    const size_t keep = m_frames - drop;
    if (keep) memmove(&m_buf[0], &m_buf[drop * m_channels], keep * m_channels * sizeof(S));
    m_frames = keep;
    m_ipos -= drop;
    m_dropped += drop;
}

// ---------------------------------------------------------------------------

void PositionLog::add(double out, double src, double speed) {
    if (m_count) {
        LogPoint & prev = m_ring[(m_head + kCapacity - 1) % kCapacity];
        if (out < prev.out) return;
        if (out == prev.out) { prev.src = src; prev.speed = speed; return; }
    }
    LogPoint & p = m_ring[m_head];
    p.out = out; p.src = src; p.speed = speed;
    m_head = (m_head + 1) % kCapacity;
    if (m_count < kCapacity) ++m_count;
}

bool PositionLog::at(double out, double & src, double & speed) const {
    if (m_count == 0) return false;
    if (out < get(0).out || out > get(m_count - 1).out) return false;
    // The newest points are the ones asked about; binary search all the same.
    size_t lo = 0, hi = m_count - 1;
    while (hi - lo > 1) {
        const size_t mid = (lo + hi) / 2;
        if (get(mid).out <= out) lo = mid; else hi = mid;
    }
    const LogPoint & a = get(lo);
    const LogPoint & b = get(hi);
    const double span = b.out - a.out;
    const double t = span > 0.0 ? (out - a.out) / span : 0.0;
    src   = a.src   + (b.src   - a.src)   * t;
    speed = a.speed + (b.speed - a.speed) * t;
    return true;
}

bool PositionLog::last(LogPoint & p) const {
    if (m_count == 0) return false;
    p = get(m_count - 1);
    return true;
}

bool cancelPoint(const PositionLog & log, double rate, double fed, double latencySeconds,
                 double reportedSeconds, double bufferSeconds,
                 double & seekSeconds, double & speed) {
    LogPoint now;
    if (!(rate > 0.0) || !(bufferSeconds > 0.0) || !log.last(now)) return false;
    double src = 0.0, s = 0.0;
    if (!log.at(now.out - bufferSeconds * rate, src, s)) return false;
    const double t = reportedSeconds + latencySeconds + bufferSeconds - (fed - src) / rate;
    // Slower than the report assumes, the heard position is ahead of it, by
    // the whole buffer at a standstill; faster, behind it, by a fifth of the
    // buffer at +20 %. Outside that, something else is going on - another
    // chain writing, a track change in the buffer - and no seek is safe.
    if (!(t >= 0.0)) return false;
    if (t > reportedSeconds + bufferSeconds + 0.5) return false;
    if (t < reportedSeconds - 0.25 * bufferSeconds - 0.5) return false;
    seekSeconds = t;
    speed = s > 0.0 ? s : 0.0;
    return true;
}

// ---------------------------------------------------------------------------
// The shared log: a sequence lock over relaxed atomics (Boehm, "Can seqlocks
// get along with programming language memory models?", 2012), so that a copy
// torn by a write is detected and nothing is a data race.

static_assert(std::atomic<double>::is_always_lock_free, "the log needs lock-free doubles");
static_assert(std::atomic<uint64_t>::is_always_lock_free, "the resume needs a lock-free word");
static_assert(std::atomic<size_t>::is_always_lock_free, "the log needs lock-free counts");

namespace {
const std::memory_order rlx = std::memory_order_relaxed;
}

SharedLog::SharedLog()
    : m_seq(0), m_writing(false), m_owner(nullptr), m_rate(0.0), m_fed(0.0), m_latency(0.0),
      m_head(0), m_count(0), m_retries(0)
{
    for (Slot & s : m_ring) {
        s.out.store(0.0, rlx); s.src.store(0.0, rlx); s.speed.store(0.0, rlx);
    }
}

bool SharedLog::enter(bool wait) {
    while (m_writing.exchange(true, std::memory_order_acquire)) {
        if (!wait) return false;
        // Another DSP is a few stores into a write of its own.
    }
    return true;
}

void SharedLog::beginWrite() {
    m_seq.store(m_seq.load(rlx) + 1, rlx);
    std::atomic_thread_fence(std::memory_order_release);
}

void SharedLog::endWrite() {
    m_seq.store(m_seq.load(rlx) + 1, std::memory_order_release);
}

void SharedLog::reset(const void * owner, double rate) {
    enter(true);
    beginWrite();
    m_owner.store(owner, rlx);
    m_rate.store(rate, rlx);
    m_fed.store(0.0, rlx);
    m_latency.store(0.0, rlx);
    m_head.store(0, rlx);
    m_count.store(0, rlx);
    endWrite();
    leave();
}

void SharedLog::add(const void * owner, double out, double src, double speed,
                    double fed, double latencySeconds) {
    if (m_owner.load(rlx) != owner) return;   // the usual case for a second DSP: no flag
    if (!enter(false)) return;
    if (m_owner.load(rlx) != owner) { leave(); return; }
    beginWrite();
    // As PositionLog::add: a point at the same `out` replaces the last, one
    // before it is ignored; the counts are taken either way.
    const size_t head = m_head.load(rlx), count = m_count.load(rlx);
    bool append = true;
    if (count) {
        Slot & prev = m_ring[(head + kCapacity - 1) % kCapacity];
        const double po = prev.out.load(rlx);
        if (out < po) append = false;
        else if (out == po) {
            prev.src.store(src, rlx);
            prev.speed.store(speed, rlx);
            append = false;
        }
    }
    if (append) {
        Slot & p = m_ring[head];
        p.out.store(out, rlx); p.src.store(src, rlx); p.speed.store(speed, rlx);
        m_head.store((head + 1) % kCapacity, rlx);
        if (count < (size_t)kCapacity) m_count.store(count + 1, rlx);
    }
    m_fed.store(fed, rlx);
    m_latency.store(latencySeconds, rlx);
    endWrite();
    leave();
}

void SharedLog::gone(const void * owner) {
    enter(true);
    if (m_owner.load(rlx) == owner) {
        beginWrite();
        m_owner.store(nullptr, rlx);
        m_count.store(0, rlx);
        endWrite();
    }
    leave();
}

bool SharedLog::snapshot(PositionLog & log, double & rate, double & fed,
                         double & latencySeconds, int tries) const {
    for (int t = 0; t < tries; ++t) {
        const uint32_t s1 = m_seq.load(std::memory_order_acquire);
        if (s1 & 1u) { m_retries.fetch_add(1, rlx); continue; }
        const bool owned = m_owner.load(rlx) != nullptr;
        const double r = m_rate.load(rlx), f = m_fed.load(rlx), l = m_latency.load(rlx);
        size_t head = m_head.load(rlx), count = m_count.load(rlx);
        if (head >= (size_t)kCapacity) head = 0;              // torn: caught below
        if (count > (size_t)kCapacity) count = kCapacity;
        log.clear();
        for (size_t i = 0; i < count; ++i) {
            const Slot & p = m_ring[(head + kCapacity - count + i) % kCapacity];
            log.add(p.out.load(rlx), p.src.load(rlx), p.speed.load(rlx));
        }
        std::atomic_thread_fence(std::memory_order_acquire);
        if (m_seq.load(rlx) != s1) { m_retries.fetch_add(1, rlx); continue; }
        if (!owned) { log.clear(); return false; }
        rate = r; fed = f; latencySeconds = l;
        return true;
    }
    log.clear();
    return false;
}

// ---------------------------------------------------------------------------

void ResumeSlot::post(uint32_t seq, double speed, double until) {
    const float sp = (float)speed;
    uint32_t bits;
    memcpy(&bits, &sp, sizeof bits);
    const uint64_t word = (1ull << 63) | ((uint64_t)(seq & 0x7FFFFFFFu) << 32) | bits;
    m_until.store(until, rlx);
    m_word.store(word, std::memory_order_release);
}

bool ResumeSlot::take(uint32_t currentSeq, double now, double & speed) {
    const uint64_t word = m_word.exchange(0, std::memory_order_acq_rel);
    if (word == 0) return false;
    if ((uint32_t)(word >> 32 & 0x7FFFFFFFu) != (currentSeq & 0x7FFFFFFFu)) return false;
    if (now > m_until.load(rlx)) return false;
    const uint32_t bits = (uint32_t)word;
    float sp;
    memcpy(&sp, &bits, sizeof sp);
    speed = (double)sp;
    return true;
}

template class ResamplerT<float>;
template class ResamplerT<double>;

static_assert(ResamplerT<float>::kZeros == kZeros, "one kernel length");

// ---------------------------------------------------------------------------
// Onto a key
// ---------------------------------------------------------------------------

namespace {

//! Down to plain lower-case ASCII without spaces, a comma as the point and
//! U+2212 as a minus; sharps and flats as # and b. False if anything else
//! non-ASCII is in it or it is too long.
bool plainText(const char * text, char * buf, size_t cap, size_t & n, bool keepCase) {
    n = 0;
    if (text == NULL) return false;
    for (const unsigned char * p = (const unsigned char *)text; *p; ++p) {
        unsigned char c = *p;
        if (c == 0xC2 && p[1] == 0xA0) { ++p; continue; }
        if (c == 0xE2 && p[1] == 0x88 && p[2] == 0x92) { p += 2; c = '-'; }
        else if (c == 0xE2 && p[1] == 0x99 && p[2] == 0xAF) { p += 2; c = '#'; }
        else if (c == 0xE2 && p[1] == 0x99 && p[2] == 0xAD) { p += 2; c = 'b'; }
        if (c == ' ' || c == '\t') continue;
        if (c == ',') c = '.';
        if (c >= 0x80 || n + 1 >= cap) return false;
        if (!keepCase && c >= 'A' && c <= 'Z') c = (unsigned char)(c - 'A' + 'a');
        buf[n++] = (char)c;
    }
    buf[n] = 0;
    return n > 0;
}

//! Sign, digits, an optional point and more digits, all of buf[0, n).
bool plainNumber(const char * buf, size_t n, double & out) {
    size_t i = 0;
    bool neg = false;
    if (i < n && (buf[i] == '+' || buf[i] == '-')) { neg = (buf[i] == '-'); ++i; }
    double v = 0.0;
    int digits = 0;
    while (i < n && buf[i] >= '0' && buf[i] <= '9') { v = v * 10.0 + (buf[i] - '0'); ++i; ++digits; }
    if (i < n && buf[i] == '.') {
        ++i;
        double scale = 0.1;
        while (i < n && buf[i] >= '0' && buf[i] <= '9') {
            v += (buf[i] - '0') * scale; scale *= 0.1; ++i; ++digits;
        }
    }
    if (i != n || digits == 0 || digits > 12) return false;
    out = neg ? -v : v;
    return true;
}

int mod12(int x) { return ((x % 12) + 12) % 12; }

} // anonymous namespace

bool parseKey(const char * text, int & root, bool & minor) {
    char buf[32];
    size_t n = 0;
    if (!plainText(text, buf, sizeof(buf), n, true)) return false;

    // Camelot (1A-12A minor, 1B-12B major; 8B is C) and Open Key (1m-12m,
    // 1d-12d; 1d is C), both a fifth per step.
    if (buf[0] >= '0' && buf[0] <= '9') {
        size_t i = 0;
        int num = 0;
        while (i < n && buf[i] >= '0' && buf[i] <= '9' && i < 2) num = num * 10 + (buf[i++] - '0');
        if (i + 1 != n || num < 1 || num > 12) return false;
        const char s = buf[i];
        int open;   // the Open Key number, 1 = C major / A minor
        if (s == 'A' || s == 'a' || s == 'B' || s == 'b') {
            open = mod12(num - 8) + 1;
            minor = (s == 'A' || s == 'a');
        } else if (s == 'm' || s == 'M' || s == 'd' || s == 'D') {
            open = num;
            minor = (s == 'm' || s == 'M');
        } else {
            return false;
        }
        root = mod12(7 * (open - 1) + (minor ? 9 : 0));
        return true;
    }

    static const int letters[7] = { 9, 11, 0, 2, 4, 5, 7 };   // A..G
    char l = buf[0];
    if (l >= 'a' && l <= 'g') l = (char)(l - 'a' + 'A');
    if (l < 'A' || l > 'G') return false;
    int r = letters[l - 'A'];
    size_t i = 1;
    if (i < n && buf[i] == '#') { ++r; ++i; }
    else if (i < n && buf[i] == 'b') { --r; ++i; }

    // What is left says the mode: nothing, maj, major or a lone capital M is
    // major; m, min or minor is minor.
    const char * rest = buf + i;
    if (strcmp(rest, "M") == 0) { minor = false; root = mod12(r); return true; }
    char low[16];
    size_t k = 0;
    for (; rest[k] && k + 1 < sizeof(low); ++k)
        low[k] = (rest[k] >= 'A' && rest[k] <= 'Z') ? (char)(rest[k] - 'A' + 'a') : rest[k];
    if (rest[k]) return false;
    low[k] = 0;
    if (strcmp(low, "") == 0 || strcmp(low, "maj") == 0 || strcmp(low, "major") == 0) minor = false;
    else if (strcmp(low, "m") == 0 || strcmp(low, "min") == 0 || strcmp(low, "minor") == 0) minor = true;
    else return false;
    root = mod12(r);
    return true;
}

bool parseTuning(const char * text, double & centsOut) {
    char buf[64];
    size_t n = 0;
    if (!plainText(text, buf, sizeof(buf), n, false)) return false;
    bool hz = false;
    if (n >= 2 && buf[n - 2] == 'h' && buf[n - 1] == 'z') { hz = true; n -= 2; }
    double v = 0.0;
    if (!plainNumber(buf, n, v)) return false;
    if (!hz && v >= 400.0 && v <= 480.0) hz = true;
    if (hz) {
        if (v < 220.0 || v > 880.0) return false;
        v = 1200.0 * log2(v / 440.0);
    }
    if (!(v >= -1200.0 && v <= 1200.0)) return false;
    centsOut = v;
    return true;
}

const char * keyName(int root, bool minor) {
    static const char * const major[12] =
        { "C", "Db", "D", "Eb", "E", "F", "F#", "G", "Ab", "A", "Bb", "B" };
    static const char * const minr[12] =
        { "Cm", "C#m", "Dm", "Ebm", "Em", "Fm", "F#m", "Gm", "G#m", "Am", "Bbm", "Bm" };
    return minor ? minr[mod12(root)] : major[mod12(root)];
}

double a435Cents() { return 1200.0 * log2(435.0 / 440.0); }

int yearOfTag(const char * date) {
    if (!date) return 0;
    for (const char * p = date; p[0]; ++p) {
        if (p[0] < '0' || p[0] > '9' || p[1] < '0' || p[1] > '9' ||
            p[2] < '0' || p[2] > '9' || p[3] < '0' || p[3] > '9') continue;
        const int year = (p[0] - '0') * 1000 + (p[1] - '0') * 100 + (p[2] - '0') * 10 + (p[3] - '0');
        if (year >= 1800 && year <= 2099) return year;
    }
    return 0;
}

// Copied from foo_rubato (bpmcore key_era_p435): Biagi 1927-1948 and Troilo
// 1938-1945, 281 dated sides. Troilo was on 440 by 1941, Biagi at 435 through
// 1943, so the changeover is wide and its values are shrunk toward even odds.
double eraP435(int year) {
    if (year <= 0 || year >= 1976) return -1.0;
    if (year < 1939) return 0.75;     // measured 100 %, shrunk
    switch (year) {
        case 1939: return 0.70;
        case 1940: return 0.65;
        case 1941: return 0.50;       // measured 43 %
        case 1942: return 0.45;       // measured 33 %
        case 1943: return 0.42;       // measured 29 %
        case 1944: return 0.25;       // measured 0 %, shrunk
        default:   return 0.0;        // 1945-1975: A=440 alone
    }
}

// foo_rubato's suggest_retune, keeping only which A its first suggestion is for.
bool eraA435(double tuningCents, int year) {
    const double p435 = eraP435(year);
    if (p435 <= 0.0) return false;
    const double wraps[3] = { 0.0, -100.0, 100.0 };
    double best = 1e9;
    bool bestA435 = false;
    for (int w = 0; w < 3; ++w) {
        for (int t = 0; t < 2; ++t) {
            const bool a435 = (t == 0);
            const double err = tuningCents + wraps[w] - (a435 ? a435Cents() : 0.0);
            if (fabs(err) > 60.0) continue;
            const double rank = fabs(err) / 100.0 - 0.45 * (a435 ? p435 : 1.0 - p435);
            if (rank < best) { best = rank; bestA435 = a435; }
        }
    }
    return bestA435;
}

bool keySteps(int root, bool minor, double tuningCents, KeyStep & up, KeyStep & down,
              bool a435) {
    if (!(tuningCents >= -1200.0 && tuningCents <= 1200.0)) return false;
    // Against the A the keys are at: A=435 is a key's worth of -19.79 cents.
    if (a435) tuningCents -= a435Cents();
    // The track's root sits at root * 100 + tuning; a step of c lands it on
    // a key when tuning + c is a whole number of semitones k, the key k up.
    const double half = 0.5;
    const int kUp   = (int)floor((tuningCents + half) / 100.0) + 1;
    const int kDown = (int)ceil((tuningCents - half) / 100.0) - 1;
    up.cents   = 100.0 * kUp - tuningCents;
    down.cents = 100.0 * kDown - tuningCents;
    up.percent   = percentOfCents(up.cents);
    down.percent = percentOfCents(down.cents);
    up.root = mod12(root + kUp);     up.minor = minor;
    down.root = mod12(root + kDown); down.minor = minor;
    up.a435 = down.a435 = a435;
    return up.percent <= kMaxPercent && down.percent >= kMinPercent;
}

bool parseRetuneTag(const char * text, double & percentOut) {
    if (text == NULL) return false;
    const unsigned char * p = (const unsigned char *)text;
    while (*p == ' ' || *p == '\t') ++p;
    double sign = 1.0;
    if (*p == '+') ++p;
    else if (*p == '-') { sign = -1.0; ++p; }
    else if (p[0] == 0xE2 && p[1] == 0x88 && p[2] == 0x92) { sign = -1.0; p += 3; }  // U+2212
    double v = 0.0, scale = 0.0;
    int digits = 0;
    for (;; ++p) {
        if (*p >= '0' && *p <= '9') {
            if (scale == 0.0) v = v * 10.0 + (*p - '0');
            else { v += (*p - '0') * scale; scale *= 0.1; }
            ++digits;
        } else if ((*p == '.' || *p == ',') && scale == 0.0) {
            scale = 0.1;
        } else {
            break;
        }
    }
    while (*p == ' ') ++p;
    if (digits == 0 || *p != '%') return false;
    percentOut = sign * v;
    return true;
}

double tagPercent(const char * retuneTag) {
    double v = 0.0;
    if (!parseRetuneTag(retuneTag, v)) return 0.0;
    if (fabs(v) < kTagMinPercent || v < kMinPercent || v > kMaxPercent) return 0.0;
    return v;
}

} // namespace retune
