// Phase 4.5: the real-time L2 estimator (RtNode) run block by block: passthrough, causality (nothing beyond q + La is
// read), bounded window (bit-identical output however playback got there), known delay and L/R phase recovered
// about as well as the offline (whole-song) result, silence gate.
// Phase 4.6: worker threads (random delays) + a reference arriving a block late give the same bits as the inline run;
// a reference later than the worker budget is counted; RtStream (the plugin's stream): same bits through the stream,
// a loop has no gap (the old node drains), a locate converges to the same output.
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
    {   // 8. (4.6) worker threads with random delays + the reference one block late == inline, reference on time (bit-exact)
        const Stereo y0 = rtRun(node, &ref, sr, s); int late = 0;
        RtWorkerPool pool(2); std::mt19937 rng(7); std::mutex rm; pool.jitter = [&] { int us; { std::lock_guard<std::mutex> g(rm); us = (int)(rng() % 4000); } std::this_thread::sleep_for(std::chrono::microseconds(us)); };
        const Stereo y1 = rtRun(node, &ref, sr, s, 512, 0, nullptr, 512, &pool, &late);
        char msg[200]; std::snprintf(msg, sizeof msg, "workers (random delays) + reference 1 block late: bit-identical to inline (render analysed %d segments itself, ref late %d)", late % 1000, late / 1000);
        check(maxDiff(y0, y1) == 0.0 && late / 1000 == 0, msg);
        const Stereo y2 = rtRun(node, &ref, sr, s, 512, 0, nullptr, 2048, nullptr, &late);
        std::snprintf(msg, sizeof msg, "reference later than the budget: counted (%d segments), output still defined", late / 1000); check(late / 1000 > 0 && maxDiff(y2, y0) > 0, msg);
    }
    {   // 9. (4.6) RtStream: same bits as rtRun; a loop has no gap; a locate converges
        struct VecRef : RtRefSource { const Stereo* x; int64_t e = 0; int64_t begin() const override { return 0; } int64_t end() const override { return e; }
            void read(int64_t p, int n, float* L, float* R) const override { for (int i = 0; i < n; ++i) { const int64_t k = p + i; L[i] = k < (int64_t)x->size() ? x->L[(size_t)k] : 0.f; R[i] = k < (int64_t)x->size() ? x->R[(size_t)k] : 0.f; } } };
        const int blk = 512; RtStream rs; rs.prepare(sr, s, true, blk, nullptr); const int La = rs.latency(); VecRef vr; vr.x = &ref;
        auto host = [&](const std::vector<int64_t>& posSeq, Stereo& in, Stereo& out) {   // host blocks at the given song positions; the ref lags 1 block
            in = Stereo(posSeq.size() * blk); out = in; std::vector<float> l(blk), r(blk), oL(blk), oR(blk);
            for (size_t b = 0; b < posSeq.size(); ++b) { const int64_t p = posSeq[b]; for (int i = 0; i < blk; ++i) { const int64_t k = p + i; l[(size_t)i] = k < (int64_t)node.size() ? node.L[(size_t)k] : 0.f; r[(size_t)i] = k < (int64_t)node.size() ? node.R[(size_t)k] : 0.f; }
                vr.e = p; rs.process(p, l.data(), r.data(), oL.data(), oR.data(), blk, &vr);
                for (int i = 0; i < blk; ++i) { in.L[b * blk + i] = l[(size_t)i]; in.R[b * blk + i] = r[(size_t)i]; out.L[b * blk + i] = oL[(size_t)i]; out.R[b * blk + i] = oR[(size_t)i]; } } };
        std::vector<int64_t> lin; for (int64_t p = 0; p + blk <= (int64_t)n; p += blk) lin.push_back(p);
        Stereo in, out; host(lin, in, out); const Stereo y0 = rtRun(node, &ref, sr, s);
        double d = 0; for (size_t q = 0; q + La < out.size(); ++q) d = std::max({ d, (double)std::abs(out.L[q + La] - y0.L[q]), (double)std::abs(out.R[q + La] - y0.R[q]) });
        check(d == 0.0, "RtStream (reference 1 block late): bit-identical to rtRun");
        // loop 2 s -> 4 s three times: no gap at the loop points (output / delayed input, per 10 ms, where the input is loud)
        std::vector<int64_t> lp; for (int k = 0; k < 3; ++k) for (int64_t p = 2 * sr / blk * blk; p < 4 * sr / blk * blk; p += blk) lp.push_back(p);
        const size_t B = 441; size_t wb = 0;
        std::vector<size_t> jumpsAt; for (size_t k = 1; k < 3; ++k) jumpsAt.push_back(k * (lp.size() / 3) * blk);   // host samples of the loop points
        auto dip = [&](double& worst) { worst = 99; for (size_t b = (size_t)(sr / 2) / B; b + 1 < (out.size() - La) / B; ++b) {
            bool nearJump = jumpsAt.empty(); for (size_t J : jumpsAt) nearJump |= b * B + 2205 > J && b * B < J + 2205; if (!nearJump) continue; double ei = 0, eo = 0; for (size_t i = b * B; i < (b + 1) * B; ++i) { ei += in.L[i] * in.L[i]; eo += out.L[i + La] * out.L[i + La]; }
            if (ei > 1e-4 * B) { const double v = 10 * std::log10((eo + 1e-30) / ei); if (v < worst) { worst = v; wb = b; } } } };
        host(lp, in, out); double worst; dip(worst);
        char msg[160]; std::snprintf(msg, sizeof msg, "loop (3 passes, %d jumps): no gap at the loop points, worst 10 ms output vs input within 50 ms of them %.1f dB", rs.jumps, worst); check(rs.jumps >= 3 && worst > -3, msg);
        // locate to 1 s, play on: from 4 s on, the same bits as the linear run
        std::vector<int64_t> lc; for (int64_t p = sr / blk * blk; p + blk <= (int64_t)n; p += blk) lc.push_back(p);
        host(lc, in, out); d = 0; const size_t off = (size_t)lc[0]; for (size_t q = 3 * (size_t)sr; q + La < out.size(); ++q) d = std::max(d, (double)std::abs(out.L[q + La] - y0.L[q + off]));
        check(d == 0.0, "RtStream locate: bit-identical to the linear run once the windows refill");
    }
    std::printf(fails ? "\n%d FAILED\n" : "\nall passed\n", fails);
    return fails ? 1 : 0;
}
