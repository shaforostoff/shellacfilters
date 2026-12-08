/* ========================================
 *  retune_rt_verify - the audio thread must not touch the heap.
 *
 *  A real-time audio callback cannot allocate: malloc may take a lock, and a
 *  lock held by a lower-priority thread is a dropout. The resampler sizes its
 *  buffers in configure(), and the wrapper's output buffer is sized with it
 *  (Resampler::reserveOutput); this test replaces global operator new and
 *  requires the count to be zero across everything on_chunk() drives: a
 *  steady run, a glide across the whole range, ragged chunks, the stop and
 *  start, a standstill that holds input, a seek, a cancelled stop, the drain
 *  at the end, and the position log.
 *
 *  It drives the resampler as dsp_retune.cpp does - one output vector kept
 *  for the life of the DSP, cleared for every chunk, silence assigned into it
 *  while stopped - since that vector is where most of the growth was.
 *
 *  The cases that still allocate are a host handing over a chunk bigger than
 *  Resampler::kMaxBlock and the standstill's room together, and a standstill
 *  held past what configure() reserves for it. Those are asserted too, rather
 *  than hidden: each grows once and is then quiet.
 *
 *  Before it, the wrapper's output vector grew on the first chunk of every
 *  format, on leaving 0 % and at each larger chunk, and the input a stop
 *  held was reallocated over and over, at every doubling, as it piled up.
 *
 *  No SDK.
 * ======================================== */

#include "retune_core.h"

#include <math.h>
#include <new>
#include <stdio.h>
#include <stdlib.h>
#include <vector>

using namespace retune;

// ---------------------------------------------------------------------------
// Counting global allocator. Only armed inside the regions under test, because
// the harness itself - and printf - are entitled to allocate.

namespace {

size_t g_count = 0, g_bytes = 0;
bool   g_armed = false;

int g_failures = 0;

} // anonymous namespace

static void tally(size_t n) {
    if (g_armed) {
        ++g_count;
        g_bytes += n;
    }
}

void * operator new(size_t n) {
    tally(n);
    void * p = malloc(n ? n : 1);
    if (p == NULL) throw std::bad_alloc();
    return p;
}
void * operator new[](size_t n) { return operator new(n); }
void operator delete(void * p) throw() { free(p); }
void operator delete[](void * p) throw() { free(p); }
void operator delete(void * p, size_t) throw() { free(p); }
void operator delete[](void * p, size_t) throw() { free(p); }

void * operator new(size_t n, std::align_val_t a) {
    tally(n);
#ifdef _MSC_VER
    void * p = _aligned_malloc(n ? n : 1, (size_t)a);
#else
    void * p = NULL;
    if (posix_memalign(&p, (size_t)a, n ? n : 1) != 0) p = NULL;
#endif
    if (p == NULL) throw std::bad_alloc();
    return p;
}
void * operator new[](size_t n, std::align_val_t a) { return operator new(n, a); }
#ifdef _MSC_VER
void operator delete(void * p, std::align_val_t) throw() { _aligned_free(p); }
#else
void operator delete(void * p, std::align_val_t) throw() { free(p); }
#endif
void operator delete[](void * p, std::align_val_t a) throw() { operator delete(p, a); }
void operator delete(void * p, size_t, std::align_val_t a) throw() { operator delete(p, a); }
void operator delete[](void * p, size_t, std::align_val_t a) throw() { operator delete(p, a); }

namespace {

void arm() { g_count = g_bytes = 0; g_armed = true; }

void report(const char * what, bool ok) {
    printf("  %-56s %-4s %zu allocs, %.1f kB\n", what, ok ? "ok" : "FAIL",
           g_count, (double)g_bytes / 1024.0);
    if (!ok) ++g_failures;
}

//! Requires the region just measured to have been allocation-free.
void requireQuiet(const char * what) { g_armed = false; report(what, g_count == 0); }

//! Requires it to have allocated - for the documented overflow paths, so that
//! the boundary is recorded rather than assumed away.
void requireGrowth(const char * what) { g_armed = false; report(what, g_count > 0); }

void check(bool ok, const char * what) {
    printf("  %-56s %s\n", what, ok ? "ok" : "FAIL");
    if (!ok) ++g_failures;
}

const double kPi = 3.14159265358979323846;

//! The wrapper's side of on_chunk(), without the SDK: one output vector kept
//! for the life of the DSP, the stop and start as followTransport() drives
//! them, and silence while standing still.
template <typename S>
struct Host {
    ResamplerT<S>  rs;
    std::vector<S> out;
    std::vector<S> in;
    unsigned ch = 2;
    double rate = 44100.0;
    double phase = 0.0;
    double full = 1.0;
    size_t made = 0;

    //! Outside the measured regions: what on_chunk() does at a new format.
    void configure(unsigned channels, double r, double ratio) {
        ch = channels;
        rate = r;
        rs.configure(ch, rate, ratio);
        rs.reserveOutput(out);
        in.assign((size_t)ResamplerT<S>::kMaxBlock * 4 * ch, S(0));
        full = ratio;
    }

    //! One chunk of a 440 Hz tone with a little of 6 kHz over it.
    void chunk(size_t frames) {
        if (in.size() < frames * ch) in.resize(frames * ch);   // harness, unarmed or not
        for (size_t i = 0; i < frames; ++i) {
            const double s = 0.4 * sin(phase) + 0.05 * sin(phase * 13.6);
            phase += 2.0 * kPi * 440.0 / rate;
            if (phase > 2.0 * kPi * 1000.0) phase -= 2.0 * kPi * 1000.0;
            for (unsigned c = 0; c < ch; ++c) in[i * ch + c] = (S)s;
        }
        out.clear();
        size_t n = rs.process(in.data(), frames, out);
        if (rs.stopped() && n == 0) {
            out.assign(frames * ch, S(0));
            n = frames;
        }
        made += n;
    }

    //! `seconds` of output, as foobar2000 paces it: the output buffer drains
    //! in real time and the decoder is asked for chunks until it is full, so
    //! a DSP making less output than input is handed more input.
    void run(double seconds, size_t frames) {
        const size_t until = made + (size_t)(seconds * rate);
        while (made < until) chunk(frames);
    }

    void ragged(double seconds, unsigned seed) {
        const size_t until = made + (size_t)(seconds * rate);
        unsigned s = seed;
        while (made < until) {
            s = s * 1664525u + 1013904223u;
            chunk(1 + (s >> 8) % ResamplerT<S>::kMaxBlock);
        }
    }

    void stop(double seconds)  { rs.rampTo(0.0, seconds, full); }
    void start(double seconds) { rs.rampTo(full, seconds, full); }

    void drain() {
        out.clear();
        made += rs.drain(out);
    }
};

template <typename S>
void suite(const char * name, unsigned channels, double rate) {
    printf("\n%s, %u ch at %.0f Hz\n", name, channels, rate);
    typedef ResamplerT<S> R;
    Host<S> h;
    h.configure(channels, rate, 1.0);

    arm();
    h.run(0.25, 1024);
    requireQuiet("0 %, chunks of 1024, from the first chunk");

    arm();
    h.rs.setRatio(ratioOfPercent(3.0));
    h.run(2.0, 1024);
    requireQuiet("+3 %: leaving unity, the glide, and on");

    arm();
    h.rs.setRatio(ratioOfPercent(kMinPercent));
    h.run(2.0, 1024);
    requireQuiet("down to -20 %, the most output per input");

    arm();
    h.rs.setRatio(ratioOfPercent(kMaxPercent));
    h.run(2.0, 1024);
    requireQuiet("up to +20 %, the widest kernel");

    arm();
    h.rs.setRatio(ratioOfPercent(kMinPercent));
    h.run(0.5, R::kMaxBlock);
    h.rs.setRatio(ratioOfPercent(-7.0));
    h.ragged(4.0, 7u);
    requireQuiet("ragged chunks 1..kMaxBlock, -20 % and -7 %");

    arm();
    h.rs.setRatio(ratioOfPercent(kMinPercent));
    h.run(0.5, 1);
    h.run(0.1, 3);
    requireQuiet("one frame at a time, then three");

    // The stop and start, as the button makes them: the host goes on feeding
    // for its output buffer's length after the standstill, until the pause it
    // issued lands. Above retune_transport's 0.3 s of buffer the start seeks
    // to what is heard, which lets go of what was held (startFrom); below it
    // the start plays all that was held out, a kMaxOut a chunk.
    h.full = ratioOfPercent(-7.0);
    h.rs.setRatio(h.full);
    h.run(0.5, 1024);

    arm();
    h.stop(kMaxStopSeconds);
    h.run(kMaxStopSeconds + 0.5, 1024);
    const bool still = h.rs.stopped();
    h.run(1.0, 1024);
    requireQuiet("stop over 8 s, then 1 s buffer standing still");
    check(still, "... and it came to a standstill");

    arm();
    h.rs.startFrom(0.0, h.full, kMinStartSeconds);
    h.run(1.0, 1024);
    requireQuiet("the start, a seek: startFrom() a standstill");

    arm();
    h.stop(kMaxStopSeconds);
    h.run(2.0, 4096);
    h.rs.startFrom(0.4, h.full, kMaxStartSeconds);
    h.run(3.0, 2048);
    requireQuiet("startFrom(): a seek that cancels a stop part way");

    arm();
    h.stop(kMinStopSeconds);
    h.run(kMinStopSeconds + 0.25, 4096);
    h.start(kMinStartSeconds);
    h.run(1.0, 4096);
    requireQuiet("0.25 s buffer: stop, stand, start plays it all out");

    arm();
    h.stop(kMinStopSeconds);
    h.run(0.1, 4096);
    h.start(kMaxStartSeconds);
    h.run(1.0, 4096);
    h.stop(1.0);
    h.run(1.25, 4096);
    h.start(1.0);
    h.run(2.0, 4096);
    requireQuiet("short buffer: a stop turned round, stopped again");

    arm();
    h.rs.reset(ratioOfPercent(1.5));
    h.run(0.5, 1024);
    h.rs.reset();
    h.run(0.5, 777);
    requireQuiet("reset(): a seek, twice");

    arm();
    h.run(0.1, R::kMaxBlock);
    h.drain();
    h.run(0.1, 1024);
    h.drain();
    requireQuiet("drain(), i.e. end of stream, twice");

    arm();
    h.configure(channels, rate, ratioOfPercent(2.0));
    h.run(1.0, 1024);
    requireQuiet("configure() again at the same format, and on");

    // The longest output buffer foobar2000 offers, 10 s, held at a standstill
    // with the room the wrapper asks for it.
    {
        Host<S> big;
        big.ch = channels;
        big.rate = rate;
        big.configure(channels, rate, ratioOfPercent(-3.0));
        big.rs.configure(channels, rate, big.full, 10.0 + 2.0);
        big.run(0.3, 1024);
        arm();
        big.stop(kMaxStopSeconds);
        big.run(kMaxStopSeconds + 10.0, 4096);
        big.rs.startFrom(0.0, big.full, kMaxStartSeconds);
        big.run(5.0, 4096);
        requireQuiet("10 s buffer: stop over 8 s, held 10 s, start");
    }

    // A chunk over kMaxBlock is taken into the room kept for a standstill,
    // a few times over at the default; only past that does it grow.
    {
        Host<S> big;
        big.configure(channels, rate, ratioOfPercent(-4.0));
        big.run(0.2, 1024);
        arm();
        big.run(2.0, R::kMaxBlock * 3);
        requireQuiet("chunks of 3 x kMaxBlock, -4 %");
    }

    // The two documented overflow paths, each on a resampler of its own.
    {
        Host<S> big;
        big.configure(channels, rate, ratioOfPercent(-4.0));
        big.run(0.2, 1024);
        const size_t huge = (size_t)(R::kHoldSeconds * rate) + 2 * R::kMaxBlock;
        big.in.resize(huge * channels);
        arm();
        big.chunk(huge);
        requireGrowth("a chunk past kMaxBlock + kHoldSeconds grows, once");
        arm();
        big.run(1.0, huge);
        requireQuiet("... and is quiet from then on");
    }
    {
        Host<S> big;
        big.configure(channels, rate, ratioOfPercent(-4.0));
        big.run(0.2, 1024);
        arm();
        big.stop(kMinStopSeconds);
        big.run(R::kHoldSeconds + 2.0, 1024);
        requireGrowth("a standstill held past kHoldSeconds grows, once");
        check(g_count == 1, "... in one step");
        arm();
        big.run(R::kMaxHoldSeconds, 1024);
        big.start(kMinStartSeconds);
        big.run(R::kMaxHoldSeconds + 1.0, 1024);
        requireQuiet("... and is quiet past kMaxHoldSeconds and the start");
    }
}

void positionLog() {
    printf("\nPositionLog\n");
    PositionLog log;
    arm();
    for (int i = 0; i < PositionLog::kCapacity * 3; ++i)
        log.add(i * 512.0, i * 500.0, 0.98);
    double src = 0.0, speed = 0.0;
    const bool found = log.at((PositionLog::kCapacity * 3 - 10) * 512.0 + 100.0, src, speed);
    requireQuiet("add() past capacity, three times round; at()");
    check(found, "... and it still answers");

    printf("\nthe transport's shared log and resume\n");
    static SharedLog shared;
    int dsp = 0;
    arm();
    shared.reset(&dsp, 44100.0);
    for (int i = 0; i < SharedLog::kCapacity * 3; ++i)
        shared.add(&dsp, i * 512.0, i * 500.0, 0.98, i * 500.0 + 40.0, 0.5);
    shared.gone(&dsp);
    shared.reset(&dsp, 48000.0);
    shared.add(&dsp, 512.0, 500.0, 1.0, 540.0, 0.5);
    requireQuiet("reset(), add() three times round, gone(): the audio side");
    double rate = 0.0, fed = 0.0, lat = 0.0;
    arm();
    const bool copied = shared.snapshot(log, rate, fed, lat);
    requireQuiet("snapshot() into a log sized beforehand");
    check(copied && rate == 48000.0 && log.size() == 1, "... and it copies");
    ResumeSlot slot;
    slot.post(3, 0.4, 10.0);
    double sp = 0.0;
    arm();
    const bool took = slot.take(3, 1.0, sp);
    requireQuiet("ResumeSlot::take(), the flush's side");
    check(took && fabs(sp - 0.4) < 1e-6, "... and it takes");

    Mailbox<Params> box(Params::defaults());
    Params p = Params::defaults();
    p.percent = 3.0f;
    Params got;
    arm();
    box.post(p);
    const bool fresh = box.take(got);
    const bool again = box.take(got);
    requireQuiet("Mailbox<Params> post() and take(): the settings");
    check(fresh && !again && got.percent == 3.0f, "... and they arrive");
}

} // anonymous namespace

int main() {
    printf("retune_rt_verify: heap allocations on the processing path\n");

    suite<float>("float (32-bit foobar2000)", 2, 44100.0);
    suite<double>("double (64-bit foobar2000)", 2, 44100.0);
    suite<double>("double, 6 channels", 6, 96000.0);
    suite<float>("float, mono", 1, 192000.0);
    positionLog();

    printf("\n%s\n", g_failures ? "FAILED" : "all ok");
    return g_failures ? 1 : 0;
}
