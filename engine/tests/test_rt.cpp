// Phase 4.5: the real-time L2 estimator (RtNode) run block by block: passthrough, causality (nothing beyond q + La is
// read), bounded window (bit-identical output however playback got there), known delay and L/R phase recovered
// about as well as the offline (whole-song) result, silence gate.
#include "am/studio/rt.h"
#include <cstdio>
#include <random>
using namespace am::studio;

static int fails = 0;
static void check(bool ok, const char* what) { std::printf("%s  %s\n", ok ? "ok  " : "FAIL", what); if (!ok) ++fails; }
static std::vector<float> pinkish(size_t n, int seed) {   // noise with a vocal-ish tilt and syllable envelope
    std::mt19937 r(seed); std::normal_distribution<double> g(0, 0.2); std::vector<float> v(n); double lp = 0;
    for (size_t i = 0; i < n; ++i) { lp = 0.97 * lp + 0.03 * g(r); v[i] = (float)(lp * 4 * (0.6 + 0.4 * std::sin(2 * M_PI * 3.0 * i / 44100.0))); }
    return v;
}
static std::vector<float> delayed(const std::vector<float>& x, double d) { std::vector<float> y(x.size(), 0.f); for (size_t i = 0; i < x.size(); ++i) { const double p = i - d; if (p >= 0) y[i] = sampleAt(x, p); } return y; }
static Stereo st(const std::vector<float>& l, const std::vector<float>& r) { Stereo s(l.size()); s.L = l; s.R = r; return s; }
static double maxDiff(const Stereo& a, const Stereo& b, size_t from = 0, size_t to = SIZE_MAX) { double d = 0; for (size_t i = from; i < std::min({ a.size(), b.size(), to }); ++i) d = std::max({ d, (double)std::abs(a.L[i] - b.L[i]), (double)std::abs(a.R[i] - b.R[i]) }); return d; }
static double sumGainDb(const Stereo& y, const Stereo& x, const Stereo& r) { double a = 0, b = 0; for (size_t i = 0; i < y.size(); ++i) { const double m = y.mid(i) + r.mid(i), o = x.mid(i) + r.mid(i); a += m * m; b += o * o; } return 10 * std::log10(a / b); }

int main() {
    const int sr = 44100; const size_t n = (size_t)sr * 8; const auto a = pinkish(n, 1);
    const Stereo ref = st(a, a), node = st(delayed(a, 132), delayed(a, 132));                 // node = ref 3 ms late
    const Stereo wide = st(a, delayed(a, 26.5));                                              // L/R 0.6 ms apart: cancels near 830 Hz
    RtSettings s;
    {   // 1. nothing to correct: identical mono node and reference, and a mono node without a reference
        check(maxDiff(rtRun(ref, &ref, sr, s), ref) == 0.0, "passthrough: a mono node identical to its reference is untouched (bit-exact)");
        check(maxDiff(rtRun(ref, nullptr, sr, s), ref) == 0.0, "passthrough: a mono node without a reference is untouched (bit-exact)");
    }
    {   // 2. causality: change everything after Q + La; the output up to Q must not move
        for (int La : { 512, 2048 }) { RtSettings c = s; c.lookahead = La; const size_t Q = (size_t)sr * 5;
            Stereo x2 = wide, r2 = node; std::mt19937 g(7); std::normal_distribution<double> nz(0, 0.3);
            for (size_t i = Q + (size_t)La + 1; i < n; ++i) { x2.L[i] = (float)nz(g); x2.R[i] = (float)nz(g); r2.L[i] = r2.R[i] = (float)nz(g); }
            const Stereo y1 = rtRun(wide, &node, sr, c), y2 = rtRun(x2, &r2, sr, c);
            char msg[128]; std::snprintf(msg, sizeof msg, "causality (La %d): output up to q depends only on samples <= q + La", La);
            check(maxDiff(y1, y2, 0, Q + 1) == 0.0 && maxDiff(y1, y2, Q + (size_t)La + 1) > 0, msg); }
    }
    {   // 3. bounded window: start playback at 2 s; from 2 + 3 s on, the output is bit-identical to playing from 0
        const int64_t S = 2 * sr; const Stereo y0 = rtRun(node, &ref, sr, s), yS = rtRun(node, &ref, sr, s, 512, S);
        Stereo w0 = rtRun(wide, nullptr, sr, s), wS = rtRun(wide, nullptr, sr, s, 512, S);
        check(maxDiff(y0, yS, (size_t)S + 3 * sr) == 0.0 && maxDiff(w0, wS, (size_t)S + 3 * sr) == 0.0, "bounded window: the same output however playback got there (locate)");
    }
    {   // 4. alignment: a 3 ms late copy is pulled back about as well as the whole-song offline solve
        RtSettings c = s; c.repair = false; const double off = sumGainDb(offlineNode(node, &ref, sr, c), node, ref);
        for (int La : { 512, 2048, 8192 }) { c.lookahead = La; const double g = sumGainDb(rtRun(node, &ref, sr, c), node, ref);
            char msg[160]; std::snprintf(msg, sizeof msg, "alignment (La %d): sum gain vs reference %+.2f dB (offline %+.2f)", La, g, off); check(g > 1.0 && g > off - 0.5, msg); }
    }
    {   // 5. L/R repair: the 0.6 ms L/R offset is repaired about as well as offline
        RtSettings c = s; c.align = false; const double before = twotrack::detail::wholeMonoLossDb(wide), off = twotrack::detail::wholeMonoLossDb(offlineNode(wide, nullptr, sr, c));
        for (int La : { 512, 2048, 8192 }) { c.lookahead = La; const double rtv = twotrack::detail::wholeMonoLossDb(rtRun(wide, nullptr, sr, c));
            char msg[160]; std::snprintf(msg, sizeof msg, "repair (La %d): mono loss %.2f -> %.2f dB (offline %.2f)", La, before, rtv, off); check(rtv > before + 0.5 && std::abs(rtv - off) < 0.5, msg); }
    }
    {   // 6. silence gate: a stretch below -60 dBFS passes untouched (dry), even with an L/R problem in it
        Stereo q = wide; const size_t g0 = (size_t)sr * 3, g1 = (size_t)sr * 5; for (size_t i = g0; i < g1; ++i) { q.L[i] *= 1e-4f; q.R[i] *= 1e-4f; }
        const Stereo y = rtRun(q, nullptr, sr, s); check(maxDiff(y, q, g0 + 2 * 882, g1 - 2 * 882) == 0.0 && maxDiff(y, q) > 1e-3, "silence gate: closed blocks pass dry, open ones are processed");
    }
    {   // 7. Main level match (streaming): a steady 2 dB drop is restored to within 0.1 dB
        Stereo u = st(a, a), y = u; y.scale((float)dbToGain(-2)); RtLevelReport lr; rtLevelMatch(u, y, sr, 2048, 2.0, GateSettings{}, &lr);
        check(std::abs(lr.meanDb - 2) < 0.1 && lr.maxDb - lr.minDb < 0.1, "Main level (streaming): a steady -2 dB change is restored");
    }
    std::printf(fails ? "\n%d FAILED\n" : "\nall passed\n", fails);
    return fails ? 1 : 0;
}
