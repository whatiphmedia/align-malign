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
// 4.6 (plugin form): latency = La exactly. Three parts, keyed to song position:
//   feed()/feedRef() (audio thread): own audio and the reference (which may arrive later: a sibling is up to 1 block behind
//     in Live), gate flags, input spectra of the convolver (128-sample partitions, stereo packed).
//   work() (a worker; any thread, one at a time): segment j's kernel from samples < jH + La - G (G = the worker's time
//     budget, which must also cover the reference's lag). Frames end on jH + (La - G) mod H.
//   render() (audio thread): output at La, per 128-sample chunk: the kernels of j-1 and j crossfaded over the hop, the gate.
//     If segment j is not analysed when it is due, render() analyses it itself (or waits for the worker that is at it), and
//     a reference that has not arrived by then is taken as silence. So the output never depends on thread timing: realtime,
//     export and a second export are bit-identical (am_rt_test runs real worker threads with random delays against inline).
#pragma once
#include "graph.h"
#include "../engine.h"
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>

namespace am::studio {

struct RtSettings {
    int lookahead = 2048;          // La: reported latency, FIR = 2*La taps centred (presets Low 512 / Balanced 2048 / Accurate 8192)
    int hop = 2048;                // analysis and kernel update hop
    double windowS = 0.5;          // alignment statistics window (active audio)
    int alignN = 8192;             // alignment analysis frame (the static engine uses 16384)
    int payFrames = 0;             // 0 = the whole window, else the newest n active frames
    double payFromDb = 0.1, payFullDb = 0.5;   // a band rotates only as far as it pays: from this sum gain (window), fully at the second
    int budget = 1024;             // 4.6, G: the worker's time: segment j's kernel uses samples < jH + La - G (must cover the reference's lag, <= hop)
    int part = 128;                // 4.6: convolver partition (latency headroom: FIR centre <= La - part)
    int maxTaps = 4096;            // 4.6: FIR length cap (4.5: FIR length does not matter; 2*La at Accurate costs CPU)
    double strength = 1.0;         // 4.6: per node alignment strength (harmony option)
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
    // sr, settings; hasRef: an alignment reference is fed; start: song position of the first sample fed. Allocates.
    void prepare(int sr, const RtSettings& s, bool hasRef, int64_t start = 0) {
        sr_ = sr; s_ = s; hasRef_ = hasRef && s.align; La_ = std::max(2 * s.part, s.lookahead); H_ = s.hop; P_ = s.part;
        G_ = std::clamp(s.budget, 0, H_); off_ = (int)(((int64_t)(La_ - G_) % H_ + H_) % H_);
        c0_ = std::max(P_, std::min(s.maxTaps / 2, La_ - P_) / P_ * P_); NF_ = 2 * c0_; Kp_ = NF_ / P_; Nb_ = nextPow2((size_t)NF_);
        B_ = std::max(1, (int)(sr * s.gate.blockMs / 1000)); R_ = std::max(1, (int)(sr * s.gate.rampMs / 1000));
        gateShift_ = La_ >= B_ + R_ / 2 + P_ ? 0 : (int)std::ceil((double)(B_ + R_ / 2 + P_ - La_) / B_);
        int bits = 16; while ((int64_t(1) << bits) < 2LL * (std::max(s.alignN, s.mono.N) + NF_ + 4 * H_ + La_ + G_)) ++bits;
        for (auto* r : { &xL_, &xR_, &rM_ }) r->init(bits);
        flag_.assign(size_t(1) << 14, 0); rflag_ = flag_;
        // alignment
        AN_ = s.alignN; cs_.reset(2, sr); cs_.binHz = (double)sr / AN_; cs_.K = std::min(AN_ / 2, (int)std::ceil(am::kMaxSolveHz / cs_.binHz) + 2); cs_.C.assign((size_t)4 * cs_.K, cplx(0, 0));
        K_ = cs_.K; Wf_ = std::max(1, (int)std::lround(s.windowS * sr / H_)); win_ = hann(AN_);
        aN_.assign((size_t)Wf_ * K_, 0.0); aR_ = aN_; aC_.assign((size_t)Wf_ * K_, cplx(0, 0));
        prof_ = s.profile; prof_.maxGdMs = std::min(prof_.maxGdMs, 0.5 * La_ * 1000.0 / sr);
        // repair
        const int N = s.mono.N; grid_ = twotrack::detail::monoBands(N, sr, s.mono.bandsPerOct); Bn_ = grid_.hz.size(); rwin_ = hann(N);
        Ns_ = std::max(1, (int)std::lround(2.0 * sr / H_)); rawHist_.assign((size_t)Ns_ * Bn_, 0.0); RS_ = 32; rC_.assign((size_t)RS_ * Bn_, cplx(0, 0)); rP_.assign((size_t)RS_ * Bn_, 0.0); rTag_.assign((size_t)RS_, INT64_MIN);
        prevRaw_.assign(Bn_, 0.0); c_ = prevRaw_; theta_.assign((size_t)K_, 0.f);
        // FIR bin maps (on the Nb grid the kernel is designed on)
        bk_.assign((size_t)Nb_ / 2 + 1, 0); bw_.assign((size_t)Nb_ / 2 + 1, 1.0);
        for (int f = 0; f <= Nb_ / 2; ++f) { const double hz = (double)f * sr / Nb_; int k = 0; while (k + 1 < (int)Bn_ && grid_.hz[(size_t)k + 1] < hz) ++k;
            bk_[(size_t)f] = k; bw_[(size_t)f] = (k + 1 < (int)Bn_ && hz > grid_.hz[(size_t)k]) ? 1 - std::log2(hz / grid_.hz[(size_t)k]) / std::log2(grid_.hz[(size_t)k + 1] / grid_.hz[(size_t)k]) : 1.0; }
        // convolver: kernel slots (4: the audio thread uses j-1 and j, the analysis runs at most 2 ahead) + the input spectra (FDL)
        for (auto& k : slot_) { k.tag = INT64_MIN; k.ident = true; k.L.assign((size_t)Kp_ * (P_ + 1), 0.0); k.R = k.L; }
        Sf_ = nextPow2((size_t)(Kp_ + La_ / P_ + 4)); fdlL_.assign((size_t)Sf_ * (P_ + 1), 0.0); fdlR_ = fdlL_; fdlTag_.assign((size_t)Sf_, INT64_MIN);
        fft2P_ = std::make_unique<FFT>(2 * P_); zbuf_.assign((size_t)2 * P_, 0.0); acc_.assign((size_t)2 * P_ + 2, 0.0); yo_.assign((size_t)2 * P_, 0.f); yn_ = yo_; ycL_.assign((size_t)P_, 0.f); ycR_ = ycL_; ga_.assign((size_t)P_, 0.f);
        busy_.store(false); reset(start);
    }
    // Restart at song position `start` (a locate): no allocation. Waits for a running analysis to finish.
    void reset(int64_t start) {
        while (busy_.exchange(true, std::memory_order_acquire)) std::this_thread::yield();
        for (auto* r : { &xL_, &xR_, &rM_ }) std::fill(r->v.begin(), r->v.end(), 0.f);
        std::fill(flag_.begin(), flag_.end(), 0); std::fill(rflag_.begin(), rflag_.end(), 0);
        std::fill(aN_.begin(), aN_.end(), 0.0); std::fill(aR_.begin(), aR_.end(), 0.0); std::fill(aC_.begin(), aC_.end(), cplx(0, 0)); aCount_ = aHead_ = 0;
        std::fill(rawHist_.begin(), rawHist_.end(), 0.0); segN_ = 0; std::fill(rTag_.begin(), rTag_.end(), INT64_MIN);
        std::fill(prevRaw_.begin(), prevRaw_.end(), 0.0); std::fill(c_.begin(), c_.end(), 0.0); std::fill(theta_.begin(), theta_.end(), 0.f);
        for (auto& k : slot_) { k.tag = INT64_MIN; k.ident = true; } std::fill(fdlTag_.begin(), fdlTag_.end(), INT64_MIN); yChunk_ = INT64_MIN;
        start_ = W_ = refW_ = start; fedW_.store(start); refWa_.store(start); lastFrame_ = rt::floorDiv(start - off_, H_);
        doneSeg_.store(rt::floorDiv(start, H_) - 1); stats = {}; late.store(0); refLate.store(0);
        busy_.store(false, std::memory_order_release);
    }
    int latency() const { return La_; }           // the plugin reports this
    int lookahead() const { return La_; }
    int budget() const { return G_; }
    int taps() const { return NF_; }
    bool hasRef() const { return hasRef_; }

    // ---------------------------------------------------------------- audio thread
    // own audio, n samples at song position ownPos() (contiguous calls)
    void feed(const float* inL, const float* inR, int n) {
        for (int i = 0; i < n; ++i) {
            const int64_t p = W_ + i; xL_.set(p, inL[i]); xR_.set(p, inR[i]);
            if (rt::floorDiv(p + 1, B_) * B_ == p + 1) finishBlock(rt::floorDiv(p, B_), false);
            if (rt::floorDiv(p + 1, P_) * P_ == p + 1) inputSpectrum(rt::floorDiv(p, P_));
        }
        W_ += n; fedW_.store(W_, std::memory_order_release);
    }
    // the reference, n samples at refPos() (contiguous; may run ahead of or behind feed()); null = silence
    void feedRef(const float* L, const float* R, int n) {
        if (!hasRef_) { refW_ += n; return; }
        for (int i = 0; i < n; ++i) { const int64_t p = refW_ + i; rM_.set(p, L ? 0.5f * (L[i] + R[i]) : 0.f);
            if (rt::floorDiv(p + 1, B_) * B_ == p + 1) finishBlock(rt::floorDiv(p, B_), true); }
        refW_ += n; refWa_.store(refW_, std::memory_order_release);
    }
    int64_t ownPos() const { return W_; }
    int64_t refPos() const { return refW_; }
    // the reference must reach this position (exclusive) before the next render() of n samples (offline: wait for it)
    int64_t refNeeded(int n) const { return hasRef_ ? horizon(rt::floorDiv(W_ + n - La_ - 1, H_)) : INT64_MIN; }
    // n samples of output: song positions [ownPos() - La - n, ownPos() - La) (call after feed)
    void render(float* outL, float* outR, int n) {
        const int64_t q0 = W_ - La_ - n;
        for (int i = 0; i < n; ++i) { const int64_t q = q0 + i, b = rt::floorDiv(q, P_);
            if (b != yChunk_) { computeChunk(b); yChunk_ = b; }
            outL[i] = ycL_[(size_t)(q - b * P_)]; outR[i] = ycR_[(size_t)(q - b * P_)]; }
    }
    // the input itself at the positions render() outputs (call after feed): the dry path at the same latency
    void dry(float* outL, float* outR, int n) const { const int64_t q0 = W_ - La_ - n; for (int i = 0; i < n; ++i) { const bool ok = q0 + i >= start_; outL[i] = ok ? xL_(q0 + i) : 0.f; outR[i] = ok ? xR_(q0 + i) : 0.f; } }
    // 4.5 compatible: feed own + reference at the same positions, render (output delayed by latency())
    void process(const float* inL, const float* inR, const float* refL, const float* refR, float* outL, float* outR, int n) {
        feed(inL, inR, n); if (refW_ < W_) feedRef(refL, refR, n); render(outL, outR, n);
    }

    // ---------------------------------------------------------------- any thread (the worker, or render when it is late)
    // Analyses every segment whose data is there. -1 = another thread is at it; else the number of segments done.
    int work() {
        if (busy_.exchange(true, std::memory_order_acquire)) return -1;
        int did = 0;
        for (;;) { const int64_t j = doneSeg_.load(std::memory_order_relaxed) + 1, h = horizon(j);
            if (h > fedW_.load(std::memory_order_acquire) || (hasRef_ && h > refWa_.load(std::memory_order_acquire))) break;
            const auto t0 = std::chrono::steady_clock::now(); analyseSegment(j); stats.workS += std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
            doneSeg_.store(j, std::memory_order_release); ++did; }
        busy_.store(false, std::memory_order_release);
        return did;
    }
    bool pending() const { const int64_t h = horizon(doneSeg_.load(std::memory_order_relaxed) + 1); return h <= fedW_.load(std::memory_order_acquire) && (!hasRef_ || h <= refWa_.load(std::memory_order_acquire)); }

    struct Stats { int segments = 0, framesActive = 0, kernelsBuilt = 0; double maxAbsThetaDeg = 0, maxAbsRepairDeg = 0, workS = 0; } stats;   // analysis side
    std::atomic<int> late { 0 }, refLate { 0 };   // segments the audio thread analysed itself / had to complete with a silent reference

private:
    struct KSlot { int64_t tag = INT64_MIN; bool ident = true; std::vector<cplx> L, R; };
    int64_t horizon(int64_t j) const { return j * H_ + La_ - G_; }   // segment j's kernel uses samples < horizon(j)
    int64_t frameEnd(int64_t f) const { return f * H_ + off_; }

    // ------------------------------------------------ gate
    void finishBlock(int64_t b, bool ref) {
        double e = 0; const double thr = std::pow(10.0, s_.gate.gateDb / 10);
        if (ref) { for (int64_t k = b * B_; k < (b + 1) * B_; ++k) e += (double)rM_(k) * rM_(k); rflag_[(size_t)(b & (int64_t)(rflag_.size() - 1))] = e / B_ > thr; }   // mid of the ref
        else { for (int64_t k = b * B_; k < (b + 1) * B_; ++k) e += 0.5 * ((double)xL_(k) * xL_(k) + (double)xR_(k) * xR_(k)); flag_[(size_t)(b & (int64_t)(flag_.size() - 1))] = e / B_ > thr; }
    }
    bool flagAt(const std::vector<uint8_t>& f, int64_t b) const { return b >= rt::floorDiv(start_, B_) && f[(size_t)(b & (int64_t)(f.size() - 1))]; }
    bool frameActive(int64_t f, const std::vector<uint8_t>& fl) const {   // an open, complete gate block in the frame's newest hop
        const int64_t e = frameEnd(f); for (int64_t b = rt::floorDiv(e - H_, B_); b <= rt::floorDiv(e, B_) - 1; ++b) if (flagAt(fl, b)) return true; return false;
    }
    float gateW(int64_t i) const { return flagAt(flag_, rt::floorDiv(i, B_) - gateShift_) ? 1.f : 0.f; }

    // ------------------------------------------------ convolver (audio thread): uniformly partitioned overlap-save, stereo packed
    void inputSpectrum(int64_t i) {   // X_i = FFT of x[(i-1)P, (i+1)P), split into L and R half spectra
        const int N = 2 * P_; for (int t = 0; t < N; ++t) { const int64_t p = (i - 1) * P_ + t; zbuf_[(size_t)t] = cplx(xL_(p), xR_(p)); }
        fft2P_->transform(zbuf_); const size_t s = (size_t)(i & (Sf_ - 1)) * (P_ + 1);
        for (int k = 0; k <= P_; ++k) { const cplx a = zbuf_[(size_t)k], b = std::conj(zbuf_[(size_t)((N - k) % N)]); fdlL_[s + k] = 0.5 * (a + b); fdlR_[s + k] = cplx(0, -0.5) * (a - b); }
        fdlTag_[(size_t)(i & (Sf_ - 1))] = i;
    }
    void convolve(int64_t i, const KSlot& k, std::vector<float>& out) {   // z[iP, iP+P) -> out (L in [0,P), R in [P,2P))
        std::fill(acc_.begin(), acc_.end(), cplx(0, 0)); const int N = 2 * P_; cplx* AL = acc_.data(); cplx* AR = acc_.data() + P_ + 1;   // acc_: 2P + 2
        for (int m = 0; m < Kp_; ++m) { const int64_t xi = i - m; const size_t s = (size_t)(xi & (Sf_ - 1)); if (fdlTag_[s] != xi) continue;
            const cplx* XL = &fdlL_[s * (P_ + 1)]; const cplx* XR = &fdlR_[s * (P_ + 1)]; const cplx* HL = &k.L[(size_t)m * (P_ + 1)]; const cplx* HR = &k.R[(size_t)m * (P_ + 1)];
            for (int b = 0; b <= P_; ++b) { AL[b] += XL[b] * HL[b]; AR[b] += XR[b] * HR[b]; } }
        // W = YL + i YR (both Hermitian): IFFT -> yL + i yR
        for (int b = 0; b <= P_; ++b) zbuf_[(size_t)b] = AL[b] + cplx(0, 1) * AR[b];
        for (int b = 1; b < P_; ++b) zbuf_[(size_t)(N - b)] = std::conj(AL[b]) + cplx(0, 1) * std::conj(AR[b]);
        fft2P_->transform(zbuf_, true);
        for (int t = 0; t < P_; ++t) { out[(size_t)t] = (float)(zbuf_[(size_t)(P_ + t)].real() / N); out[(size_t)(P_ + t)] = (float)(zbuf_[(size_t)(P_ + t)].imag() / N); }
    }
    const KSlot* slotFor(int64_t j) const { const auto& k = slot_[(size_t)(j & 3)]; return k.tag == j ? &k : nullptr; }
    void ensureAnalysed(int64_t j) {
        if (doneSeg_.load(std::memory_order_acquire) >= j) return;
        if (hasRef_ && refW_ < horizon(j)) { const int64_t m = horizon(j) - refW_; for (int64_t t = 0; t < m; ++t) { const int64_t p = refW_ + t; rM_.set(p, 0.f); if (rt::floorDiv(p + 1, B_) * B_ == p + 1) finishBlock(rt::floorDiv(p, B_), true); }
            refW_ += m; refWa_.store(refW_, std::memory_order_release); refLate.fetch_add(1, std::memory_order_relaxed); }
        bool mine = false;
        while (doneSeg_.load(std::memory_order_acquire) < j) { const int d = work(); if (d > 0) mine = true; else if (d < 0) std::this_thread::yield(); }
        if (mine) late.fetch_add(1, std::memory_order_relaxed);
    }
    void computeChunk(int64_t b) {   // output song positions [bP, bP+P) (one segment)
        const int64_t q0 = b * P_, j = rt::floorDiv(q0, H_);
        if (j >= rt::floorDiv(start_, H_)) ensureAnalysed(j);
        const KSlot* kn = slotFor(j); const KSlot* ko = slotFor(j - 1); const bool idN = !kn || kn->ident, idO = !ko || ko->ident;
        static const KSlot none; if (!kn) kn = &none; if (!ko) ko = &none;
        bool anyOpen = s_.creative;
        if (!s_.creative) { double acc = 0; for (int64_t i = q0 + R_ / 2 - R_ + 1; i <= q0 + R_ / 2; ++i) acc += gateW(i);
            for (int t = 0; t < P_; ++t) { if (t) acc += gateW(q0 + t + R_ / 2) - gateW(q0 + t + R_ / 2 - R_); ga_[(size_t)t] = (float)(acc / R_); anyOpen |= acc > 0; } }
        else std::fill(ga_.begin(), ga_.end(), 1.f);
        if ((idN && idO) || !anyOpen) { for (int t = 0; t < P_; ++t) { ycL_[(size_t)t] = xL_(q0 + t); ycR_[(size_t)t] = xR_(q0 + t); } }
        else mixChunk(b, j, *ko, *kn, idO, idN);
        if (q0 < start_) for (int t = 0; t < P_ && q0 + t < start_; ++t) ycL_[(size_t)t] = ycR_[(size_t)t] = 0.f;   // nothing before the start (RtStream sums a draining node there)
    }
    void mixChunk(int64_t b, int64_t j, const KSlot& ko, const KSlot& kn, bool idO, bool idN) {
        const int64_t q0 = b * P_;
        const int64_t zi = b + c0_ / P_;
        if (!idO) convolve(zi, ko, yo_); if (!idN) convolve(zi, kn, yn_);
        for (int t = 0; t < P_; ++t) { const int64_t q = q0 + t; const float w = (float)(0.5 - 0.5 * std::cos(M_PI * ((double)(q - j * H_) + 0.5) / H_));
            for (int ch = 0; ch < 2; ++ch) { const float dry = ch ? xR_(q) : xL_(q), o = idO ? dry : yo_[(size_t)(ch * P_ + t)], nw = idN ? dry : yn_[(size_t)(ch * P_ + t)];
                const float wet = o + w * (nw - o); (ch ? ycR_ : ycL_)[(size_t)t] = dry + ga_[(size_t)t] * (wet - dry); } }
    }

    // ------------------------------------------------ analysis of frame f (ends at frameEnd(f), exclusive)
    void analyse(int64_t f) {
        const int64_t e = frameEnd(f);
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

    // ------------------------------------------------ segment j's kernel, from samples < horizon(j)
    void analyseSegment(int64_t j) {
        const int64_t fN = rt::floorDiv(horizon(j) - off_, H_);
        for (int64_t f = lastFrame_ + 1; f <= fN; ++f) analyse(f);
        lastFrame_ = std::max(lastFrame_, fN); ++stats.segments;
        if (hasRef_) estimateAlign();
        if (s_.repair) estimateRepair(std::min(rt::floorDiv((j + 3 + s_.repairFrames / 2) * H_ - off_, H_), fN), s_.repairFrames, prevRaw_);
        if (s_.repair && s_.releaseMs > 0) {   // attack/release over the last Ns segments' raw targets, from 0 (bounded, bit-exact on locate)
            const size_t slot = (size_t)(segN_ % Ns_) * Bn_; for (size_t k = 0; k < Bn_; ++k) rawHist_[slot + k] = c_[k]; ++segN_;
            const double aA = std::exp(-H_ / (sr_ * s_.attackMs / 1000)), aR = std::exp(-H_ / (sr_ * s_.releaseMs / 1000)); std::vector<double> cur(Bn_, 0.0);
            for (int64_t i = std::max<int64_t>(0, segN_ - Ns_); i < segN_; ++i) { const size_t sl = (size_t)(i % Ns_) * Bn_;
                for (size_t k = 0; k < Bn_; ++k) { double t = rawHist_[sl + k]; while (t - cur[k] > M_PI) t -= 2 * M_PI; while (t - cur[k] < -M_PI) t += 2 * M_PI;
                    const double a = std::abs(t) > std::abs(cur[k]) ? aA : aR; cur[k] = a * cur[k] + (1 - a) * t; } }
            c_ = cur; }
        buildKernels(j);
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
        if (s_.strength < 1) for (auto& v : theta_) v *= (float)s_.strength;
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
    void buildKernels(int64_t j) {   // slot j: phase-only FIR per channel (NF taps, centre c0), as partition spectra
        bool id = true; for (float v : theta_) id &= std::abs(v) < 1e-6f; for (double v : c_) id &= std::abs(v) < 1e-6;
        auto& k = slot_[(size_t)(j & 3)]; k.ident = id;
        if (!id) {
            std::vector<double> pL((size_t)Nb_ / 2 + 1), pR(pL.size());
            for (int f = 0; f <= Nb_ / 2; ++f) {
                const double hz = (double)f * sr_ / Nb_, th = hasRef_ ? rt::wrapInterp(theta_, hz / cs_.binHz) : 0.0;
                const int b = bk_[(size_t)f]; const double c = s_.repair ? bw_[(size_t)f] * c_[(size_t)b] + (1 - bw_[(size_t)f]) * (b + 1 < (int)Bn_ ? c_[(size_t)b + 1] : 0.0) : 0.0;
                pL[(size_t)f] = th - c / 2; pR[(size_t)f] = th + c / 2;
            }
            auto part = [&](const std::vector<double>& ph, std::vector<cplx>& Hs) {
                auto h = rt::phaseFir(ph, Nb_);
                if (NF_ < Nb_) { std::vector<float> c((size_t)NF_); const int taper = NF_ / 10;   // the centre NF taps, re-tapered
                    for (int n = 0; n < NF_; ++n) { double w = 1; if (n < taper) w = 0.5 - 0.5 * std::cos(M_PI * n / taper); else if (n > NF_ - 1 - taper) w = 0.5 - 0.5 * std::cos(M_PI * (NF_ - 1 - n) / taper);
                        c[(size_t)n] = (float)(h[(size_t)(Nb_ / 2 - c0_ + n)] * w); }
                    h.swap(c); }
                std::vector<cplx> buf((size_t)2 * P_); const auto& F = fftOf(2 * P_);
                for (int m = 0; m < Kp_; ++m) { std::fill(buf.begin(), buf.end(), 0.0); for (int t = 0; t < P_; ++t) buf[(size_t)t] = h[(size_t)(m * P_ + t)];
                    F.transform(buf); for (int b = 0; b <= P_; ++b) Hs[(size_t)m * (P_ + 1) + b] = buf[(size_t)b]; } };
            part(pL, k.L); part(pR, k.R); ++stats.kernelsBuilt;
        }
        k.tag = j;
    }

    int AN_ = 16384, sr_ = 44100, La_ = 2048, H_ = 2048, G_ = 0, off_ = 0, P_ = 128, c0_ = 1024, NF_ = 2048, Kp_ = 16, Nb_ = 2048, Sf_ = 64;
    int B_ = 882, R_ = 220, gateShift_ = 0, K_ = 0, Wf_ = 1, aCount_ = 0, aHead_ = 0, RS_ = 16;
    bool hasRef_ = false;
    int64_t start_ = 0, W_ = 0, refW_ = 0, lastFrame_ = 0, yChunk_ = INT64_MIN;
    std::atomic<int64_t> fedW_ { 0 }, refWa_ { 0 }, doneSeg_ { -1 }; std::atomic<bool> busy_ { false };
    RtSettings s_; am::Profile prof_;
    rt::Ring xL_, xR_, rM_; std::vector<uint8_t> flag_, rflag_;
    am::CrossSpectra cs_; std::vector<double> win_, rwin_, aN_, aR_; std::vector<cplx> aC_;
    twotrack::detail::BandGrid grid_; size_t Bn_ = 0; std::vector<cplx> rC_; std::vector<double> rP_, prevRaw_, c_, rawHist_; int Ns_ = 1; int64_t segN_ = 0; std::vector<int64_t> rTag_;
    std::vector<float> theta_; std::vector<int> bk_; std::vector<double> bw_;
    std::array<KSlot, 4> slot_; std::vector<cplx> fdlL_, fdlR_; std::vector<int64_t> fdlTag_;
    std::unique_ptr<FFT> fft2P_; std::vector<cplx> zbuf_, acc_; std::vector<float> yo_, yn_, ycL_, ycR_, ga_;
};

// Analysis workers for RtNodes (4.6): threads that run work() on every registered node. Framework free.
class RtWorkerPool {
public:
    explicit RtWorkerPool(int threads) { for (int i = 0; i < std::max(1, threads); ++i) th_.emplace_back([this] { loop(); }); }
    ~RtWorkerPool() { quit_ = true; for (auto& t : th_) t.join(); }
    void add(const std::shared_ptr<RtNode>& n) { std::lock_guard<std::mutex> g(m_); nodes_.push_back(n); }
    void remove(const RtNode* n) { std::lock_guard<std::mutex> g(m_); nodes_.erase(std::remove_if(nodes_.begin(), nodes_.end(), [n](auto& p) { return p.get() == n; }), nodes_.end()); }
    std::function<void()> jitter;   // tests: called before each work() (sleeps), to shake the timing
private:
    void loop() {
        std::vector<std::shared_ptr<RtNode>> snap;
        while (!quit_) {
            { std::lock_guard<std::mutex> g(m_); snap = nodes_; }
            int did = 0; for (auto& n : snap) if (n->pending()) { if (jitter) jitter(); did += std::max(0, n->work()); }
            const bool none = snap.empty(); snap.clear(); if (!did) std::this_thread::sleep_for(std::chrono::microseconds(none ? 5000 : 500));
        }
    }
    std::mutex m_; std::vector<std::shared_ptr<RtNode>> nodes_; std::vector<std::thread> th_; std::atomic<bool> quit_ { false };
};

// One plugin instance's stream (4.6): song-position bookkeeping around two RtNodes. A jump in song position (locate, loop)
// resets the idle node at the new position and lets the old one drain its last La samples, summed into the output, so a
// loop has no gap. The draining node is fed the new audio as its continuation (as a plain FIR would see the splice); the
// new node outputs nothing before its start. The reference comes from an RtRefSource (the reference instance's ring) at the same song
// positions. Audio thread: process() only (no allocation, no locks); prepare() on another thread while processing is off.
struct RtRefSource {   // the reference's audio by song position
    virtual ~RtRefSource() = default;
    virtual int64_t begin() const = 0;   // first valid position (after its last jump)
    virtual int64_t end() const = 0;     // written up to here (exclusive)
    virtual void read(int64_t pos, int n, float* L, float* R) const = 0;   // [pos, pos+n) within [begin, end)
};
class RtStream {
public:
    void prepare(int sr, const RtSettings& s, bool hasRef, int maxBlock, RtWorkerPool* pool) {
        if (pool_) for (auto& n : nd_) if (n) pool_->remove(n.get());
        pool_ = pool; maxBlock_ = std::max(1, maxBlock);
        for (auto& n : nd_) { n = std::make_shared<RtNode>(); n->prepare(sr, s, hasRef, 0); if (pool) pool->add(n); }
        a_ = 0; drain_ = 0; fresh_ = true; next_ = INT64_MIN; tL_.assign((size_t)maxBlock_, 0.f); tR_ = tL_; dL_ = tL_; dR_ = tL_; wet_ = 1.f; ramp_ = 1.f / std::max(1.f, 0.010f * sr);
    }
    ~RtStream() { if (pool_) for (auto& n : nd_) if (n) pool_->remove(n.get()); }
    int latency() const { return nd_[0] ? nd_[0]->latency() : 0; }
    const RtNode* node() const { return nd_[(size_t)a_].get(); }
    // the reference position the next process(pos, n) needs (exclusive); INT64_MIN = none
    int64_t refNeeded(int64_t pos, int n) const { const auto& d = *nd_[(size_t)a_]; return pos != d.ownPos() ? INT64_MIN : d.refNeeded(n); }
    // own audio at song positions [pos, pos+n) -> out (delayed by latency()); ref: null = none (transport stopped)
    // dry: pass the input through at the same latency (Process on solo OFF and this node soloed)
    void process(int64_t pos, const float* inL, const float* inR, float* outL, float* outR, int n, const RtRefSource* ref, bool dry = false) {
        if (n > maxBlock_) { for (int o = 0; o < n; o += maxBlock_) { const int m = std::min(maxBlock_, n - o); process(pos + o, inL + o, inR + o, outL + o, outR + o, m, ref, dry); } return; }
        if (pos != next_) {   // a jump: the active node drains, the other one starts at pos
            if (!fresh_) { drain_ = nd_[(size_t)a_]->latency(); a_ ^= 1; ++jumps; }
            nd_[(size_t)a_]->reset(pos); fresh_ = false;
        }
        next_ = pos + n; RtNode& d = *nd_[(size_t)a_]; RtNode* o = drain_ > 0 ? nd_[(size_t)(a_ ^ 1)].get() : nullptr;
        d.feed(inL, inR, n);                          // every read of the input before any write of the output (in place is fine)
        if (o) o->feed(inL, inR, n);                  // the old stream goes on with the new audio: its FIR runs continuously over the splice
        if (d.hasRef()) feedRef(d, ref);
        if (dry || wet_ < 1.f) d.dry(dL_.data(), dR_.data(), n);
        d.render(outL, outR, n);
        if (o) { if (o->refPos() < o->ownPos()) o->feedRef(nullptr, nullptr, (int)(o->ownPos() - o->refPos()));
            o->render(tL_.data(), tR_.data(), n); for (int i = 0; i < n; ++i) { outL[i] += tL_[(size_t)i]; outR[i] += tR_[(size_t)i]; } drain_ -= n; }
        if (dry || wet_ < 1.f) {   // solo with Process on solo OFF: the delayed input, 10 ms ramps
            const float tgt = dry ? 0.f : 1.f;
            for (int i = 0; i < n; ++i) { wet_ = tgt > wet_ ? std::min(tgt, wet_ + ramp_) : std::max(tgt, wet_ - ramp_);
                outL[i] = dL_[(size_t)i] + wet_ * (outL[i] - dL_[(size_t)i]); outR[i] = dR_[(size_t)i] + wet_ * (outR[i] - dR_[(size_t)i]); } }
    }
    int jumps = 0;
private:
    void feedRef(RtNode& d, const RtRefSource* ref) {
        if (!ref) { if (d.refPos() < d.ownPos()) d.feedRef(nullptr, nullptr, (int)(d.ownPos() - d.refPos())); return; }
        const int64_t lim = d.ownPos() + 8 * (int64_t)maxBlock_, b = ref->begin(), e = std::min(ref->end(), lim);
        while (d.refPos() < e) {
            const int64_t p = d.refPos(); int m = (int)std::min<int64_t>(maxBlock_, e - p);
            if (p < b) { m = (int)std::min<int64_t>(m, b - p); d.feedRef(nullptr, nullptr, m); continue; }   // before the reference's start: silence
            ref->read(p, m, tL_.data(), tR_.data()); d.feedRef(tL_.data(), tR_.data(), m);
        }
    }
    std::array<std::shared_ptr<RtNode>, 2> nd_; RtWorkerPool* pool_ = nullptr; int a_ = 0, maxBlock_ = 512; int64_t drain_ = 0, next_ = INT64_MIN; bool fresh_ = true;
    std::vector<float> tL_, tR_, dL_, dR_; float wet_ = 1.f, ramp_ = 0.01f;
};

// Whole-stream helper: feed x (and ref) in host blocks from song position `start`; returns the output re-aligned to song
// position (latency removed), samples before start + latency are the dry input. refLag: the reference arrives this many
// samples late (as a sibling track one block behind in Live); pool: run the analysis on worker threads (else inline).
inline Stereo rtRun(const Stereo& x, const Stereo* ref, int sr, const RtSettings& s, int block = 512, int64_t start = 0, RtNode::Stats* st = nullptr,
                    int refLag = 0, RtWorkerPool* pool = nullptr, int* lateOut = nullptr) {
    auto nd = std::make_shared<RtNode>(); nd->prepare(sr, s, ref != nullptr, start); if (pool) pool->add(nd);
    const int D = nd->latency(); const int64_t n = (int64_t)x.size();
    Stereo y = x; std::vector<float> zl((size_t)block), zr((size_t)block), oL((size_t)block), oR((size_t)block), rl((size_t)block), rr((size_t)block);
    for (int64_t p = start; p < n + D; p += block) {
        const int m = block; for (int i = 0; i < m; ++i) { const int64_t k = p + i; const bool in = k < n; zl[(size_t)i] = in ? x.L[(size_t)k] : 0.f; zr[(size_t)i] = in ? x.R[(size_t)k] : 0.f; }
        nd->feed(zl.data(), zr.data(), m);
        if (ref) while (nd->refPos() + m <= p + m - refLag) { const int64_t r0 = nd->refPos();
            for (int i = 0; i < m; ++i) { const int64_t k = r0 + i; const bool in = k >= 0 && k < (int64_t)ref->size(); rl[(size_t)i] = in ? ref->L[(size_t)k] : 0.f; rr[(size_t)i] = in ? ref->R[(size_t)k] : 0.f; }
            nd->feedRef(rl.data(), rr.data(), m); }
        nd->render(oL.data(), oR.data(), m);
        for (int i = 0; i < m; ++i) { const int64_t q = p + i - D; if (q >= start && q < n) { y.L[(size_t)q] = oL[(size_t)i]; y.R[(size_t)q] = oR[(size_t)i]; } }
    }
    if (pool) { pool->remove(nd.get()); while (nd->work() < 0) std::this_thread::yield(); }
    if (st) *st = nd->stats; if (lateOut) *lateOut = nd->late.load() + 1000 * nd->refLate.load();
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
