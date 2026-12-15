#include "onlyme/models/voxlock_extractor.hpp"
#include "onlyme/models/model_manifest.hpp"
#include "onlyme/models/ort_runtime.hpp"
#include "onlyme/dsp_utils.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <numbers>

namespace onlyme::models {

VoxLockExtractor::VoxLockExtractor()
    : mem_info_(Ort::MemoryInfo::CreateCpu(OrtArenaAllocator, OrtMemTypeDefault)),
      state_shape_{6, 32, 256},
      h_(6 * 32 * 256, 0.0f),
      c_(6 * 32 * 256, 0.0f),
      ola_work_(kNfft + 100 * kHop, 0.0f),
      env_work_(kNfft + 100 * kHop, 0.0f) {
    for (uint32_t i = 0; i < kNfft; ++i) {
        const double w = 0.5 - 0.5 * std::cos(2.0 * std::numbers::pi * static_cast<double>(i) / static_cast<double>(kNfft));
        win2_[i] = static_cast<float>(w * w);
    }
    head_.reserve(2048);
    buf_.reserve(16384);
}

bool VoxLockExtractor::load_from_cache(const std::filesystem::path& cache_root,
                                       int intra_threads,
                                       std::string& err, bool verify, bool live, bool quality) {
    std::filesystem::path dir;
    if (!verify_model_dir("voxlock", cache_root, dir, err)) return false;

    chunk_session_ = create_cpu_ort_session(dir / "chunk_int8.onnx", intra_threads, err);
    if (!chunk_session_) return false;
    verifier_.reset();
    quality_ = quality;
    if (verify) {
        verifier_ = std::make_unique<SpeakerVerifier>();
        if (!verifier_->load(cache_root, live, err, quality)) return false;
    }

    // Read exact state tensor shape from the verified ONNX model (OnlyMe.md §9).
    try {
        const size_t n_in = chunk_session_->GetInputCount();
        Ort::AllocatorWithDefaultOptions alloc;
        for (size_t i = 0; i < n_in; ++i) {
            auto name = chunk_session_->GetInputNameAllocated(i, alloc);
            if (std::strcmp(name.get(), "h") == 0) {
                // TensorTypeAndShapeInfo borrows storage owned by TypeInfo.
                auto input_type = chunk_session_->GetInputTypeInfo(i);
                auto ti = input_type.GetTensorTypeAndShapeInfo();
                state_shape_ = ti.GetShape();
                size_t total = 1;
                for (int64_t d : state_shape_) total *= static_cast<size_t>(std::max<int64_t>(1, d));
                h_.assign(total, 0.0f);
                c_.assign(total, 0.0f);
                break;
            }
        }
    } catch (const Ort::Exception& e) {
        err = std::string("Failed inspecting VoxLock input shapes: ") + e.what();
        return false;
    }

    reset();
    return true;
}

bool VoxLockExtractor::enroll_from_audio(const std::filesystem::path& cache_root,
                                         std::span<const float> ref_3s_16k,
                                         EnrolledProfile& out_profile,
                                         std::string& err) {
    if (ref_3s_16k.size() != kSampleRate * 3) {
        err = "VoxLock enrollment requires exactly 48000 samples (3.0 s @ 16 kHz).";
        return false;
    }
    std::filesystem::path dir;
    if (!verify_model_dir("voxlock", cache_root, dir, err)) return false;
    const ModelSpec* spec = find_model_spec("voxlock");

    auto enroll_sess = create_cpu_ort_session(dir / "enroll.onnx", 1, err);
    if (!enroll_sess) return false;

    try {
        auto mem = Ort::MemoryInfo::CreateCpu(OrtArenaAllocator, OrtMemTypeDefault);
        std::array<int64_t, 2> in_shape = {1, static_cast<int64_t>(ref_3s_16k.size())};
        std::vector<float> in_copy(ref_3s_16k.begin(), ref_3s_16k.end());
        Ort::Value in_tensor = Ort::Value::CreateTensor<float>(
            mem, in_copy.data(), in_copy.size(), in_shape.data(), in_shape.size());

        const char* in_names[] = {"enroll"};
        const char* out_names[] = {"enroll_n", "k", "v"};
        auto outputs = enroll_sess->Run(Ort::RunOptions{nullptr}, in_names, &in_tensor, 1, out_names, 3);

        EnrolledProfile prof;
        prof.format_version = 1;
        prof.model_id = spec->model_id;
        prof.model_sha256 = spec->primary_sha256;
        prof.sample_rate = kSampleRate;
        prof.reference_rms_dbfs = static_cast<float>(linear_to_dbfs(compute_rms(ref_3s_16k)));
        prof.reference_peak_dbfs = static_cast<float>(linear_to_dbfs(compute_peak(ref_3s_16k)));
        prof.created_unix_sec = static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::seconds>(
                std::chrono::system_clock::now().time_since_epoch())
                .count());

        for (size_t i = 0; i < 3; ++i) {
            auto info = outputs[i].GetTensorTypeAndShapeInfo();
            NamedTensor nt;
            nt.name = out_names[i];
            nt.shape = info.GetShape();
            const size_t cnt = info.GetElementCount();
            const float* ptr = outputs[i].GetTensorData<float>();
            nt.data.assign(ptr, ptr + cnt);
            prof.tensors.push_back(std::move(nt));
        }

        out_profile = std::move(prof);
        return true;
    } catch (const Ort::Exception& e) {
        err = std::string("VoxLock enrollment inference failed: ") + e.what();
        return false;
    }
}

bool VoxLockExtractor::enroll_from_recording(const std::filesystem::path& cache_root,
                                             std::span<const float> audio, EnrolledProfile& out_profile,
                                             EnrollmentClipCheck& check, std::string& err) {
    std::vector<float> anchor;
    check = build_dense_voxlock_reference(audio, kSampleRate, anchor);
    if (!check.ok) {
        err = check.reason;
        return false;
    }
    EnrolledProfile profile;
    if (!enroll_from_audio(cache_root, anchor, profile, err)) return false;
    if (audio.size() > anchor.size()) {
        std::vector<float> active;
        const auto selected = select_active_enrollment_speech(audio, kSampleRate, 18, active);
        if (!selected.ok) {
            err = selected.reason;
            return false;
        }
        if (active.size() > anchor.size()) {
            SpeakerVerifier encoder;
            if (!encoder.load(cache_root, false, err) ||
                !encoder.add_long_reference(anchor, active, profile, err)) return false;
        }
    }
    out_profile = std::move(profile);
    return true;
}

ModelInfo VoxLockExtractor::info() const {
    return ModelInfo{
        kSampleRate,
        kHop,
        kNfft,
        quality_ ? kLookahead : 0,
        16384, quality_
    };
}

bool VoxLockExtractor::prepare(const EnrolledProfile& profile) {
    const ModelSpec* spec = find_model_spec("voxlock");
    if (!spec || !profile.valid_for(spec->model_id, spec->primary_sha256)) {
        prepared_ = false;
        return false;
    }
    const NamedTensor* t_en = nullptr;
    const NamedTensor* t_k = nullptr;
    const NamedTensor* t_v = nullptr;
    for (const auto& t : profile.tensors) {
        if (t.name == "enroll_n") t_en = &t;
        else if (t.name == "k") t_k = &t;
        else if (t.name == "v") t_v = &t;
    }
    if (!t_en || !t_k || !t_v || (verifier_ && !verifier_->prepare(t_en->data, &profile))) {
        prepared_ = false;
        return false;
    }
    enroll_n_ = t_en->data;
    enroll_n_shape_ = t_en->shape;
    enroll_k_ = t_k->data;
    enroll_k_shape_ = t_k->shape;
    enroll_v_ = t_v->data;
    enroll_v_shape_ = t_v->shape;
    prepared_ = true;
    reset();
    return true;
}

void VoxLockExtractor::reset_segment_buffers() noexcept {
    quiet_samples_ = 0;
    allow_idle_ = false;
    pending_audio_.fill(0);
    has_buf_ = false;
    head_.clear();
    buf_.clear();
    ola_.fill(0.0f);
    env_.fill(0.0f);
    dropped_ = 0;
    n_in_ = 0;
    n_out_ = 0;
}

void VoxLockExtractor::reset() noexcept {
    if (verifier_) verifier_->reset();
    std::fill(h_.begin(), h_.end(), 0.0f);
    std::fill(c_.begin(), c_.end(), 0.0f);
    reset_segment_buffers();
}

bool VoxLockExtractor::reset_short_term_state_keep_enrollment() noexcept {
    if (!prepared_) return false;
    if (verifier_) verifier_->reset();
    std::fill(h_.begin(), h_.end(), 0.0f);
    std::fill(c_.begin(), c_.end(), 0.0f);
    return true;
}

bool VoxLockExtractor::run_frames(size_t frames_per_run,
                                  std::span<float> out,
                                  uint32_t& produced_out) noexcept {
    produced_out = 0;
    if (!chunk_session_ || !prepared_) return false;

    static constexpr const char* kInNames[] = {"wav", "enroll_n", "k", "v", "h", "c"};
    static constexpr const char* kOutNames[] = {"frames", "h_out", "c_out"};

    try {
        while (has_buf_ && buf_.size() >= kNfft) {
            const size_t k_frames = std::min<size_t>(frames_per_run, 1 + (buf_.size() - kNfft) / kHop);
            const size_t seg_len = (k_frames - 1) * kHop + kNfft;

            std::array<int64_t, 2> wav_shape = {1, static_cast<int64_t>(seg_len)};
            std::array<Ort::Value, 6> inputs = {
                Ort::Value::CreateTensor<float>(mem_info_, buf_.data(), seg_len, wav_shape.data(), wav_shape.size()),
                Ort::Value::CreateTensor<float>(mem_info_, enroll_n_.data(), enroll_n_.size(), enroll_n_shape_.data(), enroll_n_shape_.size()),
                Ort::Value::CreateTensor<float>(mem_info_, enroll_k_.data(), enroll_k_.size(), enroll_k_shape_.data(), enroll_k_shape_.size()),
                Ort::Value::CreateTensor<float>(mem_info_, enroll_v_.data(), enroll_v_.size(), enroll_v_shape_.data(), enroll_v_shape_.size()),
                Ort::Value::CreateTensor<float>(mem_info_, h_.data(), h_.size(), state_shape_.data(), state_shape_.size()),
                Ort::Value::CreateTensor<float>(mem_info_, c_.data(), c_.size(), state_shape_.data(), state_shape_.size())
            };

            auto outputs = chunk_session_->Run(Ort::RunOptions{nullptr}, kInNames, inputs.data(), 6, kOutNames, 3);

            const float* fr = outputs[0].GetTensorData<float>();
            const float* h_new = outputs[1].GetTensorData<float>();
            const float* c_new = outputs[2].GetTensorData<float>();
            std::memcpy(h_.data(), h_new, h_.size() * sizeof(float));
            std::memcpy(c_.data(), c_new, c_.size() * sizeof(float));

            const size_t done = k_frames * kHop;
            const size_t work_len = kNfft + done;
            if (ola_work_.size() < work_len) {
                ola_work_.resize(work_len);
                env_work_.resize(work_len);
            }
            std::memcpy(ola_work_.data(), ola_.data(), kNfft * sizeof(float));
            std::fill_n(ola_work_.data() + kNfft, done, 0.0f);
            std::memcpy(env_work_.data(), env_.data(), kNfft * sizeof(float));
            std::fill_n(env_work_.data() + kNfft, done, 0.0f);

            for (size_t j = 0; j < k_frames; ++j) {
                const float* fj = fr + j * kNfft;
                float* op = ola_work_.data() + j * kHop;
                float* ep = env_work_.data() + j * kHop;
                for (uint32_t m = 0; m < kNfft; ++m) {
                    op[m] += fj[m];
                    ep[m] += win2_[m];
                }
            }

            const size_t cut = std::min(dropped_, done);
            dropped_ -= cut;
            const size_t emit_n = done - cut;
            if (produced_out + emit_n > out.size()) return false;

            for (size_t i = 0; i < emit_n; ++i) {
                const size_t idx = cut + i;
                const float e = env_work_[idx];
                const float y = (e > 1e-11f) ? (ola_work_[idx] / e) : ola_work_[idx];
                out[produced_out++] = y * kGain;
            }

            std::memcpy(ola_.data(), ola_work_.data() + done, kNfft * sizeof(float));
            std::memcpy(env_.data(), env_work_.data() + done, kNfft * sizeof(float));
            buf_.erase(buf_.begin(), buf_.begin() + static_cast<std::ptrdiff_t>(done));
        }
        return true;
    } catch (...) {
        return false;
    }
}

void VoxLockExtractor::delay_audio(std::span<float> audio) noexcept {
    if (!quality_ || audio.empty()) return;
    const auto next = std::min<size_t>(kLookahead, audio.size());
    std::array<float, kLookahead> tail;
    std::copy_n(audio.end() - next, next, tail.begin());
    if (audio.size() > kLookahead)
        std::move_backward(audio.begin(), audio.end() - kLookahead, audio.end());
    std::copy_n(pending_audio_.begin(), next, audio.begin());
    std::move(pending_audio_.begin() + next, pending_audio_.end(), pending_audio_.begin());
    std::copy_n(tail.begin(), next, pending_audio_.end() - next);
}

StepResult VoxLockExtractor::push(std::span<const float> in, std::span<float> out) noexcept {
    if (!prepared_ || !chunk_session_) return StepResult{0, std::nullopt, false};
    if (in.empty()) return StepResult{0, std::nullopt, true};

    try {
        n_in_ += in.size();
        if (!has_buf_) {
            head_.insert(head_.end(), in.begin(), in.end());
            if (head_.size() <= kPad) {
                return StepResult{0, std::nullopt, true};
            }
            // Exact torch.stft center reflect padding: head[1..PAD] reversed + head
            buf_.clear();
            buf_.reserve(kPad + head_.size());
            for (size_t i = kPad; i >= 1; --i) {
                buf_.push_back(head_[i]);
            }
            buf_.insert(buf_.end(), head_.begin(), head_.end());
            has_buf_ = true;
            dropped_ = kPad;
        } else {
            buf_.insert(buf_.end(), in.begin(), in.end());
        }

        constexpr size_t quiet_limit = kSampleRate * 4 / 10;
        const bool quiet = allow_idle_ && dropped_ == 0 && in.size() == 640 &&
                           buf_.size() == 640 + kNfft-kHop &&
                           compute_peak(buf_) < 0.005f && compute_rms(buf_) < 0.0014;
        quiet_samples_ = quiet ? std::min(quiet_limit, quiet_samples_ + in.size()) : 0;
        const bool idle = quiet_samples_ == quiet_limit;
        uint32_t produced = 0;
        if (idle) {
            // Retain the same history and Hann denominator as a silent push.
            // The next active input still advances from its original sample.
            if (out.size() < in.size()) return {};
            std::fill_n(out.begin(), in.size(), 0.0f);
            ola_.fill(0.0f);
            buf_.erase(buf_.begin(), buf_.begin()+640);
            produced = 640;
        } else if (!run_frames(100, out, produced)) {
            return StepResult{0, std::nullopt, false};
        }
        n_out_ += produced;
        // VoxLock does not output a native enrolled-speech probability head.
        StepResult result{produced, std::nullopt, true};
        result.idle_frame = idle;
        result.verifier_enabled = !!verifier_;
        if (verifier_ && produced && !verifier_->observe(out.first(produced), result.speaker_similarity))
            return StepResult{0, std::nullopt, false};
        // Let the verifier see the new speech while we play the prior block.
        delay_audio(out.first(produced));
        return result;
    } catch (...) {
        return StepResult{0, std::nullopt, false};
    }
}

StepResult VoxLockExtractor::flush(std::span<float> out) noexcept {
    if (!prepared_ || !chunk_session_) return StepResult{0, std::nullopt, false};
    if (!has_buf_) {
        reset_segment_buffers();
        return StepResult{0, std::nullopt, true};
    }

    try {
        // Exact reflect end padding matching voxlock/core.py Stream.flush():
        // x = concat([buf, buf[-PAD - 1 : -1][::-1]])
        const size_t orig_len = buf_.size();
        if (orig_len >= kPad + 1) {
            const size_t start = orig_len - kPad - 1;
            const size_t end = orig_len - 1;
            for (size_t i = end; i > start; --i) {
                buf_.push_back(buf_[i - 1]);
            }
        } else {
            buf_.insert(buf_.end(), kPad, 0.0f);
        }

        const size_t nfr = (buf_.size() >= kNfft) ? (1 + (buf_.size() - kNfft) / kHop) : 1;
        const size_t need_len = (nfr - 1) * kHop + kNfft;
        if (buf_.size() < need_len) {
            buf_.insert(buf_.end(), need_len - buf_.size(), 0.0f);
        }

        uint32_t produced = 0;
        if (!run_frames(100, out, produced)) {
            reset_segment_buffers();
            return StepResult{0, std::nullopt, false};
        }

        // Append remaining OLA tail and trim to exact (n_in_ - n_out_).
        const size_t remaining_needed = (n_in_ > n_out_) ? (n_in_ - n_out_) : 0;
        if (produced < remaining_needed) {
            const size_t tail_take = std::min<size_t>(kNfft, remaining_needed - produced);
            if (produced + tail_take > out.size()) {
                reset_segment_buffers();
                return StepResult{0, std::nullopt, false};
            }
            for (size_t i = 0; i < tail_take; ++i) {
                const float e = env_[i];
                const float y = (e > 1e-11f) ? (ola_[i] / e) : ola_[i];
                out[produced++] = y * kGain;
            }
        }
        if (produced > remaining_needed) {
            produced = static_cast<uint32_t>(remaining_needed);
        }

        if (quality_) {
            if (produced + kLookahead > out.size()) return {0, std::nullopt, false};
            delay_audio(out.first(produced));
            std::copy(pending_audio_.begin(), pending_audio_.end(), out.begin() + produced);
            produced += kLookahead;
        }
        reset_segment_buffers();
        return StepResult{produced, std::nullopt, true, std::nullopt, !!verifier_};
    } catch (...) {
        reset_segment_buffers();
        return StepResult{0, std::nullopt, false};
    }
}

}  // namespace onlyme::models
