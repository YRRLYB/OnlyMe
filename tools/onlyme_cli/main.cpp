#include "onlyme/dsp_utils.hpp"
#include "onlyme/pipeline.hpp"
#include "onlyme/profile_store.hpp"
#include "onlyme/resampler.hpp"
#include "onlyme/wav_io.hpp"
#include "onlyme/models/model_manifest.hpp"
#include "onlyme/models/scicom_extractor.hpp"
#include "onlyme/models/voxlock_extractor.hpp"
#include "onlyme/models/native48_extractor.hpp"
#include "onlyme/win/cpu_sets.hpp"
#include "onlyme/win/diagnose.hpp"
#include "onlyme/win/wasapi_devices.hpp"
#include "onlyme/win/wasapi_stream.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <csignal>
#include <filesystem>
#include <iomanip>
#include <iostream>
#include <memory>
#include <string>
#include <thread>
#include <vector>

using namespace onlyme;

namespace {

std::atomic<bool> g_stop_requested{false};

BOOL WINAPI console_ctrl_handler(DWORD ctrl_type) {
    if (ctrl_type == CTRL_C_EVENT || ctrl_type == CTRL_BREAK_EVENT || ctrl_type == CTRL_CLOSE_EVENT) {
        g_stop_requested.store(true, std::memory_order_release);
        return TRUE;
    }
    return FALSE;
}

std::string get_arg(const std::vector<std::string>& args, const std::string& flag, const std::string& def = "") {
    for (size_t i = 0; i + 1 < args.size(); ++i) {
        if (args[i] == flag) return args[i + 1];
    }
    return def;
}

bool has_flag(const std::vector<std::string>& args, const std::string& flag) {
    return std::find(args.begin(), args.end(), flag) != args.end();
}

GatePreset parse_gate(const std::string& s) {
    if (s == "off") return GatePreset::Off;
    if (s == "strict") return GatePreset::Strict;
    if (s == "antimosquito" || s == "ultra") return GatePreset::AntiMosquito;
    return GatePreset::Daily;
}

CpuAffinityMode parse_affinity(const std::string& s) {
    if (s == "game") return CpuAffinityMode::Game;
    if (s == "pcore") return CpuAffinityMode::PerformanceCore;
    if (s == "ecore") return CpuAffinityMode::EfficiencyCore;
    return CpuAffinityMode::SystemDefault;
}

std::unique_ptr<TargetExtractor> create_extractor(const std::string& model_key,
                                                  const std::filesystem::path& cache_root,
                                                  int threads,
                                                  std::string& err, bool verify = false, bool live = false,
                                                  bool quality = false) {
    if (model_key == "vox48") {
        auto ext = std::make_unique<models::Native48Extractor>();
        if (!ext->load_from_cache(cache_root, verify, live, err)) return nullptr;
        return ext;
    }
    if (verify && model_key != "voxlock") {
        err = "--verify-speaker requires VoxLock";
        return nullptr;
    }
    if (model_key == "voxlock") {
        auto ext = std::make_unique<models::VoxLockExtractor>();
        if (!ext->load_from_cache(cache_root, threads, err, verify, live, quality)) return nullptr;
        return ext;
    }
    if (model_key == "sc10" || model_key == "agent10") {
        auto ext = std::make_unique<models::ScicomExtractor>(model_key);
        if (!ext->load_from_cache(cache_root, threads, err)) return nullptr;
        return ext;
    }
    err = "Unsupported model: " + model_key + " (use vox48, voxlock, agent10, or sc10)";
    return nullptr;
}

void print_usage() {
    std::cout << R"(OnlyMe (只传我) - Windows Real-Time Target Speaker Virtual Microphone CLI

Usage:
  onlyme devices [--json]
  onlyme diagnose --cable-render-id <ID|NAME> --cable-capture-id <ID|NAME> --local-only
                  [--raw-id <ID|NAME> | --synthetic-probe | --probe-wav <WAV>]
                  [--mode B|C|D] [--seconds 12] [--period-ms 5.0] [--default-period]
                  [--model vox48|voxlock|agent10|sc10] [--profile <PATH>] [--cache models_cache]
                  [--chunk-ms 10] [--gate off|daily|strict] [--out <DIR>]
  onlyme enroll --model vox48|voxlock|agent10|sc10 [--wav <FILE> | --record-seconds 20 --mic-id <ID|NAME>]
                [--cache models_cache] [--out <PROFILE_PATH>]
  onlyme variant --model vox48|voxlock [--profile <PROFILE_PATH>] [--cache models_cache]
                 [--slot soft|high|low|callout (--wav <FILE> | --remove)]
  onlyme delete-profile --model vox48|voxlock|agent10|sc10 [--profile <PATH>]
  onlyme replay --model vox48|voxlock|agent10|sc10 --input <IN.wav> --out <OUT.wav>
                [--profile <PATH> | --enroll-wav <REF.wav>] [--cache models_cache]
                [--chunk-ms 10] [--gate off|daily|strict|antimosquito] [--hpf] [--keyboard] [--clarity] [--verify-speaker] [--quality]
                [--affinity default|pcore|ecore]
  onlyme run --mic-id <ID|NAME> --cable-render-id <ID|NAME> --model vox48|voxlock|agent10|sc10
             [--profile <PATH>] [--cache models_cache] [--chunk-ms 10]
             [--gate daily|strict|off] [--verify-speaker] [--quality] [--affinity default|pcore|ecore|game]
             [--period-ms 5.0] [--hpf]
)";
}

int cmd_devices(const std::vector<std::string>& args) {
    std::vector<win::AudioEndpointInfo> eps;
    std::string err;
    if (!win::enumerate_audio_endpoints(eps, err)) {
        std::cerr << "ERROR: " << err << "\n";
        return 1;
    }
    if (has_flag(args, "--json")) {
        std::cout << win::endpoints_to_json(eps);
        return 0;
    }
    const auto topo = win::query_cpu_topology();
    std::cout << "CPU Topology: " << topo.total_logical << " logical ("
              << (topo.is_hybrid ? "Hybrid" : "Uniform")
              << ", P=" << topo.p_core_logical << ", E=" << topo.e_core_logical << ")\n\n";
    for (const auto& e : eps) {
        std::cout << "[" << (e.flow == win::AudioFlow::Capture ? "CAPTURE" : "RENDER ") << "] "
                  << e.friendly_name
                  << (e.is_default_console ? " (DEFAULT)" : "") << "\n"
                  << "  ID     : " << e.id << "\n"
                  << "  Format : " << e.mix_sample_rate << " Hz, " << e.mix_channels << " ch, "
                  << e.mix_bits << "-bit " << (e.mix_is_float ? "float" : "pcm") << "\n"
                  << "  Period : default=" << std::fixed << std::setprecision(2) << e.default_period_ms
                  << " ms, min=" << e.min_period_ms << " ms, max=" << e.max_period_ms
                  << " ms (fund=" << e.fundamental_period_frames << " frames, " << e.period_query_note << ")\n";
    }
    return 0;
}

int cmd_enroll(const std::vector<std::string>& args) {
    const std::string model_key = get_arg(args, "--model", "agent10");
    const std::filesystem::path cache_root = get_arg(args, "--cache", "models_cache");
    const auto* spec = models::find_model_spec(model_key);
    if (!spec) {
        std::cerr << "ERROR: Unknown model " << model_key << "\n";
        return 1;
    }

    const std::string out_arg = get_arg(args, "--out");
    const std::filesystem::path prof_path =
        out_arg.empty() ? ProfileStore::profile_path_for(ProfileStore::default_profile_dir(), spec->model_id)
                        : std::filesystem::path(out_arg);

    std::vector<float> audio;
    std::string err;
    const std::string wav_arg = get_arg(args, "--wav");

    if (!wav_arg.empty()) {
        WavData wd;
        if (!read_wav_mono(wav_arg, wd, err, true)) {
            std::cerr << "ERROR: " << err << "\n";
            return 1;
        }
        if (wd.sample_rate < spec->sample_rate && spec->key == "vox48") {
            std::cerr << "Native enrollment needs a 48 kHz or higher source.\n";
            return 1;
        }
        if (wd.sample_rate != spec->sample_rate) {
            StatefulResampler rs(wd.sample_rate, spec->sample_rate, 16, 8.0);
            audio.resize(rs.max_output_frames(wd.samples.size()) + 64);
            const size_t n = rs.process(wd.samples, audio);
            audio.resize(n);
        } else {
            audio = std::move(wd.samples);
        }
    } else {
        const std::string mic_arg = get_arg(args, "--mic-id");
        const uint32_t rec_sec = static_cast<uint32_t>(std::stoul(
            get_arg(args, "--record-seconds", spec->supports_verification() ? "20" : "8")));
        std::vector<win::AudioEndpointInfo> eps;
        if (!win::enumerate_audio_endpoints(eps, err)) {
            std::cerr << "ERROR: " << err << "\n";
            return 1;
        }
        const auto* ep = win::find_endpoint(eps, mic_arg, win::AudioFlow::Capture);
        if (mic_arg.empty()) {
            for (const auto& e : eps)
                if (e.flow == win::AudioFlow::Capture && e.is_default_console) ep = &e;
        }
        if (!ep || win::virtual_route(*ep) != win::VirtualRoute::None) {
            std::cerr << "ERROR: Select a physical microphone with --mic-id.\n";
            return 1;
        }

        std::vector<float> captured;
        captured.reserve(48000 * (rec_sec + 1));
        std::mutex cap_mu;
        win::WasapiCaptureStream cap;
        win::StreamOpenConfig cfg{};
        if (ep) cfg.endpoint_id = ep->wide_id;
        cfg.requested_period_ms = 5.0;
        win::StreamNegotiatedInfo info{};
        if (!cap.start(
                cfg,
                [&](std::span<const float> mono, int64_t, int64_t, uint32_t) {
                    std::lock_guard<std::mutex> lk(cap_mu);
                    captured.insert(captured.end(), mono.begin(), mono.end());
                },
                nullptr,
                info,
                err)) {
            std::cerr << "ERROR: Failed to open mic: " << err << "\n";
            return 1;
        }
        std::cout << "Recording " << rec_sec << " seconds of clean speech from "
                  << (ep ? ep->friendly_name : "default capture device") << "... Speak naturally.\n"
                  << std::flush;
        std::this_thread::sleep_for(std::chrono::seconds(rec_sec));
        cap.stop();

        if (info.sample_rate < spec->sample_rate && spec->key == "vox48") {
            std::cerr << "Native enrollment needs a 48 kHz or higher source.\n";
            return 1;
        }
        if (info.sample_rate != spec->sample_rate) {
            StatefulResampler rs(info.sample_rate, spec->sample_rate, 16, 8.0);
            audio.resize(rs.max_output_frames(captured.size()) + 64);
            const size_t n = rs.process(captured, audio);
            audio.resize(n);
        } else {
            audio = std::move(captured);
        }
    }

    EnrollmentClipCheck chk;
    EnrolledProfile profile;
    bool ok = false;
    if (spec->key == "vox48") {
        ok = models::Native48Extractor::enroll_from_recording(cache_root, audio, profile, chk, err);
    } else if (spec->key == "voxlock") {
        ok = models::VoxLockExtractor::enroll_from_recording(cache_root, audio, profile, chk, err);
    } else {
        std::vector<float> best_3s;
        chk = select_best_enrollment_window(audio, 16000, 3, best_3s);
        if (!chk.ok) err = chk.reason;
        else ok = models::ScicomExtractor::enroll_from_audio(spec->key, cache_root, best_3s, profile, err);
    }
    if (!ok) {
        std::cerr << "ERROR: " << err << "\n";
        return 1;
    }
    if (!ProfileStore::save_encrypted(prof_path, profile, err)) {
        std::cerr << "ERROR: " << err << "\n";
        return 1;
    }

    std::cout << "Enrolled OK!\n"
              << "  Model       : " << spec->model_id << " (" << spec->license << ")\n"
              << "  Window      : 3.0 s starting at " << std::fixed << std::setprecision(2)
              << (static_cast<double>(chk.best_start_sample) / spec->sample_rate) << " s\n"
              << "  Level       : RMS=" << chk.rms_dbfs << " dBFS, Peak=" << chk.peak_dbfs << " dBFS\n"
              << "  DPAPI File  : " << prof_path.string() << "\n";
    if (spec->supports_verification())
        std::cout << "  CAM++ reference: " << models::SpeakerVerifier::reference_samples(profile)/16000.0 << " s\n";
    return 0;
}

int cmd_variant(const std::vector<std::string>& args) {
    const auto* spec = models::find_model_spec(get_arg(args, "--model"));
    if (!spec || !spec->supports_verification()) {
        std::cerr << "Specify --model vox48 or voxlock.\n";
        return 1;
    }
    const auto key = get_arg(args, "--profile");
    const auto path = key.empty() ? ProfileStore::profile_path_for(ProfileStore::default_profile_dir(), spec->model_id)
                                  : std::filesystem::path(key);
    EnrolledProfile profile;
    std::string err;
    if (!ProfileStore::load_encrypted(path, spec->model_id, spec->primary_sha256, profile, err)) {
        std::cerr << err << '\n';
        return 1;
    }
    using Verifier = models::SpeakerVerifier;
    const std::array<std::string, Verifier::variant_count> slots{"soft", "high", "low", "callout"};
    const auto slot = get_arg(args, "--slot");
    const auto wav = get_arg(args, "--wav");
    const bool remove = has_flag(args, "--remove");
    if (!slot.empty() || !wav.empty() || remove) {
        const auto it = std::find(slots.begin(), slots.end(), slot);
        if (it == slots.end() || (remove && !wav.empty()) || (!remove && wav.empty())) {
            std::cerr << "Specify one --slot and either --wav or --remove.\n";
            return 1;
        }
        const size_t index = static_cast<size_t>(it - slots.begin());
        if (remove) {
            if (!Verifier::remove_variant(profile, index)) {
                std::cerr << "That slot is already empty.\n";
                return 1;
            }
        } else {
            WavData clip;
            if (!read_wav_mono(wav, clip, err, true)) {
                std::cerr << err << '\n';
                return 1;
            }
            if (clip.sample_rate != spec->sample_rate) {
                if (spec->key == "vox48" && clip.sample_rate < 48000) {
                    std::cerr << "Use a 48 kHz or higher recording.\n";
                    return 1;
                }
                StatefulResampler rs(clip.sample_rate, spec->sample_rate);
                std::vector<float> converted(rs.max_output_frames(clip.samples.size()));
                converted.resize(rs.process(clip.samples, converted));
                clip.samples.swap(converted);
            }
            if (!Verifier::set_variant(get_arg(args, "--cache", "models_cache"), profile, index, clip.samples, err)) {
                std::cerr << err << '\n';
                return 1;
            }
        }
        if (!ProfileStore::save_encrypted(path, profile, err)) {
            std::cerr << err << '\n';
            return 1;
        }
    }
    const auto mask = Verifier::variant_mask(profile);
    for (size_t i = 0; i < slots.size(); ++i)
        std::cout << slots[i] << ((mask & (1u << i)) ? " enrolled\n" : " empty\n");
    return 0;
}

int cmd_delete_profile(const std::vector<std::string>& args) {
    const std::string model_key = get_arg(args, "--model", "agent10");
    const auto* spec = models::find_model_spec(model_key);
    const std::string p_arg = get_arg(args, "--profile");
    const std::filesystem::path prof_path =
        !p_arg.empty() ? std::filesystem::path(p_arg)
                       : ProfileStore::profile_path_for(ProfileStore::default_profile_dir(),
                                                        spec ? spec->model_id : model_key);
    std::string err;
    if (!ProfileStore::delete_profile(prof_path, err)) {
        std::cerr << "ERROR: " << err << "\n";
        return 1;
    }
    std::cout << "Deleted profile: " << prof_path.string() << "\n";
    return 0;
}

int cmd_replay(const std::vector<std::string>& args) {
    const std::string model_key = get_arg(args, "--model", "agent10");
    const std::filesystem::path cache_root = get_arg(args, "--cache", "models_cache");
    const std::string in_wav = get_arg(args, "--input");
    const std::string out_wav = get_arg(args, "--out");
    if (in_wav.empty() || out_wav.empty()) {
        std::cerr << "ERROR: --input and --out are required.\n";
        return 1;
    }
    const auto* spec = models::find_model_spec(model_key);
    if (!spec) {
        std::cerr << "ERROR: Unknown model " << model_key << "\n";
        return 1;
    }

    const auto rate = spec->sample_rate;
    std::string affinity_note;
    win::apply_current_thread_affinity(parse_affinity(get_arg(args, "--affinity",
        spec->key == "vox48" ? "pcore" : "default")), affinity_note);
    std::string err;
    EnrolledProfile profile;
    const std::string enroll_wav = get_arg(args, "--enroll-wav");
    if (!enroll_wav.empty()) {
        WavData rwd;
        if (!read_wav_mono(enroll_wav, rwd, err, true)) {
            std::cerr << "ERROR: " << err << "\n";
            return 1;
        }
        std::vector<float> reference;
        if (rwd.sample_rate < rate && spec->key == "vox48") {
            std::cerr << "Native enrollment needs a 48 kHz or higher reference.\n";
            return 1;
        }
        if (rwd.sample_rate != rate) {
            StatefulResampler rs(rwd.sample_rate, rate, 16, 8.0);
            reference.resize(rs.max_output_frames(rwd.samples.size()) + 64);
            reference.resize(rs.process(rwd.samples, reference));
        } else {
            reference = std::move(rwd.samples);
        }
        bool ok = false;
        if (spec->key == "vox48") {
            EnrollmentClipCheck chk;
            ok = models::Native48Extractor::enroll_from_recording(cache_root, reference, profile, chk, err);
        } else if (spec->key == "voxlock" && (has_flag(args, "--verify-speaker") || has_flag(args, "--quality"))) {
            EnrollmentClipCheck chk;
            ok = models::VoxLockExtractor::enroll_from_recording(cache_root, reference, profile, chk, err);
        } else {
            std::vector<float> best3;
            const auto chk = select_best_enrollment_window(reference, 16000, 3, best3);
            if (!chk.ok) err = chk.reason;
            else ok = (spec->key == "voxlock")
                        ? models::VoxLockExtractor::enroll_from_audio(cache_root, best3, profile, err)
                        : models::ScicomExtractor::enroll_from_audio(spec->key, cache_root, best3, profile, err);
        }
        if (!ok) {
            std::cerr << "ERROR: " << err << "\n";
            return 1;
        }
    } else {
        const std::string p_arg = get_arg(args, "--profile");
        const auto prof_path = p_arg.empty()
                                   ? ProfileStore::profile_path_for(ProfileStore::default_profile_dir(), spec->model_id)
                                   : std::filesystem::path(p_arg);
        if (!ProfileStore::load_encrypted(prof_path, spec->model_id, spec->primary_sha256, profile, err)) {
            std::cerr << "ERROR: " << err << "\n";
            return 1;
        }
    }

    WavData wd;
    if (!read_wav_mono(in_wav, wd, err, true)) {
        std::cerr << "ERROR: " << err << "\n";
        return 1;
    }
    std::vector<float> audio;
    if (spec->key == "vox48" && wd.sample_rate < rate) {
        std::cerr << "Use a 48 kHz or higher input for native replay.\n";
        return 1;
    }
    if (wd.sample_rate != rate) {
        StatefulResampler rs(wd.sample_rate, rate, 16, 8.0);
        audio.resize(rs.max_output_frames(wd.samples.size()) + 64);
        audio.resize(rs.process(wd.samples, audio));
    } else {
        audio = std::move(wd.samples);
    }

    const bool quality = has_flag(args, "--quality");
    const bool verify = quality || has_flag(args, "--verify-speaker");
    auto ext = create_extractor(spec->key, cache_root, 1, err, verify, false, quality);
    if (!ext) {
        std::cerr << "ERROR: " << err << "\n";
        return 1;
    }

    const uint32_t chunk_ms = static_cast<uint32_t>(std::stoul(
        get_arg(args, "--chunk-ms", std::to_string(spec->default_chunk_ms))));
    const auto gate_cfg = SpeechGateConfig::from_preset(parse_gate(get_arg(args, "--gate", quality ? "daily" : verify ? "strict" : "off")));

    // Warm up 1 s before measuring timings
    std::vector<float> warm_out;
    std::vector<double> warm_ms;
    const size_t warm_n = std::min<size_t>(rate, audio.size());
    (void)AudioPipeline::process_offline(*ext, profile, std::span<const float>(audio.data(), warm_n),
                                         chunk_ms * spec->samples_per_ms(), gate_cfg, has_flag(args, "--hpf"), warm_out, warm_ms, err);

    std::vector<float> isolated;
    std::vector<double> costs;
    if (!AudioPipeline::process_offline(*ext, profile, audio, chunk_ms * spec->samples_per_ms(), gate_cfg,
                                        quality || has_flag(args, "--hpf"), isolated, costs, err,
                                        quality || has_flag(args, "--keyboard"), quality || has_flag(args, "--clarity"))) {
        std::cerr << "ERROR: " << err << "\n";
        return 1;
    }
    std::vector<float> extended;
    std::span<const float> result = isolated;
    if (quality && spec->key == "voxlock") {
        WidebandVoice wide;
        const size_t valid = isolated.size() * WidebandVoice::factor;
        isolated.resize(isolated.size() + WidebandVoice::delay / WidebandVoice::factor, 0.0f);
        extended.resize(isolated.size()*WidebandVoice::factor);
        wide.process(isolated, extended, true);
        result = std::span<const float>(extended).subspan(WidebandVoice::delay, valid);
    }
    if (!write_wav_mono_float(out_wav, quality ? 48000 : rate, result, err)) {
        std::cerr << "ERROR: " << err << "\n";
        return 1;
    }

    std::sort(costs.begin(), costs.end());
    auto pct = [&](double p) {
        if (costs.empty()) return 0.0;
        const size_t idx = std::min(costs.size() - 1, static_cast<size_t>((p / 100.0) * (costs.size() - 1)));
        return costs[idx];
    };
    double total_ms = 0.0;
    size_t over = 0;
    for (double v : costs) {
        total_ms += v;
        if (v > static_cast<double>(chunk_ms)) ++over;
    }
    const double dur_s = static_cast<double>(audio.size()) / rate;
    std::cout << std::fixed << std::setprecision(3)
              << "Replay complete: " << out_wav << "\n"
              << "  Model     : " << spec->model_id << " (chunk=" << chunk_ms << " ms, 1-thread CPU)\n"
              << "  Duration  : " << dur_s << " s (" << costs.size() << " blocks)\n"
              << "  Wall RTF  : " << (total_ms / (1000.0 * dur_s)) << "\n"
              << "  Block ms  : P50=" << pct(50) << "  P95=" << pct(95)
              << "  P99=" << pct(99) << "  Max=" << pct(100) << "  Over=" << over << "/" << costs.size() << "\n";
    return 0;
}

int cmd_diagnose(const std::vector<std::string>& args) {
    if (!has_flag(args, "--local-only")) {
        std::cerr << "ERROR: Must pass --local-only after closing games/voice clients reading the virtual mic.\n";
        return 1;
    }

    std::vector<win::AudioEndpointInfo> eps;
    std::string err;
    if (!win::enumerate_audio_endpoints(eps, err)) {
        std::cerr << "ERROR: " << err << "\n";
        return 1;
    }

    const std::string raw_arg = get_arg(args, "--raw-id");
    const std::string rend_arg = get_arg(args, "--cable-render-id");
    const std::string cap_arg = get_arg(args, "--cable-capture-id");
    const auto* rend_ep = win::find_endpoint(eps, rend_arg, win::AudioFlow::Render);
    const auto* cap_ep = win::find_endpoint(eps, cap_arg, win::AudioFlow::Capture);
    if (rend_arg.empty()) rend_ep = win::preferred_virtual_endpoint(eps, win::AudioFlow::Render,
        cap_ep ? win::virtual_route(*cap_ep) : win::VirtualRoute::None);
    if (cap_arg.empty() && rend_ep)
        cap_ep = win::preferred_virtual_endpoint(eps, win::AudioFlow::Capture, win::virtual_route(*rend_ep));
    if (!rend_ep || !cap_ep || win::virtual_route(*rend_ep) != win::virtual_route(*cap_ep) ||
        win::virtual_route(*rend_ep) == win::VirtualRoute::None) {
        std::cerr << "ERROR: Choose a matching OnlyMe, VB-CABLE or VAC Line 1 pair. Run onlyme devices.\n";
        return 1;
    }

    win::DiagnoseConfig dcfg{};
    dcfg.local_only_confirmed = true;
    dcfg.cable_render_id = rend_ep->wide_id;
    dcfg.cable_capture_id = cap_ep->wide_id;
    dcfg.use_synthetic_probe = has_flag(args, "--synthetic-probe");
    dcfg.probe_wav_path = get_arg(args, "--probe-wav");
    if (!dcfg.use_synthetic_probe && dcfg.probe_wav_path.empty()) {
        const auto* raw_ep = win::find_endpoint(eps, raw_arg, win::AudioFlow::Capture);
        if (!raw_ep || win::virtual_route(*raw_ep) != win::VirtualRoute::None) {
            std::cerr << "ERROR: Physical capture endpoint not found: " << raw_arg
                      << " (or use --synthetic-probe / --probe-wav).\n";
            return 1;
        }
        dcfg.raw_capture_id = raw_ep->wide_id;
    }

    const std::string mode_str = get_arg(args, "--mode", "B");
    if (mode_str == "C" || mode_str == "c") dcfg.mode = win::DiagnoseMode::ResampleIdentityC;
    else if (mode_str == "D" || mode_str == "d") dcfg.mode = win::DiagnoseMode::FullModelD;
    else dcfg.mode = win::DiagnoseMode::EmptyRouteB;

    dcfg.duration_seconds = static_cast<uint32_t>(std::stoul(get_arg(args, "--seconds", "12")));
    dcfg.requested_period_ms = std::stod(get_arg(args, "--period-ms", "5.0"));
    dcfg.use_default_period = has_flag(args, "--default-period");
    dcfg.output_dir = get_arg(args, "--out", "runs_diag");
    dcfg.gate_preset = parse_gate(get_arg(args, "--gate", "off"));
    dcfg.worker_affinity = parse_affinity(get_arg(args, "--affinity", "default"));

    std::unique_ptr<TargetExtractor> ext_d;
    EnrolledProfile prof_d;
    const EnrolledProfile* prof_ptr = nullptr;
    if (dcfg.mode == win::DiagnoseMode::FullModelD) {
        const std::string model_key = get_arg(args, "--model", "agent10");
        const std::filesystem::path cache_root = get_arg(args, "--cache", "models_cache");
        const auto* spec = models::find_model_spec(model_key);
        if (!spec) {
            std::cerr << "ERROR: Unknown model " << model_key << "\n";
            return 1;
        }
        const uint32_t chunk_ms = static_cast<uint32_t>(std::stoul(
            get_arg(args, "--chunk-ms", std::to_string(spec->default_chunk_ms))));
        dcfg.model_block_samples = chunk_ms * spec->samples_per_ms();

        ext_d = create_extractor(spec->key, cache_root, 1, err);
        if (!ext_d) {
            std::cerr << "ERROR: " << err << "\n";
            return 1;
        }
        const std::string p_arg = get_arg(args, "--profile");
        const auto prof_path = p_arg.empty()
                                   ? ProfileStore::profile_path_for(ProfileStore::default_profile_dir(), spec->model_id)
                                   : std::filesystem::path(p_arg);
        if (!ProfileStore::load_encrypted(prof_path, spec->model_id, spec->primary_sha256, prof_d, err)) {
            std::cerr << "ERROR: " << err << "\n";
            return 1;
        }
        prof_ptr = &prof_d;
    }

    std::cout << "Starting local-only diagnostic Mode " << mode_str << " for " << dcfg.duration_seconds
              << " s -> " << dcfg.output_dir.string() << "\n"
              << "  CABLE Render : " << rend_ep->friendly_name << "\n"
              << "  CABLE Capture: " << cap_ep->friendly_name << "\n"
              << std::flush;

    const auto res = win::run_diagnostic_capture(dcfg, std::move(ext_d), prof_ptr);
    if (!res.ok) {
        std::cerr << "ERROR: " << res.error << "\n";
        return 1;
    }

    std::cout << std::fixed << std::setprecision(2)
              << "Diagnostic capture finished!\n"
              << "  Raw stream    : " << res.raw_info.sample_rate << " Hz, period=" << res.raw_info.actual_period_ms
              << " ms, packets=" << res.raw_packets << " (" << res.raw_info.note << ")\n"
              << "  CABLE Render  : " << res.render_info.sample_rate << " Hz, period=" << res.render_info.actual_period_ms
              << " ms, buf=" << res.render_info.buffer_frames << " frames (" << res.render_info.note << ")\n"
              << "  CABLE Capture : " << res.wet_info.sample_rate << " Hz, period=" << res.wet_info.actual_period_ms
              << " ms, packets=" << res.wet_packets << " (" << res.wet_info.note << ")\n"
              << "  Files written : " << res.raw_wav.string() << ", " << res.wet_wav.string() << "\n"
              << "  Next step     : python output/OnlyMe/bench/latency.py --raw \"" << res.raw_wav.string()
              << "\" \"" << res.raw_csv.string() << "\" --virtual \"" << res.wet_wav.string()
              << "\" \"" << res.wet_csv.string() << "\" --out \"" << (dcfg.output_dir / "audit").string() << "\"\n";
    return 0;
}

int cmd_run(const std::vector<std::string>& args) {
    SetConsoleCtrlHandler(console_ctrl_handler, TRUE);
    g_stop_requested.store(false);

    std::vector<win::AudioEndpointInfo> eps;
    std::string err;
    if (!win::enumerate_audio_endpoints(eps, err)) {
        std::cerr << "ERROR: " << err << "\n";
        return 1;
    }

    const std::string mic_arg = get_arg(args, "--mic-id");
    const std::string cable_arg = get_arg(args, "--cable-render-id");
    const std::string model_key = get_arg(args, "--model", "agent10");
    const std::filesystem::path cache_root = get_arg(args, "--cache", "models_cache");

    const auto* mic_ep = mic_arg.empty() ? nullptr : win::find_endpoint(eps, mic_arg, win::AudioFlow::Capture);
    if (mic_arg.empty()) {
        for (const auto& e : eps) {
            if (e.flow == win::AudioFlow::Capture && e.is_default_console &&
                win::virtual_route(e) == win::VirtualRoute::None) {
                mic_ep = &e;
                break;
            }
        }
    }
    const auto* cable_ep = cable_arg.empty() ? win::preferred_virtual_endpoint(eps, win::AudioFlow::Render)
                                            : win::find_endpoint(eps, cable_arg, win::AudioFlow::Render);
    if (!mic_ep || !cable_ep) {
        std::cerr << "ERROR: Missing physical mic or virtual pair. Run `onlyme devices`.\n";
        return 1;
    }
    if (win::virtual_route(*mic_ep) != win::VirtualRoute::None) {
        std::cerr << "ERROR: Refusing to capture from a virtual mic (loopback risk).\n";
        return 1;
    }

    const auto* spec = models::find_model_spec(model_key);
    if (!spec) {
        std::cerr << "ERROR: Unknown model " << model_key << "\n";
        return 1;
    }

    const std::string p_arg = get_arg(args, "--profile");
    const auto prof_path = p_arg.empty()
                               ? ProfileStore::profile_path_for(ProfileStore::default_profile_dir(), spec->model_id)
                               : std::filesystem::path(p_arg);

    EnrolledProfile profile;
    const bool has_profile = ProfileStore::load_encrypted(prof_path, spec->model_id, spec->primary_sha256, profile, err);
    if (!has_profile) {
        std::cerr << "WARNING: " << err << "\n"
                  << "Starting in MUTED_UNENROLLED safety mode (digital zeros only). Run `onlyme enroll` first.\n";
    }

    if (spec->key == "vox48" && mic_ep->mix_sample_rate < spec->sample_rate) {
        std::cerr << "Native 48 kHz requires a 48 kHz or higher capture format.\n";
        return 1;
    }
    const bool quality = has_flag(args, "--quality");
    auto ext = create_extractor(spec->key, cache_root, 1, err, quality || has_flag(args, "--verify-speaker"), true, quality);
    if (!ext) {
        std::cerr << "ERROR: " << err << "\n";
        return 1;
    }

    const uint32_t chunk_ms = static_cast<uint32_t>(std::stoul(
        get_arg(args, "--chunk-ms", std::to_string(spec->default_chunk_ms))));
    const double period_ms = std::stod(get_arg(args, "--period-ms", "5.0"));

    // Start render and capture streams to obtain exact negotiated rates
    AudioPipeline pipeline;
    PipelineConfig pcfg{};
    pcfg.capture_sample_rate = mic_ep->mix_sample_rate ? mic_ep->mix_sample_rate : 48000;
    pcfg.render_sample_rate = cable_ep->mix_sample_rate ? cable_ep->mix_sample_rate : 48000;
    pcfg.model_block_samples = chunk_ms * spec->samples_per_ms();
    pcfg.enable_highpass = quality || has_flag(args, "--hpf");
    pcfg.enable_voice_clarity = quality || has_flag(args, "--clarity");
    pcfg.gate = SpeechGateConfig::from_preset(parse_gate(get_arg(args, "--gate",
        !quality && has_flag(args, "--verify-speaker") ? "strict" : "daily")));
    pcfg.worker_affinity = parse_affinity(get_arg(args, "--affinity", spec->key == "vox48" ? "pcore" : "default"));
    pcfg.allow_diagnostic_passthrough = false;

    if (!pipeline.initialize(pcfg, std::move(ext), has_profile ? &profile : nullptr, err)) {
        std::cerr << "ERROR: Pipeline init failed: " << err << "\n";
        return 1;
    }

    pipeline.start();

    win::WasapiRenderStream render;
    win::WasapiCaptureStream capture;
    win::StreamNegotiatedInfo rend_info{}, cap_info{};

    win::StreamOpenConfig rcfg{cable_ep->wide_id, period_ms, false, 0};
    win::StreamOpenConfig ccfg{mic_ep->wide_id, period_ms, false, 0};

    if (!render.start(
            rcfg,
            [&](std::span<float> out) { pipeline.on_render_pull(out); },
            [&](const std::string& reason) { pipeline.notify_device_fault(reason); },
            rend_info,
            err)) {
        std::cerr << "ERROR: Failed to start virtual render: " << err << "\n";
        pipeline.stop();
        return 1;
    }
    if (!capture.start(
            ccfg,
            [&](std::span<const float> mono, int64_t, int64_t, uint32_t flags) {
                pipeline.on_capture_samples(mono, flags);
            },
            [&](const std::string& reason) { pipeline.notify_device_fault(reason); },
            cap_info,
            err)) {
        std::cerr << "ERROR: Failed to start mic capture: " << err << "\n";
        render.stop();
        pipeline.stop();
        return 1;
    }

    std::cout << "OnlyMe running (Ctrl+C to stop):\n"
              << "  Physical Mic : " << mic_ep->friendly_name << " (" << cap_info.sample_rate
              << " Hz, period=" << cap_info.actual_period_ms << " ms)\n"
              << "  Virtual Out  : " << cable_ep->friendly_name << " (" << rend_info.sample_rate
              << " Hz, period=" << rend_info.actual_period_ms << " ms)\n"
              << "  Model        : " << spec->model_id << " (chunk=" << chunk_ms << " ms, CPU 1-thread)\n"
              << "  Game Setting : Select " << win::virtual_mic_label(*cable_ep) << " as mic in games/Discord.\n\n";

    while (!g_stop_requested.load(std::memory_order_acquire)) {
        std::this_thread::sleep_for(std::chrono::seconds(2));
        const auto m = pipeline.snapshot_metrics();
        std::cout << std::fixed << std::setprecision(2)
                  << "[" << isolation_status_str(m.status) << "] "
                  << "P50=" << m.block_p50_ms << "ms P99=" << m.block_p99_ms << "ms "
                  << "CPU=" << m.process_cpu_cores << "c "
                  << "RAM=" << (m.private_working_set_bytes / (1024.0 * 1024.0)) << "MiB "
                  << "drift=" << m.drift_ppm << "ppm "
                  << "underrun=" << m.render_underruns << " overrun=" << m.capture_overruns
                  << " prob=" << m.last_enrolled_prob << " gate=" << m.last_gate_gain << "\n"
                  << std::flush;
    }

    std::cout << "\nStopping cleanly...\n";
    capture.stop();
    render.stop();
    pipeline.stop();
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    SetConsoleOutputCP(CP_UTF8);
    if (argc < 2) {
        print_usage();
        return 0;
    }
    std::string cmd = argv[1];
    std::vector<std::string> args;
    for (int i = 2; i < argc; ++i) args.emplace_back(argv[i]);

    if ((has_flag(args, "--verify-speaker") || has_flag(args, "--quality")) &&
        ((cmd != "run" && cmd != "replay") || get_arg(args, "--gate") == "off")) {
        std::cerr << "--verify-speaker requires run or replay with the speech gate enabled.\n";
        return 1;
    }

    if (const auto* model = models::find_model_spec(get_arg(args, "--model"));
        model && model->key == "vox48" && has_flag(args, "--chunk-ms") &&
        get_arg(args, "--chunk-ms") != "8") {
        std::cerr << "Native 48 kHz uses 8 ms hops.\n";
        return 1;
    }
    if (cmd == "devices") return cmd_devices(args);
    if (cmd == "enroll") return cmd_enroll(args);
    if (cmd == "variant") return cmd_variant(args);
    if (cmd == "delete-profile") return cmd_delete_profile(args);
    if (cmd == "replay") return cmd_replay(args);
    if (cmd == "diagnose") return cmd_diagnose(args);
    if (cmd == "run") return cmd_run(args);

    print_usage();
    return 1;
}
