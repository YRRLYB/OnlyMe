#pragma once

#include "onlyme/dsp_utils.hpp"
#include "onlyme/resampler.hpp"
#include "onlyme/target_extractor.hpp"
#include "onlyme/models/speaker_verifier.hpp"
#include <complex>

namespace onlyme::models {

// VoxDesk 48 kHz export. Only the optional CAM++ scoring branch uses 16 kHz.
class Native48Extractor final : public TargetExtractor {
public:
    static constexpr uint32_t rate = 48000, hop = 384, n = 1536, bins = n / 2 + 1;
    Native48Extractor();
    bool load_from_cache(const std::filesystem::path& cache, bool verify, bool live, std::string& err);
    static bool enroll_from_recording(const std::filesystem::path& cache, std::span<const float> audio,
                                      EnrolledProfile& profile, EnrollmentClipCheck& check, std::string& err);
    ModelInfo info() const override;
    bool prepare(const EnrolledProfile& profile) override;
    void reset() noexcept override;
    void set_game_mode(bool enabled) noexcept override {
        if (verifier_) verifier_->set_game_mode(enabled);
        game_ = enabled;
    }
    void allow_idle(bool allowed) noexcept override { allow_idle_ = allowed; }
    bool reset_short_term_state_keep_enrollment() noexcept override;
    StepResult push(std::span<const float> in, std::span<float> out) noexcept override;
    StepResult flush(std::span<float> out) noexcept override;

private:
    using Complex = std::complex<float>;
    void transform(bool inverse);
    void frame(std::span<float> out, uint32_t& count);
    void infer_window();
    void emit(std::span<float> out, uint32_t& count, size_t length);
    StepResult finish_step(std::span<float> out, uint32_t count);
    std::unique_ptr<Ort::Session> model_;
    std::unique_ptr<SpeakerVerifier> verifier_;
    StatefulResampler scoring_{rate, 16000};
    std::vector<float> score_buffer_;
    Ort::MemoryInfo mem_;
    std::array<std::vector<float>, 6> profile_;
    std::vector<Ort::Value> inputs_, outputs_;
    std::array<std::vector<float>, 3> state_, next_;
    std::array<float, bins * 2> spectrum_{}, estimate_{};
    std::array<Complex, n> roots_{}, signal_{}, scratch_{};
    std::array<uint16_t, n / 3> bitrev_{};
    std::array<float, n> window_{}, hann_{}, hann2_{}, hann_scale_{}, sum_{}, weights_{};
    size_t filled_ = n / 2, trim_ = n / 2;
    uint64_t received_ = 0, emitted_ = 0;
    bool prepared_ = false, initial_ = true;
    bool game_ = false, allow_idle_ = false, skipped_ = false;
    unsigned quiet_hops_ = 0;
    float noise_floor_ = 0.0014f;
};

} // namespace onlyme::models
