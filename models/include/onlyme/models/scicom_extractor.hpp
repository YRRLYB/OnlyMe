#pragma once

#include "onlyme/target_extractor.hpp"
#include "onlyme/models/stft.hpp"
#include <onnxruntime_cxx_api.h>

#include <array>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

namespace onlyme::models {

// Evaluation-only streaming ONNX adapter for Scicom 10M INT8 ("sc10")
// and Scicom Agent 10M INT8 ("agent10", with native enrolled-speech presence gate).
// Fixed enrollment only; live_enroll is strictly disabled (OnlyMe.md §4).
class ScicomExtractor final : public TargetExtractor {
public:
    static constexpr uint32_t kSampleRate = 16000;
    static constexpr uint32_t kWin = 320;
    static constexpr uint32_t kHop = 160;
    static constexpr uint32_t kDelay = 160;
    static constexpr uint32_t kBins = 161;
    static constexpr uint32_t kWindow = 1000;
    static constexpr uint32_t kRing = 999;
    static constexpr uint32_t kLayers = 6;
    static constexpr uint32_t kHeads = 4;
    static constexpr uint32_t kHeadDim = 64;
    static constexpr uint32_t kRopeDim = 32;
    static constexpr uint32_t kEmbDim = 256;

    explicit ScicomExtractor(std::string model_key = "agent10");
    ~ScicomExtractor() override = default;

    bool load_from_cache(const std::filesystem::path& cache_root,
                         int intra_threads,
                         std::string& err);

    static bool enroll_from_audio(const std::string& model_key,
                                  const std::filesystem::path& cache_root,
                                  std::span<const float> ref_3s_16k,
                                  EnrolledProfile& out_profile,
                                  std::string& err);

    ModelInfo info() const override;
    bool prepare(const EnrolledProfile& profile) override;
    StepResult push(std::span<const float> in, std::span<float> out) noexcept override;
    StepResult flush(std::span<float> out) noexcept override;
    void reset() noexcept override;
    bool reset_short_term_state_keep_enrollment() noexcept override;

private:
    bool run_step_frames(size_t c_frames,
                         std::span<const float> chunk,
                         std::span<float> out,
                         std::optional<float>& prob_out) noexcept;

    std::string model_key_;
    std::string model_id_;
    std::string primary_sha256_;
    bool has_gate_out_ = false;
    uint32_t max_frames_ = 8;

    std::unique_ptr<Ort::Session> step_session_;
    Ort::MemoryInfo mem_info_;
    RealDft320 dft_;

    std::array<float, kWin> sqrt_hann_{};
    float ola_norm_ = 1.0f;
    std::array<double, kRopeDim> rope_inv_{};

    // Fixed enrollment embedding [1, 256]
    bool prepared_ = false;
    std::array<float, kEmbDim> emb_{};

    // Streaming audio & transformer ring states (all pre-allocated, zero heap alloc in push)
    std::array<float, kDelay> inbuf_{};
    std::array<float, kDelay> outbuf_{};
    std::vector<float> pending_;

    std::array<std::vector<float>, kLayers> k_ring_;  // each [1, 4, 999, 64]
    std::array<std::vector<float>, kLayers> v_ring_;  // each [1, 4, 999, 64]
    std::array<int64_t, kRing> pos_{};
    int64_t t_ = 0;

    // 6 LSTM states: hb0, cb0, hb1, cb1 [1,32,128], hm0, cm0 [1,1,256]
    std::array<std::vector<float>, 6> lstm_states_;

    // Pre-allocated per-step scratch tensors (up to max_frames_ = 8)
    std::vector<float> step_x_;
    std::vector<float> re_buf_;
    std::vector<float> im_buf_;
    std::vector<float> cos_buf_;
    std::vector<float> sin_buf_;
    std::vector<float> bias_buf_;
    std::vector<float> acc_buf_;
};

}  // namespace onlyme::models
