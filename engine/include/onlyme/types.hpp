#pragma once

#include <atomic>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace onlyme {

struct ModelInfo {
    uint32_t sample_rate = 16000;
    uint32_t hop_samples = 160;
    uint32_t window_samples = 320;
    uint32_t alignment_delay_samples = 160;
    uint32_t max_output_samples = 640;
    bool voice_quality = false;
    bool native_voice = false;
};

struct StepResult {
    uint32_t produced = 0;
    std::optional<float> enrolled_speech_probability;
    bool ok = false;
    std::optional<float> speaker_similarity;  // New CAM++ observation, not a probability.
    bool verifier_enabled = false;
    bool idle_frame = false;
};

struct NamedTensor {
    std::string name;
    std::vector<int64_t> shape;
    std::vector<float> data;
};

struct EnrolledProfile {
    uint32_t format_version = 1;
    std::string model_id;        // e.g. "voxlock-1.3.1-int8", "sc10-int8", "agent10-int8"
    std::string model_sha256;    // pinned step/chunk onnx sha256
    uint32_t sample_rate = 16000;
    float reference_rms_dbfs = -20.0f;
    float reference_peak_dbfs = -6.0f;
    uint64_t created_unix_sec = 0;
    std::vector<NamedTensor> tensors;

    bool valid_for(const std::string& expected_model_id, const std::string& expected_sha256) const {
        return format_version == 1 &&
               !tensors.empty() &&
               model_id == expected_model_id &&
               (expected_sha256.empty() || model_sha256 == expected_sha256);
    }
};

enum class GatePreset : uint8_t {
    Off = 0,          // Raw TSE output only (no extra gate)
    Daily = 1,        // Low-cut risk, preserves short callout first syllables ("别走") + mild residual cleanup
    Strict = 2,       // Stronger non-target / mosquito residual suppression (recommended for VoxLock)
    AntiMosquito = 3  // Aggressive mosquito residual squelch to digital silence
};

enum class CpuAffinityMode : uint8_t {
    SystemDefault = 0,
    PerformanceCore = 1,
    EfficiencyCore = 2,
    Game = 3
};

enum class IsolationStatus : uint8_t {
    Stopped = 0,
    MutedByUser = 1,
    MutedUnenrolled = 2,
    MutedModelFault = 3,
    MutedDeviceFault = 4,
    WarmingUp = 5,
    ActiveIsolated = 6,
    DiagnosticLocalOnly = 7  // Never used in normal gaming mode
};

inline const char* isolation_status_str(IsolationStatus s) {
    switch (s) {
        case IsolationStatus::Stopped: return "STOPPED";
        case IsolationStatus::MutedByUser: return "MUTED_BY_USER";
        case IsolationStatus::MutedUnenrolled: return "MUTED_UNENROLLED";
        case IsolationStatus::MutedModelFault: return "MUTED_MODEL_FAULT";
        case IsolationStatus::MutedDeviceFault: return "MUTED_DEVICE_FAULT";
        case IsolationStatus::WarmingUp: return "WARMING_UP";
        case IsolationStatus::ActiveIsolated: return "ACTIVE_ISOLATED";
        case IsolationStatus::DiagnosticLocalOnly: return "DIAGNOSTIC_LOCAL_ONLY";
    }
    return "UNKNOWN";
}

struct RuntimeMetricsSnapshot {
    IsolationStatus status = IsolationStatus::Stopped;
    uint64_t generation = 0;
    uint64_t capture_packets = 0;
    uint64_t render_packets = 0;
    uint64_t capture_discontinuities = 0;
    uint64_t capture_timestamp_errors = 0;
    uint64_t capture_overruns = 0;
    uint64_t render_underruns = 0;
    uint64_t worker_blocks = 0;
    uint64_t idle_blocks = 0;
    uint64_t efficiency_blocks = 0;
    uint64_t worker_over_budget = 0;
    uint64_t worker_faults = 0;
    uint64_t resync_count = 0;
    double block_p50_ms = 0.0;
    double block_p95_ms = 0.0;
    double block_p99_ms = 0.0;
    double block_max_ms = 0.0;
    double drift_ppm = 0.0;
    double process_cpu_cores = 0.0;
    size_t private_working_set_bytes = 0;
    size_t in_fifo_frames = 0;
    size_t out_fifo_frames = 0;
    float last_enrolled_prob = -1.0f;
    float last_gate_gain = 0.0f;
    std::string fault_reason;
};

}  // namespace onlyme
