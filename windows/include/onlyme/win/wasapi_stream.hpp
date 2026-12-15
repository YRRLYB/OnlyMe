#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <span>
#include <string>
#include <thread>

namespace onlyme::win {

// Overflow-safe QPC ticks -> 100 ns units (same domain as IAudioCaptureClient::GetBuffer pu64QPCPosition).
int64_t qpc_now_100ns() noexcept;

struct StreamOpenConfig {
    std::wstring endpoint_id;       // Exact MMDevice ID
    double requested_period_ms = 5.0;  // Target period near 2.5 or 5.0 ms if supported by IAudioClient3
    bool use_default_period = false;   // Force OS default period for comparison
    int channel_index = 0;             // Capture channel selection (0 = left/mono)
};

struct StreamNegotiatedInfo {
    uint32_t sample_rate = 0;
    uint16_t channels = 0;
    uint16_t bits_per_sample = 0;
    bool is_float = false;
    uint32_t buffer_frames = 0;
    uint32_t actual_period_frames = 0;
    double actual_period_ms = 0.0;
    uint32_t default_period_frames = 0;
    uint32_t fundamental_period_frames = 0;
    uint32_t min_period_frames = 0;
    uint32_t max_period_frames = 0;
    bool used_audio_client3 = false;
    std::string note;
};

using CapturePacketCallback = std::function<void(std::span<const float> mono_samples,
                                                 int64_t sample_qpc_100ns,
                                                 int64_t ready_qpc_100ns,
                                                 uint32_t wasapi_flags)>;

using RenderPullCallback = std::function<void(std::span<float> mono_out)>;
using FaultCallback = std::function<void(const std::string& reason)>;

class WasapiCaptureStream {
public:
    WasapiCaptureStream() = default;
    ~WasapiCaptureStream();

    WasapiCaptureStream(const WasapiCaptureStream&) = delete;
    WasapiCaptureStream& operator=(const WasapiCaptureStream&) = delete;

    bool start(const StreamOpenConfig& cfg,
               CapturePacketCallback on_packet,
               FaultCallback on_fault,
               StreamNegotiatedInfo& out_info,
               std::string& err);

    void stop();
    bool is_running() const noexcept { return running_.load(std::memory_order_acquire); }

private:
    std::atomic<bool> running_{false};
    std::atomic<bool> stop_flag_{false};
    void* stop_event_ = nullptr;
    std::thread thread_;
};

class WasapiRenderStream {
public:
    WasapiRenderStream() = default;
    ~WasapiRenderStream();

    WasapiRenderStream(const WasapiRenderStream&) = delete;
    WasapiRenderStream& operator=(const WasapiRenderStream&) = delete;

    bool start(const StreamOpenConfig& cfg,
               RenderPullCallback on_pull,
               FaultCallback on_fault,
               StreamNegotiatedInfo& out_info,
               std::string& err);

    void stop();
    bool is_running() const noexcept { return running_.load(std::memory_order_acquire); }

private:
    std::atomic<bool> running_{false};
    std::atomic<bool> stop_flag_{false};
    void* stop_event_ = nullptr;
    std::thread thread_;
};

}  // namespace onlyme::win
