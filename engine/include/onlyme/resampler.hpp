#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace onlyme {

// Stateful anti-aliasing Kaiser-windowed sinc resampler.
// Supports arbitrary sample rates (e.g. 48000 <-> 16000, 44100 <-> 16000)
// and continuous bounded fractional drift correction (e.g. +-2000 ppm)
// with zero heap allocation during process().
class StatefulResampler {
public:
    // half_taps_at_min_rate: filter half-width measured in samples of min(in_rate, out_rate).
    // Default 16 => group delay = 16 samples @ 16kHz = 1.0 ms, >78 dB stopband attenuation (beta=8.0).
    StatefulResampler(uint32_t in_rate,
                      uint32_t out_rate,
                      uint32_t half_taps_at_min_rate = 16,
                      double kaiser_beta = 8.0, bool variable_rate = false);

    // Adjust fractional ratio smoothly for clock drift compensation.
    // ratio_scale = 1.0 means exact nominal out_rate / in_rate.
    // Clamped to [0.995, 1.005] (+-5000 ppm) for safety.
    void set_drift_scale(double ratio_scale) noexcept;
    double drift_scale() const noexcept { return drift_scale_; }
    double drift_ppm() const noexcept { return (drift_scale_ - 1.0) * 1e6; }

    uint32_t in_rate() const noexcept { return in_rate_; }
    uint32_t out_rate() const noexcept { return out_rate_; }

    // Nominal linear-phase group delay in output samples and milliseconds.
    double group_delay_out_samples() const noexcept;
    double group_delay_ms() const noexcept;
    // Capture starts with taps-1 zeros. At equal rates the filter is bypassed.
    size_t capture_delay_samples() const noexcept { return in_rate_ == out_rate_ ? 0 : half_taps_in_; }

    // Max possible output samples for a given input block size.
    size_t max_output_frames(size_t in_frames) const noexcept;

    // Process input block into pre-allocated output span. Zero heap allocations.
    // Returns number of output samples written.
    size_t process(std::span<const float> in, std::span<float> out) noexcept;

    void reset() noexcept;

private:
    static constexpr uint32_t kNumPhases = 256;

    uint32_t in_rate_ = 48000;
    uint32_t out_rate_ = 16000;
    uint32_t taps_ = 0;         // Full filter length in input samples
    uint32_t half_taps_in_ = 0; // Half filter width in input samples
    double nominal_step_ = 1.0; // Input samples consumed per 1 output sample
    double drift_scale_ = 1.0;
    bool variable_rate_ = false;
    double phase_pos_ = 0.0;    // Fractional offset within current input stream

    // Precomputed polyphase table: (kNumPhases + 1) * taps_
    std::vector<float> table_;
    // Sliding history buffer (allocated once in constructor)
    std::vector<float> history_;
    size_t hist_len_ = 0;
};

}  // namespace onlyme
