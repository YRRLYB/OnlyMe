#pragma once

#include "onlyme/types.hpp"
#include <cstdint>
#include <optional>
#include <span>

namespace onlyme {

struct SpeechGateConfig {
    GatePreset preset = GatePreset::Daily;
    float open_threshold = 0.55f;
    float close_threshold = 0.25f;
    uint32_t hold_ms = 320;      // Generous natural speech hold (no mid-sentence chopping)
    uint32_t attack_ms = 4;      // Fast, click-free 4 ms attack preserves first syllable ("别走")
    uint32_t release_ms = 220;   // Smooth dB-linear exponential tail fade-out
    float closed_gain = 0.0f;    // 0.0 = digital silence when fully closed

    // Compare time-aligned input and model output. A softer onset is allowed
    // only if the extractor preserved most of the signal.
    bool enable_residual_expander = true;
    float residual_open_db = -36.0f;
    float soft_open_db = -46.0f;
    float residual_close_db = -48.0f;
    float residual_open_suppress_db = 9.0f;
    float residual_close_suppress_db = 14.0f;
    float residual_close_ceiling_db = -34.0f;
    uint32_t residual_hold_ms = 320;

    // Impulsive click rejection: prevents isolated mechanical keystrokes from opening a closed gate.
    bool enable_click_rejection = true;

    // Controlled silence-gap state hygiene (P3):
    bool enable_silence_state_reset = true;
    float silence_rms_threshold = 0.003f;
    uint32_t silence_reset_ms = 600;

    static SpeechGateConfig from_preset(GatePreset p) noexcept;
};

class EnrolledSpeechGate {
public:
    explicit EnrolledSpeechGate(uint32_t sample_rate = 16000,
                                SpeechGateConfig cfg = SpeechGateConfig::from_preset(GatePreset::Daily)) noexcept;

    void configure(SpeechGateConfig cfg) noexcept;
    const SpeechGateConfig& config() const noexcept { return cfg_; }

    bool process_block(std::span<const float> raw_in_16k,
                       std::span<float> tse_out_16k,
                       std::optional<float> enrolled_prob,
                       std::optional<float> speaker_similarity = {},
                       bool verifier_enabled = false) noexcept;

    void reset() noexcept;
    float current_gain() const noexcept { return gain_ * identity_gain_; }
    bool is_open() const noexcept { return is_open_; }

private:
    bool looks_like_keyboard_click(std::span<const float> frame) noexcept;

    uint32_t sample_rate_ = 16000;
    SpeechGateConfig cfg_;
    bool is_open_ = true;
    float gain_ = 1.0f;
    uint32_t hold_samples_remaining_ = 0;
    uint32_t suppressed_samples_ = 0;
    uint32_t recent_voice_samples_ = 0;
    uint32_t resume_samples_ = 0;
    uint32_t verification_left_ = 0, mismatches_ = 0;
    bool verified_ = false, rejected_ = false;
    uint32_t match_hold_ = 0;
    uint32_t separation_hold_ = 0;
    float identity_gain_ = 1, identity_target_ = 1;
    float lp_click_state_ = 0.0f;
    uint32_t click_confirm_frames_ = 0;
    uint32_t quiet_samples_ = 0;
    bool silence_reset_armed_ = false;
};

}  // namespace onlyme
