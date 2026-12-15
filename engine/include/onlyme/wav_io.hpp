#pragma once

#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <span>
#include <string>
#include <vector>

namespace onlyme {

struct WavData {
    uint32_t sample_rate = 0;
    uint16_t channels = 0;
    std::vector<float> samples;  // mono if read via read_mono_wav
};

// Reads 16-bit PCM, 24-bit PCM, 32-bit PCM, or 32-bit IEEE float WAV.
// Rejects multi-channel unless allow_downmix=true.
bool read_wav_mono(const std::filesystem::path& path,
                   WavData& out,
                   std::string& err,
                   bool allow_downmix = false);

// Writes mono 32-bit IEEE float WAV (format tag 3), compatible with soundfile/latency.py.
bool write_wav_mono_float(const std::filesystem::path& path,
                          uint32_t sample_rate,
                          std::span<const float> samples,
                          std::string& err);

// Streaming mono 32-bit float WAV writer for diagnostic recordings (used off audio thread).
class StreamingWavWriter {
public:
    StreamingWavWriter() = default;
    ~StreamingWavWriter();

    StreamingWavWriter(const StreamingWavWriter&) = delete;
    StreamingWavWriter& operator=(const StreamingWavWriter&) = delete;

    bool open(const std::filesystem::path& path, uint32_t sample_rate, std::string& err);
    bool append(std::span<const float> samples);
    bool close();
    uint64_t frames_written() const noexcept { return frames_written_; }

private:
    std::FILE* fp_ = nullptr;
    uint32_t sample_rate_ = 0;
    uint64_t frames_written_ = 0;
};

}  // namespace onlyme
