#pragma once

#include "onlyme/types.hpp"
#include <span>

namespace onlyme {

// Minimal TargetExtractor contract from OnlyMe.md §9.
// Used exclusively on the single-threaded inference worker thread.
// `produced` may be zero (e.g., before enough samples fill a hop/window).
// Models without a native enrolled-speech probability head MUST return std::nullopt.
struct TargetExtractor {
    virtual ModelInfo info() const = 0;
    virtual bool prepare(const EnrolledProfile& profile) = 0;
    virtual StepResult push(std::span<const float> in, std::span<float> out) noexcept = 0;
    virtual void reset() noexcept = 0;
    virtual void set_game_mode(bool) noexcept {}
    virtual void allow_idle(bool) noexcept {}
    virtual ~TargetExtractor() = default;

    // Offline file-tail flush only. Real-time streaming never calls flush on live audio.
    virtual StepResult flush(std::span<float> out) noexcept {
        (void)out;
        return StepResult{0, std::nullopt, true};
    }

    // Optional short-term state hygiene without clearing fixed enrollment.
    // Returns true if the extractor supports lightweight silence-gap state reset.
    virtual bool reset_short_term_state_keep_enrollment() noexcept {
        return false;
    }
};

// Identity passthrough extractor ONLY for local diagnostic Mode C (resample/FIFO audit).
// NEVER permitted in normal gaming mode.
class DiagnosticIdentityExtractor final : public TargetExtractor {
public:
    explicit DiagnosticIdentityExtractor(uint32_t sample_rate = 16000, uint32_t hop_samples = 160)
        : info_{sample_rate, hop_samples, hop_samples, 0, hop_samples * 4} {}

    ModelInfo info() const override { return info_; }
    bool prepare(const EnrolledProfile&) override { return true; }

    StepResult push(std::span<const float> in, std::span<float> out) noexcept override {
        if (out.size() < in.size()) return StepResult{0, std::nullopt, false};
        for (size_t i = 0; i < in.size(); ++i) out[i] = in[i];
        return StepResult{static_cast<uint32_t>(in.size()), std::nullopt, true};
    }

    void reset() noexcept override {}

private:
    ModelInfo info_;
};

}  // namespace onlyme
