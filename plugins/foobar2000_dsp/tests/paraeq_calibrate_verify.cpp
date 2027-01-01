/* ========================================
 *  paraeq_calibrate_verify - the room calibration against synthetic rooms
 *
 *  Music is synthesised, played into a simulated room - a resonance where the
 *  test puts one, a reverberant tail, a microphone on a different and drifting
 *  clock, background noise and a stretch of someone talking - and fed to the
 *  analyser the way the foobar2000 window feeds it: the output seconds ahead
 *  of what the microphone hears. The suggestion has to land on the resonance;
 *  a flat room has to give no confident one.
 *
 *  No SDK.
 * ======================================== */

#include "paraeq_calibrate.h"
#include "paraeq_core.h"

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <new>
#include <thread>
#include <vector>

using namespace paraeq_calib;

static int sFail = 0;

//! Heap use on a thread that has armed this: the tap's playback side must
//! have none. Global operator new is replaced for the whole test; only an
//! armed thread is counted.
static thread_local bool tArmed = false;
static std::atomic<size_t> sNews(0);

void * operator new(size_t n)
{
    if (tArmed) ++sNews;
    void * p = malloc(n ? n : 1);
    if (!p) throw std::bad_alloc();
    return p;
}
void * operator new[](size_t n) { return operator new(n); }
void operator delete(void * p) noexcept { free(p); }
void operator delete[](void * p) noexcept { free(p); }
void operator delete(void * p, size_t) noexcept { free(p); }
void operator delete[](void * p, size_t) noexcept { free(p); }
static const double kPi = 3.14159265358979323846;

static void ckTrue(const char * what, bool ok)
{
    printf("  %-58s %s\n", what, ok ? "ok" : "FAIL");
    if (!ok) ++sFail;
}

struct Rng {
    uint64_t s;
    explicit Rng(uint64_t seed) : s(seed * 0x9E3779B97F4A7C15ull + 1) {}
    double uni() { s ^= s << 13; s ^= s >> 7; s ^= s << 17; return (double)(s >> 11) / 9007199254740992.0; }
    double sym() { return 2.0 * uni() - 1.0; }
};

//! Something with music's habits: notes with harmonics that start and decay,
//! percussive noise bursts, and a little continuous noise so no band is ever
//! silent for long.
static std::vector<float> makeMusic(double fs, double sec, uint64_t seed)
{
    Rng rng(seed);
    const size_t n = (size_t)(fs * sec);
    std::vector<float> out(n, 0.0f);
    for (int voice = 0; voice < 5; ++voice) {
        double t = rng.uni() * 0.3;
        while (t < sec) {
            const double f0 = 70.0 * pow(2.0, rng.uni() * 4.0);
            const double dur = 0.15 + rng.uni() * 0.6;
            const double amp = 0.05 + 0.08 * rng.uni();
            const size_t a = (size_t)(t * fs), b = std::min(n, (size_t)((t + dur * 2.0) * fs));
            // Harmonics as rotating phasors 1/h long, and the envelope as two decays,
            // stepped per sample: a sin and two exps per sample made this the
            // test's main cost, three times the analyser's in a 32-bit build.
            int harmonics = 0;
            double rc[10], rs[10], pc[10], ps[10];
            for (int h = 1; h <= 10 && f0 * h <= fs * 0.45; ++h, ++harmonics) {
                rc[h - 1] = cos(2.0 * kPi * f0 * h / fs);
                rs[h - 1] = sin(2.0 * kPi * f0 * h / fs);
                pc[h - 1] = 1.0 / h;
                ps[h - 1] = 0.0;
            }
            const double attackStep = exp(-200.0 / fs), decayStep = exp(-2.0 / (dur * fs));
            double attack = 1.0, decay = 1.0;
            for (size_t i = a; i < b; ++i) {
                const double env = (1.0 - attack) * decay;
                attack *= attackStep;
                decay *= decayStep;
                double s = 0.0;
                for (int h = 0; h < harmonics; ++h) {
                    s += ps[h];
                    const double c = pc[h] * rc[h] - ps[h] * rs[h];
                    ps[h] = pc[h] * rs[h] + ps[h] * rc[h];
                    pc[h] = c;
                }
                out[i] += (float)(amp * env * s);
            }
            t += dur * (0.4 + rng.uni());
        }
    }
    // Bursts and a floor of noise, both roughly pink.
    double b0 = 0, b1 = 0, b2 = 0;
    double burst = 0.0;
    const double burstStep = exp(-1.0 / (0.05 * fs));
    for (size_t i = 0; i < n; ++i) {
        const double w = rng.sym();
        b0 = 0.99765 * b0 + w * 0.0990460;
        b1 = 0.96300 * b1 + w * 0.2965164;
        b2 = 0.57000 * b2 + w * 1.0526913;
        const double pink = (b0 + b1 + b2 + w * 0.1848) * 0.2;
        if (rng.uni() < 3.0 / fs) burst = 0.4;
        burst *= burstStep;
        out[i] += (float)(pink * (0.01 + burst));
    }
    return out;
}

struct Room {
    bool   resonance = false;
    double freq = 320.0, q = 4.0, gainDb = 8.0;
    double reverb = 0.3;          //!< level of the diffuse tail
    double micRate = 48000.0;
    double driftPpm = 30.0;
    double noise = 0.002;
    double lagSec = 7.3;
    double talkFrom = 30.0, talkTo = 36.0;

    //! A second resonance, in series with the first; and, if switchSec is
    //! set, the first one only before that point of the walk and the second
    //! only after it - a room that rings differently at each end.
    bool   second = false;
    double freq2 = 700.0, q2 = 4.0, gainDb2 = 7.0;
    double switchSec = 0.0;

    //! A crowd talking all through it, this loud against the music.
    bool   crowd = false;
    double crowdDb = 0.0;
    //! The delay grows by this at jumpSec of the walk.
    double jumpSec = 0.0, jumpBy = 1.9;
    //! The microphone hears other music altogether.
    bool   otherMusic = false;
};

static std::vector<float> roomResponse(const std::vector<float> & x, double fs, const Room & room)
{
    std::vector<double> y(x.size());
    paraeq::Biquad bq, bq2;
    if (room.resonance) bq = paraeq::design(paraeq::kPeaking, room.freq, room.q, room.gainDb, fs);
    if (room.second) bq2 = paraeq::design(paraeq::kPeaking, room.freq2, room.q2, room.gainDb2, fs);
    // The output is ahead of the microphone by lagSec, so the walk's switch
    // point falls lagSec later in the output's own time.
    const size_t sw = room.switchSec > 0.0 ? (size_t)((room.switchSec + room.lagSec) * fs) : 0;
    double z1 = 0, z2 = 0, w1 = 0, w2 = 0;
    for (size_t i = 0; i < x.size(); ++i) {
        const double in = x[i];
        const double a = bq.b0 * in + z1;
        z1 = bq.b1 * in - bq.a1 * a + z2;
        z2 = bq.b2 * in - bq.a2 * a;
        const double b = bq2.b0 * in + w1;
        w1 = bq2.b1 * in - bq2.a1 * b + w2;
        w2 = bq2.b2 * in - bq2.a2 * b;
        y[i] = (sw == 0 || i < sw) ? a : b;
    }
    // Both at once: the second in series after the first.
    if (sw == 0 && room.second) {
        double v1 = 0, v2 = 0;
        for (size_t i = 0; i < x.size(); ++i) {
            const double in = y[i];
            const double out = bq2.b0 * in + v1;
            v1 = bq2.b1 * in - bq2.a1 * out + v2;
            v2 = bq2.b2 * in - bq2.a2 * out;
            y[i] = out;
        }
    }
    // Four Schroeder combs, about a second of tail.
    const double delays[4] = { 0.0297, 0.0371, 0.0411, 0.0437 };
    std::vector<double> wet(x.size(), 0.0);
    for (int c = 0; c < 4; ++c) {
        const size_t d = (size_t)(delays[c] * fs);
        std::vector<double> buf(x.size(), 0.0);
        for (size_t i = 0; i < x.size(); ++i) {
            buf[i] = y[i] + (i >= d ? 0.8 * buf[i - d] : 0.0);
            wet[i] += buf[i] * 0.25;
        }
    }
    std::vector<float> out(x.size());
    for (size_t i = 0; i < x.size(); ++i) out[i] = (float)(y[i] + room.reverb * wet[i]);
    return out;
}

//! Linear interpolation onto the microphone's clock. Crude, but the analyser
//! only looks below 3.4 kHz, where it is good enough.
static std::vector<float> toMicClock(const std::vector<float> & x, double fs, double micFs)
{
    const double step = fs / micFs;
    std::vector<float> out;
    out.reserve((size_t)(x.size() / step) + 1);
    for (double p = 0.0; p + 1.0 < (double)x.size(); p += step) {
        const size_t i = (size_t)p;
        const double f = p - (double)i;
        out.push_back((float)(x[i] * (1.0 - f) + x[i + 1] * f));
    }
    return out;
}

static double rmsOf(const std::vector<float> & x)
{
    double e = 0.0;
    for (float v : x) e += (double)v * v;
    return sqrt(e / (double)x.size());
}

//! `lateMatched`, if given, counts the matches after room.jumpSec at the new delay.
//! `ignoring`, if given, gets the same walk's result with the noise left out.
static Result run(const Room & room, double sec, uint64_t seed, double * msPerBlock, int * lateMatched = nullptr,
                  Result * ignoring = nullptr)
{
    const double fs = 44100.0;
    const std::vector<float> music = makeMusic(fs, sec + room.lagSec + 1.0, seed);
    std::vector<float> heard = roomResponse(room.otherMusic ? makeMusic(fs, sec + room.lagSec + 1.0, seed + 5000)
                                                            : music, fs, room);
    if (room.jumpSec > 0.0) {
        const size_t at = (size_t)(room.jumpSec * fs), by = (size_t)(room.jumpBy * fs);
        for (size_t i = heard.size(); i-- > at + by;) heard[i] = heard[i - by];
    }
    if (room.crowd) {
        std::vector<float> crowd(heard.size(), 0.0f);
        for (uint64_t k = 0; k < 3; ++k) {
            const std::vector<float> one = makeMusic(fs, sec + room.lagSec + 1.0, seed + 2000 + k * 77);
            for (size_t i = 0; i < crowd.size(); ++i) crowd[i] += one[i];
        }
        const double g = rmsOf(heard) / rmsOf(crowd) * pow(10.0, room.crowdDb / 20.0);
        for (size_t i = 0; i < heard.size(); ++i) heard[i] += (float)(g * crowd[i]);
    }
    const std::vector<float> talk = makeMusic(fs, sec + 1.0, seed + 1000);
    for (size_t i = (size_t)(room.talkFrom * fs); i < (size_t)(room.talkTo * fs) && i < heard.size(); ++i)
        heard[i] = talk[i];
    const double micFs = room.micRate * (1.0 + room.driftPpm * 1e-6);
    std::vector<float> mic = toMicClock(heard, fs, micFs);
    Rng rng(seed + 7);
    for (size_t i = 0; i < mic.size(); ++i) mic[i] = (float)(0.3 * mic[i] + room.noise * rng.sym());

    Analyzer an;
    an.setMinLag(room.lagSec - 1.0);   // as the window does with the buffer
    const double step = 0.01;
    size_t outPos = 0, micPos = 0;
    double spent = 0.0;
    int blocks = 0, matched = 0;
    if (lateMatched) *lateMatched = 0;
    for (double t = 0.0; t < sec; t += step) {
        const size_t outEnd = std::min(music.size(), (size_t)((t + room.lagSec) * fs));
        if (outEnd > outPos) { an.feedOutput(music.data() + outPos, outEnd - outPos, fs); outPos = outEnd; }
        const size_t micEnd = std::min(mic.size(), (size_t)(t * room.micRate));
        if (micEnd > micPos) {
            const auto t0 = std::chrono::steady_clock::now();
            if (an.feedMic(mic.data() + micPos, micEnd - micPos, room.micRate)) {
                spent += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
                ++blocks;
                const Result & r = an.result();
                if (lateMatched && r.matched > matched && t > room.jumpSec
                    && fabs(r.lagSec - room.lagSec - room.jumpBy) < 0.1) ++*lateMatched;
                matched = r.matched;
            }
            micPos = micEnd;
        }
    }
    if (msPerBlock) *msPerBlock = blocks ? spent / blocks : 0.0;
    const Result plain = an.result();
    if (ignoring) {
        an.setSeparate(true);
        *ignoring = an.result();
        an.setSeparate(false);
        ckTrue("switching back gives the first answer again",
               an.result().responseDb == plain.responseDb && an.result().options == plain.options);
    }
    return plain;
}

static void print(const char * name, const Result & r, double ms)
{
    printf("%s: %d/%d blocks matched, lag %.3f s, conf %.1f, %.1f ms/block\n",
           name, r.matched, r.blocks, r.lagSec, r.confidence, ms);
    for (int i = 0; i < r.peaks; ++i)
        printf("    peak %d: %.0f Hz  Q %.1f  gain %.1f dB  (height %.1f dB)\n", i,
               r.peak[i].frequency, r.peak[i].q, r.peak[i].gainDb, r.peak[i].heightDb);
}

static void printOptions(const Result & r)
{
    printf("    %s, %d option(s):", r.sure ? "sure" : "unsure", r.options);
    for (int i = 0; i < r.options; ++i)
        printf("  %.0f Hz Q %.1f %.1f dB", r.option[i].frequency, r.option[i].q, r.option[i].gainDb);
    printf("\n");
}

static bool hasOption(const Result & r, double hz)
{
    for (int i = 0; i < r.options; ++i)
        if (fabs(log2(r.option[i].frequency / hz)) < 1.0 / 6.0) return true;
    return false;
}

static bool allInRange(const Result & r)
{
    for (int i = 0; i < r.options; ++i)
        if (r.option[i].frequency > kSearchHiHz || r.option[i].frequency < kSearchLoHz) return false;
    for (int i = 0; i < r.peaks; ++i)
        if (r.peak[i].frequency > kSearchHiHz || r.peak[i].frequency < kSearchLoHz) return false;
    return true;
}

//! The tap: what is pushed comes out of drain() whole and in order, split by
//! rate, and never under a closed tap's leftovers; a drain that falls far
//! behind loses the oldest; and a producer on its own thread, pushing as a
//! render thread would, is never torn by a drain running beside it.
static void testTap()
{
    printf("tap\n");
    std::vector<tap::Segment> segs;
    std::vector<float> a(1000), b(700);
    for (size_t i = 0; i < a.size(); ++i) a[i] = (float)i;
    for (size_t i = 0; i < b.size(); ++i) b[i] = -(float)i;

    tap::pushMono(a.data(), a.size(), 44100);       // closed: not to be seen
    tap::open();
    ckTrue("open: active", tap::active());
    tap::drain(segs);
    ckTrue("open drops what was pushed before it", segs.empty());

    tArmed = true;
    tap::pushMono(a.data(), 400, 44100);
    tap::pushMono(a.data() + 400, 600, 44100);
    tap::pushMono(b.data(), b.size(), 48000);
    tap::push(a.data(), 5, 2, 44100);               // interleaved: (0+1)/2 ...
    tArmed = false;
    ckTrue("push allocates nothing", sNews.load() == 0);
    tap::drain(segs);
    ckTrue("three segments, by rate",
           segs.size() == 3 && segs[0].rate == 44100 && segs[1].rate == 48000 && segs[2].rate == 44100);
    ckTrue("samples whole and in order, stereo averaged to mono",
           segs.size() == 3 && segs[0].samples == a && segs[1].samples == b
           && segs[2].samples == std::vector<float>({ 0.5f, 2.5f, 4.5f, 6.5f, 8.5f }));
    segs.clear();
    tap::drain(segs);
    ckTrue("a second drain has nothing", segs.empty());

    // Five seconds at 48 kHz in small pushes, far more than half the ring
    // (2^19): the drain keeps the newest half, still in order.
    {
        std::vector<float> chunk(512);
        float k = 0.0f;
        for (int i = 0; i < 2000; ++i) {
            for (size_t j = 0; j < chunk.size(); ++j) chunk[j] = k++;
            tap::pushMono(chunk.data(), chunk.size(), 48000);
        }
        segs.clear();
        tap::drain(segs);
        bool ordered = segs.size() == 1 && !segs[0].samples.empty();
        if (ordered) {
            const std::vector<float> & v = segs[0].samples;
            for (size_t i = 1; i < v.size() && ordered; ++i) ordered = v[i] == v[i - 1] + 1.0f;
            ordered = ordered && v.back() == k - 1.0f && v.size() == ((size_t)1 << 19);
        }
        ckTrue("overrun: the newest half ring, in order", ordered);
    }

    // A producer thread against a draining one: every sample arrives once, in
    // order, and a rate change splits where it was made. The producer is held
    // within a quarter ring of the drain, as playback is by real time; far
    // faster than real time, still, so the two overlap all the time.
    {
        const int kPushes = 20000;
        std::atomic<bool> done(false);
        std::atomic<size_t> received(0);
        std::thread producer([&] {
            std::vector<float> chunk(256);
            tArmed = true;
            float k = 0.0f;
            for (int i = 0; i < kPushes; ++i) {
                for (size_t j = 0; j < chunk.size(); ++j) chunk[j] = k++;
                while ((size_t)k - received.load() > ((size_t)1 << 18)) std::this_thread::yield();
                tap::pushMono(chunk.data(), chunk.size(), (i / 1000) % 2 ? 48000u : 44100u);
            }
            tArmed = false;
            done = true;
        });
        std::vector<float> got;
        bool ratesRight = true;
        for (;;) {
            const bool last = done.load();
            segs.clear();
            tap::drain(segs);
            for (const tap::Segment & s : segs) {
                for (size_t j = 0; j < s.samples.size(); ++j) {
                    const unsigned want = ((size_t)s.samples[j] / 256 / 1000) % 2 ? 48000u : 44100u;
                    if (s.rate != want) ratesRight = false;
                }
                got.insert(got.end(), s.samples.begin(), s.samples.end());
            }
            received = got.size();
            if (last) break;
        }
        producer.join();
        bool whole = got.size() == (size_t)kPushes * 256;
        for (size_t i = 0; i < got.size() && whole; ++i) whole = got[i] == (float)i;
        printf("  %zu samples through, %d rate changes\n", got.size(), kPushes / 1000 - 1);
        ckTrue("concurrent: every sample once, in order", whole);
        ckTrue("concurrent: each at the rate it was pushed at", ratesRight);
        ckTrue("concurrent: the producer allocated nothing", sNews.load() == 0);
    }

    tap::close();
    ckTrue("closed: inactive", !tap::active());
}

int main()
{
    testTap();
    // Resampler: a 1 kHz sine at 44.1 kHz comes out at 8 kHz with its level.
    {
        Resampler rs;
        rs.reset(44100.0);
        std::vector<float> in(44100), out;
        for (size_t i = 0; i < in.size(); ++i) in[i] = (float)sin(2.0 * kPi * 1000.0 * i / 44100.0);
        rs.process(in.data(), 1000, out);
        rs.process(in.data() + 1000, in.size() - 1000, out);
        double s = 0.0, c = 0.0, e = 0.0;
        const size_t a = 1000, b = out.size() - 100;
        for (size_t i = a; i < b; ++i) {
            s += out[i] * sin(2.0 * kPi * 1000.0 * i / 8000.0);
            c += out[i] * cos(2.0 * kPi * 1000.0 * i / 8000.0);
            e += (double)out[i] * out[i];
        }
        const double amp = 2.0 * sqrt(s * s + c * c) / (double)(b - a);
        const double rms = sqrt(e / (double)(b - a));
        printf("resampler: %zu out of 44100, 1 kHz amplitude %.4f, rms %.4f\n", out.size(), amp, rms);
        ckTrue("resampler keeps 1 kHz at unity", fabs(amp - 1.0) < 0.01);
        ckTrue("resampler output is the sine and nothing else", fabs(rms - sqrt(0.5)) < 0.01);
        ckTrue("resampler output count", out.size() > 7900 && out.size() <= 8000);

        // 4.6 kHz must be gone - it would alias to 3.4, inside the grid.
        rs.reset(48000.0);
        out.clear();
        std::vector<float> hi(48000);
        for (size_t i = 0; i < hi.size(); ++i) hi[i] = (float)sin(2.0 * kPi * 4600.0 * i / 48000.0);
        rs.process(hi.data(), hi.size(), out);
        e = 0.0;
        for (size_t i = 1000; i < out.size() - 100; ++i) e += (double)out[i] * out[i];
        const double db = 10.0 * log10(e / (double)(out.size() - 1100) + 1e-30);
        printf("resampler: 4.6 kHz at 48 kHz leaves %.1f dB\n", db);
        ckTrue("resampler stops above Nyquist", db < -60.0);
    }

    // FFT: there and back, and a turning phasor in its own bin and no other,
    // at the size set up and at a smaller one.
    {
        Fft fft;
        fft.init(11);
        for (size_t n = 2048; n >= 1024; n /= 2) {
            std::vector<float> re(n), im(n), r0(n);
            Rng rng(3);
            for (size_t i = 0; i < n; ++i) { re[i] = r0[i] = (float)rng.sym(); im[i] = 0.0f; }
            fft.run(re.data(), im.data(), n, false);
            fft.run(re.data(), im.data(), n, true);
            double err = 0.0;
            for (size_t i = 0; i < n; ++i) err = std::max(err, fabs((double)re[i] / (double)n - r0[i]));
            ckTrue("fft round trip", err < 1e-6);

            for (size_t i = 0; i < n; ++i) {
                re[i] = (float)cos(2.0 * kPi * 37.0 * (double)i / (double)n);
                im[i] = (float)sin(2.0 * kPi * 37.0 * (double)i / (double)n);
            }
            fft.run(re.data(), im.data(), n, false);
            err = 0.0;
            for (size_t i = 0; i < n; ++i)
                err = std::max(err, hypot(re[i] / (double)n - (i == 37 ? 1.0 : 0.0), im[i] / (double)n));
            ckTrue("fft puts a tone in its bin", err < 1e-6);
        }
    }

    const double sec = 90.0;
    double ms = 0.0;

    {
        Room room;
        room.resonance = true;
        const Result r = run(room, sec, 1, &ms);
        print("320 Hz, Q 4, +8 dB", r, ms);
        ckTrue("most blocks matched", r.matched >= r.blocks - 6);
        ckTrue("talking blocks rejected", r.matched <= r.blocks - 2);
        ckTrue("lag found", fabs(r.lagSec - 7.3) < 0.1);
        ckTrue("ready", r.ready());
        ckTrue("frequency within 6%", r.peaks > 0 && fabs(r.peak[0].frequency / 320.0 - 1.0) < 0.06);
        ckTrue("Q between 2.5 and 6", r.peaks > 0 && r.peak[0].q >= 2.5 && r.peak[0].q <= 6.0);
        ckTrue("gain between -10 and -5 dB", r.peaks > 0 && r.peak[0].gainDb <= -5.0 && r.peak[0].gainDb >= -10.0);
        ckTrue("sure, one option", r.sure && r.options == 1);
        // Blocks arrive every 2 s; this leaves a slow machine, or a busy test
        // run, a quarter of that.
        ckTrue("block analysis under 500 ms", ms < 500.0);
    }
    {
        Room room;
        room.resonance = true;
        room.freq = 1200.0; room.q = 1.5; room.gainDb = 6.0;
        room.micRate = 44100.0; room.driftPpm = -80.0; room.lagSec = 11.5;
        const Result r = run(room, sec, 2, &ms);
        print("1.2 kHz, Q 1.5, +6 dB, 11.5 s lag", r, ms);
        ckTrue("lag found", fabs(r.lagSec - 11.5) < 0.1);
        ckTrue("frequency within 10%", r.peaks > 0 && fabs(r.peak[0].frequency / 1200.0 - 1.0) < 0.10);
        ckTrue("Q between 1 and 3", r.peaks > 0 && r.peak[0].q >= 1.0 && r.peak[0].q <= 3.0);
        ckTrue("gain between -8 and -3 dB", r.peaks > 0 && r.peak[0].gainDb <= -3.0 && r.peak[0].gainDb >= -8.0);
    }
    {
        // A linear room and nothing else: the response must read the filter.
        Room room;
        room.resonance = true;
        room.freq = 1200.0; room.q = 1.5; room.gainDb = 6.0;
        room.reverb = 0.0; room.noise = 0.0; room.driftPpm = 0.0;
        room.micRate = 44100.0; room.talkFrom = room.talkTo = 0.0;
        const Result r = run(room, 40.0, 4, &ms);
        print("clean 1.2 kHz, Q 1.5, +6 dB", r, ms);
        const paraeq::Biquad b = paraeq::design(paraeq::kPeaking, 1200.0, 1.5, 6.0, 44100.0);
        double worst = 0.0;
        for (size_t j = 0; j < r.frequency.size(); ++j) {
            const double want = paraeq::magnitudeDb(b, r.frequency[j], 44100.0);
            const double got  = r.responseDb[j] - (r.responseDb[0] - paraeq::magnitudeDb(b, r.frequency[0], 44100.0));
            if (j % 24 == 0) printf("    %6.0f Hz  want %5.2f  got %5.2f\n", r.frequency[j], want, got);
            worst = std::max(worst, fabs(got - want));
        }
        ckTrue("clean response within 0.7 dB of the filter", worst < 0.7);
        ckTrue("clean height within 1 dB of 6", r.peaks > 0 && fabs(r.peak[0].heightDb - 6.0) < 1.0);
    }
    {
        // Two resonances of nearly the same size: not sure, both offered.
        Room room;
        room.resonance = true;
        room.freq = 300.0; room.q = 4.0; room.gainDb = 7.0;
        room.second = true;
        room.freq2 = 750.0; room.q2 = 4.0; room.gainDb2 = 6.5;
        const Result r = run(room, sec, 5, &ms);
        print("300 Hz +7 and 750 Hz +6.5", r, ms);
        printOptions(r);
        ckTrue("unsure", !r.sure);
        ckTrue("two or three options", r.options >= 2);
        ckTrue("both resonances offered", hasOption(r, 300.0) && hasOption(r, 750.0));
        ckTrue("all options at or below 3 kHz", allInRange(r));
    }
    {
        // A narrow mode on a broad midrange hump, as a hall measured with a
        // phone looked: the mode is the first option, the hump still offered.
        Room room;
        room.resonance = true;
        room.freq = 600.0; room.q = 0.7; room.gainDb = 9.0;
        room.second = true;
        room.freq2 = 320.0; room.q2 = 4.0; room.gainDb2 = 5.0;
        const Result r = run(room, sec, 7, &ms);
        print("320 Hz +5 on a 600 Hz Q 0.7 +9 hump", r, ms);
        printOptions(r);
        ckTrue("ready", r.ready());
        ckTrue("the mode first", r.options > 0 && fabs(log2(r.option[0].frequency / 320.0)) < 1.0 / 12.0);
        ckTrue("the mode's Q 2.5 or more", r.options > 0 && r.option[0].q >= 2.5);
        ckTrue("the mode's gain -3 to -7 dB", r.options > 0 && r.option[0].gainDb <= -3.0 && r.option[0].gainDb >= -7.0);
        bool hump = false;
        for (int i = 0; i < r.options; ++i) if (r.option[i].q < 1.4) hump = true;
        ckTrue("the hump offered too", hump);
        ckTrue("unsure", !r.sure);
    }
    {
        // A mode too small to suggest on a tall broad hump, as the Köln
        // milonga looked: the hump is the first option and the result ready.
        Room room;
        room.resonance = true;
        room.freq = 550.0; room.q = 0.7; room.gainDb = 9.0;
        room.second = true;
        room.freq2 = 350.0; room.q2 = 3.0; room.gainDb2 = 1.5;
        const Result r = run(room, sec, 7, &ms);
        print("350 Hz +1.5 on a 550 Hz Q 0.7 +9 hump", r, ms);
        printOptions(r);
        ckTrue("ready", r.ready());
        ckTrue("the hump first", r.options > 0 && r.option[0].q < 1.4);
        ckTrue("the hump within 1/3 octave of 550 Hz", r.options > 0 && fabs(log2(r.option[0].frequency / 550.0)) < 1.0 / 3.0);
        ckTrue("the hump's gain -5 dB or deeper", r.options > 0 && r.option[0].gainDb <= -5.0);
    }
    {
        // One end of the room rings at 300 Hz, the other at 1 kHz: the halves
        // of the walk disagree.
        Room room;
        room.resonance = true;
        room.freq = 300.0; room.q = 4.0; room.gainDb = 8.0;
        room.second = true;
        room.freq2 = 1000.0; room.q2 = 3.0; room.gainDb2 = 6.0;
        room.switchSec = 45.0;
        room.talkFrom = room.talkTo = 0.0;
        const Result r = run(room, sec, 6, &ms);
        print("300 Hz then 1 kHz", r, ms);
        printOptions(r);
        ckTrue("unsure", !r.sure);
        ckTrue("both ends offered", hasOption(r, 300.0) && hasOption(r, 1000.0));
        ckTrue("all options at or below 3 kHz", allInRange(r));
    }
    {
        // A resonance above the band: never suggested.
        Room room;
        room.resonance = true;
        room.freq = 3400.0; room.q = 3.0; room.gainDb = 9.0;
        const Result r = run(room, sec, 7, &ms);
        print("3.4 kHz only", r, ms);
        printOptions(r);
        ckTrue("all options at or below 3 kHz", allInRange(r));
    }
    {
        Room room;
        room.resonance = false;
        room.micRate = 16000.0;
        const Result r = run(room, sec, 3, &ms);
        print("no resonance, 16 kHz mic", r, ms);
        ckTrue("matched", r.matched >= r.blocks - 6);
        ckTrue("nothing above 2 dB", r.peaks == 0 || r.peak[0].heightDb < 2.0);
    }

    {
        // The delay moves mid-walk, in a crowd half as loud as the music: the
        // old delay's votes must not hold on to it.
        Room room;
        room.resonance = true;
        room.crowd = true; room.crowdDb = -6.0;
        room.talkFrom = room.talkTo = 0.0;
        room.jumpSec = 40.0;
        int late = 0;
        const Result r = run(room, 80.0, 8, &ms, &late);
        print("crowd, the delay moves at 40 s", r, ms);
        printf("    %d matched at the new delay\n", late);
        ckTrue("the new delay followed within 20 s", late >= 9);
        ckTrue("locked to it", fabs(r.lockedLagSec - 9.2) < 0.1);
        ckTrue("frequency within 6%", r.options > 0 && fabs(r.option[0].frequency / 320.0 - 1.0) < 0.06);
    }
    {
        // How well it repeats: a short walk is not settled, a long one in a
        // quiet room is, and two walks differ by no more than they say.
        Room room;
        room.resonance = true;
        room.talkFrom = room.talkTo = 0.0;
        const Result brief = run(room, 45.0, 12, &ms), a = run(room, sec, 13, &ms), b = run(room, sec, 14, &ms);
        print("quiet room, a long walk", a, ms);
        ckTrue("the short walk suggests but is not settled", brief.ready() && !brief.settled());
        ckTrue("the long walks are settled", a.settled() && b.settled());
        if (a.ready() && b.ready()) {
            const Peak & p = a.option[0], & q = b.option[0];
            printf("    within %.1f Hz and %.2f dB; the other walk is %.1f Hz and %.2f dB off\n",
                   repeatHz(p), repeatDb(p), fabs(p.frequency - q.frequency), fabs(p.heightDb - q.heightDb));
            ckTrue("the two agree within what they say", fabs(p.frequency - q.frequency) <= repeatHz(p) + repeatHz(q)
                   && fabs(p.heightDb - q.heightDb) <= repeatDb(p) + repeatDb(q));
            ckTrue("the range is a useful one", repeatHz(p) < 0.06 * p.frequency && repeatDb(p) < 1.5);
        }
    }
    {
        // The bump sits higher at one end of the room than at the other: the
        // range has to say so, and the walk is not settled.
        Room room;
        room.resonance = true;
        room.freq = 290.0; room.q = 4.0; room.gainDb = 9.0;
        room.second = true;
        room.freq2 = 340.0; room.q2 = 4.0; room.gainDb2 = 9.0;
        room.switchSec = 45.0;
        room.talkFrom = room.talkTo = 0.0;
        const Result r = run(room, sec, 15, &ms);
        print("290 Hz, then 340 Hz", r, ms);
        if (r.options > 0) printf("    within %.1f Hz and %.2f dB\n", repeatHz(r.option[0]), repeatDb(r.option[0]));
        ckTrue("the range covers both ends", r.options > 0 && r.option[0].frequency - repeatHz(r.option[0]) <= 295.0
               && r.option[0].frequency + repeatHz(r.option[0]) >= 335.0);
        ckTrue("not settled", !r.settled());
    }
    {
        // One bump, slight at one end of the room and tall at the other, as
        // one song at Cluj read at 1.9 kHz: no telling how deep to cut, so it
        // is held back, and the walk goes on.
        Room room;
        room.resonance = true;
        room.freq = 1500.0; room.q = 4.0; room.gainDb = 2.0;
        room.second = true;
        room.freq2 = 1500.0; room.q2 = 4.0; room.gainDb2 = 12.0;
        room.switchSec = 45.0;
        room.talkFrom = room.talkTo = 0.0;
        const Result r = run(room, sec, 17, &ms);
        print("1.5 kHz, +2 then +12 dB", r, ms);
        printOptions(r);
        ckTrue("held back", !r.ready() && r.unsteady && !hasOption(r, 1500.0));
        ckTrue("not settled", !r.settled());
    }
    {
        // A hump with the treble rising again beyond it: the trend under it is
        // not to bend up into a bowl and take the hump's height with it.
        Room room;
        room.resonance = true;
        room.freq = 550.0; room.q = 0.7; room.gainDb = 9.0;
        room.second = true;
        room.freq2 = 3600.0; room.q2 = 1.0; room.gainDb2 = 9.0;
        room.talkFrom = room.talkTo = 0.0;
        const Result r = run(room, sec, 16, &ms);
        print("550 Hz Q 0.7 +9 hump, rising treble", r, ms);
        printOptions(r);
        const Peak * hump = nullptr;
        for (int i = 0; i < r.options; ++i) if (r.option[i].q < 1.4) hump = &r.option[i];
        ckTrue("the hump offered", hump != nullptr);
        ckTrue("its gain -6 to -10 dB", hump && hump->gainDb <= -6.0 && hump->gainDb >= -10.0);
    }
    {
        // A crowd louder than the music: the bump reads low unless the crowd
        // is left out.
        Room room;
        room.resonance = true;
        room.crowd = true; room.crowdDb = 4.0;
        room.talkFrom = room.talkTo = 0.0;
        Result r;
        const Result plain = run(room, sec, 10, &ms, nullptr, &r);
        print("320 Hz, Q 4, +8 dB in a loud crowd", plain, ms);
        print("  with the noise left out", r, ms);
        printOptions(r);
        ckTrue("ready", r.ready());
        ckTrue("frequency within 6%", r.options > 0 && fabs(r.option[0].frequency / 320.0 - 1.0) < 0.06);
        ckTrue("gain within 2.5 dB of -8", r.options > 0 && fabs(r.option[0].gainDb + 8.0) <= 2.5);
        ckTrue("plain reads at least 2 dB less", r.peaks > 0 && (plain.peaks == 0
               || plain.peak[0].heightDb < r.peak[0].heightDb - 2.0));
    }
    {
        // The same crowd in a room with no bump: nothing to suggest.
        Room room;
        room.crowd = true; room.crowdDb = 4.0;
        room.talkFrom = room.talkTo = 0.0;
        Result r;
        run(room, sec, 11, &ms, nullptr, &r);
        print("no resonance in a loud crowd, the noise left out", r, ms);
        ckTrue("not ready", !r.ready());
    }
    {
        // Another room's music: nothing adds up, however long it goes on.
        Room room;
        room.resonance = true;
        room.otherMusic = true;
        const Result r = run(room, sec, 9, &ms);
        print("other music", r, ms);
        ckTrue("no block matched", r.matched == 0);
        ckTrue("never aligned", r.lockedLagSec < 0.0);
    }

    printf(sFail ? "\n%d FAILED\n" : "\nall passed\n", sFail);
    return sFail ? 1 : 0;
}
