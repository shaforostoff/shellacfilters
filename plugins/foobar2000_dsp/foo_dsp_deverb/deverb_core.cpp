/* ========================================
 *  Deverb core. See deverb_core.h.
 * ======================================== */

#include "deverb_core.h"

#include <math.h>
#include <string.h>

#include <algorithm>

#if defined(_M_X64) || defined(_M_IX86) || defined(__SSE2__)
#include <emmintrin.h>
#define DEVERB_SSE2 1
#endif

namespace deverb {

const float kEchoScore = 3.8f;  // real echoes measured 4.2 and up, chance peaks 3.3 at most

namespace {

const double kPi = 3.14159265358979323846;

//! Band edges, Hz.
const float kEdge[kBands + 1] = {
    0, 150, 300, 500, 800, 1200, 1800, 2600, 3600, 5000, 7000, 10000, 1e9f
};
const double kT1 = 0.8, kT2 = 3.5;  // s to -60 dB
const int kLastMusicBand = 7;       // above it hiss is steady, and steady reads as a tail

double bandCenter(int b) {
    const double lo = std::max(75.0, (double)kEdge[b]);
    const double hi = (b == kBands - 1) ? 22051.0 : (double)kEdge[b + 1];
    return sqrt(lo * hi);
}

int bandOf(double hz) {
    int b = 0;
    while (b + 1 < kBands && hz >= kEdge[b + 1]) ++b;
    return b;
}

//! NaN, infinity and what no audio can be become silence: in the running sums and
//! the tails, one such sample would stay for the rest of the track. The limit
//! leaves room for a float to hold the square of a whole transform.
template <class S> inline S sane(S x) { return x > (S)-1e6 && x < (S)1e6 ? x : (S)0; }

float clamp01(float x) { return x < 0.0f ? 0.0f : (x > 1.0f ? 1.0f : x); }

void sqrtHann(float * w, int n) {
    for (int i = 0; i < n; ++i) w[i] = (float)sin(kPi * i / n);
}

// ---- four floats at a time --------------------------------------------------

#ifdef DEVERB_SSE2
typedef __m128 F4;
inline F4   load(const float * p)     { return _mm_loadu_ps(p); }
inline void store(float * p, F4 a)    { _mm_storeu_ps(p, a); }
inline F4   all(float x)              { return _mm_set1_ps(x); }
inline F4   add(F4 a, F4 b)           { return _mm_add_ps(a, b); }
inline F4   sub(F4 a, F4 b)           { return _mm_sub_ps(a, b); }
inline F4   mul(F4 a, F4 b)           { return _mm_mul_ps(a, b); }
inline F4   div(F4 a, F4 b)           { return _mm_div_ps(a, b); }
inline F4   larger(F4 a, F4 b)        { return _mm_max_ps(a, b); }
inline F4   smaller(F4 a, F4 b)       { return _mm_min_ps(a, b); }
inline F4   reversed(F4 a)            { return _mm_shuffle_ps(a, a, _MM_SHUFFLE(0, 1, 2, 3)); }
inline void transpose(F4 & a, F4 & b, F4 & c, F4 & d) { _MM_TRANSPOSE4_PS(a, b, c, d); }

//! Natural logarithm of positive normal numbers, to 1e-7 or so (Cephes' logf).
inline F4 log4(F4 x) {
    const __m128i bits = _mm_castps_si128(x);
    // Split at sqrt(1/2), so that what the series is given lies around 1.
    const __m128i e = _mm_srai_epi32(_mm_sub_epi32(bits, _mm_set1_epi32(0x3F3504F3)), 23);
    const F4 m = sub(_mm_castsi128_ps(_mm_sub_epi32(bits, _mm_slli_epi32(e, 23))), all(1.0f));
    const F4 n = _mm_cvtepi32_ps(e), z = mul(m, m);
    F4 y = all(7.0376836292e-2f);
    static const float c[8] = { -1.1514610310e-1f, 1.1676998740e-1f, -1.2420140846e-1f, 1.4249322787e-1f,
                                -1.6668057665e-1f, 2.0000714765e-1f, -2.4999993993e-1f, 3.3333331174e-1f };
    for (int i = 0; i < 8; ++i) y = add(mul(y, m), all(c[i]));
    y = add(mul(mul(y, m), z), mul(n, all(-2.12194440e-4f)));
    y = sub(y, mul(z, all(0.5f)));
    return add(add(m, y), mul(n, all(0.693359375f)));
}

//! Exponential, as exact (Cephes' expf), for -87..87.
inline F4 exp4(F4 x) {
    const __m128i e = _mm_cvtps_epi32(mul(x, all(1.44269504088896341f)));
    const F4 n = _mm_cvtepi32_ps(e);
    x = add(sub(x, mul(n, all(0.693359375f))), mul(n, all(2.12194440e-4f)));
    F4 y = all(1.9875691500e-4f);
    static const float c[5] = { 1.3981999507e-3f, 8.3334519073e-3f, 4.1665795894e-2f, 1.6666665459e-1f, 5.0000001201e-1f };
    for (int i = 0; i < 5; ++i) y = add(mul(y, x), all(c[i]));
    y = add(add(mul(y, mul(x, x)), x), all(1.0f));
    return mul(y, _mm_castsi128_ps(_mm_slli_epi32(_mm_add_epi32(e, _mm_set1_epi32(127)), 23)));
}
#else
struct F4 { float v[4]; };
template <class F> inline F4 each(F f) { F4 r; for (int i = 0; i < 4; ++i) r.v[i] = f(i); return r; }
inline F4   load(const float * p)     { return each([&](int i) { return p[i]; }); }
inline void store(float * p, F4 a)    { for (int i = 0; i < 4; ++i) p[i] = a.v[i]; }
inline F4   all(float x)              { return each([&](int) { return x; }); }
inline F4   add(F4 a, F4 b)           { return each([&](int i) { return a.v[i] + b.v[i]; }); }
inline F4   sub(F4 a, F4 b)           { return each([&](int i) { return a.v[i] - b.v[i]; }); }
inline F4   mul(F4 a, F4 b)           { return each([&](int i) { return a.v[i] * b.v[i]; }); }
inline F4   div(F4 a, F4 b)           { return each([&](int i) { return a.v[i] / b.v[i]; }); }
inline F4   larger(F4 a, F4 b)        { return each([&](int i) { return a.v[i] > b.v[i] ? a.v[i] : b.v[i]; }); }
inline F4   smaller(F4 a, F4 b)       { return each([&](int i) { return a.v[i] < b.v[i] ? a.v[i] : b.v[i]; }); }
inline F4   reversed(F4 a)            { return each([&](int i) { return a.v[3 - i]; }); }
inline F4   log4(F4 a)                { return each([&](int i) { return logf(a.v[i]); }); }
inline F4   exp4(F4 a)                { return each([&](int i) { return expf(a.v[i]); }); }
inline void transpose(F4 & a, F4 & b, F4 & c, F4 & d) {
    F4 * const r[4] = { &a, &b, &c, &d };
    for (int i = 0; i < 4; ++i) for (int j = i + 1; j < 4; ++j) std::swap(r[i]->v[j], r[j]->v[i]);
}
#endif

inline float sum(F4 a) { float t[4]; store(t, a); return t[0] + t[1] + t[2] + t[3]; }

float dot(const float * a, const float * b, int n) {
    int i = 0;
    F4 v0 = all(0.0f), v1 = v0;
    for (; i + 8 <= n; i += 8) {
        v0 = add(v0, mul(load(a + i), load(b + i)));
        v1 = add(v1, mul(load(a + i + 4), load(b + i + 4)));
    }
    float s = sum(add(v0, v1));
    for (; i < n; ++i) s += a[i] * b[i];
    return s;
}

//! y[i] = the sum of taps[j] * x[i + j], for count values of i. Sixteen at once:
//! nothing is added up across a register, and the adder is never waited for.
void fir(const float * x, const float * taps, int n, float * y, size_t count) {
    size_t i = 0;
    for (; i + 16 <= count; i += 16) {
        F4 a = all(0.0f), b = a, c = a, d = a;
        for (int j = 0; j < n; ++j) {
            const F4 t = all(taps[j]);
            const float * p = x + i + j;
            a = add(a, mul(t, load(p)));
            b = add(b, mul(t, load(p + 4)));
            c = add(c, mul(t, load(p + 8)));
            d = add(d, mul(t, load(p + 12)));
        }
        store(y + i, a); store(y + i + 4, b); store(y + i + 8, c); store(y + i + 12, d);
    }
    for (; i < count; ++i) y[i] = dot(x + i, taps, n);
}

//! Adds to pw[0..count) the power of each bin and its mirror: with one channel in
//! the real part and one in the imaginary, twice the two channels' summed power.
//! count is at most n / 2 + 1.
void addPower(const float * re, const float * im, int n, float * pw, int count) {
    int k = 1;
    for (; k + 4 <= count && k + 4 <= n / 2; k += 4) {
        const F4 a = load(re + k), b = load(im + k);
        const F4 c = reversed(load(re + n - k - 3)), d = reversed(load(im + n - k - 3));
        store(pw + k, add(load(pw + k), add(add(mul(a, a), mul(b, b)), add(mul(c, c), mul(d, d)))));
    }
    for (; k < count; ++k) pw[k] += re[k] * re[k] + im[k] * im[k] + re[n - k] * re[n - k] + im[n - k] * im[n - k];
    pw[0] += 2.0f * (re[0] * re[0] + im[0] * im[0]);
}

// ---- linear algebra for the echo ------------------------------------------

//! Autocorrelation of x at lags 0..count-1, by blocks.
void autocorr(const float * x, size_t len, size_t count, std::vector<double> & r) {
    int n = 4096;
    while ((size_t)n < 3 * count) n <<= 1;
    const size_t block = n - count;
    const int half = n / 2;
    Fft fft;
    fft.configure(n);
    std::vector<float> re(n), im(n);
    std::vector<double> sr(half + 1, 0.0), si(half + 1, 0.0);
    for (size_t s = 0; s < len; s += block) {
        // Two real transforms in one. Real part: the block alone; imaginary: the
        // block and what follows it, up to the last lag.
        const size_t na = std::min(block, len - s), nb = std::min(block + count, len - s);
        std::copy(x + s, x + s + na, re.begin());
        std::copy(x + s, x + s + nb, im.begin());
        std::fill(re.begin() + na, re.end(), 0.0f);
        std::fill(im.begin() + nb, im.end(), 0.0f);
        fft.run(&re[0], &im[0]);
        for (int k = 0; k <= half; ++k) {
            const int j = (n - k) & (n - 1);
            const double ar = (double)re[k] + re[j], ai = (double)im[k] - im[j];
            const double br = (double)im[k] + im[j], bi = (double)re[j] - re[k];
            sr[k] += br * ar + bi * ai;
            si[k] += bi * ar - br * ai;
        }
    }
    double top = 1e-30;
    for (double v : sr) top = std::max(top, fabs(v));
    for (int k = 0; k <= half; ++k) {
        const int j = (n - k) & (n - 1);
        re[k] = re[j] = (float)(sr[k] / top);
        im[j] = (float)(-si[k] / top);
        im[k] = (float)(si[k] / top);
    }
    fft.run(&im[0], &re[0]);   // inverse
    r.resize(count);
    for (size_t i = 0; i < count; ++i) r[i] = re[i] * top / (4.0 * n);
}

//! Levinson: solves the symmetric Toeplitz system r h = g.
bool toeplitz(const std::vector<double> & r, const std::vector<double> & g, std::vector<double> & h) {
    const int n = (int)g.size();
    h.assign(n, 0.0);
    std::vector<double> a(n, 0.0), t(n, 0.0);
    double e = r[0];
    if (!(e > 0.0)) return false;
    a[0] = 1.0;
    h[0] = g[0] / e;
    for (int m = 1; m < n; ++m) {
        double k = 0.0;
        for (int i = 0; i < m; ++i) k += a[i] * r[m - i];
        k = -k / e;
        for (int i = 0; i <= m; ++i) t[i] = a[i] + k * a[m - i];
        a.swap(t);
        e *= 1.0 - k * k;
        if (!(e > 0.0)) return false;
        double q = g[m];
        for (int i = 0; i < m; ++i) q -= h[i] * r[m - i];
        q /= e;
        for (int i = 0; i <= m; ++i) h[i] += q * a[m - i];
    }
    return true;
}

//! Linear predictor of x fitted to x itself; taps[0] is for the oldest sample.
bool predictor(const float * x, size_t len, int order, float * taps) {
    std::vector<double> r, a;
    autocorr(x, len, order + 1, r);
    r[0] = r[0] * (1.0 + 1e-4) + 1e-20;
    const std::vector<double> g(r.begin() + 1, r.end());
    r.pop_back();
    if (!toeplitz(r, g, a)) return false;
    for (int j = 0; j < order; ++j) taps[j] = (float)a[order - 1 - j];
    return true;
}

//! out = x less what the predictor says of it, which has a flat spectrum. x needs
//! `order` samples before it.
void whiten(const float * x, size_t len, const float * taps, int order, float * out) {
    fir(x - order, taps, order, out, len);
    for (size_t i = 0; i < len; ++i) out[i] = x[i] - out[i];
}

//! The same with a predictor of its own; the first `order` samples are zeros.
bool whiten(const float * x, size_t len, int order, std::vector<float> & out) {
    std::vector<float> taps(order);
    if (!predictor(x, len, order, &taps[0])) return false;
    out.assign(len, 0.0f);
    for (size_t i = order; i < len; i += 1024)
        whiten(x + i, std::min<size_t>(1024, len - i), &taps[0], order, &out[i]);
    return true;
}

//! Adds to xy and yy how a stretch of sound x and of predicted echo y agree, both
//! whitened: otherwise the notes that last are taken for echo. x and y need
//! kWhite samples before them. Clicks are cut to size.
void echoMatch(const float * x, const float * y, int n, const float * white, double & xy, double & yy) {
    enum { kPart = 256 };
    float a[kPart], b[kPart];
    for (int s = 0; s < n; s += kPart) {
        const int m = std::min<int>(kPart, n - s);
        whiten(x + s, m, white, kWhite, a);
        whiten(y + s, m, white, kWhite, b);
        const float lim = 3.0f * sqrtf(dot(a, a, m) / m);
        for (int i = 0; i < m; ++i) a[i] = std::max(-lim, std::min(lim, a[i]));
        xy += dot(a, b, m);
        yy += dot(b, b, m);
    }
}

} // anonymous namespace

// ---------------------------------------------------------------------------

scoped_flush_denormals::scoped_flush_denormals() : m_old(0) {
#ifdef DEVERB_SSE2
    m_old = _mm_getcsr();
    _mm_setcsr(m_old | 0x8040);
#endif
}

scoped_flush_denormals::~scoped_flush_denormals() {
#ifdef DEVERB_SSE2
    _mm_setcsr(m_old);
#endif
}

void Params::sanitize() {
    if (!(strength >= 0.0f)) strength = 0.0f;
    if (strength > 1.0f) strength = 1.0f;
    if (!(maxCut >= 0.0f)) maxCut = 0.0f;
    if (maxCut > 40.0f) maxCut = 40.0f;
}

float Profile::tailDb() const {
    float s[kBands];
    for (int b = 0; b < kBands; ++b) s[b] = std::max(slowDb[b], -35.0f);
    std::sort(s + 2, s + kLastMusicBand + 1);
    return (s[kLastMusicBand] + s[kLastMusicBand - 1] + s[kLastMusicBand - 2]) * (1.0f / 3.0f);
}

bool Profile::gate(bool slight, float * g) const {
    // The track first. Of 32 reverberated copies 17 read -22.5 dB or more, the
    // other 15 -23.3 or less, down among the dry ones.
    const float track = slight ? 1.0f : clamp01(tailDb() + 23.4f);
    // Then each band. Dry records read below -27 dB: nothing there, all of it from -23.
    const float lo = slight ? -30.0f : -27.0f;
    float raw[kBands];
    bool any = false;
    for (int b = 0; b < kBands; ++b) raw[b] = clamp01((slowDb[b] - lo) / 4.0f);
    for (int b = 0; b < kBands; ++b) {
        const float l = raw[b > 0 ? b - 1 : 0], r = raw[b + 1 < kBands ? b + 1 : b];
        g[b] = valid ? track * (0.25f * l + 0.5f * raw[b] + 0.25f * r) : 0.0f;
        if (g[b] > 0.0f) any = true;
    }
    return any;
}

int fftSize(unsigned rate) {
    int n = 1024;
    while (n < 16384 && (double)rate / n > 31.0) n <<= 1;   // 2048 up to 63 kHz
    return n;
}

// ---- FFT ------------------------------------------------------------------

void Fft::configure(int n) {
    m_n = n;
    m_mem.assign((size_t)n * 7 / 2, 0.0f);   // scratch for the two parts, then the twiddles
    float * tw = &m_mem[(size_t)2 * n];
    for (int j = 1; j <= 3; ++j, tw += n / 2)
        for (int i = 0; i < n / 4; ++i) {
            tw[i]         = (float)cos(2.0 * kPi * i * j / n);
            tw[n / 4 + i] = (float)-sin(2.0 * kPi * i * j / n);
        }
}

namespace {

//! Radix-4 butterfly, forward, on four transforms side by side.
inline void butterfly(const float * xr, const float * xi, size_t d, F4 * r, F4 * i) {
    const F4 ar = load(xr), br = load(xr + d), cr = load(xr + 2 * d), dr = load(xr + 3 * d);
    const F4 ai = load(xi), bi = load(xi + d), ci = load(xi + 2 * d), di = load(xi + 3 * d);
    const F4 sr = add(ar, cr), tr = sub(ar, cr), ur = add(br, dr), vr = sub(br, dr);
    const F4 si = add(ai, ci), ti = sub(ai, ci), ui = add(bi, di), vi = sub(bi, di);
    r[0] = add(sr, ur); i[0] = add(si, ui);
    r[1] = add(tr, vi); i[1] = sub(ti, vr);
    r[2] = sub(sr, ur); i[2] = sub(si, ui);
    r[3] = sub(tr, vi); i[3] = add(ti, vr);
}

inline void turn(F4 & r, F4 & i, F4 wr, F4 wi) {
    const F4 t = sub(mul(r, wr), mul(i, wi));
    i = add(mul(r, wi), mul(i, wr));
    r = t;
}

} // anonymous namespace

void Fft::run(float * re, float * im) {
    const int n = m_n, m0 = n / 4;
    const float * const w1 = &m_mem[(size_t)2 * n], * const w2 = w1 + n / 2, * const w3 = w2 + n / 2;
    float * ar = re, * ai = im, * br = &m_mem[0], * bi = br + n;
    F4 r[4], i[4];

    // Stockham, decimation in frequency: `s` interleaved transforms of size l.
    // While there is one only, four of its butterflies go side by side.
    for (int p = 0; p < m0; p += 4) {
        butterfly(ar + p, ai + p, m0, r, i);
        turn(r[1], i[1], load(w1 + p), load(w1 + m0 + p));
        turn(r[2], i[2], load(w2 + p), load(w2 + m0 + p));
        turn(r[3], i[3], load(w3 + p), load(w3 + m0 + p));
        transpose(r[0], r[1], r[2], r[3]);
        transpose(i[0], i[1], i[2], i[3]);
        for (int j = 0; j < 4; ++j) { store(br + 4 * (p + j), r[j]); store(bi + 4 * (p + j), i[j]); }
    }
    std::swap(ar, br);
    std::swap(ai, bi);
    int l = n / 4, s = 4;
    for (; l > 4; l /= 4, s *= 4) {
        const int m = l / 4;
        for (int p = 0; p < m; ++p) {
            const int t = p * s;
            const F4 r1 = all(w1[t]), i1 = all(w1[m0 + t]), r2 = all(w2[t]), i2 = all(w2[m0 + t]);
            const F4 r3 = all(w3[t]), i3 = all(w3[m0 + t]);
            float * yr = br + 4 * t, * yi = bi + 4 * t;
            for (int q = 0; q < s; q += 4, yr += 4, yi += 4) {
                butterfly(ar + t + q, ai + t + q, m0, r, i);
                turn(r[1], i[1], r1, i1);
                turn(r[2], i[2], r2, i2);
                turn(r[3], i[3], r3, i3);
                for (int j = 0; j < 4; ++j) { store(yr + j * s, r[j]); store(yi + j * s, i[j]); }
            }
        }
        std::swap(ar, br);
        std::swap(ai, bi);
    }
    // The last pass has no twiddles and leaves everything where it was, so it can
    // write to the caller's arrays from either pair.
    if (l == 4) {
        for (int q = 0; q < s; q += 4) {
            butterfly(ar + q, ai + q, s, r, i);
            for (int j = 0; j < 4; ++j) { store(re + q + j * s, r[j]); store(im + q + j * s, i[j]); }
        }
    } else {
        for (int q = 0; q < s; q += 4) {
            const F4 a = load(ar + q), b = load(ai + q), c = load(ar + q + s), d = load(ai + q + s);
            store(re + q, add(a, c)); store(re + q + s, sub(a, c));
            store(im + q, add(b, d)); store(im + q + s, sub(b, d));
        }
    }
}

// ---- Analyzer -------------------------------------------------------------

void Analyzer::configure(unsigned rate, size_t expected) {
    m_rate = rate;
    m_n = fftSize(rate);
    m_hop = m_n / 4;
    m_fill = m_n - m_hop;       // the first frame ends one hop in, as in Engine
    m_fft.configure(m_n);
    m_win.resize(m_n);
    sqrtHann(&m_win[0], m_n);
    m_l.assign(m_n, 0.0f); m_r.assign(m_n, 0.0f);
    m_re.assign(m_n, 0.0f); m_im.assign(m_n, 0.0f);
    m_half.assign(m_n / 2 + 1, 0.0f);
    m_pow.clear(); m_lev.clear(); m_mono.clear();

    // A spread of bins in every band; 14 to 27 of them speak for it.
    m_bins.clear();
    const double hz = (double)rate / m_n;
    for (int b = 1; b <= kLastMusicBand; ++b) {
        std::vector<int> ks;
        for (int k = 1; k < m_n / 2 - 1; ++k) if (bandOf(k * hz) == b) ks.push_back(k);
        const size_t step = std::max<size_t>(1, ks.size() / 14);
        for (size_t i = 0; i < ks.size(); i += step) {
            const Bin x = { ks[i], b };
            m_bins.push_back(x);
        }
    }

    // In one piece at once: grown as they fill, they would be copied over and
    // over, and need more than twice the room.
    const size_t frames = expected / m_hop + 1;
    m_mono.reserve(expected);
    m_lev.reserve(frames);
    m_pow.reserve(frames * m_bins.size());
}

template <class S>
void Analyzer::push(const S * in, size_t frames, unsigned channels) {
    const unsigned r = channels > 1 ? 1 : 0;
    while (frames > 0) {
        const size_t n = std::min(frames, (size_t)(m_n - m_fill)), at = m_mono.size();
        m_mono.resize(at + n);
        float * l = &m_l[m_fill], * rr = &m_r[m_fill], * mono = &m_mono[at];
        for (size_t i = 0; i < n; ++i, in += channels) {
            l[i]  = (float)sane(in[0]);
            rr[i] = (float)sane(in[r]);
            mono[i] = 0.5f * (l[i] + rr[i]);
        }
        frames -= n;
        m_fill += (int)n;
        if (m_fill == m_n) {
            frame();
            memmove(&m_l[0], &m_l[m_hop], (m_n - m_hop) * sizeof(float));
            memmove(&m_r[0], &m_r[m_hop], (m_n - m_hop) * sizeof(float));
            m_fill = m_n - m_hop;
        }
    }
}
template void Analyzer::push<float>(const float *, size_t, unsigned);
template void Analyzer::push<double>(const double *, size_t, unsigned);

void Analyzer::frame() {
    const int n = m_n;
    const float * l = &m_l[0], * r = &m_r[0], * w = &m_win[0];
    float * re = &m_re[0], * im = &m_im[0], * pw = &m_half[0];
    for (int i = 0; i < n; ++i) { re[i] = l[i] * w[i]; im[i] = r[i] * w[i]; }
    m_fft.run(re, im);
    const int lo = (int)(323.0 * n / m_rate), hi = std::min(n / 2, (int)(6460.0 * n / m_rate));
    const int count = std::max(hi, m_bins.empty() ? 0 : m_bins.back().k + 2);
    std::fill(pw, pw + count, 0.0f);
    addPower(re, im, n, pw, count);
    for (const Bin & b : m_bins) m_pow.push_back((pw[b.k - 1] + pw[b.k] + pw[b.k + 1]) * (1.0f / 3.0f));
    float lev = 0.0f;
    for (int k = lo; k < hi; ++k) lev += pw[k];
    m_lev.push_back(lev);
}

void Analyzer::finish(Profile & out) {
    out = Profile();
    out.rate = m_rate;
    measureTail(out);
    std::vector<float>().swap(m_pow);   // room for the echo's
    measureEcho(out);
    out.valid = true;
}

void Analyzer::measureTail(Profile & out) {
    const size_t nb = m_bins.size(), nf = m_lev.size();
    for (int b = 0; b < kBands; ++b) out.slowDb[b] = -99.0f;
    if (nf < 800 || nb == 0) return;       // under 10 s there is no telling

    // The music, without the run-in and the run-out. The tail of a fade falls
    // through any floor, and a groove before the first note has none yet.
    std::vector<float> s(m_lev);
    std::nth_element(s.begin(), s.begin() + nf / 2, s.end());
    const float thr = s[nf / 2] * 3.16e-4f;
    size_t t0 = 0, t1 = nf - 1;
    while (t0 < nf && m_lev[t0] <= thr) ++t0;
    while (t1 > t0 && m_lev[t1] <= thr) --t1;
    const size_t from = t0 + 170, to = t1 > 40 ? t1 - 40 : 0;
    if (from + 400 > to) return;

    const double hopSec = (double)m_hop / m_rate;
    const float a1 = (float)pow(10.0, -6.0 * hopSec / kT1);
    const float a2 = (float)pow(10.0, -6.0 * hopSec / kT2);
    const float kTau = 0.05f;              // the quantile that is the lower edge

    std::vector<float> w1(kBands, 0.0f), w2(kBands, 0.0f);
    std::vector<float> Y, A, B, N, ys, r1s, r2s, z;
    size_t i0 = 0;
    for (int b = 1; b <= kLastMusicBand; ++b) {
        size_t i1 = i0;
        while (i1 < nb && m_bins[i1].band == b) ++i1;
        const size_t bins = i1 - i0;
        if (bins == 0) continue;
        // About 9000 samples settle a quantile; an odd stride keeps off the beat.
        const size_t stride = std::max<size_t>(3, (to - from) * bins / 9000) | 1;

        Y.clear(); A.clear(); B.clear(); N.clear();
        for (size_t i = i0; i < i1; ++i) {
            float y = 0.0f, r1 = 0.0f, r2 = 0.0f;
            ys.clear(); r1s.clear(); r2s.clear();
            for (size_t t = 0; t < to; ++t) {
                const float q = m_pow[t * nb + i];
                const float d = t >= kDelay ? m_pow[(t - kDelay) * nb + i] : 0.0f;
                y  = 0.4f * y + 0.6f * q;
                r1 = a1 * r1 + (1.0f - a1) * d;
                r2 = a2 * r2 + (1.0f - a2) * d;
                if (t >= from) { ys.push_back(y); r1s.push_back(r1); r2s.push_back(r2); }
            }
            // Where the sound is down in the surface noise it says nothing.
            z = ys;
            const size_t q = z.size() / 200;
            std::nth_element(z.begin(), z.begin() + q, z.end());
            const float noise = z[q];
            for (size_t t = (i - i0) % stride; t < ys.size(); t += stride) {
                if (ys[t] > noise * 6.0f) {
                    Y.push_back(logf(ys[t] + 1e-30f));
                    A.push_back(r1s[t]); B.push_back(r2s[t]); N.push_back(noise * 0.5f + 1e-30f);
                }
            }
        }
        i0 = i1;
        if (Y.size() < 1000) continue;
        // Whole blocks for loss(), filled up with samples that add nothing to it.
        while (Y.size() % 64) { Y.push_back(0.0f); A.push_back(0.0f); B.push_back(0.0f); N.push_back(1.0f); }

        // Quantile regression on a log scale: coarse grid, then two refinements.
        const auto loss = [&](float u, float v) {
            const float cu = powf(10.0f, u * 0.1f), cv = powf(10.0f, v * 0.1f);
            const F4 Cu = all(cu), Cv = all(cv), up = all(kTau), down = all(kTau - 1.0f);
            double total = 0.0;
            for (size_t j = 0; j < Y.size(); j += 64) {
                F4 part = all(0.0f);
                for (size_t i = j; i < j + 64; i += 4) {
                    const F4 level = add(add(mul(load(&A[i]), Cu), mul(load(&B[i]), Cv)), load(&N[i]));
                    const F4 e = sub(load(&Y[i]), log4(level));
                    part = add(part, larger(mul(up, e), mul(down, e)));
                }
                total += sum(part);
            }
            return total;
        };
        static const float grid[] = { -99, -32, -29, -26, -23, -20, -17, -14, -11, -8 };
        float bu = -99.0f, bv = -99.0f;
        double best = 1e300;
        for (float u : grid) for (float v : grid) {
            const double l = loss(u, v);
            if (l < best) { best = l; bu = u; bv = v; }
        }
        for (float st : { 1.5f, 0.7f }) {
            const float cu = bu, cv = bv;
            for (int x = -1; x <= 1; ++x) for (int y = -1; y <= 1; ++y) {
                const double l = loss(cu + x * st, cv + y * st);
                if (l < best) { best = l; bu = cu + x * st; bv = cv + y * st; }
            }
        }
        w1[b] = powf(10.0f, bu * 0.1f);
        w2[b] = powf(10.0f, bv * 0.1f);
        out.slowDb[b] = bv;
    }
    for (int b = kLastMusicBand + 1; b < kBands; ++b) {
        w1[b] = w1[kLastMusicBand]; w2[b] = w2[kLastMusicBand];
        out.slowDb[b] = out.slowDb[kLastMusicBand];
    }

    for (int b = 0; b < kBands; ++b) { out.fast[b] = w1[b]; out.slow[b] = w2[b]; }
}

void Analyzer::measureEcho(Profile & out) {
    // The middle of a long track is plenty, and keeps this short.
    const size_t want = (size_t)(120.0 * m_rate);
    const size_t len = std::min(want, m_mono.size());
    if (len < (size_t)(15.0 * m_rate)) return;
    const float * x = &m_mono[(m_mono.size() - len) / 2];

    // Search at about 7 kHz: where the music is, and a sixth of the work.
    const int q = std::max(1, (int)floor(m_rate / 7350.0 + 0.5));
    const double fs = (double)m_rate / q;
    std::vector<float> lp(q * 20 + 1), y, w;
    {
        double sum = 0.0;
        const int c = q * 10;
        for (int i = 0; i <= 2 * c; ++i) {
            const double t = (i - c) * 0.8 / q;
            const double v = (i == c ? 1.0 : sin(kPi * t) / (kPi * t)) * (0.5 + 0.5 * cos(kPi * (i - c) / (c + 1.0)));
            lp[i] = (float)v; sum += v;
        }
        for (float & v : lp) v = (float)(v / sum);
    }
    y.reserve(len / q + 1);
    for (size_t i = 0; i + lp.size() <= len; i += q) y.push_back(dot(x + i, &lp[0], (int)lp.size()));
    if (!whiten(&y[0], y.size(), 40, w)) return;

    // Clicks are impulses, and one that repeats with the turntable is not an echo.
    for (size_t i = 0; i < w.size(); ++i) y[i] = fabsf(w[i]);
    std::nth_element(y.begin(), y.begin() + y.size() / 2, y.end());
    const float lim = 6.0f * y[y.size() / 2] + 1e-30f;
    for (float & v : w) v = std::max(-lim, std::min(lim, v));

    const int lags = (int)(0.45 * fs);
    std::vector<double> r;
    autocorr(&w[0], w.size(), lags, r);
    if (!(r[0] > 0.0)) return;
    std::vector<double> cum(lags + 1, 0.0);
    for (int i = 0; i < lags; ++i) cum[i + 1] = cum[i] + (r[i] / r[0]) * (r[i] / r[0]);
    const auto mean = [&](int i, int half) {
        const int a = std::max(0, i - half), b = std::min(lags, i + half + 1);
        return (cum[b] - cum[a]) / (2 * half + 1);
    };
    int at = 0;
    for (int i = (int)(0.055 * fs); i < lags - 20; ++i) {
        const float z = (float)sqrt(mean(i, 2) / (mean(i, 200) + 1e-30));
        if (z > out.echoScore) { out.echoScore = z; at = i; }
    }
    if (out.echoScore < kEchoScore) return;

    // The filter: what of the sound 115.7 ms ago, or whenever, is in it now.
    // Least squares on the whitened sound, so that it is the echo that is
    // fitted and not the tune. One repeat fed back leaves x = s + h * x(t - lag),
    // so taking h * x(t - lag) off takes every repeat with it.
    const size_t span = std::min(len, (size_t)(70.0 * m_rate));
    const float * const full = x + (len - span) / 2;
    const int hw = std::min((kMaxFir - 1) / 2, (int)(100.0 * m_rate / 44100.0));
    const int lag = at * q;
    if (!whiten(full, span, 60, w)) return;
    autocorr(&w[0], span, lag + hw + 1, r);
    std::vector<double> r0(r.begin(), r.begin() + 2 * hw + 1), rl(r.end() - (2 * hw + 1), r.end()), h;
    r0[0] = r0[0] * (1.0 + 1e-2) + 1e-20;
    if (!toeplitz(r0, rl, h)) return;
    double e = 0.0;
    for (double v : h) e += v * v;
    if (!(e < 0.25)) return;            // louder than half the music: not an echo
    out.echoLag = lag;
    out.firLen = 2 * hw + 1;
    for (int i = 0; i < out.firLen; ++i) {
        // Tapered ends, so that the filter does not start with a step.
        const double t = std::min(i, out.firLen - 1 - i) / (0.2 * hw);
        out.fir[out.firLen - 1 - i] = (float)(h[i] * (t < 1.0 ? 0.5 - 0.5 * cos(kPi * t) : 1.0));
    }
    if (!predictor(full, span, kWhite, out.white)) { out.echoLag = 0; return; }

    // How much of it is there in the first 30 s: Engine has nothing else to go by
    // when a track starts.
    const size_t lead = (size_t)(lag + hw);
    const size_t end = std::min(m_mono.size(), lead + (size_t)(30.0 * m_rate));
    w.resize(end - lead);
    fir(&m_mono[0], out.fir, out.firLen, &w[0], w.size());
    double xy = 0.0, yy = 0.0;
    echoMatch(&m_mono[lead + kWhite], &w[kWhite], (int)w.size() - kWhite, out.white, xy, yy);
    if (yy > 0.0) out.echoStart = clamp01((float)(xy / yy));
}

// ---- Engine ---------------------------------------------------------------

bool Engine::configure(unsigned rate, unsigned channels, const Params & p) {
    if (rate < 8000 || channels == 0) return false;
    m_rate = rate;
    m_ch = channels;
    m_n = fftSize(rate);
    m_hop = m_n / kSegs;
    m_half = m_n / 2 + 1;
    m_wide = (m_half + 3) & ~3;
    m_a1 = (float)pow(10.0, -6.0 * m_hop / rate / kT1);
    m_a2 = (float)pow(10.0, -6.0 * m_hop / rate / kT2);
    m_open  = 1.0f - expf(-(float)m_hop / (0.012f * rate));
    m_close = 1.0f - expf(-(float)m_hop / (0.12f * rate));
    m_reach = (int)(0.5 * rate) + kMaxFir + 2 * m_hop;
    m_lineLen = m_reach + 8 * m_hop;
    m_fft.configure(m_n);

    // One block for all of it. Gone through twice: for the size, then to deal it out.
    size_t used = 0, state = 0;
    const auto layout = [&](float * base) {
        used = 0;
        const auto take = [&](float *& v, size_t n) {
            v = base ? base + used : NULL;
            used += (n + 15) & ~(size_t)15;
        };
        const size_t n = m_n, ch = m_ch, w = m_wide;
        take(m_win, n);
        take(m_re, n);    take(m_im, n);
        take(m_pw, w);    take(m_p3, w);   take(m_gain, w);
        take(m_lg, w + 8); take(m_keep, w);
        take(m_k1, w);    take(m_k2, w);   take(m_g1, w);   take(m_g2, w);
        take(m_pred, ch * m_hop);
        state = used;     // from here on, what reset() clears
        take(m_clean, ch * n);
        take(m_ola, ch * n);
        take(m_sm, w);    take(m_t1, w);   take(m_t2, w);
        take(m_hist, kDelay * w);
        take(m_past, kWhite + m_hop);
        take(m_line, ch * m_lineLen);
    };
    layout(NULL);
    m_mem.assign(used + 16, 0.0f);
    float * base = &m_mem[0];
    while ((uintptr_t)base & 63) ++base;
    layout(base);
    m_state = base + state;
    m_stateLen = used - state;
    m_in.assign((size_t)channels * m_n, 0.0);
    m_out.assign((size_t)channels * m_hop, 0.0);
    m_sums.assign((size_t)2 * (m_half + 1), 0.0);

    sqrtHann(m_win, m_n);
    m_prof = Profile();
    m_params = p;
    target();
    reset();
    return true;
}

void Engine::reset() {
    std::fill(m_in.begin(), m_in.end(), 0.0);
    std::fill(m_state, m_state + m_stateLen, 0.0f);
    std::fill(m_keep, m_keep + m_wide, 1.0f);
    m_histPos = m_fill = m_seg = 0;
    m_lineEnd = m_reach;
}

void Engine::setParams(const Params & p) {
    m_params = p;
    target();
}

void Engine::setProfile(const Profile & p, bool glide) {
    m_prof = p;
    target();
    m_exy = m_eyy = m_heard = 0.0;
    if (!glide) {
        std::copy(m_g1, m_g1 + m_wide, m_k1);
        std::copy(m_g2, m_g2 + m_wide, m_k2);
        m_echoGain = (m_prof.echoLag > 0 && m_params.echo) ? m_prof.echoStart : 0.0f;
    }
}

//! Weights per bin from the profile's bands, straight lines between them on log axes.
void Engine::target() {
    m_params.sanitize();
    m_floor = powf(10.0f, -m_params.maxCut / 20.0f);
    // The measured edge is a 5 % quantile; the tail itself lies above
    // it. 9.8 dB and a cut of 10 bring the gaps of 10 songs to 5 dB from their dry
    // copies, from 9. Deeper gets closer and starts to sound processed.
    const float s = m_params.strength;
    const float c2 = s > 0.0f ? powf(10.0f, (9.8f + (s - 0.5f) * 18.0f) * 0.1f) : 0.0f;
    const float c1 = 0.25f * std::min(1.0f, 2.0f * s);
    float g[kBands], lf[kBands], ls[kBands];
    double at[kBands];
    const bool on = m_prof.gate(m_params.slight, g) && c2 > 0.0f;
    for (int b = 0; b < kBands; ++b) {
        at[b] = log(bandCenter(b));
        lf[b] = logf(m_prof.fast[b] * g[b] + 1e-9f);
        ls[b] = logf(m_prof.slow[b] * g[b] + 1e-9f);
    }
    m_idle = true;
    for (int k = 0, b = 0; k < m_half; ++k) {
        float u = 0.0f, v = 0.0f;
        if (on) {
            const double x = log(std::max(40.0, (double)k * m_rate / m_n));
            while (b + 2 < kBands && x > at[b + 1]) ++b;
            const float t = clamp01((float)((x - at[b]) / (at[b + 1] - at[b])));
            u = expf((1.0f - t) * lf[b] + t * lf[b + 1]) * c1;
            v = expf((1.0f - t) * ls[b] + t * ls[b + 1]) * c2;
            if (v < 1e-5f * c2) u = v = 0.0f;
        }
        m_g1[k] = u;
        m_g2[k] = v;
        if (v > 0.0f || m_k2[k] > 0.0f) m_idle = false;
    }
}

template <class S>
size_t Engine::push(const S * in, size_t frames, bool * ready) {
    const size_t take = std::min(frames, (size_t)(m_hop - m_fill));
    for (unsigned c = 0; c < m_ch; ++c) {
        double * d = &m_in[(size_t)c * m_n + m_seg * m_hop + m_fill];
        if (in) for (size_t i = 0; i < take; ++i) d[i] = (double)sane(in[i * m_ch + c]);
        else    std::fill(d, d + take, 0.0);
    }
    m_fill += (int)take;
    *ready = false;
    if (m_fill == m_hop) {
        runHop();
        m_fill = 0;
        *ready = true;
    }
    return take;
}
template size_t Engine::push<float>(const float *, size_t, bool *);
template size_t Engine::push<double>(const double *, size_t, bool *);

//! Predicts the echo in the newest hop into m_pred, scaled by how much of it is
//! there. False, and m_pred is not to be used, when there is none to take off.
bool Engine::cancelEcho() {
    const int H = m_hop;
    // The line slides along its buffer, and is moved back once in several hops.
    const bool full = m_lineEnd + H > m_lineLen;
    for (unsigned c = 0; c < m_ch; ++c) {
        float * line = m_line + (size_t)c * m_lineLen;
        if (full) memmove(line, line + m_lineEnd - m_reach, m_reach * sizeof(float));
        const double * x = &m_in[(size_t)c * m_n + m_seg * H];
        float * to = line + (full ? m_reach : m_lineEnd);
        for (int i = 0; i < H; ++i) to[i] = (float)x[i];
    }
    const int now = full ? m_reach : m_lineEnd;   // where the newest hop starts
    m_lineEnd = now + H;
    if (m_prof.echoLag <= 0 || m_prof.rate != m_rate || (!m_params.echo && m_echoGain < 1e-6f)) {
        m_echoGain = 0.0f;
        return false;
    }

    for (unsigned c = 0; c < m_ch; ++c)
        fir(m_line + (size_t)c * m_lineLen + now - m_prof.echoLag - m_prof.firLen / 2,
            m_prof.fir, m_prof.firLen, m_pred + (size_t)c * H, H);

    // The filter is the song's average, and the echo is not as strong all the way
    // through: taking too much off adds one. So its level is measured over the
    // last 16 s. That also covers a DSP ahead of this one that changes the speed:
    // the lag is off then, nothing matches, and nothing is taken.
    std::copy(m_past + H, m_past + H + kWhite, m_past);
    std::copy(m_pred, m_pred + H, m_past + kWhite);
    double xy = 0.0, yy = 0.0;
    echoMatch(m_line + now, m_past + kWhite, H, m_prof.white, xy, yy);
    const double a = exp(-(double)H / (16.0 * m_rate));
    m_exy = a * m_exy + xy;
    m_eyy = a * m_eyy + yy;
    // What the opening read counts for 5 s of listening.
    m_heard += (double)H / m_rate;
    const double prior = m_eyy * 5.0 / m_heard + 1e-12;
    const float match = (float)((m_exy + prior * m_prof.echoStart) / (m_eyy + prior));
    const float goal = m_params.echo ? std::min(match, 1.3f) * clamp01((match - 0.05f) / 0.1f) : 0.0f;
    const float g0 = m_echoGain;
    m_echoGain += (goal - m_echoGain) * std::min(1.0f, (float)(H / (0.3 * m_rate)));
    const float step = (m_echoGain - g0) / H;
    for (unsigned c = 0; c < m_ch; ++c) {
        float * p = m_pred + (size_t)c * H;
        for (int i = 0; i < H; ++i) p[i] *= g0 + step * i;
    }
    return true;
}

//! The transform of channels c and c + 1 as the real and the imaginary part.
void Engine::transform(unsigned c) {
    const int H = m_hop;
    for (int t = 0; t < kSegs; ++t) {
        const size_t from = (size_t)c * m_n + ((m_seg + 1 + t) % kSegs) * H;
        const float * w = m_win + t * H, * l = m_clean + from, * r = l + m_n;
        float * re = m_re + t * H, * im = m_im + t * H;
        for (int i = 0; i < H; ++i) re[i] = l[i] * w[i];
        if (c + 1 < m_ch) for (int i = 0; i < H; ++i) im[i] = r[i] * w[i];
        else              std::fill(im, im + H, 0.0f);
    }
    m_fft.run(m_re, m_im);
}

//! How much of each bin goes, into m_gain, from the power in m_pw.
void Engine::gains() {
    const int half = m_half, wide = m_wide;
    float * pw = m_pw, * p3 = m_p3, * lg = m_lg;
    for (int k = 1; k + 1 < half; ++k) p3[k] = (pw[k - 1] + pw[k] + pw[k + 1]) * (1.0f / 3.0f);
    p3[0] = (2.0f * pw[0] + pw[1]) * (1.0f / 3.0f);
    p3[half - 1] = (2.0f * pw[half - 1] + pw[half - 2]) * (1.0f / 3.0f);

    float * hist = m_hist + (size_t)m_histPos * wide;   // the hop kDelay back
    if (++m_histPos == kDelay) m_histPos = 0;
    const F4 zero = all(0.0f), one = all(1.0f);
    const F4 a1 = all(m_a1), a2 = all(m_a2), b1 = all(1.0f - m_a1), b2 = all(1.0f - m_a2);
    F4 left = zero;
    for (int k = 0; k < wide; k += 4) {
        const F4 g1 = load(m_g1 + k), g2 = load(m_g2 + k), h = load(hist + k), x = load(p3 + k);
        const F4 k1 = add(load(m_k1 + k), mul(all(0.05f), sub(g1, load(m_k1 + k))));
        const F4 k2 = add(load(m_k2 + k), mul(all(0.05f), sub(g2, load(m_k2 + k))));
        const F4 t1 = add(mul(a1, load(m_t1 + k)), mul(b1, h));
        const F4 t2 = add(mul(a2, load(m_t2 + k)), mul(b2, h));
        const F4 sm = add(mul(all(0.6f), load(m_sm + k)), mul(all(0.4f), x));
        left = add(left, add(k2, g2));
        store(m_k1 + k, k1); store(m_k2 + k, k2);
        store(m_t1 + k, t1); store(m_t2 + k, t2);
        store(m_sm + k, sm); store(hist + k, x);
        // Tail, and sound: the higher of now and just before. An attack opens the
        // gate at once, and a held note keeps it open.
        store(pw + k, add(mul(k1, t1), mul(k2, t2)));
        store(p3 + k, add(larger(x, sm), all(1e-30f)));
    }

    // Left to itself each bin's gain jumps 3 dB from hop to hop, out of step
    // with its neighbours, and that is the sound of a denoiser. So a bin goes by
    // the sound around it, its gain is evened out with those next to it, and it
    // opens at once but closes slowly.
    double * tail = &m_sums[0], * sound = tail + half + 1;   // running sums; [0] stays 0
    for (int k = 0; k < half; ++k) {
        tail[k + 1]  = tail[k] + pw[k];
        sound[k + 1] = sound[k] + p3[k];
    }
    for (int k = 0; k < half; ++k) {
        const int w = 2 + k / 25, i0 = std::max(0, k - w), i1 = std::min(half, k + w + 1);
        pw[k] = (float)(tail[i1] - tail[i0]);
        p3[k] = (float)(sound[i1] - sound[i0]);
    }
    const F4 floor = all(m_floor * m_floor);
    for (int k = 0; k < wide; k += 4) {
        const F4 keep = sub(one, div(load(pw + k), load(p3 + k)));
        store(lg + k + 2, mul(all(0.5f), log4(smaller(larger(keep, floor), one))));
    }
    lg[0] = lg[1] = lg[2];
    lg[half + 2] = lg[half + 3] = lg[half + 1];
    for (int k = 0; k < wide; k += 4) {
        const F4 outer = add(load(lg + k), load(lg + k + 4)), inner = add(load(lg + k + 1), load(lg + k + 3));
        const F4 u = add(add(outer, mul(all(2.0f), inner)), mul(all(3.0f), load(lg + k + 2)));
        const F4 g = exp4(smaller(mul(u, all(1.0f / 9.0f)), zero));
        const F4 was = load(m_keep + k), d = sub(g, was);
        // m_open is the larger, so this is it on the way up and m_close down.
        const F4 keep = add(was, larger(mul(all(m_open), d), mul(all(m_close), d)));
        store(m_keep + k, keep);
        store(m_gain + k, sub(one, keep));
    }
    if (sum(left) < 1e-7f) {
        std::fill(m_k1, m_k1 + wide, 0.0f);
        std::fill(m_k2, m_k2 + wide, 0.0f);
        std::fill(m_keep, m_keep + wide, 1.0f);
        m_idle = true;
    }
}

//! The transform back, of what m_gain takes of it, added to channels c and c + 1.
void Engine::addRemoved(unsigned c) {
    const int n = m_n, H = m_hop;
    const float scale = 1.0f / (2.0f * n);   // 75 % overlap of a squared root-Hann sums to 2
    float * re = m_re, * im = m_im;
    re[0] *= m_gain[0] * scale;         im[0] *= m_gain[0] * scale;
    re[n / 2] *= m_gain[n / 2] * scale; im[n / 2] *= m_gain[n / 2] * scale;
    int k = 1;
    for (; k + 4 <= n / 2; k += 4) {
        const F4 g = mul(load(m_gain + k), all(scale)), b = reversed(g);
        float * r = re + n - k - 3, * i = im + n - k - 3;
        store(re + k, mul(load(re + k), g)); store(im + k, mul(load(im + k), g));
        store(r, mul(load(r), b));           store(i, mul(load(i), b));
    }
    for (; k < n / 2; ++k) {
        const float g = m_gain[k] * scale;
        re[k] *= g; im[k] *= g; re[n - k] *= g; im[n - k] *= g;
    }
    m_fft.run(im, re);
    for (int t = 0; t < kSegs; ++t) {
        const size_t to = (size_t)c * n + ((m_seg + 1 + t) % kSegs) * H;
        const float * w = m_win + t * H, * a = re + t * H, * b = im + t * H;
        float * l = m_ola + to, * r = l + n;
        for (int i = 0; i < H; ++i) l[i] += a[i] * w[i];
        if (c + 1 < m_ch) for (int i = 0; i < H; ++i) r[i] += b[i] * w[i];
    }
}

void Engine::runHop() {
    const int n = m_n, H = m_hop;
    const bool echo = cancelEcho();

    // The transform's input: the sound with the echo off.
    for (unsigned c = 0; c < m_ch; ++c) {
        const size_t at = (size_t)c * n + m_seg * H;
        const double * d = &m_in[at];
        float * x = m_clean + at;
        const float * p = m_pred + (size_t)c * H;
        if (echo) for (int i = 0; i < H; ++i) x[i] = (float)d[i] - p[i];
        else      for (int i = 0; i < H; ++i) x[i] = (float)d[i];
        std::fill(m_ola + at, m_ola + at + H, 0.0f);
    }

    if (!m_idle) {
        // One gain for all channels, from their summed power: the image stays put.
        std::fill(m_pw, m_pw + m_half, 0.0f);
        for (unsigned c = 0; c < m_ch; c += 2) {
            transform(c);
            addPower(m_re, m_im, n, m_pw, m_half);
        }
        gains();
        for (unsigned c = 0; c < m_ch; c += 2) {
            if (m_ch > 2) transform(c);      // only the last one's is still there
            addRemoved(c);
        }
    }

    // The oldest hop of the overlap-add is complete: what is gone from it is that,
    // and the echo, which is the input less what the transform was given.
    m_seg = (m_seg + 1) % kSegs;
    for (unsigned c = 0; c < m_ch; ++c) {
        const size_t at = (size_t)c * n + m_seg * H;
        const double * d = &m_in[at];
        const float * cl = m_clean + at, * o = m_ola + at;
        double * y = &m_out[c];
        for (int i = 0; i < H; ++i, y += m_ch) {
            const double gone = o[i] + ((double)(float)d[i] - (double)cl[i]);
            *y = m_params.delta ? gone : d[i] - gone;
        }
    }
}

} // namespace deverb
