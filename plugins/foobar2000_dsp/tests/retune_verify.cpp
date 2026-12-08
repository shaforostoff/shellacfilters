/* ========================================
 *  retune_verify - the varispeed resampler against what it claims
 *
 *  1. The percent / cents arithmetic.
 *  2. 0 % is the input, bit for bit, and as many frames of it.
 *  3. Any other setting makes N / ratio frames out of N.
 *  4. Chunking does not change the output: one call or a thousand ragged
 *     ones, the same samples.
 *  5. A tone comes out at ratio times its frequency, clean: least-squares
 *     fit to the ideal sine, residual at least 100 dB down.
 *  6. Speeding up does not alias: a tone that would land above Nyquist is
 *     filtered out rather than folded back.
 *  7. Moving the control glides: no step in the waveform, and the ratio
 *     lands exactly on the target.
 *     The stop and start, and a flushed cancel: the seek it computes from
 *     foobar2000's reported position lands on the music being heard, at the
 *     speed being heard.
 *  8. Stereo, mono and the generic path agree channel for channel.
 *  9. Throughput, printed.
 *
 *  No SDK.
 * ======================================== */

#include "retune_core.h"

#include <atomic>
#include <chrono>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string>
#include <thread>
#include <vector>

using retune::Resampler;

namespace {

int g_failures = 0;

void check(bool ok, const char * what) {
    printf("  %s  %s\n", ok ? "ok  " : "FAIL", what);
    if (!ok) ++g_failures;
}

const double kPi = 3.14159265358979323846;

//! The transport's lock-free log and resume, single-threaded and then with a
//! writer on each of two threads, as a converter beside playback would be,
//! against a reader copying it out as fast as it can.
void sharedLog() {
    using retune::SharedLog;
    using retune::PositionLog;
    using retune::LogPoint;
    static SharedLog shared;   // 96 kB: not on the stack
    PositionLog copy;
    double rate = 0, fed = 0, lat = 0;
    int a = 0, b = 0;   // two DSPs, by address

    {
        const bool none = !shared.snapshot(copy, rate, fed, lat);
        shared.reset(&a, 48000.0);
        for (int i = 1; i <= 5000; ++i) shared.add(&a, i * 10.0, i * 9.0, 0.9, i * 9.0 + 5, 0.01);
        shared.add(&a, 50000.0, 1.0, 0.5, 7.0, 0.02);    // same out: replaces the last
        shared.add(&a, 40000.0, 1.0, 0.5, 8.0, 0.03);    // backwards: ignored, counts taken
        shared.add(&b, 60000.0, 1.0, 0.5, 9.0, 0.04);    // not the owner: ignored altogether
        LogPoint last = { 0, 0, 0 };
        const bool ok = shared.snapshot(copy, rate, fed, lat) && copy.last(last);
        check(none && ok && rate == 48000.0 && fed == 8.0 && lat == 0.03
              && copy.size() == (size_t)SharedLog::kCapacity
              && last.out == 50000.0 && last.src == 1.0 && last.speed == 0.5,
              "shared log: as PositionLog, the newest 4096, the owner's points only");
        shared.gone(&b);
        const bool kept = shared.snapshot(copy, rate, fed, lat);
        shared.gone(&a);
        check(kept && !shared.snapshot(copy, rate, fed, lat),
              "shared log: gone() by the owner empties it, by another does nothing");
    }
    {
        retune::ResumeSlot slot;
        double sp = -1;
        const bool empty = !slot.take(5, 0.0, sp);
        slot.post(6, 0.25, 10.0);
        const bool taken = slot.take(6, 9.0, sp) && sp == 0.25 && !slot.take(6, 9.0, sp);
        slot.post(7, 0.5, 10.0);
        const bool wrongSeq = !slot.take(8, 1.0, sp) && !slot.take(7, 1.0, sp);
        slot.post(9, 0.5, 10.0);
        const bool late = !slot.take(9, 10.5, sp);
        slot.post(0x80000003u, 0.0, 10.0);   // a sequence past 31 bits wraps with the command's
        const bool wraps = slot.take(0x80000003u, 1.0, sp) && sp == 0.0;
        check(empty && taken && wrongSeq && late && wraps,
              "resume: taken once, only for its command, only in time");
    }

    // Two writers taking the log from each other, as two DSPs on two threads
    // do, and a reader. Every point a writer adds says who wrote it and at what
    // rate, so a copy that mixed two writes, or two owners, shows.
    {
        std::atomic<bool> stop(false);
        std::atomic<long> written(0);
        auto writer = [&](int * me, double myRate, double tag) {
            double out = 0;
            for (int n = 0; !stop.load(); ++n) {
                if (n % 2000 == 0) { shared.reset(me, myRate); out = 0; }
                out += 512;
                shared.add(me, out, out * tag, tag, out * tag + 1.0, tag / 100.0);
                ++written;
                if (n % 64 == 0) std::this_thread::yield();
            }
            shared.gone(me);
        };
        std::thread wa(writer, &a, 44100.0, 0.5);
        std::thread wb(writer, &b, 96000.0, 0.25);

        long copies = 0, bad = 0, empty = 0;
        const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(1500);
        while (std::chrono::steady_clock::now() < until) {
            if (!shared.snapshot(copy, rate, fed, lat, 1000)) { ++empty; continue; }
            ++copies;
            const double tag = rate == 44100.0 ? 0.5 : rate == 96000.0 ? 0.25 : -1.0;
            if (copy.size() == 0) {
                // Just reset, before its first point: the counts start again too.
                if (!(tag > 0 && fed == 0.0 && lat == 0.0)) ++bad;
                continue;
            }
            LogPoint last = { 0, 0, 0 };
            bool ok = tag > 0 && copy.last(last) && lat == tag / 100.0;
            if (ok) ok = fed == last.out * tag + 1.0;
            if (ok) {
                // Contiguous: 512 apart, each point its writer's own.
                double src = 0, sp = 0;
                ok = copy.at(last.out - 512.0 * (double)(copy.size() - 1), src, sp);
                for (size_t i = 0; ok && i < copy.size(); ++i) {
                    const double o = last.out - 512.0 * (double)i;
                    ok = copy.at(o, src, sp) && src == o * tag && sp == tag;
                }
            }
            if (!ok) ++bad;
        }
        stop = true;
        wa.join();
        wb.join();
        char what[200];
        snprintf(what, sizeof(what),
                 "shared log, two writers and a reader: every copy whole (%ld copies, %ld points written, %u retries)",
                 copies, written.load(), shared.retries());
        check(bad == 0 && copies > 100, what);
    }

    // The DSP's settings: apply_preset posting on one thread, on_chunk taking
    // on another. Every field of a post says which post it is, so a value
    // half old and half new shows, and so does one older than the last seen.
    {
        retune::Params p0 = retune::Params::defaults();
        retune::Mailbox<retune::Params> box(p0);
        retune::Params got;
        const bool first = !box.take(got) && got == p0;
        retune::Params p1 = p0; p1.percent = 2.5f;
        box.post(p1);
        retune::Params p2 = p0; p2.percent = -1.0f;
        box.post(p2);
        const bool newest = box.take(got) && got == p2 && !box.take(got) && got == p2;
        check(first && newest, "mailbox: the newest post, fresh once, then the same again");

        std::atomic<bool> stop(false);
        std::atomic<long> takes(0), bad(0);
        const int kPosts = 3000000;
        std::thread reader([&] {
            float lastSeen = -1.0f;
            retune::Params v;
            while (!stop.load()) {
                if (!box.take(v)) continue;
                ++takes;
                const float n = v.stopSeconds;
                if (v.percent != n * 0.5f || v.startSeconds != n + 1.0f
                    || v.fromTags != (((int)n & 1) != 0) || n <= lastSeen)
                    ++bad;
                lastSeen = n;
            }
        });
        for (int i = 0; i < kPosts; ++i) {
            retune::Params v;
            v.stopSeconds = (float)i;
            v.percent = (float)i * 0.5f;
            v.startSeconds = (float)i + 1.0f;
            v.fromTags = (i & 1) != 0;
            box.post(v);
        }
        stop = true;
        reader.join();
        retune::Params last;
        box.take(last);
        char what[160];
        snprintf(what, sizeof(what),
                 "mailbox, posted against a reader: every take whole, in order, the last arrives (%ld takes)",
                 takes.load());
        check(bad.load() == 0 && takes.load() > 0 && last.stopSeconds == (float)(kPosts - 1), what);
    }

    // A press posting resumes while a flush takes them: what is taken is
    // always a whole post, its speed the one posted with its command.
    {
        retune::ResumeSlot slot;
        std::atomic<bool> stop(false);
        std::atomic<long> takes(0), bad(0);
        std::thread taker([&] {
            while (!stop.load()) {
                double sp = 0;
                for (uint32_t s = 1; s < 64; ++s) {
                    if (slot.take(s, 0.0, sp)) {
                        ++takes;
                        if (sp != (double)(float)(s * 0.015625)) ++bad;
                    }
                }
            }
        });
        for (int i = 0; i < 2000000; ++i) {
            const uint32_t s = 1 + (uint32_t)(i % 63);
            slot.post(s, s * 0.015625, 1.0);
        }
        stop = true;
        taker.join();
        char what[160];
        snprintf(what, sizeof(what), "resume, posted against a taker: every take whole (%ld takes)",
                 takes.load());
        check(bad.load() == 0 && takes.load() > 0, what);
    }
}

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
        retune::Params p = retune::Params::defaults(); p.percent = 99.0f; p.sanitize();
        retune::Params q = retune::Params::defaults(); q.percent = (float)nan(""); q.sanitize();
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

    printf("onto a key\n");
    {
        struct K { const char * text; bool valid; int root; bool minor; };
        const K keys[] = {
            { "G#m", true, 8, true },   { "Dm", true, 2, true },    { "C", true, 0, false },
            { "Bb", true, 10, false },  { "bbm", true, 10, true },  { "Ebm", true, 3, true },
            { "F# minor", true, 6, true }, { "A maj", true, 9, false }, { "AM", true, 9, false },
            { "Cb", true, 11, false },  { "E#m", true, 5, true },
            { "B\xE2\x99\xAD" "m", true, 10, true }, { "C\xE2\x99\xAF", true, 1, false },
            { "8B", true, 0, false },   { "8A", true, 9, true },    { "1A", true, 8, true },
            { "12B", true, 4, false },  { "1d", true, 0, false },   { "1m", true, 9, true },
            { "2d", true, 7, false },
            { "", false, 0, false },    { "o", false, 0, false },   { "H", false, 0, false },
            { "Cmajor7", false, 0, false }, { "13A", false, 0, false }, { "8C", false, 0, false },
        };
        bool ok = true;
        for (const K & k : keys) {
            int r = -1; bool m = false;
            const bool got = retune::parseKey(k.text, r, m);
            if (got != k.valid || (got && (r != k.root || m != k.minor))) {
                printf("        \"%s\": %s %d %d\n", k.text, got ? "parsed" : "refused", r, (int)m);
                ok = false;
            }
        }
        check(ok, "key names, sharps and flats, Camelot and Open Key; junk refused");

        struct T { const char * text; bool valid; double want; };
        const T tunings[] = {
            { "-34.4", true, -34.4 }, { "+12,5", true, 12.5 }, { "0", true, 0.0 },
            { "\xE2\x88\x92" "8", true, -8.0 }, { "440", true, 0.0 },
            { "432 Hz", true, -31.7667 }, { "435hz", true, -19.7857 },
            { "", false, 0 }, { "abc", false, 0 }, { "5000", false, 0 }, { "12c", false, 0 },
        };
        ok = true;
        for (const T & t : tunings) {
            double c = 0;
            const bool got = retune::parseTuning(t.text, c);
            if (got != t.valid || (got && fabs(c - t.want) > 1e-3)) {
                printf("        \"%s\": %s %.4f\n", t.text, got ? "parsed" : "refused", c);
                ok = false;
            }
        }
        check(ok, "TUNING in cents, or in hertz; junk refused");

        // The D'Arienzo La cumparsita (fast) of 1971: G#m at -34.4.
        retune::KeyStep up, down;
        bool got = retune::keySteps(8, true, -34.4, up, down);
        check(got && fabs(up.cents - 34.4) < 1e-9 && up.root == 8 && up.minor &&
              fabs(down.cents + 65.6) < 1e-9 && down.root == 7 && down.minor &&
              fabs(up.percent - 2.0068) < 1e-3 && fabs(down.percent + 3.7183) < 1e-3,
              "G#m at -34.4 c: G#m +34.4 c (+2.01 %), Gm -65.6 c (-3.72 %)");
        got = retune::keySteps(2, true, 19.8, up, down);
        check(got && up.root == 3 && fabs(up.cents - 80.2) < 1e-9 &&
              down.root == 2 && fabs(down.cents + 19.8) < 1e-9,
              "Dm at +19.8 c: Ebm +80.2 c, Dm -19.8 c");
        got = retune::keySteps(11, false, 0.3, up, down);
        check(got && up.root == 0 && fabs(up.cents - 99.7) < 1e-9 &&
              down.root == 10 && fabs(down.cents + 100.3) < 1e-9,
              "on pitch within half a cent: the semitone either side, wrapping B to C");
        got = retune::keySteps(0, false, 50.0, up, down);
        check(got && up.root == 1 && fabs(up.cents - 50.0) < 1e-9 &&
              down.root == 0 && fabs(down.cents + 50.0) < 1e-9,
              "half way: half a semitone either way");
        check(std::string(retune::keyName(8, true)) == "G#m" &&
              std::string(retune::keyName(1, false)) == "Db" &&
              std::string(retune::keyName(-1, true)) == "Bm",
              "key names spelt as foo_rubato spells them");

        // Which A the keys are at, by foo_rubato's era table.
        check(retune::yearOfTag("1941") == 1941 && retune::yearOfTag("1941-03-12") == 1941 &&
              retune::yearOfTag("12/03/1941") == 1941 && retune::yearOfTag("") == 0 &&
              retune::yearOfTag(nullptr) == 0 && retune::yearOfTag("0123") == 0,
              "year from a date tag, any of the usual formats");
        check(fabs(retune::a435Cents() + 19.7857) < 1e-3 &&
              retune::eraP435(1938) == 0.75 && retune::eraP435(1941) == 0.5 &&
              retune::eraP435(1950) == 0.0 && retune::eraP435(1976) == -1.0 &&
              retune::eraP435(0) == -1.0,
              "A=435 is -19.79 c; foo_rubato's shares by year");
        check(retune::eraA435(-34.4, 1940) && !retune::eraA435(-34.4, 1971) &&
              !retune::eraA435(-34.4, 0) && retune::eraA435(-20.0, 1943) &&
              !retune::eraA435(0.0, 1943) && retune::eraA435(-5.0, 1935) &&
              !retune::eraA435(0.0, 1944),
              "A=435 where the year and the tuning make it the likelier");
        got = retune::keySteps(8, true, -34.4, up, down, true);
        check(got && up.a435 && down.a435 && up.root == 8 && down.root == 7 &&
              fabs(up.cents - (-19.7857 + 34.4)) < 1e-3 &&
              fabs(down.cents - (-119.7857 + 34.4)) < 1e-3,
              "G#m at -34.4 c onto A=435: G#m +14.6 c (+0.85 %), Gm -85.4 c (-4.81 %)");

        // RETUNE as foo_rubato writes it.
        double v = 0.0;
        bool tagOk = retune::parseRetuneTag("-3.95% to A=440 (key Ab to G)", v) && fabs(v + 3.95) < 1e-12;
        tagOk = tagOk && retune::parseRetuneTag("+1.15% to A=440", v) && fabs(v - 1.15) < 1e-12;
        tagOk = tagOk && retune::parseRetuneTag(" 2,5 %", v) && fabs(v - 2.5) < 1e-12;
        tagOk = tagOk && retune::parseRetuneTag("\xE2\x88\x92" "1.20% to A=435", v) && fabs(v + 1.2) < 1e-12;
        tagOk = tagOk && !retune::parseRetuneTag("", v) && !retune::parseRetuneTag(nullptr, v) &&
             !retune::parseRetuneTag("to A=440", v) && !retune::parseRetuneTag("-3.95", v) &&
             !retune::parseRetuneTag("-%", v);
        check(tagOk, "RETUNE: the speed at its head; junk refused");
        check(fabs(retune::tagPercent("-3.95% to A=440 (key Ab to G)") + 3.95) < 1e-12 &&
              retune::tagPercent("+1.00% to A=440") == 1.0 &&
              retune::tagPercent("-0.99% to A=440") == 0.0 &&
              retune::tagPercent("+0.00% to A=435") == 0.0 &&
              retune::tagPercent("+25.00% to A=440") == 0.0 &&
              retune::tagPercent(nullptr) == 0.0,
              "a track starts at its RETUNE from 1 % either way; under that, or none, at 0 %");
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
            check(res < -100.0 && fabs(20 * log10(amp / 0.5)) < 0.1, what);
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
            check(level < -90.0, what);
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

    // 7b -----------------------------------------------------------------
    printf("stop and start\n");
    {
        const double rate = 44100, f = 440;
        const size_t N = 44100 * 4;
        const std::vector<float> in = sine(N, 1, f, rate);
        Resampler r;
        r.configure(1, rate, 1.0);
        std::vector<float> out;
        size_t pos = 0;
        const size_t chunk = 512;
        auto feed = [&](size_t frames) {
            if (frames > N - pos) frames = N - pos;
            const size_t made = r.process(&in[pos], frames, out);
            pos += frames;
            return made;
        };
        while (pos < 44100) feed(chunk);

        r.rampTo(0.0, 1.0, 1.0);
        const size_t before = out.size();
        double offCurve = 0;
        while (!r.stopped() && pos < N) {
            feed(chunk);
            const double u = (double)(out.size() - before) / rate;
            if (u < 1.0) {
                const double d = fabs(r.speed() - retune::stopCurve(u));
                if (d > offCurve) offCurve = d;
            }
        }
        const size_t rampOut = out.size() - before;
        check(offCurve < 1e-6 && fabs(retune::stopCurve(0.28) - 0.5) < 0.01
              && retune::stopCurve(0.5) < 0.33 && retune::stopCurve(0.9) > 0.02,
              "the stop coasts: half speed at 28 % of its time, then lingers down low");
        check(r.stopped() && rampOut >= 44099 && rampOut <= 44101,
              "a 1 s stop is 1 s of output, then the resampler is stopped");
        double tail = 0;
        for (size_t i = out.size() - 2000; i < out.size(); ++i) tail += (double)out[i] * out[i];
        check(sqrt(tail / 2000) < 0.01, "and the level has followed the speed down to nothing");

        size_t madeStopped = 0;
        for (int k = 0; k < 40; ++k) madeStopped += feed(chunk);
        check(madeStopped == 0, "stopped, it makes nothing and holds what it is handed");

        r.rampTo(1.0, 0.5, 1.0);
        while (pos < N) feed(chunk);
        r.drain(out);
        check(!r.ramping() && r.speed() == 1.0, "a 0.5 s start lands exactly on full speed");

        // The stop takes the area under its curve in input, the start the
        // area under its own: everything else is one frame out per frame in.
        // So nothing skipped, nothing played twice.
        const double k = retune::kRampCurve, c = 1.0 / (exp(k) - 1.0);
        const double stopIn  = (1.0 + c) * (1.0 - exp(-k)) / k - c;
        const double startIn = (1.0 - (1.0 - exp(-k)) / k) / (1.0 - exp(-k));
        const double want = (double)N + (1.0 - stopIn) * rate + (1.0 - startIn) * 0.5 * rate;
        char what[128];
        snprintf(what, sizeof(what), "every input frame played: N + %.3f s out, the stop and start included",
                 (want - N) / rate);
        check(fabs((double)out.size() - want) <= 4.0, what);

        // Up to the drained tail, where the test tone itself stops dead.
        double maxStep = 0;
        const size_t upTo = out.size() - (size_t)Resampler::maxHalfWidth() - 2;
        for (size_t i = 1; i < upTo; ++i) {
            const double d = fabs((double)out[i] - out[i - 1]);
            if (d > maxStep) maxStep = d;
        }
        check(maxStep <= 0.5 * 2 * kPi * f / rate * 1.02, "no click anywhere: stop, silence, start");
    }
    {
        // Cancelled 30 % of the way into the stop: back up from where it got to.
        const double rate = 44100, f = 440;
        const std::vector<float> in = sine(44100 * 3, 1, f, rate);
        Resampler r;
        r.configure(1, rate, 1.0);
        std::vector<float> out;
        size_t pos = 0;
        while (pos < 22050) { r.process(&in[pos], 64, out); pos += 64; }
        r.rampTo(0.0, 1.0, 1.0);
        const size_t from = out.size();
        while (out.size() - from < 13230) { r.process(&in[pos], 64, out); pos += 64; }
        const double reached = r.speed();
        r.rampTo(1.0, 0.7, 1.0);
        bool everStopped = false;
        while (pos + 64 <= in.size()) {
            r.process(&in[pos], 64, out); pos += 64;
            everStopped = everStopped || r.stopped();
        }
        double maxStep = 0;
        for (size_t i = 1; i < out.size(); ++i) {
            const double d = fabs((double)out[i] - out[i - 1]);
            if (d > maxStep) maxStep = d;
        }
        char what[128];
        snprintf(what, sizeof(what), "cancelled at %.0f %% speed: back up without stopping or a click",
                 reached * 100);
        const double expect = retune::stopCurve(13230.0 / 44100.0);
        check(!everStopped && fabs(reached - expect) < 0.01 && r.speed() == 1.0
              && maxStep <= 0.5 * 2 * kPi * f / rate * 1.02, what);
    }

    printf("flushed cancel\n");
    {
        retune::PositionLog log;
        for (int i = 0; i < 5000; ++i) log.add(i, 2.0 * i, 0.001 * i);
        double src = 0, sp = 0;
        const bool mid = log.at(4500.5, src, sp) && fabs(src - 9001.0) < 1e-9
                         && fabs(sp - 4.5005) < 1e-9;
        const bool gone = !log.at(100.0, src, sp) && !log.at(5000.0, src, sp);
        check(mid && gone && log.size() == retune::PositionLog::kCapacity,
              "the log interpolates, keeps the newest 4096 points and refuses the rest");
    }
    {
        // The DSP's half, simulated: chunks in, output counted (silence while
        // stopped), a log point per chunk. foobar2000's half: the track
        // position the decoder is at, less the DSP latency and the buffer, as
        // it reports. Truth comes from the same run in 16-frame chunks, whose
        // log is fine enough to read the heard input position straight off.
        const double rate = 44100, T0 = 10.0, B = 1.0;
        struct Sim {
            Resampler r;
            retune::PositionLog log;
            double made = 0;
            size_t fedIdx = 0;
        };
        auto step = [&](Sim & s, size_t chunk, size_t stopAt, const std::vector<float> & in) {
            if (s.fedIdx == stopAt) s.r.rampTo(0.0, 1.0, s.r.speed());
            std::vector<float> out;
            const size_t n = s.r.process(&in[s.fedIdx], chunk, out);
            s.fedIdx += chunk;
            s.made += (s.r.stopped() && n == 0) ? (double)chunk : (double)n;
            s.log.add(s.made, s.r.position(), s.r.speed());
        };
        struct Case { const char * what; double ratio; size_t stopAt; double pressAfter; };
        const Case cases[] = {
            { "mid-stop, heard at half speed: seek lands on the heard music and speed",
              1.0, 44032, 1.5 },
            { "standstill not yet paused: lands where the record stopped, at 0",
              1.0, 44032, 2.5 },
            { "running at +20 %, no stop: lands on what is heard",
              1.2, (size_t)-1, 4.0 },
        };
        const std::vector<float> in = sine((size_t)(rate * 12), 1, 440, rate);
        for (const Case & c : cases) {
            Sim coarse, fine;
            coarse.r.configure(1, rate, c.ratio);
            fine.r.configure(1, rate, c.ratio);
            coarse.log.add(0, coarse.r.position(), coarse.r.speed());
            fine.log.add(0, fine.r.position(), fine.r.speed());
            const double pressOut = (c.stopAt == (size_t)-1 ? 0.0 : 1.0 * rate) + c.pressAfter * rate;
            while (coarse.made < pressOut) step(coarse, 1024, c.stopAt, in);
            while (fine.fedIdx < coarse.fedIdx) step(fine, 16, c.stopAt, in);

            const double D = T0 + coarse.r.fed() / rate;
            const double L = coarse.r.latencyFrames() / rate;
            const double reported = D - L - B;
            double seek = 0, speed = 0;
            const bool ok = retune::cancelPoint(coarse.log, rate, coarse.r.fed(), L,
                                                reported, B, seek, speed);
            double src = 0, trueSpeed = 0;
            const bool known = fine.log.at(coarse.made - B * rate, src, trueSpeed);
            const double truth = T0 + src / rate;
            char what[192];
            snprintf(what, sizeof(what), "%s (off by %.2f ms, %.2f %% speed)", c.what,
                     (seek - truth) * 1000, (speed - trueSpeed) * 100);
            check(ok && known && fabs(seek - truth) < 0.003 && fabs(speed - trueSpeed) < 0.01, what);
        }
        retune::PositionLog empty;
        double seek = 0, speed = 0;
        check(!retune::cancelPoint(empty, rate, 0, 0, 5.0, B, seek, speed),
              "nothing logged: no seek, the plain cancel instead");
    }
    sharedLog();
    {
        const double rate = 44100;
        const std::vector<float> in = sine(44100 * 2, 1, 440, rate);
        Resampler r;
        r.configure(1, rate, 1.0);
        r.startFrom(0.6, 1.0, 0.7);
        const bool begins = r.ramping() && r.speed() == 0.6;
        std::vector<float> out;
        size_t pos = 0;
        while (r.ramping() && pos + 64 <= in.size()) { r.process(&in[pos], 64, out); pos += 64; }
        Resampler z;
        z.configure(1, rate, 1.0);
        z.startFrom(0.0, 1.0, 0.7);
        std::vector<float> zo;
        z.process(&in[0], 4410, zo);
        check(begins && !r.ramping() && r.speed() == 1.0 && !z.stopped() && !zo.empty(),
              "after the seek, it spins up from the heard speed, from a standstill too");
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
