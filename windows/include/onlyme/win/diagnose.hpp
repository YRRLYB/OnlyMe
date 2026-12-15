#pragma once

#include "onlyme/target_extractor.hpp"
#include "onlyme/types.hpp"
#include "onlyme/win/wasapi_stream.hpp"

#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>

namespace onlyme::win {

enum class DiagnoseMode : uint8_t {
    EmptyRouteB = 0,     // B: Direct forward Capture -> CABLE Input (no resample, no model)
    ResampleIdentityC = 1, // C: Full pipeline with 48k<->16k resampler + FIFO, identity extractor
    FullModelD = 2       // D: Full pipeline with fixed-enrollment TargetExtractor
};

struct DiagnoseConfig {
    std::wstring raw_capture_id;
    std::wstring cable_render_id;
    std::wstring cable_capture_id;
    DiagnoseMode mode = DiagnoseMode::EmptyRouteB;
    double requested_period_ms = 5.0;
    bool use_default_period = false;
    uint32_t duration_seconds = 12;
    bool local_only_confirmed = false;
    std::filesystem::path output_dir;

    // Optional controlled offline probe WAV (or synthetic non-periodic broadband noise if empty & use_synthetic_probe=true)
    // injected on the sender side with exact QPC timestamps so VB-CABLE latency can be audited unattended.
    bool use_synthetic_probe = false;
    std::filesystem::path probe_wav_path;

    // For Mode D:
    uint32_t model_block_samples = 160;
    GatePreset gate_preset = GatePreset::Daily;
    CpuAffinityMode worker_affinity = CpuAffinityMode::SystemDefault;
};

struct DiagnoseResult {
    bool ok = false;
    std::string error;
    StreamNegotiatedInfo raw_info;
    StreamNegotiatedInfo render_info;
    StreamNegotiatedInfo wet_info;
    RuntimeMetricsSnapshot pipeline_metrics;
    uint64_t raw_packets = 0;
    uint64_t wet_packets = 0;
    uint64_t raw_dropped_log_frames = 0;
    uint64_t wet_dropped_log_frames = 0;
    std::filesystem::path raw_wav;
    std::filesystem::path raw_csv;
    std::filesystem::path wet_wav;
    std::filesystem::path wet_csv;
    std::filesystem::path report_json;
};

// Runs a local-only dual-reader P1/P2 diagnostic capture emitting latency.py-compatible WAV + QPC CSV.
DiagnoseResult run_diagnostic_capture(const DiagnoseConfig& cfg,
                                      std::unique_ptr<TargetExtractor> extractor_for_mode_d,
                                      const EnrolledProfile* profile_for_mode_d);

}  // namespace onlyme::win
