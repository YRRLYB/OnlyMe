#include "onlyme/dsp_utils.hpp"
#include "onlyme/pipeline.hpp"
#include "onlyme/profile_store.hpp"
#include "onlyme/resampler.hpp"
#include "onlyme/ring_buffer.hpp"
#include "onlyme/speech_gate.hpp"
#include "onlyme/wav_io.hpp"
#include "onlyme/models/model_manifest.hpp"
#include "onlyme/models/scicom_extractor.hpp"
#include "onlyme/models/stft.hpp"
#include "onlyme/models/voxlock_extractor.hpp"
#include "onlyme/models/native48_extractor.hpp"
#include "onlyme/win/wasapi_devices.hpp"

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <iostream>
#include <numbers>
#include <random>
#include <vector>
#ifdef _WIN32
#include <windows.h>
#include <mmsystem.h>
#endif

using namespace onlyme;

namespace {

int g_failures = 0;

void check(bool cond, const char* msg) {
    if (!cond) {
        std::cerr << "[FAIL] " << msg << std::endl;
        ++g_failures;
    } else {
        std::cout << "[PASS] " << msg << std::endl;
    }
}

// Mock extractor for fault-injection and safety invariant tests.
class FaultMockExtractor final : public TargetExtractor {
public:
    enum class Behavior { NormalGainHalf, ReturnError, EmitNaN };
    Behavior behavior = Behavior::NormalGainHalf;
    int reset_count = 0;
    int prepare_count = 0;

    ModelInfo info() const override { return ModelInfo{16000, 160, 320, 0, 640}; }
    bool prepare(const EnrolledProfile&) override {
        ++prepare_count;
        return true;
    }
    StepResult push(std::span<const float> in, std::span<float> out) noexcept override {
        if (behavior == Behavior::ReturnError) return StepResult{0, std::nullopt, false};
        if (out.size() < in.size()) return StepResult{0, std::nullopt, false};
        for (size_t i = 0; i < in.size(); ++i) {
            out[i] = (behavior == Behavior::EmitNaN && i == 10)
                         ? std::numeric_limits<float>::quiet_NaN()
                         : (in[i] * 0.5f);
        }
        return StepResult{static_cast<uint32_t>(in.size()), 0.9f, true};
    }
    void reset() noexcept override { ++reset_count; }
};

void test_virtual_route() {
    using namespace onlyme::win;
    auto endpoint = [](const char* name, AudioFlow flow, const char* adapter = "") {
        AudioEndpointInfo e;
        e.flow = flow;
        e.id = e.friendly_name = name;
        e.adapter_name = adapter;
        return e;
    };
    constexpr auto mic = AudioFlow::Capture;
    constexpr auto out = AudioFlow::Render;
    std::vector<AudioEndpointInfo> eps{
        endpoint("USB headset", out), endpoint("USB microphone", mic)
    };
    check(!preferred_virtual_endpoint(eps, out), "OnlyMe driver never chooses real speakers by default");
    eps.push_back(endpoint("CABLE Input (VB-Audio Virtual Cable)", out));
    eps.push_back(endpoint("CABLE Output (VB-Audio Virtual Cable)", mic));
    check(virtual_route(endpoint("OnlyMe Microphone", mic, "VB-Audio Virtual Cable")) == VirtualRoute::VbCable,
          "OnlyMe driver distinguishes renamed VB-CABLE capture from its own adapter");
    eps.push_back(endpoint("OnlyMe Input", out));
    check(preferred_virtual_endpoint(eps, out) == &eps[2], "OnlyMe driver partial pair keeps VB-CABLE fallback");
    eps.push_back(endpoint("CABLE In 16ch (VB-Audio Virtual Cable)", out, "VB-Audio Virtual Cable"));
    check(preferred_virtual_endpoint(eps, out) == &eps[2], "OnlyMe driver ignores extra 16-channel VB render pins");
    eps.pop_back();
    eps.push_back(endpoint("Renamed capture", mic, "OnlyMe Virtual Audio"));
    check(preferred_virtual_endpoint(eps, out) == &eps[2] &&
          preferred_virtual_endpoint(eps, out, VirtualRoute::OnlyMe) == &eps[4] &&
          preferred_virtual_endpoint(eps, mic, VirtualRoute::OnlyMe) == &eps[5],
          "OnlyMe driver available after rename while signed VB-CABLE stays preferred");
    check(preferred_virtual_endpoint(eps, mic, VirtualRoute::VbCable) == &eps[3] &&
          virtual_route(eps[5]) == VirtualRoute::OnlyMe && virtual_route(eps[1]) == VirtualRoute::None,
          "OnlyMe driver avoids virtual-to-virtual feedback");
    eps.push_back(endpoint("OnlyMe Microphone", mic));
    check(!preferred_virtual_endpoint(eps, mic, VirtualRoute::OnlyMe),
          "OnlyMe driver ambiguous pairs require explicit selection");
    eps = {endpoint("Line 1 (2- Virtual Audio Cable)",out),endpoint("Line 1(Virtual Audio Cable)",mic),
           endpoint("Line 10 (Virtual Audio Cable)",out),endpoint("Line 1 (USB DAC)",out)};
    check(preferred_virtual_endpoint(eps,out) == &eps[0] && preferred_virtual_endpoint(eps,mic) == &eps[1] &&
          virtual_route(eps[2]) == VirtualRoute::None && virtual_route(eps[3]) == VirtualRoute::None,
          "OnlyMe driver compatibility with VAC Line 1 and no arbitrary line-out routing");
}

void test_ring_buffer() {
    SpscRingBuffer<float> rb(100);
    std::vector<float> in(90), out(90);
    for (size_t i = 0; i < in.size(); ++i) in[i] = static_cast<float>(i);
    check(rb.push(in) == 90, "ring_buffer push 90");
    check(rb.available_read() == 90, "ring_buffer available_read == 90");
    check(rb.pop(std::span<float>(out.data(), 45)) == 45, "ring_buffer pop first 45");
    check(rb.push(in) <= rb.capacity(), "ring_buffer wrap-around bounded push");
    rb.clear_consumer();
    check(rb.available_read() == 0, "ring_buffer clear_consumer empties queue");
}

void test_resampler() {
    // 1. 48 kHz -> 16 kHz -> 48 kHz sine wave fidelity & group delay & chunk invariance
    StatefulResampler down(48000, 16000, 16, 8.0);
    StatefulResampler up(16000, 48000, 16, 8.0);
    check(down.group_delay_ms() > 0.5 && down.group_delay_ms() < 2.0, "downsampler group delay ~1 ms");
    check(up.group_delay_ms() > 0.5 && up.group_delay_ms() < 2.0, "upsampler group delay ~1 ms");

    const size_t N = 48000;  // 1 second
    std::vector<float> sig(N);
    for (size_t i = 0; i < N; ++i) {
        sig[i] = 0.5f * std::sin(2.0f * std::numbers::pi_v<float> * 1000.0f * static_cast<float>(i) / 48000.0f);
    }

    // Whole-buffer run
    std::vector<float> mid(down.max_output_frames(N));
    const size_t n_mid = down.process(sig, mid);
    mid.resize(n_mid);
    std::vector<float> back(up.max_output_frames(n_mid));
    const size_t n_back = up.process(mid, back);
    back.resize(n_back);

    // Steady-state RMS of 1 kHz sine should be preserved within 0.2 dB.
    const double in_rms = compute_rms(std::span<const float>(sig).subspan(4800, 38400));
    const double out_rms = compute_rms(std::span<const float>(back).subspan(4800, 38400));
    const double diff_db = std::abs(linear_to_dbfs(out_rms) - linear_to_dbfs(in_rms));
    check(diff_db < 0.25, "resampler 48k->16k->48k 1 kHz passband RMS within 0.25 dB");

    // 2. Anti-aliasing test: 12 kHz tone @ 48 kHz must be heavily attenuated (> 55 dB) when downsampled to 16 kHz!
    down.reset();
    std::vector<float> high_tone(N);
    for (size_t i = 0; i < N; ++i) {
        high_tone[i] = 0.5f * std::sin(2.0f * std::numbers::pi_v<float> * 12000.0f * static_cast<float>(i) / 48000.0f);
    }
    std::vector<float> alias_out(down.max_output_frames(N));
    const size_t n_alias = down.process(high_tone, alias_out);
    const double alias_db = linear_to_dbfs(compute_rms(std::span<const float>(alias_out).subspan(1600, n_alias - 3200))) -
                            linear_to_dbfs(compute_rms(high_tone));
    check(alias_db < -55.0, "downsampler attenuates 12 kHz alias tone by > 55 dB");

    // 3. Random chunk-size invariance vs whole-buffer run
    down.reset();
    std::mt19937 rng(42);
    std::uniform_int_distribution<size_t> chunk_dist(17, 513);
    std::vector<float> streamed;
    std::vector<float> scratch(2048);
    for (size_t pos = 0; pos < N; ) {
        const size_t c = std::min(chunk_dist(rng), N - pos);
        const size_t m = down.process(std::span<const float>(sig.data() + pos, c), scratch);
        streamed.insert(streamed.end(), scratch.data(), scratch.data() + m);
        pos += c;
    }
    double max_err = 0.0;
    const size_t cmp_len = std::min(streamed.size(), mid.size());
    for (size_t i = 0; i < cmp_len; ++i) {
        max_err = std::max(max_err, static_cast<double>(std::abs(streamed[i] - mid[i])));
    }
    check(streamed.size() == mid.size() && max_err < 1e-6, "resampler random chunk sizes match whole-buffer bit-tightly");

    // 4. Drift scale (+1000 ppm) produces ~0.1% more output samples cleanly
    up.reset();
    up.set_drift_scale(1.001);
    std::vector<float> drifted(up.max_output_frames(mid.size()) + 128);
    const size_t n_drift = up.process(mid, drifted);
    const double ratio = static_cast<double>(n_drift) / static_cast<double>(mid.size() * 3);
    check(std::abs(ratio - 1.001) < 0.0005, "resampler +1000 ppm drift ratio accurate");
}

void test_dft320() {
    models::RealDft320 dft;
    std::mt19937 rng(123);
    std::uniform_real_distribution<float> dist(-1.0f, 1.0f);
    std::array<float, 320> x{}, y{};
    for (float& v : x) v = dist(rng);
    std::array<float, 161> re{}, im{};
    dft.rfft(x, re, im);
    dft.irfft(re, im, y);
    float max_err = 0.0f;
    for (size_t i = 0; i < 320; ++i) max_err = std::max(max_err, std::abs(x[i] - y[i]));
    check(max_err < 1e-5f, "RealDft320 irfft(rfft(x)) round-trip max_err < 1e-5");
}

void test_dpapi_profile_store() {
    const auto tmp_path = std::filesystem::temp_directory_path() / "onlyme_test_profile.omprof";
    EnrolledProfile p;
    p.model_id = "voxlock-1.3.1-int8";
    p.model_sha256 = "deadbeef";
    p.sample_rate = 16000;
    p.tensors.push_back(NamedTensor{"emb", {1, 4}, {0.1f, -0.2f, 0.3f, 0.4f}});

    std::string err;
    check(ProfileStore::save_encrypted(tmp_path, p, err), "DPAPI ProfileStore::save_encrypted");

    EnrolledProfile loaded;
    check(ProfileStore::load_encrypted(tmp_path, "voxlock-1.3.1-int8", "deadbeef", loaded, err),
          "DPAPI ProfileStore::load_encrypted valid");
    check(loaded.tensors.size() == 1 && loaded.tensors[0].data.size() == 4 &&
              std::abs(loaded.tensors[0].data[2] - 0.3f) < 1e-6f,
          "DPAPI decrypted tensor matches");

    EnrolledProfile wrong;
    check(!ProfileStore::load_encrypted(tmp_path, "other-model", "deadbeef", wrong, err),
          "DPAPI rejects mismatched model_id");
    check(!ProfileStore::load_encrypted(tmp_path, "voxlock-1.3.1-int8", "wrongsha", wrong, err),
          "DPAPI rejects mismatched sha256");
    check(ProfileStore::delete_profile(tmp_path, err) && !std::filesystem::exists(tmp_path),
          "DPAPI ProfileStore::delete_profile removes file");
}

void test_speech_gate() {
    EnrolledSpeechGate gate(16000, SpeechGateConfig::from_preset(GatePreset::Daily));
    std::vector<float> in(160, 0.1f);
    std::vector<float> out(160, 0.1f);

    // Starts closed -> low prob keeps digital zero
    gate.process_block(in, out, 0.10f);
    check(compute_rms(out) < 1e-6, "speech gate stays closed when enrolled_prob < open_threshold");

    // High prob opens immediately (5 ms fade-in inside 10 ms block, preserving first syllable!)
    std::fill(out.begin(), out.end(), 0.1f);
    gate.process_block(in, out, 0.85f);
    check(gate.is_open() && compute_rms(out) > 0.05, "speech gate opens within first 10 ms block");

    // Nullopt probability (model without native head, e.g. VoxLock):
    // 1) Normal target speech (out_rms == in_rms == 0.1 -> -20 dBFS, ratio = 0 dB) passes untouched!
    std::fill(out.begin(), out.end(), 0.1f);
    gate.process_block(in, out, std::nullopt);
    check(std::abs(compute_rms(out) - 0.1) < 1e-4, "speech gate keeps normal target speech untouched when prob is nullopt");

    // 2) Mosquito residual (in_rms=0.1 [-20 dBFS], TSE crushed out_rms=0.005 [-46 dBFS], ratio=-26 dB) -> squelched!
    EnrolledSpeechGate strict_gate(16000, SpeechGateConfig::from_preset(GatePreset::Strict));
    std::vector<float> loud_in(160, 0.1f);
    std::vector<float> mosquito_out(160, 0.005f);
    for (int i = 0; i < 60; ++i) {  // > 280 ms hold + 200 ms smooth exponential release
        std::fill(mosquito_out.begin(), mosquito_out.end(), 0.005f);
        strict_gate.process_block(loud_in, mosquito_out, std::nullopt);
    }
    check(compute_rms(mosquito_out) < 1e-5, "strict residual expander squelches VoxLock mosquito residual to digital silence");

    // 3) Isolated 10 ms high-frequency keyboard click does NOT snap closed gate open
    EnrolledSpeechGate kb_gate(16000, SpeechGateConfig::from_preset(GatePreset::Strict));
    std::vector<float> click_frame(160, 0.0f);
    for (size_t i = 0; i < click_frame.size(); ++i) {
        // High-frequency 5.5 kHz impulsive transient (keyboard clack signature)
        click_frame[i] = 0.2f * std::sin(2.0f * std::numbers::pi_v<float> * 5500.0f * static_cast<float>(i) / 16000.0f);
    }
    kb_gate.process_block(click_frame, click_frame, std::nullopt);
    check(!kb_gate.is_open() && compute_rms(click_frame) < 1e-5,
          "closed gate rejects isolated high-frequency mechanical keyboard click");

    // 4) KeyboardClickSuppressor gently softens sharp 5 kHz keystroke transient without killing speech
    KeyboardClickSuppressor kbs(16000);
    std::vector<float> kb_sig(1600, 0.0f);
    for (size_t i = 400; i < 560; ++i) {
        kb_sig[i] = 0.4f * std::sin(2.0f * std::numbers::pi_v<float> * 5000.0f * static_cast<float>(i) / 16000.0f);
    }
    const double before_rms = compute_rms(std::span<const float>(kb_sig).subspan(420, 120));
    kbs.process_inplace(kb_sig);
    const double after_rms = compute_rms(std::span<const float>(kb_sig).subspan(420, 120));
    check(after_rms < before_rms * 0.70, "KeyboardClickSuppressor softens sharp 5 kHz keystroke transient");

    // Confirmed quiet gap triggers short-term state reset recommendation
    std::vector<float> quiet_in(160, 0.0f);
    std::vector<float> quiet_out(160, 0.0f);
    bool triggered = false;
    for (int i = 0; i < 80; ++i) {
        if (gate.process_block(quiet_in, quiet_out, 0.0f)) triggered = true;
    }
    check(triggered, "speech gate recommends short-term state reset after confirmed silence gap");
}

void test_voice_continuity() {
    const auto strict = SpeechGateConfig::from_preset(GatePreset::Strict);
    EnrolledSpeechGate gate(16000, strict);
    std::vector<float> raw(640, 0.1f), wet(640, 0.002f);
    // Soft start followed by a much louder rejected voice in the same 40 ms.
    std::fill_n(raw.begin(), 160, 0.008f);
    std::fill_n(wet.begin(), 160, 0.007f);
    gate.process_block(raw, wet, std::nullopt);
    check(compute_rms(std::span<const float>(wet).first(160)) > 0.005,
          "quiet onset survives a loud unrelated sound later in the block");
    std::fill(raw.begin(), raw.end(), 0.0032f);
    for (int i = 0; i < 12; ++i) {
        std::fill(wet.begin(), wet.end(), 0.003f);
        gate.process_block(raw, wet, std::nullopt);
    }
    check(gate.current_gain() == 1.0f, "sustained quiet ending does not pump or close");
    std::fill(raw.begin(), raw.end(), 0.12f);
    for (int i = 0; i < 8; ++i) {
        std::fill(wet.begin(), wet.end(), 0.004f);
        gate.process_block(raw, wet, std::nullopt);
    }
    check(compute_peak(wet) == 0, "strongly rejected speech fades to silence after target stops");

    KeyboardClickSuppressor keys;
    std::vector<float> vowel(640), mixed(640);
    for (size_t i = 0; i < vowel.size(); ++i) {
        const float t = static_cast<float>(i) / 16000;
        vowel[i] = 0.08f * std::sin(2 * std::numbers::pi_v<float> * 200 * t);
        mixed[i] = vowel[i];
        if (i >= 320 && i < 400)
            mixed[i] += 0.15f * std::sin(2 * std::numbers::pi_v<float> * 4200 * t);
    }
    auto residual = [&]() {
        std::vector<float> diff(640);
        for (size_t i = 0; i < diff.size(); ++i) diff[i] = mixed[i] - vowel[i];
        return compute_rms(diff);
    };
    const double before = residual();
    keys.process_inplace(mixed);
    check(residual() < 0.35 * before, "typing over a vowel reduces the click without chopping the vowel");
    keys.set_enabled(false);
    mixed = vowel;
    keys.process_inplace(mixed);
    check(mixed == vowel, "disabling keyboard filter is bit-exact");
    keys.set_enabled(true);
    std::fill(mixed.begin(), mixed.end(), 0.0f);
    keys.process_inplace(mixed, vowel);
    check(compute_peak(mixed) == 0, "keyboard detector never mixes microphone reference into silent output");
}

// Same startup cadence as VoxLock at 40 ms, with deterministic delayed audio.
class DelayedExtractor final : public TargetExtractor {
    std::vector<float> pending_;
    bool quality_;
public:
    explicit DelayedExtractor(bool quality = false) : quality_(quality) {}
    ModelInfo info() const override { return ModelInfo{16000, 128, 512, quality_ ? 640u : 0u, 640, quality_}; }
    bool prepare(const EnrolledProfile&) override { reset(); return true; }
    void reset() noexcept override { pending_.assign(quality_ ? 640 : 0, 0.0f); }
    StepResult push(std::span<const float> in, std::span<float> out) noexcept override {
        pending_.insert(pending_.end(), in.begin(), in.end());
        const size_t retained = quality_ ? 1152 : 512;
        const size_t count = pending_.size() > retained ? pending_.size() - retained : 0;
        std::copy_n(pending_.begin(), count, out.begin());
        pending_.erase(pending_.begin(), pending_.begin() + count);
        return {static_cast<uint32_t>(count), std::nullopt, true};
    }
    StepResult flush(std::span<float> out) noexcept override {
        const auto count = static_cast<uint32_t>(pending_.size());
        std::copy(pending_.begin(), pending_.end(), out.begin());
        reset();
        return {count, std::nullopt, true};
    }
};

void test_speaker_verification() {
    EnrolledSpeechGate gate(16000, SpeechGateConfig::from_preset(GatePreset::Strict));
    std::vector<float> in(640, 0.08f), out(640);
    auto step = [&](std::optional<float> similarity, float amplitude = 0.08f) {
        std::fill(out.begin(), out.end(), amplitude);
        gate.process_block(in, out, std::nullopt, similarity, true);
    };
    step(0.4f);
    step(0.01f);
    for (int i = 0; i < 6; ++i) step(std::nullopt, 0.003f);
    check(gate.is_open() && gate.current_gain() == 1, "one uncertain verification does not cut a quiet ending");
    for (int i = 0; i < 20; ++i) step(i % 4 == 0 ? std::optional<float>(0.01f) : std::nullopt);
    check(gate.current_gain() == 0 && compute_peak(out) == 0, "repeated voice mismatches suppress a loud model leak");
    for (size_t i = 0; i < in.size(); ++i) in[i] = (i & 1) ? 0.08f : -0.08f;
    step(std::nullopt);
    check(gate.current_gain() > 0.60f && gate.current_gain() < 0.7f,
          "overlap can soften a stale speaker veto without opening fully");
    std::fill(in.begin(), in.end(), 0.08f);
    step(0.43f);
    check(gate.is_open() && gate.current_gain() == 1, "target can interrupt a rejected speaker");
    gate.configure(SpeechGateConfig::from_preset(GatePreset::AntiMosquito));
    step(std::nullopt);
    check(compute_peak(out) == 0, "extreme mode waits for a new voice match");
    step(0.38f);
    check(gate.is_open(), "extreme mode opens on match");
    for (int i = 0; i < 20; ++i) step(std::nullopt);
    check(compute_peak(out) == 0, "stale verification cannot keep extreme mode open");
    gate.configure(SpeechGateConfig::from_preset(GatePreset::Off));
    step(-0.45f);
    check(in == out, "gate off leaves separated speech unchanged");
}

void test_delayed_stream() {
    PipelineConfig cfg{};
    cfg.capture_sample_rate = cfg.render_sample_rate = 16000;
    cfg.model_block_samples = 640;
    cfg.gate = SpeechGateConfig::from_preset(GatePreset::Strict);
    EnrolledProfile profile;
    std::string err;
    std::vector<float> in(1280, 0.15f), out;
    std::fill_n(in.begin(), 640, 0.008f);
    std::vector<double> times;
    DelayedExtractor offline;
    check(AudioPipeline::process_offline(offline, profile, in, 640, cfg.gate, false, out, times, err)
          && out[300] == in[300] && out.back() == in.back(), "delayed model uses aligned reference across pushes");
    std::fill(in.begin(), in.end(), 0.0001f);
    check(AudioPipeline::process_offline(offline, profile, in, 640, cfg.gate, false, out, times, err)
          && compute_peak(out) == 0, "tail flush cannot bypass the closed speech gate");

    AudioPipeline pipe;
    check(pipe.initialize(cfg, std::make_unique<DelayedExtractor>(), &profile, err), "initialize delayed worker");
    pipe.start();
    std::vector<float> pull(80), block(640, 0.04f), played;
    pipe.on_render_pull(pull);  // observe start generation
    bool ready = true;
    for (uint64_t i = 1; i <= 8; ++i) {
        pipe.on_capture_samples(block, 0);
        for (int wait = 0; wait < 100 && pipe.snapshot_metrics().worker_blocks < i; ++wait)
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        ready &= pipe.snapshot_metrics().worker_blocks == i;
        for (int j = 0; j < 8; ++j) {
            pipe.on_render_pull(pull);
            played.insert(played.end(), pull.begin(), pull.end());
        }
    }
    pipe.stop();
    // 32 ms partial-block compensation + 20 ms cushion. No hole after fade-in.
    constexpr size_t prefill = 52 * 16;
    check(ready && compute_peak(std::span<const float>(played).first(prefill)) == 0 &&
          played[prefill+8] > 0 && *std::min_element(played.begin() + prefill+88, played.end()) > 0.035f &&
          pipe.snapshot_metrics().render_underruns == 0, "VoxLock startup plays continuously after 52 ms prefill");

    // Verify anti-pop smooth decay/fade-in across a forced underrun and rapid cushion recovery on silence.
    AudioPipeline recover_pipe;
    cfg.gate = SpeechGateConfig::from_preset(GatePreset::Off);
    check(recover_pipe.initialize(cfg, std::make_unique<DelayedExtractor>(), &profile, err),
          "underrun test pipeline init");
    recover_pipe.start();
    std::vector<float> active_block(640, 0.30f), silent_block(640, 0.0f);
    recover_pipe.on_render_pull(pull);  // observe generation
    // Stream 6 blocks in sync so worker_blocks > 5 and output is steady at 0.30f.
    std::vector<float> stream;
    for (uint64_t i = 1; i <= 6; ++i) {
        recover_pipe.on_capture_samples(active_block, 0);
        for (int wait = 0; wait < 100 && recover_pipe.snapshot_metrics().worker_blocks < i; ++wait)
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        for (int j = 0; j < 8; ++j) {
            recover_pipe.on_render_pull(pull);
            stream.insert(stream.end(), pull.begin(), pull.end());
        }
    }
    // Drain remaining cushion to force a clean mid-signal underrun.
    for (int p = 0; p < 12; ++p) {
        recover_pipe.on_render_pull(pull);
        stream.insert(stream.end(), pull.begin(), pull.end());
    }
    const auto after_drain = recover_pipe.snapshot_metrics();
    // Feed one more active block and pull to verify smooth fade-in upon resume.
    recover_pipe.on_capture_samples(active_block, 0);
    for (int wait = 0; wait < 100 && recover_pipe.snapshot_metrics().worker_blocks < 7; ++wait)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    for (int p = 0; p < 8; ++p) {
        recover_pipe.on_render_pull(pull);
        stream.insert(stream.end(), pull.begin(), pull.end());
    }
    float max_step = 0.0f;
    for (size_t i = 1; i < stream.size(); ++i)
        max_step = std::max(max_step, std::abs(stream[i] - stream[i - 1]));
    check(after_drain.render_underruns > 0 && max_step < 0.025f && stream.back() > 0.25f,
          "underrun decays and resumes smoothly without hard click");
    // Feed two silent blocks (DelayedExtractor has 512-sample delay so block 8 drains the active tail
    // and block 9 is pure silence) and verify cushion snaps back up rapidly.
    recover_pipe.on_capture_samples(silent_block, 0);
    for (int wait = 0; wait < 100 && recover_pipe.snapshot_metrics().worker_blocks < 8; ++wait)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    for (int p = 0; p < 8; ++p) recover_pipe.on_render_pull(pull);
    recover_pipe.on_capture_samples(silent_block, 0);
    for (int wait = 0; wait < 100 && recover_pipe.snapshot_metrics().worker_blocks < 9; ++wait)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    const size_t refilled = recover_pipe.snapshot_metrics().out_fifo_frames;
    recover_pipe.stop();
    // 20 ms cushion at 16 kHz = 320 frames, plus the 640-frame silent block pushed without pulling.
    check(refilled >= 640 + 300, "underrun recovery restores render cushion immediately on silence");
}

void test_wideband_voice() {
    WidebandVoice detail;
    std::vector<float> in(800), whole(2400), blocked(2400);
    for (size_t i = 0; i < in.size(); ++i)
        in[i] = 0.1f * std::sin(2 * std::numbers::pi_v<float> * 5500 * static_cast<float>(i) / 16000);
    check(detail.process(in, whole, true) == 2400 && compute_peak(whole) < 0.4f,
          "quality produces bounded 48 kHz samples");
    detail.reset();
    detail.process(std::span(in).first(128), std::span(blocked).first(384), true);
    detail.process(std::span(in).subspan(128), std::span(blocked).subspan(384), true);
    check(blocked == whole, "quality output is independent of block boundaries");
    detail.reset();
    std::fill(in.begin(), in.end(), 0.0f);
    detail.process(in, whole, true);
    check(compute_peak(whole) == 0, "quality clears history on mute, cannot generate speech from silence");
}

void test_paired_recording() {
    const auto root = std::filesystem::temp_directory_path() /
        ("onlyme-ab-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    std::string err;
    EnrolledProfile dummy;
    PipelineConfig cfg;
    cfg.local_recording_only = true;
    cfg.capture_sample_rate = 48000;
    cfg.render_sample_rate = 48000;
    cfg.model_block_samples = 640;
    cfg.gate = SpeechGateConfig::from_preset(GatePreset::Off);
    cfg.enable_highpass = true;
    cfg.enable_keyboard_suppressor = false;
    AudioPipeline pipe;
    check(pipe.initialize(cfg, std::make_unique<DelayedExtractor>(), &dummy, err),
          "AB initialize capture-only pipeline");
    pipe.start();
    const auto wait_blocks = [&](uint64_t n) {
        for (int i = 0; i < 500 && pipe.snapshot_metrics().worker_blocks < n; ++i)
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        return pipe.snapshot_metrics().worker_blocks >= n;
    };
    std::vector<float> preroll(1920, 0.23f);
    pipe.on_capture_samples(preroll, 0);
    check(wait_blocks(1), "AB warm up before manual recording");
    const auto first = root / L"对比一";
    check(pipe.start_local_ab_capture(first, 0, err), "AB manual start");
    check(!pipe.start_local_ab_capture(first, 0, err), "AB cannot overwrite a running take");
    std::vector<float> raw(48000, 0.035f);
    raw[24000] = 0.88f;
    pipe.on_capture_samples(raw, 0);
    check(wait_blocks(26), "AB process delayed 48 kHz input");
    // Continue processing future blocks while stop drains previously captured input.
    std::thread drain([&] {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        pipe.on_capture_samples(preroll, 0);
    });
    check(pipe.finish_local_ab_capture(err), "AB manual stop and finalize WAV headers");
    drain.join();
    WavData a, b;
    const auto read_pair = [&](const auto& dir) {
        return read_wav_mono(dir / AbRecorder::raw_file, a, err) &&
               read_wav_mono(dir / AbRecorder::processed_file, b, err);
    };
    if (read_pair(first)) {
        check(a.sample_rate == 48000 && a.samples == raw, "AB raw is native mono, exact before high pass and resampling");
        check(b.sample_rate == 16000 && b.samples.size() == 16000 && pipe.ab_elapsed_ms() == 1000,
              "AB files have identical duration after model delay compensation");
        if (b.samples.size() == 16000) {
            const auto peak = std::max_element(b.samples.begin(), b.samples.end()) - b.samples.begin();
            check(peak == 8000 && std::abs(b.samples[4000]) < 1e-5f, "AB processed audio aligned and high-passed");
        }
    } else check(false, "AB read back both WAVs");
    std::vector<float> render(240, 1.0f);
    pipe.on_render_pull(render);
    pipe.on_render_pull(render);
    check(pipe.snapshot_metrics().out_fifo_frames == 0 && compute_peak(render) == 0, "AB local mode never feeds cable");
    check(!pipe.start_local_ab_capture(first, 0, err), "AB earlier take protected from overwrite");
    const auto second = root / L"对比二";
    check(pipe.start_local_ab_capture(second, 0, err), "AB start another recording");
    pipe.on_capture_samples(raw, 0);
    check(wait_blocks(52), "AB second take processed");
    pipe.set_user_muted(true);
    check(!pipe.is_ab_capture_active() && pipe.finish_local_ab_capture(err) &&
          read_pair(second) && a.samples.size() == 3*b.samples.size() && !b.samples.empty(),
          "AB mute stops both files on a shared boundary");
    check(!pipe.start_local_ab_capture(root / "muted", 0, err), "AB muted recording refused");
    pipe.stop();

    const auto quality = root / "quality";
    AudioPipeline hq;
    check(hq.initialize(cfg, std::make_unique<DelayedExtractor>(true), &dummy, err), "AB quality init");
    hq.start();
    check(hq.start_local_ab_capture(quality, 0, err), "AB quality starts");
    hq.on_capture_samples(raw, 0);
    for (int i = 0; i < 500 && hq.snapshot_metrics().worker_blocks < 25; ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    std::thread tail([&] {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        hq.on_capture_samples(preroll, 0);
        hq.on_capture_samples(preroll, 0);
    });
    check(hq.finish_local_ab_capture(err) && read_pair(quality) && a.samples == raw &&
          b.sample_rate == 48000 && b.samples.size() == a.samples.size() &&
          std::max_element(b.samples.begin(), b.samples.end())-b.samples.begin() == 24000,
          "AB quality: 48 kHz pair aligned through 40 ms lookahead, FIR and delayed model");
    tail.join();
    hq.stop();

    AbRecorder recorder;
    const auto third = root / "timed";
    check(recorder.start(third, 44100, 16000, 11, 7, err), "AB 44.1 kHz streaming recording");
    std::vector<float> dry(441, 0.125f), wet(160, 0.025f);
    for (int i = 0; i < 1100; ++i) {
        recorder.input(dry, 0, 7);
        recorder.output(wet, 7);
        if (i % 50 == 49) {
            for (int j = 0; j < 100 && recorder.elapsed_ms() < static_cast<uint64_t>(i+1)*10; ++j)
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }
    check(recorder.finish(err) && read_pair(third) && a.samples.size() == 44100*11 &&
          b.samples.size() == 16000*11 && a.samples.back() == dry.back() && b.samples.back() == wet.back(),
          "AB streams beyond 10 seconds with no sample drift");
    const auto live = root / "live";
    check(recorder.start(live, 48000, 16000, 0, 9, err, 240), "AB start during live call");
    std::vector<float> mic(480, 0.3f);
    std::fill_n(mic.begin(), 240, 0.7f);
    recorder.input(mic, 0, 9);
    std::fill_n(wet.begin(), 80, 0.9f);
    recorder.output(wet, 9);
    recorder.render_reset(9);
    recorder.input(mic, 0, 10);
    recorder.output(wet, 10);
    recorder.interrupt();
    check(recorder.finish(err) && read_pair(live) && a.samples.size() == 720 && b.samples.size() == 240 &&
          a.samples.front() == 0.3f && b.samples.front() == 0.025f,
          "AB excludes queued audio before start and continues through a render reset");
    for (const auto& dir : {first, second, third, live, quality}) {
        std::filesystem::remove(dir / AbRecorder::raw_file);
        std::filesystem::remove(dir / AbRecorder::processed_file);
        std::filesystem::remove(dir);
    }
    std::filesystem::remove(root);
}

void test_pipeline_safety_invariants() {
    // 1. Unenrolled pipeline MUST emit exact zeros (NEVER raw audio fallback!)
    {
        AudioPipeline pipe;
        PipelineConfig cfg{};
        cfg.capture_sample_rate = 16000;
        cfg.render_sample_rate = 16000;
        cfg.model_block_samples = 160;
        std::string err;
        auto mock = std::make_unique<FaultMockExtractor>();
        check(pipe.initialize(cfg, std::move(mock), nullptr, err), "pipeline init without profile succeeds in muted state");
        check(pipe.snapshot_metrics().status == IsolationStatus::MutedUnenrolled, "unenrolled status is MUTED_UNENROLLED");
        pipe.start();

        std::vector<float> loud(160, 0.5f);
        std::vector<float> out(160, 99.0f);
        for (int i = 0; i < 10; ++i) {
            pipe.on_capture_samples(loud, 0);
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
            pipe.on_render_pull(out);
            check(compute_peak(out) == 0.0f, "unenrolled pipeline outputs exact digital zero");
        }
        pipe.stop();
    }

    // 2. Active pipeline -> User Mute immediately bumps generation & zeros queued output
    {
        AudioPipeline pipe;
        PipelineConfig cfg{};
        cfg.capture_sample_rate = 16000;
        cfg.render_sample_rate = 16000;
        cfg.model_block_samples = 160;
        cfg.gate = SpeechGateConfig::from_preset(GatePreset::Off);
        EnrolledProfile dummy;
        dummy.model_id = "mock";
        dummy.tensors.push_back(NamedTensor{"x", {1}, {1.0f}});

        auto mock = std::make_unique<FaultMockExtractor>();
        auto* raw_mock = mock.get();
        std::string err;
        check(pipe.initialize(cfg, std::move(mock), &dummy, err), "pipeline init with profile succeeds");
        pipe.start();

        std::vector<float> tone(160, 0.4f);
        for (int i = 0; i < 6; ++i) pipe.on_capture_samples(tone, 0);
        std::this_thread::sleep_for(std::chrono::milliseconds(40));

        // Mute immediately while audio is queued in render ring
        const uint64_t gen_before = pipe.snapshot_metrics().generation;
        pipe.set_user_muted(true);
        const uint64_t gen_after = pipe.snapshot_metrics().generation;
        std::vector<float> out(160, 1.0f);
        pipe.on_render_pull(out);
        check(gen_after > gen_before && compute_peak(out) == 0.0f,
              "user mute bumps generation and immediately zeroes render output");

        // Unmute and inject model fault -> MUST mute immediately and never fall back to raw!
        pipe.set_user_muted(false);
        raw_mock->behavior = FaultMockExtractor::Behavior::ReturnError;
        for (int i = 0; i < 4; ++i) {
            pipe.on_capture_samples(tone, 0);
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(30));
        pipe.on_render_pull(out);
        check(pipe.snapshot_metrics().status == IsolationStatus::MutedModelFault && compute_peak(out) == 0.0f,
              "model error immediately transitions to MUTED_MODEL_FAULT with zero output");

        pipe.stop();
    }
}

void test_real_models_if_cached() {
    const std::filesystem::path cache = "models_cache";
    if (!std::filesystem::exists(cache / "agent10" / "step.onnx")) {
        std::cout << "[SKIP] models_cache not found in cwd; skipping live ONNX model smoke test.\n";
        return;
    }

    // Generate deterministic 3 s synthetic reference + 1 s test signal
    std::vector<float> ref(48000), test_sig(16000);
    for (size_t i = 0; i < ref.size(); ++i) {
        ref[i] = 0.2f * std::sin(2.0f * std::numbers::pi_v<float> * 220.0f * static_cast<float>(i) / 16000.0f);
    }
    for (size_t i = 0; i < test_sig.size(); ++i) {
        test_sig[i] = 0.2f * std::sin(2.0f * std::numbers::pi_v<float> * 220.0f * static_cast<float>(i) / 16000.0f);
    }

    std::string err;
    // Test Agent10 enrollment + streaming push + native probability output
    EnrolledProfile prof_a;
    check(models::ScicomExtractor::enroll_from_audio("agent10", cache, ref, prof_a, err),
          "Agent10 C++ enroll_from_audio");
    models::ScicomExtractor ext_a("agent10");
    check(ext_a.load_from_cache(cache, 1, err), "Agent10 C++ load_from_cache");
    std::vector<float> out_a;
    std::vector<double> ms_a;
    check(AudioPipeline::process_offline(ext_a, prof_a, test_sig, 160,
                                         SpeechGateConfig::from_preset(GatePreset::Off),
                                         false, out_a, ms_a, err),
          "Agent10 C++ offline streaming replay");
    check(out_a.size() == test_sig.size() && std::isfinite(out_a[8000]), "Agent10 C++ output length & finite");

    // Test VoxLock enrollment + streaming push
    if (std::filesystem::exists(cache / "voxlock" / "chunk_int8.onnx")) {
        EnrolledProfile prof_v;
        check(models::VoxLockExtractor::enroll_from_audio(cache, ref, prof_v, err),
              "VoxLock C++ enroll_from_audio");
        models::VoxLockExtractor ext_v;
        check(ext_v.load_from_cache(cache, 1, err), "VoxLock C++ load_from_cache");
        std::vector<float> out_v;
        std::vector<double> ms_v;
        check(AudioPipeline::process_offline(ext_v, prof_v, test_sig, 640,
                                             SpeechGateConfig::from_preset(GatePreset::Off),
                                             false, out_v, ms_v, err),
              "VoxLock C++ offline streaming replay");
        check(out_v.size() == test_sig.size() && std::isfinite(out_v[8000]), "VoxLock C++ output length & finite");
        models::VoxLockExtractor buffered;
        std::vector<float> shifted;
        check(buffered.load_from_cache(cache, 1, err, false, false, true) &&
              buffered.info().alignment_delay_samples == 640 &&
              AudioPipeline::process_offline(buffered, prof_v, test_sig, 640,
                  SpeechGateConfig::from_preset(GatePreset::Off), false, shifted, ms_v, err) &&
              shifted == out_v, "quality lookahead preserves all VoxLock samples including flush tail");
        buffered.reset();
        buffered.set_game_mode(true);
        buffered.allow_idle(true);
        std::vector<float> gap(640), delayed(640);
        StepResult last{};
        size_t total = 0;
        for (int i = 0; i < 16; ++i) {
            last = buffered.push(gap, delayed);
            total += last.produced;
        }
        check(last.ok && last.idle_frame && total == 16*640-384 && compute_peak(delayed) == 0.0f,
              "VoxLock game mode skips quiet frames and preserves the timeline");
        const auto onset = buffered.push(std::span(test_sig).first(640), delayed);
        check(onset.ok && !onset.idle_frame && onset.produced == 640, "VoxLock game mode wakes on the first voiced block");
        if (std::filesystem::exists(cache / "camp" / "campplus.onnx")) {
            // Reuse public fixtures only. Never open the user's enrollment in a test.
            WavData sample;
            if (read_wav_mono("runs_voice/ref_A.wav", sample, err) &&
                sample.sample_rate == 16000 && sample.samples.size() == 48000) {
                std::vector<float> recording;
                for (int i = 0; i < 7; ++i)
                    recording.insert(recording.end(), sample.samples.begin(), sample.samples.end());
                recording.resize(20*16000);
                EnrolledProfile long_profile;
                EnrollmentClipCheck quality;
                const bool enrolled = models::VoxLockExtractor::enroll_from_recording(
                    cache, recording, long_profile, quality, err);
                check(enrolled, "long enrollment from 20 second clip");
                if (enrolled) {
                    const auto n = models::SpeakerVerifier::reference_samples(long_profile);
                    check(n > 48000 && n <= 18*16000 && long_profile.tensors.size() == 5 &&
                          long_profile.tensors[3].data.size() == 192,
                          "long enrollment stores only a bounded pooled reference and duration");
                    check(models::SpeakerVerifier::reference_samples(prof_v) == 48000,
                          "legacy profile retains 3 second fallback");
                    models::SpeakerVerifier engine;
                    const bool ready = engine.load(cache, false, err, true);
                    auto score = [&](const EnrolledProfile* p) {
                        std::optional<float> value;
                        if (!ready || !engine.prepare(long_profile.tensors.front().data, p)) return value;
                        engine.observe(std::span(sample.samples).first(10240), value);
                        engine.observe(std::span(sample.samples).subspan(10240, 640), value);
                        return value;
                    };
                    const auto short_score = score(nullptr);
                    const auto extended_score = score(&long_profile);
                    check(short_score && extended_score && std::abs(*short_score - *extended_score) > 1e-5f,
                          "long enrollment actually affects the speaker comparison");
                    using V = models::SpeakerVerifier;
                    check(V::variant_mask(long_profile) == 0 && !V::remove_variant(long_profile, 0),
                          "legacy profile has no variant slots populated");
                    const auto base = long_profile.tensors.front().data;
                    auto quiet = sample.samples;
                    for (float& x : quiet) x *= 0.25f;
                    const bool added = V::set_variant(cache, long_profile, 0, quiet, err);
                    check(added && V::variant_mask(long_profile) == 1 && long_profile.tensors.size() == 6,
                          "variant accepts a quieter take of the enrolled speaker");
                    if (added) {
                        const auto quiet_reference = long_profile.tensors.back().data;
                        WavData other;
                        check(read_wav_mono("runs_voice/ref_B.wav", other, err) &&
                              !V::set_variant(cache, long_profile, 0, other.samples, err) &&
                              long_profile.tensors.back().data == quiet_reference,
                              "another speaker cannot replace the quiet variant in the fixture");
                        std::vector<float> silence(48000);
                        check(!V::set_variant(cache, long_profile, 0, silence, err) &&
                              !V::set_variant(cache, long_profile, 4, quiet, err) &&
                              long_profile.tensors.back().data == quiet_reference,
                              "silent or invalid variant leaves prior take intact");
                        check(V::set_variant(cache, long_profile, 0, sample.samples, err) &&
                              long_profile.tensors.size() == 6 && long_profile.tensors.front().data == base,
                              "re-recording a variant preserves the primary and slot count");
                        const auto extra = score(&long_profile);
                        check(extra && extended_score && *extra >= *extended_score && *extra <= *extended_score + 0.12001f,
                              "variant contribution stays bounded");
                        auto bad = long_profile.tensors.back();
                        long_profile.tensors.push_back(bad);
                        check(!engine.prepare(base, &long_profile), "duplicate variant invalidates profile");
                        long_profile.tensors.pop_back();
                        long_profile.tensors.back().data.front() = std::numeric_limits<float>::quiet_NaN();
                        check(!engine.prepare(base, &long_profile), "non-finite variant invalidates profile");
                        long_profile.tensors.back() = std::move(bad);
                        check(V::set_variant(cache, long_profile, 2, quiet, err) && V::variant_mask(long_profile) == 5 &&
                              V::remove_variant(long_profile, 0) && V::variant_mask(long_profile) == 4 &&
                              V::remove_variant(long_profile, 2) && long_profile.tensors.size() == 5 &&
                              score(&long_profile) == extended_score, "variant removal restores the previous primary score");
                    }
                    long_profile.tensors[3].data[0] = std::numeric_limits<float>::quiet_NaN();
                    check(!engine.prepare(long_profile.tensors.front().data, &long_profile),
                          "invalid long reference fails closed");
                }
            }
            models::SpeakerVerifier verifier;
            const bool loaded = verifier.load(cache, true, err) && verifier.prepare(prof_v.tensors.front().data);
            check(loaded, "asynchronous CAM++ loads existing VoxLock enrollment");
            if (loaded) {
                std::optional<float> score;
                bool ok = true;
                for (int i = 0; i < 50 && !score; ++i) {
                    ok &= verifier.observe(std::span<const float>(test_sig).first(640), score);
                    std::this_thread::sleep_for(std::chrono::milliseconds(5));
                }
                check(ok && score && std::isfinite(*score), "live worker delivers a finite similarity");
                verifier.observe(std::span<const float>(test_sig).first(6400), score);
                verifier.reset();
                std::this_thread::sleep_for(std::chrono::milliseconds(40));
                score.reset();
                verifier.observe(std::span<const float>(test_sig).first(640), score);
                check(!score, "no cross-generation speaker result after reset");
            }
        }
    }
}

// A full-band test signal must traverse the native graph, never the
// 16 kHz interpolator. Also check irregular push lengths and tail alignment.
void test_native48() {
    using Native = models::Native48Extractor;
    const std::filesystem::path cache = "models_cache";
    if (!std::filesystem::is_regular_file(cache/"vox48"/"chunk48_int8_1.onnx")) {
        std::cout << "[SKIP] native 48 kHz weights not installed.\n";
        return;
    }
    std::vector<float> ref(3*Native::rate);
    for (size_t i = 0; i < ref.size(); ++i) {
        const double t = static_cast<double>(i)/Native::rate;
        ref[i] = static_cast<float>(0.09 * std::sin(2 * std::numbers::pi * 175 * t) +
                                    0.02 * std::sin(2 * std::numbers::pi * 10900 * t));
    }
    std::string err;
    EnrollmentClipCheck qc;
    EnrolledProfile profile;
    auto model = std::make_unique<Native>();
    const bool ready = Native::enroll_from_recording(cache, ref, profile, qc, err) &&
                       model->load_from_cache(cache, false, false, err);
    check(ready, "native 48 kHz verified models load and enroll");
    if (!ready) { std::cerr << err << '\n'; return; }
    check(profile.sample_rate == 48000 && profile.tensors.size() == 6 &&
          model->info().sample_rate == 48000 && !model->info().voice_quality,
          "native profile has six tensors and bypasses generated high frequencies");
    profile.sample_rate = 16000;
    check(!model->prepare(profile), "native graph rejects a mismatched profile rate");
    profile.sample_rate = Native::rate;
    const auto dry = std::span<const float>(ref).first(11237);
    std::vector<float> a, b;
    std::vector<double> ms;
    const auto gate = SpeechGateConfig::from_preset(GatePreset::Off);
    const bool ok = AudioPipeline::process_offline(*model, profile, dry, 384, gate, false, a, ms, err)
                 && AudioPipeline::process_offline(*model, profile, dry, 513, gate, false, b, ms, err);
    check(ok && a.size() == dry.size() && b == a && compute_rms(a) > 1e-7 && std::isfinite(a.back()),
          "native 48 kHz irregular pushes preserve alignment and tail");
    if (ok) {
        double high = 0, total = 0;
        for (size_t i = 0; i < a.size(); ++i) {
            high += a[i] * std::sin(2 * std::numbers::pi * 10900 * static_cast<double>(i)/Native::rate);
            total += a[i]*a[i];
        }
        check(std::abs(high) > 0.005*std::sqrt(total * static_cast<double>(a.size())),
              "native 48 kHz retains the original 10.9 kHz component");
    }
    std::vector<float> clicks(384, 0.0f);
    for (size_t i = 96; i < 180; ++i)
        clicks[i] = 0.2f * std::sin(2 * std::numbers::pi_v<float> * 4500 * static_cast<float>(i)/Native::rate);
    KeyboardClickSuppressor suppressor(Native::rate);
    const double energy = compute_rms(clicks);
    suppressor.process_inplace(clicks);
    check(compute_rms(clicks) < 0.3 * energy, "native 48 kHz suppresses isolated short clicks");
    std::vector<float> silence(3072), wet;
    check(AudioPipeline::process_offline(*model, profile, silence, 384, gate, false, wet, ms, err) &&
          compute_peak(wet) < 1e-6, "native 48 kHz reset clears buffered audio");
    model->reset();
    model->set_game_mode(true);
    model->allow_idle(true);
    std::vector<float> packet(384), output(384);
    bool quiet_ok = true;
    unsigned idle = 0;
    size_t produced = 0;
    for (int i = 0; i < 80; ++i) {
        const auto step = model->push(packet, output);
        produced += step.produced;
        idle += step.idle_frame;
        quiet_ok &= step.ok && compute_peak(output) < 1e-6;
    }
    check(quiet_ok && idle > 20 && produced == 77*384, "game mode skips quiet inference without changing output timing");
    const auto wake = model->push(dry.first(384), output);
    check(wake.ok && !wake.idle_frame && wake.produced == 384, "game mode wakes on first active hop");
    model->reset();
    check(!model->push(packet, output).idle_frame, "game mode reset clears idle state");
}

// File-driven live cadence probe. Uses the tray's async verification path,
// no device, no WASAPI and no personal enrollment. Timing is informational.
int probe_voice_worker(CpuAffinityMode affinity, bool verify, bool quality, bool native, int repeats, bool pauses) {
    std::string error;
    WavData ref, input;
    EnrolledProfile profile;
    std::unique_ptr<TargetExtractor> ext;
    PipelineConfig cfg;
    cfg.capture_sample_rate = native ? 48000 : 16000;
    cfg.model_block_samples = native ? 384 : 640;
    cfg.worker_affinity = affinity;
    cfg.enable_highpass = cfg.enable_voice_clarity = true;
    cfg.gate = SpeechGateConfig::from_preset(native ? GatePreset::Daily : GatePreset::Strict);
    AudioPipeline pipe;
    if (!read_wav_mono("runs_voice/ref_A.wav", ref, error) ||
        !read_wav_mono("runs_voice/A_typing.wav", input, error) ||
        ref.sample_rate != 16000 || input.sample_rate != 16000) return 1;
    if (native) {
        // Upsampling here is for timing only, not a test of upper-band quality.
        for (auto* clip : {&ref, &input}) {
            StatefulResampler rs(16000, 48000);
            std::vector<float> expanded(clip->samples.size()*3);
            rs.process(clip->samples, expanded);
            clip->samples.swap(expanded);
        }
        auto graph = std::make_unique<models::Native48Extractor>();
        EnrollmentClipCheck qc;
        if (models::Native48Extractor::enroll_from_recording("models_cache", ref.samples, profile, qc, error) &&
            graph->load_from_cache("models_cache", verify, true, error)) ext = std::move(graph);
    } else {
        auto graph = std::make_unique<models::VoxLockExtractor>();
        if (models::VoxLockExtractor::enroll_from_audio("models_cache", ref.samples, profile, error) &&
            graph->load_from_cache("models_cache", 1, error, verify, true, quality)) ext = std::move(graph);
    }
    if (!ext || !pipe.initialize(cfg, std::move(ext), &profile, error)) {
        std::cerr << "Probe failed: " << error << '\n';
        return 1;
    }
    using namespace std::chrono;
    std::vector<float> pull(240);
#ifdef _WIN32
    // A normal Sleep(5) can wake on a 15.6 ms tick. WASAPI is event-driven.
    const bool changed_tick = timeBeginPeriod(1) == TIMERR_NOERROR;
#endif
    pipe.start();
    auto deadline = steady_clock::now();
    if (pauses) std::fill(input.samples.begin() + input.samples.size()/2, input.samples.end(), 0.0f);
#ifdef _WIN32
    auto cpu_seconds = []() {
        FILETIME creation{}, exit{}, kernel{}, user{};
        GetProcessTimes(GetCurrentProcess(), &creation, &exit, &kernel, &user);
        auto ticks = [](FILETIME f){ return (static_cast<uint64_t>(f.dwHighDateTime)<<32) + f.dwLowDateTime; };
        return static_cast<double>(ticks(kernel)+ticks(user)) / 1e7;
    };
    const double cpu_start = cpu_seconds();
#endif
    const size_t period = cfg.capture_sample_rate / 200;
    for (int pass = 0; pass < repeats; ++pass) {
        for (size_t i = 0; i+period <= input.samples.size(); i += period) {
            pipe.on_capture_samples(std::span<const float>(input.samples).subspan(i, period), 0);
            pipe.on_render_pull(pull);
            deadline += milliseconds(5);
            std::this_thread::sleep_until(deadline);
        }
    }
    pipe.stop();
#ifdef _WIN32
    if (changed_tick) timeEndPeriod(1);
#endif
    const auto m = pipe.snapshot_metrics();
#ifdef _WIN32
    const double seconds = static_cast<double>(input.samples.size()) * repeats / cfg.capture_sample_rate;
    std::cout << "CPU_cores=" << (cpu_seconds()-cpu_start)/seconds << " ";
#endif
    std::cout << "native48=" << native << " quality=" << quality << " async=" << verify
              << " affinity=" << static_cast<int>(affinity) << " idle=" << m.idle_blocks << " e_blocks=" << m.efficiency_blocks
              << " blocks=" << m.worker_blocks << " P50=" << m.block_p50_ms << " P99=" << m.block_p99_ms
              << " max=" << m.block_max_ms << " over_budget=" << m.worker_over_budget
              << " underrun=" << m.render_underruns << " resync=" << m.resync_count << '\n';
    return m.worker_faults || !m.worker_blocks ? 1 : 0;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc >= 2 && std::string(argv[1]) == "--probe-voice")
        return probe_voice_worker(argc >= 3 && std::string(argv[2]) == "game" ? CpuAffinityMode::Game :
            argc >= 3 && std::string(argv[2]) == "pcore" ? CpuAffinityMode::PerformanceCore : CpuAffinityMode::SystemDefault,
            argc < 4 || std::string(argv[3]) != "off", argc >= 4 && std::string(argv[3]) == "quality",
            argc >= 4 && std::string(argv[3]) == "vox48", argc >= 5 ? std::clamp(std::atoi(argv[4]), 1, 60) : 1,
            argc >= 6 && std::string(argv[5]) == "pauses");
    std::cout << "=== OnlyMe C++20 Engine & Safety Test Suite ===\n";
    test_ring_buffer();
    test_virtual_route();
    test_resampler();
    test_dft320();
    test_dpapi_profile_store();
    test_speech_gate();
    test_voice_continuity();
    test_speaker_verification();
    test_delayed_stream();
    test_wideband_voice();
    test_paired_recording();
    test_pipeline_safety_invariants();
    test_real_models_if_cached();
    test_native48();

    if (g_failures == 0) {
        std::cout << "\nALL TESTS PASSED.\n";
        return 0;
    }
    std::cerr << "\nFAILED TESTS: " << g_failures << "\n";
    return 1;
}
