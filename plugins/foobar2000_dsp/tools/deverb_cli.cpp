/* ========================================
 *  deverb_cli - run the deverb core over a WAV file offline.
 *
 *    deverb_cli <in.wav> <out.wav|-> [options]
 * ======================================== */

#include "../foo_dsp_deverb/deverb_core.h"
#include "wav_io.h"

#include <algorithm>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>

#include <chrono>
#include <memory>
#include <string>
#include <vector>

int main(int argc, char ** argv) {
    if (argc < 3) {
        printf("deverb_cli <in.wav> <out.wav|-> [options]     -: only measure\n"
               "  -s <0..1>    Strength (default 0.5: the tail as measured)\n"
               "  -m <dB>      Max cut (default 10)\n"
               "  --slight     Act on faint reverb too\n"
               "  --no-echo    Leave a distinct echo in\n"
               "  --delta      Write what is removed\n"
               "  --quiet\n");
        return 2;
    }
    deverb::Params params;
    bool quiet = false;
    for (int i = 3; i < argc; ++i) {
        const std::string a = argv[i];
        if      (a == "--no-echo") params.echo = false;
        else if (a == "--slight")  params.slight = true;
        else if (a == "--delta")   params.delta = true;
        else if (a == "--quiet")   quiet = true;
        else if (a == "-s" && i + 1 < argc) params.strength = (float)atof(argv[++i]);
        else if (a == "-m" && i + 1 < argc) params.maxCut = (float)atof(argv[++i]);
        else { fprintf(stderr, "unknown option %s\n", a.c_str()); return 2; }
    }
    params.sanitize();

    wavio::Audio in;
    std::string err;
    if (!wavio::read(argv[1], in, err)) { fprintf(stderr, "%s\n", err.c_str()); return 1; }
    const unsigned ch = in.channels;
    const size_t frames = in.frames();
    deverb::scoped_flush_denormals ftz;

    typedef std::chrono::steady_clock Clock;
    const auto ms = [](Clock::time_point a, Clock::time_point b) {
        return std::chrono::duration<double, std::milli>(b - a).count();
    };
    const auto t0 = Clock::now();
    std::unique_ptr<deverb::Profile> prof(new deverb::Profile());
    {
        deverb::Analyzer an;
        an.configure(in.sampleRate);
        for (size_t p = 0; p < frames; p += 1024) an.push(&in.samples[p * ch], std::min<size_t>(1024, frames - p), ch);
        an.finish(*prof);
    }
    const auto t1 = Clock::now();
    if (!quiet) {
        printf("tail %6.1f dB |", prof->tailDb());

        for (int b = 1; b <= 7; ++b) printf(" %4.0f", prof->slowDb[b]);
        if (prof->echoLag) printf(" | echo %.1f ms", 1000.0 * prof->echoLag / in.sampleRate);
        else               printf(" | no echo");
        printf(" (%.1f) | analysis %.0f ms", prof->echoScore, ms(t0, t1));
    }
    if (std::string(argv[2]) != "-") {
        deverb::Engine eng;
        if (!eng.configure(in.sampleRate, ch, params)) { fprintf(stderr, "format\n"); return 1; }
        eng.setProfile(*prof, false);
        wavio::Audio out;
        out.channels = ch;
        out.sampleRate = in.sampleRate;
        out.samples.reserve(in.samples.size() + 8192 * ch);
        const std::vector<double> zeros((size_t)ch * 1024, 0.0);
        const size_t want = (frames + eng.latency()) * ch;
        size_t pos = 0;
        const auto t2 = Clock::now();
        while (out.samples.size() < want) {
            bool ready = false;
            if (pos < frames) pos += eng.push(&in.samples[pos * ch], frames - pos, &ready);
            else eng.push(&zeros[0], 1024, &ready);
            if (ready) out.samples.insert(out.samples.end(), eng.out(), eng.out() + (size_t)eng.hop() * ch);
        }
        const double dsp = ms(t2, Clock::now());
        out.samples.erase(out.samples.begin(), out.samples.begin() + (size_t)eng.latency() * ch);
        out.samples.resize(frames * ch);
        if (!wavio::writeFloat32(argv[2], out, err)) { fprintf(stderr, "%s\n", err.c_str()); return 1; }
        if (!quiet) printf(" | dsp %.0f ms, %.2f %% of a core", dsp, 100.0 * dsp / (1000.0 * frames / in.sampleRate));
    }
    if (!quiet) printf("\n");
    return 0;
}
