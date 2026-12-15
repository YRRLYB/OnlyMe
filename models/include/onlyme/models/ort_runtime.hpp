#pragma once

#include <onnxruntime_cxx_api.h>
#include <filesystem>
#include <memory>
#include <string>

namespace onlyme::models {

Ort::Env& shared_ort_env();

// Creates a CPU-only, ORT_SEQUENTIAL session (spinning disabled by default per OnlyMe.md §4).
std::unique_ptr<Ort::Session> create_cpu_ort_session(const std::filesystem::path& onnx_path,
                                                     int intra_threads,
                                                     std::string& err,
                                                     bool allow_spinning = false);

}  // namespace onlyme::models
