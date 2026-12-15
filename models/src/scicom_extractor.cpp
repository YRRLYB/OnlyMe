#include "onlyme/models/scicom_extractor.hpp"
#include "onlyme/models/model_manifest.hpp"
#include "onlyme/models/ort_runtime.hpp"
#include "onlyme/dsp_utils.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <numbers>

namespace onlyme::models {

namespace {

constexpr std::array<std::array<int64_t, 3>, 6> kLstmShapes = {{
    {1, 32, 128},
    {1, 32, 128},
    {1, 32, 128},
    {1, 32, 128},
    {1, 1, 256},
    {1, 1, 256}
}};

constexpr std::array<const char*, 24> kStepInNames = {
    "re", "im", "emb", "cos", "sin", "bias",
    "k0", "v0", "k1", "v1", "k2", "v2", "k3", "v3", "k4", "v4", "k5", "v5",
    "hb0", "cb0", "hb1", "cb1", "hm0", "cm0"
};

constexpr std::array<const char*, 11> kStepOutNamesGate = {
    "yre", "yim", "knew", "vnew",
    "hb0_out", "cb0_out", "hb1_out", "cb1_out", "hm0_out", "cm0_out",
    "gate"
};

}  // namespace

ScicomExtractor::ScicomExtractor(std::string model_key)
    : model_key_(std::move(model_key)),
      mem_info_(Ort::MemoryInfo::CreateCpu(OrtArenaAllocator, OrtMemTypeDefault)) {
    for (uint32_t i = 0; i < kWin; ++i) {
        const double w = 0.5 - 0.5 * std::cos(2.0 * std::numbers::pi * static_cast<double>(i) / static_cast<double>(kWin));
        sqrt_hann_[i] = static_cast<float>(std::sqrt(std::max(0.0, w)));
    }
    double ola_sum = 0.0;
    for (uint32_t n = 0; n < kWin; ++n) {
        double v = 0.0;
        for (uint32_t k = 0; k < kWin; k += kHop) {
            const uint32_t idx = (n + kWin - k) % kWin;
            const double w = static_cast<double>(sqrt_hann_[idx]);
            v += w * w;
        }
        ola_sum += v;
    }
    ola_norm_ = static_cast<float>(ola_sum / static_cast<double>(kWin));

    for (uint32_t i = 0; i < kRopeDim; ++i) {
        rope_inv_[i] = std::pow(10000.0, -static_cast<double>(2 * i) / static_cast<double>(kHeadDim));
    }

    const size_t ring_elems = static_cast<size_t>(kHeads) * kRing * kHeadDim;
    for (uint32_t l = 0; l < kLayers; ++l) {
        k_ring_[l].assign(ring_elems, 0.0f);
        v_ring_[l].assign(ring_elems, 0.0f);
    }
    for (size_t i = 0; i < 6; ++i) {
        const size_t sz = static_cast<size_t>(kLstmShapes[i][0] * kLstmShapes[i][1] * kLstmShapes[i][2]);
        lstm_states_[i].assign(sz, 0.0f);
    }

    pending_.reserve(4096);
    step_x_.resize(kDelay + max_frames_ * kHop, 0.0f);
    re_buf_.resize(max_frames_ * kBins, 0.0f);
    im_buf_.resize(max_frames_ * kBins, 0.0f);
    cos_buf_.resize(max_frames_ * kRopeDim, 0.0f);
    sin_buf_.resize(max_frames_ * kRopeDim, 0.0f);
    bias_buf_.resize(max_frames_ * (kRing + max_frames_), 0.0f);
    acc_buf_.resize((max_frames_ - 1) * kHop + kWin, 0.0f);
}

bool ScicomExtractor::load_from_cache(const std::filesystem::path& cache_root,
                                      int intra_threads,
                                      std::string& err) {
    const ModelSpec* spec = find_model_spec(model_key_);
    if (!spec || (spec->key != "sc10" && spec->key != "agent10")) {
        err = "ScicomExtractor only supports sc10 or agent10.";
        return false;
    }
    std::filesystem::path dir;
    if (!verify_model_dir(spec->key, cache_root, dir, err)) return false;

    model_id_ = spec->model_id;
    primary_sha256_ = spec->primary_sha256;
    has_gate_out_ = spec->has_native_gate;

    step_session_ = create_cpu_ort_session(dir / "step.onnx", intra_threads, err);
    if (!step_session_) return false;

    reset();
    return true;
}

bool ScicomExtractor::enroll_from_audio(const std::string& model_key,
                                        const std::filesystem::path& cache_root,
                                        std::span<const float> ref_3s_16k,
                                        EnrolledProfile& out_profile,
                                        std::string& err) {
    const ModelSpec* spec = find_model_spec(model_key);
    if (!spec || (spec->key != "sc10" && spec->key != "agent10")) {
        err = "ScicomExtractor enrollment only supports sc10 or agent10.";
        return false;
    }
    if (ref_3s_16k.size() < kSampleRate) {
        err = "Enrollment audio too short.";
        return false;
    }
    std::filesystem::path dir;
    if (!verify_model_dir(spec->key, cache_root, dir, err)) return false;

    auto enroll_sess = create_cpu_ort_session(dir / "enroll.onnx", 1, err);
    if (!enroll_sess) return false;

    // Exact match to onnx_stream.py OnnxStream.embed():
    // x = pad(clip, (delay, delay + (-S) % hop))
    const size_t S = ref_3s_16k.size();
    const size_t tail_rem = (kHop - (S % kHop)) % kHop;
    std::vector<float> padded(kDelay + S + kDelay + tail_rem, 0.0f);
    std::memcpy(padded.data() + kDelay, ref_3s_16k.data(), S * sizeof(float));

    const size_t T = (padded.size() - kWin) / kHop + 1;
    std::array<float, kWin> w{};
    for (uint32_t i = 0; i < kWin; ++i) {
        const double h = 0.5 - 0.5 * std::cos(2.0 * std::numbers::pi * static_cast<double>(i) / static_cast<double>(kWin));
        w[i] = static_cast<float>(std::sqrt(std::max(0.0, h)));
    }

    RealDft320 dft;
    std::vector<float> logpow(T * kBins, 0.0f);
    std::vector<float> mask(T, 0.0f);
    const size_t valid_frames = std::min(T, std::max<size_t>(1, S / kHop));

    std::array<float, kWin> frame{};
    std::array<float, kBins> re{};
    std::array<float, kBins> im{};
    for (size_t t = 0; t < T; ++t) {
        const float* src = padded.data() + t * kHop;
        for (uint32_t n = 0; n < kWin; ++n) frame[n] = src[n] * w[n];
        dft.rfft(frame, re, im);
        float* lp = logpow.data() + t * kBins;
        for (uint32_t b = 0; b < kBins; ++b) {
            lp[b] = std::log(re[b] * re[b] + im[b] * im[b] + 1e-8f);
        }
        mask[t] = (t < valid_frames) ? 1.0f : 0.0f;
    }

    try {
        auto mem = Ort::MemoryInfo::CreateCpu(OrtArenaAllocator, OrtMemTypeDefault);
        std::array<int64_t, 3> lp_shape = {1, static_cast<int64_t>(T), kBins};
        std::array<int64_t, 2> mk_shape = {1, static_cast<int64_t>(T)};
        std::array<Ort::Value, 2> inputs = {
            Ort::Value::CreateTensor<float>(mem, logpow.data(), logpow.size(), lp_shape.data(), lp_shape.size()),
            Ort::Value::CreateTensor<float>(mem, mask.data(), mask.size(), mk_shape.data(), mk_shape.size())
        };
        const char* in_names[] = {"logpow", "mask"};
        const char* out_names[] = {"emb"};
        auto outputs = enroll_sess->Run(Ort::RunOptions{nullptr}, in_names, inputs.data(), 2, out_names, 1);

        const float* emb_ptr = outputs[0].GetTensorData<float>();
        auto info = outputs[0].GetTensorTypeAndShapeInfo();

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

        NamedTensor nt;
        nt.name = "emb";
        nt.shape = info.GetShape();
        nt.data.assign(emb_ptr, emb_ptr + info.GetElementCount());
        prof.tensors.push_back(std::move(nt));

        out_profile = std::move(prof);
        return true;
    } catch (const Ort::Exception& e) {
        err = std::string("Scicom enrollment inference failed: ") + e.what();
        return false;
    }
}

ModelInfo ScicomExtractor::info() const {
    return ModelInfo{
        kSampleRate,
        kHop,
        kWin,
        kDelay,
        max_frames_ * kHop * 2
    };
}

bool ScicomExtractor::prepare(const EnrolledProfile& profile) {
    if (!profile.valid_for(model_id_, primary_sha256_)) {
        prepared_ = false;
        return false;
    }
    const NamedTensor* t_emb = nullptr;
    for (const auto& t : profile.tensors) {
        if (t.name == "emb" && t.data.size() == kEmbDim) {
            t_emb = &t;
            break;
        }
    }
    if (!t_emb) {
        prepared_ = false;
        return false;
    }
    std::memcpy(emb_.data(), t_emb->data.data(), kEmbDim * sizeof(float));
    prepared_ = true;
    reset();
    return true;
}

void ScicomExtractor::reset() noexcept {
    inbuf_.fill(0.0f);
    outbuf_.fill(0.0f);
    pending_.clear();
    pos_.fill(-1);
    t_ = 0;
    for (uint32_t l = 0; l < kLayers; ++l) {
        std::fill(k_ring_[l].begin(), k_ring_[l].end(), 0.0f);
        std::fill(v_ring_[l].begin(), v_ring_[l].end(), 0.0f);
    }
    for (auto& st : lstm_states_) {
        std::fill(st.begin(), st.end(), 0.0f);
    }
}

bool ScicomExtractor::reset_short_term_state_keep_enrollment() noexcept {
    if (!prepared_) return false;
    // Clear short-term transformer KV cache & LSTM memory while keeping fixed emb_ intact.
    pos_.fill(-1);
    t_ = 0;
    for (uint32_t l = 0; l < kLayers; ++l) {
        std::fill(k_ring_[l].begin(), k_ring_[l].end(), 0.0f);
        std::fill(v_ring_[l].begin(), v_ring_[l].end(), 0.0f);
    }
    for (auto& st : lstm_states_) {
        std::fill(st.begin(), st.end(), 0.0f);
    }
    return true;
}

bool ScicomExtractor::run_step_frames(size_t c_frames,
                                      std::span<const float> chunk,
                                      std::span<float> out,
                                      std::optional<float>& prob_out) noexcept {
    if (!step_session_ || !prepared_ || c_frames == 0 || c_frames > max_frames_) return false;
    if (out.size() < c_frames * kHop) return false;

    const size_t x_len = kDelay + c_frames * kHop;
    std::memcpy(step_x_.data(), inbuf_.data(), kDelay * sizeof(float));
    std::memcpy(step_x_.data() + kDelay, chunk.data(), c_frames * kHop * sizeof(float));
    std::memcpy(inbuf_.data(), step_x_.data() + x_len - kDelay, kDelay * sizeof(float));

    // STFT analysis of C frames
    std::array<float, kWin> frame{};
    for (size_t c = 0; c < c_frames; ++c) {
        const float* src = step_x_.data() + c * kHop;
        for (uint32_t n = 0; n < kWin; ++n) frame[n] = src[n] * sqrt_hann_[n];
        dft_.rfft(frame,
                  std::span<float, kBins>(re_buf_.data() + c * kBins, kBins),
                  std::span<float, kBins>(im_buf_.data() + c * kBins, kBins));
    }

    // RoPE cos/sin and causal sliding attention bias
    const double two_pi = 2.0 * std::numbers::pi;
    const size_t rc = kRing + c_frames;
    for (size_t c = 0; c < c_frames; ++c) {
        const int64_t p = t_ + static_cast<int64_t>(c);
        for (uint32_t i = 0; i < kRopeDim; ++i) {
            const double ang = std::fmod(static_cast<double>(p) * rope_inv_[i], two_pi);
            cos_buf_[c * kRopeDim + i] = static_cast<float>(std::cos(ang));
            sin_buf_[c * kRopeDim + i] = static_cast<float>(std::sin(ang));
        }
        float* brow = bias_buf_.data() + c * rc;
        for (uint32_t r = 0; r < kRing; ++r) {
            const bool allow = (pos_[r] >= 0) && (pos_[r] > p - static_cast<int64_t>(kWindow));
            brow[r] = allow ? 0.0f : -1e9f;
        }
        for (size_t c2 = 0; c2 < c_frames; ++c2) {
            brow[kRing + c2] = (c2 <= c) ? 0.0f : -1e9f;
        }
    }

    try {
        std::array<int64_t, 3> spec_shape = {1, static_cast<int64_t>(c_frames), kBins};
        std::array<int64_t, 2> emb_shape = {1, kEmbDim};
        std::array<int64_t, 2> rope_shape = {static_cast<int64_t>(c_frames), kRopeDim};
        std::array<int64_t, 4> bias_shape = {1, 1, static_cast<int64_t>(c_frames), static_cast<int64_t>(rc)};
        std::array<int64_t, 4> kv_shape = {1, kHeads, kRing, kHeadDim};

        std::vector<Ort::Value> inputs;
        inputs.reserve(24);
        inputs.push_back(Ort::Value::CreateTensor<float>(mem_info_, re_buf_.data(), c_frames * kBins, spec_shape.data(), 3));
        inputs.push_back(Ort::Value::CreateTensor<float>(mem_info_, im_buf_.data(), c_frames * kBins, spec_shape.data(), 3));
        inputs.push_back(Ort::Value::CreateTensor<float>(mem_info_, emb_.data(), emb_.size(), emb_shape.data(), 2));
        inputs.push_back(Ort::Value::CreateTensor<float>(mem_info_, cos_buf_.data(), c_frames * kRopeDim, rope_shape.data(), 2));
        inputs.push_back(Ort::Value::CreateTensor<float>(mem_info_, sin_buf_.data(), c_frames * kRopeDim, rope_shape.data(), 2));
        inputs.push_back(Ort::Value::CreateTensor<float>(mem_info_, bias_buf_.data(), c_frames * rc, bias_shape.data(), 4));
        for (uint32_t l = 0; l < kLayers; ++l) {
            inputs.push_back(Ort::Value::CreateTensor<float>(mem_info_, k_ring_[l].data(), k_ring_[l].size(), kv_shape.data(), 4));
            inputs.push_back(Ort::Value::CreateTensor<float>(mem_info_, v_ring_[l].data(), v_ring_[l].size(), kv_shape.data(), 4));
        }
        for (size_t s = 0; s < 6; ++s) {
            inputs.push_back(Ort::Value::CreateTensor<float>(
                mem_info_, lstm_states_[s].data(), lstm_states_[s].size(), kLstmShapes[s].data(), 3));
        }

        const size_t n_outs = has_gate_out_ ? 11 : 10;
        auto outputs = step_session_->Run(
            Ort::RunOptions{nullptr}, kStepInNames.data(), inputs.data(), 24, kStepOutNamesGate.data(), n_outs);

        const float* yre = outputs[0].GetTensorData<float>();
        const float* yim = outputs[1].GetTensorData<float>();
        const float* knew = outputs[2].GetTensorData<float>();
        const float* vnew = outputs[3].GetTensorData<float>();

        // Update 6 LSTM states
        for (size_t s = 0; s < 6; ++s) {
            const float* src_st = outputs[4 + s].GetTensorData<float>();
            std::memcpy(lstm_states_[s].data(), src_st, lstm_states_[s].size() * sizeof(float));
        }

        // Update 6 layers of KV ring buffers in-place: knew shape is [6, 1, 4, C, 64]
        const size_t layer_stride = static_cast<size_t>(kHeads) * c_frames * kHeadDim;
        const size_t head_new_stride = c_frames * kHeadDim;
        const size_t head_ring_stride = static_cast<size_t>(kRing) * kHeadDim;

        for (uint32_t l = 0; l < kLayers; ++l) {
            const float* kl = knew + l * layer_stride;
            const float* vl = vnew + l * layer_stride;
            float* kr = k_ring_[l].data();
            float* vr = v_ring_[l].data();
            for (uint32_t h = 0; h < kHeads; ++h) {
                for (size_t c = 0; c < c_frames; ++c) {
                    const uint32_t slot = static_cast<uint32_t>((t_ + static_cast<int64_t>(c)) % kRing);
                    std::memcpy(kr + h * head_ring_stride + slot * kHeadDim,
                                kl + h * head_new_stride + c * kHeadDim,
                                kHeadDim * sizeof(float));
                    std::memcpy(vr + h * head_ring_stride + slot * kHeadDim,
                                vl + h * head_new_stride + c * kHeadDim,
                                kHeadDim * sizeof(float));
                }
            }
        }
        for (size_t c = 0; c < c_frames; ++c) {
            const int64_t p = t_ + static_cast<int64_t>(c);
            pos_[static_cast<size_t>(p % kRing)] = p;
        }
        t_ += static_cast<int64_t>(c_frames);

        // ISTFT + synthesis window + overlap-add
        const size_t acc_len = (c_frames - 1) * kHop + kWin;
        std::fill_n(acc_buf_.data(), acc_len, 0.0f);
        std::memcpy(acc_buf_.data(), outbuf_.data(), kDelay * sizeof(float));

        std::array<float, kWin> yframe{};
        const float inv_norm = 1.0f / ola_norm_;
        for (size_t c = 0; c < c_frames; ++c) {
            dft_.irfft(std::span<const float, kBins>(yre + c * kBins, kBins),
                       std::span<const float, kBins>(yim + c * kBins, kBins),
                       yframe);
            float* dst = acc_buf_.data() + c * kHop;
            for (uint32_t n = 0; n < kWin; ++n) {
                dst[n] += yframe[n] * sqrt_hann_[n] * inv_norm;
            }
        }
        std::memcpy(out.data(), acc_buf_.data(), c_frames * kHop * sizeof(float));
        std::memcpy(outbuf_.data(), acc_buf_.data() + c_frames * kHop, kDelay * sizeof(float));

        // Extract native enrolled-speech probability from Agent10 gate head (NO keep_db override!).
        if (has_gate_out_) {
            const float* gate_logits = outputs[10].GetTensorData<float>();
            float max_p = 0.0f;
            for (size_t c = 0; c < c_frames; ++c) {
                const float logit = std::clamp(gate_logits[c], -40.0f, 40.0f);
                const float p = 1.0f / (1.0f + std::exp(-logit));
                max_p = std::max(max_p, p);
            }
            prob_out = max_p;
        } else {
            prob_out = std::nullopt;
        }
        return true;
    } catch (...) {
        return false;
    }
}

StepResult ScicomExtractor::push(std::span<const float> in, std::span<float> out) noexcept {
    if (!prepared_ || !step_session_) return StepResult{0, std::nullopt, false};
    if (in.empty()) return StepResult{0, std::nullopt, true};

    try {
        pending_.insert(pending_.end(), in.begin(), in.end());
        uint32_t total_produced = 0;
        std::optional<float> last_prob;

        while (pending_.size() >= kHop) {
            const size_t c_frames = std::min<size_t>(pending_.size() / kHop, max_frames_);
            const size_t consume = c_frames * kHop;
            if (total_produced + consume > out.size()) return StepResult{0, std::nullopt, false};

            std::optional<float> step_prob;
            if (!run_step_frames(c_frames,
                                 std::span<const float>(pending_.data(), consume),
                                 out.subspan(total_produced, consume),
                                 step_prob)) {
                return StepResult{0, std::nullopt, false};
            }
            if (step_prob.has_value()) last_prob = step_prob;
            total_produced += static_cast<uint32_t>(consume);
            pending_.erase(pending_.begin(), pending_.begin() + static_cast<std::ptrdiff_t>(consume));
        }

        return StepResult{total_produced, last_prob, true};
    } catch (...) {
        return StepResult{0, std::nullopt, false};
    }
}

StepResult ScicomExtractor::flush(std::span<float> out) noexcept {
    std::array<float, kDelay + kHop> zeros{};
    return push(zeros, out);
}

}  // namespace onlyme::models
