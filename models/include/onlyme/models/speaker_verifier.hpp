#pragma once

#include "onlyme/types.hpp"
#include <onnxruntime_cxx_api.h>
#include <array>
#include <condition_variable>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <thread>
#include <vector>

namespace onlyme::models {

// CAM++ checks already separated speech. It never supplies output audio.
class SpeakerVerifier {
public:
    ~SpeakerVerifier();
    bool load(const std::filesystem::path& cache, bool live, std::string& error, bool quality = false);
    bool prepare(std::span<const float> enrollment, const EnrolledProfile* profile = nullptr);
    // Registration only. The profile stores a pooled embedding, not the recording.
    bool add_long_reference(std::span<const float> anchor, std::span<const float> active,
                            EnrolledProfile& profile, std::string& error);
    static uint32_t reference_samples(const EnrolledProfile& profile) noexcept;
    // Additional takes of the same speaker. Indices are stable on disk.
    static constexpr size_t variant_count = 4;
    static uint32_t variant_mask(const EnrolledProfile& profile);
    static bool remove_variant(EnrolledProfile& profile, size_t slot);
    static bool set_variant(const std::filesystem::path& cache, EnrolledProfile& profile,
                            size_t slot, std::span<const float> recording, std::string& error);
    bool prepare_native(std::span<const float> magnitudes, const EnrolledProfile& profile);
    void reset() noexcept;
    void set_game_mode(bool enabled) noexcept { game_mode_.store(enabled); }
    bool observe(std::span<const float> wet, std::optional<float>& score);

private:
    static constexpr size_t window = 10240; // 640 ms at 16 kHz
    using Embedding = std::array<float, 192>;
    Embedding embed(std::span<const float> input, bool enrollment);
    struct References {
        std::array<Embedding, 3> short_refs{};
        Embedding pooled{};
        bool has_pooled = false;
        std::array<Embedding, variant_count> variants{};
        uint32_t mask = 0;
    };
    float compare(std::span<const float> audio, const References& refs);
    void run();
    std::unique_ptr<Ort::Session> model_;
    std::array<float, 400> taper_{};
    std::array<std::array<float, 257>, 80> filters_{};
    bool quality_ = false;
    std::atomic<bool> game_mode_{false};
    References refs_{};
    std::array<float, window> history_{};
    size_t used_ = 0, until_check_ = 0;
    uint64_t generation_ = 0, samples_ = 0;

    // Single outstanding check. A busy verifier skips work, never queues audio.
    std::thread worker_;
    std::mutex mu_;
    std::condition_variable wake_;
    bool stop_ = false, busy_ = false, failed_ = false;
    uint64_t job_generation_ = 0, job_end_ = 0;
    std::array<float, window> job_{};
    size_t job_length_ = 0;
    References job_refs_{};
    std::optional<float> result_;
};

} // namespace onlyme::models
