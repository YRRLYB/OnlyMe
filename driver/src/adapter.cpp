#include "adapter.hpp"

using onlyme_driver::Dma;

static void TimerCallback(PEX_TIMER, PVOID context) {
    static_cast<Adapter*>(context)->tick();
}

Adapter::Adapter() { KeInitializeSpinLock(&lock); }
Adapter::~Adapter() { NT_ASSERT(!timer_); }

NTSTATUS Adapter::start() {
    timer_ = ExAllocateTimer(TimerCallback, this, EX_TIMER_HIGH_RESOLUTION);
    return timer_ ? STATUS_SUCCESS : STATUS_INSUFFICIENT_RESOURCES;
}

void Adapter::stop() {
    KIRQL irql;
    KeAcquireSpinLock(&lock, &irql);
    stopped_ = true;
    auto timer = timer_;
    timer_ = nullptr;
    for (auto* s : streams) {
        if (!s) continue;
        s->state = KSSTATE_STOP;
        if (s->buffer) RtlZeroMemory(s->buffer, s->frames * s->frame_bytes);
    }
    bridge_.reset();
    KeReleaseSpinLock(&lock, irql);
    // PnP stop/remove runs at PASSIVE_LEVEL. Do not wait while holding lock.
    if (timer) ExDeleteTimer(timer, TRUE, TRUE, nullptr);
}

NTSTATUS Adapter::state(Stream* stream, KSSTATE next) {
    if (next < KSSTATE_STOP || next > KSSTATE_RUN) return STATUS_INVALID_PARAMETER;
    KIRQL irql;
    KeAcquireSpinLock(&lock, &irql);
    NTSTATUS result = STATUS_SUCCESS;
    if (stopped_ || streams[stream->capture ? 1 : 0] != stream) {
        result = next == KSSTATE_STOP ? STATUS_SUCCESS : STATUS_DEVICE_NOT_READY;
    } else if (next == KSSTATE_RUN && (!stream->buffer || !stream->frames)) {
        result = STATUS_INVALID_DEVICE_STATE;
    } else {
        auto* peer = streams[stream->capture ? 0 : 1];
        const bool peer_running = peer && peer->state == KSSTATE_RUN;
        const bool was = stream->state == KSSTATE_RUN, now = next == KSSTATE_RUN;
        stream->state = next;
        if (next == KSSTATE_STOP) stream->position = 0;
        if (was != now) {
            bridge_.reset();
            if (!now && stream->buffer) RtlZeroMemory(stream->buffer, stream->frames * stream->frame_bytes);
            if (!now && !stream->capture && peer && peer->buffer)
                RtlZeroMemory(peer->buffer, peer->frames * peer->frame_bytes);
            if (!peer_running) {
                if (now) {
                    LARGE_INTEGER frequency;
                    const auto time = KeQueryPerformanceCounter(&frequency);
                    clock_.start(time.QuadPart, frequency.QuadPart);
                    ExSetTimer(timer_, -10000, 10000, nullptr);
                } else {
                    ExCancelTimer(timer_, nullptr);
                }
            }
        }
    }
    KeReleaseSpinLock(&lock, irql);
    return result;
}

static Dma view(Stream* s) {
    if (s && s->state == KSSTATE_RUN && s->buffer)
        return {s->buffer, s->frames, s->position};
    return {};
}

void Adapter::tick() {
    KIRQL irql;
    KeAcquireSpinLock(&lock, &irql);
    if (!stopped_) {
        Dma buffers[] = {view(streams[0]), view(streams[1])};
        const auto elapsed = clock_.advance(KeQueryPerformanceCounter(nullptr).QuadPart);
        bridge_.transfer(buffers[0], buffers[1], elapsed);
        KeMemoryBarrier();
        for (unsigned i = 0; i < 2; ++i) {
            if (!buffers[i].running()) continue;
            auto* s = streams[i];
            const auto previous = s->position;
            s->position = buffers[i].position;
            s->notify(previous);
        }
    }
    KeReleaseSpinLock(&lock, irql);
}
