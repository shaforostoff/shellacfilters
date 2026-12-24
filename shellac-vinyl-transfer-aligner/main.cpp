// xfer_align: puts one transfer of a recording on the time base of another. See README.md.
#include "aligner.h"
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iostream>
#include <string>
using namespace xfer;

static vector<float> load(const std::string& path) {  // anything ffmpeg reads, as mono 44.1 kHz
    if (!std::ifstream(path)) throw std::runtime_error("cannot open " + path);
#ifdef _WIN32
    const std::string q = "\"" + path + "\"";  // a Windows file name cannot hold a quote
#else
    std::string q = "'"; for (char c : path) q += c == '\'' ? std::string("'\\''") : std::string(1, c); q += "'";
#endif
    const std::string cmd = "ffmpeg -v error -nostdin -i " + q + " -map 0:a:0 -ac 1 -ar 44100 -f f32le -";
#ifdef _WIN32
    FILE* p = _popen(cmd.c_str(), "rb");
#else
    FILE* p = popen(cmd.c_str(), "r");
#endif
    if (!p) throw std::runtime_error("cannot start ffmpeg");
    vector<float> x; vector<float> buf(1 << 16);
    for (size_t n; (n = fread(buf.data(), sizeof(float), buf.size(), p)) > 0;) x.insert(x.end(), buf.begin(), buf.begin() + n);
#ifdef _WIN32
    const int rc = _pclose(p);
#else
    const int rc = pclose(p);
#endif
    if (rc != 0 || x.empty()) throw std::runtime_error("ffmpeg could not decode " + path);
    return x;
}
static void save(const std::string& path, const vector<float>& x) {  // 32-bit float WAV
    std::ofstream o(path, std::ios::binary); auto u32 = [&](uint32_t v) { o.write((char*)&v, 4); }; auto u16 = [&](uint16_t v) { o.write((char*)&v, 2); };
    const uint32_t bytes = uint32_t(x.size() * 4);
    o.write("RIFF", 4); u32(36 + bytes); o.write("WAVEfmt ", 8); u32(16); u16(3); u16(1); u32(44100); u32(44100 * 4); u16(4); u16(32); o.write("data", 4); u32(bytes);
    o.write((const char*)x.data(), bytes); if (!o) throw std::runtime_error("cannot write " + path);
}
static const double BANDS[][2] = {{100, 500}, {500, 1000}, {1000, 2000}, {2000, 3000}, {3000, 4500}, {4500, 6000}, {6000, 8000}, {8000, 10000}, {10000, 14000}};
static void coherences(const char* name, const Spec& M, const Spec& F) {
    printf("  %-22s", name); for (auto& b : BANDS) printf(" %5.2f", coherence(M, F, b[0], b[1])); printf("\n"); fflush(stdout);
}
static int run(const vector<std::string>& a) {
    vector<std::string> files, also; std::string plot; bool match = false, verbose = false;
    for (size_t i = 0; i < a.size(); ++i) {
        if (a[i] == "--match") match = true;
        else if (a[i] == "-v") verbose = true;
        else if (a[i] == "--track" && i + 1 < a.size()) plot = a[++i];
        else if (a[i] == "--also" && i + 2 < a.size()) { also.push_back(a[++i]); also.push_back(a[++i]); }
        else if (a[i][0] == '-' ) { files.clear(); break; }
        else files.push_back(a[i]);
    }
    if (files.size() < 2 || files.size() > 3) {
        puts("xfer_align <target> <other transfer> [out.wav] [--match] [--also in out.wav] [--track t.csv] [-v]\n"
             "Writes the other transfer on the target's time base: start, speed, drift, wow and flutter taken out.\n"
             "  --match       also bring its frequency and phase response to the target's (511 taps per second)\n"
             "  --also        a processed copy of the other transfer (same length) through the same steps\n"
             "  --track       the timing as CSV: target s, other s, speed %\n"
             "  -v            coherence after every step");
        return 2;
    }
    vector<float> m, f; std::exception_ptr err[2];
    parallel(2, [&](int i) { try { (i ? f : m) = load(files[i]); } catch (...) { err[i] = std::current_exception(); } });
    for (auto& e : err) if (e) std::rethrow_exception(e);
    printf("target %.1f s, other %.1f s\ncoherence with one response over the song, at Hz:\n  %-22s", m.size() / FS, f.size() / FS, "");
    for (auto& b : BANDS) printf(" %5.0f", b[0]); printf("\n");
    const Spec M = spectra(m); Report rep;
    auto pos = align(m, f, rep, [&](const char* s, const vector<double>& p) { if (verbose) coherences(s, M, spectra(warp(f, p))); });
    vector<float> y = warp(f, pos); Spec F = spectra(y); const double ph = meanPhase(M, F, 300, 3000), sign = std::abs(ph) > 90 ? -1 : 1;
    for (auto& v : y) v *= (float)sign;
    coherences("aligned", M, F);
    vector<vector<float>> extra; for (size_t i = 0; i < also.size(); i += 2) { extra.push_back(warp(load(also[i]), pos)); for (auto& v : extra.back()) v *= (float)sign; }
    if (match) { vector<vector<float>*> s{&y}; for (auto& e : extra) s.push_back(&e); matchResponse(m, s); coherences("response matched", M, spectra(y)); }
    // speed: the drift is what a 4 s average does, the wow what is left
    vector<double> v; for (size_t t = 0; t + 2205 < pos.size(); t += 2205) v.push_back((pos[t + 2205] - pos[t]) / 2205);
    vector<double> sl = v; smooth(sl, 20); const size_t e0 = v.size() / 20, e1 = v.size() - e0; double lo = 9, hi = 0, w = 0;
    for (size_t i = e0; i < e1; ++i) lo = std::min(lo, sl[i]), hi = std::max(hi, sl[i]), w += (v[i] - sl[i]) * (v[i] - sl[i]);
    printf("speed %+.3f %%, drifting %+.3f to %+.3f %%, wow %.3f %% rms | fit: envelope %.2f, waveform %.2f | phase %+.0f deg%s\n",
           100 * (rep.speed - 1), 100 * (lo - 1), 100 * (hi - 1), 100 * std::sqrt(w / (e1 - e0)), rep.startRho, rep.wowRho, ph, sign < 0 ? ", turned over" : "");
    // half seconds: 0-9 = correlation x 10 at 0.3-3 kHz, both responses as they are after --match
    if (match) {
        const Spec Y = spectra(y); const int n = 86; int bad = 0, all = 0; std::string line;
        for (int t = 0; t + n <= std::min(M.frames, Y.frames); t += n) {
            double x = 0, p = 1e-30, q = 1e-30;
            for (int k = 7; k < 70; ++k) for (int i = t; i < t + n; ++i) { const cf u = M.row(k)[i], z = Y.row(k)[i]; x += (u * std::conj(z)).real(); p += std::norm(u); q += std::norm(z); }
            const double r = x / std::sqrt(p * q); line += char('0' + std::clamp(int(r * 10), 0, 9)); bad += r < 0.75; ++all;
        }
        printf("per half second: %s\nunder 0.75: %.0f %%\n", line.c_str(), 100. * bad / std::max(1, all));
    }
    if (files.size() > 2) save(files[2], y);
    for (size_t i = 0; i < extra.size(); ++i) save(also[2 * i + 1], extra[i]);
    if (!plot.empty()) {
        std::ofstream o(plot); o.precision(9); o << "target_s,other_s,speed_percent\n";
        for (size_t t = 0; t + 441 < pos.size(); t += 441) o << t / FS << ',' << pos[t] / FS << ',' << 100 * ((pos[t + 441] - pos[t]) / 441 - 1) << '\n';
        if (!o) throw std::runtime_error("cannot write " + plot);
    }
    return 0;
}
int main(int argc, char** argv) {
    try { return run(vector<std::string>(argv + 1, argv + argc)); }
    catch (const std::exception& e) { fprintf(stderr, "error: %s\n", e.what()); return 1; }
}
