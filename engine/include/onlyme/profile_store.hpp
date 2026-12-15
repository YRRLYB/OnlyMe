#pragma once

#include "onlyme/types.hpp"
#include <filesystem>
#include <string>

namespace onlyme {

// Stores/loads EnrolledProfile protected with Windows user-scoped DPAPI
// (CryptProtectData / CryptUnprotectData), bound to model_id + model_sha256.
class ProfileStore {
public:
    static std::filesystem::path default_profile_dir();
    static std::filesystem::path profile_path_for(const std::filesystem::path& dir,
                                                  const std::string& model_id);

    static bool save_encrypted(const std::filesystem::path& path,
                               const EnrolledProfile& profile,
                               std::string& err);

    static bool load_encrypted(const std::filesystem::path& path,
                               const std::string& expected_model_id,
                               const std::string& expected_model_sha256,
                               EnrolledProfile& out_profile,
                               std::string& err);

    static bool delete_profile(const std::filesystem::path& path, std::string& err);
};

}  // namespace onlyme
