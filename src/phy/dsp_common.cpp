#include "logger.hpp"
#include "phy/dsp_common.hpp"
#include "ip/utils.hpp"

void scramble(std::vector<uint8_t> &bits, uint8_t seed)
{
    if (seed == 0 || seed > 0x7F)
    {
        logs::dsp.warn("Scramble seed must be in range [0x01, 0x7F]");
        return;
    }

    uint8_t lfsr = seed;

    for (uint8_t &bit : bits)
    {
        uint8_t feedback = ((lfsr >> 6) ^ (lfsr >> 3)) & 1;
        lfsr = ((lfsr << 1) | feedback) & 0x7F;
        bit ^= feedback;
    }
}

void descramble(std::vector<uint8_t> &bits, uint8_t seed)
{
    scramble(bits, seed);
}

void descramble_llr(std::vector<float> &llr_values, uint8_t seed)
{
    if (seed == 0 || seed > 0x7F)
    {
        logs::dsp.warn("Scramble seed must be in range [0x01, 0x7F]");
        return;
    }

    uint8_t lfsr = seed;

    for (float &llr : llr_values)
    {
        uint8_t feedback = ((lfsr >> 6) ^ (lfsr >> 3)) & 1;
        lfsr = ((lfsr << 1) | feedback) & 0x7F;
        if (feedback)
            llr = -llr;
    }
}

std::vector<uint8_t> encode(const std::vector<uint8_t> &data)
{
    auto bytes = bits_to_bytes<uint8_t>(data, 8);
    auto encoded = conv_encoder(bytes);
    auto bits = byte_to_bits(encoded, 8);
    auto inter = interleaving_(bits);
    return inter;
}

std::vector<std::complex<float>> generate_zc(int L, int q)
{
    std::vector<std::complex<float>> zc(L);

    for (int n = 0; n < L; ++n)
    {
        float phase = -pi * q * n * (n + 1) / L;
        zc[n] = std::exp(std::complex<float>(0, phase));
    }

    return zc;
}

std::vector<std::complex<float>> scaled_ifft_output(const FFTWPlan &ifft, size_t active_count)
{
    float scale = 16384.0f / (4.0f * std::sqrt(static_cast<float>(active_count)));
    float peak = 0.0f;
    for (size_t i = 0; i < ifft.size; ++i)
        peak = std::max({ peak, std::abs(ifft.out[i][0]), std::abs(ifft.out[i][1]) });
    if (peak > 0.0f)
        scale = std::min(scale, 16384.0f * 0.95f / peak);

    std::vector<std::complex<float>> output(ifft.size);
    for (size_t i = 0; i < ifft.size; ++i)
        output[i] = { ifft.out[i][0] * scale, ifft.out[i][1] * scale };
    return output;
}
