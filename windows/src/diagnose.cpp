#include "onlyme/win/diagnose.hpp"

#include "onlyme/pipeline.hpp"
#include "onlyme/resampler.hpp"
#include "onlyme/ring_buffer.hpp"
#include "onlyme/wav_io.hpp"

#include <atomic>
#include <chrono>
#include <cmath>
#include <fstream>
#include <iomanip>
#include <random>
#include <sstream>
#include <thread>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <timeapi.h>
#endif

namespace onlyme::win {

namespace {

// Lock-free diagnostic recorder: audio threads push into SPSC rings; background thread writes WAV + CSV.
class PacketTrackRecorder {
public:
    PacketTrackRecorder()
        : audio_ring_(1u << 20),  // 1M float samples (~21 s @ 48 kHz)
          meta_ring_(1u << 15) {}

    bool start(const std::filesystem::path& wav_path,
               const std::filesystem::path& csv_path,
               uint32_t sample_rate,
               std::string& err) {
        if (!wav_.open(wav_path, sample_rate, err)) return false;
        csv_.open(csv_path, std::ios::out | std::ios::trunc);
        if (!csv_.is_open()) {
            err = "Failed to open CSV: " + csv_path.string();
            return false;
        }
        csv_ << "first_frame,frame_count,sample_qpc_100ns,ready_qpc_100ns,flags\n";
        next_first_frame_ = 0;
        packet_count_.store(0, std::memory_order_relaxed);
        dropped_frames_.store(0, std::memory_order_relaxed);
        running_.store(true, std::memory_order_release);
        writer_ = std::thread(&PacketTrackRecorder::writer_loop, this);
        return true;
    }

    // Audio-thread safe: lock-free, zero heap allocation.
    void push_packet(std::span<const float> samples,
                     int64_t sample_qpc_100ns,
                     int64_t ready_qpc_100ns,
                     uint32_t flags) noexcept {
        if (!running_.load(std::memory_order_acquire) || samples.empty()) return;
        if (audio_ring_.available_write() < samples.size() || meta_ring_.available_write() < 1) {
            dropped_frames_.fetch_add(samples.size(), std::memory_order_relaxed);
            return;
        }
        const size_t pushed = audio_ring_.push(samples);
        if (pushed != samples.size()) {
            dropped_frames_.fetch_add(samples.size(), std::memory_order_relaxed);
            return;
        }
        PacketRecord rec{};
        rec.first_frame = next_first_frame_;
        rec.frame_count = static_cast<uint32_t>(samples.size());
        rec.sample_qpc_100ns = sample_qpc_100ns;
        rec.ready_qpc_100ns = ready_qpc_100ns;
        rec.flags = flags;
        next_first_frame_ += samples.size();
        meta_ring_.push(std::span<const PacketRecord>(&rec, 1));
        packet_count_.fetch_add(1, std::memory_order_relaxed);
    }

    void stop() {
        if (!running_.exchange(false, std::memory_order_acq_rel)) return;
        if (writer_.joinable()) writer_.join();
        wav_.close();
        if (csv_.is_open()) csv_.close();
    }

    uint64_t packet_count() const noexcept { return packet_count_.load(std::memory_order_relaxed); }
    uint64_t dropped_frames() const noexcept { return dropped_frames_.load(std::memory_order_relaxed); }

private:
    void drain_once(std::vector<float>& scratch) {
        PacketRecord rec{};
        while (meta_ring_.pop(std::span<PacketRecord>(&rec, 1)) == 1) {
            if (scratch.size() < rec.frame_count) scratch.resize(rec.frame_count);
            size_t got = 0;
            while (got < rec.frame_count) {
                const size_t n = audio_ring_.pop(std::span<float>(scratch.data() + got, rec.frame_count - got));
                if (n == 0) break;
                got += n;
            }
            if (got == rec.frame_count) {
                wav_.append(std::span<const float>(scratch.data(), got));
                csv_ << rec.first_frame << ","
                     << rec.frame_count << ","
                     << rec.sample_qpc_100ns << ","
                     << rec.ready_qpc_100ns << ","
                     << rec.flags << "\n";
            }
        }
    }

    void writer_loop() {
        std::vector<float> scratch(8192);
        while (running_.load(std::memory_order_acquire)) {
            drain_once(scratch);
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        drain_once(scratch);
    }

    SpscRingBuffer<float> audio_ring_;
    SpscRingBuffer<PacketRecord> meta_ring_;
    StreamingWavWriter wav_;
    std::ofstream csv_;
    uint64_t next_first_frame_ = 0;
    std::atomic<bool> running_{false};
    std::atomic<uint64_t> packet_count_{0};
    std::atomic<uint64_t> dropped_frames_{0};
    std::thread writer_;
};

const char* mode_name(DiagnoseMode m) {
    switch (m) {
        case DiagnoseMode::EmptyRouteB: return "B_EMPTY_ROUTE";
        case DiagnoseMode::ResampleIdentityC: return "C_RESAMPLE_IDENTITY";
        case DiagnoseMode::FullModelD: return "D_FULL_TSE";
    }
    return "UNKNOWN";
}

}  // namespace

DiagnoseResult run_diagnostic_capture(const DiagnoseConfig& cfg,
                                      std::unique_ptr<TargetExtractor> extractor_for_mode_d,
                                      const EnrolledProfile* profile_for_mode_d) {
    DiagnoseResult res;
    if (!cfg.local_only_confirmed) {
        res.error = "Diagnostic capture requires --local-only confirmation (close games/voice apps first).";
        return res;
    }
    if (!cfg.use_synthetic_probe && cfg.probe_wav_path.empty() && cfg.raw_capture_id.empty()) {
        res.error = "Either --raw-id or --synthetic-probe / --probe-wav must be specified.";
        return res;
    }
    if (cfg.cable_render_id.empty() || cfg.cable_capture_id.empty()) {
        res.error = "Both virtual render and capture endpoints are required.";
        return res;
    }
    if (!cfg.raw_capture_id.empty() && cfg.raw_capture_id == cfg.cable_capture_id) {
        res.error = "Refusing loopback: raw capture endpoint equals virtual cable capture endpoint.";
        return res;
    }

    std::error_code ec;
    std::filesystem::create_directories(cfg.output_dir, ec);
    res.raw_wav = cfg.output_dir / "raw.wav";
    res.raw_csv = cfg.output_dir / "raw.csv";
    res.wet_wav = cfg.output_dir / "wet.wav";
    res.wet_csv = cfg.output_dir / "wet.csv";
    res.report_json = cfg.output_dir / "diagnose_meta.json";

    // Lock-free direct ring for Mode B (Empty Route: Capture -> CABLE Input, zero DSP).
    SpscRingBuffer<float> direct_b_ring(65536);
    AudioPipeline pipeline;
    PacketTrackRecorder raw_rec;
    PacketTrackRecorder wet_rec;

    // 1. Open CABLE Input (render) and CABLE Output (independent diagnostic reader) first to learn mix sample rates.
    WasapiRenderStream render_stream;
    WasapiCaptureStream wet_capture;
    WasapiCaptureStream raw_capture;

    std::atomic<bool> faulted{false};
    std::string fault_msg;
    auto on_fault = [&](const std::string& msg) {
        if (!faulted.exchange(true)) fault_msg = msg;
    };

    StreamOpenConfig wet_cfg{};
    wet_cfg.endpoint_id = cfg.cable_capture_id;
    wet_cfg.requested_period_ms = cfg.requested_period_ms;
    wet_cfg.use_default_period = cfg.use_default_period;

    StreamOpenConfig rend_cfg{};
    rend_cfg.endpoint_id = cfg.cable_render_id;
    rend_cfg.requested_period_ms = cfg.requested_period_ms;
    rend_cfg.use_default_period = cfg.use_default_period;

    // Start independent CABLE Output reader.
    if (!wet_capture.start(
            wet_cfg,
            [&](std::span<const float> mono, int64_t sqpc, int64_t rqpc, uint32_t flags) {
                wet_rec.push_packet(mono, sqpc, rqpc, flags);
            },
            on_fault,
            res.wet_info,
            res.error)) {
        return res;
    }

    // Start CABLE Input renderer.
    if (!render_stream.start(
            rend_cfg,
            [&](std::span<float> out_mono) {
                if (cfg.mode == DiagnoseMode::EmptyRouteB) {
                    const size_t got = direct_b_ring.pop(out_mono);
                    if (got < out_mono.size()) {
                        std::fill(out_mono.begin() + got, out_mono.end(), 0.0f);
                    }
                } else {
                    pipeline.on_render_pull(out_mono);
                }
            },
            on_fault,
            res.render_info,
            res.error)) {
        wet_capture.stop();
        return res;
    }

    const bool use_probe = cfg.use_synthetic_probe || !cfg.probe_wav_path.empty();
    uint32_t raw_sr = res.wet_info.sample_rate;

    // For live mic capture, start physical mic reader to learn its mix rate.
    if (!use_probe) {
        StreamOpenConfig raw_cfg{};
        raw_cfg.endpoint_id = cfg.raw_capture_id;
        raw_cfg.requested_period_ms = cfg.requested_period_ms;
        raw_cfg.use_default_period = cfg.use_default_period;

        if (!raw_capture.start(
                raw_cfg,
                [&](std::span<const float> mono, int64_t sqpc, int64_t rqpc, uint32_t flags) {
                    raw_rec.push_packet(mono, sqpc, rqpc, flags);
                    if (cfg.mode == DiagnoseMode::EmptyRouteB) {
                        (void)direct_b_ring.push(mono);
                    } else {
                        pipeline.on_capture_samples(mono, flags);
                    }
                },
                on_fault,
                res.raw_info,
                res.error)) {
            render_stream.stop();
            wet_capture.stop();
            return res;
        }
        raw_sr = res.raw_info.sample_rate;
    } else {
        res.raw_info.sample_rate = raw_sr;
        res.raw_info.channels = 1;
        res.raw_info.bits_per_sample = 32;
        res.raw_info.is_float = true;
        res.raw_info.actual_period_ms = 5.0;
        res.raw_info.actual_period_frames = raw_sr / 200;
        res.raw_info.note = cfg.probe_wav_path.empty() ? "Synthetic non-periodic probe" : "WAV probe";
    }

    // Initialize pipeline for Mode C or Mode D.
    if (cfg.mode != DiagnoseMode::EmptyRouteB) {
        PipelineConfig pcfg{};
        pcfg.capture_sample_rate = raw_sr;
        pcfg.render_sample_rate = res.render_info.sample_rate;
        pcfg.model_block_samples = cfg.model_block_samples;
        pcfg.gate = SpeechGateConfig::from_preset(cfg.gate_preset);
        pcfg.worker_affinity = cfg.worker_affinity;

        std::unique_ptr<TargetExtractor> ext;
        const EnrolledProfile* prof = nullptr;
        if (cfg.mode == DiagnoseMode::ResampleIdentityC) {
            pcfg.allow_diagnostic_passthrough = true;
            pcfg.enable_keyboard_suppressor = false;
            pcfg.gate = SpeechGateConfig::from_preset(GatePreset::Off);
            ext = std::make_unique<DiagnosticIdentityExtractor>(16000, cfg.model_block_samples);
        } else {
            pcfg.allow_diagnostic_passthrough = false;
            ext = std::move(extractor_for_mode_d);
            prof = profile_for_mode_d;
        }

        if (!pipeline.initialize(pcfg, std::move(ext), prof, res.error)) {
            raw_capture.stop();
            render_stream.stop();
            wet_capture.stop();
            return res;
        }
        pipeline.start();
    }

    // Let streams stabilize for 250 ms before starting WAV/CSV recording.
    std::this_thread::sleep_for(std::chrono::milliseconds(250));

    if (!raw_rec.start(res.raw_wav, res.raw_csv, raw_sr, res.error) ||
        !wet_rec.start(res.wet_wav, res.wet_csv, res.wet_info.sample_rate, res.error)) {
        raw_rec.stop();
        wet_rec.stop();
        pipeline.stop();
        raw_capture.stop();
        render_stream.stop();
        wet_capture.stop();
        return res;
    }

    if (!use_probe) {
        std::this_thread::sleep_for(std::chrono::seconds(cfg.duration_seconds));
    } else {
        // Prepare controlled non-periodic broadband probe or user-provided WAV probe at raw_sr.
        const size_t total_samples = static_cast<size_t>(raw_sr) * cfg.duration_seconds;
        std::vector<float> probe(total_samples, 0.0f);

        if (!cfg.probe_wav_path.empty()) {
            WavData wd;
            if (!read_wav_mono(cfg.probe_wav_path, wd, res.error, true)) {
                raw_rec.stop();
                wet_rec.stop();
                pipeline.stop();
                render_stream.stop();
                wet_capture.stop();
                return res;
            }
            std::vector<float> resampled;
            if (wd.sample_rate != raw_sr) {
                StatefulResampler rs(wd.sample_rate, raw_sr, 16, 8.0);
                resampled.resize(rs.max_output_frames(wd.samples.size()) + 64);
                const size_t n = rs.process(wd.samples, resampled);
                resampled.resize(n);
            } else {
                resampled = std::move(wd.samples);
            }
            // Leave 0.5 s leading & trailing silence, tile probe WAV cleanly in the middle.
            const size_t lead = raw_sr / 2;
            const size_t body_end = (total_samples > raw_sr) ? (total_samples - raw_sr / 2) : total_samples;
            for (size_t pos = lead; pos < body_end && !resampled.empty(); ) {
                const size_t copy_n = std::min(resampled.size(), body_end - pos);
                std::memcpy(probe.data() + pos, resampled.data(), copy_n * sizeof(float));
                pos += copy_n;
            }
        } else {
            // Non-periodic band-limited speech-band noise (300 Hz - 4 kHz) for unambiguous correlation in Mode B/C.
            std::mt19937 rng(14600);
            std::normal_distribution<float> dist(0.0f, 0.12f);
            const size_t lead = raw_sr / 2;
            const size_t body_end = (total_samples > raw_sr) ? (total_samples - raw_sr / 2) : total_samples;
            float lp = 0.0f;
            float hp_prev_x = 0.0f, hp_prev_y = 0.0f;
            for (size_t i = lead; i < body_end; ++i) {
                const float x = dist(rng);
                lp += 0.25f * (x - lp);
                const float hp = 0.96f * (hp_prev_y + lp - hp_prev_x);
                hp_prev_x = lp;
                hp_prev_y = hp;
                probe[i] = std::clamp(hp * 1.4f, -0.7f, 0.7f);
            }
        }

        // Pace probe in 5 ms packets on high-resolution QPC clock with 1 ms timer resolution.
#ifdef _WIN32
        timeBeginPeriod(1);
#endif
        const uint32_t pkt_frames = raw_sr / 200;  // 5 ms
        const int64_t pkt_100ns = 50000;           // 5 ms in 100 ns
        const int64_t t0_100ns = qpc_now_100ns();
        uint64_t pkt_idx = 0;
        for (size_t pos = 0; pos < probe.size(); pos += pkt_frames, ++pkt_idx) {
            const uint32_t n = static_cast<uint32_t>(std::min<size_t>(pkt_frames, probe.size() - pos));
            const int64_t sample_qpc = t0_100ns + static_cast<int64_t>(pkt_idx) * pkt_100ns;
            const int64_t target_ready = sample_qpc + pkt_100ns;
            while (qpc_now_100ns() < target_ready) {
                if (target_ready - qpc_now_100ns() > 20000) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(1));
                } else {
                    std::this_thread::yield();
                }
            }
            const int64_t ready_qpc = std::max(target_ready, qpc_now_100ns());
            std::span<const float> chunk(probe.data() + pos, n);
            raw_rec.push_packet(chunk, sample_qpc, ready_qpc, 0);
            if (cfg.mode == DiagnoseMode::EmptyRouteB) {
                (void)direct_b_ring.push(chunk);
            } else {
                pipeline.on_capture_samples(chunk, 0);
            }
        }
#ifdef _WIN32
        timeEndPeriod(1);
#endif
        // Wait 300 ms extra for tail to arrive at CABLE Output reader.
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
    }

    if (cfg.mode != DiagnoseMode::EmptyRouteB) {
        res.pipeline_metrics = pipeline.snapshot_metrics();
    }

    raw_rec.stop();
    wet_rec.stop();
    pipeline.stop();
    raw_capture.stop();
    render_stream.stop();
    wet_capture.stop();

    res.raw_packets = raw_rec.packet_count();
    res.wet_packets = wet_rec.packet_count();
    res.raw_dropped_log_frames = raw_rec.dropped_frames();
    res.wet_dropped_log_frames = wet_rec.dropped_frames();

    if (faulted.load()) {
        res.error = fault_msg;
        res.ok = false;
        return res;
    }

    // Write structured metadata report alongside WAV/CSV.
    std::ofstream mf(res.report_json, std::ios::out | std::ios::trunc);
    if (mf.is_open()) {
        mf << std::fixed << std::setprecision(3);
        mf << "{\n";
        mf << "  \"mode\": \"" << mode_name(cfg.mode) << "\",\n";
        mf << "  \"source\": \"" << (use_probe ? (cfg.probe_wav_path.empty() ? "synthetic_probe" : "wav_probe") : "live_wasapi_mic") << "\",\n";
        mf << "  \"duration_seconds\": " << cfg.duration_seconds << ",\n";
        mf << "  \"raw\": {\n";
        mf << "    \"sample_rate\": " << res.raw_info.sample_rate << ",\n";
        mf << "    \"actual_period_frames\": " << res.raw_info.actual_period_frames << ",\n";
        mf << "    \"actual_period_ms\": " << res.raw_info.actual_period_ms << ",\n";
        mf << "    \"packets\": " << res.raw_packets << ",\n";
        mf << "    \"dropped_log_frames\": " << res.raw_dropped_log_frames << ",\n";
        mf << "    \"note\": \"" << res.raw_info.note << "\"\n";
        mf << "  },\n";
        mf << "  \"cable_render\": {\n";
        mf << "    \"sample_rate\": " << res.render_info.sample_rate << ",\n";
        mf << "    \"actual_period_frames\": " << res.render_info.actual_period_frames << ",\n";
        mf << "    \"actual_period_ms\": " << res.render_info.actual_period_ms << ",\n";
        mf << "    \"buffer_frames\": " << res.render_info.buffer_frames << ",\n";
        mf << "    \"note\": \"" << res.render_info.note << "\"\n";
        mf << "  },\n";
        mf << "  \"cable_capture\": {\n";
        mf << "    \"sample_rate\": " << res.wet_info.sample_rate << ",\n";
        mf << "    \"actual_period_frames\": " << res.wet_info.actual_period_frames << ",\n";
        mf << "    \"actual_period_ms\": " << res.wet_info.actual_period_ms << ",\n";
        mf << "    \"packets\": " << res.wet_packets << ",\n";
        mf << "    \"dropped_log_frames\": " << res.wet_dropped_log_frames << ",\n";
        mf << "    \"note\": \"" << res.wet_info.note << "\"\n";
        mf << "  },\n";
        mf << "  \"pipeline\": {\n";
        mf << "    \"worker_blocks\": " << res.pipeline_metrics.worker_blocks << ",\n";
        mf << "    \"worker_over_budget\": " << res.pipeline_metrics.worker_over_budget << ",\n";
        mf << "    \"block_p50_ms\": " << res.pipeline_metrics.block_p50_ms << ",\n";
        mf << "    \"block_p95_ms\": " << res.pipeline_metrics.block_p95_ms << ",\n";
        mf << "    \"block_p99_ms\": " << res.pipeline_metrics.block_p99_ms << ",\n";
        mf << "    \"block_max_ms\": " << res.pipeline_metrics.block_max_ms << ",\n";
        mf << "    \"render_underruns\": " << res.pipeline_metrics.render_underruns << ",\n";
        mf << "    \"capture_overruns\": " << res.pipeline_metrics.capture_overruns << ",\n";
        mf << "    \"drift_ppm\": " << res.pipeline_metrics.drift_ppm << "\n";
        mf << "  }\n";
        mf << "}\n";
    }

    res.ok = true;
    return res;
}

}  // namespace onlyme::win
