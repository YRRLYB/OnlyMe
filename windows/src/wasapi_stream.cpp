#include "onlyme/win/wasapi_stream.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <audioclient.h>
#include <avrt.h>
#include <mmdeviceapi.h>
#include <mmreg.h>
#include <ksmedia.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <future>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace onlyme::win {

namespace {

int64_t g_qpc_freq() noexcept {
    static const int64_t freq = []() {
        LARGE_INTEGER f{};
        QueryPerformanceFrequency(&f);
        return std::max<int64_t>(1, f.QuadPart);
    }();
    return freq;
}

bool is_ieee_float(const WAVEFORMATEX* wf) {
    if (!wf) return false;
    if (wf->wFormatTag == WAVE_FORMAT_IEEE_FLOAT) return true;
    if (wf->wFormatTag == WAVE_FORMAT_EXTENSIBLE && wf->cbSize >= 22) {
        const auto* ext = reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(wf);
        return IsEqualGUID(ext->SubFormat, KSDATAFORMAT_SUBTYPE_IEEE_FLOAT) != 0;
    }
    return false;
}

uint32_t choose_period_frames(uint32_t sample_rate,
                              double requested_ms,
                              bool use_default,
                              uint32_t def_p,
                              uint32_t fund_p,
                              uint32_t min_p,
                              uint32_t max_p) {
    if (use_default || fund_p == 0 || min_p == 0 || max_p < min_p) return def_p;
    const uint32_t target = static_cast<uint32_t>(std::llround(sample_rate * requested_ms / 1000.0));
    const uint32_t clamped = std::clamp(target, min_p, max_p);
    // Snap to nearest valid multiple of fundamental period within [min_p, max_p].
    uint32_t snapped = ((clamped + fund_p / 2) / fund_p) * fund_p;
    snapped = std::clamp(snapped, min_p, max_p);
    if (snapped % fund_p != 0) {
        snapped = ((snapped + fund_p - 1) / fund_p) * fund_p;
        if (snapped > max_p) snapped = def_p;
    }
    return snapped;
}

std::string hex_hr(HRESULT hr) {
    char buf[32];
    std::snprintf(buf, sizeof(buf), "0x%08lX", static_cast<unsigned long>(hr));
    return buf;
}

bool open_wasapi_client(const StreamOpenConfig& cfg,
                        EDataFlow expected_flow,
                        ComPtr<IAudioClient>& out_client,
                        WAVEFORMATEX** out_mix,
                        HANDLE audio_event,
                        StreamNegotiatedInfo& info,
                        std::string& err) {
    ComPtr<IMMDeviceEnumerator> enumerator;
    HRESULT hr = CoCreateInstance(__uuidof(MMDeviceEnumerator),
                                  nullptr,
                                  CLSCTX_ALL,
                                  __uuidof(IMMDeviceEnumerator),
                                  &enumerator);
    if (FAILED(hr) || !enumerator) {
        err = "Failed to create MMDeviceEnumerator: " + hex_hr(hr);
        return false;
    }

    ComPtr<IMMDevice> device;
    if (cfg.endpoint_id.empty()) {
        hr = enumerator->GetDefaultAudioEndpoint(expected_flow, eConsole, &device);
    } else {
        hr = enumerator->GetDevice(cfg.endpoint_id.c_str(), &device);
    }
    if (FAILED(hr) || !device) {
        err = "Failed to open audio endpoint: " + hex_hr(hr);
        return false;
    }

    ComPtr<IAudioClient3> client3;
    hr = device->Activate(__uuidof(IAudioClient3), CLSCTX_ALL, nullptr, &client3);
    if (SUCCEEDED(hr) && client3) {
        WAVEFORMATEX* mix = nullptr;
        hr = client3->GetMixFormat(&mix);
        if (FAILED(hr) || !mix) {
            err = "GetMixFormat failed: " + hex_hr(hr);
            return false;
        }
        info.sample_rate = mix->nSamplesPerSec;
        info.channels = mix->nChannels;
        info.bits_per_sample = mix->wBitsPerSample;
        info.is_float = is_ieee_float(mix);

        UINT32 def_p = 0, fund_p = 0, min_p = 0, max_p = 0;
        const HRESULT phr = client3->GetSharedModeEnginePeriod(mix, &def_p, &fund_p, &min_p, &max_p);
        if (SUCCEEDED(phr)) {
            info.default_period_frames = def_p;
            info.fundamental_period_frames = fund_p;
            info.min_period_frames = min_p;
            info.max_period_frames = max_p;

            const uint32_t chosen = choose_period_frames(
                info.sample_rate, cfg.requested_period_ms, cfg.use_default_period, def_p, fund_p, min_p, max_p);
            const HRESULT ihr = client3->InitializeSharedAudioStream(
                AUDCLNT_STREAMFLAGS_EVENTCALLBACK, chosen, mix, nullptr);
            if (SUCCEEDED(ihr)) {
                info.used_audio_client3 = true;
                info.actual_period_frames = chosen;
                info.actual_period_ms = 1000.0 * chosen / info.sample_rate;
                info.note = "IAudioClient3 shared low-latency";
                hr = client3->SetEventHandle(audio_event);
                if (FAILED(hr)) {
                    CoTaskMemFree(mix);
                    err = "SetEventHandle failed: " + hex_hr(hr);
                    return false;
                }
                UINT32 buf_frames = 0;
                client3->GetBufferSize(&buf_frames);
                info.buffer_frames = buf_frames;
                out_client = client3;
                *out_mix = mix;
                return true;
            }
            info.note = "InitializeSharedAudioStream failed (" + hex_hr(ihr) + "), fell back to default period";
        } else {
            info.note = "GetSharedModeEnginePeriod failed (" + hex_hr(phr) + "), fell back to IAudioClient";
        }
        CoTaskMemFree(mix);
        // Re-activate fresh IAudioClient after failed InitializeSharedAudioStream (per OnlyMe.md §3).
        client3.Reset();
    }

    ComPtr<IAudioClient> client;
    hr = device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, &client);
    if (FAILED(hr) || !client) {
        err = "Device Activate(IAudioClient) failed: " + hex_hr(hr);
        return false;
    }
    WAVEFORMATEX* mix = nullptr;
    hr = client->GetMixFormat(&mix);
    if (FAILED(hr) || !mix) {
        err = "GetMixFormat (fallback) failed: " + hex_hr(hr);
        return false;
    }
    info.sample_rate = mix->nSamplesPerSec;
    info.channels = mix->nChannels;
    info.bits_per_sample = mix->wBitsPerSample;
    info.is_float = is_ieee_float(mix);

    REFERENCE_TIME def_rt = 0, min_rt = 0;
    client->GetDevicePeriod(&def_rt, &min_rt);
    hr = client->Initialize(AUDCLNT_SHAREMODE_SHARED,
                            AUDCLNT_STREAMFLAGS_EVENTCALLBACK,
                            0,
                            0,
                            mix,
                            nullptr);
    if (FAILED(hr)) {
        CoTaskMemFree(mix);
        err = "IAudioClient::Initialize failed: " + hex_hr(hr);
        return false;
    }
    hr = client->SetEventHandle(audio_event);
    if (FAILED(hr)) {
        CoTaskMemFree(mix);
        err = "SetEventHandle (fallback) failed: " + hex_hr(hr);
        return false;
    }
    UINT32 buf_frames = 0;
    client->GetBufferSize(&buf_frames);
    info.buffer_frames = buf_frames;
    info.actual_period_ms = static_cast<double>(def_rt) / 10000.0;
    info.actual_period_frames = static_cast<uint32_t>(std::llround(info.sample_rate * info.actual_period_ms / 1000.0));
    if (info.note.empty()) info.note = "IAudioClient default shared period";
    out_client = client;
    *out_mix = mix;
    return true;
}

void extract_mono_channel(const uint8_t* src,
                          uint32_t frames,
                          uint16_t channels,
                          uint16_t bits,
                          bool is_float,
                          int ch_idx,
                          float* dst) noexcept {
    const int ch = std::clamp(ch_idx, 0, std::max(0, static_cast<int>(channels) - 1));
    if (is_float && bits == 32) {
        const auto* f = reinterpret_cast<const float*>(src);
        if (channels == 1) {
            std::memcpy(dst, f, frames * sizeof(float));
        } else {
            for (uint32_t i = 0; i < frames; ++i) {
                dst[i] = f[i * channels + ch];
            }
        }
    } else if (!is_float && bits == 16) {
        const auto* s = reinterpret_cast<const int16_t*>(src);
        for (uint32_t i = 0; i < frames; ++i) {
            dst[i] = static_cast<float>(s[i * channels + ch]) / 32768.0f;
        }
    } else if (!is_float && bits == 32) {
        const auto* s = reinterpret_cast<const int32_t*>(src);
        for (uint32_t i = 0; i < frames; ++i) {
            dst[i] = static_cast<float>(static_cast<double>(s[i * channels + ch]) / 2147483648.0);
        }
    } else if (!is_float && bits == 24) {
        const uint32_t stride = channels * 3;
        for (uint32_t i = 0; i < frames; ++i) {
            const uint8_t* p = src + i * stride + ch * 3;
            int32_t v = static_cast<int32_t>(p[0]) | (static_cast<int32_t>(p[1]) << 8) | (static_cast<int32_t>(p[2]) << 16);
            if (v & 0x800000) v |= ~0xFFFFFF;
            dst[i] = static_cast<float>(v) / 8388608.0f;
        }
    } else {
        std::fill_n(dst, frames, 0.0f);
    }
}

void write_mono_to_mix(const float* mono,
                       uint32_t frames,
                       uint16_t channels,
                       uint16_t bits,
                       bool is_float,
                       uint8_t* dst) noexcept {
    if (is_float && bits == 32) {
        auto* f = reinterpret_cast<float*>(dst);
        for (uint32_t i = 0; i < frames; ++i) {
            const float v = std::clamp(mono[i], -1.0f, 1.0f);
            for (uint16_t c = 0; c < channels; ++c) {
                f[i * channels + c] = v;
            }
        }
    } else if (!is_float && bits == 16) {
        auto* s = reinterpret_cast<int16_t*>(dst);
        for (uint32_t i = 0; i < frames; ++i) {
            const float v = std::clamp(mono[i], -1.0f, 1.0f);
            const int16_t q = static_cast<int16_t>(std::lrintf(v * 32767.0f));
            for (uint16_t c = 0; c < channels; ++c) {
                s[i * channels + c] = q;
            }
        }
    } else if (!is_float && bits == 32) {
        auto* s = reinterpret_cast<int32_t*>(dst);
        for (uint32_t i = 0; i < frames; ++i) {
            const float v = std::clamp(mono[i], -1.0f, 1.0f);
            const int32_t q = static_cast<int32_t>(std::llround(static_cast<double>(v) * 2147483647.0));
            for (uint16_t c = 0; c < channels; ++c) {
                s[i * channels + c] = q;
            }
        }
    } else {
        std::memset(dst, 0, frames * channels * (bits / 8));
    }
}

}  // namespace

int64_t qpc_now_100ns() noexcept {
    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);
    const int64_t freq = g_qpc_freq();
    const int64_t q = now.QuadPart / freq;
    const int64_t r = now.QuadPart % freq;
    return q * 10000000LL + (r * 10000000LL) / freq;
}

WasapiCaptureStream::~WasapiCaptureStream() {
    stop();
}

bool WasapiCaptureStream::start(const StreamOpenConfig& cfg,
                                CapturePacketCallback on_packet,
                                FaultCallback on_fault,
                                StreamNegotiatedInfo& out_info,
                                std::string& err) {
    stop();
    stop_flag_.store(false, std::memory_order_relaxed);
    stop_event_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!stop_event_) {
        err = "Failed to create stop event.";
        return false;
    }

    struct InitResult {
        bool ok = false;
        StreamNegotiatedInfo info;
        std::string err;
    };
    std::promise<InitResult> init_prom;
    auto init_fut = init_prom.get_future();

    thread_ = std::thread([this, cfg, on_packet = std::move(on_packet), on_fault = std::move(on_fault),
                           prom = std::move(init_prom)]() mutable {
        const HRESULT co_hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        const bool did_co = SUCCEEDED(co_hr);

        HANDLE audio_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        ComPtr<IAudioClient> client;
        WAVEFORMATEX* mix = nullptr;
        StreamNegotiatedInfo info;
        std::string open_err;

        if (!audio_event || !open_wasapi_client(cfg, eCapture, client, &mix, audio_event, info, open_err)) {
            if (audio_event) CloseHandle(audio_event);
            if (did_co) CoUninitialize();
            prom.set_value(InitResult{false, info, open_err.empty() ? "CreateEvent failed" : open_err});
            return;
        }

        ComPtr<IAudioCaptureClient> capture;
        HRESULT hr = client->GetService(__uuidof(IAudioCaptureClient), &capture);
        if (FAILED(hr) || !capture) {
            CoTaskMemFree(mix);
            CloseHandle(audio_event);
            if (did_co) CoUninitialize();
            prom.set_value(InitResult{false, info, "GetService(IAudioCaptureClient) failed: " + hex_hr(hr)});
            return;
        }

        // Pre-allocate mono scratch buffer before Start() so audio loop performs ZERO heap allocations.
        std::vector<float> mono_buf(std::max<uint32_t>(info.buffer_frames * 2, 4096), 0.0f);

        DWORD mmcss_task = 0;
        HANDLE mmcss = AvSetMmThreadCharacteristicsW(L"Pro Audio", &mmcss_task);

        hr = client->Start();
        if (FAILED(hr)) {
            if (mmcss) AvRevertMmThreadCharacteristics(mmcss);
            CoTaskMemFree(mix);
            CloseHandle(audio_event);
            if (did_co) CoUninitialize();
            prom.set_value(InitResult{false, info, "Capture IAudioClient::Start failed: " + hex_hr(hr)});
            return;
        }

        running_.store(true, std::memory_order_release);
        prom.set_value(InitResult{true, info, {}});

        HANDLE waits[2] = {static_cast<HANDLE>(stop_event_), audio_event};
        while (!stop_flag_.load(std::memory_order_acquire)) {
            const DWORD wr = WaitForMultipleObjects(2, waits, FALSE, 200);
            if (wr == WAIT_OBJECT_0) break;
            if (wr == WAIT_TIMEOUT) continue;

            UINT32 next_frames = 0;
            hr = capture->GetNextPacketSize(&next_frames);
            if (FAILED(hr)) {
                if (on_fault) on_fault("Capture GetNextPacketSize failed (device unplugged?): " + hex_hr(hr));
                break;
            }
            while (next_frames > 0 && !stop_flag_.load(std::memory_order_acquire)) {
                BYTE* data = nullptr;
                UINT32 frames = 0;
                DWORD flags = 0;
                UINT64 dev_pos = 0;
                UINT64 qpc_pos = 0;
                hr = capture->GetBuffer(&data, &frames, &flags, &dev_pos, &qpc_pos);
                const int64_t ready_qpc = qpc_now_100ns();
                if (FAILED(hr)) {
                    if (on_fault) on_fault("Capture GetBuffer failed: " + hex_hr(hr));
                    stop_flag_.store(true, std::memory_order_release);
                    break;
                }
                if (frames > 0) {
                    const uint32_t n = std::min<uint32_t>(frames, static_cast<uint32_t>(mono_buf.size()));
                    if (flags & AUDCLNT_BUFFERFLAGS_SILENT) {
                        std::fill_n(mono_buf.data(), n, 0.0f);
                    } else {
                        extract_mono_channel(data, n, info.channels, info.bits_per_sample, info.is_float,
                                             cfg.channel_index, mono_buf.data());
                    }
                    if (on_packet) {
                        on_packet(std::span<const float>(mono_buf.data(), n),
                                  static_cast<int64_t>(qpc_pos),
                                  ready_qpc,
                                  static_cast<uint32_t>(flags & 7u));
                    }
                }
                capture->ReleaseBuffer(frames);
                hr = capture->GetNextPacketSize(&next_frames);
                if (FAILED(hr)) {
                    if (on_fault) on_fault("Capture GetNextPacketSize loop failed: " + hex_hr(hr));
                    stop_flag_.store(true, std::memory_order_release);
                    break;
                }
            }
        }

        client->Stop();
        running_.store(false, std::memory_order_release);
        if (mmcss) AvRevertMmThreadCharacteristics(mmcss);
        CoTaskMemFree(mix);
        CloseHandle(audio_event);
        if (did_co) CoUninitialize();
    });

    const auto res = init_fut.get();
    out_info = res.info;
    if (!res.ok) {
        err = res.err;
        stop();
        return false;
    }
    return true;
}

void WasapiCaptureStream::stop() {
    stop_flag_.store(true, std::memory_order_release);
    if (stop_event_) SetEvent(static_cast<HANDLE>(stop_event_));
    if (thread_.joinable()) thread_.join();
    if (stop_event_) {
        CloseHandle(static_cast<HANDLE>(stop_event_));
        stop_event_ = nullptr;
    }
    running_.store(false, std::memory_order_release);
}

WasapiRenderStream::~WasapiRenderStream() {
    stop();
}

bool WasapiRenderStream::start(const StreamOpenConfig& cfg,
                               RenderPullCallback on_pull,
                               FaultCallback on_fault,
                               StreamNegotiatedInfo& out_info,
                               std::string& err) {
    stop();
    stop_flag_.store(false, std::memory_order_relaxed);
    stop_event_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!stop_event_) {
        err = "Failed to create render stop event.";
        return false;
    }

    struct InitResult {
        bool ok = false;
        StreamNegotiatedInfo info;
        std::string err;
    };
    std::promise<InitResult> init_prom;
    auto init_fut = init_prom.get_future();

    thread_ = std::thread([this, cfg, on_pull = std::move(on_pull), on_fault = std::move(on_fault),
                           prom = std::move(init_prom)]() mutable {
        const HRESULT co_hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        const bool did_co = SUCCEEDED(co_hr);

        HANDLE audio_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        ComPtr<IAudioClient> client;
        WAVEFORMATEX* mix = nullptr;
        StreamNegotiatedInfo info;
        std::string open_err;

        if (!audio_event || !open_wasapi_client(cfg, eRender, client, &mix, audio_event, info, open_err)) {
            if (audio_event) CloseHandle(audio_event);
            if (did_co) CoUninitialize();
            prom.set_value(InitResult{false, info, open_err.empty() ? "CreateEvent failed" : open_err});
            return;
        }

        ComPtr<IAudioRenderClient> render;
        HRESULT hr = client->GetService(__uuidof(IAudioRenderClient), &render);
        if (FAILED(hr) || !render) {
            CoTaskMemFree(mix);
            CloseHandle(audio_event);
            if (did_co) CoUninitialize();
            prom.set_value(InitResult{false, info, "GetService(IAudioRenderClient) failed: " + hex_hr(hr)});
            return;
        }

        // Pre-fill initial buffer with digital silence before Start().
        {
            BYTE* init_data = nullptr;
            if (SUCCEEDED(render->GetBuffer(info.buffer_frames, &init_data)) && init_data) {
                render->ReleaseBuffer(info.buffer_frames, AUDCLNT_BUFFERFLAGS_SILENT);
            }
        }

        std::vector<float> mono_buf(std::max<uint32_t>(info.buffer_frames * 2, 4096), 0.0f);

        DWORD mmcss_task = 0;
        HANDLE mmcss = AvSetMmThreadCharacteristicsW(L"Pro Audio", &mmcss_task);

        hr = client->Start();
        if (FAILED(hr)) {
            if (mmcss) AvRevertMmThreadCharacteristics(mmcss);
            CoTaskMemFree(mix);
            CloseHandle(audio_event);
            if (did_co) CoUninitialize();
            prom.set_value(InitResult{false, info, "Render IAudioClient::Start failed: " + hex_hr(hr)});
            return;
        }

        running_.store(true, std::memory_order_release);
        prom.set_value(InitResult{true, info, {}});

        HANDLE waits[2] = {static_cast<HANDLE>(stop_event_), audio_event};
        while (!stop_flag_.load(std::memory_order_acquire)) {
            const DWORD wr = WaitForMultipleObjects(2, waits, FALSE, 200);
            if (wr == WAIT_OBJECT_0) break;
            if (wr == WAIT_TIMEOUT) continue;

            UINT32 padding = 0;
            hr = client->GetCurrentPadding(&padding);
            if (FAILED(hr)) {
                if (on_fault) on_fault("Render GetCurrentPadding failed: " + hex_hr(hr));
                break;
            }
            const UINT32 avail = (padding < info.buffer_frames) ? (info.buffer_frames - padding) : 0;
            if (avail == 0) continue;

            BYTE* out_data = nullptr;
            hr = render->GetBuffer(avail, &out_data);
            if (FAILED(hr) || !out_data) {
                if (on_fault) on_fault("Render GetBuffer failed: " + hex_hr(hr));
                break;
            }

            const uint32_t n = std::min<uint32_t>(avail, static_cast<uint32_t>(mono_buf.size()));
            if (on_pull) {
                on_pull(std::span<float>(mono_buf.data(), n));
            } else {
                std::fill_n(mono_buf.data(), n, 0.0f);
            }
            write_mono_to_mix(mono_buf.data(), n, info.channels, info.bits_per_sample, info.is_float, out_data);
            render->ReleaseBuffer(avail, 0);
        }

        client->Stop();
        running_.store(false, std::memory_order_release);
        if (mmcss) AvRevertMmThreadCharacteristics(mmcss);
        CoTaskMemFree(mix);
        CloseHandle(audio_event);
        if (did_co) CoUninitialize();
    });

    const auto res = init_fut.get();
    out_info = res.info;
    if (!res.ok) {
        err = res.err;
        stop();
        return false;
    }
    return true;
}

void WasapiRenderStream::stop() {
    stop_flag_.store(true, std::memory_order_release);
    if (stop_event_) SetEvent(static_cast<HANDLE>(stop_event_));
    if (thread_.joinable()) thread_.join();
    if (stop_event_) {
        CloseHandle(static_cast<HANDLE>(stop_event_));
        stop_event_ = nullptr;
    }
    running_.store(false, std::memory_order_release);
}

}  // namespace onlyme::win
