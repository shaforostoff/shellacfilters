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

float clamp01(float x) { return x < 0.0f ? 0.0f : (x > 1.0f ? 1.0f : x); }

void sqrtHann(std::vector<float> & w, int n) {
    w.resize(n);
    for (int i = 0; i < n; ++i) w[i] = (float)sin(kPi * i / n);
}

// ---- linear algebra for the echo ------------------------------------------

//! Autocorrelation of x at lags from..from+count-1, by blocks.
void autocorr(const float * x, size_t len, size_t from, size_t count, std::vector<double> & r) {
    r.assign(count, 0.0);
    int n = 4096;
    while ((size_t)n < 4 * (from + count)) n <<= 1;
    const size_t block = n / 2;
    Fft fft;
    fft.configure(n);
    std::vector<float> ar(n), ai(n), br(n), bi(n);
    std::vector<double> sr(n, 0.0), si(n, 0.0);
    for (size_t s = 0; s < len; s += block) {
        // a: the block alone; b: the block and what follows it, up to the last lag.
        std::fill(ar.begin(), ar.end(), 0.0f); std::fill(ai.begin(), ai.end(), 0.0f);
        std::fill(br.begin(), br.end(), 0.0f); std::fill(bi.begin(), bi.end(), 0.0f);
        const size_t na = std::min(block, len - s);
        const size_t nb = std::min(block + from + count, len - s);
        std::copy(x + s, x + s + na, ar.begin());
        std::copy(x + s, x + s + nb, br.begin());
        fft.run(&ar[0], &ai[0]);
        fft.run(&br[0], &bi[0]);
        for (int k = 0; k < n; ++k) {
            sr[k] += (double)br[k] * ar[k] + (double)bi[k] * ai[k];
            si[k] += (double)bi[k] * ar[k] - (double)br[k] * ai[k];
        }
    }
    double top = 1e-30;
    for (int k = 0; k < n; ++k) top = std::max(top, fabs(sr[k]));
    for (int k = 0; k < n; ++k) { ar[k] = (float)(sr[k] / top); ai[k] = (float)(si[k] / top); }
    fft.run(&ai[0], &ar[0]);   // inverse
    for (size_t i = 0; i < count; ++i) r[i] = ar[from + i] * top / n;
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

//! Prediction error of a linear predictor fitted to x itself: flat spectrum.
bool whiten(const std::vector<float> & x, int order, std::vector<float> & out, float * taps = NULL) {
    std::vector<double> r, a;
    autocorr(&x[0], x.size(), 0, order + 1, r);
    r[0] = r[0] * (1.0 + 1e-4) + 1e-20;
    std::vector<double> g(r.begin() + 1, r.end());
    r.pop_back();
    if (!toeplitz(r, g, a)) return false;
    std::vector<float> c;
    for (double v : a) c.push_back((float)v);
    if (taps) for (int j = 0; j < order; ++j) taps[j] = c[order - 1 - j];
    out.assign(x.size(), 0.0f);
    for (size_t i = order; i < x.size(); ++i) {
        float s = x[i];
        const float * p = &x[i - 1];
        for (int j = 0; j < order; ++j) s -= c[j] * p[-j];
        out[i] = s;
    }
    return true;
}

float dot(const float * a, const float * b, int n) {
    int i = 0;
    float s = 0.0f;
#ifdef DEVERB_SSE2
    __m128 v0 = _mm_setzero_ps(), v1 = v0;
    for (; i + 8 <= n; i += 8) {
        v0 = _mm_add_ps(v0, _mm_mul_ps(_mm_loadu_ps(a + i), _mm_loadu_ps(b + i)));
        v1 = _mm_add_ps(v1, _mm_mul_ps(_mm_loadu_ps(a + i + 4), _mm_loadu_ps(b + i + 4)));
    }
    float t[4];
    _mm_storeu_ps(t, _mm_add_ps(v0, v1));
    s = t[0] + t[1] + t[2] + t[3];
#endif
    for (; i < n; ++i) s += a[i] * b[i];
    return s;
}

//! Adds to xy and yy how a stretch of sound x and of predicted echo y agree, both
//! whitened: otherwise the notes that last are taken for echo. x and y need
//! kWhite samples before them. Clicks are cut to size.
void echoMatch(const float * x, const float * y, int n, const float * white, double & xy, double & yy) {
    enum { kPart = 256 };
    float a[kPart], b[kPart];
    for (int s = 0; s < n; s += kPart) {
        const int m = std::min<int>(kPart, n - s);
        double e = 0.0;
        for (int i = 0; i < m; ++i) {
            a[i] = x[s + i] - dot(x + s + i - kWhite, white, kWhite);
            b[i] = y[s + i] - dot(y + s + i - kWhite, white, kWhite);
            e += a[i] * a[i];
        }
        const float lim = 3.0f * (float)sqrt(e / m);
        for (int i = 0; i < m; ++i) {
            xy += std::max(-lim, std::min(lim, a[i])) * b[i];
            yy += b[i] * b[i];
        }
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
    m_tw.resize(n);
    for (int i = 0; i < n / 2; ++i) {
        m_tw[i]         = (float)cos(2.0 * kPi * i / n);
        m_tw[n / 2 + i] = (float)-sin(2.0 * kPi * i / n);
    }
    m_re.assign(n, 0.0f);
    m_im.assign(n, 0.0f);
}

void Fft::run(float * re, float * im) {
    const int n = m_n, h = n / 2;
    float * ar = re, * ai = im, * br = &m_re[0], * bi = &m_im[0];
    // Stockham, decimation in frequency: `s` interleaved transforms of size l.
    for (int l = n, s = 1; l > 1; l >>= 1, s <<= 1) {
        const int m = l / 2;
        for (int p = 0; p < m; ++p) {
            const float wr = m_tw[p * s], wi = m_tw[h + p * s];
            const float * xr = ar + s * p, * xi = ai + s * p;
            const float * yr = xr + s * m, * yi = xi + s * m;
            float * ur = br + 2 * s * p, * ui = bi + 2 * s * p;
            float * vr = ur + s, * vi = ui + s;
            int q = 0;
#ifdef DEVERB_SSE2
            const __m128 Wr = _mm_set1_ps(wr), Wi = _mm_set1_ps(wi);
            for (; q + 4 <= s; q += 4) {
                const __m128 a = _mm_loadu_ps(xr + q), b = _mm_loadu_ps(xi + q);
                const __m128 c = _mm_loadu_ps(yr + q), d = _mm_loadu_ps(yi + q);
                _mm_storeu_ps(ur + q, _mm_add_ps(a, c));
                _mm_storeu_ps(ui + q, _mm_add_ps(b, d));
                const __m128 e = _mm_sub_ps(a, c), f = _mm_sub_ps(b, d);
                _mm_storeu_ps(vr + q, _mm_sub_ps(_mm_mul_ps(e, Wr), _mm_mul_ps(f, Wi)));
                _mm_storeu_ps(vi + q, _mm_add_ps(_mm_mul_ps(e, Wi), _mm_mul_ps(f, Wr)));
            }
#endif
            for (; q < s; ++q) {
                const float a = xr[q], b = xi[q], c = yr[q], d = yi[q];
                ur[q] = a + c;
                ui[q] = b + d;
                vr[q] = (a - c) * wr - (b - d) * wi;
                vi[q] = (a - c) * wi + (b - d) * wr;
            }
        }
        std::swap(ar, br);
        std::swap(ai, bi);
    }
    if (ar != re) {
        memcpy(re, ar, n * sizeof(float));
        memcpy(im, ai, n * sizeof(float));
    }
}

// ---- Analyzer -------------------------------------------------------------

void Analyzer::configure(unsigned rate) {
    m_rate = rate;
    m_n = fftSize(rate);
    m_hop = m_n / 4;
    m_fill = m_n - m_hop;       // the first frame ends one hop in, as in Engine
    m_fft.configure(m_n);
    sqrtHann(m_win, m_n);
    m_l.assign(m_n, 0.0f); m_r.assign(m_n, 0.0f);
    m_re.assign(m_n, 0.0f); m_im.assign(m_n, 0.0f);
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
}

template <class S>
void Analyzer::push(const S * in, size_t frames, unsigned channels) {
    const unsigned r = channels > 1 ? 1 : 0;
    // No reserve() here: to the exact size, on every small chunk, it copies the
    // whole track each time.
    for (size_t i = 0; i < frames; ++i, in += channels) {
        const float a = (float)in[0], b = (float)in[r];
        m_l[m_fill] = a;
        m_r[m_fill] = b;
        m_mono.push_back(0.5f * (a + b));
        if (++m_fill == m_n) {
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
    // Both channels in one transform: |L|^2 + |R|^2 is the mean of a bin and its mirror.
    for (int i = 0; i < n; ++i) { m_re[i] = m_l[i] * m_win[i]; m_im[i] = m_r[i] * m_win[i]; }
    m_fft.run(&m_re[0], &m_im[0]);
    const float * re = &m_re[0], * im = &m_im[0];
    const auto pw = [&](int k) {
        const int j = (n - k) & (n - 1);
        return re[k] * re[k] + im[k] * im[k] + re[j] * re[j] + im[j] * im[j];
    };
    for (const Bin & b : m_bins) m_pow.push_back((pw(b.k - 1) + pw(b.k) + pw(b.k + 1)) * (1.0f / 3.0f));
    float lev = 0.0f;
    const int lo = (int)(323.0 * n / m_rate), hi = (int)(6460.0 * n / m_rate);
    for (int k = lo; k < hi && k < n / 2; ++k) lev += pw(k);
    m_lev.push_back(lev);
}

void Analyzer::finish(Profile & out) {
    out = Profile();
    out.rate = m_rate;
    measureTail(out);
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
    size_t i0 = 0;
    for (int b = 1; b <= kLastMusicBand; ++b) {
        size_t i1 = i0;
        while (i1 < nb && m_bins[i1].band == b) ++i1;
        const size_t bins = i1 - i0;
        if (bins == 0) continue;
        // About 9000 samples settle a quantile; an odd stride keeps off the beat.
        const size_t stride = std::max<size_t>(3, (to - from) * bins / 9000) | 1;

        std::vector<float> Y, A, B, N, ys, r1s, r2s;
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
            std::vector<float> z(ys);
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

        // Quantile regression on a log scale: coarse grid, then two refinements.
        const auto loss = [&](float u, float v) {
            const float cu = powf(10.0f, u * 0.1f), cv = powf(10.0f, v * 0.1f);
            double sum = 0.0;
            for (size_t j = 0; j < Y.size(); ++j) {
                const float e = Y[j] - logf(A[j] * cu + B[j] * cv + N[j]);
                sum += e > 0.0f ? kTau * e : (kTau - 1.0f) * e;
            }
            return sum;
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
    for (size_t i = 0; i + lp.size() <= len; i += q) y.push_back(dot(x + i, &lp[0], (int)lp.size()));
    if (!whiten(y, 40, w)) return;

    // Clicks are impulses, and one that repeats with the turntable is not an echo.
    std::vector<float> s(w);
    for (float & v : s) v = fabsf(v);
    std::nth_element(s.begin(), s.begin() + s.size() / 2, s.end());
    const float lim = 6.0f * s[s.size() / 2] + 1e-30f;
    for (float & v : w) v = std::max(-lim, std::min(lim, v));

    const int lags = (int)(0.45 * fs);
    std::vector<double> r;
    autocorr(&w[0], w.size(), 0, lags, r);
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
    std::vector<float> full(x + (len - span) / 2, x + (len - span) / 2 + span), wf;
    const int hw = std::min((kMaxFir - 1) / 2, (int)(100.0 * m_rate / 44100.0));
    const int lag = at * q;
    if (!whiten(full, 60, wf)) return;
    std::vector<double> r0, rl, h;
    autocorr(&wf[0], wf.size(), 0, 2 * hw + 1, r0);
    autocorr(&wf[0], wf.size(), lag - hw, 2 * hw + 1, rl);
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
        out.fir[i] = (float)(h[i] * (t < 1.0 ? 0.5 - 0.5 * cos(kPi * t) : 1.0));
    }
    if (!whiten(full, kWhite, wf, out.white)) { out.echoLag = 0; return; }

    // How much of it is there in the first 30 s: Engine has nothing else to go by
    // when a track starts.
    const int nf = out.firLen;
    float taps[kMaxFir];
    for (int i = 0; i < nf; ++i) taps[i] = out.fir[nf - 1 - i];
    const size_t lead = (size_t)(lag + hw);
    const size_t end = std::min(m_mono.size(), lead + (size_t)(30.0 * m_rate));
    std::vector<float> p(end - lead);
    for (size_t i = lead; i < end; ++i) p[i - lead] = dot(&m_mono[i - lead], taps, nf);
    double xy = 0.0, yy = 0.0;
    echoMatch(&m_mono[lead + kWhite], &p[kWhite], (int)p.size() - kWhite, out.white, xy, yy);
    if (yy > 0.0) out.echoStart = clamp01((float)(xy / yy));
}

// ---- Engine ---------------------------------------------------------------

bool Engine::configure(unsigned rate, unsigned channels, const Params & p) {
    if (rate < 8000 || channels == 0) return false;
    m_rate = rate;
    m_ch = channels;
    m_n = fftSize(rate);
    m_hop = m_n / 4;
    m_half = m_n / 2 + 1;
    m_fft.configure(m_n);
    sqrtHann(m_win, m_n);
    m_in.assign((size_t)channels * m_n, 0.0);
    m_clean.assign((size_t)channels * m_n, 0.0f);
    m_ola.assign((size_t)channels * m_n, 0.0f);
    m_out.assign((size_t)channels * m_hop, 0.0);
    m_re.assign(m_n, 0.0f); m_im.assign(m_n, 0.0f);
    m_pw.assign(m_half, 0.0f); m_p3.assign(m_half, 0.0f);
    m_sm.assign(m_half, 0.0f); m_gain.assign(m_half, 0.0f);
    m_numSum.assign(m_half + 1, 0.0); m_denSum.assign(m_half + 1, 0.0);
    m_lg.assign(m_half + 4, 0.0f); m_keep.assign(m_half, 1.0f);
    m_open  = 1.0f - expf(-(float)m_hop / (0.012f * rate));
    m_close = 1.0f - expf(-(float)m_hop / (0.12f * rate));
    m_hist.assign((size_t)kDelay * m_half, 0.0f);
    m_t1.assign(m_half, 0.0f); m_t2.assign(m_half, 0.0f);
    m_k1.assign(m_half, 0.0f); m_k2.assign(m_half, 0.0f);
    m_g1.assign(m_half, 0.0f); m_g2.assign(m_half, 0.0f);
    m_a1 = (float)pow(10.0, -6.0 * m_hop / rate / kT1);
    m_a2 = (float)pow(10.0, -6.0 * m_hop / rate / kT2);
    m_lineLen = (int)(0.5 * rate) + kMaxFir + 2 * m_hop;
    m_line.assign((size_t)channels * m_lineLen, 0.0f);
    m_pred.assign((size_t)channels * m_hop, 0.0f);
    m_past.assign(kWhite + m_hop, 0.0f);
    m_prof = Profile();
    m_params = p;
    target();
    reset();
    return true;
}

void Engine::reset() {
    const auto zero = [](std::vector<float> & v) { std::fill(v.begin(), v.end(), 0.0f); };
    std::fill(m_in.begin(), m_in.end(), 0.0);
    zero(m_clean); zero(m_ola); zero(m_sm); zero(m_hist); zero(m_t1); zero(m_t2); zero(m_line); zero(m_past);
    std::fill(m_keep.begin(), m_keep.end(), 1.0f);
    m_histPos = 0;
    m_fill = 0;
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
        m_k1 = m_g1;
        m_k2 = m_g2;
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
    float g[kBands];
    const bool on = m_prof.gate(m_params.slight, g);
    bool idle = true;
    for (int k = 0; k < m_half; ++k) {
        float u = 0.0f, v = 0.0f;
        if (on) {
            const double hz = std::max(40.0, (double)k * m_rate / m_n);
            int b = 0;
            while (b + 2 < kBands && hz > bandCenter(b + 1)) ++b;
            const double l0 = log(bandCenter(b)), l1 = log(bandCenter(b + 1));
            const float t = clamp01((float)((log(hz) - l0) / (l1 - l0)));
            const auto mix = [t](float a, float d) {
                return expf((1.0f - t) * logf(a + 1e-9f) + t * logf(d + 1e-9f));
            };
            u = mix(m_prof.fast[b] * g[b], m_prof.fast[b + 1] * g[b + 1]) * c1;
            v = mix(m_prof.slow[b] * g[b], m_prof.slow[b + 1] * g[b + 1]) * c2;
            if (v < 1e-5f * c2 || c2 == 0.0f) u = v = 0.0f;
        }
        m_g1[k] = u;
        m_g2[k] = v;
        if (v > 0.0f || m_k2[k] > 0.0f) idle = false;
    }
    m_idle = idle;
}

template <class S>
size_t Engine::push(const S * in, size_t frames, bool * ready) {
    const size_t take = std::min(frames, (size_t)(m_hop - m_fill));
    for (unsigned c = 0; c < m_ch; ++c) {
        double * d = &m_in[(size_t)c * m_n + m_n - m_hop + m_fill];
        for (size_t i = 0; i < take; ++i) d[i] = (double)in[i * m_ch + c];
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
//! there. m_pred is all zeros without an echo.
void Engine::cancelEcho() {
    const int H = m_hop, L = m_lineLen;
    const bool have = m_prof.echoLag > 0 && m_prof.rate == m_rate;
    for (unsigned c = 0; c < m_ch; ++c) {
        float * line = &m_line[(size_t)c * L];
        memmove(line, line + H, (L - H) * sizeof(float));
        const double * x = &m_in[(size_t)c * m_n + m_n - H];
        for (int i = 0; i < H; ++i) line[L - H + i] = (float)x[i];
    }
    if (!have) { m_echoGain = 0.0f; std::fill(m_pred.begin(), m_pred.end(), 0.0f); return; }

    // y(t) = sum fir[i] x(t - lag + hw - i). The taps run backwards in time.
    float taps[kMaxFir];
    const int nf = m_prof.firLen, hw = nf / 2;
    for (int i = 0; i < nf; ++i) taps[i] = m_prof.fir[nf - 1 - i];
    for (unsigned c = 0; c < m_ch; ++c) {
        const float * line = &m_line[(size_t)c * L] + L - H - m_prof.echoLag - hw;
        float * y = &m_pred[(size_t)c * H];
        for (int i = 0; i < H; ++i) y[i] = dot(line + i, taps, nf);
    }

    // The filter is the song's average, and the echo is not as strong all the way
    // through: taking too much off adds one. So its level is measured over the
    // last 16 s. That also covers a DSP ahead of this one that changes the speed:
    // the lag is off then, nothing matches, and nothing is taken.
    std::copy(m_past.end() - kWhite, m_past.end(), m_past.begin());
    std::copy(m_pred.begin(), m_pred.begin() + H, m_past.begin() + kWhite);
    double xy = 0.0, yy = 0.0;
    echoMatch(&m_line[0] + L - H, &m_past[kWhite], H, m_prof.white, xy, yy);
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
    for (unsigned c = 0; c < m_ch; ++c) {
        float * p = &m_pred[(size_t)c * H];
        for (int i = 0; i < H; ++i) p[i] *= g0 + (m_echoGain - g0) * i / H;
    }
}

void Engine::runHop() {
    const int n = m_n, H = m_hop, half = m_half;
    cancelEcho();

    // The transform's input: the sound with the echo off.
    for (unsigned c = 0; c < m_ch; ++c) {
        float * x = &m_clean[(size_t)c * n];
        memmove(x, x + H, (n - H) * sizeof(float));
        const double * d = &m_in[(size_t)c * n + n - H];
        const float * p = &m_pred[(size_t)c * H];
        for (int i = 0; i < H; ++i) x[n - H + i] = (float)d[i] - p[i];
        float * o = &m_ola[(size_t)c * n];
        memmove(o, o + H, (n - H) * sizeof(float));
        std::fill(o + n - H, o + n, 0.0f);
    }

    if (!m_idle) {
        // One gain for all channels, from their summed power: the image stays put.
        std::fill(m_pw.begin(), m_pw.end(), 0.0f);
        // With more than one pair their spectra are made again below, not kept.
        const unsigned pairs = (m_ch + 1) / 2;
        for (unsigned q = 0; q < pairs; ++q) {
            const float * l = &m_clean[(size_t)2 * q * n];
            const float * r = (2 * q + 1 < m_ch) ? &m_clean[(size_t)(2 * q + 1) * n] : NULL;
            for (int i = 0; i < n; ++i) m_re[i] = l[i] * m_win[i];
            if (r) for (int i = 0; i < n; ++i) m_im[i] = r[i] * m_win[i];
            else   std::fill(m_im.begin(), m_im.end(), 0.0f);
            m_fft.run(&m_re[0], &m_im[0]);
            for (int k = 0; k < half; ++k) {
                const int j = (n - k) & (n - 1);
                m_pw[k] += m_re[k] * m_re[k] + m_im[k] * m_im[k] + m_re[j] * m_re[j] + m_im[j] * m_im[j];
            }
        }
        for (int k = 1; k + 1 < half; ++k) m_p3[k] = (m_pw[k - 1] + m_pw[k] + m_pw[k + 1]) * (1.0f / 3.0f);
        m_p3[0] = (2.0f * m_pw[0] + m_pw[1]) * (1.0f / 3.0f);
        m_p3[half - 1] = (2.0f * m_pw[half - 1] + m_pw[half - 2]) * (1.0f / 3.0f);

        float * hist = &m_hist[(size_t)m_histPos * half];   // the hop kDelay back
        if (++m_histPos == kDelay) m_histPos = 0;
        const float a1 = m_a1, a2 = m_a2, b1 = 1.0f - a1, b2 = 1.0f - a2, fl = m_floor;
        float left = 0.0f;
        for (int k = 0; k < half; ++k) {
            m_k1[k] += 0.05f * (m_g1[k] - m_k1[k]);
            m_k2[k] += 0.05f * (m_g2[k] - m_k2[k]);
            left += m_k2[k] + m_g2[k];
            m_t1[k] = a1 * m_t1[k] + b1 * hist[k];
            m_t2[k] = a2 * m_t2[k] + b2 * hist[k];
            hist[k] = m_p3[k];
            m_sm[k] = 0.6f * m_sm[k] + 0.4f * m_p3[k];
            // The higher of now and just before: an attack opens the gate at
            // once, and a held note keeps it open.
            const float p = std::max(m_p3[k], m_sm[k]) + 1e-30f;
            m_numSum[k + 1] = m_numSum[k] + m_k1[k] * m_t1[k] + m_k2[k] * m_t2[k];
            m_denSum[k + 1] = m_denSum[k] + p;
        }
        // Left to itself each bin's gain jumps 3 dB from hop to hop, out of step
        // with its neighbours, and that is the sound of a denoiser. So a bin goes by
        // the sound around it, its gain is evened out with those next to it, and it
        // opens at once but closes slowly.
        for (int k = 0; k < half; ++k) {
            const int w = 2 + k / 25;
            const int i0 = std::max(0, k - w), i1 = std::min(half, k + w + 1);
            const float r = (float)((m_numSum[i1] - m_numSum[i0]) / (m_denSum[i1] - m_denSum[i0]));
            m_lg[k + 2] = r > 0.0f ? logf(std::max(sqrtf(std::max(1.0f - r, 0.0f)), fl)) : 0.0f;
        }
        m_lg[0] = m_lg[1] = m_lg[2];
        m_lg[half + 2] = m_lg[half + 3] = m_lg[half + 1];
        for (int k = 0; k < half; ++k) {
            const float * l = &m_lg[k];
            const float u = (l[0] + l[4] + 2.0f * (l[1] + l[3]) + 3.0f * l[2]) * (1.0f / 9.0f);
            const float g = u < 0.0f ? expf(u) : 1.0f;
            m_keep[k] += (g > m_keep[k] ? m_open : m_close) * (g - m_keep[k]);
            m_gain[k] = 1.0f - m_keep[k];
        }
        if (left < 1e-7f) { std::fill(m_k1.begin(), m_k1.end(), 0.0f); std::fill(m_k2.begin(), m_k2.end(), 0.0f); std::fill(m_keep.begin(), m_keep.end(), 1.0f); m_idle = true; }

        // 75 % overlap of a squared root-Hann sums to 2.
        const float scale = 1.0f / (2.0f * n);
        for (unsigned q = 0; q < pairs; ++q) {
            float * lo = &m_ola[(size_t)2 * q * n];
            float * ro = (2 * q + 1 < m_ch) ? &m_ola[(size_t)(2 * q + 1) * n] : NULL;
            if (pairs > 1) {
                const float * l = &m_clean[(size_t)2 * q * n];
                const float * r = ro ? &m_clean[(size_t)(2 * q + 1) * n] : NULL;
                for (int i = 0; i < n; ++i) { m_re[i] = l[i] * m_win[i]; m_im[i] = r ? r[i] * m_win[i] : 0.0f; }
                m_fft.run(&m_re[0], &m_im[0]);
            }
            for (int k = 0; k < half; ++k) {
                const float g = m_gain[k] * scale;
                m_re[k] *= g; m_im[k] *= g;
                const int j = n - k;
                if (j < n && j > k) { m_re[j] *= g; m_im[j] *= g; }
            }
            m_fft.run(&m_im[0], &m_re[0]);
            for (int i = 0; i < n; ++i) lo[i] += m_re[i] * m_win[i];
            if (ro) for (int i = 0; i < n; ++i) ro[i] += m_im[i] * m_win[i];
        }
    }

    // The oldest hop of the overlap-add is complete: what is gone from it is that,
    // and the echo, which is the input less what the transform was given.
    for (unsigned c = 0; c < m_ch; ++c) {
        double * d = &m_in[(size_t)c * n];
        const float * cl = &m_clean[(size_t)c * n];
        const float * o = &m_ola[(size_t)c * n];
        double * y = &m_out[c];
        const bool echo = m_prof.echoLag > 0;
        for (int i = 0; i < H; ++i) {
            double gone = o[i];
            if (echo) gone += (double)(float)d[i] - (double)cl[i];
            y[(size_t)i * m_ch] = m_params.delta ? gone : d[i] - gone;
        }
        memmove(d, d + H, (size_t)(n - H) * sizeof(double));
    }
}

} // namespace deverb
