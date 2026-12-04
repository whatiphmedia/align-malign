// twotrack: Auto Malign 2-track mode from the command line (a finished L/R mix).
//   twotrack <mix.wav> [--headroom] [--mono] [--out prefix]
//            [--hi Hz] [--slope deg/oct] [--rounds n]              headroom options
//            [--maxipd deg] [--amount 0..1] [--fold Hz] [--foldside 0..1] [--coh x]   mono options
// With neither --headroom nor --mono, both run (mono repair first, then headroom on the repaired mix).
// Writes <prefix>_headroom.wav / _mono.wav / _both.wav and, for mono, the mono fold-downs <prefix>_monosum_before/after.wav.
//   twotrack --compare <before.wav> <after.wav>   phase check of any processor or chain (e.g. a bounce before and after your limiter)
//   twotrack <mix.wav> --simulate                 the same check through built-in clippers and limiters (+6 dB drive), with controls
//   --guard trim|envelope|auto|off [--maxtrim dB] the peak guard (default auto, 0.5 dB)
#include "am/studio/twotrack.h"
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
using namespace am::studio;
using namespace am::studio::twotrack;

static void printPeaks(const char* label, const PeakStats& p) {
    std::printf("  %-7s peak %6.2f dBFS  rms %6.2f  crest %5.2f dB  block peaks p99 %6.2f p99.9 %6.2f  limiter work (+6 dB) %5.2f dB\n",
                label, p.peakDb, p.rmsDb, p.crestDb, p.p99Db, p.p999Db, p.work6Db);
}
// ---------------------------------------------------------------- built-in processors for --simulate (offline)
static Biquad peaking(double f, double sr, double dB, double Q) {
    Biquad q; const double A = std::pow(10.0, dB / 40), w = 2 * M_PI * f / sr, al = std::sin(w) / (2 * Q), c = std::cos(w), a0 = 1 + al / A;
    q.b0 = (1 + al * A) / a0; q.b1 = -2 * c / a0; q.b2 = (1 - al * A) / a0; q.a1 = -2 * c / a0; q.a2 = (1 - al / A) / a0; return q;
}
static std::vector<float> lr4(const std::vector<float>& x, double f, double sr, bool high) {
    std::vector<float> y = x; for (int i = 0; i < 2; ++i) { auto q = Biquad::make(high ? 1 : 0, f, sr); q.apply(y); } return y;
}
// lookahead brickwall: per-sample need, min filter + average over the lookahead, slow release; output delayed by the lookahead
static std::vector<float> limiterGain(const std::vector<float>& level, double ceil, int sr, double lookMs = 1.5, double relMs = 80) {
    const size_t n = level.size(); const long W = std::max(1L, (long)(lookMs / 1000 * sr));
    std::vector<float> need(n); for (size_t i = 0; i < n; ++i) need[i] = level[i] > ceil ? (float)(ceil / level[i]) : 1.f;
    Stereo a(n), b(n); a.L = need; a.R = need; b.L.assign(n, 1.f); b.R.assign(n, 1.f);
    // reuse the guard's min + average construction: g <= need everywhere
    std::vector<float> mn(n); { std::vector<size_t> dq(n); size_t h = 0, t = 0;
        for (long i = 0; i < (long)n + W; ++i) { if (i < (long)n) { while (t > h && need[dq[t - 1]] >= need[(size_t)i]) --t; dq[t++] = (size_t)i; }
            const long o = i - W; if (o < 0) continue; while ((long)dq[h] < o - W) ++h; mn[(size_t)o] = need[dq[h]]; } }
    std::vector<double> ps(n + 1, 0.0); for (size_t i = 0; i < n; ++i) ps[i + 1] = ps[i] + mn[i];
    std::vector<float> g(n); const double ar = std::exp(-1.0 / (relMs / 1000 * sr)); double prev = 1;
    for (size_t i = 0; i < n; ++i) {
        const long lo = std::max(0L, (long)i - W), hi = std::min((long)n - 1, (long)i + W);
        const double s = std::min((double)need[i], (ps[(size_t)hi + 1] - ps[(size_t)lo]) / (double)(hi - lo + 1));
        prev = std::min(s, prev * ar + (1 - ar)); g[i] = (float)prev;
    }
    return g;
}
static Stereo delayed(const Stereo& x, size_t d) { Stereo y(x.size()); for (size_t i = d; i < x.size(); ++i) { y.L[i] = x.L[i - d]; y.R[i] = x.R[i - d]; } return y; }
enum class Link { Linked, Unlinked, MS };
static Stereo limit(const Stereo& x, double ceil, int sr, Link link) {
    const size_t n = x.size(); Stereo y = x;
    if (link == Link::MS) {
        std::vector<float> M(n), S(n), lm(n), ls(n); for (size_t i = 0; i < n; ++i) { M[i] = 0.5f * (x.L[i] + x.R[i]); S[i] = 0.5f * (x.L[i] - x.R[i]); lm[i] = std::abs(M[i]); ls[i] = std::abs(S[i]); }
        auto gm = limiterGain(lm, ceil * 0.75, sr), gs = limiterGain(ls, ceil * 0.25, sr);
        for (size_t i = 0; i < n; ++i) { const float m = M[i] * gm[i], s = S[i] * gs[i]; y.L[i] = m + s; y.R[i] = m - s; }
    } else if (link == Link::Linked) {
        std::vector<float> lv(n); for (size_t i = 0; i < n; ++i) lv[i] = std::max(std::abs(x.L[i]), std::abs(x.R[i]));
        auto g = limiterGain(lv, ceil, sr); for (size_t i = 0; i < n; ++i) { y.L[i] *= g[i]; y.R[i] *= g[i]; }
    } else {
        std::vector<float> l(n), r(n); for (size_t i = 0; i < n; ++i) { l[i] = std::abs(x.L[i]); r[i] = std::abs(x.R[i]); }
        auto gl = limiterGain(l, ceil, sr), gr = limiterGain(r, ceil, sr); for (size_t i = 0; i < n; ++i) { y.L[i] *= gl[i]; y.R[i] *= gr[i]; }
    }
    return delayed(y, (size_t)(0.0015 * sr));   // lookahead latency
}
static Stereo multiband(const Stereo& x, double ceil, int sr, bool limitBands) {   // LR4 at 200 Hz and 4 kHz, sum stays all-pass
    Stereo lo(x.size()), mid(x.size()), hi(x.size());
    for (int ch = 0; ch < 2; ++ch) {
        const auto& v = ch ? x.R : x.L; auto l = lr4(v, 200, sr, false), rest = lr4(v, 200, sr, true);
        auto lAp = lr4(l, 4000, sr, false), lAp2 = lr4(l, 4000, sr, true); for (size_t i = 0; i < l.size(); ++i) l[i] = lAp[i] + lAp2[i];   // phase-match the low band
        auto m = lr4(rest, 4000, sr, false), h = lr4(rest, 4000, sr, true);
        (ch ? lo.R : lo.L) = l; (ch ? mid.R : mid.L) = m; (ch ? hi.R : hi.L) = h;
    }
    if (limitBands) { lo = limit(lo, ceil * 0.6, sr, Link::Linked); mid = limit(mid, ceil * 0.5, sr, Link::Linked); hi = limit(hi, ceil * 0.3, sr, Link::Linked); }
    Stereo y = lo; y.add(mid); y.add(hi);
    return limitBands ? limit(y, ceil, sr, Link::Linked) : y;
}
static void printCompare(const char* name, const PhaseCompare& c) {
    if (!c.error.empty()) { std::printf("  %-26s %s\n", name, c.error.c_str()); return; }
    std::printf("  %-26s latency %6.2f ms | max phase %5.1f deg | coherence %.3f", name, c.latencyMs, c.maxPhaseDeg, c.meanCoherence);
    if (c.stereo) std::printf(" | max L/R phase move %5.1f deg", c.maxIpdShiftDeg);
    std::printf("\n      phase:"); for (double f : { 50.0, 100.0, 200.0, 500.0, 1000.0, 4000.0, 10000.0 }) { const PhaseBand* b = nullptr; for (auto& q : c.bands) if (!b || std::abs(std::log(q.hz / f)) < std::abs(std::log(b->hz / f))) b = &q; std::printf(" %5.0fHz %6.1f", b->hz, b->phaseDeg); }
    std::printf("\n      gain: "); for (double f : { 50.0, 100.0, 200.0, 500.0, 1000.0, 4000.0, 10000.0 }) { const PhaseBand* b = nullptr; for (auto& q : c.bands) if (!b || std::abs(std::log(q.hz / f)) < std::abs(std::log(b->hz / f))) b = &q; std::printf(" %5.0fHz %+6.2f", b->hz, b->gainDb); }
    if (c.stereo) { std::printf("\n      L/R move:"); for (double f : { 50.0, 100.0, 200.0, 500.0, 1000.0, 4000.0, 10000.0 }) { const PhaseBand* b = nullptr; for (auto& q : c.bands) if (!b || std::abs(std::log(q.hz / f)) < std::abs(std::log(b->hz / f))) b = &q; std::printf(" %5.0fHz %5.1f", b->hz, b->ipdShiftDeg); } }
    std::printf("\n");
}
static Stereo monoSum(const Stereo& x) { Stereo m(x.size()); for (size_t i = 0; i < x.size(); ++i) m.L[i] = m.R[i] = 0.5f * (x.L[i] + x.R[i]); return m; }

int main(int argc, char** argv) {
    if (argc < 2) { std::fprintf(stderr, "usage: twotrack <mix.wav> [--headroom] [--mono] [--out prefix] [--hi Hz] [--slope deg] [--rounds n] [--maxipd deg] [--amount x] [--fold Hz] [--coh x]\n"); return 2; }
    if (!std::strcmp(argv[1], "--compare")) {
        if (argc < 4) { std::fprintf(stderr, "usage: twotrack --compare before.wav after.wav\n"); return 2; }
        Stereo a, b; WavInfo ia, ib;
        if (!readWav(argv[2], a, ia) || !readWav(argv[3], b, ib)) { std::fprintf(stderr, "%s%s\n", ia.error.c_str(), ib.error.c_str()); return 1; }
        if (ia.sampleRate != ib.sampleRate) { std::fprintf(stderr, "sample rates differ (%d vs %d)\n", ia.sampleRate, ib.sampleRate); return 1; }
        auto c = comparePhase(a, b, ia.sampleRate); printCompare("before -> after", c);
        std::printf("  all bands (Hz, gain dB, phase deg, coherence%s):\n", c.stereo ? ", L/R move deg" : "");
        for (auto& q : c.bands) if (q.weight > 1e-5) { std::printf("    %7.0f %+6.2f %7.1f  %.3f", q.hz, q.gainDb, q.phaseDeg, q.coherence); if (c.stereo) std::printf("  %5.1f", q.ipdShiftDeg); std::printf("\n"); }
        return 0;
    }
    HeadroomSettings hs; MonoSettings ms; bool doH = false, doM = false, doSim = false; std::string out = "twotrack";
    for (int i = 2; i < argc; ++i) {
        auto is = [&](const char* k) { return !std::strcmp(argv[i], k) && i + 1 < argc; };
        if (!std::strcmp(argv[i], "--headroom")) doH = true;
        else if (!std::strcmp(argv[i], "--mono")) doM = true;
        else if (is("--out")) out = argv[++i];
        else if (is("--hi")) hs.hiHz = std::atof(argv[++i]);
        else if (is("--slope")) hs.maxSlopeDegPerOct = std::atof(argv[++i]);
        else if (is("--rounds")) hs.rounds = std::atoi(argv[++i]);
        else if (is("--maxipd")) ms.maxIpdDeg = std::atof(argv[++i]);
        else if (is("--amount")) ms.amount = std::atof(argv[++i]);
        else if (is("--fold")) ms.foldHz = std::atof(argv[++i]);
        else if (is("--foldside")) ms.foldSide = std::atof(argv[++i]);
        else if (is("--coh")) ms.minCoherence = std::atof(argv[++i]);
        else if (!std::strcmp(argv[i], "--simulate")) doSim = true;
        else if (is("--guard")) { const std::string g = argv[++i]; const GuardMode m = g == "off" ? GuardMode::Off : g == "trim" ? GuardMode::Trim : g == "envelope" ? GuardMode::Envelope : GuardMode::Auto; hs.guard.mode = ms.guard.mode = m; }
        else if (is("--maxtrim")) hs.guard.maxTrimDb = ms.guard.maxTrimDb = std::atof(argv[++i]);
        else { std::fprintf(stderr, "unknown option %s\n", argv[i]); return 2; }
    }
    if (!doH && !doM && !doSim) doH = doM = true;
    Stereo x; WavInfo info;
    if (!readWav(argv[1], x, info)) { std::fprintf(stderr, "%s\n", info.error.c_str()); return 1; }
    const int sr = info.sampleRate;
    std::printf("%s: %d Hz, %d ch, %.1f s\n", argv[1], sr, info.channels, (double)x.size() / sr);
    if (doSim) {
        float pk = x.peak(); const double ceil = pk; Stereo drv = x; drv.scale(2.f);   // +6 dB into a ceiling at the input's peak
        std::printf("phase check through built-in processors (+6 dB drive into %.2f dBFS); controls first:\n", gainToDb(ceil));
        printCompare("control: pure delay 64 smp", comparePhase(drv, delayed(drv, 64), sr));
        { Stereo e = drv; auto q1 = peaking(100, sr, 6, 1), q2 = q1; q1.apply(e.L); q2.apply(e.R); printCompare("control: bell +6 dB 100 Hz", comparePhase(drv, e, sr)); }
        printCompare("control: LR4 crossover only", comparePhase(drv, multiband(drv, ceil, sr, false), sr));
        { Stereo c = drv; for (auto* v : { &c.L, &c.R }) for (auto& s : *v) s = std::clamp(s, (float)-ceil, (float)ceil); printCompare("hard clipper", comparePhase(drv, c, sr)); }
        { Stereo c = drv; for (auto* v : { &c.L, &c.R }) for (auto& s : *v) s = (float)(ceil * std::tanh(s / ceil)); printCompare("soft clipper (tanh)", comparePhase(drv, c, sr)); }
        printCompare("limiter, linked", comparePhase(drv, limit(drv, ceil, sr, Link::Linked), sr));
        printCompare("limiter, unlinked", comparePhase(drv, limit(drv, ceil, sr, Link::Unlinked), sr));
        printCompare("limiter, M/S", comparePhase(drv, limit(drv, ceil, sr, Link::MS), sr));
        printCompare("multiband limiter (LR4)", comparePhase(drv, multiband(drv, ceil, sr, true), sr));
        if (!doH && !doM) return 0;
    }
    auto t0 = std::chrono::steady_clock::now(); auto secs = [&] { return std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count(); };
    Stereo cur = x;
    if (doM) {
        if (info.channels < 2) std::printf("mono repair: skipped (the file is mono, nothing can cancel)\n");
        else {
            MonoResult r; cur = monoRepair(x, sr, ms, &r);
            std::printf("mono repair (max IPD %.0f deg, amount %.2f, min coherence %.2f, fold %.0f Hz): %.1f s\n", ms.maxIpdDeg, ms.amount, ms.minCoherence, ms.foldHz, secs());
            std::printf("  whole-song mono sum vs stereo: %.2f -> %.2f dB   worst band (fixable loss): %.2f -> %.2f dB\n", r.monoLossBeforeDb, r.monoLossAfterDb, r.worstBeforeDb, r.worstAfterDb);
            std::printf("  touched %.1f s of the song; channel level change %.3f dB\n", r.secondsTouched, r.channelLevelChangeDb);
            std::printf("  peak guard: over %.2f dB -> %s\n", r.guard.overDb, r.guard.used == GuardMode::Trim ? ("trimmed " + std::to_string(r.guard.trimDb).substr(0, 5) + " dB").c_str() : r.guard.used == GuardMode::Envelope ? ("local guard on " + std::to_string((int)r.guard.guardedMs) + " ms").c_str() : "not needed");
            std::printf("  bands that cancel (> 3 dB) at least 2%% of the time:\n");
            for (auto& b : r.bands) if (b.cancelBefore > 0.02 || b.lossBeforeDb < -1)
                std::printf("    %7.0f Hz  loss %6.2f -> %6.2f dB   cancelling %5.1f%% -> %5.1f%% of the time\n", b.hz, b.lossBeforeDb, b.lossAfterDb, 100 * b.cancelBefore, 100 * b.cancelAfter);
            std::printf("  deepest moments (before):"); for (auto& m : r.worstMoments) std::printf(" %.1fs (%.1f dB)", m.first, m.second); std::printf("\n");
            writeWav(out + "_mono.wav", cur, sr);
            writeWav(out + "_monosum_before.wav", monoSum(x), sr); writeWav(out + "_monosum_after.wav", monoSum(cur), sr);
        }
    }
    if (doH) {
        t0 = std::chrono::steady_clock::now();
        auto r = headroomFromPhase(cur, sr, hs);
        std::printf("headroom from phase (nodes %.0f-%.0f Hz, slope cap %.0f deg/oct, %d rounds): %.1f s\n", hs.loHz, hs.hiHz, hs.maxSlopeDegPerOct, r.roundsRun, secs());
        printPeaks("before", r.before); printPeaks("after", r.after);
        std::printf("  gained: peak %.2f dB, p99.9 block peaks %.2f dB; max group delay %.2f ms; %s\n", r.gainedPeakDb, r.gainedP999Db, r.maxGroupDelayMs, r.applied ? "applied" : "no rotation beat the input: left untouched");
        std::printf("  curve:"); for (size_t k = 0; k < r.nodeHz.size(); ++k) std::printf(" %.0fHz:%.0f", r.nodeHz[k], r.thetaDeg[k]); std::printf("\n");
        if (r.guarded) std::printf("  peak guard: over %.2f dB -> %s\n", r.guard.overDb, r.guard.used == GuardMode::Trim ? "trimmed" : r.guard.used == GuardMode::Envelope ? "local guard" : "not needed");
        Stereo y = applyHeadroom(cur, r);
        writeWav(out + (doM && info.channels > 1 ? "_both.wav" : "_headroom.wav"), y, sr);
    }
    return 0;
}
