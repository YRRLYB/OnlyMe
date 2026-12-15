#include "onlyme/profile_store.hpp"

#include <cstring>
#include <fstream>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <dpapi.h>
#include <shlobj.h>
#endif

namespace onlyme {

namespace {

constexpr uint8_t kMagic[8] = {'O', 'M', 'P', 'R', 'O', 'F', '0', '1'};

void append_bytes(std::vector<uint8_t>& dst, const void* src, size_t n) {
    const auto* b = static_cast<const uint8_t*>(src);
    dst.insert(dst.end(), b, b + n);
}

void append_u32(std::vector<uint8_t>& dst, uint32_t v) { append_bytes(dst, &v, sizeof(v)); }
void append_u64(std::vector<uint8_t>& dst, uint64_t v) { append_bytes(dst, &v, sizeof(v)); }
void append_i64(std::vector<uint8_t>& dst, int64_t v) { append_bytes(dst, &v, sizeof(v)); }
void append_f32(std::vector<uint8_t>& dst, float v) { append_bytes(dst, &v, sizeof(v)); }

void append_string(std::vector<uint8_t>& dst, const std::string& s) {
    append_u32(dst, static_cast<uint32_t>(s.size()));
    append_bytes(dst, s.data(), s.size());
}

struct Reader {
    const uint8_t* p;
    size_t rem;

    bool read(void* out, size_t n) {
        if (n > rem) return false;
        std::memcpy(out, p, n);
        p += n;
        rem -= n;
        return true;
    }
    bool u32(uint32_t& v) { return read(&v, sizeof(v)); }
    bool u64(uint64_t& v) { return read(&v, sizeof(v)); }
    bool i64(int64_t& v) { return read(&v, sizeof(v)); }
    bool f32(float& v) { return read(&v, sizeof(v)); }
    bool str(std::string& s) {
        uint32_t n = 0;
        if (!u32(n) || n > rem || n > 1024 * 1024) return false;
        s.assign(reinterpret_cast<const char*>(p), n);
        p += n;
        rem -= n;
        return true;
    }
};

std::vector<uint8_t> serialize_profile(const EnrolledProfile& p) {
    std::vector<uint8_t> buf;
    buf.reserve(4096);
    append_bytes(buf, kMagic, sizeof(kMagic));
    append_u32(buf, p.format_version);
    append_string(buf, p.model_id);
    append_string(buf, p.model_sha256);
    append_u32(buf, p.sample_rate);
    append_f32(buf, p.reference_rms_dbfs);
    append_f32(buf, p.reference_peak_dbfs);
    append_u64(buf, p.created_unix_sec);
    append_u32(buf, static_cast<uint32_t>(p.tensors.size()));
    for (const auto& t : p.tensors) {
        append_string(buf, t.name);
        append_u32(buf, static_cast<uint32_t>(t.shape.size()));
        for (int64_t d : t.shape) append_i64(buf, d);
        append_u32(buf, static_cast<uint32_t>(t.data.size()));
        append_bytes(buf, t.data.data(), t.data.size() * sizeof(float));
    }
    return buf;
}

bool deserialize_profile(const uint8_t* data, size_t size, EnrolledProfile& out) {
    Reader r{data, size};
    uint8_t magic[8];
    if (!r.read(magic, sizeof(magic)) || std::memcmp(magic, kMagic, sizeof(kMagic)) != 0) {
        return false;
    }
    EnrolledProfile p;
    uint32_t n_tensors = 0;
    if (!r.u32(p.format_version) ||
        !r.str(p.model_id) ||
        !r.str(p.model_sha256) ||
        !r.u32(p.sample_rate) ||
        !r.f32(p.reference_rms_dbfs) ||
        !r.f32(p.reference_peak_dbfs) ||
        !r.u64(p.created_unix_sec) ||
        !r.u32(n_tensors) ||
        n_tensors > 256) {
        return false;
    }
    p.tensors.resize(n_tensors);
    for (uint32_t i = 0; i < n_tensors; ++i) {
        auto& t = p.tensors[i];
        uint32_t ndim = 0;
        uint32_t nelem = 0;
        if (!r.str(t.name) || !r.u32(ndim) || ndim > 16) return false;
        t.shape.resize(ndim);
        for (uint32_t d = 0; d < ndim; ++d) {
            if (!r.i64(t.shape[d])) return false;
        }
        if (!r.u32(nelem) || nelem > 16 * 1024 * 1024) return false;
        t.data.resize(nelem);
        if (!r.read(t.data.data(), nelem * sizeof(float))) return false;
    }
    out = std::move(p);
    return r.rem == 0;
}

}  // namespace

std::filesystem::path ProfileStore::default_profile_dir() {
#ifdef _WIN32
    PWSTR appdata = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &appdata))) {
        std::filesystem::path dir = std::filesystem::path(appdata) / L"OnlyMe" / L"profiles";
        CoTaskMemFree(appdata);
        return dir;
    }
#endif
    return std::filesystem::current_path() / "profiles";
}

std::filesystem::path ProfileStore::profile_path_for(const std::filesystem::path& dir,
                                                     const std::string& model_id) {
    return dir / (model_id + ".omprof");
}

bool ProfileStore::save_encrypted(const std::filesystem::path& path,
                                  const EnrolledProfile& profile,
                                  std::string& err) {
    const auto plain = serialize_profile(profile);
    std::error_code ec;
    if (path.has_parent_path()) {
        std::filesystem::create_directories(path.parent_path(), ec);
    }

#ifdef _WIN32
    DATA_BLOB in_blob{};
    in_blob.pbData = const_cast<BYTE*>(plain.data());
    in_blob.cbData = static_cast<DWORD>(plain.size());

    // Bind DPAPI entropy to model_id so ciphertext cannot be swapped across models.
    DATA_BLOB entropy{};
    entropy.pbData = reinterpret_cast<BYTE*>(const_cast<char*>(profile.model_id.data()));
    entropy.cbData = static_cast<DWORD>(profile.model_id.size());

    DATA_BLOB out_blob{};
    if (!CryptProtectData(&in_blob,
                          L"OnlyMe Enrolled Voice Profile",
                          &entropy,
                          nullptr,
                          nullptr,
                          CRYPTPROTECT_UI_FORBIDDEN,
                          &out_blob)) {
        err = "DPAPI CryptProtectData failed (error=" + std::to_string(GetLastError()) + ").";
        return false;
    }

    // Write beside the destination so failed updates leave the prior enrollment intact.
    auto pending = path;
    pending += L"." + std::to_wstring(GetCurrentProcessId()) + L"." +
               std::to_wstring(GetCurrentThreadId()) + L".tmp";
    HANDLE file = CreateFileW(pending.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    DWORD written = 0;
    bool ok = file != INVALID_HANDLE_VALUE &&
              WriteFile(file, out_blob.pbData, out_blob.cbData, &written, nullptr) &&
              written == out_blob.cbData && FlushFileBuffers(file);
    LocalFree(out_blob.pbData);
    if (file != INVALID_HANDLE_VALUE) {
        CloseHandle(file);
        if (ok) ok = MoveFileExW(pending.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0;
        if (!ok) DeleteFileW(pending.c_str());
    }
    if (!ok) {
        err = "Failed to save encrypted profile. Previous profile was not replaced.";
        return false;
    }
    return true;
#else
    std::ofstream ofs(path, std::ios::binary | std::ios::trunc);
    if (!ofs.write(reinterpret_cast<const char*>(plain.data()), plain.size())) {
        err = "Failed to write profile.";
        return false;
    }
    return true;
#endif
}

bool ProfileStore::load_encrypted(const std::filesystem::path& path,
                                  const std::string& expected_model_id,
                                  const std::string& expected_model_sha256,
                                  EnrolledProfile& out_profile,
                                  std::string& err) {
    std::ifstream ifs(path, std::ios::binary | std::ios::ate);
    if (!ifs.is_open()) {
        err = "Enrolled profile not found: " + path.string();
        return false;
    }
    const auto sz = ifs.tellg();
    if (sz <= 0 || sz > 64 * 1024 * 1024) {
        err = "Invalid profile file size.";
        return false;
    }
    std::vector<uint8_t> cipher(static_cast<size_t>(sz));
    ifs.seekg(0);
    if (!ifs.read(reinterpret_cast<char*>(cipher.data()), sz)) {
        err = "Failed to read profile file.";
        return false;
    }

#ifdef _WIN32
    DATA_BLOB in_blob{};
    in_blob.pbData = cipher.data();
    in_blob.cbData = static_cast<DWORD>(cipher.size());

    DATA_BLOB entropy{};
    entropy.pbData = reinterpret_cast<BYTE*>(const_cast<char*>(expected_model_id.data()));
    entropy.cbData = static_cast<DWORD>(expected_model_id.size());

    DATA_BLOB plain_blob{};
    if (!CryptUnprotectData(&in_blob,
                            nullptr,
                            &entropy,
                            nullptr,
                            nullptr,
                            CRYPTPROTECT_UI_FORBIDDEN,
                            &plain_blob)) {
        err = "DPAPI CryptUnprotectData failed (wrong user, corrupted file, or model mismatch).";
        return false;
    }

    EnrolledProfile parsed;
    const bool parsed_ok = deserialize_profile(plain_blob.pbData, plain_blob.cbData, parsed);
    SecureZeroMemory(plain_blob.pbData, plain_blob.cbData);
    LocalFree(plain_blob.pbData);
    if (!parsed_ok) {
        err = "Corrupted profile payload.";
        return false;
    }
#else
    EnrolledProfile parsed;
    if (!deserialize_profile(cipher.data(), cipher.size(), parsed)) {
        err = "Corrupted profile payload.";
        return false;
    }
#endif

    if (!parsed.valid_for(expected_model_id, expected_model_sha256)) {
        err = "Profile model/version/SHA-256 mismatch (expected " + expected_model_id +
              ", got " + parsed.model_id + "). Re-enrollment required.";
        return false;
    }
    out_profile = std::move(parsed);
    return true;
}

bool ProfileStore::delete_profile(const std::filesystem::path& path, std::string& err) {
    std::error_code ec;
    if (!std::filesystem::exists(path, ec)) return true;
    // Overwrite before unlinking for basic privacy hygiene.
    {
        std::fstream fs(path, std::ios::binary | std::ios::in | std::ios::out);
        if (fs.is_open()) {
            fs.seekp(0, std::ios::end);
            const auto sz = fs.tellp();
            if (sz > 0) {
                std::vector<char> zeros(static_cast<size_t>(sz), 0);
                fs.seekp(0);
                fs.write(zeros.data(), sz);
                fs.flush();
            }
        }
    }
    if (!std::filesystem::remove(path, ec)) {
        err = "Failed to remove profile: " + ec.message();
        return false;
    }
    return true;
}

}  // namespace onlyme
