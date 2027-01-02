/* ========================================
 *  declick_verify - the declicker's linear algebra, against brute force.
 *
 *  The AR machinery is the part where a subtle error produces plausible but
 *  wrong audio rather than an obvious failure, so each piece is checked
 *  against a dense, obviously-correct implementation:
 *
 *    levinson()               vs. solving the Yule-Walker system by
 *                                Gaussian elimination
 *    solveBandedToeplitz()    vs. dense Gaussian elimination
 *
 *  Plus end-to-end properties of the streaming Channel: silence in, silence
 *  out; clean audio is left essentially alone; an injected click is reduced;
 *  and hostile input does not produce anything non-finite.
 * ======================================== */

#include "declick_core.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>

#include <vector>

using namespace declick;

namespace {

int g_failures = 0;

void fail(const char * what, double got, double want) {
    printf("  FAIL  %s: got %.9g, want %.9g\n", what, got, want);
    ++g_failures;
}

void checkClose(double got, double want, double tol, const char * what) {
    const double scale = fabs(want) > 1.0 ? fabs(want) : 1.0;
    if (!(fabs(got - want) <= tol * scale)) fail(what, got, want);
}

//! Deterministic, so a failure is reproducible.
struct Rng {
    uint32_t s;
    explicit Rng(uint32_t seed) : s(seed ? seed : 1u) {}
    uint32_t next() { s ^= s << 13; s ^= s >> 17; s ^= s << 5; return s; }
    double uniform() { return (double)(next() >> 8) / 16777216.0; }
    double centred() { return 2.0 * uniform() - 1.0; }
};

//! Dense solve of A x = b by Gaussian elimination with partial pivoting.
bool denseSolve(std::vector<double> A, std::vector<double> & b, int n) {
    for (int c = 0; c < n; ++c) {
        int piv = c;
        for (int r = c + 1; r < n; ++r) {
            if (fabs(A[(size_t)r * n + c]) > fabs(A[(size_t)piv * n + c])) piv = r;
        }
        if (fabs(A[(size_t)piv * n + c]) < 1e-300) return false;
        if (piv != c) {
            for (int k = 0; k < n; ++k) {
                const double t = A[(size_t)c * n + k];
                A[(size_t)c * n + k] = A[(size_t)piv * n + k];
                A[(size_t)piv * n + k] = t;
            }
            const double t = b[(size_t)c]; b[(size_t)c] = b[(size_t)piv]; b[(size_t)piv] = t;
        }
        const double d = A[(size_t)c * n + c];
        for (int r = c + 1; r < n; ++r) {
            const double f = A[(size_t)r * n + c] / d;
            if (f == 0.0) continue;
            for (int k = c; k < n; ++k) A[(size_t)r * n + k] -= f * A[(size_t)c * n + k];
            b[(size_t)r] -= f * b[(size_t)c];
        }
    }
    for (int r = n - 1; r >= 0; --r) {
        double s = b[(size_t)r];
        for (int k = r + 1; k < n; ++k) s -= A[(size_t)r * n + k] * b[(size_t)k];
        b[(size_t)r] = s / A[(size_t)r * n + r];
    }
    return true;
}

//! An autocorrelation sequence guaranteed positive definite: build it from a
//! random signal rather than from random numbers.
void makeAutocorr(Rng & rng, int order, int n, std::vector<double> & r) {
    std::vector<double> x((size_t)n);
    double prev = 0.0, prev2 = 0.0;
    for (int i = 0; i < n; ++i) {
        // Lightly coloured noise, so the model has something to fit.
        const double v = 0.6 * prev - 0.3 * prev2 + rng.centred();
        x[(size_t)i] = v;
        prev2 = prev; prev = v;
    }
    r.assign((size_t)order + 1, 0.0);
    for (int d = 0; d <= order; ++d) {
        double s = 0.0;
        for (int i = d; i < n; ++i) s += x[(size_t)i] * x[(size_t)(i - d)];
        r[(size_t)d] = s;
    }
    r[0] *= 1.0000001;
}

// -------------------------------------------------------------------------

void testLevinson() {
    printf("levinson vs. dense Yule-Walker\n");
    Rng rng(12345u);
    double worst = 0.0;

    for (int trial = 0; trial < 40; ++trial) {
        const int order = 4 + (int)(rng.uniform() * 28.0);
        std::vector<double> r;
        makeAutocorr(rng, order, 8 * order + 64, r);

        std::vector<double> a((size_t)order + 1, 0.0);
        if (!levinson(&r[0], order, &a[0])) {
            printf("  FAIL  levinson refused a valid autocorrelation\n");
            ++g_failures;
            continue;
        }

        // Yule-Walker: R a = -r, with R[i][j] = r[|i-j|], i,j in 1..order.
        std::vector<double> R((size_t)order * order, 0.0), b((size_t)order, 0.0);
        for (int i = 0; i < order; ++i) {
            for (int j = 0; j < order; ++j) R[(size_t)i * order + j] = r[(size_t)abs(i - j)];
            b[(size_t)i] = -r[(size_t)(i + 1)];
        }
        if (!denseSolve(R, b, order)) continue;

        for (int i = 1; i <= order; ++i) {
            const double d = fabs(a[(size_t)i] - b[(size_t)(i - 1)]);
            if (d > worst) worst = d;
        }
    }
    printf("  worst coefficient deviation %.3e\n", worst);
    if (!(worst < 1e-8)) { printf("  FAIL  levinson disagrees with the dense solve\n"); ++g_failures; }
}

void testBandedSolve() {
    printf("solveBandedToeplitz vs. dense elimination\n");
    Rng rng(999u);
    double worst = 0.0;

    for (int trial = 0; trial < 60; ++trial) {
        const int order = 4 + (int)(rng.uniform() * 28.0);
        const int n = 1 + (int)(rng.uniform() * 80.0);

        std::vector<double> r;
        makeAutocorr(rng, order, 8 * order + 64, r);
        std::vector<double> a((size_t)order + 1, 0.0);
        if (!levinson(&r[0], order, &a[0])) continue;

        // G is the autocorrelation of the coefficient vector: PD by construction.
        std::vector<double> d((size_t)order + 1, 0.0);
        for (int k = 0; k <= order; ++k) {
            double acc = 0.0;
            for (int t = 0; t + k <= order; ++t) acc += a[(size_t)t] * a[(size_t)(t + k)];
            d[(size_t)k] = acc;
        }
        d[0] *= 1.0 + 1e-9;

        std::vector<double> rhs((size_t)n);
        for (int i = 0; i < n; ++i) rhs[(size_t)i] = rng.centred();

        std::vector<double> got = rhs, scratch;
        if (!solveBandedToeplitz(&d[0], order, &got[0], n, scratch)) {
            printf("  FAIL  banded solve refused a PD matrix (n=%d order=%d)\n", n, order);
            ++g_failures;
            continue;
        }

        std::vector<double> G((size_t)n * n, 0.0), want = rhs;
        for (int i = 0; i < n; ++i) {
            for (int j = 0; j < n; ++j) {
                const int k = abs(i - j);
                G[(size_t)i * n + j] = (k <= order) ? d[(size_t)k] : 0.0;
            }
        }
        if (!denseSolve(G, want, n)) continue;

        for (int i = 0; i < n; ++i) {
            const double e = fabs(got[(size_t)i] - want[(size_t)i]);
            if (e > worst) worst = e;
        }
    }
    printf("  worst solution deviation %.3e\n", worst);
    if (!(worst < 1e-7)) { printf("  FAIL  banded solve disagrees with dense\n"); ++g_failures; }
}

// -------------------------------------------------------------------------

//! `tweak`, if given, edits the Config before compute() derives the rest of it
//! from `p` and the rate, so a stage it turns off is off in the latency too.
std::vector<double> runChannel(const std::vector<double> & in, const Params & p,
                               double sr, void (*tweak)(Config &) = 0) {
    const scoped_flush_denormals ftz;                // as every host runs the core
    Config cfg;
    if (tweak) tweak(cfg);
    cfg.compute(p, sr);
    Channel ch;
    ch.configure(cfg);

    std::vector<double> out;
    out.reserve(in.size());
    const size_t CHUNK = 257;                      // deliberately not a power of two
    double buf[CHUNK];
    const auto pullAll = [&]() {
        for (size_t avail; (avail = ch.available()) > 0; ) {
            const size_t t = (avail < CHUNK) ? avail : CHUNK;
            ch.pull(buf, t, 1);
            out.insert(out.end(), buf, buf + t);
        }
    };
    for (size_t pos = 0; pos < in.size(); pos += CHUNK) {
        const size_t k = (in.size() - pos < CHUNK) ? (in.size() - pos) : CHUNK;
        ch.push(&in[pos], k, 1);
        pullAll();
    }
    ch.drain();
    pullAll();
    out.resize(in.size(), 0.0);
    return out;
}

//! A 330 Hz tone over a floor, with a click every 211 .. 307 samples.
std::vector<double> clickedTone(size_t N, double sr, uint32_t seed) {
    std::vector<double> x(N);
    Rng rng(seed);
    for (size_t i = 0; i < N; ++i) {
        const double t = (double)i / sr;
        x[i] = 0.30 * sin(6.283185307 * 330.0 * t) + 0.01 * rng.centred();
    }
    for (size_t i = 2000; i + 16 < N; i += 211 + (rng.next() % 97)) {
        x[i] += 0.3 * rng.centred();
    }
    return x;
}

double rms(const std::vector<double> & v, size_t from, size_t to) {
    double s = 0.0;
    for (size_t i = from; i < to && i < v.size(); ++i) s += v[i] * v[i];
    const size_t n = (to > from) ? (to - from) : 1;
    return sqrt(s / (double)n);
}

void testStreaming() {
    printf("streaming behaviour\n");
    const double sr = 44100.0;
    const size_t N = 44100;
    const Params p = Params::defaults();
    Config probe;
    probe.compute(p, sr);
    const int lat = probe.latency;

    // config().latency is a buffering delay, not a shift: that many samples
    // must go in before the first block comes out, but the emitted stream is
    // aligned with the input. Pin both halves of that, because everything
    // below compares out[i] against in[i] and would quietly pass if the
    // alignment ever changed.
    {
        Channel ch;
        ch.configure(probe);
        std::vector<double> in((size_t)lat, 0.25);
        ch.push(&in[0], (size_t)lat - 1, 1);
        if (ch.available() != 0) {
            printf("  FAIL  output appeared before latency samples were fed\n");
            ++g_failures;
        }
        ch.push(&in[(size_t)lat - 1], 1, 1);
        if (ch.available() == 0) {
            printf("  FAIL  no output after latency samples were fed\n");
            ++g_failures;
        }
    }

    // Silence in, silence out.
    {
        std::vector<double> in(N, 0.0);
        const std::vector<double> out = runChannel(in, p, sr);
        double peak = 0.0;
        for (size_t i = 0; i < out.size(); ++i) peak = fabs(out[i]) > peak ? fabs(out[i]) : peak;
        if (!(peak == 0.0)) fail("silence stays silent", peak, 0.0);
    }

    // Clean tonal audio should come back essentially unchanged, allowing for
    // the reported latency.
    std::vector<double> clean(N);
    {
        Rng rng(31337u);
        for (size_t i = 0; i < N; ++i) {
            const double t = (double)i / sr;
            clean[i] = 0.30 * sin(6.283185307 * 440.0 * t)
                     + 0.15 * sin(6.283185307 * 1237.0 * t)
                     + 0.01 * rng.centred();
        }
    }
    {
        const std::vector<double> out = runChannel(clean, p, sr);
        double num = 0.0, den = 0.0;
        for (size_t i = 2000; i + 2000 < N; ++i) {
            const double d = out[i] - clean[i];
            num += d * d;
            den += clean[i] * clean[i];
        }
        const double snr = 10.0 * log10((den + 1e-300) / (num + 1e-300));
        printf("  clean-audio SNR through the repair path %.1f dB\n", snr);
        if (!(snr > 35.0)) { printf("  FAIL  clean audio is being damaged\n"); ++g_failures; }
    }

    // Injected clicks must come out smaller than they went in.
    {
        std::vector<double> dirty = clean;
        Rng rng(5150u);
        std::vector<size_t> at;
        for (size_t i = 5000; i + 5000 < N; i += 997) {
            const int len = 2 + (int)(rng.uniform() * 6.0);
            const double amp = 0.25 + 0.5 * rng.uniform();
            for (int k = 0; k < len && i + (size_t)k < N; ++k) {
                dirty[i + (size_t)k] += amp * ((k & 1) ? -1.0 : 1.0)
                                      * (1.0 - (double)k / (double)len);
            }
            at.push_back(i);
        }

        // Click energy left in the -2..14 sample neighbourhood of each one.
        auto reduction = [&](const std::vector<double> & out) {
            double before = 0.0, after = 0.0;
            for (size_t idx = 0; idx < at.size(); ++idx) {
                const size_t i = at[idx];
                if (i + 16 >= N) continue;
                for (int k = -2; k < 14; ++k) {
                    const size_t a = i + (size_t)k;
                    const double b0 = dirty[a] - clean[a];
                    const double a0 = out[a] - clean[a];
                    before += b0 * b0;
                    after += a0 * a0;
                }
            }
            return 10.0 * log10((before + 1e-300) / (after + 1e-300));
        };

        // The default replaces the damaged samples outright, so on a tone the
        // only thing left of a click is the interpolation error - which is
        // small. It measures 20.2 dB without the shape fit and 19.7 with it:
        // these bursts alternate at the Nyquist rate, nothing like a shellac
        // click, and the fit's 1-8 kHz shapes take a part of them. A floor of
        // 19 still catches a repair that has gone partial or stopped being
        // applied (at depth 0 it is 5 dB).
        // That is the repair's own figure, without the low keep. With it the
        // part of these bursts below 1.2 kHz stays where the burst is under
        // 12 dB over the tone: 18.9 dB.
        const double kept = reduction(runChannel(dirty, p, sr));
        printf("  injected click energy reduced by %.1f dB at the defaults\n", kept);
        if (!(kept > 18.0)) {
            printf("  FAIL  the defaults leave too much of each click\n");
            ++g_failures;
        }
        const double full = reduction(runChannel(dirty, p, sr, [](Config & c) { c.lowKeep = 0; }));
        printf("  ... and by %.1f dB without the low keep\n", full);
        if (!(full > 19.0)) {
            printf("  FAIL  the default repair leaves too much of each click\n");
            ++g_failures;
        }

        // At depth 0 the repair subtracts Config::wienerMax of the
        // discrepancy, so with a perfect estimate the click can only shrink by
        // -20*log10(1 - wienerMax) - about 5.2 dB at the calibrated 0.45.
        // Checking against that ceiling rather than against a loose floor is
        // what makes this test mean something: it says the interpolation is
        // accurate enough that the subtraction fraction is the only thing
        // holding it back. So it is the repair alone: these clicks, 44 a
        // second at up to 0.75, open the body key, and the stages after the
        // repair then take more of their top band - the body, fine and micro
        // stages and the flank repair took it from 5.0 to 5.6 dB before the
        // micro stage, and to 5.9 with it.
        Params p0 = p;
        p0.depth = 0.0f;
        const double red = reduction(runChannel(dirty, p0, sr,
                                                [](Config & c) { c.body = 0; c.flank = 0; }));
        Config probe2;
        probe2.compute(p0, sr);
        const double ceiling = -20.0 * log10(1.0 - probe2.wienerMax);
        printf("  at depth 0, reduced by %.1f dB (ceiling for a"
               " %.2f subtraction is %.1f dB)\n", red, probe2.wienerMax, ceiling);
        if (!(red > ceiling - 1.0)) {
            printf("  FAIL  well short of the subtraction ceiling\n");
            ++g_failures;
        }
        if (!(red < ceiling + 0.5)) {
            printf("  FAIL  above the subtraction ceiling, which is impossible\n");
            ++g_failures;
        }

        // The same, for clicks that start in the last few samples of a block
        // and run on into the next one. The clicks above land all over the
        // block and average this case away; it once came out at 0.8 dB.
        std::vector<double> edge = clean;
        std::vector<size_t> edgeAt;
        for (size_t b = 10; (b + 1) * (size_t)kBlock + 16 < N - 5000; b += 7) {
            const size_t i = b * (size_t)kBlock + (size_t)kBlock - 4;
            for (int k = 0; k < 10; ++k) {
                edge[i + (size_t)k] += 0.6 * ((k & 1) ? -1.0 : 1.0) * (1.0 - k / 10.0);
            }
            edgeAt.push_back(i);
        }
        const std::vector<double> edgeOut = runChannel(edge, p, sr);
        double eb = 0.0, ea = 0.0;
        for (size_t idx = 0; idx < edgeAt.size(); ++idx) {
            for (int k = -2; k < 14; ++k) {
                const size_t a = edgeAt[idx] + (size_t)k;
                eb += (edge[a] - clean[a]) * (edge[a] - clean[a]);
                ea += (edgeOut[a] - clean[a]) * (edgeOut[a] - clean[a]);
            }
        }
        const double edgeRed = 10.0 * log10((eb + 1e-300) / (ea + 1e-300));
        printf("  clicks straddling a block edge reduced by %.1f dB\n", edgeRed);
        if (!(edgeRed > 20.0)) {             // measures 33 at the defaults
            printf("  FAIL  a click across a block edge is only partly repaired\n");
            ++g_failures;
        }
    }

    // Hostile input: nothing non-finite may escape, and clean audio afterwards
    // must still come back clean.
    {
        std::vector<double> nasty(N, 0.0);
        for (size_t i = 0; i < N / 2; ++i) {
            switch (i % 6) {
            case 0: nasty[i] = 0.0; break;
            case 1: nasty[i] = 1e30; break;
            case 2: nasty[i] = -1e30; break;
            case 3: nasty[i] = 1e-320; break;         // denormal
            case 4: nasty[i] = (double)(i & 1) - 0.5; break;
            default: nasty[i] = 1.0e9; break;
            }
        }
        for (size_t i = N / 2; i < N; ++i) nasty[i] = clean[i];

        const std::vector<double> out = runChannel(nasty, p, sr);
        for (size_t i = 0; i < out.size(); ++i) {
            if (!(out[i] > -1e35 && out[i] < 1e35)) {
                fail("non-finite output from hostile input", out[i], 0.0);
                break;
            }
        }
        const double tail = rms(out, N - 4000, N);
        if (!(tail > 0.01)) {
            printf("  FAIL  did not recover after hostile input (tail rms %.3g)\n", tail);
            ++g_failures;
        }
    }

    // Dry/wet 0 must be a true bypass, sample for sample after the latency.
    {
        Params bp = Params::defaults();
        bp.dryWet = 0.0f;
        std::vector<double> dirty = clean;
        for (size_t i = 5000; i + 5000 < N; i += 997) dirty[i] += 0.5;
        const std::vector<double> out = runChannel(dirty, bp, sr);
        double worst = 0.0;
        for (size_t i = 0; i < N; ++i) {
            const double d = fabs(out[i] - dirty[i]);
            if (d > worst) worst = d;
        }
        if (!(worst == 0.0)) fail("dry/wet 0 is a bit-exact bypass", worst, 0.0);
    }
}

//! Every supported model order, through the real streaming path.
//!
//! The inner products are vectorised with a tail: eight doubles per iteration,
//! then two, then one. `order + 1` taps and `n - d` autocorrelation lengths hit
//! every residue class, so sweeping the order is what covers the tail
//! arithmetic. A mistake there would be silent - a wrong last tap still
//! produces plausible audio - so this checks reconstruction actually works at
//! each order rather than merely that nothing crashed.
void testOrderSweep() {
    printf("every model order through the streaming path\n");
    const double sr = 44100.0;
    const size_t N = 16384;

    std::vector<double> clean(N);
    Rng rng(2024u);
    for (size_t i = 0; i < N; ++i) {
        const double t = (double)i / sr;
        clean[i] = 0.30 * sin(6.283185307 * 392.0 * t)
                 + 0.12 * sin(6.283185307 * 987.0 * t)
                 + 0.01 * rng.centred();
    }
    std::vector<double> dirty = clean;
    std::vector<size_t> at;
    for (size_t i = 3000; i + 3000 < N; i += 611) {
        const int len = 2 + (int)(rng.uniform() * 5.0);
        const double amp = 0.30 + 0.4 * rng.uniform();
        for (int k = 0; k < len && i + (size_t)k < N; ++k) {
            dirty[i + (size_t)k] += amp * ((k & 1) ? -1.0 : 1.0);
        }
        at.push_back(i);
    }

    double worstRed = 1e9;
    int worstOrder = 0, checked = 0;
    for (int order = (int)kMinOrder; order <= (int)kMaxOrder; order += 2) {
        Params p = Params::defaults();
        p.order = order;
        p.sanitize();
        if (p.order != order) continue;          // sanitize() rejected it

        const std::vector<double> out = runChannel(dirty, p, sr);

        for (size_t i = 0; i < out.size(); ++i) {
            if (!(out[i] > -1e35 && out[i] < 1e35)) {
                printf("  FAIL  order %d produced non-finite output\n", order);
                ++g_failures;
                break;
            }
        }

        double before = 0.0, after = 0.0;
        for (size_t idx = 0; idx < at.size(); ++idx) {
            const size_t i = at[idx];
            if (i + 12 >= N) continue;
            for (int k = -2; k < 10; ++k) {
                const size_t a = i + (size_t)k;
                const double b0 = dirty[a] - clean[a];
                const double a0 = out[a] - clean[a];
                before += b0 * b0;
                after += a0 * a0;
            }
        }
        const double red = 10.0 * log10((before + 1e-300) / (after + 1e-300));
        if (red < worstRed) { worstRed = red; worstOrder = order; }
        ++checked;
        if (!(red > 6.0)) {      // full replacement; the worst order measures 10
            printf("  FAIL  order %d reduced clicks by only %.1f dB\n", order, red);
            ++g_failures;
        }
    }
    printf("  %d orders checked, worst click reduction %.1f dB (at order %d)\n",
           checked, worstRed, worstOrder);
    if (!(checked > 100)) {
        printf("  FAIL  expected to sweep far more orders than %d\n", checked);
        ++g_failures;
    }
}

//! The wide kernels - AVX2 or NEON - sum in a different order and fuse the
//! multiply-adds, so they may differ from the baseline in the last bits and
//! nowhere else. Every order, because each changes the tap count and with it
//! which remainder paths of the blocked filter run. Where the CPU has no AVX2
//! this compares the baseline with itself, and says so.
void testKernels() {
    allowWideKernels(true);
    const char * wide = kernelName();
    printf("Wide kernels against the baseline (%s here)\n", wide);
    const double sr = 44100.0;
    const size_t N = 16384;

    std::vector<double> dirty(N);
    Rng rng(77u);
    for (size_t i = 0; i < N; ++i) {
        const double t = (double)i / sr;
        dirty[i] = 0.30 * sin(6.283185307 * 392.0 * t)
                 + 0.12 * sin(6.283185307 * 987.0 * t)
                 + 0.01 * rng.centred();
    }
    // Dense small crackle and some larger clicks, so that both passes and
    // the re-repair have work to do.
    for (size_t i = 2000; i + 16 < N; i += 37 + (rng.next() % 97)) {
        dirty[i] += (rng.uniform() < 0.1 ? 0.4 : 0.03) * rng.centred();
    }

    double worst = 0.0;
    int worstOrder = 0, checked = 0;
    for (int order = (int)kMinOrder; order <= (int)kMaxOrder; order += 2) {
        Params p = Params::defaults();
        p.order = order;
        p.sanitize();
        if (p.order != order) continue;

        allowWideKernels(false);
        const std::vector<double> base = runChannel(dirty, p, sr);
        allowWideKernels(true);
        const std::vector<double> fast = runChannel(dirty, p, sr);

        for (size_t i = 0; i < N; ++i) {
            const double d = fabs(fast[i] - base[i]);
            if (!(d <= worst)) { worst = d; worstOrder = order; }
        }
        ++checked;
    }
    allowWideKernels(true);
    printf("  %d orders, worst difference %.3g (at order %d)\n",
           checked, worst, worstOrder);
    // Rounding is ~1e-16 of the signal. A detection decided differently would
    // be a whole click's worth - far above this.
    if (!(worst < 1e-9)) {
        printf("  FAIL  the kernels disagree by more than rounding\n");
        ++g_failures;
    }
}

//! Delta mode must output exactly what normal mode takes out, so that what is
//! heard through it is what the repair removes and nothing else.
void testDelta() {
    printf("delta output\n");
    const double sr = 44100.0;
    const size_t N = 32768;
    const std::vector<double> dirty = clickedTone(N, sr, 91u);

    const float wets[2] = { 1.0f, 0.6f };
    for (int k = 0; k < 2; ++k) {
        Params p = Params::defaults();
        p.dryWet = wets[k];
        const std::vector<double> out = runChannel(dirty, p, sr);
        p.delta = true;
        const std::vector<double> del = runChannel(dirty, p, sr);

        double worst = 0.0, removed = 0.0;
        for (size_t i = 0; i < N; ++i) {
            const double d = fabs(del[i] - (dirty[i] - out[i]));
            if (d > worst) worst = d;
            removed += del[i] * del[i];
        }
        printf("  wet %.1f: worst difference from input - output %.3g\n",
               (double)wets[k], worst);
        // At wet 1 the normal mix is y + 0*d, so the two are the same sum;
        // below it they differ by rounding only.
        if (!(k == 0 ? worst == 0.0 : worst < 1e-12)) {
            printf("  FAIL  delta is not what the repair removes\n");
            ++g_failures;
        }
        if (!(removed > 0.0)) {
            printf("  FAIL  delta is silent; nothing was repaired\n");
            ++g_failures;
        }
    }

    // A live toggle must not reset the pipeline.
    Config a, b;
    Params p = Params::defaults();
    a.compute(p, sr);
    p.delta = true;
    b.compute(p, sr);
    Channel ch;
    ch.configure(a);
    if (!ch.retune(b)) {
        printf("  FAIL  switching delta on needs a reconfigure\n");
        ++g_failures;
    }
}

//! A stream that starts or stops mid-note - a seek, or a gapless change of
//! track, where the wrapper resets and drains the pipeline - must come out
//! with its edges alone. The step from or to the silence either side used to
//! read as a click: the first and last 10 ms were rebuilt from the silence,
//! changed by -10 to -25 dB, and at the default order the step opened the
//! body key, whose stages then cut this steady tone by 25 dB for two seconds.
void testEdges() {
    printf("stream edges\n");
    const double sr = 44100.0;
    const size_t N = (size_t)(3.0 * sr), W = (size_t)(0.010 * sr), T = (size_t)(2.0 * sr);
    const int orders[3] = { 32, 128, 256 };
    for (int a = 0; a < 2; ++a) {
        const double amp = a ? 0.5 : 0.1;
        std::vector<double> x(N);
        Rng rng(5u);
        for (size_t i = 0; i < N; ++i) {
            const double t = (double)i / sr;
            x[i] = amp * (sin(6.283185307 * 220.0 * t + 1.3) + 0.5 * sin(6.283185307 * 1330.0 * t + 0.4))
                 + 1e-3 * rng.centred();
        }
        for (int o = 0; o < 3; ++o) {
            Params p = Params::defaults();
            p.order = orders[o];
            const std::vector<double> y = runChannel(x, p, sr);
            std::vector<double> d(N);
            for (size_t i = 0; i < N; ++i) d[i] = y[i] - x[i];
            const double first = 20.0 * log10(rms(d, 0, W) / rms(x, 0, W) + 1e-30);
            const double last = 20.0 * log10(rms(d, N - W, N) / rms(x, N - W, N) + 1e-30);
            const double opening = 20.0 * log10(rms(d, 0, T) / rms(x, 0, T) + 1e-30);
            printf("  amplitude %.1f, order %3d: first 10 ms %6.1f dB, last 10 ms %6.1f dB,"
                   " first 2 s %6.1f dB\n", amp, orders[o], first, last, opening);
            if (!(first < -40.0 && last < -40.0 && opening < -40.0)) {
                printf("  FAIL  the edges of the stream were repaired as clicks\n");
                ++g_failures;
            }
        }
    }
}

//! What the wrappers rely on when a slider moves under a running stream:
//! retune() takes effect from the next sample out, without a reset, and
//! refuses whatever would need other buffers.
void testRetune() {
    printf("live retune\n");
    const double sr = 44100.0;
    const size_t N = 65536;
    const std::vector<double> dirty = clickedTone(N, sr, 17u);

    Params p = Params::defaults();
    Config a;
    a.compute(p, sr);
    Channel ch;
    ch.configure(a);

    // Half the stream wet, then Dry/Wet to 0 between two pulls.
    std::vector<double> out(N, 0.0);
    size_t got = 0;
    ch.push(&dirty[0], N / 2, 1);
    got = ch.available();
    ch.pull(&out[0], got, 1);
    p.dryWet = 0.0f;
    Config b;
    b.compute(p, sr);
    if (!ch.retune(b)) {
        printf("  FAIL  Dry/Wet needs a reconfigure\n");
        ++g_failures;
        return;
    }
    ch.push(&dirty[N / 2], N - N / 2, 1);
    ch.drain();
    ch.pull(&out[got], N - got, 1);

    double before = 0.0, after = 0.0;
    for (size_t i = 0; i < got; ++i) before = fmax(before, fabs(out[i] - dirty[i]));
    for (size_t i = got; i < N; ++i) after = fmax(after, fabs(out[i] - dirty[i]));
    printf("  wet until sample %zu: worst change %.3g; dry after it: %.3g\n", got, before, after);
    if (!(before > 0.01)) {
        printf("  FAIL  nothing was repaired before the retune\n");
        ++g_failures;
    }
    if (after != 0.0) {
        printf("  FAIL  Dry/Wet 0 is not the input, bit for bit, from the next sample out\n");
        ++g_failures;
    }

    // Max repair sizes the pipeline: a live move has to be refused.
    p.maxLengthMs = 2.0f * Params::defaults().maxLengthMs;
    Config c;
    c.compute(p, sr);
    if (c.maxRun == a.maxRun || ch.retune(c)) {
        printf("  FAIL  retune() took a Max repair move (maxRun %d -> %d)\n", a.maxRun, c.maxRun);
        ++g_failures;
    }
}

//! Decrackle off is the AR repair alone: the same output, bit for bit, as
//! every later stage turned off by hand, and the same latency. It cannot go in
//! live, because it changes the latency.
void allStagesOff(Config & c) {
    c.shape = 0; c.body = 0; c.fine = 0; c.micro = 0; c.mid = 0;
    c.flank = 0; c.crackleFloor = 0; c.carpet = 0; c.carpetFano = 0; c.pop = 0;
    c.surface = 0; c.noteKeep = 0;
}

void testDecrackleOff() {
    printf("decrackle off\n");
    const double sr = 44100.0;
    const size_t N = (size_t)(3.0 * sr);
    const std::vector<double> dirty = clickedTone(N, sr, 29u);

    Params p = Params::defaults();
    const std::vector<double> full = runChannel(dirty, p, sr);
    const std::vector<double> manual = runChannel(dirty, p, sr, allStagesOff);
    p.decrackle = false;
    const std::vector<double> repairOnly = runChannel(dirty, p, sr);

    double worst = 0.0, removed = 0.0;
    for (size_t i = 0; i < N; ++i) {
        worst = fmax(worst, fabs(repairOnly[i] - manual[i]));
        removed += (dirty[i] - repairOnly[i]) * (dirty[i] - repairOnly[i]);
    }
    printf("  worst difference from the stages off by hand %.3g\n", worst);
    if (worst != 0.0) {
        printf("  FAIL  decrackle off is not the AR repair alone\n");
        ++g_failures;
    }
    if (!(removed > 0.0)) {
        printf("  FAIL  decrackle off repaired nothing\n");
        ++g_failures;
    }

    Config a, b, m;
    Params q = Params::defaults();
    a.compute(q, sr);
    q.decrackle = false;
    b.compute(q, sr);
    allStagesOff(m);
    m.compute(Params::defaults(), sr);
    printf("  latency %d full, %d decrackle off\n", a.latency, b.latency);
    if (b.latency != m.latency || !(b.latency < a.latency)) {
        printf("  FAIL  decrackle off latency %d, stages off by hand %d\n", b.latency, m.latency);
        ++g_failures;
    }
    if (q == Params::defaults()) {
        printf("  FAIL  Params == does not see decrackle\n");
        ++g_failures;
    }
    Channel ch;
    ch.configure(a);
    if (b.structurallyEquals(a) || ch.retune(b)) {
        printf("  FAIL  retune() took decrackle off\n");
        ++g_failures;
    }
    (void)full;
}

//! Deep top-band cleaning is the fine and micro stages' clip at twice their
//! background, as up to 1.1.3, where the default is four times: the same
//! output, bit for bit, as those two set to 2 by hand, and more taken from a
//! carpet of crackle than at the default. Nothing it changes sizes anything,
//! so it goes in live.
void testDeepTop() {
    printf("deep top-band cleaning\n");
    const double sr = 44100.0;
    const size_t N = (size_t)(4.0 * sr);
    std::vector<double> x(N);
    Rng rng(6161u);
    for (size_t i = 0; i < N; ++i) x[i] = 0.004 * rng.centred();
    for (size_t i = 500; i + 2 < N; i += 90 + (rng.next() % 120)) {
        const double a = (rng.next() & 1u) ? 0.05 : -0.05;
        x[i] += a; x[i + 1] -= 0.6 * a;
    }

    Params p = Params::defaults();
    const std::vector<double> def = runChannel(x, p, sr);
    const std::vector<double> manual =
        runChannel(x, p, sr, [](Config & c) { c.fineAlpha = 2.0; c.microAlpha = 2.0; });
    p.deepTop = true;
    const std::vector<double> deep = runChannel(x, p, sr);

    double worst = 0.0, eDef = 0.0, eDeep = 0.0;
    for (size_t i = 0; i < N; ++i) {
        worst = fmax(worst, fabs(deep[i] - manual[i]));
        eDef += (x[i] - def[i]) * (x[i] - def[i]);
        eDeep += (x[i] - deep[i]) * (x[i] - deep[i]);
    }
    printf("  worst difference from the clip set by hand %.3g; taken %.2f dB re the default\n",
           worst, 10.0 * log10(eDeep / (eDef + 1e-300) + 1e-300));
    if (worst != 0.0) {
        printf("  FAIL  deep top-band cleaning is not the clip at 2\n");
        ++g_failures;
    }
    if (!(eDeep > eDef)) {
        printf("  FAIL  deep top-band cleaning takes no more than the default\n");
        ++g_failures;
    }

    Config a, b;
    a.compute(Params::defaults(), sr);
    b.compute(p, sr);
    if (a.fineAlpha != 4.0 || a.microAlpha != 4.0 || b.fineAlpha != 2.0 || b.microAlpha != 2.0) {
        printf("  FAIL  clip %g / %g by default, %g / %g deep\n",
               a.fineAlpha, a.microAlpha, b.fineAlpha, b.microAlpha);
        ++g_failures;
    }
    if (p == Params::defaults()) {
        printf("  FAIL  Params == does not see deepTop\n");
        ++g_failures;
    }
    Channel ch;
    ch.configure(a);
    if (!b.structurallyEquals(a) || !ch.retune(b)) {
        printf("  FAIL  retune() refused deep top-band cleaning\n");
        ++g_failures;
    }
}

//! The low keep puts back the low band of what small repairs took, and only
//! that: what it changes is smooth, it takes less than the repair alone, a
//! click far over the music is repaired as before, and it costs whole blocks.
void testLowKeep() {
    printf("low keep\n");
    const double sr = 44100.0;
    const size_t N = (size_t)(3.0 * sr);
    std::vector<double> x(N);
    Rng rng(77u);
    for (size_t i = 0; i < N; ++i) {
        const double t = (double)i / sr;
        x[i] = 0.25 * sin(6.283185307 * 196.0 * t) + 0.15 * sin(6.283185307 * 587.0 * t)
             + 0.01 * rng.centred();
    }
    std::vector<double> clean = x;
    // Small clicks, about the level of the music, one-sided so that they have
    // a low band; and one far over it, alone in the last second.
    for (size_t i = 3000; i + 3 < 2 * N / 3; i += 401 + (rng.next() % 97)) {
        x[i] += 0.20; x[i + 1] += 0.12; x[i + 2] += 0.05;
    }
    const size_t big = 5 * N / 6;
    x[big] += 0.95; x[big + 1] += 0.6; x[big + 2] += 0.25;

    Params p = Params::defaults();
    p.decrackle = false;
    const std::vector<double> on = runChannel(x, p, sr);
    const std::vector<double> off = runChannel(x, p, sr, [](Config & c) { c.lowKeep = 0; });

    double d2 = 0.0, dd2 = 0.0, eOn = 0.0, eOff = 0.0, nearBig = 0.0;
    for (size_t i = 2000; i + 2000 < N; ++i) {
        const double d = on[i] - off[i], d1 = on[i - 1] - off[i - 1];
        d2 += d * d;
        dd2 += (d - d1) * (d - d1);
        eOn += (x[i] - on[i]) * (x[i] - on[i]);
        eOff += (x[i] - off[i]) * (x[i] - off[i]);
        if (i + 400 > big && i < big + 400) nearBig = fmax(nearBig, fabs(d));
    }
    printf("  what it puts back: %.1f dB re the repair's removal; its first difference %.1f dB re itself\n",
           10.0 * log10(d2 / eOff + 1e-300), 10.0 * log10(dd2 / (d2 + 1e-300) + 1e-300));
    if (!(d2 > 0.0)) { printf("  FAIL  the low keep changed nothing\n"); ++g_failures; }
    // Below 1.2 kHz at 44.1 kHz a first difference is 15 dB down or more.
    if (!(dd2 < 0.05 * d2)) { printf("  FAIL  what it puts back is not a low band\n"); ++g_failures; }
    printf("  removed with it %.1f dB re without\n", 10.0 * log10(eOn / eOff));
    if (!(eOn < eOff)) { printf("  FAIL  it takes more than the repair alone\n"); ++g_failures; }
    printf("  around a click 12 dB over the music: worst change %.3g\n", nearBig);
    if (!(nearBig < 5e-3)) { printf("  FAIL  a big click's low band came back\n"); ++g_failures; }

    Config a, b;
    a.compute(p, sr);
    b.lowKeep = 0;
    b.compute(p, sr);
    printf("  latency %d with it, %d without\n", a.latency, b.latency);
    if (a.latency - b.latency != a.lowKeepLatency || a.lowKeepLatency <= 0
        || a.lowKeepLatency % (int)kBlock != 0) {
        printf("  FAIL  its delay is not whole blocks, or not in the latency\n");
        ++g_failures;
    }
    (void)clean;
}

//! The note keep puts back the share of held notes that the stages took, and
//! nothing of the rest: under a dense carpet with notes in it, the notes come
//! nearer their level in the input, by much more than the noise rises; on the
//! carpet alone hardly anything changes; and it costs whole blocks.
//! The hiss cut (Config::hissCut): hiss alone falls by its depth, partials in
//! it stay, a loud broadband passage passes, and it adds no latency.
void testHissCut() {
    printf("hiss cut\n");
    const double sr = 44100.0;
    const size_t N = (size_t)(12.0 * sr), loud = (size_t)(9.0 * sr);
    static const double kHz[3] = { 4186.0, 5588.0, 7040.0 };
    std::vector<double> x(N);
    Rng rng(77u);
    for (size_t i = 0; i < N; ++i) {
        x[i] = (i >= loud ? 0.06 : 0.003) * rng.centred();
        for (int q = 0; q < 3; ++q) x[i] += 0.003 * sin(6.283185307179586 * kHz[q] / sr * (double)i);
    }
    const Params p = Params::defaults();
    const std::vector<double> a = runChannel(x, p, sr);
    const std::vector<double> b = runChannel(x, p, sr, [](Config & c) { c.hissCut = 6.0; });
    // Over 5..8 s: each partial's level, and what is left without them. The
    // partials' amplitudes by projection, then the rest through 1 - z^-2,
    // which weighs the middle of the band: the cut stops at 20 kHz.
    const auto look = [&](const std::vector<double> & y, size_t from, size_t to, double * part) {
        std::vector<double> r(y.begin() + (ptrdiff_t)from, y.begin() + (ptrdiff_t)to);
        *part = 0.0;
        for (int q = 0; q < 3; ++q) {
            const double w = 6.283185307179586 * kHz[q] / sr;
            double c = 0.0, s = 0.0;
            for (size_t i = 0; i < r.size(); ++i) { c += r[i] * cos(w * (double)i); s += r[i] * sin(w * (double)i); }
            c *= 2.0 / (double)r.size(); s *= 2.0 / (double)r.size();
            for (size_t i = 0; i < r.size(); ++i) r[i] -= c * cos(w * (double)i) + s * sin(w * (double)i);
            *part += 10.0 * log10(c * c + s * s + 1e-300) / 3.0;
        }
        double e = 0.0;
        for (size_t i = 2; i < r.size(); ++i) { const double d = r[i] - r[i - 2]; e += d * d; }
        return 10.0 * log10(e + 1e-300);
    };
    double pa, pb, la, lb;
    const double ha = look(a, (size_t)(5.0 * sr), (size_t)(8.0 * sr), &pa), hb = look(b, (size_t)(5.0 * sr), (size_t)(8.0 * sr), &pb);
    const double va = look(a, (size_t)(9.5 * sr), (size_t)(11.0 * sr), &la), vb = look(b, (size_t)(9.5 * sr), (size_t)(11.0 * sr), &lb);
    printf("  hiss %.2f dB, partials %.2f dB, a loud passage %.2f dB\n", hb - ha, pb - pa, vb - va);
    if (!(hb - ha < -4.0 && hb - ha > -6.5)) { printf("  FAIL  the hiss did not fall by its depth\n"); ++g_failures; }
    if (!(fabs(pb - pa) < 0.3)) { printf("  FAIL  the partials moved\n"); ++g_failures; }
    if (!(fabs(vb - va) < 0.1)) { printf("  FAIL  the loud passage was cut\n"); ++g_failures; }
    Config c, d;
    c.compute(p, sr);
    d.hissCut = 6.0;
    d.compute(p, sr);
    if (c.latency != d.latency || c.hissHist != 0 || d.hissHist <= 0) { printf("  FAIL  its latency, or it is on by default\n"); ++g_failures; }

    // The user's control: the same cut, whole dB off a 0..1 slider; between
    // two depths it goes in live, on or off it does not.
    Params q = Params::defaults(), deeper = q, bare = q;
    q.hissCut = 6;
    deeper.hissCut = 9;
    if (runChannel(x, q, sr) != b) { printf("  FAIL  Params::hissCut is not Config's\n"); ++g_failures; }
    Config on, more, none;
    on.compute(q, sr);
    more.compute(deeper, sr);
    bare.hissCut = 6;
    bare.decrackle = false;
    none.compute(bare, sr);
    Channel ch;
    ch.configure(on);
    if (!ch.retune(more) || ch.retune(c) || none.hissHist != 0) { printf("  FAIL  what goes in live, or it runs with Decrackle off\n"); ++g_failures; }
    const float s[Params::kSliderCount] = { 0.9f, 0.4677f };
    const float at[6] = { -1.0f, 0.0f, 0.66f, 1.0f, 7.0f, (float)NAN };
    const int want[6] = { 0, 0, 6, 9, 9, 0 };
    for (int i = 0; i < 6; ++i) {
        const Params r = Params::fromSliders(s, true, false, at[i]);
        if (r.hissCut != want[i]) { printf("  FAIL  slider %g reads %d dB\n", (double)at[i], r.hissCut); ++g_failures; }
    }
    if (q == Params::defaults()) { printf("  FAIL  Params == does not see hissCut\n"); ++g_failures; }
}

void testNoteKeep() {
    printf("note keep\n");
    const double sr = 44100.0;
    const size_t N = (size_t)(8.0 * sr), from = (size_t)(4.0 * sr);
    static const double kHz[3] = { 1318.5, 1975.5, 2637.0 };
    std::vector<double> carpet(N), x(N);
    Rng rng(911u);
    for (size_t i = 0; i < N; ++i) carpet[i] = 0.004 * rng.centred();
    for (size_t i = 500; i + 2 < N; i += 90 + (rng.next() % 120)) {
        const double a = (rng.next() & 1u) ? 0.05 : -0.05;
        carpet[i] += a; carpet[i + 1] -= 0.6 * a;
    }
    for (size_t i = 0; i < N; ++i) {
        x[i] = carpet[i];
        for (int q = 0; q < 3; ++q) x[i] += 0.003 * sin(6.283185307179586 * kHz[q] / sr * (double)i);
    }
    const Params p = Params::defaults();
    const auto off = [](Config & c) { c.noteKeep = 0; };
    const std::vector<double> on1 = runChannel(x, p, sr), off1 = runChannel(x, p, sr, off);
    const std::vector<double> on0 = runChannel(carpet, p, sr), off0 = runChannel(carpet, p, sr, off);

    // Each note's level in y, against what was put in, over the last 4 s.
    const auto level = [&](const std::vector<double> & y, double hz) {
        double c = 0.0, s = 0.0;
        for (size_t i = from; i < N; ++i) {
            const double w = 6.283185307179586 * hz / sr * (double)i;
            c += y[i] * cos(w); s += y[i] * sin(w);
        }
        return 20.0 * log10(2.0 * sqrt(c * c + s * s) / (double)(N - from) / 0.003 + 1e-300);
    };
    double lostOn = 0.0, lostOff = 0.0;
    for (int q = 0; q < 3; ++q) { lostOn += level(on1, kHz[q]) / 3.0; lostOff += level(off1, kHz[q]) / 3.0; }
    double e = 0.0, d = 0.0;
    for (size_t i = from; i < N; ++i) { e += off0[i] * off0[i]; d += (on0[i] - off0[i]) * (on0[i] - off0[i]); }
    const double back = 10.0 * log10(d / e + 1e-300);
    printf("  held notes %.2f dB with it, %.2f without; what it returns of a bare carpet %.1f dB re the output\n",
           lostOn, lostOff, back);
    if (!(lostOff < -0.5)) { printf("  FAIL  the stages took nothing from the notes: no test\n"); ++g_failures; }
    if (!(lostOn > 0.5 * lostOff && lostOn < 0.2)) { printf("  FAIL  the notes did not come back\n"); ++g_failures; }
    if (!(back < -18.0)) { printf("  FAIL  the carpet came back\n"); ++g_failures; }

    Config a, b;
    a.compute(p, sr);
    b.noteKeep = 0;
    b.compute(p, sr);
    if (a.latency - b.latency != a.noteKeepLatency || a.noteKeepLatency <= 0
        || a.noteKeepLatency % (int)kBlock != 0) {
        printf("  FAIL  its delay is not whole blocks, or not in the latency\n");
        ++g_failures;
    }
}

//! The low pop stage's busy frame: a smooth 2 ms pulse on steady low notes is
//! taken, with the test or without, to the bit; the same pulse where a new
//! note starts every 60 ms is left alone, where without the test it goes.
//! Without the exemption for large pulses: on so little noise these are large.
void testPopBusy() {
    printf("low pop stage, the busy frame\n");
    const double sr = 44100.0;
    const size_t N = (size_t)(4.0 * sr);
    const double w = 6.283185307 / sr;
    std::vector<double> steady(N), busy(N), pulse(N, 0.0);
    Rng rng(4242u);
    static const double kNotes[6] = { 196.0, 262.0, 330.0, 247.0, 294.0, 392.0 };
    const size_t step = (size_t)(0.060 * sr);
    for (size_t i = 0; i < N; ++i) {
        const double n = 0.004 * rng.centred();
        steady[i] = 0.20 * sin(w * 196.0 * (double)i) + 0.12 * sin(w * 330.0 * (double)i)
                  + 0.08 * sin(w * 523.0 * (double)i) + n;
        // A note of 60 ms, starting at full level: its start is something no
        // model of what came before describes.
        const size_t k = i / step, at = i % step;
        const double f = kNotes[k % 6];
        const double env = exp(-(double)at / (0.030 * sr));
        busy[i] = 0.35 * env * (sin(w * f * (double)at) + 0.5 * sin(w * 2.0 * f * (double)at)) + n;
    }
    // One pulse every 0.4 s, 2 ms of a raised cosine, mid-note in `busy`.
    const int len = (int)(0.002 * sr);
    std::vector<size_t> at;
    for (size_t p = (size_t)(0.5 * sr); p + (size_t)len < N - (size_t)(0.5 * sr); p += (size_t)(0.4 * sr)) {
        const size_t q = p / step * step + step / 2;
        at.push_back(q);
        for (int j = 0; j < len; ++j)
            pulse[q + (size_t)j] += 0.30 * 0.5 * (1.0 - cos(6.283185307 * ((double)j + 0.5) / (double)len));
    }
    Params p = Params::defaults();
    const auto taken = [&](const std::vector<double> & music, bool test) {
        std::vector<double> x(N);
        for (size_t i = 0; i < N; ++i) x[i] = music[i] + pulse[i];
        const std::vector<double> y = test
            ? runChannel(x, p, sr, [](Config & c) { c.popKey = 0; c.popBusyT = 1e12; })
            : runChannel(x, p, sr, [](Config & c) { c.popKey = 0; c.popBusyT = 0.0; });
        // The share of the pulses' energy that went: projection of what was
        // removed on the pulses.
        double num = 0.0, den = 0.0;
        for (size_t i = 0; i < N; ++i) { num += (x[i] - y[i]) * pulse[i]; den += pulse[i] * pulse[i]; }
        return num / den;
    };
    const double sOn = taken(steady, true), sOff = taken(steady, false);
    const double bOn = taken(busy, true), bOff = taken(busy, false);
    printf("  share of the pulses taken: steady notes %.2f (%.2f without the test), "
           "a new note every 60 ms %.2f (%.2f)\n", sOn, sOff, bOn, bOff);
    if (!(sOn > 0.8)) { printf("  FAIL  pulses on steady notes are left\n"); ++g_failures; }
    if (sOn != sOff) { printf("  FAIL  the test changes a quiet frame\n"); ++g_failures; }
    if (!(bOn < 0.5 * bOff + 0.05)) { printf("  FAIL  pulses among attacks are still taken\n"); ++g_failures; }
}

//! The crackle floor's cap: music that never stops at 1-1.9 kHz, 12 dB over a
//! level noise, makes the stage's floor there its own; with the cap the floor
//! is the noise's, read at 2-3 kHz, and the music is left. Noise alone is cut
//! as it was.
void testFloorCap() {
    printf("crackle floor stage, the cap below 2 kHz\n");
    const double sr = 44100.0;
    const size_t N = (size_t)(8.0 * sr);
    const double w = 6.283185307 / sr;
    std::vector<double> noise(N), music(N, 0.0);
    Rng rng(909u);
    for (size_t i = 0; i < N; ++i) noise[i] = 0.004 * rng.centred();
    // Dense small clicks: what opens the stage's key.
    for (size_t i = 500; i + 2 < N; i += 90 + (rng.next() % 120)) {
        const double a = (rng.next() & 1u) ? 0.05 : -0.05;
        noise[i] += a; noise[i + 1] -= 0.6 * a;
    }
    // 120 partials 7.5 Hz apart: a band of noise that is always there.
    for (int k = 0; k < 120; ++k) {
        const double f = 1000.0 + 7.5 * (double)k + 3.0 * rng.centred();
        const double ph = 6.283185307 * (rng.centred() + 0.5);
        for (size_t i = 0; i < N; ++i) music[i] += 0.0011 * sin(w * f * (double)i + ph);
    }
    Params p = Params::defaults();
    const auto stage = [&](const std::vector<double> & x, bool cap, double * share) {
        const std::vector<double> none = runChannel(x, p, sr, [](Config & c) { c.crackleFloor = 0; });
        const std::vector<double> y = cap
            ? runChannel(x, p, sr)
            : runChannel(x, p, sr, [](Config & c) { c.crackleFloorRef1 = 0.0; });
        double e = 0.0, num = 0.0, den = 0.0;
        for (size_t i = (size_t)(2.0 * sr); i + (size_t)sr < N; ++i) {
            const double r = none[i] - y[i];
            e += r * r; num += r * music[i]; den += music[i] * music[i];
        }
        if (share) *share = num / den;
        return e;
    };
    std::vector<double> x(N);
    for (size_t i = 0; i < N; ++i) x[i] = noise[i] + music[i];
    double mOn = 0.0, mOff = 0.0;
    stage(x, true, &mOn);
    stage(x, false, &mOff);
    const double nOn = stage(noise, true, 0), nOff = stage(noise, false, 0);
    printf("  share of the music the stage takes: %.3f with the cap, %.3f without\n", mOn, mOff);
    printf("  noise alone: what the stage takes with the cap, %.2f dB re without\n",
           10.0 * log10(nOn / (nOff + 1e-300) + 1e-300));
    if (!(nOff > 0.0 && mOff > 0.05)) { printf("  FAIL  the stage did not run, or took no music without the cap\n"); ++g_failures; }
    if (!(mOn < 0.4 * mOff)) { printf("  FAIL  the cap leaves the music's floor in\n"); ++g_failures; }
    if (!(nOn > 0.8 * nOff && nOn < 1.05 * nOff)) { printf("  FAIL  the cap changes what is taken from noise alone\n"); ++g_failures; }
}

//! The top band's back-off: a carpet of small clicks over a noise floor, and
//! twice a loud band of noise at 5-11 kHz, as a cymbal is. Without the
//! back-off the fine and micro stages clip that band's peaks as they clip the
//! crackle; with it they take much less of it. In the quiet between, where
//! the band stands at its floor, they take what they took.
void testFineMask() {
    printf("fine stage, the top band's back-off\n");
    const double sr = 44100.0;
    const size_t N = (size_t)(8.0 * sr);
    std::vector<double> noise(N), music(N, 0.0);
    Rng rng(5150u);
    for (size_t i = 0; i < N; ++i) noise[i] = 0.004 * rng.centred();
    for (size_t i = 500; i + 2 < N; i += 90 + (rng.next() % 120)) {
        const double a = (rng.next() & 1u) ? 0.05 : -0.05;
        noise[i] += a; noise[i + 1] -= 0.6 * a;
    }
    // White noise through a band-pass at 7.5 kHz, Q 1 (RBJ), then 2nd order
    // again: the loud sections 3-5 s and 6.5-8 s, with 20 ms ramps.
    {
        const double w0 = 6.283185307 * 7500.0 / sr, al = sin(w0) / 2.0, a0 = 1.0 + al;
        const double b0 = al / a0, b2 = -al / a0, a1 = -2.0 * cos(w0) / a0, a2 = (1.0 - al) / a0;
        double x1 = 0, x2 = 0, y1 = 0, y2 = 0, u1 = 0, u2 = 0, v1 = 0, v2 = 0;
        const double ramp = 0.020 * sr;
        for (size_t i = 0; i < N; ++i) {
            const double x = rng.centred();
            const double y = b0 * x + b2 * x2 - a1 * y1 - a2 * y2;
            x2 = x1; x1 = x; y2 = y1; y1 = y;
            const double v = b0 * y + b2 * u2 - a1 * v1 - a2 * v2;
            u2 = u1; u1 = y; v2 = v1; v1 = v;
            const double t = (double)i;
            static const double kLoud[2][2] = { { 3.0, 5.0 }, { 6.5, 8.0 } };
            double env = 0.0;
            for (int s = 0; s < 2; ++s) {
                const double a = kLoud[s][0] * sr, b = kLoud[s][1] * sr;
                if (t >= a && t < b) env = std::min(std::min((t - a) / ramp, (b - t) / ramp), 1.0);
            }
            music[i] = 0.06 * env * v;
        }
    }
    std::vector<double> x(N);
    for (size_t i = 0; i < N; ++i) x[i] = noise[i] + music[i];
    // At the clip of Deep top-band cleaning, twice the background: at the
    // default four times the clip already leaves this band nearly alone
    // (0.117 of it taken without the back-off), so the back-off has little
    // to give back there.
    Params p = Params::defaults();
    p.deepTop = true;
    const std::vector<double> yOn = runChannel(x, p, sr);
    const std::vector<double> yOff = runChannel(x, p, sr, [](Config & c) { c.fineMask = 0; });
    const auto share = [&](const std::vector<double> & y) {
        double num = 0.0, den = 0.0;
        for (size_t i = 0; i < N; ++i) { num += (x[i] - y[i]) * music[i]; den += music[i] * music[i]; }
        return num / den;
    };
    const auto takenQuiet = [&](const std::vector<double> & y) {
        double e = 0.0;
        for (size_t i = (size_t)(5.3 * sr); i < (size_t)(6.2 * sr); ++i) e += (x[i] - y[i]) * (x[i] - y[i]);
        return e;
    };
    const double mOn = share(yOn), mOff = share(yOff);
    const double qOn = takenQuiet(yOn), qOff = takenQuiet(yOff);
    printf("  share of the loud band taken: %.3f with the back-off, %.3f without\n", mOn, mOff);
    printf("  taken in the quiet between: %.2f dB re without\n", 10.0 * log10(qOn / (qOff + 1e-300) + 1e-300));
    if (!(mOff > 0.01)) { printf("  FAIL  the stages took nothing of the band without the back-off\n"); ++g_failures; }
    if (!(mOn < 0.7 * mOff)) { printf("  FAIL  the back-off leaves the band's peaks clipped\n"); ++g_failures; }
    if (!(qOn > 0.9 * qOff && qOn < 1.1 * qOff)) { printf("  FAIL  the back-off changes the quiet passages\n"); ++g_failures; }
}

//! The click share: the same random clicks, dense enough to open the body key,
//! alone and under steady tones in 6-10 kHz that outweigh them there. The body
//! key opens on both; the share leaves it as it is on the first, to the bit,
//! and holds it shut on the second, to the bit what a shut key gives.
void testClickShare() {
    printf("the click share of the body key\n");
    const double sr = 44100.0;
    const size_t N = (size_t)(8.0 * sr);
    std::vector<double> clicks(N), loud(N);
    Rng rng(1957u);
    for (size_t i = 0; i < N; ++i) clicks[i] = 0.002 * rng.centred();
    for (size_t i = 500; i + 2 < N; i += 200 + (rng.next() % 400)) {
        const double a = (rng.next() & 1u) ? 0.1 : -0.1;
        clicks[i] += a; clicks[i + 1] -= 0.6 * a;
    }
    for (size_t i = 0; i < N; ++i) {
        const double w = 6.283185307 * (double)i / sr;
        loud[i] = clicks[i] + 0.05 * (sin(w * 7000.0) + sin(w * 8300.0));
    }
    Params p = Params::defaults();
    const auto off = [](Config & c) { c.bodyShare = 0; };
    const auto shut = [](Config & c) { c.bodyRate0 = 1e9; c.bodyRate1 = 2e9; };
    for (int w = 0; w < 2; ++w) {
        const std::vector<double> & x = w ? loud : clicks;
        Config cfg;
        cfg.compute(p, sr);
        Channel ch;
        ch.configure(cfg);
        ch.push(&x[0], N, 1);
        const std::vector<double> on = runChannel(x, p, sr);
        const std::vector<double> without = runChannel(x, p, sr, off), closed = runChannel(x, p, sr, shut);
        printf("  %-22s share %.1f dB, %s\n", w ? "under loud tones" : "clicks alone", ch.clickShare(),
               on == without ? "key as it was" : on == closed ? "key shut" : "in between");
        if (without == closed) { printf("  FAIL  the body key never opened\n"); ++g_failures; }
        if (on != (w ? closed : without)) {
            printf("  FAIL  the share should %s\n", w ? "hold the key shut" : "leave the key as it is"); ++g_failures;
        }
    }
}

//! The surface key: notes over a floor of small random clicks, over plain
//! noise of the same level, and over the clicks 15 dB down. It opens on the
//! first alone, from surfaceMin on, and where it is shut the output is the
//! output without it to the bit. The other keys are held shut throughout.
void testSurfaceKey() {
    printf("the surface key\n");
    const double sr = 44100.0;
    const size_t N = (size_t)(12.0 * sr);
    std::vector<double> notes(N), clicks(N, 0.0), noise(N);
    Rng rng(1933u);
    double ec = 0.0, en = 0.0;
    for (size_t i = 0; i < N; ++i) {
        const double t = (double)i / sr, u = fmod(t, 0.5);      // a note each half second
        notes[i] = 0.2 * exp(-9.0 * u) * fmin(u / 0.004, 1.0)
                 * (sin(6.283185307 * 440.0 * t) + 0.5 * sin(6.283185307 * 2200.0 * t));
        double g = 0.0;
        for (int k = 0; k < 6; ++k) g += rng.centred();
        noise[i] = g;
        if (rng.uniform() < 500.0 / sr) {
            const double a = rng.centred();
            clicks[i] = a * a * a;
        }
        ec += clicks[i] * clicks[i];
        en += noise[i] * noise[i];
    }
    const double level = 0.012;
    const double gc = level / sqrt(ec / (double)N), gn = level / sqrt(en / (double)N);
    const auto held = [](Config & c) {
        c.bodyRate0 = 1e9; c.bodyRate1 = 2e9;
        c.carpetRate0 = 1e9; c.carpetRate1 = 2e9;
        c.fanoRate0 = 1e9; c.fanoRate1 = 2e9;
    };
    const auto heldAndOff = [](Config & c) {
        c.bodyRate0 = 1e9; c.bodyRate1 = 2e9;
        c.carpetRate0 = 1e9; c.carpetRate1 = 2e9;
        c.fanoRate0 = 1e9; c.fanoRate1 = 2e9;
        c.surface = 0;
    };
    static const char * const kWhat[3] = { "clicks", "noise", "clicks, 15 dB down" };
    for (int w = 0; w < 3; ++w) {
        std::vector<double> x(N);
        for (size_t i = 0; i < N; ++i)
            x[i] = notes[i] + (w == 1 ? gn * noise[i] : gc * (w == 2 ? 0.178 : 1.0) * clicks[i]);
        Params p = Params::defaults();
        Config cfg;
        held(cfg);
        cfg.compute(p, sr);
        Channel ch;
        ch.configure(cfg);
        ch.push(&x[0], N, 1);
        const double key = ch.surfaceKey();
        const std::vector<double> on = runChannel(x, p, sr, held);
        const std::vector<double> off = runChannel(x, p, sr, heldAndOff);
        size_t first = N;
        double left = 0.0, leftOff = 0.0;       // of the floor, from 6 s
        for (size_t i = 0; i < N; ++i) {
            if (on[i] != off[i] && first == N) first = i;
            if (i > (size_t)(6.0 * sr)) {
                left += (on[i] - notes[i]) * (on[i] - notes[i]);
                leftOff += (off[i] - notes[i]) * (off[i] - notes[i]);
            }
        }
        printf("  notes over %-19s key %.2f, first change %.2f s, floor left %.2f dB re without\n",
               kWhat[w], key, (double)first / sr, 10.0 * log10(left / leftOff));
        if (w == 0) {
            if (!(key > 0.99)) { printf("  FAIL  the key stays shut on a spiky floor\n"); ++g_failures; }
            if (!(first > (size_t)(4.5 * sr) && first < (size_t)(6.0 * sr))) {
                printf("  FAIL  it did not open at surfaceMin\n"); ++g_failures;
            }
            if (!(left < 0.8 * leftOff)) { printf("  FAIL  the stages under it leave the floor as it was\n"); ++g_failures; }
        } else if (key != 0.0 || first != N) {
            printf("  FAIL  the key opened, or changed the output while shut\n"); ++g_failures;
        }
    }
}

//! The loud pop: a spiky floor with only the surface key open, notes, and 3 ms
//! pulses at twice the music's level and at a third of it. The loud ones go,
//! the others stay, and without the rule the loud ones stay too.
void testPopLoud() {
    printf("low pop stage, loud pops under the surface key\n");
    const double sr = 44100.0;
    const size_t N = (size_t)(14.0 * sr);
    std::vector<double> music(N), pulse(N, 0.0);
    Rng rng(1951u);
    for (size_t i = 0; i < N; ++i) {
        const double t = (double)i / sr, u = fmod(t, 0.5);
        music[i] = 0.2 * exp(-9.0 * u) * fmin(u / 0.004, 1.0)
                 * (sin(6.283185307 * 440.0 * t) + 0.5 * sin(6.283185307 * 2200.0 * t));
        if (rng.uniform() < 500.0 / sr) { const double a = rng.centred(); music[i] += 0.6 * a * a * a; }
    }
    const int len = (int)(0.003 * sr);
    for (size_t p = (size_t)(8.12 * sr); p + (size_t)len < N - (size_t)(0.5 * sr); p += (size_t)(0.5 * sr))
        for (int j = 0; j < len; ++j)
            pulse[p + (size_t)j] = 0.5 * (1.0 - cos(6.283185307 * ((double)j + 0.5) / (double)len));
    static double loudT;                        // for a lambda that captures nothing
    static bool shut;
    static double tail;
    const double byDefault = Config().popLoudT;
    tail = Config().popTail;
    const auto share = [&](double a, bool rule) {
        std::vector<double> x(N);
        for (size_t i = 0; i < N; ++i) x[i] = music[i] + a * pulse[i];
        const auto run = [&](int pop) {
            shut = !pop;
            loudT = shut ? 1e12 : rule ? byDefault : 0.0;
            return runChannel(x, Params::defaults(), sr, [](Config & c) {
                c.bodyRate0 = 1e9; c.bodyRate1 = 2e9;
                c.carpetRate0 = 1e9; c.carpetRate1 = 2e9;
                c.fanoRate0 = 1e9; c.fanoRate1 = 2e9;
                if (shut) c.popT = c.popClickT = 1e12;
                c.popLoudT = loudT;
                c.popTail = tail;
            });
        };
        // What the stage itself took: with it against with nothing passing.
        const std::vector<double> y = run(1), z = run(0);
        double num = 0.0, den = 0.0;
        for (size_t i = 0; i < N; ++i) { num += (z[i] - y[i]) * a * pulse[i]; den += a * a * pulse[i] * pulse[i]; }
        return num / den;
    };
    const double loud = share(0.35, true), soft = share(0.03, true), off = share(0.35, false);
    printf("  share of the pulses taken: loud %.2f (%.2f without the rule), soft %.2f\n", loud, off, soft);
    if (!(loud > 0.7)) { printf("  FAIL  loud pops are left\n"); ++g_failures; }
    if (off != 0.0 || soft != 0.0) { printf("  FAIL  it takes pulses it should not\n"); ++g_failures; }

    // The slow swing after the pulse, a quarter of its height and 15 ms long.
    // Taken with it; and none of the pop comes back as a note.
    std::vector<double> x(N), swing(N, 0.0);
    for (size_t p = (size_t)(8.12 * sr); p + (size_t)len < N - (size_t)(0.5 * sr); p += (size_t)(0.5 * sr))
        for (int j = 0; j < (int)(0.040 * sr); ++j) {
            const double ms = 1000.0 * (double)j / sr;
            swing[p + (size_t)len + (size_t)j] = -0.35 * 0.25 * (ms / 5.0) * exp(1.0 - ms / 5.0);
        }
    double r1 = 0.0, r2 = 0.0;                  // rumble: noise below ~300 Hz, as records have
    for (size_t i = 0; i < N; ++i) {
        r1 += 0.042 * (rng.centred() - r1);
        r2 += 0.042 * (r1 - r2);
        x[i] = music[i] + 0.35 * pulse[i] + swing[i] + 0.15 * r2;
    }
    const auto run = [&](double pops, double tails) {
        shut = pops > 1e11;
        loudT = pops;
        tail = tails;
        return runChannel(x, Params::defaults(), sr, [](Config & c) {
            c.bodyRate0 = 1e9; c.bodyRate1 = 2e9;
            c.carpetRate0 = 1e9; c.carpetRate1 = 2e9;
            c.fanoRate0 = 1e9; c.fanoRate1 = 2e9;
            if (shut) c.popT = c.popClickT = 1e12;
            c.popLoudT = loudT;
            c.popTail = tail;
        });
    };
    const std::vector<double> none = run(1e12, 0.0), front = run(byDefault, 0.0), all = run(byDefault, Config().popTail);
    double eF = 0.0, eA = 0.0, early = 0.0;
    for (size_t i = 0; i < N; ++i) {
        const double pop = 0.35 * pulse[i] + swing[i];
        eF += (none[i] - front[i] - pop) * (none[i] - front[i] - pop);
        eA += (none[i] - all[i] - pop) * (none[i] - all[i] - pop);
        // From 60 to 6 ms before a pulse nothing may change.
        const double at = fmod((double)i / sr - 0.12 + 0.5, 0.5);
        if (at > 0.440 && at < 0.494) early = fmax(early, fabs(none[i] - all[i]));
    }
    printf("  what is left of a pop with a slow swing: %.1f dB re the front alone; ahead of it %.1e\n",
           10.0 * log10(eA / eF), early);
    if (!(eA < 0.4 * eF)) { printf("  FAIL  the swing is left\n"); ++g_failures; }
    if (!(early < 1e-3)) { printf("  FAIL  the pop comes back as a note\n"); ++g_failures; }
}

} // anonymous namespace

int main() {
    testLevinson();
    testBandedSolve();
    testStreaming();
    testOrderSweep();
    testKernels();
    testDelta();
    testEdges();
    testRetune();
    testDecrackleOff();
    testDeepTop();
    testLowKeep();
    testNoteKeep();
    testHissCut();
    testPopBusy();
    testFloorCap();
    testFineMask();
    testClickShare();
    testSurfaceKey();
    testPopLoud();

    if (g_failures == 0) { printf("\nOK\n"); return 0; }
    printf("\n%d failure(s)\n", g_failures);
    return 1;
}
