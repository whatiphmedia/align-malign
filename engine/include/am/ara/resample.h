// Offline sample-rate conversion for the ARA session store: a Kaiser-windowed sinc (32 zero crossings each side,
// beta 9, cutoff 0.97 x the lower Nyquist), polyphase with every phase's weights precomputed when the rate ratio is
// a small fraction (48000 -> 44100 = 147/160), else weights from a finely sampled kernel table. Each phase is
// normalised to unity gain. Whole buffers in, whole buffers out (no streaming state): that is all the store needs.
#pragma once
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <numeric>
#include <vector>

namespace am::ara {

class Resampler {
public:
    Resampler(double inRate, double outRate, int zeroCrossings = 32, double beta = 9.0)
        : in_(inRate), out_(outRate), zc_(zeroCrossings), beta_(beta) {
        cutoff_ = 0.97 * std::min(1.0, out_ / in_);
        half_ = (int)std::ceil(zc_ / cutoff_);                 // taps each side, in input samples
        const long long a = std::llround(in_), b = std::llround(out_);
        if (std::abs(in_ - (double)a) < 1e-9 && std::abs(out_ - (double)b) < 1e-9 && a > 0 && b > 0) {
            const long long g = std::gcd(a, b);
            if (b / g <= 4096) { L_ = (int)(b / g); M_ = (int)(a / g); }
        }
        if (L_ > 0) {                                             // exact polyphase weights
            w_.assign((size_t)L_ * (size_t)(2 * half_), 0.f);
            for (int p = 0; p < L_; ++p) phase(p / (double)L_, &w_[(size_t)p * (size_t)(2 * half_)]);
        } else {                                                  // fine kernel table (u in zero crossings)
            table_.resize((size_t)zc_ * kOver + 2);
            for (size_t i = 0; i < table_.size(); ++i) table_[i] = (float)kernel(i / (double)kOver);
        }
    }

    size_t outputLength(size_t n) const { return (size_t)std::floor((double)n * out_ / in_); }

    std::vector<float> process(const float* x, size_t n) const {
        const size_t m = outputLength(n);
        std::vector<float> y(m);
        const int taps = 2 * half_;
        std::vector<float> tmp((size_t)taps);
        for (size_t j = 0; j < m; ++j) {
            long long base; const float* w;
            if (L_ > 0) {
                const unsigned long long t = (unsigned long long)j * (unsigned long long)M_;
                base = (long long)(t / (unsigned long long)L_);
                w = &w_[(size_t)(t % (unsigned long long)L_) * (size_t)taps];
            } else {
                const double c = (double)j * in_ / out_;
                base = (long long)std::floor(c);
                phaseFromTable(c - (double)base, tmp.data());
                w = tmp.data();
            }
            const long long k0 = base - half_ + 1;
            double acc = 0;
            if (k0 >= 0 && k0 + taps <= (long long)n) {          // fast path: contiguous
                const float* xs = x + k0;
                float s = 0; for (int i = 0; i < taps; ++i) s += xs[i] * w[i];
                acc = s;
            } else {
                for (int i = 0; i < taps; ++i) { const long long k = k0 + i; if (k >= 0 && k < (long long)n) acc += (double)x[k] * w[i]; }
            }
            y[j] = (float)acc;
        }
        return y;
    }

private:
    static constexpr int kOver = 512;
    static double besselI0(double x) { double s = 1, t = 1; for (int k = 1; k < 40; ++k) { t *= (x / (2 * k)) * (x / (2 * k)); s += t; if (t < 1e-12 * s) break; } return s; }
    // u = distance in zero crossings (input samples x cutoff)
    double kernel(double u) const {
        u = std::abs(u); if (u >= zc_) return 0;
        const double r = u / zc_, win = besselI0(beta_ * std::sqrt(1 - r * r)) / besselI0(beta_);
        const double sinc = u < 1e-12 ? 1.0 : std::sin(M_PI * u) / (M_PI * u);
        return sinc * win;
    }
    // Weights for taps k = base-half+1 .. base+half, output position base+frac. Normalised to sum 1.
    void phase(double frac, float* w) const {
        double sum = 0; const int taps = 2 * half_;
        std::vector<double> d((size_t)taps);
        for (int i = 0; i < taps; ++i) { const double dist = (double)(i - half_ + 1) - frac; d[(size_t)i] = kernel(dist * cutoff_); sum += d[(size_t)i]; }
        for (int i = 0; i < taps; ++i) w[i] = (float)(sum != 0 ? d[(size_t)i] / sum : 0);
    }
    void phaseFromTable(double frac, float* w) const {
        double sum = 0; const int taps = 2 * half_;
        for (int i = 0; i < taps; ++i) {
            const double u = std::abs(((double)(i - half_ + 1) - frac) * cutoff_) * kOver;
            const size_t k = (size_t)u; float v = 0;
            if (k + 1 < table_.size()) { const double f = u - (double)k; v = (float)(table_[k] + f * (table_[k + 1] - table_[k])); }
            w[i] = v; sum += v;
        }
        if (sum != 0) for (int i = 0; i < taps; ++i) w[i] = (float)(w[i] / sum);
    }

    double in_, out_, cutoff_ = 1; int zc_, half_ = 1; double beta_;
    int L_ = 0, M_ = 0;
    std::vector<float> w_, table_;
};

} // namespace am::ara
