#pragma once

#include "onlyme/ab_recorder.hpp"
#include "onlyme/dsp_utils.hpp"
#include "onlyme/resampler.hpp"
#include "onlyme/ring_buffer.hpp"
#include "onlyme/speech_gate.hpp"
#include "onlyme/target_extractor.hpp"
#include "onlyme/types.hpp"

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <thread>
#include <vector>

namespace onlyme {

struct PipelineConfig {
    uint32_t capture_sample_rate = 48000;
    uint32_t render_sample_rate = 48000;
    uint32_t model_block_samples = 160;   // 10 ms @ 16kHz for Scicom/Agent, 256/384/640 for VoxLock
    bool enable_highpass = false;
    float highpass_hz = 50.0f;
    bool enable_voice_clarity = false;
    bool enable_keyboard_suppressor = true;
    SpeechGateConfig gate = SpeechGateConfig::from_preset(GatePreset::Daily);
    CpuAffinityMode worker_affinity = CpuAffinityMode::SystemDefault;
    bool local_recording_only = false; // Do not send audio to the virtual cable.
    bool allow_diagnostic_passthrough = false;  // MUST stay false in normal gaming mode
};

// Coordinates lock-free audio transport, single-threaded streaming TSE inference,
// bounded clock-drift compensation, and strict zero-raw-fallback safety.
class AudioPipeline {
public:
    AudioPipeline();
    ~AudioPipeline();

    AudioPipeline(const AudioPipeline&) = delete;
    AudioPipeline& operator=(const AudioPipeline&) = delete;

    // Must be called before start(). Takes ownership of extractor.
    bool initialize(const PipelineConfig& cfg,
                    std::unique_ptr<TargetExtractor> extractor,
                    const EnrolledProfile* profile,
                    std::string& err);

    // Hot-swap enrolled profile safely (mutes, bumps generation, prepares extractor, warms up).
    bool load_profile(const EnrolledProfile& profile, std::string& err);
    void clear_profile();  // Immediately mutes and clears enrollment.

    void start();
    void stop();

    // User mute control: immediately bumps generation, clears stale queues, and outputs silence.
    void set_user_muted(bool muted) noexcept;
    bool is_user_muted() const noexcept { return user_muted_.load(std::memory_order_acquire); }

    void set_gate_preset(GatePreset preset) noexcept;
    void set_highpass_enabled(bool enabled) noexcept;
    void set_voice_clarity_enabled(bool enabled) noexcept;
    void set_keyboard_suppressor_enabled(bool enabled) noexcept;

    // Called from WASAPI capture audio thread (lock-free, zero heap allocation).
    void on_capture_samples(std::span<const float> mono_capture, uint32_t wasapi_flags) noexcept;

    // Called from WASAPI render audio thread (lock-free, zero heap allocation).
    // Always fills `out_mono_render` completely; writes digital zeros when muted/faulted/underrun.
    void on_render_pull(std::span<float> out_mono_render) noexcept;

    // Notify device fault/recovery (e.g., USB mic unplug). Immediately mutes until recovered.
    void notify_device_fault(const std::string& reason);
    void clear_device_fault();

    // Zero seconds means manual stop. Finish before starting another take.
    bool start_local_ab_capture(const std::filesystem::path& dir, uint32_t seconds, std::string& err);
    bool finish_local_ab_capture(std::string& err) { return recorder_.finish(err); }
    bool is_ab_capture_active() const noexcept { return recorder_.active(); }
    uint64_t ab_elapsed_ms() const noexcept { return recorder_.elapsed_ms(); }

    RuntimeMetricsSnapshot snapshot_metrics() const;

    // Offline synchronous processing helper (for `onlyme replay` and unit tests).
    // Processes `in_16k` in arbitrary chunk sizes and produces exact aligned output.
    static bool process_offline(TargetExtractor& extractor,
                                const EnrolledProfile& profile,
                                std::span<const float> in_16k,
                                uint32_t chunk_samples,
                                SpeechGateConfig gate_cfg,
                                bool enable_hpf,
                                std::vector<float>& out_16k,
                                std::vector<double>& block_ms_out,
                                std::string& err,
                                bool enable_keyboard = false,
                                bool enable_clarity = false);

private:
    void worker_loop();
    void reset_stream_and_bump_generation(IsolationStatus new_status) noexcept;
    void record_block_time_ms(double ms) noexcept;

    PipelineConfig cfg_{};
    std::unique_ptr<TargetExtractor> extractor_;
    ModelInfo model_info_{};
    std::optional<EnrolledProfile> active_profile_;
    mutable std::mutex control_mu_;

    std::unique_ptr<StatefulResampler> in_resampler_;
    std::unique_ptr<StatefulResampler> out_resampler_;
    GentleHighPass hpf_;
    VoiceClarityEQ clarity_eq_;
    KeyboardClickSuppressor keyboard_suppressor_;
    EnrolledSpeechGate gate_;
    PeakLimiter limiter_;
    TransitionFader fader_;

    SpscRingBuffer<float> capture_ring_{65536};
    SpscRingBuffer<float> render_ring_{65536};

    std::atomic<bool> running_{false};
    std::atomic<bool> user_muted_{false};
    std::atomic<bool> profile_ready_{false};
    std::atomic<bool> device_faulted_{false};
    std::atomic<bool> model_faulted_{false};
    std::atomic<bool> flush_requested_{false};
    std::atomic<uint64_t> generation_{1};
    std::atomic<uint64_t> render_seen_generation_{0};
    std::atomic<bool> render_underrun_recovery_{false};
    float render_last_sample_ = 0.0f;
    uint32_t render_fade_samples_ = 144;
    uint32_t render_fade_in_pos_ = 144;
    std::atomic<uint8_t> status_{static_cast<uint8_t>(IsolationStatus::Stopped)};
    std::atomic<uint8_t> requested_gate_preset_{static_cast<uint8_t>(GatePreset::Daily)};
    std::atomic<bool> requested_hpf_{false};
    std::atomic<bool> requested_clarity_{false};
    std::atomic<bool> requested_keyboard_suppressor_{true};

    // Lock-free atomic telemetry counters
    std::atomic<uint64_t> capture_packets_{0};
    std::atomic<uint64_t> render_packets_{0};
    std::atomic<uint64_t> capture_discontinuities_{0};
    std::atomic<uint64_t> capture_timestamp_errors_{0};
    std::atomic<uint64_t> capture_overruns_{0};
    std::atomic<uint64_t> render_underruns_{0};
    std::atomic<uint64_t> worker_blocks_{0};
    std::atomic<uint64_t> idle_blocks_{0};
    std::atomic<uint64_t> efficiency_blocks_{0};
    std::atomic<uint64_t> worker_over_budget_{0};
    std::atomic<uint64_t> worker_faults_{0};
    std::atomic<uint64_t> resync_count_{0};
    std::atomic<double> drift_ppm_{0.0};
    std::atomic<float> last_enrolled_prob_{-1.0f};
    std::atomic<float> last_gate_gain_{0.0f};

    // Fixed ring of recent block execution times (for P50/P95/P99 without heap alloc)
    static constexpr size_t kTimingWindow = 2048;
    std::vector<double> timing_ring_;
    std::atomic<size_t> timing_write_{0};
    std::atomic<size_t> timing_count_{0};
    std::atomic<double> timing_max_ms_{0.0};

    // Process CPU measurement state
    mutable uint64_t last_cpu_100ns_ = 0;
    mutable uint64_t last_wall_100ns_ = 0;
    mutable double last_cpu_cores_ = 0.0;

    AbRecorder recorder_;

    std::string fault_reason_;
    void* wake_event_ = nullptr;
    std::thread worker_thread_;
};

}  // namespace onlyme
