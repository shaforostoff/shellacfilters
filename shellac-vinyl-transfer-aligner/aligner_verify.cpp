// A made-up performance, and a second transfer of it with a known timing: 70 s, 4 % off speed, a drift of 1.5 % on top
// over the song; then 170 s whose speed falls by 5 % (met in Di Sarli's Don Juan, 1955). Both with 0.2 % wow at 1.3 Hz, a quarter-cycle phase shift, another response and its own noise. The track
// must come back to a fraction of a sample, but for the constant delay that the response itself has.
#include "aligner.h"
#include <cstdio>
#include <random>
using namespace xfer;

static bool check(double seconds, double speed, double drift) {
    const int n = int(seconds * FS); std::mt19937 rng(1); std::normal_distribution<float> gs; std::uniform_real_distribution<double> un;
    vector<float> a(n);  // the recording: notes with their attack noise
    for (double at = 0.3; at < seconds - 1; at += 0.12 + 0.35 * un(rng)) {
        const double f0 = 110 * std::pow(2, int(un(rng) * 36) / 12.), g = 0.02 + 0.1 * un(rng), len = 0.2 + 0.5 * un(rng);
        float z1 = 0, z2 = 0;
        for (int i = 0; i < 3000; ++i) { const float w = gs(rng); a[int(at * FS) + i] += float(0.3 * g * std::exp(-i / 700.)) * (w - z2); z2 = z1; z1 = w; }
        for (int h = 1; h * f0 < 9500 && h < 40; ++h) {
            const double p0 = 2 * PI * un(rng), w = 2 * PI * h * f0 * (1 + 0.0004 * h) / FS, d = 1 / ((0.05 + 0.3 / h) * FS);
            for (int i = 0; i < int(len * FS) && int(at * FS) + i < n; ++i) {
                const double e = g / h * std::min(1., i / 100.) * std::exp(-i * d); a[int(at * FS) + i] += float(e * std::cos(w * i + p0));
            }
        }
    }
    vector<float> q(n);  // a quarter cycle on
    { const FFT fft(pow2(n)); vector<cd> z(fft.size()); for (int i = 0; i < n; ++i) z[i] = a[i];
      fft.run(z.data()); for (int k = 0; k < fft.size(); ++k) z[k] *= cd(0, k < fft.size() / 2 ? -1 : 1);
      fft.run(z.data(), true); for (int i = 0; i < n; ++i) q[i] = float(z[i].real() / fft.size()); }
    // f = the recording at truth^-1; made by sampling at u(t), and u is what align() should invert
    auto src = [&](double t) { const double x = t / FS; return 8000 + speed * t + drift * t * t / (2. * n) + 0.002 * FS / (2 * PI * 1.3) * std::sin(2 * PI * 1.3 * x); };
    vector<double> inv(size_t(src(n)) + 1); { double t = 0; for (size_t i = 0; i < inv.size(); ++i) { for (int k = 0; k < 20; ++k) t += (double(i) - src(t)) / (speed + drift / 2); inv[i] = t; } }
    vector<float> f = warp(q, inv); float z = 0; for (auto& v : f) { z += 0.35f * (v - z); v = z + 0.004f * gs(rng); }
    vector<float> m = a; for (auto& v : m) v += 0.003f * gs(rng);
    Report rep; const vector<double> pos = align(m, f, rep); vector<double> e;
    int skipped = 0;
    for (int t = int(2 * FS); t < int((seconds - 2) * FS); t += 441) {  // where nothing sounds there is no timing to find
        double p = 0; for (int k = -1500; k < 1500; ++k) p += a[t + k] * a[t + k] / 3000;
        if (p > 3e-5) e.push_back(pos[t] - src(t)); else ++skipped;
    }
    vector<double> s = e; std::sort(s.begin(), s.end()); const double mid = s[s.size() / 2];
    for (size_t i = 0; i < e.size(); ++i) s[i] = std::abs(e[i] - mid);
    std::sort(s.begin(), s.end()); const double half = s[s.size() / 2], most = s[s.size() * 95 / 100], worst = s.back();  // the worst are in decays
    vector<float> y = warp(f, pos); matchResponse(m, {&y}); const double c = coherence(spectra(m), spectra(y), 1000, 4500);
    printf("%zu points, %d in gaps left out: timing within %.2f samples for half, %.2f for 95 %%, %.1f at worst, constant part %.2f; coherence 1-4.5 kHz %.3f; speed %+.3f %%\n",
           e.size(), skipped, half, most, worst, mid, c, 100 * (rep.speed - 1));
    const bool ok = half < 0.5 && most < 4 && worst < 40 && std::abs(mid) < 12 && c > 0.85 && std::abs(rep.speed - (speed + drift / 2)) < 1e-4; puts(ok ? "OK" : "FAILED"); return ok;
}
int main() { const bool a = check(70, 1.04, 0.015), b = check(170, 1, -0.05); return !(a && b); }
