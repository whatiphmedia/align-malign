// RtNode (phase 4.5): the real-time L2 estimator, fed block by block. Framework free; 4.6 moves it into the plugin.
//
// One node = one plain Auto Malign instance at the end of a track / bus / return. It receives its own audio and its
// reference's audio for the same song positions (4.6: from the reference's ring, keyed by true song position) and
// outputs: L/R repair -> alignment vs the reference, blended through the silence gate. Latency = the lookahead La.
//
//   Analysis (causal: everything used for song position q comes from samples <= q + La), on a grid keyed to song position:
//   - frames end on multiples of the hop H; a frame counts as active when its newest hop has an open gate block.
//   - alignment: 16384-pt Hann frames of the mid; the cross-spectra of the last `windowS` of ACTIVE frames (rectangular,
//     summed afresh each hop in time order) -> the static engine's solve() with T = 2, the reference as anchor. Closed gate:
//     the window does not move (estimates held).
//   - repair: the monoRepair band statistics (8192-pt frames, 1/6 octave) over `repairFrames` frames, centred on the
//     segment when the lookahead reaches that far, else the newest ones. Stateless targets (no hysteresis/attack state).
//   Both windows are bounded: once they have refilled, the output at any song position is bit-identical however playback
//   got there (am_rt_test checks it).
//   Apply: one phase-only FIR per channel, 2*La taps centred (L: theta - c/2, R: theta + c/2), rebuilt every hop and
//   crossfaded over the hop (raised cosine). Silence gate: 20 ms blocks keyed to song position, 5 ms ramps, as in 4.1;
//   when La < block + ramp/2 the gate decision is taken one block late (the first block of a phrase passes dry).
//
// Simulation detail: the segment for [jH, jH+H) is computed once samples up to jH + H + La exist, so process() returns its
// output delayed by La + H. The values are what a per-block convolver with latency La would produce (4.6).
#pragma once
#include "graph.h"
#include "../engine.h"
#include <cstdint>

namespace am::studio {

struct RtSettings {
    int lookahead = 2048;          // La: reported latency, FIR = 2*La taps centred (presets Low 512 / Balanced 2048 / Accurate 8192)
    int hop = 2048;                // analysis and kernel update hop
    double windowS = 0.5;          // alignment statistics window (active audio)
    int alignN = 8192;             // alignment analysis frame (the static engine uses 16384)
    int payFrames = 0;             // 0 = the whole window, else the newest n active frames
    double payFromDb = 0.1, payFullDb = 0.5;   // a band rotates only as far as it pays: from this sum gain (window), fully at the second
    int repairFrames = 5;          // repair statistics: frames (~230 ms + the frame); 4.5b: 5 + attack/release beats 9 without
    double attackMs = 20, releaseMs = 400;   // per band attack/release on the correction (as offline), recomputed over the last 2 s each hop (bounded); 0 = off
    double engageFromDb = -1.5, engageFullDb = -3;   // repair engages from this fixable loss, fully at the second (stateless hysteresis)
    bool align = true, repair = true, creative = false;
    GateSettings gate;
    twotrack::MonoSettings mono = repairSettings();
    am::Profile profile = [] { auto p = am::alignStandard(); p.guard = true; return p; }();   // guard: never make the sum worse (the session default)
};

namespace rt {
inline int64_t floorDiv(int64_t a, int64_t b) { return a >= 0 ? a / b : -((-a + b - 1) / b); }
struct Ring {   // song-position keyed ring; positions before the stream start read as 0
    void init(int bits) { v.assign(size_t(1) << bits, 0.f); mask = (int64_t(1) << bits) - 1; }
    float operator()(int64_t i) const { return i < 0 ? 0.f : v[(size_t)(i & mask)]; }
    void set(int64_t i, float x) { v[(size_t)(i & mask)] = x; }
    std::vector<float> v; int64_t mask = 0;
};
inline double wrapInterp(const std::vector<float>& v, double pos) {   // phase curve at fractional bin, 0 beyond the end
    const int K = (int)v.size(); if (pos >= K - 1 || K < 2) return 0.0; const int k0 = (int)pos; const double fr = pos - k0;
    return std::arg(std::polar(1.0, (double)v[(size_t)k0]) * (1 - fr) + std::polar(1.0, (double)v[(size_t)k0 + 1]) * fr);
}
// linear-phase-centred FIR (N taps, centre N/2) with phase phi[k], k = 0..N/2; Tukey 10 % tapers (as engine buildIR)
inline std::vector<float> phaseFir(const std::vector<double>& phi, int N) {
    std::vector<cplx> H((size_t)N, 0.0);
    for (int k = 0; k <= N / 2; ++k) { const double p = (k == 0 || k == N / 2) ? 0.0 : phi[(size_t)k]; H[(size_t)k] = std::polar(1.0, p) * ((k & 1) ? -1.0 : 1.0); if (k > 0 && k < N / 2) H[(size_t)(N - k)] = std::conj(H[(size_t)k]); }
    fftOf(N).transform(H, true); std::vector<float> h((size_t)N); const int taper = N / 10;
    for (int n = 0; n < N; ++n) { double w = 1; if (n < taper) w = 0.5 - 0.5 * std::cos(M_PI * n / taper); else if (n > N - 1 - taper) w = 0.5 - 0.5 * std::cos(M_PI * (N - 1 - n) / taper); h[(size_t)n] = (float)(H[(size_t)n].real() / N * w); }
    return h;
}
inline Stereo applyCentred(const Stereo& x, const std::vector<float>& hL, const std::vector<float>& hR) {   // y[q] = sum h[n] x[q + N/2 - n]
    Stereo y(x.size()); const size_t c = hL.size() / 2;
    auto one = [&](const std::vector<float>& in, const std::vector<float>& h, std::vector<float>& out) { auto z = convolve(in, h, in.size() + h.size()); for (size_t q = 0; q < out.size(); ++q) out[q] = z[q + c]; };
    one(x.L, hL, y.L); one(x.R, hR, y.R); return y;
}
} // namespace rt

class RtNode {
public:
    // sr, settings; hasRef: an alignment reference is fed; start: song position of the first sample fed
    void prepare(int sr, const RtSettings& s, bool hasRef, int64_t start = 0) {
        sr_ = sr; s_ = s; hasRef_ = hasRef && s.align; La_ = std::max(1, s.lookahead); H_ = s.hop; NF_ = 2 * La_;
        M_ = nextPow2((size_t)(H_ + NF_)); B_ = std::max(1, (int)(sr * s.gate.blockMs / 1000)); R_ = std::max(1, (int)(sr * s.gate.rampMs / 1000));
        gateShift_ = La_ >= B_ + R_ / 2 ? 0 : (int)std::ceil((double)(B_ + R_ / 2 - La_) / B_);
        int bits = 16; while ((int64_t(1) << bits) < 2LL * (s.alignN + NF_ + 4 * H_ + La_)) ++bits;
        for (auto* r : { &xL_, &xR_, &rM_, &yL_, &yR_ }) r->init(bits);
        flag_.assign(size_t(1) << 14, 0); rflag_ = flag_;
        start_ = W_ = start; nextSeg_ = rt::floorDiv(start, H_); lastFrame_ = rt::floorDiv(start, H_);
        // alignment
        AN_ = s.alignN; cs_.reset(2, sr); cs_.binHz = (double)sr / AN_; cs_.K = std::min(AN_ / 2, (int)std::ceil(am::kMaxSolveHz / cs_.binHz) + 2); cs_.C.assign((size_t)4 * cs_.K, cplx(0, 0));
        K_ = cs_.K; Wf_ = std::max(1, (int)std::lround(s.windowS * sr / H_)); win_ = hann(AN_);
        aN_.assign((size_t)Wf_ * K_, 0.0); aR_ = aN_; aC_.assign((size_t)Wf_ * K_, cplx(0, 0)); aCount_ = aHead_ = 0;
        prof_ = s.profile; prof_.maxGdMs = std::min(prof_.maxGdMs, 0.5 * La_ * 1000.0 / sr);
        // repair
        const int N = s.mono.N; grid_ = twotrack::detail::monoBands(N, sr, s.mono.bandsPerOct); Bn_ = grid_.hz.size(); rwin_ = hann(N);
        Ns_ = std::max(1, (int)std::lround(2.0 * sr / H_)); rawHist_.assign((size_t)Ns_ * Bn_, 0.0); segN_ = 0; RS_ = 32; rC_.assign((size_t)RS_ * Bn_, cplx(0, 0)); rP_.assign((size_t)RS_ * Bn_, 0.0); rTag_.assign((size_t)RS_, INT64_MIN); prevRaw_.assign(Bn_, 0.0);
        // FIR bin maps
        bk_.assign((size_t)NF_ / 2 + 1, 0); bw_.assign((size_t)NF_ / 2 + 1, 1.0);
        for (int f = 0; f <= NF_ / 2; ++f) { const double hz = (double)f * sr / NF_; int k = 0; while (k + 1 < (int)Bn_ && grid_.hz[(size_t)k + 1] < hz) ++k;
            bk_[(size_t)f] = k; bw_[(size_t)f] = (k + 1 < (int)Bn_ && hz > grid_.hz[(size_t)k]) ? 1 - std::log2(hz / grid_.hz[(size_t)k]) / std::log2(grid_.hz[(size_t)k + 1] / grid_.hz[(size_t)k]) : 1.0; }
        identity_ = true; prevIdentity_ = true; HL_.assign(M_, 0.0); HR_ = HL_; pHL_ = HL_; pHR_ = HL_;
        theta_.assign((size_t)K_, 0.f); c_.assign(Bn_, 0.0); stats = {};
    }
    int latency() const { return La_ + H_; }      // simulation output delay (the plugin reports La)
    int lookahead() const { return La_; }

    // n samples at song position W (contiguous calls). ref may be null (no reference). Output delayed by latency().
    void process(const float* inL, const float* inR, const float* refL, const float* refR, float* outL, float* outR, int n) {
        for (int i = 0; i < n; ++i) {
            const int64_t p = W_ + i; xL_.set(p, inL[i]); xR_.set(p, inR[i]); if (hasRef_) rM_.set(p, 0.5f * (refL[i] + refR[i]));
            if (rt::floorDiv(p + 1, B_) * B_ == p + 1) finishBlock(rt::floorDiv(p, B_));
        }
        W_ += n;
        while (W_ >= (nextSeg_ + 1) * H_ + La_) runSegment(nextSeg_++);
        const int64_t q0 = W_ - n - latency();
        for (int i = 0; i < n; ++i) { const int64_t q = q0 + i; const bool ok = q >= rt::floorDiv(start_, H_) * H_ && q < nextSeg_ * H_; outL[i] = ok ? yL_(q) : 0.f; outR[i] = ok ? yR_(q) : 0.f; }
    }

    struct Stats { int segments = 0, framesActive = 0, kernelsBuilt = 0; double maxAbsThetaDeg = 0, maxAbsRepairDeg = 0; } stats;

private:
    // ------------------------------------------------ gate
    void finishBlock(int64_t b) {
        auto rms = [&](auto get) { double e = 0; for (int64_t k = b * B_; k < (b + 1) * B_; ++k) e += get(k); return e / B_; };
        const double thr = std::pow(10.0, s_.gate.gateDb / 10);
        flag_[(size_t)(b & (int64_t)(flag_.size() - 1))] = rms([&](int64_t k) { return 0.5 * ((double)xL_(k) * xL_(k) + (double)xR_(k) * xR_(k)); }) > thr;
        if (hasRef_) rflag_[(size_t)(b & (int64_t)(rflag_.size() - 1))] = rms([&](int64_t k) { return (double)rM_(k) * rM_(k); }) > thr;   // mid of the ref
    }
    bool flagAt(const std::vector<uint8_t>& f, int64_t b) const { return b >= rt::floorDiv(start_, B_) && f[(size_t)(b & (int64_t)(f.size() - 1))]; }
    bool frameActive(int64_t f, const std::vector<uint8_t>& fl) const {   // an open, complete gate block in the frame's newest hop
        const int64_t e = f * H_; for (int64_t b = rt::floorDiv(e - H_, B_); b <= rt::floorDiv(e, B_) - 1; ++b) if (flagAt(fl, b)) return true; return false;
    }
    float gateW(int64_t i) const { return flagAt(flag_, rt::floorDiv(i, B_) - gateShift_) ? 1.f : 0.f; }

    // ------------------------------------------------ analysis of frame f (ends at f*H, exclusive)
    void analyse(int64_t f) {
        const int64_t e = f * H_;
        if (s_.repair) {   // band statistics, as monoStats
            const int N = s_.mono.N; std::vector<cplx> a((size_t)N), b((size_t)N);
            for (int i = 0; i < N; ++i) { const int64_t j = e - N + i; a[(size_t)i] = xL_(j) * rwin_[(size_t)i]; b[(size_t)i] = xR_(j) * rwin_[(size_t)i]; }
            fftOf(N).transform(a); fftOf(N).transform(b); const size_t slot = (size_t)(f & (RS_ - 1));
            for (size_t k = 0; k < Bn_; ++k) { cplx c = 0; double p = 0; for (int q = grid_.b0[k]; q < grid_.b1[k]; ++q) { c += a[(size_t)q] * std::conj(b[(size_t)q]); p += std::norm(a[(size_t)q]) + std::norm(b[(size_t)q]); }
                rC_[slot * Bn_ + k] = c; rP_[slot * Bn_ + k] = p; }
            rTag_[slot] = f;
        }
        if (hasRef_ && frameActive(f, flag_) && frameActive(f, rflag_)) {
            const int N = AN_; std::vector<cplx> a((size_t)N), r((size_t)N);
            for (int i = 0; i < N; ++i) { const int64_t j = e - N + i; a[(size_t)i] = 0.5 * ((double)xL_(j) + xR_(j)) * win_[(size_t)i]; r[(size_t)i] = rM_(j) * win_[(size_t)i]; }
            fftOf(N).transform(a); fftOf(N).transform(r); const size_t slot = (size_t)aHead_;
            for (int k = 0; k < K_; ++k) { aN_[slot * K_ + k] = std::norm(a[(size_t)k]); aR_[slot * K_ + k] = std::norm(r[(size_t)k]); aC_[slot * K_ + k] = a[(size_t)k] * std::conj(r[(size_t)k]); }
            aHead_ = (aHead_ + 1) % Wf_; aCount_ = std::min(aCount_ + 1, Wf_); ++stats.framesActive;
        }
    }

    // ------------------------------------------------ one segment [jH, jH+H)
    void runSegment(int64_t j) {
        const int64_t fN = rt::floorDiv(j * H_ + La_, H_);
        for (int64_t f = lastFrame_ + 1; f <= fN; ++f) analyse(f);
        lastFrame_ = std::max(lastFrame_, fN); ++stats.segments;
        if (hasRef_) estimateAlign();
        if (s_.repair) estimateRepair(std::min(j + 3 + s_.repairFrames / 2, fN), s_.repairFrames, prevRaw_);
        if (s_.repair && s_.releaseMs > 0) {   // attack/release over the last Ns segments' raw targets, from 0 (bounded, bit-exact on locate)
            const size_t slot = (size_t)(segN_ % Ns_) * Bn_; for (size_t k = 0; k < Bn_; ++k) rawHist_[slot + k] = c_[k]; ++segN_;
            const double aA = std::exp(-H_ / (sr_ * s_.attackMs / 1000)), aR = std::exp(-H_ / (sr_ * s_.releaseMs / 1000)); std::vector<double> cur(Bn_, 0.0);
            for (int64_t i = std::max<int64_t>(0, segN_ - Ns_); i < segN_; ++i) { const size_t sl = (size_t)(i % Ns_) * Bn_;
                for (size_t k = 0; k < Bn_; ++k) { double t = rawHist_[sl + k]; while (t - cur[k] > M_PI) t -= 2 * M_PI; while (t - cur[k] < -M_PI) t += 2 * M_PI;
                    const double a = std::abs(t) > std::abs(cur[k]) ? aA : aR; cur[k] = a * cur[k] + (1 - a) * t; } }
            c_ = cur; }
        buildKernels();
        convolveSegment(j);
    }
    void estimateAlign() {
        std::fill(cs_.C.begin(), cs_.C.end(), cplx(0, 0));
        for (int i = 0; i < aCount_; ++i) { const size_t slot = (size_t)((aHead_ - aCount_ + i + Wf_) % Wf_);   // oldest -> newest
            for (int k = 0; k < K_; ++k) { cs_.C[(size_t)k] += aN_[slot * K_ + k]; cs_.C[(size_t)(K_ + k)] += aC_[slot * K_ + k]; cs_.C[(size_t)(3 * K_ + k)] += aR_[slot * K_ + k]; } }
        cs_.frames = aCount_ ? std::max<int64_t>(1, std::lround(aCount_ * (double)H_ / (AN_ / 4))) : 0;
        const auto ph = am::solve(cs_, 1, prof_); theta_ = ph[0];
        if (s_.payFullDb > 0) {   // short windows: rotate a band only as far as it pays (the window's band sum gain)
            std::vector<cplx> pc((size_t)K_ + 1, 0.0); std::vector<double> pe((size_t)K_ + 1, 0.0), gdb((size_t)K_, 0.0), wt((size_t)K_, 0.0);
            const int nP = s_.payFrames > 0 ? std::min(s_.payFrames, aCount_) : aCount_;
            std::vector<cplx> Cp((size_t)K_, 0.0); std::vector<double> Ep((size_t)K_, 0.0);
            for (int i = aCount_ - nP; i < aCount_; ++i) { const size_t sl = (size_t)((aHead_ - aCount_ + i + Wf_) % Wf_);
                for (int k = 0; k < K_; ++k) { Cp[(size_t)k] += aC_[sl * K_ + k]; Ep[(size_t)k] += aN_[sl * K_ + k] + aR_[sl * K_ + k]; } }
            for (int k = 0; k < K_; ++k) { const cplx C = Cp[(size_t)k]; const double E = Ep[(size_t)k];
                pe[(size_t)k + 1] = pe[(size_t)k] + E + 2 * C.real(); pc[(size_t)k + 1] = pc[(size_t)k] + C * std::polar(1.0, (double)theta_[(size_t)k]) - C; }
            const double ratio = std::pow(2.0, prof_.smoothOct / 2);
            auto band = [&](int k, int& lo, int& hi) { const int h = std::max(2, (int)std::round(k * (ratio - 1))); lo = std::max(1, k - h); hi = std::min(K_ - 1, k + h); };
            for (int k = 1; k < K_; ++k) { int lo, hi; band(k, lo, hi); const double E0 = pe[(size_t)hi + 1] - pe[(size_t)lo], dE = 2 * (pc[(size_t)hi + 1] - pc[(size_t)lo]).real();
                gdb[(size_t)k] = E0 > 1e-20 ? 10 * std::log10(std::max(1e-6, (E0 + dE) / E0)) : 0.0;
                wt[(size_t)k] = std::clamp((gdb[(size_t)k] - s_.payFromDb) / (s_.payFullDb - s_.payFromDb), 0.0, 1.0); }
            std::vector<double> pw((size_t)K_ + 1, 0.0); for (int k = 0; k < K_; ++k) pw[(size_t)k + 1] = pw[(size_t)k] + wt[(size_t)k];
            for (int k = 1; k < K_; ++k) { int lo, hi; band(k, lo, hi); theta_[(size_t)k] *= (float)((pw[(size_t)hi + 1] - pw[(size_t)lo]) / (hi - lo + 1)); }
        }
        for (float v : theta_) stats.maxAbsThetaDeg = std::max(stats.maxAbsThetaDeg, std::abs((double)v) * 180 / M_PI);
    }
    void estimateRepair(int64_t end, int nF, std::vector<double>& prevRaw) {
        const auto& m = s_.mono; std::vector<cplx> C(Bn_, 0.0); std::vector<double> P(Bn_, 0.0);
        for (int64_t f = end - nF + 1; f <= end; ++f) { const size_t slot = (size_t)(f & (RS_ - 1)); if (rTag_[slot] != f) continue;
            for (size_t k = 0; k < Bn_; ++k) { C[k] += rC_[slot * Bn_ + k]; P[k] += rP_[slot * Bn_ + k]; } }
        std::vector<double> raw(Bn_, 0.0);
        for (size_t k = 0; k < Bn_; ++k) {
            const double hz = grid_.hz[k], fold = m.foldHz > 0 ? (hz <= m.foldHz ? 1.0 : hz >= 2 * m.foldHz ? 0.0 : 0.5 + 0.5 * std::cos(M_PI * std::log2(hz / m.foldHz))) : 0.0;
            const double lim = m.maxIpdDeg * (1 - fold) * M_PI / 180;
            const double rho = P[k] > 1e-20 ? std::min(1.0, 2 * std::abs(C[k]) / P[k]) : 0.0, d = std::arg(C[k]), loss = twotrack::detail::fixableLossDb(C[k], P[k]);
            const double eng = fold > 0.5 ? 1.0 : std::clamp((loss - s_.engageFromDb) / (s_.engageFullDb - s_.engageFromDb), 0.0, 1.0);
            const double on = std::clamp((rho - 0.8 * m.minCoherence) / (0.2 * m.minCoherence), 0.0, 1.0), coh = std::clamp((rho - m.minCoherence) / 0.15 + 0.3, 0.0, 1.0);
            const double a = on * eng * coh * m.amount;
            double t = a * (d - std::clamp(d, -lim, lim));
            if (std::abs(d) > 0.75 * M_PI) {   // near +-180: turn the way the previous segment's target turned (no side flips)
                const double d2 = d > 0 ? d - 2 * M_PI : d + 2 * M_PI, t2 = a * (d2 - std::clamp(d2, -lim, lim));
                if (std::abs(t2 - prevRaw[k]) < std::abs(t - prevRaw[k])) t = t2;
            }
            raw[k] = t; stats.maxAbsRepairDeg = std::max(stats.maxAbsRepairDeg, std::abs(t) * 180 / M_PI);
        }
        prevRaw = std::move(raw); c_ = prevRaw;
    }
    void buildKernels() {
        bool id = true; for (float v : theta_) id &= std::abs(v) < 1e-6f; for (double v : c_) id &= std::abs(v) < 1e-6;
        pHL_.swap(HL_); pHR_.swap(HR_); prevIdentity_ = identity_; identity_ = id;
        if (id) return;
        std::vector<double> pL((size_t)NF_ / 2 + 1), pR(pL.size());
        for (int f = 0; f <= NF_ / 2; ++f) {
            const double hz = (double)f * sr_ / NF_, th = hasRef_ ? rt::wrapInterp(theta_, hz / cs_.binHz) : 0.0;
            const int k = bk_[(size_t)f]; const double c = s_.repair ? bw_[(size_t)f] * c_[(size_t)k] + (1 - bw_[(size_t)f]) * (k + 1 < (int)Bn_ ? c_[(size_t)k + 1] : 0.0) : 0.0;
            pL[(size_t)f] = th - c / 2; pR[(size_t)f] = th + c / 2;
        }
        auto spec = [&](const std::vector<double>& ph, std::vector<cplx>& Hs) { const auto h = rt::phaseFir(ph, NF_); std::fill(Hs.begin(), Hs.end(), 0.0); for (int i = 0; i < NF_; ++i) Hs[(size_t)i] = h[(size_t)i]; fftOf(M_).transform(Hs); };
        spec(pL, HL_); spec(pR, HR_); ++stats.kernelsBuilt;
    }
    void convolveSegment(int64_t j) {
        const int64_t q0 = j * H_; std::vector<float> a((size_t)H_); bool anyOpen = s_.creative;
        for (int t = 0; t < H_ && !anyOpen; ++t) anyOpen |= gateW(q0 + t + R_ / 2) > 0 || gateW(q0 + t + R_ / 2 - R_ + 1) > 0;
        if (!s_.creative) {   // a(q) = mean of the block weight over [q + R/2 - R + 1, q + R/2] (gateBlend)
            double acc = 0; for (int64_t i = q0 + R_ / 2 - R_ + 1; i <= q0 + R_ / 2; ++i) acc += gateW(i);
            for (int t = 0; t < H_; ++t) { if (t) { acc += gateW(q0 + t + R_ / 2) - gateW(q0 + t + R_ / 2 - R_); } a[(size_t)t] = (float)(acc / R_); }
        } else std::fill(a.begin(), a.end(), 1.f);
        const bool pass = (identity_ && prevIdentity_) || !anyOpen;
        for (int ch = 0; ch < 2; ++ch) {
            const rt::Ring& x = ch ? xR_ : xL_; rt::Ring& y = ch ? yR_ : yL_;
            if (pass) { for (int t = 0; t < H_; ++t) y.set(q0 + t, x(q0 + t)); continue; }
            std::vector<cplx> U((size_t)M_, 0.0); for (int i = 0; i < H_ + NF_ - 1; ++i) U[(size_t)i] = x(q0 - La_ + 1 + i);
            fftOf(M_).transform(U);
            auto out = [&](bool ident, const std::vector<cplx>& Hs, std::vector<float>& o) {
                o.assign((size_t)H_, 0.f); if (ident) { for (int t = 0; t < H_; ++t) o[(size_t)t] = x(q0 + t); return; }
                std::vector<cplx> Y((size_t)M_); for (int k = 0; k < M_; ++k) Y[(size_t)k] = U[(size_t)k] * Hs[(size_t)k]; fftOf(M_).transform(Y, true);
                for (int t = 0; t < H_; ++t) o[(size_t)t] = (float)(Y[(size_t)(t + NF_ - 1)].real() / M_); };
            std::vector<float> yo, yn; out(prevIdentity_, ch ? pHR_ : pHL_, yo); out(identity_, ch ? HR_ : HL_, yn);
            for (int t = 0; t < H_; ++t) { const float w = (float)(0.5 - 0.5 * std::cos(M_PI * (t + 0.5) / H_)), wet = yo[(size_t)t] + w * (yn[(size_t)t] - yo[(size_t)t]), dry = x(q0 + t);
                y.set(q0 + t, dry + a[(size_t)t] * (wet - dry)); }
        }
    }

    int AN_ = 16384, sr_ = 44100, La_ = 2048, H_ = 2048, NF_ = 4096, M_ = 8192, B_ = 882, R_ = 220, gateShift_ = 0, K_ = 0, Wf_ = 1, aCount_ = 0, aHead_ = 0, RS_ = 16;
    bool hasRef_ = false, identity_ = true, prevIdentity_ = true;
    int64_t start_ = 0, W_ = 0, nextSeg_ = 0, lastFrame_ = 0;
    RtSettings s_; am::Profile prof_;
    rt::Ring xL_, xR_, rM_, yL_, yR_; std::vector<uint8_t> flag_, rflag_;
    am::CrossSpectra cs_; std::vector<double> win_, rwin_, aN_, aR_; std::vector<cplx> aC_;
    twotrack::detail::BandGrid grid_; size_t Bn_ = 0; std::vector<cplx> rC_; std::vector<double> rP_, prevRaw_, c_, rawHist_; int Ns_ = 1; int64_t segN_ = 0; std::vector<int64_t> rTag_;
    std::vector<float> theta_; std::vector<int> bk_; std::vector<double> bw_;
    std::vector<cplx> HL_, HR_, pHL_, pHR_;
};

// Whole-stream helper: feed x (and ref) in host blocks from song position `start`; returns the output re-aligned to song
// position (latency removed), samples before start + latency are the dry input.
inline Stereo rtRun(const Stereo& x, const Stereo* ref, int sr, const RtSettings& s, int block = 512, int64_t start = 0, RtNode::Stats* st = nullptr) {
    RtNode nd; nd.prepare(sr, s, ref != nullptr, start); const int D = nd.latency(); const int64_t n = (int64_t)x.size();
    Stereo y = x; std::vector<float> zl((size_t)block), zr((size_t)block), oL((size_t)block), oR((size_t)block);
    for (int64_t p = start; p < n + D; p += block) {
        const int m = block; for (int i = 0; i < m; ++i) { const int64_t k = p + i; const bool in = k < n; zl[(size_t)i] = in ? x.L[(size_t)k] : 0.f; zr[(size_t)i] = in ? x.R[(size_t)k] : 0.f; }
        std::vector<float> rl((size_t)m, 0.f), rr((size_t)m, 0.f); if (ref) for (int i = 0; i < m; ++i) { const int64_t k = p + i; if (k < (int64_t)ref->size()) { rl[(size_t)i] = ref->L[(size_t)k]; rr[(size_t)i] = ref->R[(size_t)k]; } }
        nd.process(zl.data(), zr.data(), rl.data(), rr.data(), oL.data(), oR.data(), m);
        for (int i = 0; i < m; ++i) { const int64_t q = p + i - D; if (q >= start && q < n) { y.L[(size_t)q] = oL[(size_t)i]; y.R[(size_t)q] = oR[(size_t)i]; } }
    }
    if (st) *st = nd.stats;
    return y;
}

// Offline reference for the same node (whole song): repair -> static alignment vs the reference (the 0.1.x solve over every
// frame, kIRLen FIR) -> silence gate. thetaOut: the solved phase curve.
inline Stereo offlineNode(const Stereo& x, const Stereo* ref, int sr, const RtSettings& s, std::vector<float>* thetaOut = nullptr) {
    Stereo y = s.repair ? twotrack::monoRepair(x, sr, s.mono) : x;
    if (s.align && ref) {
        am::CrossSpectra cs; cs.reset(2, sr); const int N = am::kSolveN; const auto w = hann(N); std::vector<cplx> a((size_t)N), r((size_t)N); const int64_t n = (int64_t)y.size();
        for (int64_t s0 = -N / 2; s0 < n; s0 += am::kHop) {
            for (int i = 0; i < N; ++i) { const int64_t j = s0 + i; const bool in = j >= 0 && j < n; a[(size_t)i] = in ? 0.5 * ((double)y.L[(size_t)j] + y.R[(size_t)j]) * w[(size_t)i] : 0.0;
                r[(size_t)i] = in && j < (int64_t)ref->size() ? 0.5 * ((double)ref->L[(size_t)j] + ref->R[(size_t)j]) * w[(size_t)i] : 0.0; }
            fftOf(N).transform(a); fftOf(N).transform(r); cs.addFrame({ a.data(), r.data() });
        }
        const auto ph = am::solve(cs, 1, s.profile); if (thetaOut) *thetaOut = ph[0];
        std::vector<double> phi((size_t)am::kIRLen / 2 + 1); for (int k = 0; k <= am::kIRLen / 2; ++k) phi[(size_t)k] = rt::wrapInterp(ph[0], (double)k * sr / am::kIRLen / cs.binHz);
        const auto h = rt::phaseFir(phi, am::kIRLen); y = rt::applyCentred(y, h, h);
    }
    return s.creative ? y : gateBlend(x, y, activeBlocks(x, sr, s.gate), sr, s.gate);
}

// Streaming Main level match (L3 level stage): gain per 20 ms block = sqrt(band energy of the unprocessed mix / processed)
// over the last windowS of gated blocks, using blocks up to q + La; linear between block centres. Offline = processMain's.
struct RtLevelReport { double minDb = 0, maxDb = 0, meanDb = 0; };
inline Stereo rtLevelMatch(const Stereo& unproc, const Stereo& y, int sr, int La, double windowS = 2.0, const GateSettings& gs = {}, RtLevelReport* rep = nullptr) {
    const size_t n = y.size(), B = std::max<size_t>(1, (size_t)(sr * gs.blockMs / 1000)), nb = (n + B - 1) / B;
    const auto bu = levelBand(unproc, sr), by = levelBand(y, sr); const auto mask = anyActive(activeBlocks(unproc, sr, gs), activeBlocks(y, sr, gs));
    std::vector<double> eu(nb, 0), ey(nb, 0); for (size_t k = 0; k < n; ++k) { eu[k / B] += (double)bu[k] * bu[k]; ey[k / B] += (double)by[k] * by[k]; }
    const int Wb = std::max(1, (int)std::lround(windowS * 1000 / gs.blockMs)); std::vector<double> g(nb, 1.0); double last = 1, sdb = 0;
    if (rep) { rep->minDb = 1e9; rep->maxDb = -1e9; }
    for (size_t b = 0; b < nb; ++b) {
        const int64_t bN = std::min<int64_t>((int64_t)nb - 1, rt::floorDiv((int64_t)(b * B) - (int64_t)B / 2 + La + 1, (int64_t)B) - 1); double su = 0, sy = 0;   // g[b] is used from bB - B/2 on
        for (int64_t c = std::max<int64_t>(0, bN - Wb + 1); c <= bN; ++c) if (c < (int64_t)mask.size() && mask[(size_t)c]) { su += eu[(size_t)c]; sy += ey[(size_t)c]; }
        if (sy > 1e-20 && su > 1e-20) last = std::clamp(std::sqrt(su / sy), 0.25, 4.0);
        g[b] = last; if (rep) { const double d = gainToDb(last); rep->minDb = std::min(rep->minDb, d); rep->maxDb = std::max(rep->maxDb, d); sdb += d; }
    }
    if (rep && nb) rep->meanDb = sdb / nb;
    Stereo o = y; for (size_t k = 0; k < n; ++k) { const double pos = ((double)k - B / 2.0) / B; const int64_t b0 = std::clamp<int64_t>((int64_t)std::floor(pos), 0, (int64_t)nb - 1), b1 = std::min<int64_t>(b0 + 1, (int64_t)nb - 1);
        const double fr = std::clamp(pos - b0, 0.0, 1.0), gg = g[(size_t)b0] * (1 - fr) + g[(size_t)b1] * fr; o.L[k] *= (float)gg; o.R[k] *= (float)gg; }
    return o;
}

} // namespace am::studio
