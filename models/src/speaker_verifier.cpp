#include "onlyme/models/speaker_verifier.hpp"
#include "onlyme/models/ort_runtime.hpp"
#include "onlyme/models/sha256.hpp"
#include "onlyme/dsp_utils.hpp"
#include "onlyme/resampler.hpp"
#include "onlyme/cpu_schedule.hpp"
#include "onlyme/models/model_manifest.hpp"

#include <algorithm>
#include <cmath>
#include <complex>
#include <cstring>
#include <numbers>
#include <numeric>
#include <stdexcept>

namespace onlyme::models {
namespace {
constexpr char digest[] = "e6af4d4c444f3dab01d991bb9b7d5af98eb979e329f6c8880a19d5553561ed25";
const std::string reference_key = std::string("camp_reference_v1_") + digest;
const std::string variant_prefix = std::string("camp_variant_v1_") + digest + "_";
std::string variant_key(size_t slot) { return variant_prefix + std::to_string(slot); }
constexpr uint32_t rate = 16000, anchor_samples = 3 * rate, max_samples = 18 * rate;
using Spectrum = std::array<std::complex<float>, 512>;

void fft(Spectrum& a) {
    for (size_t i = 1, j = 0; i < a.size(); ++i) {
        size_t bit = a.size() >> 1;
        for (; j & bit; bit >>= 1) j ^= bit;
        j ^= bit;
        if (i < j) std::swap(a[i], a[j]);
    }
    for (size_t n = 2; n <= a.size(); n *= 2) {
        const auto step = std::polar(1.0f, -2 * std::numbers::pi_v<float> / static_cast<float>(n));
        for (size_t i = 0; i < a.size(); i += n) {
            std::complex<float> w(1, 0);
            for (size_t j = 0; j < n / 2; ++j, w *= step) {
                const auto x = a[i+j], y = w * a[i+j+n/2];
                a[i+j] = x + y;
                a[i+j+n/2] = x - y;
            }
        }
    }
}
} // namespace

SpeakerVerifier::~SpeakerVerifier() {
    if (worker_.joinable()) {
        {
            std::lock_guard lock(mu_);
            stop_ = true;
        }
        wake_.notify_one();
        worker_.join();
    }
}

bool SpeakerVerifier::load(const std::filesystem::path& cache, bool live, std::string& error, bool quality) {
    quality_ = quality;
    const auto path = cache / "camp" / "campplus.onnx";
    std::string hash;
    if (!sha256_file_hex(path, hash, error) || hash != digest) {
        error = "CAM++ missing or invalid. Run prepare.py --cache models_cache --fetch camp";
        return false;
    }
    model_ = create_cpu_ort_session(path, 1, error);
    if (!model_) return false;
    for (size_t i = 0; i < taper_.size(); ++i) {
        const double phase = 2 * std::numbers::pi * static_cast<double>(i) / 399;
        taper_[i] = static_cast<float>(std::pow(0.5 - 0.5 * std::cos(phase), 0.85));
    }
    const auto mel = [](double hz) { return std::log1p(hz / 700); };
    const double stride = (mel(8000) - mel(20)) / 81;
    for (size_t k = 0; k < 257; ++k) {
        const double pos = (mel(static_cast<double>(k) * 31.25) - mel(20)) / stride;
        for (size_t j = 0; j < 80; ++j)
            filters_[j][k] = static_cast<float>(std::max(0.0, 1.0 - std::abs(pos - static_cast<double>(j+1))));
    }
    if (live) worker_ = std::thread(&SpeakerVerifier::run, this);
    return true;
}

SpeakerVerifier::Embedding SpeakerVerifier::embed(std::span<const float> input, bool enrollment) {
    // Existing VoxLock profiles contain normalized Hann magnitudes [257,376]
    // at 8 ms spacing. Approximate the log-Mel reference directly from these
    // magnitudes without reconstructing speech or storing a second profile.
    const size_t frames = enrollment ? 298 : 1 + (input.size() - 400) / 160;
    std::vector<float> features(frames * 80);
    std::array<double, 80> means{};
    for (size_t t = 0; t < frames; ++t) {
        std::array<float, 257> power;
        if (enrollment) {
            const size_t index = 2 + 5 * t / 4;
            for (size_t k = 0; k < power.size(); ++k) {
                const float a = input[k * 376 + index];
                power[k] = a * a * static_cast<float>(1.9409 - 1.94 * std::cos(std::numbers::pi * static_cast<double>(k) / 256));
            }
        } else {
            // 25 ms frames, 10 ms hop, DC removal, pre-emphasis and Povey window.
            const auto frame = input.subspan(t * 160, 400);
            const float mean = std::accumulate(frame.begin(), frame.end(), 0.0f) / 400;
            Spectrum a{};
            float prev = frame.front() - mean;
            for (size_t i = 0; i < frame.size(); ++i) {
                const float x = frame[i] - mean;
                a[i] = (x - 0.97f * prev) * taper_[i];
                prev = x;
            }
            fft(a);
            for (size_t i = 0; i < power.size(); ++i) power[i] = std::norm(a[i]);
        }
        for (size_t j = 0; j < 80; ++j) {
            const float e = std::inner_product(power.begin(), power.end(), filters_[j].begin(), 0.0f);
            const float f = std::log(std::max(e, enrollment ? 1e-10f : 1.19209e-7f));
            features[t*80+j] = f;
            means[j] += f;
        }
    }
    for (size_t i = 0; i < features.size(); ++i)
        features[i] -= static_cast<float>(means[i%80] / static_cast<double>(frames));
    const std::array<int64_t, 3> shape{1, static_cast<int64_t>(frames), 80};
    auto mem = Ort::MemoryInfo::CreateCpu(OrtArenaAllocator, OrtMemTypeDefault);
    auto x = Ort::Value::CreateTensor<float>(mem, features.data(), features.size(), shape.data(), shape.size());
    const char* in[] = {"x"};
    const char* out[] = {"embedding"};
    auto y = model_->Run(Ort::RunOptions{nullptr}, in, &x, 1, out, 1);
    Embedding v;
    if (y[0].GetTensorTypeAndShapeInfo().GetElementCount() != v.size()) throw std::runtime_error("CAM++ output size");
    std::copy_n(y[0].GetTensorData<float>(), v.size(), v.begin());
    const float norm = std::sqrt(std::inner_product(v.begin(), v.end(), v.begin(), 0.0f));
    if (!std::isfinite(norm) || norm < 1e-8f) throw std::runtime_error("Invalid CAM++ embedding");
    for (float& e : v) e /= norm;
    return v;
}

uint32_t SpeakerVerifier::reference_samples(const EnrolledProfile& profile) noexcept {
    for (const auto& tensor : profile.tensors) {
        if (tensor.name == "camp_samples" && tensor.data.size() == 1) {
            const auto n = tensor.data.front();
            if (n > anchor_samples && n <= max_samples && std::floor(n) == n)
                return static_cast<uint32_t>(n);
        }
    }
    return anchor_samples;
}

bool SpeakerVerifier::add_long_reference(std::span<const float> anchor, std::span<const float> active,
                                         EnrolledProfile& profile, std::string& error) {
    if (!model_ || anchor.size() != anchor_samples || active.size() > max_samples) {
        error = "Invalid CAM++ reference length.";
        return false;
    }
    if (active.size() <= anchor_samples) return true;
    try {
        const auto primary = embed(anchor, false);
        // Split into balanced, disjoint 1.5–3 s segments. Check each against
        // the fixed enrollment rather than following the loudest new voice.
        const size_t count = (active.size() + anchor_samples - 1) / anchor_samples;
        Embedding sum{};
        size_t accepted = 0;
        for (size_t i = 0; i < count; ++i) {
            const size_t start = i * active.size() / count;
            auto segment = active.subspan(start, (i+1) * active.size() / count - start);
            const auto clipped = std::count_if(segment.begin(), segment.end(), [](float x) {
                return std::abs(x) >= 0.995f;
            });
            if (static_cast<size_t>(clipped) > segment.size()/200 || compute_rms(segment) < 0.002) continue;
            const auto v = embed(segment, false);
            const float cosine = std::inner_product(v.begin(), v.end(), primary.begin(), 0.0f);
            if (cosine < 0.30f) continue;
            for (size_t j = 0; j < sum.size(); ++j) sum[j] += v[j] * static_cast<float>(segment.size());
            accepted += segment.size();
        }
        if (accepted <= anchor_samples) return true;
        const float norm = std::sqrt(std::inner_product(sum.begin(), sum.end(), sum.begin(), 0.0f));
        if (!std::isfinite(norm) || norm < 1e-8f) throw std::runtime_error("invalid pooled embedding");
        for (auto& x : sum) x /= norm;
        profile.tensors.push_back(NamedTensor{reference_key, {192}, {sum.begin(), sum.end()}});
        profile.tensors.push_back(NamedTensor{"camp_samples", {1}, {static_cast<float>(accepted)}});
        return true;
    } catch (const std::exception& e) {
        error = std::string("CAM++ enrollment failed: ") + e.what();
        return false;
    }
}

uint32_t SpeakerVerifier::variant_mask(const EnrolledProfile& profile) {
    uint32_t mask = 0;
    for (const auto& t : profile.tensors) {
        if (!t.name.starts_with(variant_prefix)) continue;
        for (size_t i = 0; i < variant_count; ++i)
            if (t.name == variant_key(i)) mask |= 1u << i;
    }
    return mask;
}

bool SpeakerVerifier::remove_variant(EnrolledProfile& profile, size_t slot) {
    if (slot >= variant_count) return false;
    const auto name = variant_key(slot);
    return std::erase_if(profile.tensors, [&](const NamedTensor& t){ return t.name == name; }) != 0;
}

bool SpeakerVerifier::prepare_native(std::span<const float> magnitudes, const EnrolledProfile& profile) {
    if (magnitudes.size() != 257*376) return false;
    // Only the analyzer gets normalized magnitudes. The separator retains its six native tensors.
    std::vector<float> mag(magnitudes.begin(), magnitudes.end());
    for (size_t j = 0; j < 376; ++j) {
        double energy = 0;
        for (size_t k = j; k < mag.size(); k += 376) energy += mag[k]*mag[k];
        const float scale = 1.0f / std::sqrt(static_cast<float>(std::max(1e-12, energy)));
        for (size_t k = j; k < mag.size(); k += 376) mag[k] *= scale;
    }
    return prepare(mag, &profile);
}

bool SpeakerVerifier::set_variant(const std::filesystem::path& cache, EnrolledProfile& profile,
                                   size_t slot, std::span<const float> recording, std::string& error) {
    const auto* spec = find_model_spec(profile.model_id);
    if (slot >= variant_count || !spec || !spec->supports_verification() ||
        !profile.valid_for(spec->model_id, spec->primary_sha256) || profile.sample_rate != spec->sample_rate) {
        error = "请先为当前模型注册主声纹。";
        return false;
    }
    const bool native = spec->key == "vox48";
    const auto anchor = std::find_if(profile.tensors.begin(), profile.tensors.end(),
        [native](const NamedTensor& t) { return t.name == (native ? "mag" : "enroll_n"); });
    if (anchor == profile.tensors.end() || recording.size() < 3 * spec->sample_rate) {
        error = "请提供至少 3 秒的单人录音，并检查主声纹。";
        return false;
    }
    try {
        std::vector<float> mono;
        if (native) {
            StatefulResampler down(spec->sample_rate, rate);
            mono.resize(down.max_output_frames(recording.size()));
            mono.resize(down.process(recording, mono));
            recording = mono;
        }
        // Quiet takes often fall below the primary enrollment level check.
        // Limit compensation to the verifier's temporary input, never the mic.
        std::vector<float> leveled;
        if (slot == 0) {
            const float peak = compute_peak(recording);
            if (peak > 0.005f && peak < 0.10f) {
                const float gain = std::min(4.0f, 0.10f / peak);
                leveled.assign(recording.begin(), recording.end());
                for (auto& v : leveled) v *= gain;
                recording = leveled;
            }
        }
        std::vector<float> active;
        const auto qc = select_active_enrollment_speech(recording, rate, 8, active);
        if (!qc.ok) { error = qc.reason; return false; }
        SpeakerVerifier encoder;
        if (!encoder.load(cache, false, error)) return false;
        if (!(native ? encoder.prepare_native(anchor->data, profile) : encoder.prepare(anchor->data, &profile))) {
            error = "主声纹数据无效，未保存补录。";
            return false;
        }
        // Always compare with the original enrollment. Never use another
        // supplementary recording to authorize this one.
        const auto& refs = encoder.refs_;
        const auto& primary = refs.has_pooled ? refs.pooled : refs.short_refs[0];
        const auto similarity = [&](const Embedding& v) {
            return std::inner_product(primary.begin(), primary.end(), v.begin(), 0.0f);
        };
        const auto candidate = encoder.embed(active, false);
        const float minimum = refs.has_pooled ? 0.38f : 0.32f;
        const auto view = std::span<const float>(active);
        const size_t sections = std::max<size_t>(1, active.size() / (rate*2));
        bool consistent = similarity(candidate) >= minimum;
        for (size_t i = 0; consistent && i < sections; ++i) {
            const auto start = i*view.size()/sections;
            const auto part = view.subspan(start, (i+1)*view.size()/sections - start);
            consistent = compute_rms(part) >= 0.002 && similarity(encoder.embed(part, false)) >= minimum - 0.12f;
        }
        if (!consistent) {
            error = "补录与主声纹相似度不足，原档案未变。请独自说话，保持平时麦距，适当减小变调幅度。";
            return false;
        }
        NamedTensor replacement{variant_key(slot), {192}, {candidate.begin(), candidate.end()}};
        for (auto& t : profile.tensors) {
            if (t.name == replacement.name) { t = std::move(replacement); return true; }
        }
        profile.tensors.push_back(std::move(replacement));
        return true;
    } catch (const std::exception& e) {
        error = std::string("CAM++: ") + e.what();
        return false;
    }
}

bool SpeakerVerifier::prepare(std::span<const float> enrollment, const EnrolledProfile* profile) {
    if (enrollment.size() != 257 * 376) return false;
    try {
        refs_ = {};
        if (profile) {
            bool has_duration = false;
            for (const auto& t : profile->tensors) {
                if (t.name.starts_with("camp_variant_")) {
                    size_t i = 0;
                    while (i < variant_count && t.name != variant_key(i)) ++i;
                    if (i == variant_count || (refs_.mask & (1u << i)) ||
                        t.shape.size() != 1 || t.shape[0] != 192 || t.data.size() != 192) return false;
                    const float norm2 = std::inner_product(t.data.begin(), t.data.end(), t.data.begin(), 0.0f);
                    if (!std::isfinite(norm2) || std::abs(norm2 - 1) > 0.001f) return false;
                    std::copy(t.data.begin(), t.data.end(), refs_.variants[i].begin());
                    refs_.mask |= 1u << i;
                } else if (t.name == "camp_samples") {
                    if (has_duration || t.shape.size() != 1 || t.shape[0] != 1 ||
                        reference_samples(*profile) <= anchor_samples) return false;
                    has_duration = true;
                } else if (t.name.starts_with("camp_reference_")) {
                    if (t.name != reference_key || refs_.has_pooled || t.data.size() != refs_.pooled.size() ||
                        t.shape.size() != 1 || t.shape[0] != 192) return false;
                    const float norm2 = std::inner_product(t.data.begin(), t.data.end(), t.data.begin(), 0.0f);
                    if (!std::isfinite(norm2) || std::abs(norm2 - 1) > 0.001f) return false;
                    std::copy(t.data.begin(), t.data.end(), refs_.pooled.begin());
                    refs_.has_pooled = true;
                }
            }
            if (has_duration != refs_.has_pooled) return false;
        }
        refs_.short_refs[0] = embed(enrollment, true);
        // Derive two comparison templates from the fixed enrollment only.
        // Spectral scaling is an approximation, not a change to the user's audio.
        if (quality_) {
            std::vector<float> shifted(enrollment.size());
            for (size_t variant = 1; variant <= 2; ++variant) {
                const double scale = std::exp2((variant == 1 ? 2.0 : -2.0) / 12.0);
                for (size_t bin = 0; bin < 257; ++bin) {
                    const double pos = static_cast<double>(bin) * scale;
                    const auto lo = static_cast<size_t>(pos);
                    const float alpha = static_cast<float>(pos - static_cast<double>(lo));
                    for (size_t t = 0; t < 376; ++t) {
                        shifted[bin * 376 + t] = lo >= 256 ? 0.0f :
                            std::lerp(enrollment[lo*376+t], enrollment[(lo+1)*376+t], alpha);
                    }
                }
                refs_.short_refs[variant] = embed(shifted, true);
            }
        }
        reset();
        return true;
    } catch (...) { return false; }
}

void SpeakerVerifier::reset() noexcept {
    ++generation_;
    used_ = samples_ = 0;
    until_check_ = 3840;
    history_.fill(0);
}

float SpeakerVerifier::compare(std::span<const float> audio, const References& refs) {
    auto v = embed(audio, false);
    const auto similarity = [&](const Embedding& ref) {
        return std::inner_product(v.begin(), v.end(), ref.begin(), 0.0f);
    };
    const float original = similarity(refs.short_refs[0]);
    float score = original;
    if (quality_) {
        const float best = std::max(similarity(refs.short_refs[1]), similarity(refs.short_refs[2]));
        // Only a clear match to a shifted template can support a weak original
        // score. Taking the maximum of three weak matches admitted bystanders.
        const float allowance = std::clamp(1.5f * (best - 0.22f), 0.0f, 0.15f);
        score += std::clamp(0.8f * (best - original - 0.035f), 0.0f, allowance);
    }
    float primary = original;
    if (refs.has_pooled) {
        primary = similarity(refs.pooled);
        const float support = std::max(0.0f, primary - 0.22f);
        score += std::clamp(0.45f * (primary - 0.07f - score), -0.035f, std::min(0.10f, support));
    }
    // Reuse the same inference. A variant can support an uncertain primary
    // match, never act as an independent speaker or accumulate four bonuses.
    if (refs.mask && primary > 0.09f && score > 0.02f) {
        float best = 0;
        for (size_t i = 0; i < variant_count; ++i)
            if (refs.mask & (1u << i)) best = std::max(best, similarity(refs.variants[i]));
        const float bonus = std::min(0.12f, std::max(0.0f, best - 0.30f) * 0.65f);
        score += std::min(bonus, std::max(0.0f, best - score - 0.07f));
    }
    return score;
}

bool SpeakerVerifier::observe(std::span<const float> wet, std::optional<float>& score) {
    score.reset();
    samples_ += wet.size();
    const auto tail = wet.last(std::min(window, wet.size()));
    const size_t keep = std::min(used_, window - tail.size());
    std::memmove(history_.data(), history_.data() + used_ - keep, keep * sizeof(float));
    std::copy(tail.begin(), tail.end(), history_.begin() + keep);
    used_ = keep + tail.size();
    std::unique_lock lock(mu_);
    if (job_generation_ == generation_) {
        if (failed_) return false;
        // Ignore stale decisions after a stall, reset, mute or profile change.
        if (result_ && samples_ - job_end_ <= 3840) score = result_;
    }
    result_.reset();
    if (wet.size() < until_check_) {
        until_check_ -= wet.size();
        return true;
    }
    until_check_ = 2560;  // every 160 ms
    auto audio = std::span<const float>(history_).first(used_);
    if (busy_ || used_ < 3840 || compute_rms(audio) < 0.0015 ||
        compute_rms(audio.last(2560)) < 0.001) return true;
    // A few keystrokes alone are poor evidence of a change of speaker.
    const double floor = std::max(0.001, compute_rms(audio) * 0.40);
    unsigned active = 0;
    for (size_t end = used_; end >= 160; end -= 160)
        if (compute_rms(audio.subspan(end - 160, 160)) > floor) ++active;
    if (active < 9) return true;
    job_generation_ = generation_;
    job_end_ = samples_;
    failed_ = false;
    if (!worker_.joinable()) {
        // Replay delivers a deterministic one-block-later result.
        result_ = compare(audio, refs_);
    } else {
        job_refs_ = refs_;
        job_length_ = used_;
        std::copy(audio.begin(), audio.end(), job_.begin());
        busy_ = true;
        wake_.notify_one();
    }
    return true;
}

void SpeakerVerifier::run() {
    std::unique_lock lock(mu_);
    bool on_efficiency = false;
    while (true) {
        wake_.wait(lock, [&] { return stop_ || busy_; });
        if (stop_) return;
        lock.unlock();
        std::optional<float> score;
        try {
            const bool requested = game_mode_.load();
            if (requested != on_efficiency) {
                apply_worker_cpu_affinity(requested ? CpuAffinityMode::EfficiencyCore : CpuAffinityMode::SystemDefault, false);
                on_efficiency = requested;
            }
            score = compare(std::span<const float>(job_).first(job_length_), job_refs_);
        }
        catch (...) { score.reset(); }
        lock.lock();
        failed_ = !score;
        result_ = score;
        busy_ = false;
    }
}

} // namespace onlyme::models
