#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace onlyme {

// First-order gentle high-pass filter (~80 Hz @ 16 kHz) for DC/rumble removal.
class GentleHighPass {
public:
    explicit GentleHighPass(float cutoff_hz = 80.0f, uint32_t sample_rate = 16000) noexcept;
    void set_enabled(bool enabled) noexcept { enabled_ = enabled; }
    bool enabled() const noexcept { return enabled_; }
    void process_inplace(std::span<float> buf) noexcept;
    void reset() noexcept { x1_ = 0.0f; y1_ = 0.0f; }

private:
    bool enabled_ = false;
    float alpha_ = 0.969f;
    float x1_ = 0.0f;
    float y1_ = 0.0f;
};

// Zero-latency biquad voice presence EQ.
class VoiceClarityEQ {
public:
    explicit VoiceClarityEQ(uint32_t sample_rate = 16000,
                            float center_hz = 3200.0f,
                            float gain_db = 2.5f,
                            float q = 0.9f) noexcept;
    void set_enabled(bool enabled) noexcept { enabled_ = enabled; }
    bool enabled() const noexcept { return enabled_; }
    void process_inplace(std::span<float> buf) noexcept;
    void reset() noexcept { z1_ = 0.0f; z2_ = 0.0f; }

private:
    bool enabled_ = false;
    float b0_ = 1.0f, b1_ = 0.0f, b2_ = 0.0f, a1_ = 0.0f, a2_ = 0.0f;
    float z1_ = 0.0f, z2_ = 0.0f;
};

// 16 -> 48 kHz interpolation and limited spectral extension, exclusively
// from gated model audio. There is no connection to the microphone input.
class WidebandVoice {
public:
    static constexpr size_t factor = 3, delay = 48; // delay in output samples
    WidebandVoice() noexcept;
    void reset() noexcept;
    size_t process(std::span<const float> wet, std::span<float> out, bool detail) noexcept;
private:
    static constexpr size_t phase_taps = 2 * delay / factor + 1;
    std::array<std::array<float, phase_taps>, factor> base_phase_{}, detail_phase_{};
    std::array<float, phase_taps> history_{};
    VoiceClarityEQ body_{16000, 380.0f, -1.25f, 0.82f};
    VoiceClarityEQ presence_{16000, 5550.0f, 2.8f, 0.78f};
    bool detail_ = false;
};

// Inspect short attacks inside the current model block. No extra buffering.
class KeyboardClickSuppressor {
public:
    explicit KeyboardClickSuppressor(uint32_t sample_rate = 16000) noexcept;
    void set_enabled(bool enabled) noexcept {
        if (enabled != enabled_) reset();
        enabled_ = enabled;
    }
    bool enabled() const noexcept { return enabled_; }
    void process_inplace(std::span<float> buf, std::span<const float> detector = {}) noexcept;
    void reset() noexcept;

private:
    bool enabled_ = true;
    size_t ms_, hold_ = 0;
    float recovery_;
    float prev_ = 0, prev2_ = 0, prev3_ = 0;
    float detector_prev_ = 0;
    float high_floor_ = 0, body_floor_ = 0;
    float body_gain_ = 1, high_gain_ = 1;
};

// Lookahead-free peak protector (soft knee above threshold + hard ceiling).
// Zero latency, zero heap allocations.
class PeakLimiter {
public:
    explicit PeakLimiter(float threshold = 0.89f, float ceiling = 0.98f) noexcept;
    void process_inplace(std::span<float> buf) noexcept;

private:
    float threshold_ = 0.89f;
    float ceiling_ = 0.98f;
};

// Short linear fade envelope to avoid clicks on mute/unmute/recovery transitions.
class TransitionFader {
public:
    explicit TransitionFader(uint32_t fade_samples = 80) noexcept;
    void trigger_fade_in() noexcept;
    void trigger_fade_out() noexcept;
    void set_silent() noexcept;
    void set_unity() noexcept;
    void apply_inplace(std::span<float> buf) noexcept;
    float current_gain() const noexcept { return gain_; }

private:
    uint32_t fade_samples_ = 80;
    float gain_ = 0.0f;
    float target_ = 0.0f;
    float step_ = 0.0f;
};

// Returns false if any sample is NaN/Inf (and zeroes the buffer on failure).
bool sanitize_finite_inplace(std::span<float> buf) noexcept;

double compute_rms(std::span<const float> x) noexcept;
float compute_peak(std::span<const float> x) noexcept;
double linear_to_dbfs(double v) noexcept;

struct EnrollmentClipCheck {
    bool ok = false;
    std::string reason;
    float rms_dbfs = -120.0f;
    float peak_dbfs = -120.0f;
    float clipped_ratio = 0.0f;
    size_t best_start_sample = 0;
};

// Matches bench/experiment.py best3(): selects highest-energy contiguous 3 s window
// at 16 kHz, while rejecting silent, non-finite, or severely clipped recordings.
EnrollmentClipCheck select_best_enrollment_window(std::span<const float> audio_16k,
                                                  uint32_t sample_rate,
                                                  uint32_t window_seconds,
                                                  std::vector<float>& out_window);

// For dynamic-length encoders (Agent10/Scicom): extracts up to max_seconds of active non-silent speech
// so normal, quiet, and louder callouts are all represented cleanly in the fixed enrollment embedding.
EnrollmentClipCheck select_active_enrollment_speech(std::span<const float> audio_16k,
                                                    uint32_t sample_rate,
                                                    uint32_t max_seconds,
                                                    std::vector<float>& out_speech);

// Select one contiguous speech-dense 3.0 s window for the fixed VoxLock encoder.
EnrollmentClipCheck build_dense_voxlock_reference(std::span<const float> audio_16k,
                                                  uint32_t sample_rate,
                                                  std::vector<float>& out_3s);

}  // namespace onlyme
