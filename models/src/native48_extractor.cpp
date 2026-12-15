#include "onlyme/models/native48_extractor.hpp"
#include "onlyme/models/model_manifest.hpp"
#include "onlyme/models/ort_runtime.hpp"
#include "onlyme/models/sha256.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <numbers>
#include <stdexcept>

namespace onlyme::models {
namespace {
// Export contract: https://huggingface.co/babihoba/VoxDesk-VoxLock-48kHz
constexpr const char* inputs[] = {"wav","mag","k","v","rel","shape","energy","h","c","g"};
constexpr const char* outputs[] = {"frames","h_out","c_out","g_out"};
constexpr size_t max_output = 16384;
constexpr size_t sizes[] = {6*32*256, 6*32*256, 64};
const std::array<std::vector<int64_t>, 6> shapes = {{
    {1,257,376}, {32,2,64,298}, {32,2,298,64}, {1,376,8}, {1,376,8,4}, {1,376,1}
}};
} // namespace

Native48Extractor::Native48Extractor()
    : score_buffer_(max_output / 3 + 32),
      mem_(Ort::MemoryInfo::CreateCpu(OrtArenaAllocator, OrtMemTypeDefault)) {
    for (size_t i = 0; i < n; ++i) {
        const double angle = 2 * std::numbers::pi * static_cast<double>(i) / n;
        roots_[i] = Complex(static_cast<float>(std::cos(angle)), -static_cast<float>(std::sin(angle)));
        hann_[i] = static_cast<float>(0.5 - 0.5 * std::cos(angle));
        hann2_[i] = hann_[i] * hann_[i];
        hann_scale_[i] = hann_[i] / static_cast<float>(n);
    }
    constexpr size_t m = n / 3;
    for (size_t j = 0, rev = 0; j < m; ++j) {
        bitrev_[j] = static_cast<uint16_t>(rev);
        size_t bit = m / 2;
        while (bit && (rev & bit)) { rev ^= bit; bit >>= 1; }
        rev ^= bit;
    }
    for (size_t i = 0; i < state_.size(); ++i) {
        state_[i].resize(sizes[i]);
        next_[i].resize(sizes[i]);
    }
}

bool Native48Extractor::load_from_cache(const std::filesystem::path& cache, bool verify, bool live,
                                        std::string& err) {
    prepared_ = false;
    std::filesystem::path dir;
    if (!verify_model_dir("vox48", cache, dir, err)) return false;
    // Prefer the pinned 19.7 MB full-INT8 export (fits in CPU L3 cache) when installed.
    constexpr const char* kFullInt8Sha256 = "8af1dc42415ce66eb79bda6163386fd7a28f9e66858fe94066ae45f017e9ffdb";
    const auto full_path = dir / "chunk48_int8_full.onnx";
    if (std::filesystem::is_regular_file(full_path)) {
        std::string got;
        if (!sha256_file_hex(full_path, got, err)) return false;
        if (got != kFullInt8Sha256) {
            err = "SHA-256 mismatch for " + full_path.string();
            return false;
        }
        model_ = create_cpu_ort_session(full_path, live ? 2 : 1, err, live);
    } else {
        model_ = create_cpu_ort_session(dir / "chunk48_int8_1.onnx", live ? 2 : 1, err, false);
    }
    if (!model_) return false;
    verifier_.reset();
    if (verify) {
        verifier_ = std::make_unique<SpeakerVerifier>();
        if (!verifier_->load(cache, live, err, true)) return false;
    }
    return true;
}

bool Native48Extractor::enroll_from_recording(const std::filesystem::path& cache,
                                               std::span<const float> audio,
                                               EnrolledProfile& profile,
                                               EnrollmentClipCheck& check, std::string& err) {
    std::vector<float> ref;
    check = build_dense_voxlock_reference(audio, rate, ref);
    if (!check.ok) { err = check.reason; return false; }
    std::filesystem::path dir;
    if (!verify_model_dir("vox48", cache, dir, err)) return false;
    auto encoder = create_cpu_ort_session(dir / "enroll48.onnx", 1, err);
    if (!encoder) return false;
    const auto& spec = *find_model_spec("vox48");
    EnrolledProfile p;
    p.model_id = spec.model_id;
    p.model_sha256 = spec.primary_sha256;
    p.sample_rate = rate;
    p.reference_rms_dbfs = check.rms_dbfs;
    p.reference_peak_dbfs = check.peak_dbfs;
    p.created_unix_sec = static_cast<uint64_t>(std::chrono::system_clock::to_time_t(std::chrono::system_clock::now()));
    try {
        auto memory = Ort::MemoryInfo::CreateCpu(OrtArenaAllocator, OrtMemTypeDefault);
        const int64_t dims[] = {1, 3 * rate};
        auto x = Ort::Value::CreateTensor<float>(memory, ref.data(), ref.size(), dims, 2);
        const char* name[] = {"enroll"};
        auto features = encoder->Run(Ort::RunOptions{nullptr}, name, &x, 1, inputs + 1, shapes.size());
        for (size_t i = 0; i < shapes.size(); ++i) {
            auto meta = features[i].GetTensorTypeAndShapeInfo();
            auto data = features[i].GetTensorData<float>();
            if (meta.GetShape() != shapes[i] ||
                !std::all_of(data, data + meta.GetElementCount(), [](float v) { return std::isfinite(v); }))
                throw std::runtime_error("Invalid 48 kHz enrollment tensor");
            p.tensors.push_back({inputs[i+1], shapes[i], {data, data + meta.GetElementCount()}});
        }
    } catch (const std::exception& e) { err = e.what(); return false; }
    encoder.reset();
    // Long speaker verification is independent of the six native tensors.
    if (audio.size() > ref.size()) {
        StatefulResampler rs(rate, 16000);
        std::vector<float> mono(rs.max_output_frames(audio.size()));
        mono.resize(rs.process(audio, mono));
        std::vector<float> active;
        const auto selected = select_active_enrollment_speech(mono, 16000, 18, active);
        if (selected.ok && active.size() > 48000) {
            SpeakerVerifier cam;
            rs.reset();
            std::vector<float> anchor(rs.max_output_frames(ref.size()));
            anchor.resize(rs.process(ref, anchor));
            if (!cam.load(cache, false, err) || !cam.add_long_reference(anchor, active, p, err)) return false;
        }
    }
    profile = std::move(p);
    return true;
}

ModelInfo Native48Extractor::info() const {
    // STFT latency is handled by withholding output, not by prepending zeros.
    return {rate, hop, n, 0, max_output, false, true};
}

bool Native48Extractor::prepare(const EnrolledProfile& profile) {
    prepared_ = false;
    const auto& spec = *find_model_spec("vox48");
    if (!model_ || profile.sample_rate != rate || !profile.valid_for(spec.model_id, spec.primary_sha256))
        return false;
    inputs_.clear();
    outputs_.clear();
    try {
        auto tensor = [this](auto& data, const std::vector<int64_t>& dims) {
            return Ort::Value::CreateTensor<float>(mem_, data.data(), data.size(), dims.data(), dims.size());
        };
        inputs_.push_back(tensor(spectrum_, {1,1,2*bins}));
        outputs_.push_back(tensor(estimate_, {1,1,2*bins}));
        for (size_t i = 0; i < shapes.size(); ++i) {
            const auto it = std::find_if(profile.tensors.begin(), profile.tensors.end(),
                [i](const NamedTensor& t){ return t.name == inputs[i+1]; });
            size_t length = 1;
            for (auto d : shapes[i]) length *= static_cast<size_t>(d);
            if (it == profile.tensors.end() || it->shape != shapes[i] || it->data.size() != length ||
                !std::all_of(it->data.begin(), it->data.end(), [](float v){return std::isfinite(v);})) return false;
            profile_[i] = it->data;
            inputs_.push_back(tensor(profile_[i], shapes[i]));
        }
        for (size_t i = 0; i < state_.size(); ++i) {
            const std::vector<int64_t> dims = i==2 ? std::vector<int64_t>{1,1,64} : std::vector<int64_t>{6,32,256};
            inputs_.push_back(tensor(state_[i], dims));
            outputs_.push_back(tensor(next_[i], dims));
        }
        if (verifier_ && !verifier_->prepare_native(profile_[0], profile)) return false;
    } catch (...) { return false; }
    reset();
    prepared_ = true;
    return true;
}

void Native48Extractor::reset() noexcept {
    filled_ = trim_ = n/2;
    received_ = emitted_ = 0;
    initial_ = true;
    quiet_hops_ = 0;
    noise_floor_ = 0.0014f;
    skipped_ = allow_idle_ = false;
    window_.fill(0);
    sum_.fill(0);
    weights_.fill(0);
    reset_short_term_state_keep_enrollment();
}

bool Native48Extractor::reset_short_term_state_keep_enrollment() noexcept {
    for (auto& v : state_) std::fill(v.begin(), v.end(), 0.0f);
    for (auto& v : next_) std::fill(v.begin(), v.end(), 0.0f);
    if (verifier_) verifier_->reset();
    scoring_.reset();
    return prepared_;
}

void Native48Extractor::transform(bool inverse) {
    // Mixed radix 1536 = 3 * 512. The inverse uses conjugation and is scaled
    // once in the synthesis window. No plans or scratch allocated per hop.
    constexpr size_t m = n/3;
    if (inverse) {
        for (size_t j = 0; j < m; ++j) {
            const size_t rev = bitrev_[j];
            scratch_[rev] = std::conj(signal_[3 * j]);
            scratch_[m + rev] = std::conj(signal_[3 * j + 1]);
            scratch_[2 * m + rev] = std::conj(signal_[3 * j + 2]);
        }
    } else {
        for (size_t j = 0; j < m; ++j) {
            const size_t rev = bitrev_[j];
            scratch_[rev] = signal_[3 * j];
            scratch_[m + rev] = signal_[3 * j + 1];
            scratch_[2 * m + rev] = signal_[3 * j + 2];
        }
    }
    for (size_t width = 2; width <= m; width *= 2) {
        const size_t half = width >> 1;
        const size_t step = n / width;
        for (size_t i = 0; i < n; i += width) {
            Complex* lo = scratch_.data() + i;
            Complex* hi = lo + half;
            for (size_t j = 0; j < half; ++j) {
                const Complex a = lo[j];
                const Complex b = hi[j] * roots_[j * step];
                lo[j] = a + b;
                hi[j] = a - b;
            }
        }
    }
    if (inverse) {
        for (size_t k = 0; k < n; ++k) {
            const size_t i = k & (m - 1);
            const size_t k2 = (2 * k < n) ? (2 * k) : (2 * k - n);
            const Complex v = scratch_[i] + scratch_[i + m] * roots_[k] + scratch_[i + 2 * m] * roots_[k2];
            signal_[k] = std::conj(v);
        }
    } else {
        for (size_t k = 0; k < n; ++k) {
            const size_t i = k & (m - 1);
            const size_t k2 = (2 * k < n) ? (2 * k) : (2 * k - n);
            signal_[k] = scratch_[i] + scratch_[i + m] * roots_[k] + scratch_[i + 2 * m] * roots_[k2];
        }
    }
}

void Native48Extractor::emit(std::span<float> out, uint32_t& count, size_t length) {
    for (size_t i = 0; i < length; ++i) {
        if (trim_) { --trim_; continue; }
        if (count >= out.size()) throw std::length_error("Insufficient native audio buffer");
        const float y = sum_[i] / std::max(weights_[i], 1e-8f);
        if (!std::isfinite(y)) throw std::runtime_error("Invalid model output");
        out[count++] = y;
        ++emitted_;
    }
}

void Native48Extractor::infer_window() {
    // The graph applies its own analysis windows in frequency space.
    for (size_t i = 0; i < n; ++i) signal_[i] = Complex(window_[i], 0);
    transform(false);
    for (size_t k = 0; k < bins; ++k) {
        spectrum_[k] = signal_[k].real();
        spectrum_[bins+k] = signal_[k].imag();
    }
    model_->Run(Ort::RunOptions{nullptr}, inputs, inputs_.data(), inputs_.size(),
                outputs, outputs_.data(), outputs_.size());
    // Ping-pong recurrent state buffers to avoid copying 384 KB every 8 ms hop.
    for (size_t i = 0; i < state_.size(); ++i)
        std::swap(inputs_[7 + i], outputs_[1 + i]);
    for (size_t k = 0; k < bins; ++k) {
        signal_[k] = Complex(estimate_[k], (k==0 || k==n/2) ? 0.0f : estimate_[bins+k]);
        if (k && k<n/2) signal_[n-k] = std::conj(signal_[k]);
    }
    transform(true);
    for (size_t i = 0; i < n; ++i) {
        sum_[i] += signal_[i].real() * hann_scale_[i];
        weights_[i] += hann2_[i];
    }
}

void Native48Extractor::frame(std::span<float> out, uint32_t& count) {
    // Keep the full 32 ms analysis window moving during quiet gaps while the gate
    // is already closed. Adapt slowly to steady room/fan floor so real desks still
    // rest the CPU, while waking immediately on the first active speech hop.
    if (allow_idle_) {
        const float peak = compute_peak(window_);
        const double rms = compute_rms(window_);
        const double rms_limit = std::max(0.0018, static_cast<double>(noise_floor_) * 1.65);
        const float peak_limit = std::max(0.008f, noise_floor_ * 5.0f);
        if (rms < rms_limit && peak < peak_limit) {
            quiet_hops_ = std::min(quiet_hops_ + 1, 30u);
            const float sample_rms = std::clamp(static_cast<float>(rms), 0.0014f, 0.0075f);
            noise_floor_ += 0.02f * (sample_rms - noise_floor_);
        } else if (rms < 0.0075 && peak < 0.032f && quiet_hops_ == 0) {
            // Track elevated steady ambient/fan hum slowly while gate is already closed.
            noise_floor_ += 0.005f * (static_cast<float>(rms) - noise_floor_);
            noise_floor_ = std::clamp(noise_floor_, 0.0014f, 0.0075f);
        } else {
            quiet_hops_ = 0;
        }
    } else {
        quiet_hops_ = 0;
    }
    skipped_ = quiet_hops_ == 30;
    if (!skipped_) {
        infer_window();
    } else {
        // Preserve the overlap denominator through the transition back to speech.
        sum_.fill(0);
        for (size_t i = 0; i < n; ++i) weights_[i] += hann2_[i];
    }
    emit(out, count, hop);
    for (auto* v : {&window_, &sum_, &weights_}) {
        std::memmove(v->data(), v->data()+hop, (n-hop)*sizeof(float));
        std::fill(v->end()-hop, v->end(), 0.0f);
    }
    filled_ -= hop;
}

StepResult Native48Extractor::finish_step(std::span<float> out, uint32_t count) {
    StepResult result{count, std::nullopt, true, std::nullopt, !!verifier_};
    result.idle_frame = skipped_;
    if (verifier_ && count) {
        const auto size = scoring_.process(out.first(count), score_buffer_);
        if (!verifier_->observe(std::span<const float>(score_buffer_).first(size), result.speaker_similarity))
            result.ok = false;
    }
    return result;
}

StepResult Native48Extractor::push(std::span<const float> in, std::span<float> out) noexcept {
    if (!prepared_ || in.size() > max_output-hop) return {};
    uint32_t count = 0;
    try {
        for (float x : in) {
            if (initial_ && filled_ == n) {
                window_[0] = x;
                for (size_t i = 1; i < n/2; ++i) window_[i] = window_[n-i];
                initial_ = false;
                frame(out, count);
            }
            window_[filled_++] = x;
            ++received_;
            if (!initial_ && filled_ == n) frame(out, count);
        }
        return finish_step(out, count);
    } catch (...) { prepared_ = false; return {}; }
}

StepResult Native48Extractor::flush(std::span<float> out) noexcept {
    if (!prepared_ || received_ - emitted_ > out.size()) return {};
    uint32_t count = 0;
    try {
        if (received_ > n/2) {
            std::array<float, n/2> pad;
            for (size_t i = 0; i < pad.size(); ++i) pad[i] = window_[filled_-2-i];
            for (float x : pad) {
                window_[filled_++] = x;
                if (filled_ == n) frame(out, count);
            }
            emit(out, count, static_cast<size_t>(received_-emitted_));
        } else {
            // Insufficient context to reflect the left edge. Never emit raw.
            count = static_cast<uint32_t>(received_);
            std::fill_n(out.begin(), count, 0.0f);
        }
        const auto result = finish_step(out, count);
        reset();
        return result;
    } catch (...) { prepared_ = false; return {}; }
}

} // namespace onlyme::models
