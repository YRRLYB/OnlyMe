#include "onlyme/dsp_utils.hpp"

#include <algorithm>
#include <cmath>
#include <numbers>

namespace onlyme {

GentleHighPass::GentleHighPass(float cutoff_hz, uint32_t sample_rate) noexcept {
    const double rc = 1.0 / (2.0 * std::numbers::pi * static_cast<double>(cutoff_hz));
    const double dt = 1.0 / static_cast<double>(sample_rate);
    alpha_ = static_cast<float>(rc / (rc + dt));
}

void GentleHighPass::process_inplace(std::span<float> buf) noexcept {
    if (!enabled_) return;
    float x1 = x1_;
    float y1 = y1_;
    const float a = alpha_;
    for (float& s : buf) {
        const float y = a * (y1 + s - x1);
        x1 = s;
        y1 = y;
        s = y;
    }
    x1_ = x1;
    y1_ = y1;
}

VoiceClarityEQ::VoiceClarityEQ(uint32_t sample_rate, float center_hz, float gain_db, float q) noexcept {
    // RBJ Audio EQ Cookbook peaking EQ biquad (zero lookahead).
    const double A = std::pow(10.0, static_cast<double>(gain_db) / 40.0);
    const double w0 = 2.0 * std::numbers::pi * static_cast<double>(center_hz) / static_cast<double>(sample_rate);
    const double cos_w0 = std::cos(w0);
    const double alpha = std::sin(w0) / (2.0 * static_cast<double>(q));

    const double b0 = 1.0 + alpha * A;
    const double b1 = -2.0 * cos_w0;
    const double b2 = 1.0 - alpha * A;
    const double a0 = 1.0 + alpha / A;
    const double a1 = -2.0 * cos_w0;
    const double a2 = 1.0 - alpha / A;

    b0_ = static_cast<float>(b0 / a0);
    b1_ = static_cast<float>(b1 / a0);
    b2_ = static_cast<float>(b2 / a0);
    a1_ = static_cast<float>(a1 / a0);
    a2_ = static_cast<float>(a2 / a0);
}

void VoiceClarityEQ::process_inplace(std::span<float> buf) noexcept {
    if (!enabled_) return;
    float z1 = z1_;
    float z2 = z2_;
    for (float& x : buf) {
        const float y = b0_ * x + z1;
        z1 = b1_ * x - a1_ * y + z2;
        z2 = b2_ * x - a2_ * y;
        x = y;
    }
    z1_ = z1;
    z2_ = z2;
}

WidebandVoice::WidebandVoice() noexcept {
    // A polyphase FIR reconstructs the model band. Retain a quiet part of
    // its first image (4–7.5 kHz mirrored to 8.5–12 kHz) for consonants.
    constexpr size_t total_taps = 2 * delay + 1;
    for (size_t i = 0; i < total_taps; ++i) {
        const double n = static_cast<double>(i) - delay;
        const double phase = std::numbers::pi * n / delay;
        const double window = 0.42 + 0.5 * std::cos(phase) + 0.08 * std::cos(2 * phase);
        auto lowpass = [=](double hz) {
            const double f = 2.0 * hz / 48000;
            return n == 0 ? f : std::sin(std::numbers::pi * f * n) / (std::numbers::pi * n);
        };
        const float b = static_cast<float>(factor * window * lowpass(7700));
        const float a = static_cast<float>(factor * window * 0.34 * (lowpass(12000) - lowpass(8500)));
        base_phase_[i % factor][i / factor] = b;
        detail_phase_[i % factor][i / factor] = b + a;
    }
}

void WidebandVoice::reset() noexcept {
    history_.fill(0);
    body_.reset();
    presence_.reset();
}

size_t WidebandVoice::process(std::span<const float> wet, std::span<float> out, bool detail) noexcept {
    if (out.size() < wet.size()*factor) return 0;
    if (detail != detail_) {
        body_.reset();
        presence_.reset();
        body_.set_enabled(detail);
        presence_.set_enabled(detail);
        detail_ = detail;
    }
    const auto& coeffs = detail ? detail_phase_ : base_phase_;
    size_t p = 0;
    for (float v : wet) {
        if (detail) {
            body_.process_inplace({&v, 1});
            presence_.process_inplace({&v, 1});
        }
        std::move_backward(history_.begin(), history_.end()-1, history_.end());
        history_[0] = v;
        for (size_t phase = 0; phase < factor; ++phase) {
            const auto& tap = coeffs[phase];
            float y = 0.0f;
            for (size_t k = 0; k < phase_taps; ++k) y += history_[k] * tap[k];
            out[p++] = std::clamp(y, -0.98f, 0.98f);
        }
    }
    return p;
}

KeyboardClickSuppressor::KeyboardClickSuppressor(uint32_t sample_rate) noexcept
    : ms_(std::max<size_t>(1, sample_rate / 1000)),
      recovery_(1.0f - std::exp(-1.0f / (4.0f * static_cast<float>(ms_)))) {}

void KeyboardClickSuppressor::reset() noexcept {
    hold_ = 0;
    detector_prev_ = prev_ = prev2_ = prev3_ = high_floor_ = body_floor_ = 0;
    body_gain_ = high_gain_ = 1;
}

void KeyboardClickSuppressor::process_inplace(std::span<float> buf, std::span<const float> detector) noexcept {
    if (!enabled_) return;
    // The unprocessed attack can be easier to detect than its TSE residue.
    // Use it for timing only. All filtered samples come from the model.
    if (detector.size() != buf.size()) detector = buf;
    // First-difference energy isolates sharp edges even over a voiced vowel.
    auto edge_rms = [](std::span<const float> x, float prev) {
        float sum = 0;
        for (float v : x) {
            const float d = v - prev;
            sum += d * d;
            prev = v;
        }
        return std::sqrt(sum / static_cast<float>(x.size()));
    };
    for (size_t pos = 0; pos < buf.size(); pos += ms_) {
        const auto frame = detector.subspan(pos, std::min(ms_, buf.size() - pos));
        const float body = static_cast<float>(compute_rms(frame));
        const float edge = edge_rms(frame, detector_prev_);
        detector_prev_ = frame.back();
        // At 48 kHz the per-sample derivative of the same 3–5 kHz attack
        // is smaller than at 16 kHz. Keep the test relative to its own floor.
        const float edge_scale = ms_ == 48 ? 0.45f : 1.0f;
        if (!hold_ && edge > 0.006f * edge_scale && edge > 2.6f * high_floor_ &&
            edge > 0.42f * edge_scale * body) {
            // Reject sustained vowels/notes when enough tail is available in this block.
            // At 48 kHz (8 ms blocks), fall back to a 3 ms tail check instead of blindly
            // marking every high-frequency onset near the block boundary as a click.
            const size_t next = pos + 5 * ms_;
            bool transient = false;
            if (next + 2 * ms_ <= buf.size()) {
                transient = edge_rms(detector.subspan(next, 2 * ms_), detector[next - 1]) < edge * 0.54f ||
                    (pos + 12 * ms_ <= buf.size() &&
                     edge_rms(detector.subspan(pos + 10 * ms_, 2 * ms_), detector[pos + 10 * ms_ - 1]) < edge * 0.25f);
            } else if (pos + 4 * ms_ <= buf.size()) {
                const size_t tail_pos = pos + 3 * ms_;
                const size_t tail_len = std::min(2 * ms_, buf.size() - tail_pos);
                transient = edge_rms(detector.subspan(tail_pos, tail_len), detector[tail_pos - 1]) < edge * 0.54f;
            } else {
                transient = body_floor_ < 0.004f ||
                    (edge > 4.5f * high_floor_ && edge > 0.75f * edge_scale * body);
            }
            if (transient) {
                // Keep the vocal body when typing over speech. For an isolated
                // impact also suppress the lower-frequency key bottom-out.
                const bool isolated = body_floor_ < 0.002f && body > 5 * body_floor_;
                body_gain_ = isolated ? 0.045f : 1.0f;
                high_gain_ = 0.055f;
                hold_ = (isolated ? 11 : 5) * ms_;
            }
        }
        high_floor_ += (edge > high_floor_ ? 0.12f : 0.075f) * (edge - high_floor_);
        body_floor_ += (body > body_floor_ ? 0.18f : 0.09f) * (body - body_floor_);

        for (size_t j = pos; j < pos + frame.size(); ++j) {
            const float x = buf[j];
            // Symmetric binomial FIR, centered on x, avoids phase shift in
            // the vocal band. Extend the final sample at a block boundary.
            const size_t last = buf.size() - 1;
            const float low = (20 * x + 15 * (prev_ + buf[std::min(j+1, last)]) +
                               6 * (prev2_ + buf[std::min(j+2, last)]) +
                               prev3_ + buf[std::min(j+3, last)]) / 64;
            prev3_ = prev2_;
            prev2_ = prev_;
            prev_ = x;
            if (body_gain_ != 1 || high_gain_ != 1)
                buf[j] = body_gain_ * low + high_gain_ * (x - low);
            if (hold_) {
                --hold_;
            } else {
                high_gain_ += recovery_ * (1 - high_gain_);
                body_gain_ += recovery_ * (1 - body_gain_);
                if (high_gain_ > 0.999f) high_gain_ = 1;
                if (body_gain_ > 0.999f) body_gain_ = 1;
            }
        }
    }
}

PeakLimiter::PeakLimiter(float threshold, float ceiling) noexcept
    : threshold_(std::clamp(threshold, 0.1f, 0.99f)),
      ceiling_(std::clamp(ceiling, threshold_, 1.0f)) {}

void PeakLimiter::process_inplace(std::span<float> buf) noexcept {
    const float th = threshold_;
    const float ceil_v = ceiling_;
    const float knee = ceil_v - th;
    for (float& s : buf) {
        const float a = std::abs(s);
        if (a > th) {
            const float sign = (s >= 0.0f) ? 1.0f : -1.0f;
            if (knee > 1e-6f) {
                const float excess = (a - th) / knee;
                const float shaped = th + knee * std::tanh(excess);
                s = sign * std::min(shaped, ceil_v);
            } else {
                s = sign * ceil_v;
            }
        }
    }
}

TransitionFader::TransitionFader(uint32_t fade_samples) noexcept
    : fade_samples_(std::max<uint32_t>(1, fade_samples)) {}

void TransitionFader::trigger_fade_in() noexcept {
    target_ = 1.0f;
    step_ = (1.0f - gain_) / static_cast<float>(fade_samples_);
}

void TransitionFader::trigger_fade_out() noexcept {
    target_ = 0.0f;
    step_ = -gain_ / static_cast<float>(fade_samples_);
}

void TransitionFader::set_silent() noexcept {
    gain_ = 0.0f;
    target_ = 0.0f;
    step_ = 0.0f;
}

void TransitionFader::set_unity() noexcept {
    gain_ = 1.0f;
    target_ = 1.0f;
    step_ = 0.0f;
}

void TransitionFader::apply_inplace(std::span<float> buf) noexcept {
    if (step_ == 0.0f) {
        if (gain_ == 0.0f) {
            std::fill(buf.begin(), buf.end(), 0.0f);
        } else if (gain_ != 1.0f) {
            for (float& s : buf) s *= gain_;
        }
        return;
    }
    for (float& s : buf) {
        s *= gain_;
        gain_ += step_;
        if ((step_ > 0.0f && gain_ >= target_) || (step_ < 0.0f && gain_ <= target_)) {
            gain_ = target_;
            step_ = 0.0f;
        }
    }
}

bool sanitize_finite_inplace(std::span<float> buf) noexcept {
    for (float s : buf) {
        if (!std::isfinite(s)) {
            std::fill(buf.begin(), buf.end(), 0.0f);
            return false;
        }
    }
    return true;
}

double compute_rms(std::span<const float> x) noexcept {
    if (x.empty()) return 0.0;
    double acc = 0.0;
    for (float v : x) {
        const double d = static_cast<double>(v);
        acc += d * d;
    }
    return std::sqrt(acc / static_cast<double>(x.size()));
}

float compute_peak(std::span<const float> x) noexcept {
    float p = 0.0f;
    for (float v : x) {
        p = std::max(p, std::abs(v));
    }
    return p;
}

double linear_to_dbfs(double v) noexcept {
    return 20.0 * std::log10(std::max(v, 1e-12));
}

EnrollmentClipCheck select_best_enrollment_window(std::span<const float> audio_16k,
                                                  uint32_t sample_rate,
                                                  uint32_t window_seconds,
                                                  std::vector<float>& out_window) {
    EnrollmentClipCheck res;
    const size_t win_len = static_cast<size_t>(sample_rate) * window_seconds;
    if (audio_16k.size() < win_len) {
        res.reason = "Enrollment clip is shorter than required 3 seconds.";
        return res;
    }
    size_t clipped = 0;
    for (float s : audio_16k) {
        if (!std::isfinite(s)) {
            res.reason = "Enrollment clip contains non-finite samples.";
            return res;
        }
        if (std::abs(s) >= 0.995f) clipped++;
    }
    const double full_rms = compute_rms(audio_16k);
    if (full_rms < 1e-5) {
        res.reason = "Enrollment clip is nearly silent.";
        return res;
    }

    // Cumulative energy search at 10 ms stride (160 samples @ 16kHz), matching bench/experiment.py best3().
    std::vector<double> cum(audio_16k.size() + 1, 0.0);
    for (size_t i = 0; i < audio_16k.size(); ++i) {
        const double d = static_cast<double>(audio_16k[i]);
        cum[i + 1] = cum[i] + d * d;
    }
    const size_t stride = std::max<size_t>(1, sample_rate / 100);
    size_t best_start = 0;
    double best_energy = -1.0;
    for (size_t i = 0; i + win_len <= audio_16k.size(); i += stride) {
        const double e = cum[i + win_len] - cum[i];
        if (e > best_energy) {
            best_energy = e;
            best_start = i;
        }
    }

    auto slice = audio_16k.subspan(best_start, win_len);
    const double win_rms = compute_rms(slice);
    const float win_peak = compute_peak(slice);
    size_t win_clipped = 0;
    for (float s : slice) {
        if (std::abs(s) >= 0.995f) win_clipped++;
    }

    res.rms_dbfs = static_cast<float>(linear_to_dbfs(win_rms));
    res.peak_dbfs = static_cast<float>(linear_to_dbfs(win_peak));
    res.clipped_ratio = static_cast<float>(static_cast<double>(win_clipped) / static_cast<double>(win_len));
    res.best_start_sample = best_start;

    if (res.rms_dbfs < -45.0f) {
        res.reason = "Selected 3 s enrollment window is too quiet (< -45 dBFS RMS). Speak closer or increase gain.";
        return res;
    }
    if (res.clipped_ratio > 0.01f) {
        res.reason = "Selected 3 s enrollment window is heavily clipped (> 1% samples >= 0.995). Lower mic gain.";
        return res;
    }

    out_window.assign(slice.begin(), slice.end());
    res.ok = true;
    res.reason = "OK";
    return res;
}

EnrollmentClipCheck select_active_enrollment_speech(std::span<const float> audio_16k,
                                                    uint32_t sample_rate,
                                                    uint32_t max_seconds,
                                                    std::vector<float>& out_speech) {
    // First validate overall clip quality using best-3s check.
    std::vector<float> fallback_3s;
    EnrollmentClipCheck base = select_best_enrollment_window(audio_16k, sample_rate, 3, fallback_3s);
    if (!base.ok) return base;

    // Keep all active 20 ms frames above (peak_frame_rms * -32 dB), capped at max_seconds.
    const size_t hop = sample_rate / 50;  // 20 ms
    const size_t n_frames = audio_16k.size() / hop;
    std::vector<double> frms(n_frames, 0.0);
    double max_rms = 0.0;
    for (size_t i = 0; i < n_frames; ++i) {
        frms[i] = compute_rms(audio_16k.subspan(i * hop, hop));
        max_rms = std::max(max_rms, frms[i]);
    }
    const double thresh = max_rms * std::pow(10.0, -32.0 / 20.0);
    const size_t max_samples = static_cast<size_t>(sample_rate) * std::max<uint32_t>(3, max_seconds);

    out_speech.clear();
    out_speech.reserve(std::min(audio_16k.size(), max_samples));
    for (size_t i = 0; i < n_frames && out_speech.size() + hop <= max_samples; ++i) {
        if (frms[i] >= thresh) {
            auto seg = audio_16k.subspan(i * hop, hop);
            out_speech.insert(out_speech.end(), seg.begin(), seg.end());
        }
    }
    // If active speech is shorter than 3 s, fall back cleanly to the best 3 s contiguous window.
    if (out_speech.size() < static_cast<size_t>(sample_rate) * 3) {
        out_speech = std::move(fallback_3s);
    }
    return base;
}

EnrollmentClipCheck build_dense_voxlock_reference(std::span<const float> audio_16k,
                                                  uint32_t sample_rate,
                                                  std::vector<float>& out_3s) {
    const size_t target_len = static_cast<size_t>(sample_rate) * 3;
    std::vector<float> fallback_3s;
    EnrollmentClipCheck base = select_best_enrollment_window(audio_16k, sample_rate, 3, fallback_3s);
    if (!base.ok) return base;

    // Pick the single cleanest, most speech-dense CONTIGUOUS 3.0 s window (NO artificial splicing!)
    // so VoxLock's cross-attention sees 100% natural, uninterrupted vocal prosody.
    if (audio_16k.size() <= target_len + sample_rate / 2) {
        out_3s = std::move(fallback_3s);
        return base;
    }

    const size_t hop = sample_rate / 50;  // 20 ms frame
    const size_t n_frames = audio_16k.size() / hop;
    const size_t win_frames = target_len / hop;  // 150 frames = 3.0 s
    std::vector<double> frms(n_frames, 0.0);
    double max_rms = 0.0;
    for (size_t i = 0; i < n_frames; ++i) {
        frms[i] = compute_rms(audio_16k.subspan(i * hop, hop));
        max_rms = std::max(max_rms, frms[i]);
    }
    const double active_th = max_rms * std::pow(10.0, -26.0 / 20.0);

    size_t best_f = 0;
    double best_score = -1.0;
    for (size_t start_f = 0; start_f + win_frames <= n_frames; start_f += 2) {
        size_t active_cnt = 0;
        double sum_rms = 0.0;
        size_t clip_cnt = 0;
        for (size_t k = 0; k < win_frames; ++k) {
            if (frms[start_f + k] >= active_th) {
                ++active_cnt;
                sum_rms += frms[start_f + k];
            }
        }
        auto seg = audio_16k.subspan(start_f * hop, target_len);
        for (float s : seg) {
            if (std::abs(s) >= 0.99f) ++clip_cnt;
        }
        if (clip_cnt > target_len / 200) continue;  // skip clipped windows
        const double density = static_cast<double>(active_cnt) / static_cast<double>(win_frames);
        const double mean_active_rms = active_cnt > 0 ? (sum_rms / static_cast<double>(active_cnt)) : 0.0;
        // Favor high active speech density (fewer silent gaps) + steady natural level.
        const double score = density * density * mean_active_rms;
        if (score > best_score) {
            best_score = score;
            best_f = start_f;
        }
    }

    if (best_score <= 0.0) {
        out_3s = std::move(fallback_3s);
        return base;
    }

    auto chosen = audio_16k.subspan(best_f * hop, target_len);
    out_3s.assign(chosen.begin(), chosen.end());
    base.best_start_sample = best_f * hop;
    base.rms_dbfs = static_cast<float>(linear_to_dbfs(compute_rms(out_3s)));
    base.peak_dbfs = static_cast<float>(linear_to_dbfs(compute_peak(out_3s)));
    return base;
}

}  // namespace onlyme
