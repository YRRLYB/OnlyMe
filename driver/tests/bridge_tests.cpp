#include "../src/bridge.hpp"
#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <random>

using namespace onlyme_driver;

static void require(bool condition, const char* what) {
    if (!condition) { std::fprintf(stderr, "FAIL: %s\n", what); std::exit(1); }
}

template<size_t N>
struct Ring {
    static constexpr uint64_t guard = 0x123456789abcdef0ULL;
    uint64_t left = guard;
    uint64_t pcm[N]{};
    uint64_t right = guard;
    Dma dma{reinterpret_cast<uint8_t*>(pcm), N, 0};
    void check() const { require(left == guard && right == guard, "DMA bounds"); }
};

static uint64_t pattern(uint64_t i) {
    const auto left = static_cast<uint32_t>((i+1)*0x9e3779b9ULL);
    return (static_cast<uint64_t>(left ^ UINT32_MAX) << 32) | left;
}

int main() {
    Clock clock;
    constexpr uint64_t hz = 10000003;
    uint64_t now = 0, played = 0;
    clock.start(0,hz);
    Bridge bridge;
    Ring<480> render;
    Ring<960> capture;
    std::mt19937 random(125);
    for (int tick = 0; tick < 600000; ++tick) {
        now += 5000 + random()%10000;
        const auto frames = clock.advance(now);
        require(played + frames == now*rate/hz, "QPC drift");
        for (uint64_t j = 0; j < frames; ++j)
            render.pcm[(played+j)%render.dma.frames] = pattern(played+j);
        bridge.transfer(render.dma, capture.dma, frames);
        for (uint64_t j = 0; j < frames; ++j) {
            const uint64_t index = played+j;
            const auto expected = index < delay_frames ? 0 : pattern(index-delay_frames);
            require(capture.pcm[index % capture.dma.frames] == expected, "sample or channel mismatch");
            require(!render.pcm[index % render.dma.frames], "stale render frame");
        }
        played += frames;
        require(render.dma.position == played && capture.dma.position == played, "position mismatch");
        render.check(); capture.check();
    }
    std::printf("PASS: %llu stereo PCM32 frames, 600000 irregular ticks, exact %u-frame FIFO\n",
                static_cast<unsigned long long>(played), delay_frames);
    require(clock.advance(now) == 0 && clock.advance(1) == 0, "clock reset");
    Dma stopped{};
    for (unsigned j = 0; j < 30; ++j) bridge.transfer(stopped, capture.dma, 48);
    require(std::all_of(std::begin(capture.pcm),std::end(capture.pcm),[](auto v){return v==0;}),
            "capture without producer");
    std::fill(std::begin(render.pcm), std::end(render.pcm), UINT64_MAX);
    bridge.transfer(render.dma,stopped,240);
    bridge.reset();
    bridge.transfer(render.dma,capture.dma,delay_frames);
    require(std::all_of(std::begin(capture.pcm),std::end(capture.pcm),[](auto v){return v==0;}),
            "pre-roll leaked after new capture");
    bridge.transfer(render.dma,capture.dma,rate*5);
    require(std::all_of(std::begin(render.pcm),std::end(render.pcm),[](auto v){return v==0;}),
            "late callback repeated old audio");
    require(std::all_of(std::begin(capture.pcm),std::end(capture.pcm),[](auto v){return v==0;}),
            "late callback left stale capture");
    render.check(); capture.check();
    std::puts("PASS: stop/restart, capture-only, render-only, ring wrap, clock reset, long stall");
}
