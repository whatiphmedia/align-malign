// rtcheck (phase 4.5): the real-time L2 estimator (RtNode, fed in 512-sample host blocks) against the offline graph result
// on a folder of stems. The stem whose name contains "lead" is the reference of every other stem, except names containing
// "beat" (repair only). Per lookahead preset: per node mono loss, sum gain vs the reference, and how closely the real-time
// output nulls against the offline one; then the mix with the Main level match.
// Usage: rtcheck <folder of WAVs> [lookaheads, default 512,2048,8192] [window s, default 0.5]
#include "am/studio/rt.h"
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <sstream>
using namespace am::studio;

static double e(const Stereo& x) { return x.energy(); }
static Stereo sub(const Stereo& a, const Stereo& b) { Stereo d = a; for (size_t i = 0; i < d.size(); ++i) { d.L[i] -= b.L[i]; d.R[i] -= b.R[i]; } return d; }
static double db(double a, double b) { return 10 * std::log10((a + 1e-30) / (b + 1e-30)); }
static double sumE(const Stereo& y, const Stereo& r) { double s = 0; for (size_t i = 0; i < y.size(); ++i) { const double m = 0.5 * ((double)y.L[i] + y.R[i]) + 0.5 * ((double)r.L[i] + r.R[i]); s += m * m; } return s; }

int main(int argc, char** argv) {
    if (argc < 2) { std::fprintf(stderr, "usage: rtcheck <folder> [512,2048,8192] [0.5]\n"); return 2; }
    std::vector<int> las{ 512, 2048, 8192 }; if (argc > 2) { las.clear(); std::stringstream ss(argv[2]); std::string t; while (std::getline(ss, t, ',')) las.push_back(std::stoi(t)); }
    const double win = argc > 3 ? std::atof(argv[3]) : 0;
    std::vector<std::string> files; for (auto& f : std::filesystem::directory_iterator(argv[1])) if (f.path().extension() == ".wav") files.push_back(f.path().string());
    std::sort(files.begin(), files.end());
    std::vector<Stereo> x; std::vector<std::string> nm; int sr = 0, lead = -1;
    for (auto& f : files) { Stereo s; WavInfo wi; if (!readWav(f, s, wi)) continue; if (!sr) sr = wi.sampleRate; std::string n = std::filesystem::path(f).stem().string();
        if (n.rfind("cannon test for phase 4-6 ", 0) == 0) n = n.substr(26); if (n.find("lead") != std::string::npos) lead = (int)x.size(); nm.push_back(n); x.push_back(std::move(s)); }
    if (x.empty() || lead < 0) { std::fprintf(stderr, "need WAVs incl. a lead\n"); return 1; }
    size_t n = 0; for (auto& s : x) n = std::max(n, s.size()); for (auto& s : x) s.resize(n);
    auto refOf = [&](size_t i) -> const Stereo* { return ((int)i == lead || nm[i].find("beat") != std::string::npos) ? nullptr : &x[(size_t)lead]; };

    // offline graph result
    RtSettings base; if (win > 0) base.windowS = win; std::vector<Stereo> off(x.size()); Stereo unproc(n), mixOff(n);
    auto t0 = std::chrono::steady_clock::now();
    for (size_t i = 0; i < x.size(); ++i) { off[i] = offlineNode(x[i], refOf(i), sr, base); unproc.add(x[i]); mixOff.add(off[i]); }
    MainOptions mo; MainReport mr; const Stereo mainOff = processMain(mixOff, Stereo(), unproc, sr, mo, false, &mr);
    std::printf("%d Hz, %.2f s, window %.1f s; offline graph %.1f s\n", sr, n / (double)sr, base.windowS, std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count());
    std::printf("columns: mono loss in -> offline / RT | sum gain vs lead offline / RT | change offline | RT-offline residual (dB re output, re change)\n");
    for (int La : las) {
        RtSettings s = base; s.lookahead = La; Stereo mixRt(n); t0 = std::chrono::steady_clock::now();
        std::printf("\n-- lookahead %d (%.1f ms)\n", La, La * 1000.0 / sr);
        for (size_t i = 0; i < x.size(); ++i) {
            RtNode::Stats st; const Stereo y = rtRun(x[i], refOf(i), sr, s, 512, 0, &st); mixRt.add(y);
            const Stereo* r = refOf(i); const Stereo d = sub(y, off[i]), ch = sub(off[i], x[i]);
            std::printf("  %-14s %6.2f -> %6.2f / %6.2f | ", nm[i].c_str(), twotrack::detail::wholeMonoLossDb(x[i]), twotrack::detail::wholeMonoLossDb(off[i]), twotrack::detail::wholeMonoLossDb(y));
            if (r) std::printf("%+6.2f / %+6.2f | ", db(sumE(off[i], *r), sumE(x[i], *r)), db(sumE(y, *r), sumE(x[i], *r))); else std::printf("     -  /     -  | ");
            std::printf("%6.1f | %6.1f, %6.1f  (frames %d, max theta %.0f, max repair %.0f deg)\n", db(e(ch), e(off[i])), db(e(d), e(off[i])), db(e(d), e(ch)), st.framesActive, st.maxAbsThetaDeg, st.maxAbsRepairDeg);
        }
        RtLevelReport lr; const Stereo mainRt = rtLevelMatch(unproc, mixRt, sr, La, 2.0, GateSettings{}, &lr);
        std::printf("  mix: mono loss %.2f -> offline %.2f / RT %.2f; Main level offline %+.2f dB, RT mean %+.2f (%+.2f..%+.2f); RT-offline residual %.1f dB  [%.1f s]\n",
            twotrack::detail::wholeMonoLossDb(unproc), twotrack::detail::wholeMonoLossDb(mainOff), twotrack::detail::wholeMonoLossDb(mainRt), mr.levelDb, lr.meanDb, lr.minDb, lr.maxDb,
            db(e(sub(mainRt, mainOff)), e(mainOff)), std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count());
    }
    return 0;
}
