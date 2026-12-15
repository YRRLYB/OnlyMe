#include "onlyme/wav_io.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace onlyme {

namespace {

uint16_t read_u16(const uint8_t* p) {
    return static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8);
}

uint32_t read_u32(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

void write_u16(uint8_t* p, uint16_t v) {
    p[0] = static_cast<uint8_t>(v & 0xFF);
    p[1] = static_cast<uint8_t>((v >> 8) & 0xFF);
}

void write_u32(uint8_t* p, uint32_t v) {
    p[0] = static_cast<uint8_t>(v & 0xFF);
    p[1] = static_cast<uint8_t>((v >> 8) & 0xFF);
    p[2] = static_cast<uint8_t>((v >> 16) & 0xFF);
    p[3] = static_cast<uint8_t>((v >> 24) & 0xFF);
}

std::FILE* open_file_utf8(const std::filesystem::path& path, const wchar_t* mode) {
#ifdef _WIN32
    std::FILE* fp = nullptr;
    if (_wfopen_s(&fp, path.wstring().c_str(), mode) != 0) return nullptr;
    return fp;
#else
    (void)mode;
    return std::fopen(path.string().c_str(), "rb");
#endif
}

void build_float_wav_header(uint8_t hdr[58], uint32_t sample_rate, uint32_t data_bytes) {
    // Standard 58-byte IEEE Float WAV header (with fact chunk, compatible with soundfile/Windows).
    std::memcpy(hdr + 0, "RIFF", 4);
    write_u32(hdr + 4, 50 + data_bytes);
    std::memcpy(hdr + 8, "WAVE", 4);

    // fmt chunk (18 bytes payload for IEEE float)
    std::memcpy(hdr + 12, "fmt ", 4);
    write_u32(hdr + 16, 18);
    write_u16(hdr + 20, 3);  // WAVE_FORMAT_IEEE_FLOAT
    write_u16(hdr + 22, 1);  // Mono
    write_u32(hdr + 24, sample_rate);
    write_u32(hdr + 28, sample_rate * 4);
    write_u16(hdr + 32, 4);   // block align
    write_u16(hdr + 34, 32);  // bits per sample
    write_u16(hdr + 36, 0);   // cbSize

    // fact chunk (required by spec for non-PCM)
    std::memcpy(hdr + 38, "fact", 4);
    write_u32(hdr + 42, 4);
    write_u32(hdr + 46, data_bytes / 4);

    // data chunk
    std::memcpy(hdr + 50, "data", 4);
    write_u32(hdr + 54, data_bytes);
}

}  // namespace

bool read_wav_mono(const std::filesystem::path& path,
                   WavData& out,
                   std::string& err,
                   bool allow_downmix) {
    std::FILE* fp = open_file_utf8(path, L"rb");
    if (!fp) {
        err = "Failed to open WAV file: " + path.string();
        return false;
    }
    std::fseek(fp, 0, SEEK_END);
    const long sz = std::ftell(fp);
    std::fseek(fp, 0, SEEK_SET);
    if (sz < 44) {
        std::fclose(fp);
        err = "WAV file too small: " + path.string();
        return false;
    }
    std::vector<uint8_t> raw(static_cast<size_t>(sz));
    if (std::fread(raw.data(), 1, raw.size(), fp) != raw.size()) {
        std::fclose(fp);
        err = "Failed to read WAV file: " + path.string();
        return false;
    }
    std::fclose(fp);

    if (std::memcmp(raw.data(), "RIFF", 4) != 0 || std::memcmp(raw.data() + 8, "WAVE", 4) != 0) {
        err = "Not a RIFF/WAVE file: " + path.string();
        return false;
    }

    uint16_t audio_format = 0;
    uint16_t channels = 0;
    uint32_t sample_rate = 0;
    uint16_t bits_per_sample = 0;
    const uint8_t* data_ptr = nullptr;
    uint32_t data_size = 0;

    size_t pos = 12;
    while (pos + 8 <= raw.size()) {
        const char* id = reinterpret_cast<const char*>(raw.data() + pos);
        const uint32_t chunk_sz = read_u32(raw.data() + pos + 4);
        pos += 8;
        if (pos + chunk_sz > raw.size()) break;

        if (std::memcmp(id, "fmt ", 4) == 0 && chunk_sz >= 16) {
            audio_format = read_u16(raw.data() + pos + 0);
            channels = read_u16(raw.data() + pos + 2);
            sample_rate = read_u32(raw.data() + pos + 4);
            bits_per_sample = read_u16(raw.data() + pos + 14);
            if (audio_format == 0xFFFE && chunk_sz >= 40) {
                // WAVE_FORMAT_EXTENSIBLE: check SubFormat GUID first 2 bytes
                audio_format = read_u16(raw.data() + pos + 24);
            }
        } else if (std::memcmp(id, "data", 4) == 0) {
            data_ptr = raw.data() + pos;
            data_size = chunk_sz;
        }
        pos += chunk_sz + (chunk_sz & 1u);
    }

    if (!data_ptr || channels == 0 || sample_rate == 0) {
        err = "Invalid or incomplete WAV header: " + path.string();
        return false;
    }
    if (channels != 1 && !allow_downmix) {
        err = "Expected mono WAV (channels=" + std::to_string(channels) + "): " + path.string();
        return false;
    }

    const uint32_t bytes_per_sample = bits_per_sample / 8;
    if (bytes_per_sample == 0) {
        err = "Unsupported bits_per_sample in WAV.";
        return false;
    }
    const size_t total_frames = data_size / (bytes_per_sample * channels);
    out.sample_rate = sample_rate;
    out.channels = 1;
    out.samples.resize(total_frames);

    for (size_t i = 0; i < total_frames; ++i) {
        double acc = 0.0;
        for (uint16_t c = 0; c < channels; ++c) {
            const uint8_t* p = data_ptr + (i * channels + c) * bytes_per_sample;
            float val = 0.0f;
            if (audio_format == 3 && bits_per_sample == 32) {
                std::memcpy(&val, p, 4);
            } else if (audio_format == 1 && bits_per_sample == 16) {
                const int16_t s = static_cast<int16_t>(read_u16(p));
                val = static_cast<float>(s) / 32768.0f;
            } else if (audio_format == 1 && bits_per_sample == 24) {
                int32_t s = (static_cast<int32_t>(p[0])) |
                            (static_cast<int32_t>(p[1]) << 8) |
                            (static_cast<int32_t>(p[2]) << 16);
                if (s & 0x800000) s |= ~0xFFFFFF;
                val = static_cast<float>(s) / 8388608.0f;
            } else if (audio_format == 1 && bits_per_sample == 32) {
                const int32_t s = static_cast<int32_t>(read_u32(p));
                val = static_cast<float>(static_cast<double>(s) / 2147483648.0);
            } else {
                err = "Unsupported WAV format tag=" + std::to_string(audio_format) +
                      " bits=" + std::to_string(bits_per_sample);
                return false;
            }
            if (!std::isfinite(val)) {
                err = "WAV contains non-finite float samples.";
                return false;
            }
            acc += val;
        }
        out.samples[i] = static_cast<float>(acc / static_cast<double>(channels));
    }
    return true;
}

bool write_wav_mono_float(const std::filesystem::path& path,
                          uint32_t sample_rate,
                          std::span<const float> samples,
                          std::string& err) {
    StreamingWavWriter w;
    if (!w.open(path, sample_rate, err)) return false;
    if (!w.append(samples)) {
        err = "Failed to write WAV samples: " + path.string();
        return false;
    }
    if (!w.close()) {
        err = "Failed to finalize WAV header: " + path.string();
        return false;
    }
    return true;
}

StreamingWavWriter::~StreamingWavWriter() {
    if (fp_) close();
}

bool StreamingWavWriter::open(const std::filesystem::path& path, uint32_t sample_rate, std::string& err) {
    if (fp_) close();
    std::error_code ec;
    if (path.has_parent_path()) {
        std::filesystem::create_directories(path.parent_path(), ec);
    }
    fp_ = open_file_utf8(path, L"wb");
    if (!fp_) {
        err = "Failed to create WAV file: " + path.string();
        return false;
    }
    sample_rate_ = sample_rate;
    frames_written_ = 0;
    uint8_t hdr[58];
    build_float_wav_header(hdr, sample_rate_, 0);
    if (std::fwrite(hdr, 1, sizeof(hdr), fp_) != sizeof(hdr)) {
        std::fclose(fp_);
        fp_ = nullptr;
        err = "Failed to write initial WAV header.";
        return false;
    }
    return true;
}

bool StreamingWavWriter::append(std::span<const float> samples) {
    if (!fp_ || samples.empty()) return fp_ != nullptr;
    if (std::fwrite(samples.data(), sizeof(float), samples.size(), fp_) != samples.size()) {
        return false;
    }
    frames_written_ += samples.size();
    return true;
}

bool StreamingWavWriter::close() {
    if (!fp_) return true;
    const uint64_t bytes = frames_written_ * sizeof(float);
    const uint32_t clamped_bytes = static_cast<uint32_t>(std::min<uint64_t>(bytes, 0xFFFFFFFFu - 64u));
    uint8_t hdr[58];
    build_float_wav_header(hdr, sample_rate_, clamped_bytes);
    bool ok = (std::fseek(fp_, 0, SEEK_SET) == 0) &&
              (std::fwrite(hdr, 1, sizeof(hdr), fp_) == sizeof(hdr));
    if (std::fclose(fp_) != 0) ok = false;
    fp_ = nullptr;
    return ok;
}

}  // namespace onlyme
