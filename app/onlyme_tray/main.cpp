#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <commctrl.h>
#include <commdlg.h>
#include <shellapi.h>
#include <mmsystem.h>

#include "resource.h"

#include "onlyme/dsp_utils.hpp"
#include "onlyme/pipeline.hpp"
#include "onlyme/profile_store.hpp"
#include "onlyme/resampler.hpp"
#include "onlyme/wav_io.hpp"
#include "onlyme/models/model_manifest.hpp"
#include "onlyme/models/scicom_extractor.hpp"
#include "onlyme/models/voxlock_extractor.hpp"
#include "onlyme/models/native48_extractor.hpp"
#include "onlyme/win/wasapi_devices.hpp"
#include "onlyme/win/cpu_sets.hpp"
#include "onlyme/win/wasapi_stream.hpp"

#include <atomic>
#include <bit>
#include <chrono>
#include <filesystem>
#include <iomanip>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

using namespace onlyme;

namespace {

constexpr UINT kWmTrayIcon = WM_APP + 1;
constexpr UINT kShowPanel = WM_APP + 2;
constexpr UINT kEnrollmentComplete = WM_APP + 3;
#ifdef ONLYME_PUBLIC_BUILD
constexpr wchar_t kTitle[] = L"只传我 OnlyMe · 便携版";
#else
constexpr wchar_t kTitle[] = L"只传我 OnlyMe · 多声纹版";
#endif
constexpr const wchar_t* variant_names[] = {L"轻声", L"升调", L"降调", L"激动报点"};
static_assert(std::size(variant_names) == models::SpeakerVerifier::variant_count);
constexpr UINT kTimerStats = 1001;
constexpr int kHotkeyMute = 2001;

enum ControlIds {
    ID_CB_MIC = 101,
    ID_CB_CABLE = 102,
    ID_CB_MODEL = 103,
    ID_CB_GATE = 104,
    ID_CB_AFFINITY = 105,
    ID_BTN_REFRESH = 106,
    ID_BTN_ENROLL_REC = 107,
    ID_BTN_ENROLL_WAV = 108,
    ID_BTN_DELETE_PROF = 109,
    ID_BTN_START_STOP = 110,
    ID_BTN_MUTE = 111,
    ID_BTN_AB_CAPTURE = 112,
    ID_BTN_HIDE_TRAY = 113,
    ID_LBL_STATUS = 114,
    ID_LBL_STATS = 115,
    ID_LBL_PROFILE = 116,
    ID_CHK_CLARITY = 117,
    ID_CHK_KEYBOARD = 118,
    ID_LBL_RECORDING = 119,
    ID_PLAY_RAW = 120,
    ID_PLAY_WET = 121,
    ID_RECORDINGS = 122,
    ID_PLAY_STOP = 123,
    ID_CHK_QUALITY = 124,
    ID_NATIVE_INFO = 125,
    ID_CB_VARIANT = 126,
    ID_REC_VARIANT = 127,
    ID_IMPORT_VARIANT = 128,
    ID_REMOVE_VARIANT = 129,
    ID_ROUTE_HELP = 130,
    ID_TRAY_SHOW = 201,
    ID_TRAY_MUTE = 202,
    ID_TRAY_EXIT = 203
};

struct AppState {
    HWND hwnd = nullptr;
    HFONT font = nullptr;
    HFONT font_bold = nullptr;
    HICON icon_big = nullptr;
    HICON icon_small = nullptr;
    NOTIFYICONDATAW nid{};
    bool tray_added = false;
    bool visible = true;

    std::filesystem::path cache_root;
    std::vector<win::AudioEndpointInfo> capture_eps;
    std::vector<win::AudioEndpointInfo> render_eps;

    AudioPipeline pipeline;
    win::WasapiCaptureStream capture;
    win::WasapiRenderStream render;
    std::atomic<bool> engine_running{false};
    std::atomic<bool> enrolling{false};
    std::mutex enrollment_mutex;
    std::string enrollment_message;
    bool enrollment_ok = false;
    bool recording = false;
    bool recording_only = false;
    uint32_t variants = 0;
    bool main_ready = false;
    uint64_t resync_at_start = 0;
    std::filesystem::path take_dir, last_take;
    std::string active_model_key = "agent10";
    std::string last_message = "选择物理麦克风和虚拟麦写端。未安装虚拟声卡时也可以在本地录音。";
};

AppState g_app;

std::filesystem::path locate_models_cache() {
    wchar_t exe_path[MAX_PATH]{};
    GetModuleFileNameW(nullptr, exe_path, MAX_PATH);
    std::filesystem::path cur = std::filesystem::path(exe_path).parent_path();
#ifdef ONLYME_PUBLIC_BUILD
    return cur / "models_cache";
#else
    for (int i = 0; i < 5; ++i) {
        if (std::filesystem::is_directory(cur / "models_cache")) return cur / "models_cache";
        if (!cur.has_parent_path()) break;
        cur = cur.parent_path();
    }
    return std::filesystem::current_path() / "models_cache";
#endif
}

std::string selected_model_key() {
#ifdef ONLYME_PUBLIC_BUILD
    return "voxlock";
#else
    const int idx = static_cast<int>(SendDlgItemMessageW(g_app.hwnd, ID_CB_MODEL, CB_GETCURSEL, 0, 0));
    if (idx == 3) return "vox48";
    if (idx == 1) return "voxlock";
    if (idx == 2) return "sc10";
    return "agent10";
#endif
}

GatePreset selected_gate_preset() {
    const int idx = static_cast<int>(SendDlgItemMessageW(g_app.hwnd, ID_CB_GATE, CB_GETCURSEL, 0, 0));
    if (idx == 1) return GatePreset::Strict;
    if (idx == 2) return GatePreset::AntiMosquito;
    if (idx == 3) return GatePreset::Off;
    return GatePreset::Daily;
}

bool is_clarity_checked() {
    return IsDlgButtonChecked(g_app.hwnd, ID_CHK_CLARITY) == BST_CHECKED;
}

bool is_keyboard_checked() {
    return IsDlgButtonChecked(g_app.hwnd, ID_CHK_KEYBOARD) == BST_CHECKED;
}

CpuAffinityMode selected_affinity() {
    const int idx = static_cast<int>(SendDlgItemMessageW(g_app.hwnd, ID_CB_AFFINITY, CB_GETCURSEL, 0, 0));
    if (idx == 1) return CpuAffinityMode::PerformanceCore;
    if (idx == 2) return CpuAffinityMode::EfficiencyCore;
    if (idx == 3) return CpuAffinityMode::Game;
    return CpuAffinityMode::SystemDefault;
}

int selected_variant() {
    return static_cast<int>(SendDlgItemMessageW(g_app.hwnd, ID_CB_VARIANT, CB_GETCURSEL, 0, 0));
}

void update_variant_controls() {
    const int slot = selected_variant();
    const bool available = g_app.main_ready && !g_app.recording && !g_app.enrolling.load();
    const bool filled = slot >= 0 && (g_app.variants & (1u << slot)) != 0;
    for (int id : {ID_CB_VARIANT, ID_REC_VARIANT, ID_IMPORT_VARIANT})
        EnableWindow(GetDlgItem(g_app.hwnd, id), available);
    EnableWindow(GetDlgItem(g_app.hwnd, ID_REMOVE_VARIANT), available && filled);
    SetDlgItemTextW(g_app.hwnd, ID_REC_VARIANT, filled ? L"重录 8 秒" : L"补录 8 秒");
}

void update_profile_label() {
    if (g_app.enrolling.load()) return;
    const std::string key = selected_model_key();
    const auto* spec = models::find_model_spec(key);
    if (!spec) return;
    const auto p = ProfileStore::profile_path_for(ProfileStore::default_profile_dir(), spec->model_id);
    std::wstring text;
    uint32_t mask = 0;
    g_app.main_ready = false;
    if (std::filesystem::is_regular_file(p)) {
        if (spec->supports_verification()) {
            // Do not decrypt a 10 MB profile on every stats timer tick.
            static std::filesystem::file_time_type last_read{};
            static uint32_t samples = 0;
            static uint32_t cached_mask = 0;
            static std::string cached_id;
            std::error_code ec;
            const auto modified = std::filesystem::last_write_time(p, ec);
            if (!ec && (modified != last_read || cached_id != spec->model_id) && !g_app.enrolling.load()) {
                cached_id = spec->model_id;
                EnrolledProfile profile;
                std::string err;
                const bool loaded = ProfileStore::load_encrypted(p, spec->model_id, spec->primary_sha256, profile, err);
                samples = loaded ? models::SpeakerVerifier::reference_samples(profile) : 0;
                cached_mask = loaded ? models::SpeakerVerifier::variant_mask(profile) : 0;
                last_read = modified;
            }
            std::wostringstream label;
            if (samples) {
                g_app.main_ready = true;
                mask = cached_mask;
                label << L"主声纹已注册 · 分离 3 秒 · 复核 " << std::fixed << std::setprecision(2)
                      << samples/16000.0 << L" 秒 · 本人补录 " << std::popcount(mask) << L"/4";
            } else if (!g_app.enrolling.load()) {
                label << L"声纹档案读取失败，请重新注册。";
            }
            text = label.str();
        } else {
            text = L"声纹档案：✅ 已注册 (DPAPI 加密绑定 " + win::utf8_to_wide(spec->model_id) + L")";
        }
    } else {
        text = key == "vox48" ? L"原生 48 kHz 需单独注册 · 请录制 20 秒主声纹或导入 48 kHz 单人 WAV"
                               : L"声纹档案：❌ 未注册（启动时保持静音，请先录制 20 秒或导入 WAV）";
    }
    const int selected = selected_variant();
    if (selected < 0 || g_app.variants != mask) {
        g_app.variants = mask;
        HWND combo = GetDlgItem(g_app.hwnd, ID_CB_VARIANT);
        SendMessageW(combo, CB_RESETCONTENT, 0, 0);
        for (size_t i = 0; i < std::size(variant_names); ++i) {
            std::wstring name = variant_names[i];
            name += (mask & (1u << i)) ? L" · 已录" : L" · 待录";
            SendMessageW(combo, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(name.c_str()));
        }
        SendMessageW(combo, CB_SETCURSEL, selected < 0 ? 0 : selected, 0);
    }
    update_variant_controls();
    SetDlgItemTextW(g_app.hwnd, ID_LBL_PROFILE, text.c_str());
}

void refresh_devices() {
    std::vector<win::AudioEndpointInfo> all;
    std::string err;
    win::enumerate_audio_endpoints(all, err);

    g_app.capture_eps.clear();
    g_app.render_eps.clear();
    SendDlgItemMessageW(g_app.hwnd, ID_CB_MIC, CB_RESETCONTENT, 0, 0);
    SendDlgItemMessageW(g_app.hwnd, ID_CB_CABLE, CB_RESETCONTENT, 0, 0);

    int default_mic_idx = 0;
    int default_cable_idx = -1;
    const auto* preferred = win::preferred_virtual_endpoint(all, win::AudioFlow::Render, win::VirtualRoute::VbCable);
    if (!preferred) preferred = win::preferred_virtual_endpoint(all, win::AudioFlow::Render, win::VirtualRoute::VacLine1);
#ifndef ONLYME_PUBLIC_BUILD
    if (!preferred) preferred = win::preferred_virtual_endpoint(all, win::AudioFlow::Render, win::VirtualRoute::OnlyMe);
#endif

    for (const auto& ep : all) {
        if (ep.flow == win::AudioFlow::Capture) {
            if (win::virtual_route(ep) != win::VirtualRoute::None) continue;
            const int idx = static_cast<int>(g_app.capture_eps.size());
            g_app.capture_eps.push_back(ep);
            std::wstring label = win::utf8_to_wide(ep.friendly_name);
            if (ep.is_default_console) label += L" [默认]";
            SendDlgItemMessageW(g_app.hwnd, ID_CB_MIC, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(label.c_str()));
            if (ep.friendly_name.find("DGM20") != std::string::npos || ep.friendly_name.find("DM20") != std::string::npos) {
                default_mic_idx = idx;
            } else if (ep.is_default_console && default_mic_idx == 0) {
                default_mic_idx = idx;
            }
        } else {
            const auto route = win::virtual_route(ep);
            if (route == win::VirtualRoute::None) continue;
#ifdef ONLYME_PUBLIC_BUILD
            if (route == win::VirtualRoute::OnlyMe) continue;
#endif
            if (!win::preferred_virtual_endpoint(all, win::AudioFlow::Capture, route)) continue;
            const int idx = static_cast<int>(g_app.render_eps.size());
            g_app.render_eps.push_back(ep);
            std::wstring label = win::utf8_to_wide(ep.friendly_name);
            SendDlgItemMessageW(g_app.hwnd, ID_CB_CABLE, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(label.c_str()));
            if (preferred && ep.id == preferred->id) {
                default_cable_idx = idx;
            }
        }
    }

    if (!g_app.capture_eps.empty()) {
        SendDlgItemMessageW(g_app.hwnd, ID_CB_MIC, CB_SETCURSEL, default_mic_idx, 0);
    }
    if (preferred && default_cable_idx >= 0) {
        SendDlgItemMessageW(g_app.hwnd, ID_CB_CABLE, CB_SETCURSEL, default_cable_idx, 0);
        g_app.last_message = std::string("在游戏或语音软件中选择麦克风 ") + win::virtual_mic_label(*preferred);
    } else {
        g_app.last_message = "未找到完整虚拟声卡。点「安装指引」查看官方安装方法。可先做本地对比录音。";
    }
}

void show_route_help() {
    const auto answer = MessageBoxW(g_app.hwnd,
        L"已有 VB-CABLE 时，在 OnlyMe 选 CABLE Input，游戏麦克风选 CABLE Output。\n"
        L"已有 Virtual Audio Cable 时，两边都选 Line 1 (Virtual Audio Cable)。\n\n"
        L"没有虚拟声卡时，可从 VB-Audio 官网下载 VB-CABLE，阅读许可后由管理员安装。"
        L"按安装器提示重启，再点「刷新」。系统播放设备请继续用耳机。\n\n"
        L"现在打开 VB-Audio 官方下载页吗？不会自动安装。",
        L"虚拟声卡安装指引", MB_YESNO | MB_DEFBUTTON2 | MB_ICONINFORMATION);
    if (answer == IDYES && reinterpret_cast<INT_PTR>(ShellExecuteW(g_app.hwnd, L"open",
        L"https://vb-audio.com/Cable/", nullptr, nullptr, SW_SHOWNORMAL)) <= 32)
        MessageBoxW(g_app.hwnd, L"请用浏览器访问 https://vb-audio.com/Cable/", L"OnlyMe", MB_ICONINFORMATION);
}

void update_quality_control() {
    const auto key = selected_model_key();
    const auto box = GetDlgItem(g_app.hwnd, ID_CHK_QUALITY);
    ShowWindow(box, key == "voxlock" ? SW_SHOW : SW_HIDE);
    EnableWindow(box, key == "voxlock" && !g_app.engine_running.load());
    SetDlgItemTextW(g_app.hwnd, ID_NATIVE_INFO,
        key == "vox48" ? L"原生 48 kHz 分离 · 请用 48 kHz 麦克风和虚拟线缆 · 仅限非商用" :
                         L"此模型以 16 kHz 处理，切换到 VoxDesk 可使用原生 48 kHz。");
    ShowWindow(GetDlgItem(g_app.hwnd, ID_NATIVE_INFO), key == "voxlock" ? SW_HIDE : SW_SHOW);
}

void stop_engine() {
    if (!g_app.engine_running.exchange(false)) return;
    g_app.capture.stop();
    g_app.render.stop();
    g_app.pipeline.stop();
    g_app.recording_only = false;
    EnableWindow(GetDlgItem(g_app.hwnd, ID_BTN_START_STOP), TRUE);
    for (int id : {ID_CB_MODEL, ID_CB_MIC, ID_CB_CABLE, ID_BTN_REFRESH, ID_CB_AFFINITY})
        EnableWindow(GetDlgItem(g_app.hwnd, id), TRUE);
    update_quality_control();
    SetDlgItemTextW(g_app.hwnd, ID_BTN_START_STOP, L"启动虚拟麦隔离");
    SetDlgItemTextW(g_app.hwnd, ID_BTN_MUTE, L"静音 (Ctrl+Alt+M)");
    g_app.last_message = "已停止。游戏中的虚拟麦输入当前无信号。";
}

bool start_engine(bool local_only = false) {
    if (g_app.engine_running.load()) return true;
    const int mic_idx = static_cast<int>(SendDlgItemMessageW(g_app.hwnd, ID_CB_MIC, CB_GETCURSEL, 0, 0));
    const int cab_idx = static_cast<int>(SendDlgItemMessageW(g_app.hwnd, ID_CB_CABLE, CB_GETCURSEL, 0, 0));
    if (mic_idx < 0 || mic_idx >= static_cast<int>(g_app.capture_eps.size()) ||
        (!local_only && (cab_idx < 0 || cab_idx >= static_cast<int>(g_app.render_eps.size())))) {
        if (!local_only && cab_idx < 0) show_route_help();
        else MessageBoxW(g_app.hwnd, L"请先选择可用的物理麦克风。", L"OnlyMe", MB_ICONWARNING);
        return false;
    }

    const auto& mic_ep = g_app.capture_eps[mic_idx];
    const auto* cab_ep = local_only ? nullptr : &g_app.render_eps[cab_idx];
    const std::string key = selected_model_key();
    const auto* spec = models::find_model_spec(key);
    if (!spec) return false;

    std::string err;
    std::unique_ptr<TargetExtractor> ext;
    if (spec->key == "vox48") {
        if (mic_ep.mix_sample_rate < 48000) {
            MessageBoxW(g_app.hwnd, L"请将麦克风格式设为 48 kHz 或更高，再刷新设备。", L"原生 48 kHz", MB_ICONWARNING);
            return false;
        }
        auto native = std::make_unique<models::Native48Extractor>();
        if (!native->load_from_cache(g_app.cache_root, true, true, err)) {
            MessageBoxW(g_app.hwnd, win::utf8_to_wide(err).c_str(), L"原生 48 kHz 加载失败", MB_ICONERROR);
            return false;
        }
        ext = std::move(native);
    } else if (spec->key == "voxlock") {
        auto v = std::make_unique<models::VoxLockExtractor>();
        const bool quality = IsDlgButtonChecked(g_app.hwnd, ID_CHK_QUALITY) == BST_CHECKED;
        if (!v->load_from_cache(g_app.cache_root, 1, err, true, true, quality)) {
            MessageBoxW(g_app.hwnd, win::utf8_to_wide(err).c_str(), L"模型加载失败", MB_ICONERROR);
            return false;
        }
        ext = std::move(v);
    } else {
        auto s = std::make_unique<models::ScicomExtractor>(spec->key);
        if (!s->load_from_cache(g_app.cache_root, 1, err)) {
            MessageBoxW(g_app.hwnd, win::utf8_to_wide(err).c_str(), L"模型加载失败", MB_ICONERROR);
            return false;
        }
        ext = std::move(s);
    }

    EnrolledProfile profile;
    const auto prof_path = ProfileStore::profile_path_for(ProfileStore::default_profile_dir(), spec->model_id);
    const bool has_prof = ProfileStore::load_encrypted(prof_path, spec->model_id, spec->primary_sha256, profile, err);
    if (!has_prof) {
        MessageBoxW(g_app.hwnd, L"请先为当前模型注册本人声纹。不同采样率的声纹不能混用。", L"OnlyMe", MB_ICONINFORMATION);
        return false;
    }

    PipelineConfig pcfg{};
    pcfg.capture_sample_rate = mic_ep.mix_sample_rate ? mic_ep.mix_sample_rate : 48000;
    pcfg.local_recording_only = local_only;
    pcfg.render_sample_rate = cab_ep && cab_ep->mix_sample_rate ? cab_ep->mix_sample_rate : 48000;
    pcfg.model_block_samples = spec->default_chunk_ms * spec->samples_per_ms();
    pcfg.enable_highpass = is_clarity_checked();
    pcfg.enable_voice_clarity = is_clarity_checked();
    pcfg.enable_keyboard_suppressor = is_keyboard_checked();
    pcfg.gate = SpeechGateConfig::from_preset(selected_gate_preset());
    pcfg.worker_affinity = selected_affinity();
    pcfg.allow_diagnostic_passthrough = false;

    if (!g_app.pipeline.initialize(pcfg, std::move(ext), has_prof ? &profile : nullptr, err)) {
        MessageBoxW(g_app.hwnd, win::utf8_to_wide(err).c_str(), L"管线初始化失败", MB_ICONERROR);
        return false;
    }

    g_app.pipeline.start();

    win::StreamNegotiatedInfo rinfo{}, cinfo{};
    win::StreamOpenConfig rcfg{cab_ep ? cab_ep->wide_id : L"", 5.0, false, 0};
    win::StreamOpenConfig ccfg{mic_ep.wide_id, 5.0, false, 0};

    if (!local_only && !g_app.render.start(
            rcfg,
            [](std::span<float> out) { g_app.pipeline.on_render_pull(out); },
            [](const std::string& reason) { g_app.pipeline.notify_device_fault(reason); },
            rinfo,
            err)) {
        g_app.pipeline.stop();
        MessageBoxW(g_app.hwnd, win::utf8_to_wide("虚拟音频输出启动失败: " + err).c_str(), L"OnlyMe", MB_ICONERROR);
        return false;
    }
    if (!g_app.capture.start(
            ccfg,
            [](std::span<const float> mono, int64_t, int64_t, uint32_t flags) {
                g_app.pipeline.on_capture_samples(mono, flags);
            },
            [](const std::string& reason) { g_app.pipeline.notify_device_fault(reason); },
            cinfo,
            err)) {
        g_app.render.stop();
        g_app.pipeline.stop();
        MessageBoxW(g_app.hwnd, win::utf8_to_wide("麦克风采集失败: " + err).c_str(), L"OnlyMe", MB_ICONERROR);
        return false;
    }

    g_app.active_model_key = spec->key;
    g_app.recording_only = local_only;
    for (int id : {ID_CB_MODEL, ID_CB_MIC, ID_CB_CABLE, ID_BTN_REFRESH, ID_CB_AFFINITY, ID_CHK_QUALITY})
        EnableWindow(GetDlgItem(g_app.hwnd, id), FALSE);
    g_app.engine_running.store(true);
    EnableWindow(GetDlgItem(g_app.hwnd, ID_BTN_START_STOP), !local_only);
    SetDlgItemTextW(g_app.hwnd, ID_BTN_START_STOP, local_only ? L"虚拟麦未启动" : L"停止虚拟麦隔离");
    if (local_only) g_app.last_message = "本次仅在本地录制，不向虚拟线缆发送音频。";
    else g_app.last_message = std::string("游戏或语音软件的麦克风请选择 ") + win::virtual_mic_label(*cab_ep);
    return true;
}

std::filesystem::path recordings_root() {
#ifdef ONLYME_PUBLIC_BUILD
    return ProfileStore::default_profile_dir().parent_path() / L"recordings";
#else
    return g_app.cache_root.parent_path() / L"runs_ab";
#endif
}

void recording_controls() {
    const auto hwnd = g_app.hwnd;
    update_variant_controls();
    SetDlgItemTextW(hwnd, ID_BTN_AB_CAPTURE, g_app.recording ? L"停止并保存两份录音" : L"开始对比录音");
    for (int id : {ID_PLAY_RAW, ID_PLAY_WET, ID_PLAY_STOP})
        EnableWindow(GetDlgItem(hwnd, id), !g_app.recording && !g_app.last_take.empty());
    for (int id : {ID_BTN_ENROLL_REC, ID_BTN_ENROLL_WAV, ID_BTN_DELETE_PROF})
        EnableWindow(GetDlgItem(hwnd, id), !g_app.recording);
    if (g_app.tray_added) {
        wcscpy_s(g_app.nid.szTip, g_app.recording ? L"OnlyMe 正在录制原麦和处理后音频" : L"OnlyMe 只传我");
        Shell_NotifyIconW(NIM_MODIFY, &g_app.nid);
    }
}

void finish_recording(bool interrupted = false) {
    if (!g_app.recording) return;
    g_app.recording = false;
    std::string err;
    const bool saved = g_app.pipeline.finish_local_ab_capture(err);
    if (g_app.recording_only) stop_engine();
    if (saved) {
        g_app.last_take = g_app.take_dir;
        const auto ms = g_app.pipeline.ab_elapsed_ms();
        std::wostringstream msg;
        const bool gaps = g_app.pipeline.snapshot_metrics().resync_count != g_app.resync_at_start;
        msg << (interrupted ? L"录音中断，已保存 " : gaps ? L"录音已保存，期间发生重同步 · " : L"已保存两份 WAV · ")
            << std::fixed << std::setprecision(1) << static_cast<double>(ms)/1000.0
            << L" 秒 · " << g_app.last_take.filename().wstring();
        SetDlgItemTextW(g_app.hwnd, ID_LBL_RECORDING, msg.str().c_str());
    } else {
        SetDlgItemTextW(g_app.hwnd, ID_LBL_RECORDING, win::utf8_to_wide(err).c_str());
        g_app.last_take.clear();
    }
    recording_controls();
    if (!g_app.visible) KillTimer(g_app.hwnd, kTimerStats);
}

void toggle_recording() {
    if (g_app.recording) {
        finish_recording();
        return;
    }
    if (g_app.enrolling.load()) {
        MessageBoxW(g_app.hwnd, L"声纹注册结束后才能开始对比录音。", L"OnlyMe", MB_ICONINFORMATION);
        return;
    }
    PlaySoundW(nullptr, nullptr, 0);
    if (!g_app.engine_running.load() && g_app.pipeline.is_user_muted()) {
        // Starting a new local take does not unmute an existing virtual mic.
        g_app.pipeline.set_user_muted(false);
    }
    if (!g_app.engine_running.load() && !start_engine(true)) return;
    SYSTEMTIME t{};
    GetLocalTime(&t);
    wchar_t stamp[48]{};
    swprintf_s(stamp, L"%04u-%02u-%02u_%02u-%02u-%02u-%03u",
               t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond, t.wMilliseconds);
    g_app.take_dir = recordings_root() / stamp;
    g_app.resync_at_start = g_app.pipeline.snapshot_metrics().resync_count;
    std::string err;
    if (!g_app.pipeline.start_local_ab_capture(g_app.take_dir, 0, err)) {
        if (g_app.recording_only) stop_engine();
        MessageBoxW(g_app.hwnd, win::utf8_to_wide(err).c_str(), L"无法开始录音", MB_ICONWARNING);
        return;
    }
    g_app.recording = true;
    recording_controls();
    SetTimer(g_app.hwnd, kTimerStats, 500, nullptr);
}

void play_take(bool processed) {
    if (g_app.recording || g_app.last_take.empty()) return;
    const auto path = g_app.last_take / (processed ? AbRecorder::processed_file : AbRecorder::raw_file);
    if (!PlaySoundW(path.c_str(), nullptr, SND_FILENAME | SND_ASYNC | SND_NODEFAULT))
        MessageBoxW(g_app.hwnd, L"无法播放，请打开录音目录查看对应的 WAV 文件。", L"OnlyMe", MB_ICONWARNING);
}

void toggle_mute() {
    if (!g_app.engine_running.load()) return;
    if (g_app.recording_only) {
        finish_recording();
        return;
    }
    const bool next = !g_app.pipeline.is_user_muted();
    g_app.pipeline.set_user_muted(next);
    if (next && g_app.recording) finish_recording();
    SetDlgItemTextW(g_app.hwnd, ID_BTN_MUTE, next ? L"取消静音 (已静音)" : L"静音 (Ctrl+Alt+M)");
}

void set_enrollment_busy(bool busy) {
    g_app.enrolling.store(busy);
    for (int id : {ID_BTN_ENROLL_REC, ID_BTN_ENROLL_WAV, ID_BTN_DELETE_PROF, ID_BTN_AB_CAPTURE,
                   ID_BTN_START_STOP, ID_PLAY_RAW, ID_PLAY_WET})
        EnableWindow(GetDlgItem(g_app.hwnd, id), !busy);
    EnableWindow(GetDlgItem(g_app.hwnd, ID_CB_MODEL), !busy && !g_app.engine_running.load());
    if (busy) {
        PlaySoundW(nullptr, nullptr, 0);
        update_variant_controls();
    } else {
        recording_controls();
        update_profile_label();
    }
}

void post_enrollment(bool ok, const std::string& message) {
    std::lock_guard lock(g_app.enrollment_mutex);
    g_app.enrollment_ok = ok;
    g_app.enrollment_message = message.empty() ? "声纹操作未完成。" : message;
    PostMessageW(g_app.hwnd, kEnrollmentComplete, 0, 0);
}

bool confirm_enrollment(int slot) {
    if (g_app.enrolling.load() || g_app.recording) return false;
    if (slot < 0) {
        if (!g_app.variants) return true;
        return MessageBoxW(g_app.hwnd, L"重新注册主声纹会清除当前模型的所有补录。只想补充音调时，请使用下方补录按钮。继续重新注册吗？",
                           L"更换主声纹", MB_YESNO | MB_DEFBUTTON2 | MB_ICONWARNING) == IDYES;
    }
    if (!g_app.main_ready || static_cast<size_t>(slot) >= std::size(variant_names)) return false;
    if (!(g_app.variants & (1u << slot))) return true;
    const auto msg = std::wstring(L"成功后将替换「") + variant_names[slot] + L"」这组补录，其他组不变。继续吗？";
    return MessageBoxW(g_app.hwnd, msg.c_str(), L"替换补录", MB_YESNO | MB_DEFBUTTON2 | MB_ICONQUESTION) == IDYES;
}

// Run on a worker. All UI state changes are handled by kEnrollmentComplete.
void process_enrollment(std::vector<float> audio, const std::string& key, int slot, bool remove = false) {
    try {
        const auto* spec = models::find_model_spec(key);
        if (!spec) { post_enrollment(false, "模型不可用。"); return; }
        const auto path = ProfileStore::profile_path_for(ProfileStore::default_profile_dir(), spec->model_id);
        std::string err;
        std::vector<float> enroll_clip;
        EnrollmentClipCheck chk;
        EnrolledProfile prof;
        bool ok = false;
        if (slot >= 0) {
            if (!ProfileStore::load_encrypted(path, spec->model_id, spec->primary_sha256, prof, err)) {
                post_enrollment(false, "无法读取主声纹，请先注册当前模型的主声纹。");
                return;
            }
            if (remove) {
                ok = models::SpeakerVerifier::remove_variant(prof, slot);
                if (!ok) err = "该组没有补录。";
            } else {
                ok = models::SpeakerVerifier::set_variant(g_app.cache_root, prof, slot, audio, err);
            }
        } else if (spec->key == "vox48") {
            ok = models::Native48Extractor::enroll_from_recording(g_app.cache_root, audio, prof, chk, err);
        } else if (spec->key == "voxlock") {
            ok = models::VoxLockExtractor::enroll_from_recording(g_app.cache_root, audio, prof, chk, err);
        } else {
            chk = select_active_enrollment_speech(audio, 16000, 18, enroll_clip);
            if (!chk.ok) err = chk.reason;
            else ok = models::ScicomExtractor::enroll_from_audio(spec->key, g_app.cache_root, enroll_clip, prof, err);
        }
        if (!ok || !ProfileStore::save_encrypted(path, prof, err)) {
            post_enrollment(false, err);
            return;
        }
        if (g_app.engine_running.load() && g_app.active_model_key == key && !g_app.pipeline.load_profile(prof, err)) {
            post_enrollment(false, "声纹已保存，但未能启用。请重启隔离。\n" + err);
            return;
        }
        std::ostringstream oss;
        oss << std::fixed << std::setprecision(2);
        if (slot >= 0) {
            oss << (remove ? "已删除" : "已保存") << "「" << win::wide_to_utf8(variant_names[slot])
                << "」补录，主声纹不变。\n本人补录 " << std::popcount(models::SpeakerVerifier::variant_mask(prof))
                << "/4 组，开启门控后自动参与复核。";
        } else if (spec->supports_verification()) {
            const auto samples = models::SpeakerVerifier::reference_samples(prof);
            oss << "人声分离 3.0 秒 · 声纹复核 " << samples/16000.0 << " 秒";
            if (samples == 48000) oss << "\n可用片段不足，沿用 3 秒复核。";
            oss << "\n可继续补录本人轻声、升调、降调和激动报点。";
        } else {
            oss << "有效声纹时长 " << static_cast<double>(enroll_clip.size()) / 16000.0 << " 秒";
        }
        post_enrollment(true, oss.str());
    } catch (const std::exception& e) {
        post_enrollment(false, std::string("声纹处理失败：") + e.what());
    }
}

void remove_variant(int slot) {
    if (slot < 0 || static_cast<size_t>(slot) >= std::size(variant_names) || !g_app.main_ready ||
        g_app.recording || g_app.enrolling.load()) return;
    const auto msg = std::wstring(L"仅删除「") + variant_names[slot] + L"」补录，保留主声纹和其余各组？";
    if (MessageBoxW(g_app.hwnd, msg.c_str(), L"删除补录", MB_YESNO | MB_DEFBUTTON2 | MB_ICONQUESTION) != IDYES) return;
    set_enrollment_busy(true);
    std::thread(process_enrollment, std::vector<float>{}, selected_model_key(), slot, true).detach();
}

void record_enrollment(int slot = -1) {
    if (!confirm_enrollment(slot)) return;
    const int mic_idx = static_cast<int>(SendDlgItemMessageW(g_app.hwnd, ID_CB_MIC, CB_GETCURSEL, 0, 0));
    if (mic_idx < 0 || mic_idx >= static_cast<int>(g_app.capture_eps.size())) return;
    const auto mic_ep = g_app.capture_eps[mic_idx];
    const std::string key = selected_model_key();

    if (key == "vox48" && mic_ep.mix_sample_rate < 48000) {
        MessageBoxW(g_app.hwnd, L"请选择 48 kHz 或更高采样率的物理麦克风。", L"OnlyMe", MB_ICONWARNING);
        return;
    }
    set_enrollment_busy(true);
    const int seconds = slot < 0 ? 20 : 8;
    SetDlgItemTextW(g_app.hwnd, ID_LBL_STATUS, L"正在打开麦克风，请独自说话…");
    std::thread([mic_ep, key, slot, seconds]() {
        const int kRecordSec = seconds;
        std::vector<float> cap_buf;
        cap_buf.reserve(48000 * (kRecordSec + 1));
        std::mutex mu;
        win::WasapiCaptureStream rec;
        win::StreamOpenConfig cfg{mic_ep.wide_id, 5.0, false, 0};
        win::StreamNegotiatedInfo info{};
        std::string err;
        if (!rec.start(
                cfg,
                [&](std::span<const float> mono, int64_t, int64_t, uint32_t) {
                    std::lock_guard<std::mutex> lk(mu);
                    cap_buf.insert(cap_buf.end(), mono.begin(), mono.end());
                },
                nullptr,
                info,
                err)) {
            post_enrollment(false, "无法打开麦克风：" + err);
            return;
        }
        for (int rem = kRecordSec; rem > 0; --rem) {
            const wchar_t* prompt = rem > 12 ? L"用平时的音量自然说话" :
                                    rem > 8 ? L"轻声说几句话" :
                                    rem > 4 ? L"稍微提高音调，像平时报点" : L"稍微降低音调，继续说话";
            if (slot >= 0) prompt = variant_names[slot];
            std::wstring s = (slot < 0 ? L"声纹注册 · 剩余 " : L"本人补录 · 剩余 ") +
                             std::to_wstring(rem) + L" 秒 · " + prompt;
            SetDlgItemTextW(g_app.hwnd, ID_LBL_STATUS, s.c_str());
            std::this_thread::sleep_for(std::chrono::seconds(1));
        }
        SetDlgItemTextW(g_app.hwnd, ID_LBL_STATUS, L"状态：⏳ 正在提取高密度有效人声并加密保存...");
        rec.stop();

        const auto rate = models::find_model_spec(key)->sample_rate;
        if (rate == 48000 && info.sample_rate < rate) {
            post_enrollment(false, "请将麦克风格式设为 48 kHz 或更高后重新注册。");
            return;
        }
        std::vector<float> model_audio;
        if (info.sample_rate != rate) {
            StatefulResampler rs(info.sample_rate, rate, 16, 8.0);
            model_audio.resize(rs.max_output_frames(cap_buf.size()) + 64);
            model_audio.resize(rs.process(cap_buf, model_audio));
        } else {
            model_audio = std::move(cap_buf);
        }
        process_enrollment(std::move(model_audio), key, slot);
    }).detach();
}

void enroll_from_wav(int slot = -1) {
    if (!confirm_enrollment(slot)) return;
    wchar_t file[MAX_PATH]{};
    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = g_app.hwnd;
    ofn.lpstrFilter = L"WAV Audio (*.wav)\0*.wav\0All Files (*.*)\0*.*\0";
    ofn.lpstrFile = file;
    ofn.nMaxFile = MAX_PATH;
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
    if (!GetOpenFileNameW(&ofn)) return;

    WavData wd;
    std::string err;
    if (!read_wav_mono(std::filesystem::path(file), wd, err, true)) {
        MessageBoxW(g_app.hwnd, win::utf8_to_wide("读取 WAV 失败：" + err).c_str(), L"OnlyMe", MB_ICONERROR);
        return;
    }
    const auto rate = models::find_model_spec(selected_model_key())->sample_rate;
    if (rate == 48000 && wd.sample_rate < rate) {
        MessageBoxW(g_app.hwnd, L"原生模型需要 48 kHz 或更高采样率的原始单人录音。", L"原生 48 kHz", MB_ICONWARNING);
        return;
    }
    std::vector<float> model_audio;
    if (wd.sample_rate != rate) {
        StatefulResampler rs(wd.sample_rate, rate, 16, 8.0);
        model_audio.resize(rs.max_output_frames(wd.samples.size()) + 64);
        model_audio.resize(rs.process(wd.samples, model_audio));
    } else {
        model_audio = std::move(wd.samples);
    }
    set_enrollment_busy(true);
    SetDlgItemTextW(g_app.hwnd, ID_LBL_STATUS, L"正在核对声纹…");
    std::thread(process_enrollment, std::move(model_audio), selected_model_key(), slot, false).detach();
}

void refresh_ui_stats() {
    if (g_app.recording && !g_app.pipeline.is_ab_capture_active()) finish_recording(true);
    if (!g_app.visible) return;
    if (g_app.recording) {
        const auto seconds = g_app.pipeline.ab_elapsed_ms() / 1000;
        std::wostringstream msg;
        msg << L"● 正在同步录音  " << seconds/60 << L":" << std::setfill(L'0') << std::setw(2) << seconds%60
            << (g_app.recording_only ? L"  ·  仅本地" : L"  ·  虚拟麦仍在运行");
        SetDlgItemTextW(g_app.hwnd, ID_LBL_RECORDING, msg.str().c_str());
    }
    update_profile_label();
    if (g_app.enrolling.load()) return;

    const auto m = g_app.pipeline.snapshot_metrics();
    std::wstring st;
    switch (m.status) {
        case IsolationStatus::ActiveIsolated:
            st = L"状态：🟢 隔离运行中";
            if (g_app.active_model_key == "vox48") st += L" · 原生 48 kHz";
            if (g_app.active_model_key == "voxlock" || g_app.active_model_key == "vox48")
                st += selected_gate_preset() == GatePreset::Off ? L" · 声纹复核已关闭" : L" · CAM++ 声纹复核已启用";
            break;
        case IsolationStatus::MutedByUser: st = L"状态：🔇 已手动静音 (数字零输出)"; break;
        case IsolationStatus::MutedUnenrolled: st = L"状态：⚠️ 未注册声纹，已强制静音保护"; break;
        case IsolationStatus::MutedModelFault: st = L"状态：⛔ 模型异常，已强制静音保护"; break;
        case IsolationStatus::MutedDeviceFault: st = L"状态：⛔ 设备断开，已强制静音保护"; break;
        case IsolationStatus::WarmingUp: st = L"状态：⏳ 正在预热..."; break;
        default: st = L"状态：⏹ 未运行"; break;
    }
    if (g_app.recording_only) st = L"状态：本地对比录音中 · 未向虚拟麦发送声音";
    SetDlgItemTextW(g_app.hwnd, ID_LBL_STATUS, st.c_str());

    std::ostringstream oss;
    oss << std::fixed << std::setprecision(2);
    if (g_app.engine_running.load()) {
        oss << "块耗时 P50 / P95 / P99: " << m.block_p50_ms << " / " << m.block_p95_ms << " / " << m.block_p99_ms << " ms\r\n"
            << "进程 CPU: " << m.process_cpu_cores << " 核    私有内存: "
            << (m.private_working_set_bytes / (1024.0 * 1024.0)) << " MiB\r\n"
            << "时钟漂移: " << m.drift_ppm << " ppm    欠载: " << m.render_underruns
            << "    溢出: " << m.capture_overruns << "    重同步: " << m.resync_count;
        if (selected_affinity() == CpuAffinityMode::Game && g_app.active_model_key == "vox48")
            oss << "    休眠 " << m.idle_blocks * 8 / 1000 << " 秒";
        if (selected_affinity() == CpuAffinityMode::Game && g_app.active_model_key == "voxlock" && m.worker_blocks)
            oss << "    E 核 " << m.efficiency_blocks * 100 / m.worker_blocks << "%";
        oss << "\r\n";
        if (m.last_enrolled_prob >= 0.0f) {
            oss << "本人发声概率: " << m.last_enrolled_prob << "    门控增益: " << m.last_gate_gain << "\r\n";
        } else {
            oss << "门控增益: " << m.last_gate_gain << " (0.00=关闭，1.00=放行模型输出)\r\n";
        }
        if (!m.fault_reason.empty()) {
            oss << "故障原因: " << m.fault_reason << "\r\n";
        }
    }
    if (g_app.engine_running.load() && g_app.active_model_key == "vox48" && m.render_underruns > 10 &&
        m.worker_over_budget*10 > m.worker_blocks)
        oss << "分离持续超时。游戏负载较高时，可改用 VoxLock 1.3.1 + 游戏混合。";
    else
        oss << g_app.last_message;
    SetDlgItemTextW(g_app.hwnd, ID_LBL_STATS, win::utf8_to_wide(oss.str()).c_str());
}

void set_window_visible(bool show) {
    g_app.visible = show;
    ShowWindow(g_app.hwnd, show ? SW_SHOW : SW_HIDE);
    if (show) {
        SetForegroundWindow(g_app.hwnd);
        SetTimer(g_app.hwnd, kTimerStats, 500, nullptr);
        refresh_ui_stats();
    } else {
        if (!g_app.recording) KillTimer(g_app.hwnd, kTimerStats);
    }
}

void show_tray_menu() {
    POINT pt{};
    GetCursorPos(&pt);
    HMENU menu = CreatePopupMenu();
    AppendMenuW(menu, MF_STRING, ID_TRAY_SHOW, g_app.visible ? L"隐藏到托盘" : L"打开控制面板");
    if (g_app.recording) AppendMenuW(menu, MF_STRING, ID_BTN_AB_CAPTURE, L"停止并保存两份录音");
    AppendMenuW(menu, MF_STRING, ID_TRAY_MUTE,
                g_app.pipeline.is_user_muted() ? L"取消静音" : L"快速静音");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, ID_TRAY_EXIT, L"退出 OnlyMe");
    SetForegroundWindow(g_app.hwnd);
    TrackPopupMenu(menu, TPM_BOTTOMALIGN | TPM_LEFTALIGN, pt.x, pt.y, 0, g_app.hwnd, nullptr);
    DestroyMenu(menu);
}

LRESULT CALLBACK wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
        case WM_CREATE: {
            g_app.hwnd = hwnd;
            g_app.font = CreateFontW(-14, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                                     OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                                     DEFAULT_PITCH, L"Microsoft YaHei UI");
            g_app.font_bold = CreateFontW(-15, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                                          OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                                          DEFAULT_PITCH, L"Microsoft YaHei UI");

            auto add_ctrl = [&](const wchar_t* cls, const wchar_t* text, DWORD style, int x, int y, int w, int h, int id, bool bold = false) {
                HWND c = CreateWindowExW(0, cls, text, WS_CHILD | WS_VISIBLE | style, x, y, w, h,
                                         hwnd, reinterpret_cast<HMENU>(static_cast<intptr_t>(id)), nullptr, nullptr);
                SendMessageW(c, WM_SETFONT, reinterpret_cast<WPARAM>(bold ? g_app.font_bold : g_app.font), TRUE);
                return c;
            };

            add_ctrl(L"STATIC", L"只传我 OnlyMe · 本地单人游戏虚拟麦克风", 0, 16, 12, 460, 24, 0, true);
            add_ctrl(L"STATIC", L"状态：⏹ 未运行", 0, 16, 40, 460, 22, ID_LBL_STATUS, true);

            add_ctrl(L"STATIC", L"物理麦克风：", 0, 16, 74, 95, 22, 0);
            add_ctrl(L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_VSCROLL, 115, 70, 310, 200, ID_CB_MIC);
            add_ctrl(L"BUTTON", L"刷新", BS_PUSHBUTTON, 432, 70, 56, 24, ID_BTN_REFRESH);

            add_ctrl(L"STATIC", L"虚拟麦写端：", 0, 16, 106, 95, 22, 0);
            add_ctrl(L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_VSCROLL, 115, 102, 280, 200, ID_CB_CABLE);
            add_ctrl(L"BUTTON", L"安装指引", BS_PUSHBUTTON, 401, 102, 87, 24, ID_ROUTE_HELP);

            add_ctrl(L"STATIC", L"隔离模型：", 0, 16, 138, 95, 22, 0);
            HWND cb_mod = add_ctrl(L"COMBOBOX", L"", CBS_DROPDOWNLIST, 115, 134, 373, 120, ID_CB_MODEL);
#ifdef ONLYME_PUBLIC_BUILD
            SendMessageW(cb_mod, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"VoxLock 1.3.1 + CAM++ · 本地声纹隔离"));
            SendMessageW(cb_mod, CB_SETCURSEL, 0, 0);
#else
            SendMessageW(cb_mod, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"Agent 10M INT8 (10ms · 原生本人门控 · 仅本地评估)"));
            SendMessageW(cb_mod, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"VoxLock 1.3.1 + CAM++ · 游戏轻量 (40 ms)"));
            SendMessageW(cb_mod, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"Scicom 10M INT8 (10ms · 仅本地评估)"));
            SendMessageW(cb_mod, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"VoxDesk 原生 48 kHz · 8 ms · 非商用实验版"));
            const auto native = g_app.cache_root / "vox48";
            const bool installed = std::filesystem::is_regular_file(native / "enroll48.onnx") &&
                                   std::filesystem::is_regular_file(native / "chunk48_int8_1.onnx");
            SendMessageW(cb_mod, CB_SETCURSEL, installed ? 3 : 1, 0);
#endif

            add_ctrl(L"STATIC", L"门控策略：", 0, 16, 170, 95, 22, 0);
            HWND cb_gate = add_ctrl(L"COMBOBOX", L"", CBS_DROPDOWNLIST, 115, 166, 200, 140, ID_CB_GATE);
            SendMessageW(cb_gate, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"日用（优先保留轻声）"));
            SendMessageW(cb_gate, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"严格（保留尾音，压低漏声）"));
            SendMessageW(cb_gate, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"极限（复核后开麦，易丢首字）"));
            SendMessageW(cb_gate, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"关闭门控和声纹复核"));
            SendMessageW(cb_gate, CB_SETCURSEL, 0, 0);

            add_ctrl(L"STATIC", L"CPU 调度：", 0, 322, 170, 68, 22, 0);
            HWND cb_aff = add_ctrl(L"COMBOBOX", L"", CBS_DROPDOWNLIST, 392, 166, 96, 120, ID_CB_AFFINITY);
            SendMessageW(cb_aff, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"系统默认"));
            SendMessageW(cb_aff, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"性能核 (P)"));
            SendMessageW(cb_aff, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"能效核 (E)"));
            SendMessageW(cb_aff, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"游戏混合"));
            SendMessageW(cb_aff, CB_SETCURSEL, win::query_cpu_topology().is_hybrid ? 3 : 0, 0);

            HWND chk_cl = add_ctrl(L"BUTTON", L"低切去闷 + 人声明亮度增强",
                                   BS_AUTOCHECKBOX, 16, 198, 255, 22, ID_CHK_CLARITY);
            SendMessageW(chk_cl, BM_SETCHECK, BST_CHECKED, 0);

            HWND chk_kb = add_ctrl(L"BUTTON", L"抑制键盘敲击声（说话时也生效）",
                                   BS_AUTOCHECKBOX, 276, 198, 214, 22, ID_CHK_KEYBOARD);
            SendMessageW(chk_kb, BM_SETCHECK, BST_CHECKED, 0);

            add_ctrl(L"STATIC", L"声纹档案：检查中...", 0, 16, 226, 472, 22, ID_LBL_PROFILE);

            add_ctrl(L"BUTTON", L"录制 20 秒主声纹", BS_PUSHBUTTON, 16, 254, 150, 30, ID_BTN_ENROLL_REC);
            add_ctrl(L"BUTTON", L"从 WAV 导入注册", BS_PUSHBUTTON, 176, 254, 150, 30, ID_BTN_ENROLL_WAV);
            add_ctrl(L"BUTTON", L"删除全部声纹", BS_PUSHBUTTON, 336, 254, 152, 30, ID_BTN_DELETE_PROF);

            add_ctrl(L"STATIC", L"本人补录", SS_CENTERIMAGE, 16, 294, 68, 26, 0);
            add_ctrl(L"COMBOBOX", L"", CBS_DROPDOWNLIST, 86, 294, 136, 150, ID_CB_VARIANT);
            add_ctrl(L"BUTTON", L"补录 8 秒", BS_PUSHBUTTON, 230, 292, 80, 30, ID_REC_VARIANT);
            add_ctrl(L"BUTTON", L"导入 WAV", BS_PUSHBUTTON, 316, 292, 82, 30, ID_IMPORT_VARIANT);
            add_ctrl(L"BUTTON", L"删除本组", BS_PUSHBUTTON, 404, 292, 84, 30, ID_REMOVE_VARIANT);

            add_ctrl(L"BUTTON", L"启动虚拟麦隔离", BS_DEFPUSHBUTTON, 16, 334, 180, 34, ID_BTN_START_STOP, true);
            add_ctrl(L"BUTTON", L"静音 (Ctrl+Alt+M)", BS_PUSHBUTTON, 206, 334, 140, 34, ID_BTN_MUTE);
            add_ctrl(L"BUTTON", L"隐藏到托盘", BS_PUSHBUTTON, 356, 334, 132, 34, ID_BTN_HIDE_TRAY);

            add_ctrl(L"BUTTON", L"开始对比录音", BS_PUSHBUTTON, 16, 378, 180, 32, ID_BTN_AB_CAPTURE, true);
            add_ctrl(L"BUTTON", L"试听原麦", BS_PUSHBUTTON, 206, 378, 88, 32, ID_PLAY_RAW);
            add_ctrl(L"BUTTON", L"试听处理后", BS_PUSHBUTTON, 300, 378, 96, 32, ID_PLAY_WET);
            add_ctrl(L"BUTTON", L"停止播放", BS_PUSHBUTTON, 402, 378, 86, 32, ID_PLAY_STOP);
            add_ctrl(L"STATIC", L"同步保存原麦和处理后两份 WAV，点停止结束。", SS_CENTERIMAGE | SS_ENDELLIPSIS,
                     16, 417, 352, 26, ID_LBL_RECORDING);
            add_ctrl(L"BUTTON", L"打开录音目录", BS_PUSHBUTTON, 374, 416, 114, 28, ID_RECORDINGS);
            recording_controls();

            HWND quality = add_ctrl(L"BUTTON", L"音质优先 · VoxLock 变调保护和 48 kHz 输出（约多 41 ms）",
                                    BS_AUTOCHECKBOX, 16, 451, 472, 26, ID_CHK_QUALITY);
            SendMessageW(quality, BM_SETCHECK, BST_CHECKED, 0);
            add_ctrl(L"STATIC", L"", SS_CENTERIMAGE, 16, 451, 472, 26, ID_NATIVE_INFO);
            update_quality_control();
            add_ctrl(L"EDIT", L"", ES_MULTILINE | ES_READONLY | WS_BORDER, 16, 484, 472, 108, ID_LBL_STATS);

            // Tray icon
            g_app.nid.cbSize = sizeof(g_app.nid);
            g_app.nid.hWnd = hwnd;
            g_app.nid.uID = 1;
            g_app.nid.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;
            g_app.nid.uCallbackMessage = kWmTrayIcon;
            g_app.nid.hIcon = g_app.icon_small ? g_app.icon_small : LoadIconW(nullptr, IDI_APPLICATION);
            wcscpy_s(g_app.nid.szTip, L"OnlyMe 只传我 - 本地游戏虚拟麦");
            g_app.tray_added = (Shell_NotifyIconW(NIM_ADD, &g_app.nid) == TRUE);

            RegisterHotKey(hwnd, kHotkeyMute, MOD_CONTROL | MOD_ALT, 'M');
            refresh_devices();
            update_profile_label();
            SetTimer(hwnd, kTimerStats, 500, nullptr);
            return 0;
        }
        case kEnrollmentComplete: {
            bool ok;
            {
                std::lock_guard lock(g_app.enrollment_mutex);
                if (g_app.enrollment_message.empty()) return 0;
                ok = g_app.enrollment_ok;
                g_app.last_message = g_app.enrollment_message;
                g_app.enrollment_message.clear();
            }
            set_enrollment_busy(false);
            refresh_ui_stats();
            MessageBoxW(hwnd, win::utf8_to_wide(g_app.last_message).c_str(),
                        ok ? L"声纹已保存" : L"声纹更新失败", ok ? MB_ICONINFORMATION : MB_ICONWARNING);
            return 0;
        }
        case kShowPanel:
            set_window_visible(true);
            if (IsIconic(hwnd)) ShowWindow(hwnd, SW_RESTORE);
            return 0;
        case WM_HOTKEY:
            if (wp == kHotkeyMute) toggle_mute();
            return 0;
        case WM_TIMER:
            if (wp == kTimerStats) refresh_ui_stats();
            return 0;
        case kWmTrayIcon:
            if (lp == WM_LBUTTONDBLCLK) set_window_visible(!g_app.visible);
            else if (lp == WM_RBUTTONUP) show_tray_menu();
            return 0;
        case WM_COMMAND: {
            const int id = LOWORD(wp);
            const int code = HIWORD(wp);
            if (id == ID_CB_MODEL && code == CBN_SELCHANGE) {
                update_quality_control();
                update_profile_label();
            } else if (id == ID_CB_GATE && code == CBN_SELCHANGE) {
                if (g_app.engine_running.load()) g_app.pipeline.set_gate_preset(selected_gate_preset());
            } else if (id == ID_CHK_CLARITY) {
                if (g_app.engine_running.load()) {
                    const bool on = is_clarity_checked();
                    g_app.pipeline.set_highpass_enabled(on);
                    g_app.pipeline.set_voice_clarity_enabled(on);
                }
            } else if (id == ID_CHK_KEYBOARD) {
                if (g_app.engine_running.load()) {
                    g_app.pipeline.set_keyboard_suppressor_enabled(is_keyboard_checked());
                }
            } else if (id == ID_ROUTE_HELP) {
                show_route_help();
            } else if (id == ID_CB_CABLE && code == CBN_SELCHANGE) {
                const auto idx = SendDlgItemMessageW(hwnd, ID_CB_CABLE, CB_GETCURSEL, 0, 0);
                if (idx >= 0 && static_cast<size_t>(idx) < g_app.render_eps.size()) {
                    g_app.last_message = std::string("在游戏中选择麦克风 ") + win::virtual_mic_label(g_app.render_eps[idx]);
                    refresh_ui_stats();
                }
            } else if (id == ID_BTN_REFRESH) {
                refresh_devices();
                refresh_ui_stats();
            } else if (id == ID_BTN_ENROLL_REC) {
                record_enrollment();
            } else if (id == ID_CB_VARIANT && code == CBN_SELCHANGE) {
                update_variant_controls();
            } else if (id == ID_REC_VARIANT && selected_variant() >= 0) {
                record_enrollment(selected_variant());
            } else if (id == ID_IMPORT_VARIANT && selected_variant() >= 0) {
                enroll_from_wav(selected_variant());
            } else if (id == ID_REMOVE_VARIANT) {
                remove_variant(selected_variant());
            } else if (id == ID_BTN_ENROLL_WAV) {
                enroll_from_wav();
            } else if (id == ID_BTN_DELETE_PROF) {
                const auto* spec = models::find_model_spec(selected_model_key());
                if (spec) {
                    std::string err;
                    const auto p = ProfileStore::profile_path_for(ProfileStore::default_profile_dir(), spec->model_id);
                    if (MessageBoxW(hwnd, L"删除当前模型的主声纹和全部补录？此操作无法撤销。",
                                    L"删除全部声纹", MB_YESNO | MB_DEFBUTTON2 | MB_ICONWARNING) != IDYES) return 0;
                    if (!ProfileStore::delete_profile(p, err)) {
                        MessageBoxW(hwnd, win::utf8_to_wide(err).c_str(), L"删除失败", MB_ICONWARNING);
                        return 0;
                    }
                    if (g_app.engine_running.load() && g_app.active_model_key == spec->key) {
                        g_app.pipeline.clear_profile();
                    }
                    g_app.last_message = "已安全删除声纹档案，如在运行中已强制静音。";
                    update_profile_label();
                }
            } else if (id == ID_BTN_START_STOP) {
                if (g_app.engine_running.load()) {
                    if (g_app.recording) finish_recording();
                    stop_engine();
                }
                else start_engine();
                refresh_ui_stats();
            } else if (id == ID_BTN_MUTE || id == ID_TRAY_MUTE) {
                toggle_mute();
                refresh_ui_stats();
            } else if (id == ID_BTN_AB_CAPTURE) {
                toggle_recording();
                refresh_ui_stats();
            } else if (id == ID_PLAY_RAW || id == ID_PLAY_WET) {
                play_take(id == ID_PLAY_WET);
            } else if (id == ID_PLAY_STOP) {
                PlaySoundW(nullptr, nullptr, 0);
            } else if (id == ID_RECORDINGS) {
                const auto dir = g_app.recording ? g_app.take_dir :
                                 g_app.last_take.empty() ? recordings_root() : g_app.last_take;
                std::error_code ec;
                std::filesystem::create_directories(dir, ec);
                if (ec || reinterpret_cast<INT_PTR>(ShellExecuteW(hwnd, L"open", dir.c_str(), nullptr, nullptr, SW_SHOWNORMAL)) <= 32)
                    MessageBoxW(hwnd, L"无法打开录音目录。", L"OnlyMe", MB_ICONWARNING);
            } else if (id == ID_BTN_HIDE_TRAY) {
                set_window_visible(false);
            } else if (id == ID_TRAY_SHOW) {
                set_window_visible(!g_app.visible);
            } else if (id == ID_TRAY_EXIT) {
                if (g_app.enrolling.load()) {
                    set_window_visible(true);
                    MessageBoxW(hwnd, L"正在处理声纹，请在完成后退出。", L"OnlyMe", MB_ICONINFORMATION);
                    return 0;
                }
                DestroyWindow(hwnd);
            }
            return 0;
        }
        case WM_CLOSE:
            set_window_visible(false);
            return 0;
        case WM_DESTROY:
            PlaySoundW(nullptr, nullptr, 0);
            KillTimer(hwnd, kTimerStats);
            UnregisterHotKey(hwnd, kHotkeyMute);
            if (g_app.recording) finish_recording();
            stop_engine();
            if (g_app.tray_added) Shell_NotifyIconW(NIM_DELETE, &g_app.nid);
            if (g_app.icon_big) { DestroyIcon(g_app.icon_big); g_app.icon_big = nullptr; }
            if (g_app.icon_small) { DestroyIcon(g_app.icon_small); g_app.icon_small = nullptr; }
            if (g_app.font) DeleteObject(g_app.font);
            if (g_app.font_bold) DeleteObject(g_app.font_bold);
            PostQuitMessage(0);
            return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

#ifdef ONLYME_PUBLIC_BUILD
// Unattended package check. Do not touch the user's profile, mic, cable,
// hotkey or running tray instance. Verify dependencies after extraction.
int portable_check() {
    try {
        auto cache = locate_models_cache();
        std::vector<float> reference(48000);
        for (size_t i = 0; i < reference.size(); ++i)
            reference[i] = (i % 80 < 40 ? 0.05f : -0.05f);
        EnrolledProfile profile;
        std::string error;
        models::VoxLockExtractor extractor;
        if (!models::VoxLockExtractor::enroll_from_audio(cache, reference, profile, error)) return 11;
        if (!extractor.load_from_cache(cache, 1, error, true, false, true)) return 12;
        if (!extractor.prepare(profile)) return 13;
        std::vector<float> out(extractor.info().max_output_samples);
        for (unsigned i = 0; i < 12; ++i) {
            const auto result = extractor.push(std::span<const float>(reference).subspan(i * 640, 640), out);
            if (!result.ok || result.produced > out.size() ||
                !sanitize_finite_inplace(std::span<float>(out).first(result.produced))) return 14;
        }
        return 0;
    } catch (...) { return 15; }
}
#endif
}  // namespace

int WINAPI wWinMain(HINSTANCE hinst, HINSTANCE, PWSTR command, int show_cmd) {
#ifdef ONLYME_PUBLIC_BUILD
    if (command && std::wstring_view(command) == L"--self-test") return portable_check();
#else
    (void)command;
#endif
    // The two build directories share one virtual cable and global mute hotkey.
    HANDLE instance = CreateMutexW(nullptr, FALSE, L"Local\\OnlyMeTrayInstance");
    if (!instance) return 1;
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        if (HWND existing = FindWindowW(L"OnlyMeTrayWindowClass", nullptr)) {
            PostMessageW(existing, kShowPanel, 0, 0);
            wchar_t caption[80]{};
            GetWindowTextW(existing, caption, 80);
            if (std::wstring_view(caption) != kTitle)
                MessageBoxW(nullptr, L"另一个版本的 OnlyMe 仍在运行。请右键托盘图标选择「退出 OnlyMe」，再打开此版本。", L"OnlyMe", MB_ICONINFORMATION);
        }
        CloseHandle(instance);
        return 0;
    }
    INITCOMMONCONTROLSEX icc{sizeof(icc), ICC_STANDARD_CLASSES};
    InitCommonControlsEx(&icc);

    g_app.cache_root = locate_models_cache();

    g_app.icon_big = static_cast<HICON>(LoadImageW(
        hinst, MAKEINTRESOURCEW(IDI_ONLYME_APP), IMAGE_ICON,
        GetSystemMetrics(SM_CXICON), GetSystemMetrics(SM_CYICON), LR_DEFAULTCOLOR));
    g_app.icon_small = static_cast<HICON>(LoadImageW(
        hinst, MAKEINTRESOURCEW(IDI_ONLYME_APP), IMAGE_ICON,
        GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), LR_DEFAULTCOLOR));

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = wnd_proc;
    wc.hInstance = hinst;
    wc.hIcon = g_app.icon_big ? g_app.icon_big : LoadIconW(nullptr, IDI_APPLICATION);
    wc.hIconSm = g_app.icon_small ? g_app.icon_small : wc.hIcon;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_WINDOW + 1);
    wc.lpszClassName = L"OnlyMeTrayWindowClass";
    RegisterClassExW(&wc);

    HWND hwnd = CreateWindowExW(
        0,
        wc.lpszClassName,
        kTitle,
        WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX,
        CW_USEDEFAULT, CW_USEDEFAULT, 520, 648,
        nullptr, nullptr, hinst, nullptr);
    if (!hwnd) return 1;

    ShowWindow(hwnd, show_cmd);
    UpdateWindow(hwnd);

    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    CloseHandle(instance);
    return 0;
}
