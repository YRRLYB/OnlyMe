#pragma once

#include "onlyme/ring_buffer.hpp"
#include "onlyme/wav_io.hpp"

#include <condition_variable>
#include <memory>
#include <mutex>
#include <thread>

namespace onlyme {

// One producer (inference worker), one disk thread. Never sends audio to render.
// The controller serializes start/finish. A zero duration means manual stop.
class AbRecorder {
public:
    static constexpr auto raw_file = L"01_原麦.wav";
    static constexpr auto processed_file = L"02_处理后.wav";
    ~AbRecorder();
    bool start(const std::filesystem::path& dir, uint32_t raw_rate, uint32_t wet_rate,
               uint32_t seconds, uint64_t generation, std::string& error, size_t queued_raw = 0);
    bool finish(std::string& error, bool drain = true);
    bool active() const noexcept { return active_.load(std::memory_order_acquire); }
    uint64_t elapsed_ms() const noexcept { return elapsed_.load(std::memory_order_relaxed); }
    void interrupt() noexcept;
    void render_reset(uint64_t old_generation);
    void input(std::span<const float> raw, size_t pending_wet, uint64_t generation);
    void output(std::span<const float> wet, uint64_t generation);

private:
    void write_loop();
    void end_locked(bool failed);
    std::atomic<bool> active_{false};
    std::atomic<uint64_t> elapsed_{0};
    std::mutex mutex_;
    std::condition_variable changed_;
    std::thread writer_;
    std::unique_ptr<SpscRingBuffer<float>> raw_, wet_;
    StreamingWavWriter raw_file_, wet_file_;
    uint32_t raw_rate_ = 0, wet_rate_ = 0;
    uint64_t generation_ = 0, limit_ = 0;
    size_t skip_ = 0, skip_raw_ = 0;
    bool started_ = false, draining_ = false, failed_ = false;
};

} // namespace onlyme
