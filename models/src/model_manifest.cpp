#include "onlyme/models/model_manifest.hpp"
#include "onlyme/models/sha256.hpp"

namespace onlyme::models {

namespace {

const std::vector<ModelSpec>& all_specs() {
    static const std::vector<ModelSpec> specs = {
        ModelSpec{
            "vox48", "voxdesk-48k-int8-v1", "VoxDesk (noncommercial only)", false, false, 8,
            "eea6eff69b9fb0df4c186f183393c73b5535075548370c3c6758429f1b27491a",
            {
                {"enroll48.onnx", "1c119f67cb4a629e4996c509542652e96e97a2bb183a82c7135f0a6bee01d6af"},
                {"chunk48_int8_1.onnx", "eea6eff69b9fb0df4c186f183393c73b5535075548370c3c6758429f1b27491a"}
            }, 48000
        },
        ModelSpec{
            "voxlock",
            "voxlock-1.3.1-int8",
            "Apache-2.0",
            true,
            false,
            40,
            "c50ffdc8d723fd4f91cb08889f3d0143491f95967b705f35c444a0b4afe88172",
            {
                {"enroll.onnx", "81f305c9b7a32f13d1401f53bb4c6301826a607c9e807e60912f36ef1b9fae29"},
                {"chunk_int8.onnx", "c50ffdc8d723fd4f91cb08889f3d0143491f95967b705f35c444a0b4afe88172"}
            }
        },
        ModelSpec{
            "sc10",
            "sc10-int8",
            "other (evaluation-only; upstream weights license TBD)",
            false,
            false,
            10,
            "125b1bab05eb0d19cf1e5b271c0fc6e13708e81693534778256266d2356c07dd",
            {
                {"config.json", "e07db8fee1d4f909d85fbe156db97f09b5e9b05b16246e6ff2e59906270a93d4"},
                {"enroll.onnx", "7ef5dffece521ceae4a4f75576f4f59b67d66b271299565c0fceae63e61b960b"},
                {"step.onnx", "125b1bab05eb0d19cf1e5b271c0fc6e13708e81693534778256266d2356c07dd"}
            }
        },
        ModelSpec{
            "agent10",
            "agent10-int8",
            "other (evaluation-only; upstream weights license TBD)",
            false,
            true,
            10,
            "e7560952f72dc4582f584034c1fc9aba060a689217a3f7353dfe6179d6cddb10",
            {
                {"config.json", "0bfbd62ccc4f744d635db90ff0c48df9c25e86b988705678991274e15ced6a05"},
                {"enroll.onnx", "9c7d8e5af26b16a129bf1165a235cb426308bf27dd3f93b600481ee43bb79b9f"},
                {"step.onnx", "e7560952f72dc4582f584034c1fc9aba060a689217a3f7353dfe6179d6cddb10"}
            }
        }
    };
    return specs;
}

}  // namespace

const ModelSpec* find_model_spec(const std::string& key) {
    for (const auto& s : all_specs()) {
        if (s.key == key || s.model_id == key) return &s;
    }
    return nullptr;
}

bool verify_model_dir(const std::string& key,
                      const std::filesystem::path& cache_root,
                      std::filesystem::path& out_model_dir,
                      std::string& err) {
    const ModelSpec* spec = find_model_spec(key);
    if (!spec) {
        err = "Unknown model key: " + key + " (supported: vox48, voxlock, sc10, agent10)";
        return false;
    }
    const auto dir = cache_root / spec->key;
    for (const auto& f : spec->files) {
        const auto path = dir / f.filename;
        if (!std::filesystem::is_regular_file(path)) {
            err = "Missing pinned model file: " + path.string() +
                  (key == "vox48" ? ". Fetch via tools/prepare_vox48.py --fetch" :
                   ". Fetch via bench/prepare.py --fetch " + spec->key);
            return false;
        }
        std::string got;
        if (!sha256_file_hex(path, got, err)) return false;
        if (got != f.sha256) {
            err = "SHA-256 mismatch for " + path.string() +
                  " (expected " + f.sha256 + ", got " + got + ")";
            return false;
        }
    }
    out_model_dir = dir;
    return true;
}

}  // namespace onlyme::models
