#include "onlyme/pipeline.hpp"
#include "onlyme/cpu_schedule.hpp"
#include "onlyme/wav_io.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <numbers>

#if defined(_M_X64) || defined(__SSE2__)
#include <xmmintrin.h>
#include <pmmintrin.h>
#endif

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <psapi.h>
#endif

namespace onlyme {

namespace {

// Match each emitted sample to its input, including partial first blocks (VoxLock)
// and leading output padding (Scicom). The reference is only used for analysis.
class InputTimeline {
public:
    InputTimeline(const ModelInfo& mi, size_t chunk)
        : data_(mi.alignment_delay_samples + mi.window_samples + mi.hop_samples + chunk),
          delay_(mi.alignment_delay_samples) { reset(); }

    void reset() {
        count_ = delay_;
        std::fill_n(data_.begin(), delay_, 0.0f);
    }
    bool append(std::span<const float> x) {
        if (x.size() > data_.size() - count_) return false;
        std::copy(x.begin(), x.end(), data_.begin() + count_);
        count_ += x.size();
        return true;
    }
    std::span<const float> front() const { return {data_.data(), count_}; }
    void consume(size_t n) {
        count_ -= n;
        std::memmove(data_.data(), data_.data() + n, count_ * sizeof(float));
    }
private:
    std::vector<float> data_;
    size_t delay_, count_ = 0;
};

uint64_t filetime_to_u64(const FILETIME& ft) {
    return (static_cast<uint64_t>(ft.dwHighDateTime) << 32) | ft.dwLowDateTime;
}

double percentile_sorted(const std::vector<double>& sorted, double p) {
    if (sorted.empty()) return 0.0;
    const double idx = (p / 100.0) * static_cast<double>(sorted.size() - 1);
    const size_t lo = static_cast<size_t>(std::floor(idx));
    const size_t hi = std::min(sorted.size() - 1, lo + 1);
    const double frac = idx - static_cast<double>(lo);
    return sorted[lo] + frac * (sorted[hi] - sorted[lo]);
}

} // namespace

namespace {
using CpuIds = std::vector<unsigned long>;

CpuIds worker_cpus(CpuAffinityMode mode, bool single_thread_per_core) {
#ifdef _WIN32
    if (mode == CpuAffinityMode::SystemDefault) return {};
    ULONG needed = 0;
    GetSystemCpuSetInformation(nullptr, 0, &needed, GetCurrentProcess(), 0);
    if (needed == 0) return {};
    std::vector<uint8_t> buf(needed);
    if (!GetSystemCpuSetInformation(reinterpret_cast<PSYSTEM_CPU_SET_INFORMATION>(buf.data()),
                                    needed, &needed, GetCurrentProcess(), 0)) {
        return {};
    }
    uint8_t min_eff = 255, max_eff = 0;
    struct CpuEntry { ULONG id; uint8_t efficiency; unsigned core; };
    std::vector<CpuEntry> entries;
    size_t off = 0;
    while (off < needed) {
        auto* rec = reinterpret_cast<const SYSTEM_CPU_SET_INFORMATION*>(buf.data() + off);
        if (rec->Size == 0) break;
        if (rec->Type == CpuSetInformation) {
            min_eff = std::min(min_eff, rec->CpuSet.EfficiencyClass);
            max_eff = std::max(max_eff, rec->CpuSet.EfficiencyClass);
            const unsigned core = static_cast<unsigned>(rec->CpuSet.Group)*256u + rec->CpuSet.CoreIndex;
            entries.push_back({rec->CpuSet.Id, rec->CpuSet.EfficiencyClass, core});
        }
        off += rec->Size;
    }
    if (max_eff <= min_eff) return {};
    const bool game = mode == CpuAffinityMode::Game;
    if (game) mode = CpuAffinityMode::PerformanceCore;
    std::vector<ULONG> ids;
    std::vector<unsigned> selected;
    for (const auto& [id, eff, core] : entries) {
        if ((mode == CpuAffinityMode::PerformanceCore && eff > min_eff) ||
            (mode == CpuAffinityMode::EfficiencyCore && eff == min_eff)) {
            if ((game || single_thread_per_core) && mode == CpuAffinityMode::PerformanceCore) {
                if (std::find(selected.begin(), selected.end(), core) != selected.end()) continue;
                selected.push_back(core);
            }
            ids.push_back(id);
        }
    }
    // Avoid core 0 often used by the game main thread. For tight 8 ms native 48 kHz
    // inference, keep all remaining physical P-cores available so Windows can always
    // pick an idle P-core immediately; for 40 ms VoxLock keep the last two P-cores.
    if (game) {
        if (single_thread_per_core && ids.size() > 2) {
            ids.erase(ids.begin());
        } else if (ids.size() > 2) {
            ids.erase(ids.begin(), ids.end() - 2);
        }
    }
    return ids;
#else
    (void)mode;
    (void)single_thread_per_core;
    return {};
#endif
}

bool select_cpus(const CpuIds& ids) noexcept {
#ifdef _WIN32
    return SetThreadSelectedCpuSets(GetCurrentThread(), ids.empty() ? nullptr : ids.data(),
                                    static_cast<ULONG>(ids.size())) != FALSE;
#else
    (void)ids;
    return false;
#endif
}
} // namespace

void apply_worker_cpu_affinity(CpuAffinityMode mode, bool single_thread_per_core) {
    select_cpus(worker_cpus(mode, single_thread_per_core));
}

AudioPipeline::AudioPipeline()
    : timing_ring_(kTimingWindow, 0.0) {
#ifdef _WIN32
    wake_event_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
#endif
}

AudioPipeline::~AudioPipeline() {
    stop();
#ifdef _WIN32
    if (wake_event_) {
        CloseHandle(static_cast<HANDLE>(wake_event_));
        wake_event_ = nullptr;
    }
#endif
}

bool AudioPipeline::initialize(const PipelineConfig& cfg,
                               std::unique_ptr<TargetExtractor> extractor,
                               const EnrolledProfile* profile,
                               std::string& err) {
    stop();
    std::lock_guard<std::mutex> lock(control_mu_);
    cfg_ = cfg;
    extractor_ = std::move(extractor);
    if (!extractor_) {
        err = "TargetExtractor cannot be null.";
        return false;
    }

    model_info_ = extractor_->info();
    extractor_->set_game_mode(cfg_.worker_affinity == CpuAffinityMode::Game);
    idle_blocks_.store(0);
    efficiency_blocks_.store(0);
    worker_blocks_.store(0);
    worker_over_budget_.store(0);
    render_underruns_.store(0);
    resync_count_.store(0);
    if (model_info_.sample_rate == 0 || model_info_.hop_samples == 0) {
        err = "Invalid ModelInfo returned by extractor.";
        return false;
    }
    if (cfg_.model_block_samples < model_info_.hop_samples) {
        cfg_.model_block_samples = model_info_.hop_samples;
    }

    in_resampler_ = std::make_unique<StatefulResampler>(cfg_.capture_sample_rate, model_info_.sample_rate, 16, 8.0);
    const auto wet_rate = model_info_.voice_quality ? 48000u : model_info_.sample_rate;
    out_resampler_ = std::make_unique<StatefulResampler>(wet_rate, cfg_.render_sample_rate, 16, 8.0, wet_rate == 48000);
    hpf_ = GentleHighPass(cfg_.highpass_hz, model_info_.sample_rate);
    hpf_.set_enabled(cfg_.enable_highpass);
    requested_hpf_.store(cfg_.enable_highpass, std::memory_order_relaxed);
    clarity_eq_ = VoiceClarityEQ(model_info_.sample_rate, 3000.0f, 1.8f, 0.85f);
    clarity_eq_.set_enabled(cfg_.enable_voice_clarity);
    requested_clarity_.store(cfg_.enable_voice_clarity, std::memory_order_relaxed);
    keyboard_suppressor_ = KeyboardClickSuppressor(model_info_.sample_rate);
    keyboard_suppressor_.set_enabled(cfg_.enable_keyboard_suppressor);
    requested_keyboard_suppressor_.store(cfg_.enable_keyboard_suppressor, std::memory_order_relaxed);
    gate_ = EnrolledSpeechGate(model_info_.sample_rate, cfg_.gate);
    requested_gate_preset_.store(static_cast<uint8_t>(cfg_.gate.preset), std::memory_order_relaxed);
    limiter_ = PeakLimiter(0.89f, 0.98f);
    fader_ = TransitionFader(model_info_.sample_rate / 200);  // 5 ms fade
    fader_.set_silent();
    render_fade_samples_ = std::max<uint32_t>(16, cfg_.render_sample_rate * 3 / 1000);  // 3 ms anti-pop ramp
    render_fade_in_pos_ = render_fade_samples_;
    render_last_sample_ = 0.0f;
    render_underrun_recovery_.store(false, std::memory_order_relaxed);

    capture_ring_.reset();
    render_ring_.reset();
    std::fill(timing_ring_.begin(), timing_ring_.end(), 0.0);
    timing_write_.store(0, std::memory_order_relaxed);
    timing_count_.store(0, std::memory_order_relaxed);
    timing_max_ms_.store(0.0, std::memory_order_relaxed);

    model_faulted_.store(false, std::memory_order_relaxed);
    device_faulted_.store(false, std::memory_order_relaxed);
    fault_reason_.clear();

    if (profile != nullptr) {
        if (!extractor_->prepare(*profile)) {
            profile_ready_.store(false, std::memory_order_release);
            status_.store(static_cast<uint8_t>(IsolationStatus::MutedUnenrolled), std::memory_order_release);
            err = "Extractor failed to prepare provided enrollment profile.";
            return false;
        }
        active_profile_ = *profile;
        profile_ready_.store(true, std::memory_order_release);
        // Warm up with 200 ms of digital silence (discarded) so ORT memory pools settle before live audio.
        std::vector<float> warm_in(cfg_.model_block_samples, 0.0f);
        std::vector<float> warm_out(std::max<uint32_t>(model_info_.max_output_samples, cfg_.model_block_samples * 4), 0.0f);
        const uint32_t warm_steps = std::max<uint32_t>(2, (model_info_.sample_rate / 5) / cfg_.model_block_samples);
        for (uint32_t i = 0; i < warm_steps; ++i) {
            (void)extractor_->push(warm_in, warm_out);
        }
        extractor_->reset();
        if (!extractor_->prepare(*active_profile_)) {
            profile_ready_.store(false, std::memory_order_release);
            err = "Extractor failed to re-apply enrollment after warm-up reset.";
            return false;
        }
        status_.store(static_cast<uint8_t>(cfg_.allow_diagnostic_passthrough
                                               ? IsolationStatus::DiagnosticLocalOnly
                                               : IsolationStatus::ActiveIsolated),
                      std::memory_order_release);
    } else if (cfg_.allow_diagnostic_passthrough) {
        EnrolledProfile dummy;
        (void)extractor_->prepare(dummy);
        profile_ready_.store(true, std::memory_order_release);
        status_.store(static_cast<uint8_t>(IsolationStatus::DiagnosticLocalOnly), std::memory_order_release);
    } else {
        active_profile_.reset();
        profile_ready_.store(false, std::memory_order_release);
        status_.store(static_cast<uint8_t>(IsolationStatus::MutedUnenrolled), std::memory_order_release);
    }
    return true;
}

bool AudioPipeline::load_profile(const EnrolledProfile& profile, std::string& err) {
    std::lock_guard<std::mutex> lock(control_mu_);
    if (!extractor_) {
        err = "Pipeline not initialized.";
        return false;
    }
    // Pause output and invalidate stale packets before updating enrollment.
    profile_ready_.store(false, std::memory_order_release);
    reset_stream_and_bump_generation(IsolationStatus::WarmingUp);
    extractor_->reset();
    if (!extractor_->prepare(profile)) {
        fault_reason_ = "Failed to prepare enrolled profile";
        status_.store(static_cast<uint8_t>(IsolationStatus::MutedUnenrolled), std::memory_order_release);
        err = fault_reason_;
        return false;
    }
    active_profile_ = profile;
    model_faulted_.store(false, std::memory_order_release);
    fault_reason_.clear();
    profile_ready_.store(true, std::memory_order_release);
    flush_requested_.store(true, std::memory_order_release);
    if (!user_muted_.load(std::memory_order_acquire) && !device_faulted_.load(std::memory_order_acquire)) {
        status_.store(static_cast<uint8_t>(IsolationStatus::ActiveIsolated), std::memory_order_release);
    }
    return true;
}

void AudioPipeline::clear_profile() {
    std::lock_guard<std::mutex> lock(control_mu_);
    profile_ready_.store(false, std::memory_order_release);
    active_profile_.reset();
    if (extractor_) extractor_->reset();
    reset_stream_and_bump_generation(IsolationStatus::MutedUnenrolled);
}

void AudioPipeline::start() {
    if (running_.exchange(true, std::memory_order_acq_rel)) return;
    generation_.fetch_add(1, std::memory_order_acq_rel);
    fader_.set_silent();
    fader_.trigger_fade_in();
    worker_thread_ = std::thread(&AudioPipeline::worker_loop, this);
}

void AudioPipeline::stop() {
    if (!running_.exchange(false, std::memory_order_acq_rel)) return;
    recorder_.interrupt();
#ifdef _WIN32
    if (wake_event_) SetEvent(static_cast<HANDLE>(wake_event_));
#endif
    if (worker_thread_.joinable()) {
        worker_thread_.join();
    }
    std::string ignored;
    recorder_.finish(ignored, false);
    status_.store(static_cast<uint8_t>(IsolationStatus::Stopped), std::memory_order_release);
}

void AudioPipeline::set_user_muted(bool muted) noexcept {
    const bool prev = user_muted_.exchange(muted, std::memory_order_acq_rel);
    if (muted && !prev) {
        reset_stream_and_bump_generation(IsolationStatus::MutedByUser);
    } else if (!muted && prev) {
        // A rapid unmute must not cancel the pending model/history reset.
        generation_.fetch_add(1, std::memory_order_acq_rel);
        if (profile_ready_.load(std::memory_order_acquire) &&
            !device_faulted_.load(std::memory_order_acquire) &&
            !model_faulted_.load(std::memory_order_acquire)) {
            status_.store(static_cast<uint8_t>(cfg_.allow_diagnostic_passthrough
                                                   ? IsolationStatus::DiagnosticLocalOnly
                                                   : IsolationStatus::ActiveIsolated),
                          std::memory_order_release);
        }
    }
}

void AudioPipeline::set_gate_preset(GatePreset preset) noexcept {
    requested_gate_preset_.store(static_cast<uint8_t>(preset), std::memory_order_release);
}

void AudioPipeline::set_highpass_enabled(bool enabled) noexcept {
    requested_hpf_.store(enabled, std::memory_order_release);
}

void AudioPipeline::set_voice_clarity_enabled(bool enabled) noexcept {
    requested_clarity_.store(enabled, std::memory_order_release);
}

void AudioPipeline::set_keyboard_suppressor_enabled(bool enabled) noexcept {
    requested_keyboard_suppressor_.store(enabled, std::memory_order_release);
}

void AudioPipeline::notify_device_fault(const std::string& reason) {
    {
        std::lock_guard<std::mutex> lock(control_mu_);
        fault_reason_ = reason;
    }
    device_faulted_.store(true, std::memory_order_release);
    reset_stream_and_bump_generation(IsolationStatus::MutedDeviceFault);
}

void AudioPipeline::clear_device_fault() {
    device_faulted_.store(false, std::memory_order_release);
    flush_requested_.store(true, std::memory_order_release);
    generation_.fetch_add(1, std::memory_order_acq_rel);
    if (!user_muted_.load(std::memory_order_acquire) &&
        profile_ready_.load(std::memory_order_acquire) &&
        !model_faulted_.load(std::memory_order_acquire)) {
        status_.store(static_cast<uint8_t>(cfg_.allow_diagnostic_passthrough
                                               ? IsolationStatus::DiagnosticLocalOnly
                                               : IsolationStatus::ActiveIsolated),
                      std::memory_order_release);
    }
}

void AudioPipeline::reset_stream_and_bump_generation(IsolationStatus new_status) noexcept {
    recorder_.interrupt();
    generation_.fetch_add(1, std::memory_order_acq_rel);
    flush_requested_.store(true, std::memory_order_release);
    status_.store(static_cast<uint8_t>(new_status), std::memory_order_release);
}

void AudioPipeline::on_capture_samples(std::span<const float> mono_capture, uint32_t wasapi_flags) noexcept {
    capture_packets_.fetch_add(1, std::memory_order_relaxed);
    if (wasapi_flags & 1u) capture_discontinuities_.fetch_add(1, std::memory_order_relaxed);
    if (wasapi_flags & 4u) capture_timestamp_errors_.fetch_add(1, std::memory_order_relaxed);

    if (user_muted_.load(std::memory_order_acquire) ||
        !profile_ready_.load(std::memory_order_acquire) ||
        device_faulted_.load(std::memory_order_acquire) ||
        model_faulted_.load(std::memory_order_acquire)) {
        return;
    }

    // If capture ring is full, record overrun rather than blocking the audio thread.
    const size_t pushed = capture_ring_.push(mono_capture);
    if (pushed < mono_capture.size()) {
        capture_overruns_.fetch_add(1, std::memory_order_relaxed);
    }
#ifdef _WIN32
    if (pushed > 0 && wake_event_) {
        SetEvent(static_cast<HANDLE>(wake_event_));
    }
#endif
}

void AudioPipeline::on_render_pull(std::span<float> out_mono_render) noexcept {
    render_packets_.fetch_add(1, std::memory_order_relaxed);
    if (out_mono_render.empty()) return;

    // Safety gate: NEVER emit audio when muted, unenrolled, or faulted.
    const uint64_t cur_gen = generation_.load(std::memory_order_acquire);
    const uint64_t seen_gen = render_seen_generation_.load(std::memory_order_relaxed);
    if (cur_gen != seen_gen) {
        // Generation bumped (mute/fault/profile switch): immediately discard stale queued samples!
        render_ring_.clear_consumer();
        render_seen_generation_.store(cur_gen, std::memory_order_relaxed);
        std::fill(out_mono_render.begin(), out_mono_render.end(), 0.0f);
        render_last_sample_ = 0.0f;
        render_fade_in_pos_ = render_fade_samples_;
        return;
    }

    const bool safe_to_emit = !user_muted_.load(std::memory_order_acquire) &&
                              profile_ready_.load(std::memory_order_acquire) &&
                              !device_faulted_.load(std::memory_order_acquire) &&
                              !model_faulted_.load(std::memory_order_acquire);
    if (!safe_to_emit) {
        render_ring_.clear_consumer();
        std::fill(out_mono_render.begin(), out_mono_render.end(), 0.0f);
        render_last_sample_ = 0.0f;
        render_fade_in_pos_ = render_fade_samples_;
        return;
    }

    const size_t got = render_ring_.pop(out_mono_render);
    // Smooth raised-cosine fade-in when resuming after an underrun.
    if (got > 0 && render_fade_in_pos_ < render_fade_samples_) {
        const uint32_t total = render_fade_samples_;
        const size_t n_fade = std::min<size_t>(got, total - render_fade_in_pos_);
        for (size_t i = 0; i < n_fade; ++i) {
            const float t = static_cast<float>(render_fade_in_pos_ + i + 1) / static_cast<float>(total);
            const float g = 0.5f - 0.5f * std::cos(std::numbers::pi_v<float> * t);
            out_mono_render[i] *= g;
        }
        render_fade_in_pos_ += static_cast<uint32_t>(n_fade);
    }

    if (got < out_mono_render.size()) {
        const size_t missing = out_mono_render.size() - got;
        const float start_val = (got > 0) ? out_mono_render[got - 1] : render_last_sample_;
        if (std::abs(start_val) > 1e-6f) {
            // Smooth raised-cosine decay from last valid sample to 0 to eliminate clicks/pops.
            const size_t decay = std::min<size_t>(missing, render_fade_samples_);
            for (size_t i = 0; i < decay; ++i) {
                const float t = static_cast<float>(i + 1) / static_cast<float>(decay);
                const float g = 0.5f + 0.5f * std::cos(std::numbers::pi_v<float> * t);
                out_mono_render[got + i] = start_val * g;
            }
            if (decay < missing) {
                std::fill(out_mono_render.begin() + got + decay, out_mono_render.end(), 0.0f);
            }
        } else {
            std::fill(out_mono_render.begin() + got, out_mono_render.end(), 0.0f);
        }
        if (got > 0 || std::abs(start_val) > 1e-6f || worker_blocks_.load(std::memory_order_relaxed) > 5) {
            render_underruns_.fetch_add(1, std::memory_order_relaxed);
            render_fade_in_pos_ = 0;
            render_underrun_recovery_.store(true, std::memory_order_release);
        }
    }
    render_last_sample_ = out_mono_render.back();
}

bool AudioPipeline::start_local_ab_capture(const std::filesystem::path& dir, uint32_t seconds, std::string& err) {
    const auto gen = generation_.load();
    if (!running_.load() || user_muted_.load() || !profile_ready_.load() ||
        status_.load() != static_cast<uint8_t>(IsolationStatus::ActiveIsolated)) {
        err = "请先注册本人声纹，确认麦克风正常并取消静音后再录音。";
        return false;
    }
    const auto wet_rate = model_info_.voice_quality ? 48000u : model_info_.sample_rate;
    if (!recorder_.start(dir, cfg_.capture_sample_rate, wet_rate, seconds, gen,
                         err, capture_ring_.available_read())) return false;
    if (generation_.load() != gen) {
        recorder_.finish(err, false);
        err = "麦克风状态发生变化，请重新开始录音。";
        return false;
    }
    return true;
}

void AudioPipeline::record_block_time_ms(double ms) noexcept {
    const size_t idx = timing_write_.fetch_add(1, std::memory_order_relaxed) % kTimingWindow;
    timing_ring_[idx] = ms;
    const size_t c = timing_count_.load(std::memory_order_relaxed);
    if (c < kTimingWindow) {
        timing_count_.store(c + 1, std::memory_order_relaxed);
    }
    double cur_max = timing_max_ms_.load(std::memory_order_relaxed);
    while (ms > cur_max && !timing_max_ms_.compare_exchange_weak(cur_max, ms, std::memory_order_relaxed)) {}
}

void AudioPipeline::worker_loop() {
#if defined(_M_X64) || defined(__SSE2__)
    // Eliminate x86 subnormal float stalls in IIR filters and recurrent neural layers.
    _MM_SET_FLUSH_ZERO_MODE(_MM_FLUSH_ZERO_ON);
    _MM_SET_DENORMALS_ZERO_MODE(_MM_DENORMALS_ZERO_ON);
#endif
    const auto primary = worker_cpus(cfg_.worker_affinity, model_info_.native_voice);
    select_cpus(primary);
    // Pre-allocate all working buffers ONCE before streaming starts.
    const uint32_t sr_in = cfg_.capture_sample_rate;
    const uint32_t sr_mod = model_info_.sample_rate;
    const uint32_t sr_out = cfg_.render_sample_rate;
    const bool native48 = model_info_.native_voice && sr_mod == 48000 && !cfg_.allow_diagnostic_passthrough;
    const bool game = cfg_.worker_affinity == CpuAffinityMode::Game;
    const bool hybrid = game && !primary.empty() && !cfg_.local_recording_only && !cfg_.allow_diagnostic_passthrough;
    // Keep recurrent inference sequential. On long hops the E-cores can
    // process a block while buffered speech plays. Use P-cores to catch up.
    const auto economy = hybrid && !native48 ? worker_cpus(CpuAffinityMode::EfficiencyCore, false) : CpuIds{};
    const auto rescue = hybrid && native48 ? worker_cpus(CpuAffinityMode::PerformanceCore, true) : CpuIds{};
    bool alternate = false;
#ifdef _WIN32
    // Leave the WASAPI threads at their higher MMCSS Pro Audio priority. Raise
    // the live inference worker above normal game threads to avoid preemption pops.
    if (!cfg_.local_recording_only) SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
#endif
    const uint32_t block_mod = cfg_.model_block_samples;
    InputTimeline timeline(model_info_, block_mod);
    bool prime_render = true;

    // Input pull chunk at capture rate (~5 ms worth of samples)
    const size_t pull_cap_frames = std::max<size_t>(256, sr_in / 200);
    std::vector<float> cap_scratch(pull_cap_frames * 2, 0.0f);
    std::vector<float> resamp_in_scratch(in_resampler_->max_output_frames(cap_scratch.size()) + 64, 0.0f);

    // Fixed-capacity FIFO at the model's native rate.
    std::vector<float> mod_in_fifo(block_mod * 16, 0.0f);
    size_t mod_in_len = 0;

    std::vector<float> mod_out_scratch(std::max<uint32_t>(model_info_.max_output_samples, block_mod * 4), 0.0f);
    const size_t factor = model_info_.voice_quality ? WidebandVoice::factor : 1;
    WidebandVoice wideband;
    std::vector<float> wide_scratch(model_info_.voice_quality ? mod_out_scratch.size()*factor : 0);
    std::vector<float> resamp_out_scratch(out_resampler_->max_output_frames(mod_out_scratch.size()*factor) + 128, 0.0f);

    // Bounded backlog thresholds (in samples) to prevent latency creep
    const double block_budget_ms = static_cast<double>(block_mod) * 1000.0 / static_cast<double>(sr_mod);
    const bool share_long_hops = !economy.empty() && sr_mod == 16000 && block_mod == 640 &&
                                 model_info_.hop_samples == 128;
    uint32_t economy_cooldown = 0;
    uint32_t economy_failures = 0;
    // A standalone recording does not need to chase a render clock. Tolerate
    // longer worker stalls without dropping speech from the middle of a take.
    const size_t max_capture_backlog = cfg_.local_recording_only
        ? capture_ring_.capacity() - std::min(capture_ring_.capacity() / 2, pull_cap_frames * 3)
        : static_cast<size_t>(sr_in * std::max(native48 ? 128.0 : share_long_hops ? 72.0 : 40.0, block_budget_ms + 15.0) / 1000);
    // Prioritize zero underruns on native 48 kHz under live game spikes.
    const size_t cushion_ms = native48 ? (game ? 72 : 56) : share_long_hops ? 44 :
                              block_budget_ms >= 40 ? 20 : block_budget_ms >= 20 ? 10 : 4;
    const size_t target_render_fill = sr_out * cushion_ms / 1000;
    const size_t max_render_backlog = static_cast<size_t>(sr_out * std::max(native48 ? 160.0 : share_long_hops ? 88.0 : 45.0, block_budget_ms + 20.0) / 1000);
    std::vector<float> startup_zeros(target_render_fill + out_resampler_->max_output_frames(block_mod * factor));

    double drift_integral = 0.0;
    uint64_t worker_gen = generation_.load(std::memory_order_acquire);

    while (running_.load(std::memory_order_acquire)) {
        // Apply live user config changes without locks.
        const auto req_preset = static_cast<GatePreset>(requested_gate_preset_.load(std::memory_order_acquire));
        if (req_preset != gate_.config().preset) {
            gate_.configure(SpeechGateConfig::from_preset(req_preset));
        }
        hpf_.set_enabled(requested_hpf_.load(std::memory_order_acquire));
        clarity_eq_.set_enabled(requested_clarity_.load(std::memory_order_acquire));
        keyboard_suppressor_.set_enabled(requested_keyboard_suppressor_.load(std::memory_order_acquire));

        // Handle flush / mute / profile-change requests cleanly.
        if (flush_requested_.exchange(false, std::memory_order_acq_rel)) {
            capture_ring_.clear_consumer();
            mod_in_len = 0;
            in_resampler_->reset();
            out_resampler_->reset();
            hpf_.reset();
            clarity_eq_.reset();
            wideband.reset();
            keyboard_suppressor_.reset();
            gate_.reset();
            timeline.reset();
            prime_render = true;
            render_underrun_recovery_.store(false, std::memory_order_relaxed);
            {
                std::lock_guard<std::mutex> lock(control_mu_);
                if (extractor_) extractor_->reset();
            }
            fader_.set_silent();
            fader_.trigger_fade_in();
            drift_integral = 0.0;
            worker_gen = generation_.load(std::memory_order_acquire);
        }

        const bool active = !user_muted_.load(std::memory_order_acquire) &&
                            profile_ready_.load(std::memory_order_acquire) &&
                            !device_faulted_.load(std::memory_order_acquire) &&
                            !model_faulted_.load(std::memory_order_acquire);

        if (!active) {
            capture_ring_.clear_consumer();
            mod_in_len = 0;
            fader_.set_silent();
            fader_.trigger_fade_in();
            worker_gen = generation_.load(std::memory_order_acquire);
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            continue;
        }
        worker_gen = generation_.load(std::memory_order_acquire);

        // Prevent capture backlog runaway (e.g., after OS stall).
        const size_t cap_avail = capture_ring_.available_read();
        if (cap_avail > max_capture_backlog) {
            capture_ring_.drop(cap_avail - (sr_in * 10) / 1000);
            resync_count_.fetch_add(1, std::memory_order_relaxed);
            // Discard only input that neither file has seen. Keep the already
            // recorded partial model block and resampler phase in sync.
            if (!recorder_.active()) {
                mod_in_len = 0;
                in_resampler_->reset();
            }
            fader_.set_silent();
            fader_.trigger_fade_in();
        }

        const size_t pulled = capture_ring_.pop(std::span<float>(cap_scratch.data(), pull_cap_frames));
        if (pulled == 0) {
#ifdef _WIN32
            if (wake_event_) {
                WaitForSingleObject(static_cast<HANDLE>(wake_event_), 5);
            } else {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
#else
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
#endif
            continue;
        }

        // Native mono samples before the resampler, high-pass, model and gate.
        // Skip model output for buffered input, padding and FIR history.
        if (recorder_.active()) {
            const size_t delay = (in_resampler_->capture_delay_samples() * sr_mod + sr_in / 2) / sr_in;
            const size_t pending = (timeline.front().size() + mod_in_len + delay) * factor +
                                   (model_info_.voice_quality ? WidebandVoice::delay : 0);
            recorder_.input(std::span<const float>(cap_scratch.data(), pulled), pending, worker_gen);
        }
        // At native 48 kHz this is an exact copy for a 48 kHz mic.
        const size_t n_16k = in_resampler_->process(
            std::span<const float>(cap_scratch.data(), pulled),
            std::span<float>(resamp_in_scratch.data(), resamp_in_scratch.size()));

        if (mod_in_len + n_16k > mod_in_fifo.size()) {
            recorder_.interrupt();
            // Hard FIFO overflow -> mute & resync, never emit raw audio.
            mod_in_len = 0;
            resync_count_.fetch_add(1, std::memory_order_relaxed);
            fader_.set_silent();
            fader_.trigger_fade_in();
        }
        if (n_16k > 0) {
            std::memcpy(mod_in_fifo.data() + mod_in_len, resamp_in_scratch.data(), n_16k * sizeof(float));
            mod_in_len += n_16k;
        }

        // Process every complete model block.
        while (mod_in_len >= block_mod) {
            const auto t0 = std::chrono::steady_clock::now();
            if (share_long_hops || !rescue.empty()) {
                const size_t queued_ms = render_ring_.available_read() * 1000 / sr_out;
                const size_t lag_ms = capture_ring_.available_read() * 1000 / sr_in;
                // E-core work needs the full hop budget plus scheduling slack.
                // Native 8 ms frames cannot fit on E; widen the choice of
                // performance cores only while the two preferred ones lag.
                const bool change = share_long_hops
                    ? (!prime_render && !economy_cooldown && queued_ms >= 42 && lag_ms < 8)
                    : (!prime_render && (alternate ? lag_ms > 4 : lag_ms > 8));
                if (change != alternate && select_cpus(change ? (share_long_hops ? economy : rescue) : primary))
                    alternate = change;
                if (alternate && share_long_hops) efficiency_blocks_.fetch_add(1, std::memory_order_relaxed);
            }

            std::span<float> in_block(mod_in_fifo.data(), block_mod);
            if (!sanitize_finite_inplace(in_block)) {
                worker_faults_.fetch_add(1, std::memory_order_relaxed);
            }

            StepResult step{};
            {
                std::lock_guard<std::mutex> lock(control_mu_);
                if (!extractor_ || !profile_ready_.load(std::memory_order_acquire)) {
                    step.ok = false;
                } else {
                    extractor_->allow_idle(!cfg_.local_recording_only && !cfg_.allow_diagnostic_passthrough &&
                                           !gate_.is_open() && gate_.current_gain() == 0 &&
                                           gate_.config().preset != GatePreset::Off);
                    step = extractor_->push(in_block, mod_out_scratch);
                    if (step.idle_frame) idle_blocks_.fetch_add(1, std::memory_order_relaxed);
                }
            }

            if (!step.ok || !timeline.append(in_block) || step.produced > timeline.front().size() ||
                step.produced > mod_out_scratch.size()) {
                worker_faults_.fetch_add(1, std::memory_order_relaxed);
                model_faulted_.store(true, std::memory_order_release);
                {
                    std::lock_guard<std::mutex> lock(control_mu_);
                    fault_reason_ = "TargetExtractor::push returned error; muted for safety";
                }
                reset_stream_and_bump_generation(IsolationStatus::MutedModelFault);
                mod_in_len = 0;
                break;
            }

            std::span<const float> processed;
            if (step.produced > 0) {
                std::span<float> out_16k(mod_out_scratch.data(), step.produced);
                const auto aligned_in = timeline.front().first(step.produced);
                if (!sanitize_finite_inplace(out_16k)) {
                    worker_faults_.fetch_add(1, std::memory_order_relaxed);
                    model_faulted_.store(true, std::memory_order_release);
                    {
                        std::lock_guard<std::mutex> lock(control_mu_);
                        fault_reason_ = "Non-finite extractor output; muted for safety";
                    }
                    reset_stream_and_bump_generation(IsolationStatus::MutedModelFault);
                    mod_in_len = 0;
                    break;
                } else {
                    if (step.enrolled_speech_probability.has_value()) {
                        last_enrolled_prob_.store(*step.enrolled_speech_probability, std::memory_order_relaxed);
                    } else {
                        last_enrolled_prob_.store(-1.0f, std::memory_order_relaxed);
                    }

                    keyboard_suppressor_.process_inplace(out_16k, aligned_in);
                    const bool want_state_reset = gate_.process_block(aligned_in, out_16k,
                        step.enrolled_speech_probability, step.speaker_similarity, step.verifier_enabled);
                    last_gate_gain_.store(gate_.current_gain(), std::memory_order_relaxed);

                    if (want_state_reset) {
                        std::lock_guard<std::mutex> lock(control_mu_);
                        if (extractor_) {
                            (void)extractor_->reset_short_term_state_keep_enrollment();
                        }
                    }

                    hpf_.process_inplace(out_16k);
                    clarity_eq_.process_inplace(out_16k);
                    limiter_.process_inplace(out_16k);
                    fader_.apply_inplace(out_16k);
                }

                processed = out_16k;
                if (model_info_.voice_quality) {
                    const size_t made = wideband.process(out_16k, wide_scratch, clarity_eq_.enabled());
                    processed = std::span<const float>(wide_scratch).first(made);
                }
                recorder_.output(processed, worker_gen);
                timeline.consume(step.produced);
            }

            if (!processed.empty() && !cfg_.local_recording_only) {
                // Bounded clock-drift compensation based on render ring fill level.
                const size_t fill = render_ring_.available_read();
                if (fill > max_render_backlog) {
                    // Hard overflow: bump generation to drop stale queued audio and resync cleanly.
                    resync_count_.fetch_add(1, std::memory_order_relaxed);
                    const auto old_generation = generation_.fetch_add(1, std::memory_order_acq_rel);
                    recorder_.render_reset(old_generation);
                    worker_gen = old_generation + 1;
                    drift_integral = 0.0;
                    out_resampler_->set_drift_scale(1.0);
                    fader_.set_silent();
                    fader_.trigger_fade_in();
                } else {
                    const double err_frames = static_cast<double>(fill) - static_cast<double>(target_render_fill);
                    const double err_ms = err_frames * 1000.0 / static_cast<double>(sr_out);
                    // Small deadband (+-3 ms) avoids unnecessary pitch micro-modulation.
                    double ppm_adj = 0.0;
                    if (std::abs(err_ms) > 3.0) {
                        drift_integral = std::clamp(drift_integral + err_ms * 0.002, -500.0, 500.0);
                        // If fill is too high (err_ms > 0), output slightly FEWER samples (scale < 1.0).
                        ppm_adj = std::clamp(-(err_ms * 15.0 + drift_integral), -2000.0, 2000.0);
                    }
                    out_resampler_->set_drift_scale(1.0 + ppm_adj * 1e-6);
                    drift_ppm_.store(out_resampler_->drift_ppm(), std::memory_order_relaxed);
                }

                // Convert to the cable clock, with continuous drift correction.
                const size_t n_out = out_resampler_->process(
                    processed,
                    std::span<float>(resamp_out_scratch.data(), resamp_out_scratch.size()));

                // Only push if generation hasn't changed while computing.
                if (n_out > 0 && worker_gen == generation_.load(std::memory_order_acquire)) {
                    // Compensate for the extractor's shorter first output.
                    if (prime_render && (native48 || block_budget_ms >= 20) && !cfg_.allow_diagnostic_passthrough) {
                        const size_t missing = block_mod - std::min(block_mod, step.produced);
                        const size_t pad = target_render_fill + missing * sr_out / sr_mod;
                        render_ring_.push(std::span<const float>(startup_zeros).first(pad));
                        prime_render = false;
                        render_underrun_recovery_.store(false, std::memory_order_relaxed);
                    } else if (render_underrun_recovery_.load(std::memory_order_acquire)) {
                        // Restore full anti-jitter cushion during the first silent pause after an underrun
                        // instead of waiting 20-30 s for 2000 ppm drift correction to crawl back up.
                        const bool block_silent = step.idle_frame ||
                            (!gate_.is_open() && gate_.current_gain() == 0.0f) ||
                            compute_peak(processed) < 1e-5f;
                        if (block_silent) {
                            const size_t cur_fill = render_ring_.available_read();
                            if (cur_fill < target_render_fill) {
                                const size_t need = std::min(startup_zeros.size(), target_render_fill - cur_fill);
                                render_ring_.push(std::span<const float>(startup_zeros).first(need));
                            }
                            drift_integral = 0.0;
                            out_resampler_->set_drift_scale(1.0);
                            render_underrun_recovery_.store(false, std::memory_order_release);
                        }
                    }
                    (void)render_ring_.push(std::span<const float>(resamp_out_scratch.data(), n_out));
                }
            }

            // Shift consumed model input block
            const size_t rem = mod_in_len - block_mod;
            if (rem > 0) {
                std::memmove(mod_in_fifo.data(), mod_in_fifo.data() + block_mod, rem * sizeof(float));
            }
            mod_in_len = rem;

            const double elapsed_ms =
                std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
            // A saturated E-core cluster should not cause a repeated underrun.
            // Back off before hitting the 40 ms block budget, and avoid P<->E ping-pong when fast.
            if (share_long_hops) {
                if (economy_cooldown) --economy_cooldown;
                if (alternate && !step.idle_frame) {
                    if (elapsed_ms >= 38.0) {
                        ++economy_failures;
                        economy_cooldown = (economy_failures >= 2) ? 750u : 125u;
                    } else if (elapsed_ms >= 32.0) {
                        economy_cooldown = 25u;
                    } else {
                        economy_failures = 0;
                        economy_cooldown = 0;
                    }
                }
            }
            worker_blocks_.fetch_add(1, std::memory_order_relaxed);
            if (elapsed_ms > block_budget_ms) {
                worker_over_budget_.fetch_add(1, std::memory_order_relaxed);
            }
            record_block_time_ms(elapsed_ms);
        }
    }
}

RuntimeMetricsSnapshot AudioPipeline::snapshot_metrics() const {
    RuntimeMetricsSnapshot s;
    s.status = static_cast<IsolationStatus>(status_.load(std::memory_order_acquire));
    s.generation = generation_.load(std::memory_order_acquire);
    s.capture_packets = capture_packets_.load(std::memory_order_relaxed);
    s.render_packets = render_packets_.load(std::memory_order_relaxed);
    s.capture_discontinuities = capture_discontinuities_.load(std::memory_order_relaxed);
    s.capture_timestamp_errors = capture_timestamp_errors_.load(std::memory_order_relaxed);
    s.capture_overruns = capture_overruns_.load(std::memory_order_relaxed);
    s.render_underruns = render_underruns_.load(std::memory_order_relaxed);
    s.worker_blocks = worker_blocks_.load(std::memory_order_relaxed);
    s.idle_blocks = idle_blocks_.load(std::memory_order_relaxed);
    s.efficiency_blocks = efficiency_blocks_.load(std::memory_order_relaxed);
    s.worker_over_budget = worker_over_budget_.load(std::memory_order_relaxed);
    s.worker_faults = worker_faults_.load(std::memory_order_relaxed);
    s.resync_count = resync_count_.load(std::memory_order_relaxed);
    s.drift_ppm = drift_ppm_.load(std::memory_order_relaxed);
    s.in_fifo_frames = capture_ring_.available_read();
    s.out_fifo_frames = render_ring_.available_read();
    s.last_enrolled_prob = last_enrolled_prob_.load(std::memory_order_relaxed);
    s.last_gate_gain = last_gate_gain_.load(std::memory_order_relaxed);
    s.block_max_ms = timing_max_ms_.load(std::memory_order_relaxed);

    const size_t n = std::min(timing_count_.load(std::memory_order_relaxed), kTimingWindow);
    if (n > 0) {
        std::vector<double> tmp(timing_ring_.begin(), timing_ring_.begin() + n);
        std::sort(tmp.begin(), tmp.end());
        s.block_p50_ms = percentile_sorted(tmp, 50.0);
        s.block_p95_ms = percentile_sorted(tmp, 95.0);
        s.block_p99_ms = percentile_sorted(tmp, 99.0);
    }

#ifdef _WIN32
    FILETIME create_ft{}, exit_ft{}, kernel_ft{}, user_ft{}, wall_ft{};
    if (GetProcessTimes(GetCurrentProcess(), &create_ft, &exit_ft, &kernel_ft, &user_ft)) {
        GetSystemTimeAsFileTime(&wall_ft);
        const uint64_t cpu_now = filetime_to_u64(kernel_ft) + filetime_to_u64(user_ft);
        const uint64_t wall_now = filetime_to_u64(wall_ft);
        if (last_wall_100ns_ > 0 && wall_now > last_wall_100ns_) {
            const double d_cpu = static_cast<double>(cpu_now - last_cpu_100ns_);
            const double d_wall = static_cast<double>(wall_now - last_wall_100ns_);
            last_cpu_cores_ = d_cpu / d_wall;
        }
        last_cpu_100ns_ = cpu_now;
        last_wall_100ns_ = wall_now;
        s.process_cpu_cores = last_cpu_cores_;
    }
    PROCESS_MEMORY_COUNTERS_EX pmc{};
    if (GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pmc), sizeof(pmc))) {
        s.private_working_set_bytes = pmc.PrivateUsage;
    }
#endif

    {
        std::lock_guard<std::mutex> lock(control_mu_);
        s.fault_reason = fault_reason_;
    }
    return s;
}

bool AudioPipeline::process_offline(TargetExtractor& extractor,
                                    const EnrolledProfile& profile,
                                    std::span<const float> in_16k,
                                    uint32_t chunk_samples,
                                    SpeechGateConfig gate_cfg,
                                    bool enable_hpf,
                                    std::vector<float>& out_16k,
                                    std::vector<double>& block_ms_out,
                                    std::string& err,
                                    bool enable_keyboard,
                                    bool enable_clarity) {
    extractor.reset();
    if (!extractor.prepare(profile)) {
        err = "Failed to prepare extractor with profile.";
        return false;
    }
    const ModelInfo mi = extractor.info();
    if (chunk_samples == 0) chunk_samples = mi.hop_samples;

    GentleHighPass hpf(80.0f, mi.sample_rate);
    hpf.set_enabled(enable_hpf);
    EnrolledSpeechGate gate(mi.sample_rate, gate_cfg);
    InputTimeline timeline(mi, chunk_samples);
    KeyboardClickSuppressor keyboard(mi.sample_rate);
    keyboard.set_enabled(enable_keyboard);
    VoiceClarityEQ clarity(mi.sample_rate, 3000.0f, 1.8f, 0.85f);
    clarity.set_enabled(enable_clarity);
    PeakLimiter limiter;

    std::vector<float> tmp_in(chunk_samples, 0.0f);
    std::vector<float> tmp_out(std::max<uint32_t>(mi.max_output_samples, chunk_samples * 4 + 4096), 0.0f);
    std::vector<float> raw_stream;
    raw_stream.reserve(in_16k.size() + mi.alignment_delay_samples + mi.hop_samples * 4);
    block_ms_out.clear();

    auto process_output = [&](const StepResult& step, bool flushing) {
        const size_t count = std::min<size_t>(step.produced, timeline.front().size());
        if (!step.ok || step.produced > tmp_out.size() || (!flushing && count != step.produced)) {
            err = "Invalid extractor output during replay.";
            return false;
        }
        if (!count) return true;
        auto wet = std::span<float>(tmp_out).first(count);
        if (!sanitize_finite_inplace(wet)) {
            err = "Non-finite output during replay.";
            return false;
        }
        keyboard.process_inplace(wet, timeline.front().first(count));
        if (gate.process_block(timeline.front().first(count), wet, step.enrolled_speech_probability,
                               step.speaker_similarity, step.verifier_enabled) && !flushing)
            (void)extractor.reset_short_term_state_keep_enrollment();
        clarity.process_inplace(wet);
        if (enable_keyboard || enable_clarity) limiter.process_inplace(wet);
        raw_stream.insert(raw_stream.end(), wet.begin(), wet.end());
        timeline.consume(count);
        return true;
    };

    for (size_t pos = 0; pos < in_16k.size(); pos += chunk_samples) {
        const size_t n = std::min<size_t>(chunk_samples, in_16k.size() - pos);
        std::memcpy(tmp_in.data(), in_16k.data() + pos, n * sizeof(float));
        std::span<float> in_span(tmp_in.data(), n);
        hpf.process_inplace(in_span);

        const auto t0 = std::chrono::steady_clock::now();
        if (!timeline.append(in_span)) {
            err = "Extractor did not consume input in time.";
            return false;
        }
        const StepResult sr = extractor.push(in_span, tmp_out);
        if (!process_output(sr, false)) return false;
        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        block_ms_out.push_back(ms);

    }

    // Controlled tail flush for offline alignment.
    const StepResult fl = extractor.flush(tmp_out);
    if (!process_output(fl, true)) return false;

    // Align by model alignment_delay_samples to match exact input length.
    const size_t delay = mi.alignment_delay_samples;
    out_16k.assign(in_16k.size(), 0.0f);
    if (raw_stream.size() > delay) {
        const size_t avail = std::min(in_16k.size(), raw_stream.size() - delay);
        std::memcpy(out_16k.data(), raw_stream.data() + delay, avail * sizeof(float));
    }
    return true;
}

}  // namespace onlyme
