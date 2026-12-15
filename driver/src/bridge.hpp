#pragma once
#ifdef _KERNEL_MODE
using uint8_t = UCHAR;
using uint32_t = unsigned int;
using uint64_t = ULONGLONG;
#else
#include <stdint.h>
#endif
#include <string.h>

// This file is built both in the driver and in the device-free regression test.
// No floating point, heap allocation, waiting, or user-mode pointers.
namespace onlyme_driver {
constexpr uint32_t rate = 48000;
constexpr uint32_t frame_bytes = 8; // two signed 32-bit PCM channels
constexpr uint32_t max_buffer_bytes = 4800 * frame_bytes;
constexpr uint32_t delay_frames = 96; // two milliseconds, independent of timer jitter

class Clock {
    uint64_t last_ = 0, frequency_ = 0, remainder_ = 0;
public:
    void start(uint64_t now, uint64_t hz) {
        last_ = now;
        frequency_ = hz;
        remainder_ = 0;
    }
    uint64_t advance(uint64_t now) {
        if (now < last_ || !frequency_) {
            start(now, frequency_);
            return 0;
        }
        const auto ticks = now - last_;
        last_ = now;
        // Keep sub-frame time even if the callback cadence is not exactly 1 ms.
        const auto scaled = (ticks % frequency_) * rate + remainder_;
        remainder_ = scaled % frequency_;
        return ticks / frequency_ * rate + scaled / frequency_;
    }
};

struct Dma {
    uint8_t* data;
    uint32_t frames;
    uint64_t position;
    bool running() const { return data && frames && frames <= max_buffer_bytes / frame_bytes; }
    void clear() const { if (running()) memset(data, 0, frames * frame_bytes); }
};

class Bridge {
    uint64_t fifo_[delay_frames]{};
    uint32_t cursor_ = 0;
public:
    void reset() {
        memset(fifo_, 0, sizeof(fifo_));
        cursor_ = 0;
    }
    void transfer(Dma& render, Dma& capture, uint64_t elapsed) {
        if (!elapsed) return;
        const bool send = render.running(), receive = capture.running();
        if (!send && !receive) { reset(); return; }
        if (elapsed > rate/100 || (send && elapsed >= render.frames) ||
            (receive && elapsed >= capture.frames)) {
            // A missed ring revolution has no trustworthy content. Resync both
            // positions instead of publishing the same speech twice.
            reset();
            render.clear();
            capture.clear();
            if (send) render.position += elapsed;
            if (receive) capture.position += elapsed;
            return;
        }
        if (!send || !receive) reset();
        auto src = send ? static_cast<uint32_t>(render.position % render.frames) : 0u;
        auto dst = receive ? static_cast<uint32_t>(capture.position % capture.frames) : 0u;
        for (uint64_t i = 0; i < elapsed; ++i) {
            uint64_t sample = 0;
            if (send) {
                auto* slot = render.data + src*frame_bytes;
                if (receive) memcpy(&sample, slot, frame_bytes);
                // The producer can disappear before PortCls closes its stream.
                // Clear a consumed DMA slot so an underrun becomes silence.
                memset(slot, 0, frame_bytes);
                if (++src == render.frames) src = 0;
            }
            if (receive) {
                memcpy(capture.data + dst*frame_bytes, &fifo_[cursor_], frame_bytes);
                fifo_[cursor_] = sample;
                if (++cursor_ == delay_frames) cursor_ = 0;
                if (++dst == capture.frames) dst = 0;
            }
        }
        if (send) render.position += elapsed;
        if (receive) capture.position += elapsed;
    }
};
} // namespace onlyme_driver
