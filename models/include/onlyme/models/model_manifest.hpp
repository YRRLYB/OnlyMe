#pragma once

#include <filesystem>
#include <string>
#include <vector>

namespace onlyme::models {

struct PinnedArtifact {
    std::string filename;
    std::string sha256;
};

struct ModelSpec {
    std::string key;           // "voxlock", "sc10", "agent10"
    std::string model_id;      // "voxlock-1.3.1-int8", "sc10-int8", "agent10-int8"
    std::string license;       // "Apache-2.0" or "other (evaluation-only, weights license TBD)"
    bool redistributable = false;
    bool has_native_gate = false;
    uint32_t default_chunk_ms = 10;
    std::string primary_sha256;
    std::vector<PinnedArtifact> files;
    uint32_t sample_rate = 16000;
    uint32_t samples_per_ms() const { return sample_rate / 1000; }
    bool supports_verification() const { return key == "voxlock" || key == "vox48"; }
};

const ModelSpec* find_model_spec(const std::string& key);

// Verifies every pinned file's SHA-256 under model_cache_root/<key>/.
bool verify_model_dir(const std::string& key,
                      const std::filesystem::path& cache_root,
                      std::filesystem::path& out_model_dir,
                      std::string& err);

}  // namespace onlyme::models
