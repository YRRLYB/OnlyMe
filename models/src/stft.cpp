#include "onlyme/models/stft.hpp"

#include <cmath>
#include <numbers>

namespace onlyme::models {

RealDft320::RealDft320()
    : cos_fwd_(kBins * kN, 0.0f),
      sin_fwd_(kBins * kN, 0.0f),
      cos_inv_(kN * kBins, 0.0f),
      sin_inv_(kN * kBins, 0.0f) {
    const double two_pi_over_n = 2.0 * std::numbers::pi / static_cast<double>(kN);
    for (uint32_t k = 0; k < kBins; ++k) {
        const double weight = (k == 0 || k == kN / 2) ? (1.0 / kN) : (2.0 / kN);
        for (uint32_t n = 0; n < kN; ++n) {
            const double ang = two_pi_over_n * static_cast<double>(k) * static_cast<double>(n);
            const double c = std::cos(ang);
            const double s = std::sin(ang);
            cos_fwd_[k * kN + n] = static_cast<float>(c);
            sin_fwd_[k * kN + n] = static_cast<float>(-s);

            // irfft(X)[n] = (1/N) * sum_{k=0..N-1} X[k] * exp(+j*2*pi*k*n/N)
            // For real signal: sum_{k=0..N/2} w_k * (re[k]*cos(ang) - im[k]*sin(ang))
            cos_inv_[n * kBins + k] = static_cast<float>(weight * c);
            sin_inv_[n * kBins + k] = static_cast<float>(-weight * s);
        }
    }
}

void RealDft320::rfft(std::span<const float, kN> x,
                      std::span<float, kBins> re_out,
                      std::span<float, kBins> im_out) const noexcept {
    const float* xp = x.data();
    for (uint32_t k = 0; k < kBins; ++k) {
        const float* cp = cos_fwd_.data() + k * kN;
        const float* sp = sin_fwd_.data() + k * kN;
        float re = 0.0f;
        float im = 0.0f;
        for (uint32_t n = 0; n < kN; ++n) {
            const float xv = xp[n];
            re += xv * cp[n];
            im += xv * sp[n];
        }
        re_out[k] = re;
        im_out[k] = im;
    }
}

void RealDft320::irfft(std::span<const float, kBins> re_in,
                       std::span<const float, kBins> im_in,
                       std::span<float, kN> x_out) const noexcept {
    const float* rp = re_in.data();
    const float* ip = im_in.data();
    for (uint32_t n = 0; n < kN; ++n) {
        const float* cp = cos_inv_.data() + n * kBins;
        const float* sp = sin_inv_.data() + n * kBins;
        float acc = 0.0f;
        for (uint32_t k = 0; k < kBins; ++k) {
            acc += rp[k] * cp[k] + ip[k] * sp[k];
        }
        x_out[n] = acc;
    }
}

}  // namespace onlyme::models
