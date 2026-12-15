#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace onlyme::win {

enum class AudioFlow : uint8_t {
    Capture = 0,
    Render = 1
};

struct AudioEndpointInfo {
    std::string id;                // Windows MMDevice Endpoint ID (UTF-8)
    std::wstring wide_id;          // Exact UTF-16 ID for IMMDeviceEnumerator::GetDevice
    std::string friendly_name;     // UTF-8 friendly name
    std::string adapter_name;      // Stable across endpoint display-name changes.
    AudioFlow flow = AudioFlow::Capture;
    bool is_default_console = false;
    bool is_default_comms = false;

    uint32_t mix_sample_rate = 0;
    uint16_t mix_channels = 0;
    uint16_t mix_bits = 0;
    bool mix_is_float = false;

    uint32_t default_period_frames = 0;
    uint32_t fundamental_period_frames = 0;
    uint32_t min_period_frames = 0;
    uint32_t max_period_frames = 0;
    double default_period_ms = 0.0;
    double min_period_ms = 0.0;
    double max_period_ms = 0.0;
    bool supports_audio_client3 = false;
    std::string period_query_note;
};

// Enumerates active Capture & Render WASAPI endpoints with mix formats and IAudioClient3 periods.
bool enumerate_audio_endpoints(std::vector<AudioEndpointInfo>& out, std::string& err);

enum class VirtualRoute { None, OnlyMe, VbCable, VacLine1 };
VirtualRoute virtual_route(const AudioEndpointInfo& endpoint);
// Never automatically choose a physical speaker, or half of a disconnected pair.
const AudioEndpointInfo* preferred_virtual_endpoint(const std::vector<AudioEndpointInfo>& list,
                                                    AudioFlow flow, VirtualRoute requested = VirtualRoute::None);
const char* virtual_mic_label(const AudioEndpointInfo& render);

// Find endpoint by exact ID first, then case-insensitive substring on friendly_name if exact ID not matched.
const AudioEndpointInfo* find_endpoint(const std::vector<AudioEndpointInfo>& list,
                                       const std::string& id_or_name,
                                       AudioFlow expected_flow);

// Serializes device list + CPU topology to formatted UTF-8 JSON.
std::string endpoints_to_json(const std::vector<AudioEndpointInfo>& list);

std::string wide_to_utf8(const std::wstring& w);
std::wstring utf8_to_wide(const std::string& s);

}  // namespace onlyme::win
