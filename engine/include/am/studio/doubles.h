// Auto Malign Studio: vocal doubles.
//  flamFix (v2): line a double's consonants up with its reference, transparently. Overall offset (+-40 ms), anchors
//           per reference consonant (+-25 ms around it, corr > 0.6, neighbour outliers dropped, < 5 ms left alone),
//           an offset curve held flat at consonants and ramped between (max 6 % stretch while singing), applied with a
//           pitch-preserving WSOLA warp. No cuts: nothing repeats or drops out; with no offset the output is the input.
//  split:   per time-frequency bin (smoothed ~46 ms and 1/6 octave) the double = common part (its local projection on
//           the reference, phase-locked to it) + difference (the rest). Mono combing lives only in the common part,
//           so locking it removes the comb; the difference sums by power.
#pragma once
#include "learn.h"
#include <algorithm>
#include <climits>
#include <cmath>
#include <vector>

namespace am::studio {

struct FlamReport { double overallMs = 0; int moved = 0, considered = 0; double alignBefore = 0, alignAfter = 0; };

namespace detail {
inline double corrAt(const std::vector<float>& a, size_t a0, const std::vector<float>& b, long b0, size_t len) {
    if (b0 < 0 || (size_t)b0 + len > b.size() || a0 + len > a.size()) return -2;
    double ma = 0, mb = 0; for (size_t i = 0; i < len; ++i) { ma += a[a0 + i]; mb += b[(size_t)b0 + i]; } ma /= len; mb /= len;
    double sab = 0, saa = 0, sbb = 0;
    for (size_t i = 0; i < len; ++i) { const double x = a[a0 + i] - ma, y = b[(size_t)b0 + i] - mb; sab += x * y; saa += x * x; sbb += y * y; }
    return (saa > 1e-24 && sbb > 1e-24) ? sab / std::sqrt(saa * sbb) : -2;
}
inline double coincide(const std::vector<float>& re, const std::vector<float>& de, const std::vector<size_t>& ons, int sr, long shift = 0) {
    double s = 0; int n = 0; const size_t pre = sr / 50, len = (size_t)(0.07 * sr);
    for (auto o : ons) { if (o < pre) continue; const double c = corrAt(re, o - pre, de, (long)(o - pre) + shift, len); if (c > -2) { s += c; ++n; } }
    return n ? s / n : 0;
}
} // namespace detail

// Pitch-preserving time warp: output sample t plays source t + off[t / hop] (off in samples, per `hop` frame).
// WSOLA: Hann frames of N, hop N/2 (sums to 1); each frame starts where the offset wants it, nudged within +-tol to the
// best waveform match with the natural continuation of the previous frame. Where the offset is constant the nudge is 0
// and the frames tile the source exactly.
inline std::vector<float> warpWsola(const std::vector<float>& x, const std::vector<double>& off, size_t hop, int sr) {
    const size_t n = x.size(); const int N = sr >= 88200 ? 2048 : 1024, H = N / 2; const long tol = (long)(0.004 * sr);
    std::vector<float> win(N), out(n + N, 0.f); for (int i = 0; i < N; ++i) win[i] = (float)(0.5 - 0.5 * std::cos(2 * M_PI * i / N));
    auto at = [&](long i) { return i >= 0 && (size_t)i < n ? x[(size_t)i] : 0.f; };
    auto offAt = [&](long t) { if (off.empty()) return 0.0; const size_t f = (size_t)std::max(0L, t) / hop; return off[std::min(f, off.size() - 1)]; };
    long prev = LONG_MIN;
    for (long t = -H; t < (long)n; t += H) {
        const long want = t + (long)std::lround(offAt(t + H));
        long q = want;
        if (prev != LONG_MIN) {
            const long nat = prev + H;
            if (std::labs(nat - want) <= 1) q = nat;
            else {   // best match of this frame's first half with the continuation of the previous frame
                double bc = -1e30; for (long c = want - tol; c <= want + tol; ++c) { double v = 0; for (int i = 0; i < H; i += 2) v += (double)at(c + i) * at(nat + i); if (v > bc) { bc = v; q = c; } }
            }
        }
        for (int i = 0; i < N; ++i) { const long o = t + i; if (o >= 0 && o < (long)out.size()) out[(size_t)o] += win[i] * at(q + i); }
        prev = q;
    }
    out.resize(n); return out;
}

inline std::vector<float> flamFix(const std::vector<float>& dub, const std::vector<float>& ref, const TrackLearn& refL, const TrackLearn& dubL,
                                  int sr, double amount, FlamReport* rep = nullptr) {
    // reference onsets inside the regions where the double actually sings
    std::vector<size_t> ons;
    for (auto o : refL.onsets) for (auto& p : dubL.phrases) if (o >= p.a && o < p.b) { ons.push_back(o); break; }
    if (ons.size() < 3 || amount <= 0) { if (rep) *rep = {}; return dub; }
    const auto re = detail::hfEnvelope(ref, sr), de = detail::hfEnvelope(dub, sr);
    int bestMs = 0; double bestC = -3;
    for (int ms = -40; ms <= 40; ms += 5) { const double c = detail::coincide(re, de, ons, sr, (long)(ms * 1e-3 * sr)); if (c > bestC) { bestC = c; bestMs = ms; } }
    // anchors: the total offset (overall + local) per matched reference consonant, searched +-25 ms around the overall
    const long g = (long)(bestMs * 1e-3 * sr), L = (long)(0.025 * sr), step = std::max(1L, (long)(0.0005 * sr));
    const size_t pre = sr / 50, len = (size_t)(0.07 * sr), reach = (size_t)(L + std::labs(g));
    std::vector<std::pair<size_t, double>> an;
    for (auto o : ons) {
        if (o < pre + reach || o + len + reach > ref.size()) continue;
        double bc = -3; long bl = 0;
        for (long k = g - L; k <= g + L; k += step) { const double c = detail::corrAt(re, o - pre, de, (long)(o - pre) + k, len); if (c > bc) { bc = c; bl = k; } }
        if (bc > 0.6) an.push_back({ o, (double)bl });
    }
    // drop outliers: more than 12 ms from the median of their neighbours (2 each side)
    {
        std::vector<std::pair<size_t, double>> keep; const double lim = 0.012 * sr;
        for (size_t i = 0; i < an.size(); ++i) {
            std::vector<double> nb; for (size_t j = (i >= 2 ? i - 2 : 0); j < std::min(an.size(), i + 3); ++j) if (j != i) nb.push_back(an[j].second);
            if (nb.empty()) { keep.push_back(an[i]); continue; }
            std::nth_element(nb.begin(), nb.begin() + nb.size() / 2, nb.end());
            if (std::abs(an[i].second - nb[nb.size() / 2]) <= lim) keep.push_back(an[i]);
        }
        an.swap(keep);
    }
    // transparency: offsets inside the fusion window (< 5 ms) stay untouched; the amount scales the rest
    const double dead = 0.005 * sr; for (auto& a : an) a.second = std::abs(a.second) < dead ? 0.0 : a.second * amount;
    // offset curve per 10 ms frame: flat +-30 ms around each anchor (consonants are never stretched), ramps between,
    // then rate-limited to 6 % while the double sings (in its silences the offset may jump freely)
    const size_t hop = dubL.hopL > 0 ? (size_t)dubL.hopL : (size_t)(sr / 100), F = dub.size() / hop + 1;
    std::vector<double> off(F, 0.0);
    if (!an.empty()) {
        const double hold = 0.03 * sr;
        for (size_t f = 0; f < F; ++f) {
            const double t = (double)(f * hop); size_t k = 0; while (k < an.size() && (double)an[k].first + hold < t) ++k;
            if (k < an.size() && std::abs((double)an[k].first - t) <= hold) off[f] = an[k].second;
            else if (k == 0) off[f] = an[0].second;
            else if (k >= an.size()) off[f] = an.back().second;
            else { const double t0 = an[k - 1].first + hold, t1 = an[k].first - hold, u = t1 > t0 ? (t - t0) / (t1 - t0) : 1.0; off[f] = an[k - 1].second + std::clamp(u, 0.0, 1.0) * (an[k].second - an[k - 1].second); }
        }
        const double maxStep = 0.06 * (double)hop; auto activeAt = [&](size_t f) { return f < dubL.active.size() ? dubL.active[f] != 0 : true; };
        for (size_t f = 1; f < F; ++f) if (activeAt(f)) off[f] = std::clamp(off[f], off[f - 1] - maxStep, off[f - 1] + maxStep);
        for (size_t f = F - 1; f-- > 0;) if (activeAt(f)) off[f] = std::clamp(off[f], off[f + 1] - maxStep, off[f + 1] + maxStep);
    }
    bool any = false; for (double v : off) any |= std::abs(v) >= 0.5;
    auto out = any ? warpWsola(dub, off, hop, sr) : dub;
    if (rep) {
        int moved = 0; for (auto& a : an) moved += a.second != 0.0;
        rep->overallMs = bestMs * amount; rep->moved = moved; rep->considered = (int)ons.size();
        rep->alignBefore = detail::coincide(re, de, ons, sr); rep->alignAfter = detail::coincide(re, detail::hfEnvelope(out, sr), ons, sr);
    }
    return out;
}

// Smooth a per-bin, per-frame field over time (two-pass one-pole, ~frames) and frequency (box of `oct` octaves).
template <class T>
inline void smoothTF(std::vector<std::vector<T>>& A, double frames = 4, double oct = 1.0 / 6) {
    if (A.empty()) return;
    const size_t Tn = A.size(), K = A[0].size(); const double a = std::exp(-1.0 / frames);
    for (size_t k = 0; k < K; ++k) {
        T y = A[0][k]; for (size_t t = 0; t < Tn; ++t) { y = (T)(a * y + (1 - a) * A[t][k]); A[t][k] = y; }
        y = A[Tn - 1][k]; for (size_t t = Tn; t-- > 0;) { y = (T)(a * y + (1 - a) * A[t][k]); A[t][k] = y; }
    }
    const double r = std::pow(2.0, oct / 2) - 1; std::vector<T> c(K + 1);
    for (auto& row : A) {
        c[0] = T(0); for (size_t k = 0; k < K; ++k) c[k + 1] = c[k] + row[k];
        for (size_t k = 0; k < K; ++k) { const size_t w = std::max<size_t>(1, (size_t)(k * r)); const size_t lo = k > w ? k - w : 0, hi = std::min(K, k + w + 1); row[k] = (c[hi] - c[lo]) / (double)(hi - lo); }
    }
}

struct SplitResult { std::vector<float> common, difference; };
inline SplitResult split(const std::vector<float>& dub, const std::vector<float>& ref) {
    const auto D = stft(dub), X = stft(ref);
    const size_t Tn = std::min(D.frames.size(), X.frames.size()), K = (size_t)D.bins();
    std::vector<std::vector<cplx>> Sdx(Tn, std::vector<cplx>(K)); std::vector<std::vector<double>> Sxx(Tn, std::vector<double>(K));
    for (size_t t = 0; t < Tn; ++t) for (size_t k = 0; k < K; ++k) { Sdx[t][k] = D.frames[t][k] * std::conj(X.frames[t][k]); Sxx[t][k] = std::norm(X.frames[t][k]); }
    smoothTF(Sdx); smoothTF(Sxx);
    Spectrogram C = D, E = D;
    for (size_t t = 0; t < Tn; ++t)
        for (size_t k = 0; k < K; ++k) {
            const double sx = Sxx[t][k] + 1e-12; const cplx proj = Sdx[t][k] / sx * X.frames[t][k];
            C.frames[t][k] = std::abs(Sdx[t][k]) / sx * X.frames[t][k];   // common part, locked to the reference
            E.frames[t][k] = D.frames[t][k] - proj;                       // difference
        }
    return { istft(C), istft(E) };
}

} // namespace am::studio
