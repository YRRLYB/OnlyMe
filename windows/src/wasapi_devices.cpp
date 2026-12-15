#include "onlyme/win/wasapi_devices.hpp"
#include "onlyme/win/cpu_sets.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <initguid.h>
#include <audioclient.h>
#include <mmdeviceapi.h>
#include <functiondiscoverykeys_devpkey.h>
#include <mmreg.h>
#include <ksmedia.h>
#include <wrl/client.h>

#include <algorithm>
#include <cctype>
#include <iomanip>
#include <sstream>

using Microsoft::WRL::ComPtr;

namespace onlyme::win {

std::string wide_to_utf8(const std::wstring& w) {
    if (w.empty()) return {};
    const int needed = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    if (needed <= 0) return {};
    std::string out(static_cast<size_t>(needed), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), out.data(), needed, nullptr, nullptr);
    return out;
}

std::wstring utf8_to_wide(const std::string& s) {
    if (s.empty()) return {};
    const int needed = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (needed <= 0) return {};
    std::wstring out(static_cast<size_t>(needed), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), needed);
    return out;
}

namespace {

std::string json_escape(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 8);
    for (unsigned char c : s) {
        switch (c) {
            case '\"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20) {
                    char buf[8];
                    std::snprintf(buf, sizeof(buf), "\\u%04x", c);
                    out += buf;
                } else {
                    out.push_back(static_cast<char>(c));
                }
        }
    }
    return out;
}

std::wstring get_default_id(IMMDeviceEnumerator* enumerator, EDataFlow flow, ERole role) {
    ComPtr<IMMDevice> dev;
    if (FAILED(enumerator->GetDefaultAudioEndpoint(flow, role, &dev)) || !dev) return {};
    LPWSTR raw_id = nullptr;
    if (FAILED(dev->GetId(&raw_id)) || !raw_id) return {};
    std::wstring res(raw_id);
    CoTaskMemFree(raw_id);
    return res;
}

bool is_float_format(const WAVEFORMATEX* wf) {
    if (!wf) return false;
    if (wf->wFormatTag == WAVE_FORMAT_IEEE_FLOAT) return true;
    if (wf->wFormatTag == WAVE_FORMAT_EXTENSIBLE && wf->cbSize >= 22) {
        const auto* ext = reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(wf);
        return IsEqualGUID(ext->SubFormat, KSDATAFORMAT_SUBTYPE_IEEE_FLOAT) != 0;
    }
    return false;
}

void enumerate_flow(IMMDeviceEnumerator* enumerator,
                    EDataFlow flow,
                    std::vector<AudioEndpointInfo>& out) {
    const std::wstring def_console = get_default_id(enumerator, flow, eConsole);
    const std::wstring def_comms = get_default_id(enumerator, flow, eCommunications);

    ComPtr<IMMDeviceCollection> col;
    if (FAILED(enumerator->EnumAudioEndpoints(flow, DEVICE_STATE_ACTIVE, &col)) || !col) return;

    UINT count = 0;
    if (FAILED(col->GetCount(&count))) return;

    for (UINT i = 0; i < count; ++i) {
        ComPtr<IMMDevice> dev;
        if (FAILED(col->Item(i, &dev)) || !dev) continue;

        AudioEndpointInfo info;
        info.flow = (flow == eCapture) ? AudioFlow::Capture : AudioFlow::Render;

        LPWSTR raw_id = nullptr;
        if (SUCCEEDED(dev->GetId(&raw_id)) && raw_id) {
            info.wide_id = raw_id;
            info.id = wide_to_utf8(info.wide_id);
            CoTaskMemFree(raw_id);
        }
        info.is_default_console = (!def_console.empty() && info.wide_id == def_console);
        info.is_default_comms = (!def_comms.empty() && info.wide_id == def_comms);

        ComPtr<IPropertyStore> props;
        if (SUCCEEDED(dev->OpenPropertyStore(STGM_READ, &props)) && props) {
            PROPVARIANT pv;
            PropVariantInit(&pv);
            if (SUCCEEDED(props->GetValue(PKEY_Device_FriendlyName, &pv)) && pv.vt == VT_LPWSTR && pv.pwszVal) {
                info.friendly_name = wide_to_utf8(pv.pwszVal);
            }
            PropVariantClear(&pv);
            if (SUCCEEDED(props->GetValue(PKEY_DeviceInterface_FriendlyName, &pv)) &&
                pv.vt == VT_LPWSTR && pv.pwszVal) info.adapter_name = wide_to_utf8(pv.pwszVal);
            PropVariantClear(&pv);
        }

        // Query mix format and IAudioClient3 shared-mode engine periods.
        ComPtr<IAudioClient3> client3;
        HRESULT hr = dev->Activate(__uuidof(IAudioClient3), CLSCTX_ALL, nullptr, &client3);
        if (SUCCEEDED(hr) && client3) {
            info.supports_audio_client3 = true;
            WAVEFORMATEX* mix = nullptr;
            if (SUCCEEDED(client3->GetMixFormat(&mix)) && mix) {
                info.mix_sample_rate = mix->nSamplesPerSec;
                info.mix_channels = mix->nChannels;
                info.mix_bits = mix->wBitsPerSample;
                info.mix_is_float = is_float_format(mix);

                UINT32 def_p = 0, fund_p = 0, min_p = 0, max_p = 0;
                const HRESULT phr = client3->GetSharedModeEnginePeriod(mix, &def_p, &fund_p, &min_p, &max_p);
                if (SUCCEEDED(phr) && info.mix_sample_rate > 0) {
                    info.default_period_frames = def_p;
                    info.fundamental_period_frames = fund_p;
                    info.min_period_frames = min_p;
                    info.max_period_frames = max_p;
                    info.default_period_ms = 1000.0 * def_p / info.mix_sample_rate;
                    info.min_period_ms = 1000.0 * min_p / info.mix_sample_rate;
                    info.max_period_ms = 1000.0 * max_p / info.mix_sample_rate;
                    info.period_query_note = "OK";
                } else {
                    char hbuf[32];
                    std::snprintf(hbuf, sizeof(hbuf), "GetSharedModeEnginePeriod hr=0x%08lX", static_cast<unsigned long>(phr));
                    info.period_query_note = hbuf;
                }
                CoTaskMemFree(mix);
            }
        } else {
            ComPtr<IAudioClient> client;
            if (SUCCEEDED(dev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, &client)) && client) {
                WAVEFORMATEX* mix = nullptr;
                if (SUCCEEDED(client->GetMixFormat(&mix)) && mix) {
                    info.mix_sample_rate = mix->nSamplesPerSec;
                    info.mix_channels = mix->nChannels;
                    info.mix_bits = mix->wBitsPerSample;
                    info.mix_is_float = is_float_format(mix);
                    CoTaskMemFree(mix);
                }
                REFERENCE_TIME def_rt = 0, min_rt = 0;
                if (SUCCEEDED(client->GetDevicePeriod(&def_rt, &min_rt))) {
                    info.default_period_ms = static_cast<double>(def_rt) / 10000.0;
                    info.min_period_ms = static_cast<double>(min_rt) / 10000.0;
                    info.period_query_note = "IAudioClient fallback";
                }
            }
        }
        out.push_back(std::move(info));
    }
}

std::string to_lower_ascii(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

}  // namespace

VirtualRoute virtual_route(const AudioEndpointInfo& e) {
    const auto label = to_lower_ascii(e.friendly_name);
    const auto adapter = to_lower_ascii(e.adapter_name);
    const bool capture = e.flow == AudioFlow::Capture;
    // A user may rename the VB recording device "OnlyMe Microphone".
    // Its adapter identity must take priority over the display label.
    if (adapter == "vb-audio virtual cable") {
        if (capture || label.find("cable input") != std::string::npos) return VirtualRoute::VbCable;
        return VirtualRoute::None;
    }
    if (adapter == "onlyme virtual audio" || label.find("onlyme virtual audio") != std::string::npos ||
        label.find(capture ? "onlyme microphone" : "onlyme input") != std::string::npos)
        return VirtualRoute::OnlyMe;
    // VB-CABLE may expose an additional "CABLE In 16ch" render pin on
    // the very same adapter. Avoid treating it as another stereo pair.
    if (label.find(capture ? "cable output" : "cable input") != std::string::npos)
        return VirtualRoute::VbCable;
    // VAC and VB-CABLE have different endpoint naming conventions. Match
    // only VAC line 1, including Windows' duplicate adapter numbering.
    if (label.starts_with("line 1")) {
        auto id = label.substr(6);
        std::erase(id, ' ');
        if (id.starts_with('(') && id.ends_with(')')) {
            id = id.substr(1, id.size()-2);
            const auto digits = id.find_first_not_of("0123456789");
            if (digits && digits < id.size() && id[digits] == '-') id.erase(0, digits+1);
            if (id == "virtualaudiocable") return VirtualRoute::VacLine1;
        }
    }
    return VirtualRoute::None;
}

const AudioEndpointInfo* preferred_virtual_endpoint(const std::vector<AudioEndpointInfo>& list,
                                                    AudioFlow flow, VirtualRoute requested) {
    for (auto route : {VirtualRoute::VbCable, VirtualRoute::VacLine1, VirtualRoute::OnlyMe}) {
        if (requested != VirtualRoute::None && requested != route) continue;
        const AudioEndpointInfo *mic = nullptr, *sink = nullptr;
        bool ambiguous = false;
        for (const auto& e : list) {
            if (virtual_route(e) != route || e.id.empty()) continue;
            auto& slot = e.flow == AudioFlow::Capture ? mic : sink;
            if (slot) ambiguous = true;
            slot = &e;
        }
        if (!ambiguous && mic && sink) return flow == AudioFlow::Capture ? mic : sink;
    }
    return nullptr;
}

const char* virtual_mic_label(const AudioEndpointInfo& render) {
    switch (virtual_route(render)) {
        case VirtualRoute::OnlyMe: return "OnlyMe Microphone";
        case VirtualRoute::VbCable: return "CABLE Output";
        case VirtualRoute::VacLine1: return "Line 1 (Virtual Audio Cable)";
        default: return "the corresponding capture endpoint";
    }
}

bool enumerate_audio_endpoints(std::vector<AudioEndpointInfo>& out, std::string& err) {
    out.clear();
    const HRESULT co_hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const bool did_init = SUCCEEDED(co_hr);
    if (FAILED(co_hr) && co_hr != RPC_E_CHANGED_MODE) {
        err = "CoInitializeEx failed.";
        return false;
    }

    ComPtr<IMMDeviceEnumerator> enumerator;
    const HRESULT hr = CoCreateInstance(__uuidof(MMDeviceEnumerator),
                                        nullptr,
                                        CLSCTX_ALL,
                                        __uuidof(IMMDeviceEnumerator),
                                        &enumerator);
    if (FAILED(hr) || !enumerator) {
        if (did_init) CoUninitialize();
        err = "Failed to create MMDeviceEnumerator.";
        return false;
    }

    enumerate_flow(enumerator.Get(), eCapture, out);
    enumerate_flow(enumerator.Get(), eRender, out);

    if (did_init) CoUninitialize();
    return true;
}

const AudioEndpointInfo* find_endpoint(const std::vector<AudioEndpointInfo>& list,
                                       const std::string& id_or_name,
                                       AudioFlow expected_flow) {
    if (id_or_name.empty()) return nullptr;
    for (const auto& ep : list) {
        if (ep.flow == expected_flow && ep.id == id_or_name) return &ep;
    }
    const std::string needle = to_lower_ascii(id_or_name);
    for (const auto& ep : list) {
        if (ep.flow == expected_flow && to_lower_ascii(ep.friendly_name).find(needle) != std::string::npos) {
            return &ep;
        }
    }
    return nullptr;
}

std::string endpoints_to_json(const std::vector<AudioEndpointInfo>& list) {
    const CpuTopologyInfo cpu = query_cpu_topology();
    std::ostringstream oss;
    oss << std::fixed << std::setprecision(3);
    oss << "{\n";
    oss << "  \"cpu_topology\": {\n";
    oss << "    \"total_logical\": " << cpu.total_logical << ",\n";
    oss << "    \"is_hybrid\": " << (cpu.is_hybrid ? "true" : "false") << ",\n";
    oss << "    \"p_core_logical\": " << cpu.p_core_logical << ",\n";
    oss << "    \"e_core_logical\": " << cpu.e_core_logical << "\n";
    oss << "  },\n";
    oss << "  \"endpoints\": [\n";
    for (size_t i = 0; i < list.size(); ++i) {
        const auto& e = list[i];
        oss << "    {\n";
        oss << "      \"id\": \"" << json_escape(e.id) << "\",\n";
        oss << "      \"friendly_name\": \"" << json_escape(e.friendly_name) << "\",\n";
        oss << "      \"adapter_name\": \"" << json_escape(e.adapter_name) << "\",\n";
        oss << "      \"virtual_route\": \"" << (virtual_route(e) == VirtualRoute::OnlyMe ? "onlyme" :
               virtual_route(e) == VirtualRoute::VbCable ? "vbcable" :
               virtual_route(e) == VirtualRoute::VacLine1 ? "vac1" : "other") << "\",\n";
        oss << "      \"flow\": \"" << (e.flow == AudioFlow::Capture ? "capture" : "render") << "\",\n";
        oss << "      \"default_console\": " << (e.is_default_console ? "true" : "false") << ",\n";
        oss << "      \"default_comms\": " << (e.is_default_comms ? "true" : "false") << ",\n";
        oss << "      \"mix_sample_rate\": " << e.mix_sample_rate << ",\n";
        oss << "      \"mix_channels\": " << e.mix_channels << ",\n";
        oss << "      \"mix_bits\": " << e.mix_bits << ",\n";
        oss << "      \"mix_is_float\": " << (e.mix_is_float ? "true" : "false") << ",\n";
        oss << "      \"supports_audio_client3\": " << (e.supports_audio_client3 ? "true" : "false") << ",\n";
        oss << "      \"default_period_frames\": " << e.default_period_frames << ",\n";
        oss << "      \"fundamental_period_frames\": " << e.fundamental_period_frames << ",\n";
        oss << "      \"min_period_frames\": " << e.min_period_frames << ",\n";
        oss << "      \"max_period_frames\": " << e.max_period_frames << ",\n";
        oss << "      \"default_period_ms\": " << e.default_period_ms << ",\n";
        oss << "      \"min_period_ms\": " << e.min_period_ms << ",\n";
        oss << "      \"max_period_ms\": " << e.max_period_ms << ",\n";
        oss << "      \"period_query_note\": \"" << json_escape(e.period_query_note) << "\"\n";
        oss << "    }" << (i + 1 < list.size() ? "," : "") << "\n";
    }
    oss << "  ]\n";
    oss << "}\n";
    return oss.str();
}

}  // namespace onlyme::win
