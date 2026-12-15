#include "onlyme/speech_gate.hpp"
#include "onlyme/dsp_utils.hpp"

#include <algorithm>
#include <cmath>
#include <numbers>

namespace onlyme {

SpeechGateConfig SpeechGateConfig::from_preset(GatePreset p) noexcept {
    SpeechGateConfig cfg;
    cfg.preset = p;
    switch (p) {
        case GatePreset::Off:
            cfg.open_threshold = 0.0f;
            cfg.close_threshold = 0.0f;
            cfg.hold_ms = 0;
            cfg.attack_ms = 4;
            cfg.release_ms = 10;
            cfg.closed_gain = 1.0f;
            cfg.enable_residual_expander = false;
            cfg.enable_click_rejection = false;
            cfg.enable_silence_state_reset = false;
            break;
        case GatePreset::Daily:
            cfg.soft_open_db = -49.0f;
            cfg.open_threshold = 0.50f;
            cfg.close_threshold = 0.20f;
            cfg.hold_ms = 350;
            cfg.attack_ms = 4;
            cfg.release_ms = 240;
            cfg.closed_gain = 0.0f;
            cfg.enable_residual_expander = true;
            cfg.residual_open_db = -38.0f;
            cfg.residual_close_db = -56.0f;
            cfg.residual_open_suppress_db = 10.0f;
            cfg.residual_close_suppress_db = 16.0f;
            cfg.residual_close_ceiling_db = -36.0f;
            cfg.residual_hold_ms = 350;
            cfg.enable_click_rejection = true;
            cfg.enable_silence_state_reset = true;
            cfg.silence_rms_threshold = 0.0008f;
            cfg.silence_reset_ms = 650;
            break;
        case GatePreset::Strict:
            cfg.soft_open_db = -46.0f;
            cfg.open_threshold = 0.65f;
            cfg.close_threshold = 0.30f;
            cfg.hold_ms = 280;
            cfg.attack_ms = 4;
            cfg.release_ms = 200;
            cfg.closed_gain = 0.0f;
            cfg.enable_residual_expander = true;
            cfg.residual_open_db = -33.0f;
            cfg.residual_close_db = -52.0f;
            cfg.residual_open_suppress_db = 7.5f;
            cfg.residual_close_suppress_db = 13.0f;
            cfg.residual_close_ceiling_db = -32.0f;
            cfg.residual_hold_ms = 280;
            cfg.enable_click_rejection = true;
            cfg.enable_silence_state_reset = true;
            cfg.silence_rms_threshold = 0.0008f;
            cfg.silence_reset_ms = 550;
            break;
        case GatePreset::AntiMosquito:
            cfg.soft_open_db = -35.0f;
            cfg.open_threshold = 0.72f;
            cfg.close_threshold = 0.35f;
            cfg.hold_ms = 220;
            cfg.attack_ms = 4;
            cfg.release_ms = 170;
            cfg.closed_gain = 0.0f;
            cfg.enable_residual_expander = true;
            cfg.residual_open_db = -29.0f;
            cfg.residual_close_db = -40.0f;
            cfg.residual_open_suppress_db = 6.0f;
            cfg.residual_close_suppress_db = 11.0f;
            cfg.residual_close_ceiling_db = -29.0f;
            cfg.residual_hold_ms = 220;
            cfg.enable_click_rejection = true;
            cfg.enable_silence_state_reset = true;
            cfg.silence_rms_threshold = 0.003f;
            cfg.silence_reset_ms = 500;
            break;
    }
    return cfg;
}

EnrolledSpeechGate::EnrolledSpeechGate(uint32_t sample_rate, SpeechGateConfig cfg) noexcept
    : sample_rate_(sample_rate), cfg_(cfg) {
    reset();
}

void EnrolledSpeechGate::configure(SpeechGateConfig cfg) noexcept {
    const bool reset_needed = cfg_.preset == GatePreset::Off || cfg.preset == GatePreset::Off ||
                              cfg.preset == GatePreset::AntiMosquito || cfg_.preset == GatePreset::AntiMosquito;
    cfg_ = cfg;
    if (reset_needed) reset();
}

void EnrolledSpeechGate::reset() noexcept {
    is_open_ = (cfg_.preset == GatePreset::Off);
    gain_ = is_open_ ? 1.0f : cfg_.closed_gain;
    hold_samples_remaining_ = 0;
    suppressed_samples_ = 0;
    recent_voice_samples_ = resume_samples_ = 0;
    verification_left_ = mismatches_ = match_hold_ = separation_hold_ = 0;
    verified_ = rejected_ = false;
    identity_gain_ = identity_target_ = 1;
    lp_click_state_ = 0.0f;
    click_confirm_frames_ = 0;
    quiet_samples_ = 0;
    silence_reset_armed_ = false;
}

bool EnrolledSpeechGate::looks_like_keyboard_click(std::span<const float> frame) noexcept {
    if (frame.size() < 16) return false;
    const double rc = 1.0 / (2.0 * std::numbers::pi * 1200.0);
    const float alpha = static_cast<float>((1.0 / static_cast<double>(sample_rate_)) /
                                           (rc + (1.0 / static_cast<double>(sample_rate_))));
    float lp = lp_click_state_;
    double lo_e = 0.0;
    double hi_e = 0.0;
    uint32_t zc = 0;
    float prev = frame[0];
    for (float s : frame) {
        lp += alpha * (s - lp);
        const float hi = s - lp;
        lo_e += static_cast<double>(lp) * lp;
        hi_e += static_cast<double>(hi) * hi;
        if ((s >= 0.0f && prev < 0.0f) || (s < 0.0f && prev >= 0.0f)) ++zc;
        prev = s;
    }
    lp_click_state_ = lp;

    const double lo_rms = std::sqrt(lo_e / static_cast<double>(frame.size()));
    const double hi_rms = std::sqrt(hi_e / static_cast<double>(frame.size()));
    const double zcr = static_cast<double>(zc) / static_cast<double>(frame.size());

    // Classic mechanical keystroke signature: HF energy dominates vocal body AND high zero-crossing rate.
    // Keep the crossing-rate threshold in crossings per second at both rates.
    return (hi_rms > 1.65 * (lo_rms + 1e-6)) && (zcr * sample_rate_ > 0.28 * 16000);
}

bool EnrolledSpeechGate::process_block(std::span<const float> raw_in_16k,
                                       std::span<float> tse_out_16k,
                                       std::optional<float> enrolled_prob,
                                       std::optional<float> speaker_similarity,
                                       bool verifier_enabled) noexcept {
    const uint32_t n = static_cast<uint32_t>(tse_out_16k.size());
    bool recommend_state_reset = false;

    if (cfg_.enable_silence_state_reset && !raw_in_16k.empty()) {
        const double in_rms = compute_rms(raw_in_16k);
        const double out_rms = compute_rms(tse_out_16k);
        if (in_rms < cfg_.silence_rms_threshold && out_rms < cfg_.silence_rms_threshold) {
            quiet_samples_ += n;
            // Without a speaker probability head, keep context across breaths.
            const auto silence_ms = enrolled_prob ? cfg_.silence_reset_ms : std::max(1200u, cfg_.silence_reset_ms);
            const uint32_t threshold_samples = (sample_rate_ * silence_ms) / 1000;
            if (quiet_samples_ >= threshold_samples && silence_reset_armed_) {
                recommend_state_reset = true;
                silence_reset_armed_ = false;
            }
        } else {
            quiet_samples_ = 0;
            silence_reset_armed_ = true;
        }
    }

    if (cfg_.preset == GatePreset::Off || n == 0) {
        is_open_ = true;
        gain_ = 1.0f;
        return recommend_state_reset;
    }

    // CAM++ checks overlap in time. Hold an established voice through ambiguous
    // scores, but attenuate repeated mismatches even if they are loud.
    const bool require_match = verifier_enabled && cfg_.preset == GatePreset::AntiMosquito;
    verification_left_ -= std::min(verification_left_, n);
    match_hold_ -= std::min(match_hold_, n);
    if (!verification_left_) {
        verified_ = rejected_ = false;
        mismatches_ = 0;
        identity_target_ = 1;
    }
    if (speaker_similarity) {
        const float low = cfg_.preset == GatePreset::Daily ? 0.10f :
                          cfg_.preset == GatePreset::AntiMosquito ? 0.20f : 0.14f;
        const float score = *speaker_similarity;
        verification_left_ = sample_rate_ * 9 / 10;
        if (score >= low + (require_match ? 0.075f : 0.05f)) {
            verified_ = true;
            rejected_ = false;
            match_hold_ = sample_rate_ * (require_match ? 4 : 7) / 10;
            mismatches_ = 0;
        } else if (score < low) {
            ++mismatches_;
            if (mismatches_ >= (verified_ ? 4u : 2u) && !match_hold_) {
                rejected_ = true;
                verified_ = false;
            }
        } else if (mismatches_) {
            --mismatches_;
        }
        // Keep this envelope independent of the level gate. A single weak
        // decision must not reset the phrase, its hangover or a soft onset.
        if (rejected_) {
            identity_target_ = score >= low ? 0.32f : (mismatches_ >= 3 ? 0.0f : 0.16f);
        } else {
            identity_target_ = 1;
        }
    }
    // Verification describes the previous speaker for a short time after an
    // interruption. If the separator is now removing a strong, independent
    // component, soften that veto for the overlap. Never feed raw audio back.
    separation_hold_ -= std::min(separation_hold_, n);
    if (verifier_enabled && !require_match && n >= sample_rate_ / 50 && raw_in_16k.size() == n) {
        double xx = 0, yy = 0, xy = 0;
        for (size_t i = 0; i < n; ++i) {
            const double x = raw_in_16k[i], y = tse_out_16k[i];
            xx += x*x;
            yy += y*y;
            xy += x*y;
        }
        if (xx > n * 0.0001 && yy > n * 0.000025 && xy*xy < 0.70*0.70*xx*yy)
            separation_hold_ = sample_rate_ / 4;
    }
    const float target = separation_hold_ ? std::max(identity_target_, 0.65f) : identity_target_;
    const bool blocked = require_match && !match_hold_;
    if (blocked) recent_voice_samples_ = hold_samples_remaining_ = 0;
    const uint32_t attack_samples = std::max<uint32_t>(1, (sample_rate_ * cfg_.attack_ms) / 1000);
    const uint32_t release_samples = std::max<uint32_t>(1, (sample_rate_ * cfg_.release_ms) / 1000);
    const float rise = 1.0f / static_cast<float>(std::max(1u, sample_rate_ / 40));
    const float fall = 1.0f / static_cast<float>(std::max(1u, sample_rate_ / 10));
    const float att_step = 1.0f / static_cast<float>(attack_samples);
    const float rel_mult = static_cast<float>(std::exp(-6.90775527898 / static_cast<double>(release_samples)));

    const uint32_t sub_hop = std::max<uint32_t>(1, sample_rate_ / 100);
    for (uint32_t off = 0; off < n; off += sub_hop) {
        const uint32_t len = std::min(sub_hop, n - off);
        auto sub_out = tse_out_16k.subspan(off, len);

        bool should_open = !blocked;
        bool resume_candidate = false;
        uint32_t active_hold_ms = cfg_.hold_ms;

        if (enrolled_prob.has_value()) {
            const float p = std::clamp(*enrolled_prob, 0.0f, 1.0f);
            should_open = should_open && (is_open_ ? (p >= cfg_.close_threshold) : (p >= cfg_.open_threshold));
        }

        // Never compare a 10 ms syllable with the loudest part of a different block.
        bool strongly_suppressed = false;
        if (should_open && cfg_.enable_residual_expander) {
            const double out_rms = compute_rms(sub_out);
            const double out_db = linear_to_dbfs(out_rms);
            const bool aligned = raw_in_16k.size() == n;
            const double in_rms = aligned ? compute_rms(raw_in_16k.subspan(off, len)) : compute_rms(raw_in_16k);
            const double ratio_db = out_db - linear_to_dbfs(std::max(in_rms, out_rms));
            strongly_suppressed = out_db < cfg_.residual_close_ceiling_db &&
                                  ratio_db <= -cfg_.residual_close_suppress_db;
            if (match_hold_ && out_db >= -51.0 && ratio_db > -9.0) {
                strongly_suppressed = false;
                should_open = true;
            } else if (!is_open_) {
                // Require stronger evidence as the voice gets quieter, avoiding
                // a sudden jump in sensitivity at the normal opening threshold.
                const double range = std::max(0.1, static_cast<double>(cfg_.residual_open_db - cfg_.soft_open_db));
                const double level = std::clamp((out_db - cfg_.soft_open_db) / range, 0.0, 1.0);
                const double allowed_loss = std::lerp(3.0, static_cast<double>(cfg_.residual_open_suppress_db), level);
                const bool audible = out_db >= cfg_.residual_open_db ||
                                     (aligned && in_rms > 0 && out_db >= cfg_.soft_open_db);
                should_open = audible && (out_db >= cfg_.residual_close_ceiling_db + 8.0 || ratio_db > -allowed_loss);
                // After a breath the extractor can weaken the first syllable.
                // Require sustained energy before relaxing the loss threshold.
                resume_candidate = recent_voice_samples_ && cfg_.preset != GatePreset::AntiMosquito &&
                                   out_db >= -36.0 && ratio_db > -11.0;
            } else {
                should_open = out_db >= cfg_.residual_close_db && !strongly_suppressed;
            }
            if (!enrolled_prob) active_hold_ms = cfg_.residual_hold_ms;
        }
        resume_samples_ = resume_candidate ? resume_samples_ + len : 0;
        if (resume_samples_ >= sample_rate_ / 50) should_open = true;
        // A brief dip may be a consonant. Only shorten the hold for sustained
        // extractor rejection, never for an ordinary quiet ending or pause.
        const uint32_t reject_samples = sample_rate_ * (cfg_.preset == GatePreset::Daily ? 140 : 80) / 1000;
        suppressed_samples_ = strongly_suppressed ? std::min(reject_samples, suppressed_samples_ + len) : 0;
        if (!match_hold_ && strongly_suppressed && suppressed_samples_ >= reject_samples)
            hold_samples_remaining_ = 0;

        // Click rejection ONLY applies when gate is CLOSED (never interferes with speech while open!).
        if (should_open && !is_open_ && cfg_.enable_click_rejection) {
            if (looks_like_keyboard_click(sub_out)) {
                ++click_confirm_frames_;
                if (click_confirm_frames_ < 3) {
                    should_open = false;
                }
            } else {
                click_confirm_frames_ = 0;
            }
        } else if (!should_open) {
            click_confirm_frames_ = 0;
        }

        const uint32_t hold_samples = (sample_rate_ * active_hold_ms) / 1000;
        if (should_open) {
            is_open_ = true;
            hold_samples_remaining_ = hold_samples;
            recent_voice_samples_ = sample_rate_ * 3 / 2;
        } else if (is_open_) {
            if (hold_samples_remaining_ > len) {
                hold_samples_remaining_ -= len;
            } else {
                hold_samples_remaining_ = 0;
                is_open_ = false;
            }
        }
        recent_voice_samples_ -= std::min(len, recent_voice_samples_);

        float g = gain_;
        if (is_open_) {
            for (uint32_t i = 0; i < len; ++i) {
                if (g < 1.0f) g = std::min(1.0f, g + att_step);
                sub_out[i] *= g;
            }
        } else {
            for (uint32_t i = 0; i < len; ++i) {
                if (g > cfg_.closed_gain) {
                    g *= rel_mult;
                    if (g < 0.001f) g = cfg_.closed_gain;
                }
                sub_out[i] *= g;
            }
        }
        gain_ = g;
        if (identity_gain_ != 1 || target != 1) {
            for (float& sample : sub_out) {
                identity_gain_ += std::clamp(target - identity_gain_, -fall, rise);
                sample *= identity_gain_;
            }
        }
    }

    return recommend_state_reset;
}

}  // namespace onlyme
