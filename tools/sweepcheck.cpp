// sweepcheck (phase 4.6): does the real-time L2 node follow automation without warble, and what does it cost?
// Takes the "double right" and "lead" stems of a folder (Cannonball). Runs the double against the lead:
//   1. as recorded, 2. through an automated filter sweep (resonant low-pass, 300 Hz -> 12 kHz -> 300 Hz over the song,
//   the kind of automation that changes phase over time).
// Reports per case: sum gain vs the lead per 1 s (input / RT / offline static), the "warble" = 10 ms energy of the node's
// output vs its input over active blocks (1st percentile and spread: phase-only processing should keep it at 0 dB; a
// crossfade between kernels that disagree dips it), and CPU: worker (analysis) and audio thread (convolver), in % of a core.
// Writes the swept input and outputs (+ lead) as WAVs into the output folder for listening.
// Usage: sweepcheck <stems folder> [lookaheads, default 512,2048,8192] [out folder]
#include "am/studio/rt.h"
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <sstream>
using namespace am::studio;

static Stereo sweep(const Stereo& x, int sr) {   // RBJ low-pass, Q 0.9, cutoff log-swept up then down, coefficients per sample
    Stereo y = x; const size_t n = x.size();
    for (int ch = 0; ch < 2; ++ch) { const auto& in = ch ? x.R : x.L; auto& out = ch ? y.R : y.L; double x1 = 0, x2 = 0, y1 = 0, y2 = 0;
        for (size_t i = 0; i < n; ++i) { const double u = (double)i / n, tri = u < 0.5 ? 2 * u : 2 - 2 * u, fc = 300 * std::pow(40.0, tri);
            const double w = 2 * M_PI * fc / sr, al = std::sin(w) / (2 * 0.9), c = std::cos(w), a0 = 1 + al;
            const double b0 = (1 - c) / 2 / a0, b1 = (1 - c) / a0, b2 = b0, a1 = -2 * c / a0, a2 = (1 - al) / a0;
            const double v = b0 * in[i] + b1 * x1 + b2 * x2 - a1 * y1 - a2 * y2; x2 = x1; x1 = in[i]; y2 = y1; y1 = v; out[i] = (float)v; } }
    return y;
}
static double gainDb(const Stereo& y, const Stereo& r, size_t a, size_t b) { double s = 0, o = 0; for (size_t i = a; i < b; ++i) { const double m = y.mid(i) + r.mid(i); s += m * m; o += (double)y.mid(i) * y.mid(i) + (double)r.mid(i) * r.mid(i); } return o > 1e-12 ? 10 * std::log10(s / o) : 0; }
struct Warble { double p1 = 0, sd = 0; };
static Warble warble(const Stereo& y, const Stereo& x, int sr) {
    const size_t B = (size_t)sr / 100; std::vector<double> v; double thr = 0; for (size_t i = 0; i < x.size(); ++i) thr += x.L[i] * x.L[i]; thr = 1e-3 * thr / x.size() * B;
    for (size_t b = 0; (b + 1) * B <= x.size(); ++b) { double ei = 0, eo = 0; for (size_t i = b * B; i < (b + 1) * B; ++i) { ei += x.L[i] * x.L[i] + x.R[i] * x.R[i]; eo += y.L[i] * y.L[i] + y.R[i] * y.R[i]; }
        if (ei > thr) v.push_back(10 * std::log10((eo + 1e-30) / ei)); }
    Warble w; if (v.empty()) return w; std::sort(v.begin(), v.end()); w.p1 = v[v.size() / 100]; double m = 0; for (double d : v) m += d; m /= v.size(); for (double d : v) w.sd += (d - m) * (d - m); w.sd = std::sqrt(w.sd / v.size()); return w;
}
int main(int argc, char** argv) {
    if (argc < 2) { std::fprintf(stderr, "usage: sweepcheck <folder> [512,2048,8192] [out folder]\n"); return 2; }
    std::vector<int> las{ 512, 2048, 8192 }; if (argc > 2) { las.clear(); std::stringstream ss(argv[2]); std::string t; while (std::getline(ss, t, ',')) las.push_back(std::stoi(t)); }
    const std::string outDir = argc > 3 ? argv[3] : "";
    Stereo dbl, lead; int sr = 0;
    for (auto& f : std::filesystem::directory_iterator(argv[1])) { const auto n = f.path().stem().string(); Stereo s; WavInfo wi; if (f.path().extension() != ".wav") continue;
        if (n.find("double right") != std::string::npos && readWav(f.path().string(), s, wi)) { dbl = s; sr = wi.sampleRate; }
        if (n.find("lead") != std::string::npos && readWav(f.path().string(), s, wi)) lead = s; }
    if (dbl.size() == 0 || lead.size() == 0) { std::fprintf(stderr, "need 'double right' and 'lead' WAVs\n"); return 1; }
    const size_t n = std::min(dbl.size(), lead.size()); dbl.resize(n); lead.resize(n); const double secs = (double)n / sr;
    const Stereo swept = sweep(dbl, sr);
    if (!outDir.empty()) { std::filesystem::create_directories(outDir); writeWav(outDir + "/swept double right (input).wav", swept, sr); }
    for (int c = 0; c < 2; ++c) {
        const Stereo& x = c ? swept : dbl; RtSettings base; const Stereo off = offlineNode(x, &lead, sr, base);
        std::printf("\n== %s (offline static: sum gain %+.2f dB, warble p1 %.1f dB)\n", c ? "double right through a 300 Hz - 12 kHz low-pass sweep" : "double right as recorded", gainDb(off, lead, 0, n) - gainDb(x, lead, 0, n), warble(off, x, sr).p1);
        for (int La : las) {
            RtSettings s = base; s.lookahead = La; RtNode::Stats st; const auto t0 = std::chrono::steady_clock::now();
            const Stereo y = rtRun(x, &lead, sr, s, 512, 0, &st); const double tot = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
            const Warble w = warble(y, x, sr);
            std::printf("  La %5d: sum gain %+.2f dB | warble p1 %+.1f dB, sd %.2f dB | CPU worker %.1f %%, audio thread %.1f %% of a core\n", La, gainDb(y, lead, 0, n) - gainDb(x, lead, 0, n), w.p1, w.sd, 100 * st.workS / secs, 100 * (tot - st.workS) / secs);
            std::printf("    per second, gain vs lead  in / RT / static:");
            for (size_t a = 0; a + (size_t)sr <= n; a += (size_t)sr) { const double g0 = gainDb(x, lead, a, a + sr); std::printf(" %+.1f/%+.1f/%+.1f", g0, gainDb(y, lead, a, a + sr) - g0 + g0, gainDb(off, lead, a, a + sr)); }
            std::printf("\n");
            if (!outDir.empty()) { Stereo m = y; m.add(lead); writeWav(outDir + "/" + (c ? "swept" : "recorded") + " RT La" + std::to_string(La) + " (double + lead).wav", m, sr); }
        }
    }
    return 0;
}
