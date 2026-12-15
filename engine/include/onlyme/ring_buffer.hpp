#pragma once

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <vector>

namespace onlyme {

// Wait-free Single-Producer Single-Consumer ring buffer.
// Capacity is fixed at construction (rounded up to power of 2).
// Zero heap allocations in push/pop/clear.
template <typename T>
class SpscRingBuffer {
public:
    explicit SpscRingBuffer(size_t min_capacity = 16384) {
        size_t cap = 64;
        while (cap < min_capacity) cap <<= 1;
        mask_ = cap - 1;
        buf_.resize(cap);
    }

    size_t capacity() const noexcept { return buf_.size() - 1; }

    size_t available_read() const noexcept {
        const size_t w = write_idx_.load(std::memory_order_acquire);
        const size_t r = read_idx_.load(std::memory_order_relaxed);
        return (w - r) & mask_;
    }

    size_t available_write() const noexcept {
        const size_t w = write_idx_.load(std::memory_order_relaxed);
        const size_t r = read_idx_.load(std::memory_order_acquire);
        return capacity() - ((w - r) & mask_);
    }

    // Producer only. Returns number of elements actually written.
    size_t push(std::span<const T> data) noexcept {
        const size_t w = write_idx_.load(std::memory_order_relaxed);
        const size_t r = read_idx_.load(std::memory_order_acquire);
        const size_t free_space = capacity() - ((w - r) & mask_);
        const size_t to_write = std::min(data.size(), free_space);
        if (to_write == 0) return 0;

        const size_t first = std::min(to_write, buf_.size() - w);
        std::memcpy(buf_.data() + w, data.data(), first * sizeof(T));
        const size_t second = to_write - first;
        if (second > 0) {
            std::memcpy(buf_.data(), data.data() + first, second * sizeof(T));
        }
        write_idx_.store((w + to_write) & mask_, std::memory_order_release);
        return to_write;
    }

    // Consumer only. Returns number of elements actually read.
    size_t pop(std::span<T> out) noexcept {
        const size_t r = read_idx_.load(std::memory_order_relaxed);
        const size_t w = write_idx_.load(std::memory_order_acquire);
        const size_t avail = (w - r) & mask_;
        const size_t to_read = std::min(out.size(), avail);
        if (to_read == 0) return 0;

        const size_t first = std::min(to_read, buf_.size() - r);
        std::memcpy(out.data(), buf_.data() + r, first * sizeof(T));
        const size_t second = to_read - first;
        if (second > 0) {
            std::memcpy(out.data() + first, buf_.data(), second * sizeof(T));
        }
        read_idx_.store((r + to_read) & mask_, std::memory_order_release);
        return to_read;
    }

    // Consumer only. Discard up to count elements without copying.
    size_t drop(size_t count) noexcept {
        const size_t r = read_idx_.load(std::memory_order_relaxed);
        const size_t w = write_idx_.load(std::memory_order_acquire);
        const size_t avail = (w - r) & mask_;
        const size_t to_drop = std::min(count, avail);
        read_idx_.store((r + to_drop) & mask_, std::memory_order_release);
        return to_drop;
    }

    // Consumer only (or when threads are stopped). Drops all pending data.
    void clear_consumer() noexcept {
        const size_t w = write_idx_.load(std::memory_order_acquire);
        read_idx_.store(w, std::memory_order_release);
    }

    // Only safe when producer and consumer are stopped.
    void reset() noexcept {
        read_idx_.store(0, std::memory_order_relaxed);
        write_idx_.store(0, std::memory_order_relaxed);
    }

private:
    size_t mask_ = 0;
    std::vector<T> buf_;
    alignas(64) std::atomic<size_t> write_idx_{0};
    alignas(64) std::atomic<size_t> read_idx_{0};
};

// Fixed-size packet metadata for lock-free diagnostic logging off audio threads.
struct PacketRecord {
    uint64_t first_frame = 0;
    uint32_t frame_count = 0;
    uint32_t flags = 0;
    int64_t sample_qpc_100ns = 0;
    int64_t ready_qpc_100ns = 0;
};

}  // namespace onlyme
