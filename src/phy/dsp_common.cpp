#include <bit>
#include "logger.hpp"
#include "phy/dsp_common.hpp"
#include "ip/utils.hpp"

static const std::vector<uint8_t> &scrambling_sequence(size_t length, uint16_t seed)
{
    thread_local std::vector<uint8_t> sequence;
    thread_local uint16_t cached_seed = 0;
    thread_local uint16_t lfsr = 0;
    if (seed == 0)
        seed = 0xACE1;
    if (seed != cached_seed)
    {
        sequence.clear();
        cached_seed = lfsr = seed;
    }

    const size_t start = sequence.size();
    if (start < length)
    {
        sequence.resize(length);
        for (size_t i = start; i < length; ++i)
        {
            const uint16_t feedback = (lfsr ^ (lfsr >> 2) ^ (lfsr >> 3) ^ (lfsr >> 5)) & 1;
            lfsr = (lfsr >> 1) | (feedback << 15);
            sequence[i] = feedback;
        }
    }
    return sequence;
}

void scramble(std::vector<uint8_t> &bits, uint16_t seed)
{
    const auto &sequence = scrambling_sequence(bits.size(), seed);
    for (size_t i = 0; i < bits.size(); ++i)
        bits[i] ^= sequence[i];
}

void descramble(std::vector<uint8_t> &bits, uint16_t seed)
{
    scramble(bits, seed);
}

void descramble_llr(std::vector<float> &llr_values, uint16_t seed)
{
    const auto &sequence = scrambling_sequence(llr_values.size(), seed);
    for (size_t i = 0; i < llr_values.size(); ++i)
    {
        const uint32_t sign = uint32_t(sequence[i]) << 31;
        llr_values[i] = std::bit_cast<float>(std::bit_cast<uint32_t>(llr_values[i]) ^ sign);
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

std::vector<std::complex<float>> scaled_ifft_output(const FFTWPlan &ifft, size_t active_count, float tx_scale,
                                                    float boost)
{
    const float limit = 32768.0f * tx_scale;
    float scale = limit * boost / (4.0f * std::sqrt(static_cast<float>(active_count)));
    float peak = 0.0f;
    for (size_t i = 0; i < ifft.size; ++i)
        peak = std::max({ peak, std::abs(ifft.out[i][0]), std::abs(ifft.out[i][1]) });
    if (peak > 0.0f)
        scale = std::min(scale, limit * 0.95f / peak);

    std::vector<std::complex<float>> output(ifft.size);
    for (size_t i = 0; i < ifft.size; ++i)
        output[i] = { ifft.out[i][0] * scale, ifft.out[i][1] * scale };
    return output;
}
