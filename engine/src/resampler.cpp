#include "onlyme/resampler.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <numbers>

namespace onlyme {

namespace {

// Modified Bessel function of the first kind I0(x) for Kaiser window.
double bessel_i0(double x) {
    double sum = 1.0;
    double term = 1.0;
    const double half_x = x * 0.5;
    for (int k = 1; k <= 30; ++k) {
        term *= (half_x / static_cast<double>(k));
        const double term_sq = term * term;
        sum += term_sq;
        if (term_sq < 1e-16 * sum) break;
    }
    return sum;
}

double sinc(double x) {
    if (std::abs(x) < 1e-12) return 1.0;
    const double px = std::numbers::pi * x;
    return std::sin(px) / px;
}

}  // namespace

StatefulResampler::StatefulResampler(uint32_t in_rate,
                                     uint32_t out_rate,
                                     uint32_t half_taps_at_min_rate,
                                     double kaiser_beta, bool variable_rate)
    : in_rate_(in_rate),
      out_rate_(out_rate),
      nominal_step_(static_cast<double>(in_rate) / static_cast<double>(out_rate)),
      variable_rate_(variable_rate) {
    // Bandwidth cutoff relative to input Nyquist (slightly below 0.5 to avoid aliasing).
    const double ratio = static_cast<double>(out_rate) / static_cast<double>(in_rate);
    const double cutoff = std::min(1.0, ratio) * 0.92;
    const double scale = std::max(1.0, static_cast<double>(in_rate) / static_cast<double>(out_rate));

    half_taps_in_ = std::max<uint32_t>(4, static_cast<uint32_t>(std::ceil(half_taps_at_min_rate * scale)));
    taps_ = 2 * half_taps_in_;

    table_.assign((kNumPhases + 1) * taps_, 0.0f);
    const double inv_i0 = 1.0 / bessel_i0(kaiser_beta);
    const double half_w = static_cast<double>(half_taps_in_);

    // Build (kNumPhases + 1) phases for fractional offset frac in [0, 1].
    // Filter centered at index (half_taps_in_ - 1) + frac.
    for (uint32_t p = 0; p <= kNumPhases; ++p) {
        const double frac = static_cast<double>(p) / static_cast<double>(kNumPhases);
        double sum = 0.0;
        float* row = table_.data() + p * taps_;
        for (uint32_t k = 0; k < taps_; ++k) {
            const double x = static_cast<double>(k) - (half_w - 1.0 + frac);
            const double norm = x / half_w;
            double w = 0.0;
            if (std::abs(norm) < 1.0) {
                w = bessel_i0(kaiser_beta * std::sqrt(1.0 - norm * norm)) * inv_i0;
            }
            const double h = cutoff * sinc(cutoff * x) * w;
            row[k] = static_cast<float>(h);
            sum += h;
        }
        // Normalize DC gain to 1.0 per phase to eliminate passband ripple / gain drift.
        if (std::abs(sum) > 1e-12) {
            const float inv_sum = static_cast<float>(1.0 / sum);
            for (uint32_t k = 0; k < taps_; ++k) {
                row[k] *= inv_sum;
            }
        }
    }

    // Pre-allocate history buffer with room for typical audio blocks (up to 8192 input frames).
    history_.assign(taps_ + 8192, 0.0f);
    reset();
}

void StatefulResampler::set_drift_scale(double ratio_scale) noexcept {
    drift_scale_ = std::clamp(ratio_scale, 0.995, 1.005);
}

double StatefulResampler::group_delay_out_samples() const noexcept {
    // Filter center is at (half_taps_in_ - 1) input samples from start of window.
    return (static_cast<double>(half_taps_in_) - 1.0) / nominal_step_;
}

double StatefulResampler::group_delay_ms() const noexcept {
    return group_delay_out_samples() * 1000.0 / static_cast<double>(out_rate_);
}

size_t StatefulResampler::max_output_frames(size_t in_frames) const noexcept {
    const double effective_step = nominal_step_ / drift_scale_;
    return static_cast<size_t>(std::ceil(static_cast<double>(in_frames) / effective_step)) + 8;
}

void StatefulResampler::reset() noexcept {
    // Initialize with (taps_ - 1) leading zeros so first sample starts with causal delay.
    hist_len_ = taps_ - 1;
    std::fill_n(history_.data(), hist_len_, 0.0f);
    phase_pos_ = 0.0;
}

size_t StatefulResampler::process(std::span<const float> in, std::span<float> out) noexcept {
    if (in.empty()) return 0;

    // Fast path: exact 1:1 rate and zero drift adjustment.
    if (!variable_rate_ && in_rate_ == out_rate_ && std::abs(drift_scale_ - 1.0) < 1e-9) {
        const size_t n = std::min(in.size(), out.size());
        std::memcpy(out.data(), in.data(), n * sizeof(float));
        return n;
    }

    size_t out_written = 0;
    size_t in_offset = 0;
    const double step = nominal_step_ / drift_scale_;
    const size_t max_chunk = history_.size() - (taps_ - 1);

    while (in_offset < in.size() && out_written < out.size()) {
        const size_t chunk = std::min(in.size() - in_offset, max_chunk);
        std::memcpy(history_.data() + hist_len_, in.data() + in_offset, chunk * sizeof(float));
        hist_len_ += chunk;
        in_offset += chunk;

        // We need indices [base .. base + taps_ - 1] to exist in history_[0 .. hist_len_ - 1].
        const double max_pos = static_cast<double>(hist_len_ - taps_);
        while (phase_pos_ <= max_pos && out_written < out.size()) {
            const size_t base = static_cast<size_t>(phase_pos_);
            const double frac = phase_pos_ - static_cast<double>(base);
            const double p_scaled = frac * static_cast<double>(kNumPhases);
            const uint32_t p0 = std::min<uint32_t>(static_cast<uint32_t>(p_scaled), kNumPhases - 1);
            const float alpha = static_cast<float>(p_scaled - static_cast<double>(p0));

            const float* c0 = table_.data() + p0 * taps_;
            const float* c1 = c0 + taps_;
            const float* x = history_.data() + base;

            float acc0 = 0.0f;
            float acc1 = 0.0f;
            for (uint32_t k = 0; k < taps_; ++k) {
                const float xv = x[k];
                acc0 += xv * c0[k];
                acc1 += xv * c1[k];
            }
            out[out_written++] = acc0 + alpha * (acc1 - acc0);
            phase_pos_ += step;
        }

        // Shift remaining tail to front of history_.
        const size_t consumed = std::min(static_cast<size_t>(phase_pos_), hist_len_ - (taps_ - 1));
        if (consumed > 0) {
            const size_t remaining = hist_len_ - consumed;
            std::memmove(history_.data(), history_.data() + consumed, remaining * sizeof(float));
            hist_len_ = remaining;
            phase_pos_ -= static_cast<double>(consumed);
        }
    }

    return out_written;
}

}  // namespace onlyme
