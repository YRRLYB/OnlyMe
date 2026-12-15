#include "onlyme/models/ort_runtime.hpp"

namespace onlyme::models {

Ort::Env& shared_ort_env() {
    static Ort::Env env(ORT_LOGGING_LEVEL_WARNING, "OnlyMe");
    return env;
}

std::unique_ptr<Ort::Session> create_cpu_ort_session(const std::filesystem::path& onnx_path,
                                                     int intra_threads,
                                                     std::string& err,
                                                     bool allow_spinning) {
    try {
        Ort::SessionOptions opts;
        opts.SetExecutionMode(ExecutionMode::ORT_SEQUENTIAL);
        opts.SetIntraOpNumThreads(intra_threads > 0 ? intra_threads : 1);
        opts.SetInterOpNumThreads(1);
        opts.SetGraphOptimizationLevel(GraphOptimizationLevel::ORT_ENABLE_ALL);
        // Keep spinning disabled by default so idle workers never waste gaming CPU cycles.
        opts.AddConfigEntry("session.intra_op.allow_spinning", allow_spinning ? "1" : "0");
        opts.AddConfigEntry("session.inter_op.allow_spinning", "0");
#ifdef _WIN32
        return std::make_unique<Ort::Session>(shared_ort_env(), onnx_path.wstring().c_str(), opts);
#else
        return std::make_unique<Ort::Session>(shared_ort_env(), onnx_path.string().c_str(), opts);
#endif
    } catch (const Ort::Exception& e) {
        err = std::string("ONNX Runtime failed to load ") + onnx_path.string() + ": " + e.what();
        return nullptr;
    }
}

}  // namespace onlyme::models
