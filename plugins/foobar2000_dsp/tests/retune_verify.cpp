/* ========================================
 *  retune_verify - the varispeed resampler against what it claims
 *
 *  1. The percent / cents arithmetic.
 *  2. 0 % is the input, bit for bit, and as many frames of it.
 *  3. Any other setting makes N / ratio frames out of N.
 *  4. Chunking does not change the output: one call or a thousand ragged
 *     ones, the same samples.
 *  5. A tone comes out at ratio times its frequency, clean: least-squares
 *     fit to the ideal sine, residual at least 70 dB down.
 *  6. Speeding up does not alias: a tone that would land above Nyquist is
 *     filtered out rather than folded back.
 *  7. Moving the control glides: no step in the waveform, and the ratio
 *     lands exactly on the target.
 *  8. Stereo, mono and the generic path agree channel for channel.
 *  9. Throughput, printed.
 *
 *  No SDK.
 * ======================================== */

#include "retune_core.h"

#include <chrono>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <vector>

using retune::Resampler;

namespace {

int g_failures = 0;

void check(bool ok, const char * what) {
    printf("  %s  %s\n", ok ? "ok  " : "FAIL", what);
    if (!ok) ++g_failures;
}

const double kPi = 3.14159265358979323846;

std::vector<float> sine(size_t frames, unsigned ch, double freq, double rate, double amp = 0.5) {
    std::vector<float> v(frames * ch);
    for (size_t i = 0; i < frames; ++i) {
        const float s = (float)(amp * sin(2.0 * kPi * freq * (double)i / rate));
        for (unsigned c = 0; c < ch; ++c) v[i * ch + c] = s;
    }
    return v;
}

std::vector<float> noise(size_t frames, unsigned ch, unsigned seed) {
    std::vector<float> v(frames * ch);
    unsigned s = seed;
    for (size_t i = 0; i < v.size(); ++i) {
        s = s * 1664525u + 1013904223u;
        v[i] = (float)((double)(s >> 8) / 16777216.0 - 0.5);
    }
    return v;
}

//! Everything through in chunks of `chunk` frames (0: ragged sizes), drained.
std::vector<float> run(const std::vector<float> & in, unsigned ch, double rate, double ratio,
                       size_t chunk) {
    Resampler r;
    r.configure(ch, rate, ratio);
    std::vector<float> out;
    const size_t frames = in.size() / ch;
    size_t pos = 0;
    unsigned s = 12345;
    while (pos < frames) {
        size_t n = chunk;
        if (n == 0) { s = s * 1103515245u + 12345u; n = 1 + (s >> 16) % 1500; }
        if (n > frames - pos) n = frames - pos;
        r.process(&in[pos * ch], n, out);
        pos += n;
    }
    r.drain(out);
    return out;
}

//! Residual of the best-fitting sine at `freq`, against its amplitude, in dB,
//! over frames [from, to) of channel 0.
double fitResidualDb(const std::vector<float> & x, unsigned ch, double freq, double rate,
                     size_t from, size_t to, double * ampOut = NULL) {
    double ss = 0, sc = 0, cc = 0, xs = 0, xc = 0;
    for (size_t i = from; i < to; ++i) {
        const double ph = 2.0 * kPi * freq * (double)i / rate;
        const double s = sin(ph), c = cos(ph), v = x[i * ch];
        ss += s * s; sc += s * c; cc += c * c; xs += v * s; xc += v * c;
    }
    const double det = ss * cc - sc * sc;
    const double a = (xs * cc - xc * sc) / det;
    const double b = (xc * ss - xs * sc) / det;
    double res = 0;
    for (size_t i = from; i < to; ++i) {
        const double ph = 2.0 * kPi * freq * (double)i / rate;
        const double e = x[i * ch] - (a * sin(ph) + b * cos(ph));
        res += e * e;
    }
    const double amp = sqrt(a * a + b * b);
    if (ampOut) *ampOut = amp;
    const double rms = sqrt(res / (double)(to - from));
    return 20.0 * log10(rms / (amp / sqrt(2.0)) + 1e-30);
}

double rmsDb(const std::vector<float> & x, unsigned ch, size_t from, size_t to) {
    double e = 0;
    for (size_t i = from; i < to; ++i) e += (double)x[i * ch] * x[i * ch];
    return 10.0 * log10(e / (double)(to - from) + 1e-30);
}

} // anonymous namespace

int main() {
    printf("retune_verify\n");

    // 1 ------------------------------------------------------------------
    printf("percent and cents\n");
    check(retune::centsOfPercent(0.0) == 0.0, "0 % is 0 cents");
    check(fabs(retune::centsOfPercent(5.946309436) - 100.0) < 1e-6, "+5.946 % is a semitone");
    check(fabs(retune::centsOfPercent(-20.0) + 386.3137) < 1e-3, "-20 % is -386.31 cents");
    check(fabs(retune::percentOfCents(retune::centsOfPercent(3.7)) - 3.7) < 1e-9,
          "cents back to percent");
    {
        retune::Params p; p.percent = 99.0f; p.sanitize();
        retune::Params q; q.percent = (float)nan(""); q.sanitize();
        check(p.percent == (float)retune::kMaxPercent && q.percent == 0.0f,
              "sanitize clamps and drops NaN");
    }

    {
        double v = 0;
        bool ok = true;
        struct P { const char * text; bool cents; double want; bool valid; };
        const P cases[] = {
            { "2.5", false, 2.5, true },        { "+2,5 %", false, 2.5, true },
            { "-3", false, -3.0, true },         { "100", true, 5.946309436, true },
            { "100c", false, 5.946309436, true },{ "-100 cents", false, -5.612568732, true },
            { "2.6%", true, 2.6, true },         { "\xE2\x88\x92" "1.5", false, -1.5, true },
            { "50\xC2\xA2", false, 2.930223664, true }, { ".5", false, 0.5, true },
            { "", false, 0, false },             { "abc", false, 0, false },
            { "1.2.3", false, 0, false },        { "inf", false, 0, false },
            { "%", false, 0, false },            { "1e3", false, 0, false },
        };
        for (const P & k : cases) {
            const bool got = retune::parseValue(k.text, k.cents, v);
            if (got != k.valid || (got && fabs(v - k.want) > 1e-6)) {
                printf("        \"%s\": %s %.9f\n", k.text, got ? "parsed" : "refused", v);
                ok = false;
            }
        }
        check(ok, "typed values: numbers, suffixes, comma, minus and cent signs; junk refused");
    }

    // 2 ------------------------------------------------------------------
    printf("unity\n");
    {
        const std::vector<float> in = noise(20000, 2, 7);
        const std::vector<float> a = run(in, 2, 44100, 1.0, 0);
        check(a == in, "0 %: the input, bit for bit, every frame of it");
        {
            // The double instantiation, which is what 64-bit foobar2000 2.x runs.
            std::vector<double> dIn(in.begin(), in.end());
            for (size_t i = 0; i < dIn.size(); ++i) dIn[i] += 1e-12 * (double)(i % 7);
            retune::ResamplerD rd;
            rd.configure(2, 44100, 1.0);
            std::vector<double> dOut;
            rd.process(dIn.data(), 7000, dOut);
            rd.process(&dIn[14000], dIn.size() / 2 - 7000, dOut);
            rd.drain(dOut);
            check(dOut == dIn, "and in double, which 64-bit foobar2000 uses");
        }
        Resampler r;
        r.configure(2, 44100, 1.0);
        std::vector<float> out;
        r.process(in.data(), 4096, out);
        check(r.latencyFrames() <= Resampler::maxHalfWidth() + 1,
              "look-ahead no more than the kernel's half width");
        printf("        latency %.0f frames, %.2f ms at 44.1 kHz\n",
               r.latencyFrames(), r.latencyFrames() / 44.1);
    }

    // 3 ------------------------------------------------------------------
    printf("length\n");
    {
        const size_t N = 44100;
        const double ratios[] = { 0.8, 0.9123, 0.99, 1.003, 1.05, 1.2 };
        bool ok = true;
        for (double r : ratios) {
            const std::vector<float> o = run(noise(N, 2, 3), 2, 44100, r, 0);
            const double want = ceil((double)N / r);
            if (fabs((double)(o.size() / 2) - want) > 1.0) {
                printf("        ratio %.4f: %zu frames, expected %.0f\n", r, o.size() / 2, want);
                ok = false;
            }
        }
        check(ok, "N frames in, N / ratio out, at six ratios across the range");
    }

    // 4 ------------------------------------------------------------------
    printf("chunking\n");
    {
        const std::vector<float> in = noise(30000, 2, 11);
        const std::vector<float> a = run(in, 2, 48000, 1.0731, 30000);
        const std::vector<float> b = run(in, 2, 48000, 1.0731, 0);
        const std::vector<float> c = run(in, 2, 48000, 1.0731, 1);
        check(a == b && a == c, "+7.31 %: one call, ragged chunks and single frames agree exactly");
        const std::vector<float> d = run(in, 2, 48000, 0.871, 30000);
        const std::vector<float> e = run(in, 2, 48000, 0.871, 0);
        check(d == e, "-12.9 %: the same");
    }

    // 5 ------------------------------------------------------------------
    printf("tones\n");
    {
        struct Case { double f, ratio, rate; };
        const Case cases[] = {
            { 1000.0, 1.10,  44100 }, { 440.0, 0.80,  44100 }, { 6000.0, 1.0293, 44100 },
            { 15000.0, 0.85, 44100 }, { 12000.0, 1.2, 48000 }, { 3000.0, 1.0, 44100 },
        };
        for (const Case & k : cases) {
            const std::vector<float> in = sine(48000, 2, k.f, k.rate);
            // Off a whole-sample grid even at unity, so the filter is exercised.
            Resampler r;
            r.configure(2, k.rate, k.ratio);
            std::vector<float> out;
            r.process(in.data(), in.size() / 2, out);
            const size_t n = out.size() / 2;
            double amp = 0;
            const double res = fitResidualDb(out, 2, k.f * k.ratio, k.rate, 2000, n - 2000, &amp);
            char what[160];
            snprintf(what, sizeof(what),
                     "%5.0f Hz at x%.4f -> %7.1f Hz: residual %.1f dB, gain %+.3f dB",
                     k.f, k.ratio, k.f * k.ratio, res, 20 * log10(amp / 0.5));
            check(res < -70.0 && fabs(20 * log10(amp / 0.5)) < 0.1, what);
        }
    }

    // 6 ------------------------------------------------------------------
    printf("aliasing\n");
    {
        const double fs[] = { 21000.0, 20500.0 };
        for (double f : fs) {
            const std::vector<float> in = sine(48000, 1, f, 44100);
            const std::vector<float> out = run(in, 1, 44100, 1.2, 0);
            const double level = rmsDb(out, 1, 2000, out.size() - 2000) - rmsDb(in, 1, 2000, 46000);
            char what[160];
            snprintf(what, sizeof(what), "%.1f kHz at +20 %% would land at %.1f kHz: %.1f dB",
                     f / 1000, f * 1.2 / 1000, level);
            check(level < -55.0, what);
        }
    }

    // 7 ------------------------------------------------------------------
    printf("glide\n");
    {
        const double rate = 44100, f = 440;
        const std::vector<float> in = sine(88200, 1, f, rate);
        Resampler r;
        r.configure(1, rate, 1.0);
        std::vector<float> out;
        r.process(in.data(), 22050, out);
        r.setRatio(1.2);
        r.process(&in[22050], 22050, out);
        r.setRatio(0.8);
        r.process(&in[44100], 44100, out);
        double maxStep = 0;
        for (size_t i = 1; i < out.size(); ++i) {
            const double d = fabs((double)out[i] - out[i - 1]);
            if (d > maxStep) maxStep = d;
        }
        // The steepest a 0.5 sine at 440 x 1.2 can move in one sample.
        const double bound = 0.5 * 2 * kPi * f * 1.2 / rate * 1.02;
        check(maxStep <= bound, "no step anywhere in the waveform across two moves");
        check(!r.gliding() && r.ratio() == 0.8, "and the ratio settles on the target exactly");

        r.setRatio(1.0);
        std::vector<float> settle;
        const std::vector<float> more = sine(44100, 1, f, rate);
        r.process(more.data(), more.size(), settle);
        r.reset();
        const std::vector<float> n = noise(10000, 1, 5);
        std::vector<float> after;
        r.process(n.data(), n.size(), after);
        r.drain(after);
        check(after == n, "back at 0 % after a seek, the input again, bit for bit");
    }

    // 8 ------------------------------------------------------------------
    printf("channels\n");
    {
        const size_t N = 12000;
        const unsigned chs[] = { 2, 3, 6 };
        for (unsigned ch : chs) {
            const std::vector<float> in = noise(N, ch, 99 + ch);
            const std::vector<float> all = run(in, ch, 44100, 1.037, 0);
            bool ok = true;
            for (unsigned c = 0; c < ch && ok; ++c) {
                std::vector<float> mono(N);
                for (size_t i = 0; i < N; ++i) mono[i] = in[i * ch + c];
                const std::vector<float> one = run(mono, 1, 44100, 1.037, 0);
                if (one.size() * ch != all.size()) { ok = false; break; }
                for (size_t i = 0; i < one.size(); ++i) {
                    if (one[i] != all[i * ch + c]) { ok = false; break; }
                }
            }
            char what[64];
            snprintf(what, sizeof(what), "%u channels match mono, channel for channel", ch);
            check(ok, what);
        }
    }

    // 9 ------------------------------------------------------------------
    printf("throughput\n");
    {
        const size_t N = 44100 * 60;
        const std::vector<float> in = noise(N, 2, 1);
        Resampler r;
        r.configure(2, 44100, 1.031);
        std::vector<float> out;
        out.reserve(in.size() * 2);
        const auto t0 = std::chrono::steady_clock::now();
        for (size_t pos = 0; pos < N; pos += 4096) {
            r.process(&in[pos * 2], (N - pos < 4096) ? N - pos : 4096, out);
        }
        const double sec = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
        printf("        60 s of 44.1 kHz stereo at +3.1 %% in %.3f s: %.0fx real time\n",
               sec, 60.0 / sec);
    }

    printf(g_failures ? "\n%d FAILED\n" : "\nall passed\n", g_failures);
    return g_failures ? 1 : 0;
}
