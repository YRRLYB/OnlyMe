#include "onlyme/ab_recorder.hpp"

#include <chrono>
#include <cmath>
#include <numeric>

namespace onlyme {

AbRecorder::~AbRecorder() {
    std::string ignored;
    finish(ignored, false);
}

bool AbRecorder::start(const std::filesystem::path& dir, uint32_t raw_rate, uint32_t wet_rate,
                       uint32_t seconds, uint64_t generation, std::string& error, size_t queued_raw) {
    if (writer_.joinable() || !raw_rate || !wet_rate) {
        error = "录音尚未结束或采样率无效。";
        return false;
    }
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    if (ec || std::filesystem::exists(dir / raw_file, ec) || ec ||
        std::filesystem::exists(dir / processed_file, ec) || ec) {
        error = "录音目录不可用或已有录音，请换一个目录。";
        return false;
    }
    try {
        raw_ = std::make_unique<SpscRingBuffer<float>>(raw_rate * 2);
        wet_ = std::make_unique<SpscRingBuffer<float>>(wet_rate * 2);
        raw_rate_ = raw_rate;
        wet_rate_ = wet_rate;
        generation_ = generation;
        skip_raw_ = queued_raw;
        // Both files must fit in a standard RIFF/WAV file.
        const uint64_t max_seconds = ((0xffffffffull - 64) / sizeof(float)) / std::max(raw_rate, wet_rate);
        limit_ = wet_rate * (seconds ? std::min<uint64_t>(seconds, max_seconds) : max_seconds);
        if (!raw_file_.open(dir / raw_file, raw_rate, error) ||
            !wet_file_.open(dir / processed_file, wet_rate, error)) {
            raw_file_.close();
            wet_file_.close();
            error = "无法创建两份 WAV 文件，请检查目录权限和磁盘空间。";
            return false;
        }
        std::lock_guard lock(mutex_);
        started_ = draining_ = failed_ = false;
        elapsed_.store(0);
        active_.store(true);
        writer_ = std::thread(&AbRecorder::write_loop, this);
        return true;
    } catch (...) {
        active_.store(false);
        raw_file_.close();
        wet_file_.close();
        error = "录音初始化失败，请检查目录权限和可用空间。";
        return false;
    }
}

void AbRecorder::end_locked(bool failed) {
    failed_ |= failed;
    active_.store(false, std::memory_order_release);
    changed_.notify_all();
}

void AbRecorder::interrupt() noexcept {
    if (!active()) return;
    std::lock_guard lock(mutex_);
    end_locked(false);
}

void AbRecorder::render_reset(uint64_t old_generation) {
    if (!active()) return;
    std::lock_guard lock(mutex_);
    // Render clock correction never discards the recorded model output.
    if (active() && generation_ == old_generation) ++generation_;
}

bool AbRecorder::finish(std::string& error, bool drain) {
    if (!writer_.joinable()) return false;
    {
        std::unique_lock lock(mutex_);
        // Freeze the raw end point and let any in-flight model frames catch up.
        if (active() && drain && started_) {
            draining_ = true;
            changed_.notify_all();
            changed_.wait_for(lock, std::chrono::milliseconds(250), [&] { return !active(); });
        }
        end_locked(false);
    }
    writer_.join();
    raw_.reset();
    wet_.reset();
    if (failed_) error = "录音写入失败或磁盘过慢，两份录音可能不完整。";
    else if (!wet_file_.frames_written()) error = "没有录到音频，请检查麦克风并稍后再试。";
    return !failed_ && wet_file_.frames_written() > 0;
}

void AbRecorder::input(std::span<const float> raw, size_t pending_wet, uint64_t generation) {
    if (!active()) return;
    std::lock_guard lock(mutex_);
    if (!active() || draining_ || generation != generation_) return;
    if (skip_raw_) {
        const size_t trim = std::min(raw.size(), skip_raw_);
        skip_raw_ -= trim;
        raw = raw.subspan(trim);
        if (raw.empty()) return;
        pending_wet += (trim * wet_rate_ + raw_rate_/2) / raw_rate_;
    }
    if (!started_) {
        // Ignore separated samples belonging to input before this recording.
        skip_ = pending_wet;
        started_ = true;
    }
    if (raw_->push(raw) != raw.size()) end_locked(true);
}

void AbRecorder::output(std::span<const float> wet, uint64_t generation) {
    if (!active()) return;
    std::lock_guard lock(mutex_);
    if (!active() || !started_ || generation != generation_) return;
    const size_t trim = std::min(skip_, wet.size());
    skip_ -= trim;
    wet = wet.subspan(trim);
    if (!wet.empty() && wet_->push(wet) != wet.size()) end_locked(true);
    changed_.notify_all();
}

void AbRecorder::write_loop() {
    try {
        // Only write integer groups with identical duration at both rates,
        // including 44.1 kHz capture versus 16 kHz model output.
        const size_t common = std::gcd(raw_rate_, wet_rate_);
        const size_t a = raw_rate_ / common, b = wet_rate_ / common;
        const size_t batch = std::max<size_t>(1, common / 10);
        std::vector<float> raw(batch * a), wet(batch * b);
        std::unique_lock lock(mutex_);
        while (true) {
            changed_.wait(lock, [&] {
                return !active() || (draining_ && raw_->available_read() < a) ||
                       (raw_->available_read() >= a && wet_->available_read() >= b);
            });
            const size_t groups = std::min({batch, raw_->available_read() / a, wet_->available_read() / b,
                static_cast<size_t>((limit_ - wet_file_.frames_written()) / b)});
            if (!groups) break;
            auto r = std::span<float>(raw).first(groups * a);
            auto w = std::span<float>(wet).first(groups * b);
            raw_->pop(r);
            wet_->pop(w);
            lock.unlock();
            const bool ok = raw_file_.append(r) && wet_file_.append(w);
            const auto written = wet_file_.frames_written();
            elapsed_.store(written * 1000 / wet_rate_, std::memory_order_relaxed);
            lock.lock();
            if (!ok || written >= limit_) {
                failed_ |= !ok;
                break;
            }
        }
        end_locked(false);
    } catch (...) {
        std::lock_guard lock(mutex_);
        end_locked(true);
    }
    const bool raw_ok = raw_file_.close();
    const bool wet_ok = wet_file_.close();
    std::lock_guard lock(mutex_);
    failed_ |= !raw_ok || !wet_ok;
}

} // namespace onlyme
