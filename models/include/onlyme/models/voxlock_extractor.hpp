#pragma once

#include "onlyme/target_extractor.hpp"
#include "onlyme/dsp_utils.hpp"
#include "onlyme/models/speaker_verifier.hpp"
#include <onnxruntime_cxx_api.h>

#include <array>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

namespace onlyme::models {

class VoxLockExtractor final : public TargetExtractor {
public:
    static constexpr uint32_t kSampleRate = 16000;
    static constexpr uint32_t kHop = 128;
    static constexpr uint32_t kNfft = 512;
    static constexpr uint32_t kPad = 256;
    static constexpr float kGain = -0.5f;

    VoxLockExtractor();
    ~VoxLockExtractor() override = default;

    // Loads and verifies chunk_int8.onnx under cache_root/voxlock.
    bool load_from_cache(const std::filesystem::path& cache_root,
                         int intra_threads,
                         std::string& err, bool verify = false, bool live = false, bool quality = false);

    // Offline enrollment helper: loads enroll.onnx temporarily, computes (enroll_n, k, v),
    // and immediately frees enroll.onnx to minimize resident memory (OnlyMe.md §4).
    static bool enroll_from_audio(const std::filesystem::path& cache_root,
                                  std::span<const float> ref_3s_16k,
                                  EnrolledProfile& out_profile,
                                  std::string& err);

    // Full recording for the tray, WAV import and CLI. VoxLock and CAM++
    // share the recording but use different input lengths.
    static bool enroll_from_recording(const std::filesystem::path& cache_root,
                                      std::span<const float> audio, EnrolledProfile& out_profile,
                                      EnrollmentClipCheck& check, std::string& err);

    ModelInfo info() const override;
    bool prepare(const EnrolledProfile& profile) override;
    StepResult push(std::span<const float> in, std::span<float> out) noexcept override;
    StepResult flush(std::span<float> out) noexcept override;
    void reset() noexcept override;
    void set_game_mode(bool enabled) noexcept override {
        game_ = enabled;
        if (verifier_) verifier_->set_game_mode(enabled);
    }
    void allow_idle(bool allowed) noexcept override { allow_idle_ = allowed; }
    bool reset_short_term_state_keep_enrollment() noexcept override;

private:
    static constexpr uint32_t kLookahead = 640; // 40 ms for the verifier to catch up
    bool quality_ = false;
    bool game_ = false, allow_idle_ = false;
    size_t quiet_samples_ = 0;
    std::array<float, kLookahead> pending_audio_{};
    void delay_audio(std::span<float> audio) noexcept;
    void reset_segment_buffers() noexcept;
    bool run_frames(size_t frames_per_run, std::span<float> out, uint32_t& produced_out) noexcept;

    std::unique_ptr<Ort::Session> chunk_session_;
    std::unique_ptr<SpeakerVerifier> verifier_;
    Ort::MemoryInfo mem_info_;

    // Cached fixed enrollment tensors (read-only during live streaming)
    bool prepared_ = false;
    std::vector<float> enroll_n_;
    std::vector<int64_t> enroll_n_shape_;
    std::vector<float> enroll_k_;
    std::vector<int64_t> enroll_k_shape_;
    std::vector<float> enroll_v_;
    std::vector<int64_t> enroll_v_shape_;

    // LSTM states [6, 32, 256]
    std::vector<int64_t> state_shape_;
    std::vector<float> h_;
    std::vector<float> c_;

    // Segment buffers matching voxlock/core.py Stream
    std::array<float, kNfft> win2_{};
    bool has_buf_ = false;
    std::vector<float> head_;
    std::vector<float> buf_;
    std::array<float, kNfft> ola_{};
    std::array<float, kNfft> env_{};
    size_t dropped_ = 0;
    size_t n_in_ = 0;
    size_t n_out_ = 0;

    // Pre-allocated OLA scratch to avoid per-step heap allocations
    std::vector<float> ola_work_;
    std::vector<float> env_work_;
};

}  // namespace onlyme::models
