#pragma once

#include <cstdint>
#include <span>
#include <vector>

namespace onlyme::models {

// Exact real-valued DFT/IDFT matching numpy.fft.rfft(x, n=N) and numpy.fft.irfft(X, n=N)
// for N = 320 (161 complex bins). Precomputes cos/sin tables once; zero heap alloc per frame.
class RealDft320 {
public:
    static constexpr uint32_t kN = 320;
    static constexpr uint32_t kBins = kN / 2 + 1;  // 161

    RealDft320();

    // Computes X = rfft(x) where x has 320 floats; outputs 161 real + 161 imag floats.
    void rfft(std::span<const float, kN> x,
              std::span<float, kBins> re_out,
              std::span<float, kBins> im_out) const noexcept;

    // Computes x = irfft(re + j*im, n=320).
    void irfft(std::span<const float, kBins> re_in,
               std::span<const float, kBins> im_in,
               std::span<float, kN> x_out) const noexcept;

private:
    std::vector<float> cos_fwd_;  // [kBins * kN]
    std::vector<float> sin_fwd_;  // [kBins * kN] (stores -sin(2*pi*k*n/N))
    std::vector<float> cos_inv_;  // [kN * kBins] (scaled by weight / kN)
    std::vector<float> sin_inv_;  // [kN * kBins] (stores -weight * sin(2*pi*k*n/N) / kN)
};

}  // namespace onlyme::models
