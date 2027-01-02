// Puts one transfer of a recording on the time base of another, to a fraction of a sample.
// align(m, f): pos[t] is where in f the moment t of m is. Coarse to fine:
//   1. speed   onset envelopes, 30 s pieces, +-10 %
//   2. drift   the lag and the speed of 10 s windows, tracked together along the record (Viterbi): the turntable may be
//              up to 5 % off that speed anywhere, and change; then the lag of 4 s windows
//   3. wow     0.2-2.7 kHz waveform, 60 ms windows every 10 ms, tracked, whatever the phase
//   4. flutter cross-spectra every 6 ms: the delay that explains the phase over frequency, once the fixed phase
//              difference of the two playback chains is measured and taken out; five bands, 0.2 up to 9 kHz
#pragma once
#include <algorithm>
#include <atomic>
#include <cmath>
#include <complex>
#include <functional>
#include <stdexcept>
#include <thread>
#include <vector>

namespace xfer {
using std::vector;
using cf = std::complex<float>;
using cd = std::complex<double>;
constexpr double FS = 44100, PI = 3.14159265358979323846;

inline void parallel(int n, const std::function<void(int)>& fn) {
    std::atomic<int> next{0};
    vector<std::thread> th;
    const int k = std::max(1, std::min<int>(n, std::thread::hardware_concurrency()));
    for (int i = 0; i < k; ++i) th.emplace_back([&] { for (int j; (j = next++) < n;) fn(j); });
    for (auto& t : th) t.join();
}

class FFT {  // radix 2, in place, unscaled
public:
    explicit FFT(int n) : n_(n), tw_(n / 2), rev_(n) {
        for (int i = 0; i < n / 2; ++i) tw_[i] = std::polar(1.0, -2 * PI * i / n);
        for (int i = 1, j = 0; i < n; ++i) {
            int b = n >> 1;
            for (; j & b; b >>= 1) j ^= b;
            rev_[i] = j ^= b;
        }
    }
    void run(cd* x, bool inverse = false) const {
        for (int i = 0; i < n_; ++i) if (i < rev_[i]) std::swap(x[i], x[rev_[i]]);
        for (int len = 2; len <= n_; len <<= 1) {
            const int h = len / 2, st = n_ / len;
            for (int i = 0; i < n_; i += len)
                for (int k = 0; k < h; ++k) {
                    const cd w = inverse ? std::conj(tw_[k * st]) : tw_[k * st], u = x[i + k], q = x[i + k + h];
                    const cd v(q.real() * w.real() - q.imag() * w.imag(), q.real() * w.imag() + q.imag() * w.real());
                    x[i + k] = u + v; x[i + k + h] = u - v;
                }
        }
    }
    int size() const { return n_; }
private:
    int n_; vector<cd> tw_; vector<int> rev_;
};
inline int pow2(size_t n) { int k = 1; while ((size_t)k < n) k <<= 1; return k; }

// ---- small helpers -------------------------------------------------------------------------------------------------
inline double lerp(const vector<double>& y, double x) {  // y at fractional index, ends held
    if (x <= 0) return y.front();
    const size_t i = (size_t)x;
    return i + 1 >= y.size() ? y.back() : y[i] + (x - i) * (y[i + 1] - y[i]);
}
template <class T> void smooth(vector<T>& x, double sigma) {  // three boxes, ends held: near Gaussian
    const int n = (int)x.size(), h = (int)std::lround(sigma);
    if (h < 1 || n < 2) return;
    vector<T> y(n);
    for (int pass = 0; pass < 3; ++pass) {
        auto at = [&](int i) { return x[std::clamp(i, 0, n - 1)]; };
        std::complex<double> s = 0;
        auto add = [&](const T& v, double g) { s += g * std::complex<double>(v); };
        for (int i = -h; i <= h; ++i) add(at(i), 1);
        for (int i = 0; i < n; ++i) {
            const auto v = s / double(2 * h + 1);
            if constexpr (std::is_floating_point_v<T>) y[i] = (T)v.real(); else y[i] = T((float)v.real(), (float)v.imag());
            add(at(i + h + 1), 1); add(at(i - h), -1);
        }
        x.swap(y);
    }
}
inline void median5(vector<double>& x) {
    const vector<double> c = x; const int n = (int)x.size();
    for (int i = 0; i < n; ++i) {
        double v[5];
        for (int k = 0; k < 5; ++k) v[k] = c[std::clamp(i + k - 2, 0, n - 1)];
        std::nth_element(v, v + 2, v + 5); x[i] = v[2];
    }
}
inline vector<int> viterbi(const vector<float>& R, int T, int D, int maxStep, double pen) {  // best path through R[t*D+d]
    vector<double> acc(D), nx(D); vector<signed char> bk((size_t)T * D);
    for (int d = 0; d < D; ++d) acc[d] = R[d];
    for (int t = 1; t < T; ++t) {
        for (int d = 0; d < D; ++d) {
            double b = -1e300; int bs = 0;
            for (int s = -maxStep; s <= maxStep; ++s)
                if (d - s >= 0 && d - s < D && acc[d - s] - pen * s * s > b) b = acc[d - s] - pen * s * s, bs = s;
            nx[d] = b + R[(size_t)t * D + d]; bk[(size_t)t * D + d] = (signed char)bs;
        }
        acc.swap(nx);
    }
    vector<int> p(T); p[T - 1] = int(std::max_element(acc.begin(), acc.end()) - acc.begin());
    for (int t = T - 1; t > 0; --t) p[t - 1] = p[t] - bk[(size_t)t * D + p[t]];
    return p;
}
// The same where the step is part of the path: R[(t*D+d)*J+j] is the fit at d when the path moves by j - J/2 there. The
// step itself is free, its change is not. Returns d*J+j.
inline vector<int> viterbiSpeed(const vector<float>& R, int T, int D, int J, int maxChange, double pen) {
    const size_t DJ = (size_t)D * J; vector<double> acc(R.begin(), R.begin() + DJ), nx(DJ); vector<signed char> bk(DJ * T);
    for (int t = 1; t < T; ++t) {
        for (int d = 0; d < D; ++d) for (int j = 0; j < J; ++j) {
            const int from = d - (j - J / 2); double b = -1e300; int bc = 0;
            if (from >= 0 && from < D) for (int c = std::max(-maxChange, j - J + 1); c <= std::min(maxChange, j); ++c) {
                const double v = acc[(size_t)from * J + j - c] - pen * c * c; if (v > b) b = v, bc = c;
            }
            const size_t k = (size_t)d * J + j; nx[k] = b + R[t * DJ + k]; bk[t * DJ + k] = (signed char)bc;
        }
        acc.swap(nx);
    }
    vector<int> p(T); p[T - 1] = int(std::max_element(acc.begin(), acc.end()) - acc.begin());
    for (int t = T - 1; t > 0; --t) { const int d = p[t] / J, j = p[t] % J; p[t - 1] = (d - (j - J / 2)) * J + j - bk[t * DJ + p[t]]; }
    return p;
}
inline double peak(double a, double b, double c) {  // offset of a parabola's top
    const double q = a - 2 * b + c; return q < 0 ? std::clamp(0.5 * (a - c) / q, -0.5, 0.5) : 0.0;
}
inline vector<float> warp(const vector<float>& x, const vector<double>& pos) {  // x at fractional positions, 32-tap sinc
    constexpr int H = 16, P = 512;
    static const vector<float> tab = [&] {
        vector<float> t((P + 1) * 2 * H);
        for (int p = 0; p <= P; ++p) for (int k = 0; k < 2 * H; ++k) {
            const double d = k - H + 1 - double(p) / P;
            t[p * 2 * H + k] = float(std::abs(d) >= H ? 0 : (d == 0 ? 1 : std::sin(PI * d) / (PI * d)) * (0.5 + 0.5 * std::cos(PI * d / H)));
        }
        return t;
    }();
    vector<float> y(pos.size()); const int B = 1 << 16;
    parallel(int((pos.size() + B - 1) / B), [&](int b) {
        for (size_t i = (size_t)b * B, e = std::min(pos.size(), i + B); i < e; ++i) {
            const double fl = std::floor(pos[i]); const long long j = (long long)fl - H + 1;
            if (j < 0 || j + 2 * H > (long long)x.size()) continue;
            const double fr = (pos[i] - fl) * P; const int p = std::min(P - 1, (int)fr); const float g = float(fr - p);
            const float *a = &tab[p * 2 * H], *c = a + 2 * H, *s = &x[(size_t)j]; float v = 0;
            for (int k = 0; k < 2 * H; ++k) v += s[k] * (a[k] + g * (c[k] - a[k]));
            y[i] = v;
        }
    });
    return y;
}
inline vector<cf> baseband(const vector<float>& x, double fc, double half, int dec) {  // fc +- half brought to 0 Hz, every dec-th sample
    constexpr int H = 400; vector<float> re(2 * H + 1), im(2 * H + 1);
    for (int k = -H; k <= H; ++k) {
        const double g = (k ? std::sin(2 * PI * half / FS * k) / (PI * k) : 2 * half / FS) * (0.5 + 0.5 * std::cos(PI * k / (H + 1))), p = 2 * PI * fc / FS * k;
        re[k + H] = float(g * std::cos(p)); im[k + H] = float(-g * std::sin(p));
    }
    vector<cf> y(x.size() / dec); const int B = 4096;
    parallel(int((y.size() + B - 1) / B), [&](int b) {
        for (size_t i = (size_t)b * B, e = std::min(y.size(), i + B); i < e; ++i) {
            const long long c = (long long)i * dec; float u = 0, v = 0;
            const long long k0 = std::max<long long>(-H, -c), k1 = std::min<long long>(H, (long long)x.size() - 1 - c);
            for (long long k = k0; k <= k1; ++k) { u += x[size_t(c + k)] * re[size_t(k + H)]; v += x[size_t(c + k)] * im[size_t(k + H)]; }
            y[i] = cf(u, v) * cf(std::polar(1.0, -2 * PI * fc / FS * double(c)));
        }
    });
    return y;
}

// ---- spectra -------------------------------------------------------------------------------------------------------
struct Spec {  // bins x frames
    static constexpr int N = 1024, HOP = 256; int bins = 0, frames = 0; vector<cf> v;
    const cf* row(int b) const { return &v[(size_t)b * frames]; }
    cf* row(int b) { return &v[(size_t)b * frames]; }
    static double freq(int b) { return b * FS / N; }
    static double centre(int t) { return t * double(HOP) + N / 2; }
};
inline Spec spectra(const vector<float>& x, double top = 16000) {
    Spec s; s.bins = int(top * Spec::N / FS) + 1; s.frames = std::max(0, (int(x.size()) - Spec::N) / Spec::HOP + 1); s.v.resize((size_t)s.bins * s.frames);
    const FFT fft(Spec::N); vector<double> win(Spec::N);
    for (int i = 0; i < Spec::N; ++i) win[i] = 0.5 - 0.5 * std::cos(2 * PI * i / Spec::N);
    const int B = 256;
    parallel((s.frames + B - 1) / B, [&](int b) {
        vector<cd> z(Spec::N);
        for (int t = b * B; t < std::min(s.frames, (b + 1) * B); ++t) {
            for (int i = 0; i < Spec::N; ++i) z[i] = x[(size_t)t * Spec::HOP + i] * win[i];
            fft.run(z.data());
            for (int k = 0; k < s.bins; ++k) s.row(k)[t] = cf(z[k]);
        }
    });
    return s;
}
inline double coherence(const Spec& a, const Spec& b, double lo, double hi) {  // over the whole song, one fixed response
    double sum = 0; int n = 0; const int T = std::min(a.frames, b.frames);
    for (int k = 0; k < std::min(a.bins, b.bins); ++k) {
        if (Spec::freq(k) < lo || Spec::freq(k) >= hi) continue;
        cd x = 0; double p = 1e-30, q = 1e-30;
        for (int t = 0; t < T; ++t) { const cd u(a.row(k)[t]), v(b.row(k)[t]); x += u * std::conj(v); p += std::norm(u); q += std::norm(v); }
        sum += std::norm(x) / (p * q); ++n;
    }
    return n ? sum / n : 0;
}

inline double meanPhase(const Spec& a, const Spec& b, double lo, double hi) {  // of a against b, degrees
    cd s = 0;
    for (int k = 0; k < std::min(a.bins, b.bins); ++k) if (Spec::freq(k) >= lo && Spec::freq(k) < hi)
        for (int t = 0; t < std::min(a.frames, b.frames); ++t) s += cd(a.row(k)[t] * std::conj(b.row(k)[t]));
    return std::arg(s) * 180 / PI;
}

// ---- 1, 2: speed and drift -----------------------------------------------------------------------------------------
constexpr int HOP = 441;  // 10 ms
inline vector<double> onsets(const vector<float>& x) {
    constexpr int N = 2048; const int T = std::max(0, (int(x.size()) - N) / HOP + 1), lo = 7, hi = 186;  // 150-4000 Hz
    const FFT fft(N); vector<float> S((size_t)T * (hi - lo));
    parallel((T + 255) / 256, [&](int b) {
        vector<cd> z(N);
        for (int t = b * 256; t < std::min(T, (b + 1) * 256); ++t) {
            for (int i = 0; i < N; ++i) z[i] = x[(size_t)t * HOP + i] * (0.5 - 0.5 * std::cos(2 * PI * i / N));
            fft.run(z.data());
            for (int k = lo; k < hi; ++k) S[(size_t)t * (hi - lo) + k - lo] = (float)std::log(std::abs(z[k]) + 1e-3);
        }
    });
    vector<double> o(T);
    for (int t = 1; t < T; ++t) for (int k = 0; k < hi - lo; ++k) o[t] += std::max(0.f, S[(size_t)t * (hi - lo) + k] - S[(size_t)(t - 1) * (hi - lo) + k]);
    vector<double> m = o; smooth(m, 15);
    for (int t = 0; t < T; ++t) o[t] -= m[t];
    return o;
}
inline double ncc(const vector<double>& a, int ia, const vector<double>& b, double ib, double step, int n) {
    double ab = 0, aa = 1e-9, bb = 1e-9;
    for (int i = 0; i < n; ++i) {
        const double p = ib + step * i, u = a[ia + i]; if (p < 0 || p >= b.size() - 1.) continue;
        const double v = lerp(b, p); ab += u * v; aa += u * u; bb += v * v;
    }
    return ab / std::sqrt(aa * bb);
}
struct Report { double speed = 0, startRho = 0, wowRho = 0; };

inline vector<double> speedAndDrift(const vector<float>& m, const vector<float>& f, Report& rep) {
    const vector<double> om = onsets(m), of = onsets(f); const int T = (int)om.size(), Tf = (int)of.size(), W = 3000;
    if (T < 1500 || Tf < 1500) throw std::runtime_error("needs at least 15 s of both transfers");
    const int w = std::min(W, T * 2 / 3), nf = pow2((size_t)Tf * 2 + w); const FFT fft(nf);
    // the piece (of five) and the speed that fit best; q[i] = f's envelope at every speed
    struct Best { double r = -1, s = 1, at = 0; int a = 0; }; vector<Best> best(401);
    vector<cd> seg[5]; int sa[5]; double se[5];
    parallel(5, [&](int j) {
        sa[j] = int((T - w) * (j + 0.5) / 5); seg[j].assign(nf, 0); se[j] = 1e-9;
        for (int i = 0; i < w; ++i) seg[j][i] = om[sa[j] + i], se[j] += om[sa[j] + i] * om[sa[j] + i];
        fft.run(seg[j].data());
    });
    parallel(401, [&](int i) {
        const double s = 0.9 + 0.0005 * i; const int L = int(Tf / s); vector<cd> q(nf), z(nf); vector<double> e(L + 1);
        for (int k = 0; k < L && k < nf - w; ++k) { q[k] = lerp(of, k * s); e[k + 1] = e[k] + std::norm(q[k]); }
        fft.run(q.data());
        for (int j = 0; j < 5; ++j) {
            for (int k = 0; k < nf; ++k) z[k] = q[k] * std::conj(seg[j][k]);
            fft.run(z.data(), true);
            for (int k = 0; k < L - w / 2; ++k) {
                const double r = z[k].real() / nf / std::sqrt(se[j] * std::max(1e-9, e[std::min(L, k + w)] - e[k]) + 1e-9);
                if (r > best[i].r) best[i] = {r, s, k * s, sa[j]};
            }
        }
    });
    const Best b = *std::max_element(best.begin(), best.end(), [](auto& x, auto& y) { return x.r < y.r; });
    rep.startRho = b.r;
    vector<double> P(T); for (int t = 0; t < T; ++t) P[t] = b.at + (t - b.a) * b.s;  // f's envelope index at m's
    // what the lags K of windows (length win, every hop) add to P; beyond the first and last window's middle the lag goes on at the speed it had
    auto addLag = [&](vector<double>& K, int win, int hop) {
        const int N = (int)K.size(), E = 5; vector<double> x(N + 2 * E);  // smoothed with the ends going on at their slope: held, a steep lag bends there
        for (int i = -E; i < N + E; ++i) x[i + E] = i < 0 ? 2 * K[0] - K[std::min(N - 1, -i)] : i >= N ? 2 * K[N - 1] - K[std::max(0, 2 * N - 2 - i)] : K[i];
        median5(x); smooth(x, 1); std::copy(x.begin() + E, x.end() - E, K.begin());
        const double end = (K[N - 1] - K[std::max(0, N - 6)]) / std::min(5, N - 1), beg = (K[std::min(N - 1, 5)] - K[0]) / std::min(5, N - 1);
        for (int t = 0; t < T; ++t) {
            const double x = (t - win / 2.) / hop; P[t] += x < 0 ? K[0] + beg * x : x > N - 1 ? K[N - 1] + end * (x - N + 1) : lerp(K, x);
        }
    };
    {   // 10 s windows, up to +-10 s, each at every speed up to 5 % off: at a speed 2 % wrong the onsets in 10 s no longer meet
        constexpr int win = 1000, hop = 200, range = 1000, D = 2 * range + 1, J = 21;
        const int N = std::max(2, (T - win) / hop + 1); vector<float> R((size_t)N * D * J);
        parallel(N * J, [&](int q) {
            const int i = q / J, j = q % J, a = i * hop, n = std::min(win, T - a); const double ds = double(j - J / 2) / hop;
            for (int d = 0; d < D; ++d) R[((size_t)i * D + d) * J + j] = (float)ncc(om, a, of, P[a] + d - range - ds * win / 2, b.s + ds, n);
        });
        const vector<int> p = viterbiSpeed(R, N, D, J, 2, 0.05); vector<double> K(N);
        for (int i = 0; i < N; ++i) {
            const int d = p[i] / J; const float* r = &R[(size_t)i * D * J + p[i]]; K[i] = d - range + (d > 0 && d < D - 1 ? peak(r[-J], r[0], r[J]) : 0);
        }
        addLag(K, win, hop);
    }
    {   // 4 s windows, +-0.5 s
        constexpr int win = 400, hop = 50, range = 50, D = 2 * range + 1;
        const int N = std::max(2, (T - win) / hop + 1); vector<float> R((size_t)N * D);
        parallel(N, [&](int i) {
            const int a = i * hop, e = std::min(T - 1, a + win); const double s = (P[e] - P[a]) / (e - a);
            for (int d = 0; d < D; ++d) R[(size_t)i * D + d] = (float)ncc(om, a, of, P[a] + d - range, s, std::min(win, T - a));
        });
        const vector<int> p = viterbi(R, N, D, 2, 0.02); vector<double> K(N);
        for (int i = 0; i < N; ++i) {
            const float* r = &R[(size_t)i * D]; K[i] = p[i] - range + (p[i] > 0 && p[i] < D - 1 ? peak(r[p[i] - 1], r[p[i]], r[p[i] + 1]) : 0);
        }
        addLag(K, win, hop);
    }
    vector<double> pos(m.size());
    for (size_t t = 0; t < pos.size(); ++t) {
        const double x = double(t) / HOP;
        pos[t] = HOP * (x < T - 1 ? lerp(P, x) : P[T - 1] + (x - T + 1) * (P[T - 1] - P[T - 2]));
    }
    return pos;
}

// ---- 3: wow --------------------------------------------------------------------------------------------------------
inline void addTrack(vector<double>& pos, const vector<double>& K, double first, double hop) {
    for (size_t t = 0; t < pos.size(); ++t) pos[t] += lerp(K, (t - first) / hop);
}
// The size of the complex correlation in six bands, so that neither polarity nor a phase shift in one of the chains
// (a quarter cycle is met in practice: then both polarities fit equally badly) can pull the track off.
inline void wow(const vector<float>& m, const vector<float>& f, vector<double>& pos, Report& rep) {
    constexpr int DEC = 16, S = 110, D = 2 * S + 1, NB = 6; const double fc[NB] = {300, 550, 850, 1250, 1750, 2350}, bw[NB] = {110, 140, 170, 220, 280, 320};
    const double hop = 0.01 * FS / DEC; const int W = int(0.06 * FS / DEC) | 1, n = int(m.size() / DEC), N = int(n / hop) - 10;  // +-40 ms, 60 ms windows every 10 ms
    const vector<float> g = warp(f, pos); vector<float> R((size_t)N * D);
    auto centre = [&](int i) { return int((i + 5) * hop); };
    for (int b = 0; b < NB; ++b) {
        const vector<cf> x = baseband(m, fc[b], bw[b], DEC), y = baseband(g, fc[b], bw[b], DEC); vector<double> ex(n + 1), ey(n + 1);
        for (int i = 0; i < n; ++i) ex[i + 1] = ex[i] + std::norm(x[i]), ey[i + 1] = ey[i] + std::norm(y[i]);
        parallel(D, [&](int d) {
            vector<cd> c(n + 1); const int o = d - S;
            for (int i = 0; i < n; ++i) c[i + 1] = c[i] + (i + o >= 0 && i + o < n ? cd(x[i] * std::conj(y[i + o])) : cd(0));
            for (int i = 0; i < N; ++i) {
                const int p = centre(i) - W / 2, q = p + W, p2 = std::clamp(p + o, 0, n), q2 = std::clamp(q + o, 0, n);
                R[(size_t)i * D + d] += float(std::abs(c[q] - c[p]) / std::sqrt((ex[q] - ex[p]) * (ey[q2] - ey[p2]) + 1e-12) / NB);
            }
        });
    }
    const vector<int> path = viterbi(R, N, D, 1, 0.5); vector<double> K(N); rep.wowRho = 0;
    for (int i = 0; i < N; ++i) {
        const int k = std::clamp(path[i], 1, D - 2); const float* r = &R[(size_t)i * D + k];
        K[i] = (k - S + peak(r[-1], r[0], r[1])) * DEC; rep.wowRho += r[0] / N;
    }
    median5(K); smooth(K, 2); addTrack(pos, K, 5 * hop * DEC, hop * DEC);
}

// ---- 4: flutter ----------------------------------------------------------------------------------------------------
struct Pass { double lo, hi, range, step, smooth, pen; };  // range, step: samples; smooth: 6 ms frames
inline const vector<Pass>& passes() {
    static const vector<Pass> p = {{200, 1200, 40, 1, 3, 0.02}, {300, 2500, 12, 0.5, 2, 0.02}, {600, 4000, 6, 0.25, 2, 0.01},
                                   {1000, 6000, 3, 0.1, 3, 0.005}, {2500, 9000, 1.5, 0.05, 5, 0.003}};
    return p;
}
inline vector<double> delays(const Spec& M, const Spec& F, const Pass& p) {
    const int T = std::min(M.frames, F.frames), D = 2 * (int)std::lround(p.range / p.step) + 1; vector<int> sel;
    for (int k = 0; k < M.bins; ++k) if (Spec::freq(k) >= p.lo && Spec::freq(k) < p.hi) sel.push_back(k);
    const int B = (int)sel.size(); vector<vector<cf>> C(B, vector<cf>(T)), Z(B, vector<cf>(T)); vector<double> lvl(T), dl(T);
    parallel(B, [&](int i) {
        const cf *a = M.row(sel[i]), *b = F.row(sel[i]); double x = 1e-20, y = 1e-20;
        for (int t = 0; t < T; ++t) x += std::norm(a[t]), y += std::norm(b[t]);
        const float g = float(T / std::sqrt(x * y)); for (int t = 0; t < T; ++t) C[i][t] = a[t] * std::conj(b[t]) * g;
    });
    for (auto& c : C) for (int t = 0; t < T; ++t) lvl[t] += std::norm(c[t]) / B;
    smooth(lvl, 20); for (auto& v : lvl) v = 1 / std::sqrt(std::max(v, 1e-9));
    vector<double> norm(T);
    for (auto& c : C) for (int t = 0; t < T; ++t) { c[t] *= (float)lvl[t]; norm[t] += std::abs(c[t]); }
    smooth(norm, p.smooth); for (auto& v : norm) v = std::max(v, 1e-3 * B);
    vector<double> om(B); for (int i = 0; i < B; ++i) om[i] = 2 * PI * sel[i] / Spec::N;
    vector<vector<float>> A(D, vector<float>(T)); vector<float> R((size_t)T * D);
    for (int it = 0; it < 4; ++it) {
        // the phase the two chains differ by, with the delays so far taken out: one for the song, then one that may
        // drift over ~3 s (the pickup's angle to the groove changes). Its slope over frequency is a delay: kept as such.
        parallel(B, [&](int i) {
            cd s = 0;
            for (int t = 0; t < T; ++t) { Z[i][t] = C[i][t] * cf(std::polar(1.0, -om[i] * dl[t])); s += cd(Z[i][t]); }
            if (it < 2) std::fill(Z[i].begin(), Z[i].end(), cf(s)); else smooth(Z[i], 500);
            for (auto& z : Z[i]) z /= std::abs(z) + 1e-20f;
        });
        if (it == 0) {
            cd s = 0; for (int i = 1; i < B; ++i) if (sel[i] == sel[i - 1] + 1) s += cd(Z[i][0] * std::conj(Z[i - 1][0]));
            for (int i = 0; i < B; ++i) { const cf r(std::polar(1.0, -std::arg(s) * (sel[i] - sel[0]))); for (auto& z : Z[i]) z *= r; }
        }
        parallel(B, [&](int i) { for (int t = 0; t < T; ++t) Z[i][t] = C[i][t] * std::conj(Z[i][t]); });
        parallel(D, [&](int d) {
            auto& a = A[d]; std::fill(a.begin(), a.end(), 0.f); const double x = (d - D / 2) * p.step;
            for (int i = 0; i < B; ++i) {
                const float c = (float)std::cos(om[i] * x), s = (float)std::sin(om[i] * x); const cf* z = Z[i].data();
                for (int t = 0; t < T; ++t) a[t] += z[t].real() * c + z[t].imag() * s;
            }
            smooth(a, p.smooth); for (int t = 0; t < T; ++t) R[(size_t)t * D + d] = float(a[t] / norm[t]);
        });
        const vector<int> path = viterbi(R, T, D, 1, p.pen);
        for (int t = 0; t < T; ++t) {
            const int k = std::clamp(path[t], 1, D - 2); const float* r = &R[(size_t)t * D + k];
            dl[t] = (k - D / 2 + peak(r[-1], r[0], r[1])) * p.step;
        }
    }
    smooth(dl, 2); return dl;
}

inline vector<double> align(const vector<float>& m, const vector<float>& f, Report& rep, const std::function<void(const char*, const vector<double>&)>& after = {}) {
    vector<double> pos = speedAndDrift(m, f, rep); if (after) after("drift", pos);
    wow(m, f, pos, rep); if (after) after("wow", pos);
    const Spec M = spectra(m, 9100);
    for (const Pass& p : passes()) {
        addTrack(pos, delays(M, spectra(warp(f, pos), 9100), p), Spec::N / 2, Spec::HOP); if (after) after("fine", pos);
    }
    rep.speed = (pos[pos.size() * 9 / 10] - pos[pos.size() / 10]) / double(pos.size() * 9 / 10 - pos.size() / 10);
    return pos;
}

// ---- response match ------------------------------------------------------------------------------------------------
// y, plus every signal of also, through the filter (least squares, 511 taps, per second) that brings y nearest to m
inline void matchResponse(const vector<float>& m, vector<vector<float>*> sig, double seconds = 1) {
    constexpr int TAPS = 511, H = TAPS / 2; const int L = int(seconds * FS) & ~1, n = (int)std::min(m.size(), sig[0]->size()); if (n < L) return;
    const int nf = pow2((size_t)L * 2), cnt = (n - L + L / 2 - 1) / (L / 2) + 1; const FFT fft(nf); vector<vector<double>> h(cnt);
    auto start = [&](int i) { return std::min(n - L, i * (L / 2)); };
    parallel(cnt, [&](int i) {
        vector<cd> a(nf), b(nf); const int s0 = start(i);
        for (int k = 0; k < L; ++k) { const double w = 0.5 - 0.5 * std::cos(2 * PI * (k + 0.5) / L); a[k] = (*sig[0])[s0 + k] * w; b[k] = m[s0 + k] * w; }
        fft.run(a.data()); fft.run(b.data());
        for (int k = 0; k < nf; ++k) { b[k] *= std::conj(a[k]); a[k] = std::norm(a[k]); }
        fft.run(a.data(), true); fft.run(b.data(), true);
        vector<double> r(TAPS), x(TAPS), y(TAPS), q(TAPS), z(TAPS);  // Levinson
        for (int k = 0; k < TAPS; ++k) r[k] = a[k].real(), y[k] = b[(k - H + nf) % nf].real();
        r[0] = r[0] * (1 + 1e-6) + 1e-9 * nf;
        double e = r[0]; q[0] = 1; x[0] = y[0] / e;
        for (int k = 1; k < TAPS; ++k) {
            double c = 0; for (int j = 0; j < k; ++j) c += q[j] * r[k - j];
            c = -c / e; z = q; for (int j = 1; j <= k; ++j) q[j] = z[j] + c * z[k - j];
            e *= 1 - c * c; double u = y[k]; for (int j = 0; j < k; ++j) u -= x[j] * r[k - j];
            u /= e; for (int j = 0; j <= k; ++j) x[j] += u * q[k - j];
        }
        h[i] = x;
    });
    for (auto* s : sig) {
        vector<vector<float>> o(cnt);
        parallel(cnt, [&](int i) {
            o[i].resize(L); const int s0 = start(i); vector<float> t(TAPS); for (int k = 0; k < TAPS; ++k) t[k] = (float)h[i][TAPS - 1 - k];
            for (int k = 0; k < L; ++k) {
                float v = 0; const int c = s0 + k - H, j0 = std::max(0, -c), j1 = std::min(TAPS, (int)s->size() - c);
                for (int j = j0; j < j1; ++j) v += (*s)[c + j] * t[j];
                o[i][k] = v;
            }
        });
        vector<float> y(s->size()), ws(s->size());
        for (int i = 0; i < cnt; ++i) for (int k = 0; k < L; ++k) { const float w = float(0.5001 - 0.5 * std::cos(2 * PI * (k + 0.5) / L)); y[start(i) + k] += w * o[i][k]; ws[start(i) + k] += w; }
        for (size_t t = 0; t < y.size(); ++t) if (ws[t] > 0) y[t] /= ws[t];
        s->swap(y);
    }
}
}  // namespace xfer
