/* ========================================
 *  deverb_verify - the deverb core against sound with a known reverb on it.
 *  No SDK.
 * ======================================== */

#include "deverb_core.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>

#include <algorithm>
#include <limits>
#include <memory>
#include <new>
#include <vector>

static size_t g_allocs = 0;
void * operator new(size_t n) { ++g_allocs; if (void * p = malloc(n ? n : 1)) return p; throw std::bad_alloc(); }
void operator delete(void * p) noexcept { free(p); }
void operator delete(void * p, size_t) noexcept { free(p); }

namespace {

using namespace deverb;
typedef std::vector<double> Sig;
int g_failed = 0;

void check(bool ok, const char * what, double v = 0.0) {
    printf("  %s %s (%.4g)\n", ok ? "ok  " : "FAIL", what, v);
    if (!ok) ++g_failed;
}

struct Rng {
    uint32_t s = 12345;
    double operator()() { s = s * 1664525u + 1013904223u; return s / 2147483648.0 - 1.0; }
};

const unsigned kRate = 44100;

//! Short notes of a few partials each with stops between phrases, over a little noise.
Sig tune(int seconds) {
    Rng r;
    const size_t n = (size_t)seconds * kRate;
    Sig x(n, 0.0);
    for (size_t t = 0; t < n; t += (size_t)(kRate * 0.22)) {
        if ((t / kRate) % 4 == 3) continue;            // a second of rest in four
        for (int voice = 0; voice < 3; ++voice) {
            const double f0 = 110.0 * pow(2.0, floor((r() + 1.0) * 18.0) / 12.0);
            for (int h = 1; h <= 12 && h * f0 < 8000; ++h) {
                const double a = 0.08 / h, ph = r() * 3.14, w = 6.283185307 * f0 * h / kRate;
                for (size_t i = 0; i < 20000 && t + i < n; ++i)
                    x[t + i] += a * sin(w * i + ph) * exp(-(double)i / (0.07 * kRate)) * (i < 200 ? i / 200.0 : 1.0);
            }
        }
    }
    for (double & v : x) v += 1e-5 * r();
    return x;
}

//! Adds a dense tail: noise of `db` total energy falling 60 dB in t60, by a
//! feedback network, which is quick and has no repeats worth the name.
Sig addTail(const Sig & x, double db, double t60) {
    static const int len[8] = { 1499, 1933, 2347, 2801, 3203, 3767, 4211, 4799 };
    std::vector<Sig> line(8);
    double g[8];
    size_t pos[8] = {};
    for (int i = 0; i < 8; ++i) { line[i].assign(len[i], 0.0); g[i] = pow(10.0, -3.0 * len[i] / (t60 * kRate)); }
    Sig wet(x.size());
    double ex = 0.0, ew = 0.0;
    for (size_t t = 0; t < x.size(); ++t) {
        double o[8], sum = 0.0;
        for (int i = 0; i < 8; ++i) { o[i] = line[i][pos[i]] * g[i]; sum += o[i]; }
        double w = 0.0;
        for (int i = 0; i < 8; ++i) {
            line[i][pos[i]] = x[t] + o[i] - 0.25 * sum;     // Householder: lossless
            if (++pos[i] == line[i].size()) pos[i] = 0;
            w += (i & 1) ? o[i] : -o[i];
        }
        wet[t] = w;
        ex += x[t] * x[t]; ew += w * w;
    }
    const double k = sqrt(ex / ew * pow(10.0, db / 10.0));
    for (size_t t = 0; t < x.size(); ++t) wet[t] = x[t] + k * wet[t];
    return wet;
}

Sig addEcho(const Sig & x, int lag, double g) {
    Sig y(x);
    for (size_t t = lag; t < y.size(); ++t) y[t] += g * y[t - lag];
    return y;
}

//! How far a bin's gain jumps from one hop to the next, dB, where it is turned down.
//! Bins that jump on their own are what makes a denoiser heard.
double flickerDb(const Sig & x, const Sig & y) {
    const int n = 2048, hop = 512;
    deverb::Fft fft;
    fft.configure(n);
    std::vector<float> re(n), im(n);
    std::vector<double> last(n / 2, 1.0);
    double sum = 0.0, count = 0.0;
    for (size_t t = kRate; t + n <= x.size(); t += hop) {
        for (int i = 0; i < n; ++i) {
            const double w = 0.5 - 0.5 * cos(6.283185307179586 * i / n);
            re[i] = (float)(x[t + i] * w); im[i] = (float)(y[t + i] * w);
        }
        fft.run(&re[0], &im[0]);
        for (int k = 14; k < 280; ++k) {
            const int j = n - k;
            const double xr = re[k] + re[j], xi = im[k] - im[j], yr = im[k] + im[j], yi = re[j] - re[k];
            const double g = 10.0 * log10((yr * yr + yi * yi + 1e-20) / (xr * xr + xi * xi + 1e-20));
            if (g < -3.0 && last[k] <= 0.5) { sum += fabs(g - last[k]); count += 1.0; }
            last[k] = g;
        }
    }
    return count > 0.0 ? sum / count : 0.0;
}

std::unique_ptr<Profile> measure(const Sig & x) {
    std::unique_ptr<Profile> p(new Profile());
    Analyzer a;
    a.configure(kRate);
    for (size_t i = 0; i < x.size(); i += 1024) a.push(&x[i], std::min<size_t>(1024, x.size() - i), 1);
    a.finish(*p);
    return p;
}

//! Mono, aligned with the input; `chunk` frames at a time.
Sig run(const Sig & x, const Profile & prof, const Params & p, size_t chunk, size_t * allocs = NULL) {
    Engine e;
    e.configure(kRate, 1, p);
    e.setProfile(prof, false);
    Sig y(x.size() + 8 * 2048, 0.0);
    const Sig zero(chunk, 0.0);
    size_t in = 0, out = 0;
    const size_t want = x.size() + e.latency(), before = g_allocs;
    while (out < want) {
        const double * src = in < x.size() ? &x[in] : &zero[0];
        size_t left = in < x.size() ? std::min(chunk, x.size() - in) : chunk;
        in += in < x.size() ? left : 0;
        while (left > 0) {
            bool ready = false;
            const size_t n = e.push(src, left, &ready);
            src += n; left -= n;
            if (ready && out + e.hop() <= y.size()) { for (int i = 0; i < e.hop(); ++i) y[out + i] = e.out()[i]; out += e.hop(); }
        }
    }
    if (allocs) *allocs = g_allocs - before;
    y.erase(y.begin(), y.begin() + e.latency());
    y.resize(x.size());
    return y;
}

double energyDb(const Sig & a, const Sig * minus = NULL, size_t from = 0) {
    double e = 1e-30;
    for (size_t i = from; i < a.size(); ++i) { const double v = a[i] - (minus ? (*minus)[i] : 0.0); e += v * v; }
    return 10.0 * log10(e);
}

//! Level in the last half of every rest, dB.
double restsDb(const Sig & x) {
    double e = 1e-30;
    for (size_t t = 8 * kRate; t + kRate <= x.size(); ++t)
        if ((t / kRate) % 4 == 3 && t % kRate > kRate / 2) e += x[t] * x[t];
    return 10.0 * log10(e);
}

void testFft() {
    printf("transform\n");
    const int n = 64;
    Fft f; f.configure(n);
    Rng r;
    std::vector<float> re(n), im(n), a, b;
    for (int i = 0; i < n; ++i) { re[i] = (float)r(); im[i] = (float)r(); }
    a = re; b = im;
    f.run(&a[0], &b[0]);
    double err = 0.0;
    for (int k = 0; k < n; ++k) {
        double x = 0, y = 0;
        for (int i = 0; i < n; ++i) { const double w = -6.283185307179586 * k * i / n; x += re[i] * cos(w) - im[i] * sin(w); y += re[i] * sin(w) + im[i] * cos(w); }
        err = std::max(err, std::max(fabs(x - a[k]), fabs(y - b[k])));
    }
    check(err < 1e-5, "matches the sum", err);
    f.run(&b[0], &a[0]);
    err = 0.0;
    for (int i = 0; i < n; ++i) err = std::max(err, (double)fabsf(a[i] / n - re[i]));
    check(err < 1e-6, "and comes back", err);
}

} // anonymous namespace

int main() {
    scoped_flush_denormals ftz;
    testFft();
    const Sig dry = tune(60);
    const Params def;
    float g[kBands];

    printf("dry\n");
    {
        const auto p = measure(dry);
        check(p->echoLag == 0, "no echo found", p->echoScore);
        check(!p->gate(false, g), "no strong tail found", p->tailDb());
        const Sig y = run(dry, *p, def, 1000);
        check(y == dry, "passes through to the bit");
    }
    printf("tail of 3 s, 10 dB down\n");
    {
        const Sig wet = addTail(dry, -10.0, 3.0);
        const auto p = measure(wet);
        check(p->gate(false, g), "found", p->tailDb());
        size_t allocs = 1;
        const Sig y = run(wet, *p, def, 1000, &allocs);
        check(allocs == 0, "no allocation while running", (double)allocs);
        const double cut = restsDb(wet) - restsDb(y);
        check(cut > 3.0, "rests are quieter by, dB", cut);
        const double better = energyDb(wet, &dry) - energyDb(y, &dry);
        check(better > 0.4, "and the whole is closer to the dry sound by, dB", better);
        const double flicker = flickerDb(wet, y);
        check(flicker > 0.0 && flicker < 1.2, "its gains move together, dB from hop to hop", flicker);
        check(y == run(wet, *p, def, 77), "the same in chunks of 77");
        Params d = def; d.delta = true;
        Sig sum = run(wet, *p, d, 1000);
        for (size_t i = 0; i < sum.size(); ++i) sum[i] += y[i];
        const double e = energyDb(sum, &wet) - energyDb(wet);
        check(e < -250.0, "delta and output add up to the input, dB", e);
        Params off = def; off.strength = 0.0f;
        check(run(wet, *p, off, 1000) == wet, "strength 0 leaves it alone");
    }
    printf("echo at 120 ms, 15 dB down\n");
    {
        const int lag = 5292;
        const Sig wet = addEcho(dry, lag, 0.178);
        const auto p = measure(wet);
        check(abs(p->echoLag - lag) < 44, "found, samples off", p->echoLag - lag);
        const Sig y = run(wet, *p, def, 1000);
        const double cut = energyDb(wet, &dry, kRate) - energyDb(y, &dry, kRate);
        check(cut > 12.0, "cancelled by, dB", cut);
        Params off = def; off.echo = false;
        check(run(wet, *p, off, 1000) == wet, "switched off, it stays");
        // As behind a DSP that plays it 3 % slower: the lag is wrong, and the
        // canceller has to find that out rather than add an echo of its own.
        std::unique_ptr<Profile> q(new Profile(*p));
        q->echoLag = (int)(lag * 1.03);
        const Sig z = run(wet, *q, def, 1000);
        const double err = energyDb(z, &wet, 50 * kRate) - energyDb(wet, NULL, 50 * kRate);
        check(err < -35.0, "lets go of a wrong delay, dB left", err);

        // Samples that are not audio, in the opening and in the middle. Any of them
        // let into the running sums would be there to the end. What they stood in
        // for is missing, and that alone moves the measured share by 0.013.
        Sig bad(wet);
        bad[5 * kRate]  = std::numeric_limits<double>::quiet_NaN();
        bad[10 * kRate] = std::numeric_limits<double>::infinity();
        bad[20 * kRate] = -1e30;
        const auto b = measure(bad);
        check(b->echoLag == p->echoLag && fabsf(b->echoStart - p->echoStart) < 0.02f,
              "measured the same with bad samples in it", b->echoStart - p->echoStart);
        const Sig o = run(bad, *p, def, 1000);
        check(std::all_of(o.begin(), o.end(), [](double v) { return fabs(v) < 10.0; }), "which do not come out");
        const double left = energyDb(o, &y, 30 * kRate) - energyDb(y, NULL, 30 * kRate);
        check(left < -60.0, "and leave nothing behind, dB", left);
    }
    printf("echo that starts out weak\n");
    {
        // As on Tabaco, 1944: 0.07 of the music, then 0.17. Taking the average off
        // all the way through leaves the weak part with an echo upside down.
        const int lag = 5292;
        const size_t turn = 20 * (size_t)kRate;
        Sig wet(addEcho(dry, lag, 0.3));
        const Sig weak = addEcho(dry, lag, 0.12);
        std::copy(weak.begin(), weak.begin() + turn, wet.begin());
        const auto p = measure(wet);
        check(abs(p->echoLag - lag) < 44, "found, samples off", p->echoLag - lag);
        const Sig y = run(wet, *p, def, 1000);
        const auto cut = [&](size_t from, size_t to) {
            const Sig w(wet.begin(), wet.begin() + to), o(y.begin(), y.begin() + to), d(dry.begin(), dry.begin() + to);
            return energyDb(w, &d, from) - energyDb(o, &d, from);
        };
        const double c0 = cut(kRate, turn), c1 = cut(turn + 20 * (size_t)kRate, dry.size());
        check(c0 > 3.0, "the weak part is better for it, dB", c0);
        check(c1 > 8.0, "and the strong part too, dB", c1);
    }
    printf(g_failed ? "\n%d FAILED\n" : "\nall passed\n", g_failed);
    return g_failed ? 1 : 0;
}
