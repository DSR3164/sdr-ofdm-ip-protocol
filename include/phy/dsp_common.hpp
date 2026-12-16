#pragma once

#include "logger.hpp"
#include "phy/types.hpp"

#include <algorithm>
#include <complex>
#include <cstddef>
#include <cstdint>
#include <numbers>
#include <vector>

constexpr auto pi = std::numbers::pi_v<float>;
constexpr auto tau = std::numbers::pi_v<float> * 2.0f;

class Grid;

[[nodiscard]] constexpr std::complex<float> get_pilot(Modulation mod) noexcept
{
    switch (mod)
    {
    case Modulation::BPSK:
        [[fallthrough]];
    case Modulation::QPSK:
        return std::complex(0.707106781f, 0.707106781f) / std::sqrt(2.0f);
    case Modulation::QAM16:
        return std::complex(0.948683260f, 0.948683260f) / std::sqrt(2.0f);
    case Modulation::QAM64:
        return std::complex(1.080123500f, 1.080123500f) / std::sqrt(2.0f);
    case Modulation::QAM256:
        return std::complex(1.150447483f, 1.150447483f) / std::sqrt(2.0f);
    }
    return 1.0f;
}

inline std::complex<float> generate_pilot(size_t sym, size_t fft_k) noexcept
{
    uint64_t h = (static_cast<uint64_t>(sym) << 16) ^ fft_k;
    h ^= h >> 33;
    h *= 0xff51afd7ed558ccdULL;
    h ^= h >> 33;
    h *= 0xc4ceb9fe1a85ec53ULL;
    h ^= h >> 33;

    constexpr float inv_sqrt2 = 0.7071067811865475f;
    return { (h & 1) ? inv_sqrt2 : -inv_sqrt2, (h & 2) ? inv_sqrt2 : -inv_sqrt2 };
}

inline int16_t clip(float x)
{
    return static_cast<int16_t>(std::clamp(x, -32768.0f, 32767.0f));
}

inline size_t ceil_div(size_t value, size_t divisor)
{
    return value / divisor + static_cast<size_t>(value % divisor != 0);
}

inline uint8_t encode_sliv(size_t sym_start, size_t sym_count)
{
    constexpr size_t N = 13;
    size_t s = sym_start - 1;
    size_t l = sym_count;

    if ((l - 1) <= (N / 2))
        return static_cast<uint8_t>(N * (l - 1) + s);
    else
        return static_cast<uint8_t>(N * (N - l + 1) + (N - 1 - s));
}

inline std::pair<size_t, size_t> decode_sliv(uint8_t sliv)
{
    constexpr size_t N = 13;
    size_t l_minus_1 = sliv / N;
    size_t s = sliv % N;

    if (s + l_minus_1 < N)
        return { s + 1, l_minus_1 + 1 };
    else
        return { (N - 1 - s) + 1, N - l_minus_1 + 1 };
}

inline uint16_t encode_riv(size_t total_rbs, size_t rb_start, size_t rb_count)
{
    if (rb_count == 0 || rb_start + rb_count > total_rbs)
    {
        logs::dsp.warn("Error while encoding RIV {}, {}, total={}", rb_start, rb_count, total_rbs);
        return 0;
    }

    if ((rb_count - 1) <= (total_rbs / 2))
        return static_cast<uint16_t>(total_rbs * (rb_count - 1) + rb_start);
    else
        return static_cast<uint16_t>(total_rbs * (total_rbs - rb_count + 1) + (total_rbs - 1 - rb_start));
}

inline std::pair<size_t, size_t> decode_riv(size_t num_rbs, uint16_t riv)
{
    size_t l_minus_1 = riv / num_rbs;
    size_t s = riv % num_rbs;

    if (s + l_minus_1 < num_rbs)
        return { s, l_minus_1 + 1 };
    else
    {
        size_t rb_start = num_rbs - 1 - s;
        size_t rb_count = num_rbs - l_minus_1 + 1;
        return { rb_start, rb_count };
    }
}

inline void append_symbol(const std::vector<std::complex<float>> &symbol, size_t cp, std::vector<int16_t> &buffer)
{
    for (size_t i = symbol.size() - cp; i < symbol.size(); ++i)
    {
        buffer.push_back(clip(symbol[i].real()));
        buffer.push_back(clip(symbol[i].imag()));
    }
    for (const auto &sample : symbol)
    {
        buffer.push_back(clip(sample.real()));
        buffer.push_back(clip(sample.imag()));
    }
}

class BitPacker {
  public:
    std::vector<uint8_t> bits;

    explicit BitPacker(size_t reserve_bits = 0)
    {
        if (reserve_bits > 0)
            bits.reserve(reserve_bits);
    }

    inline void push_bit(bool bit)
    {
        bits.push_back(bit ? 1U : 0U);
    }

    inline void push_bits(uint32_t val, size_t num_bits, uint32_t offset = 0)
    {
        uint32_t adjusted = val - offset;
        for (int i = static_cast<int>(num_bits) - 1; i >= 0; --i)
            bits.push_back((adjusted >> i) & 1U);
    }

    inline void reset()
    {
        bits.clear();
    }
};

class BitUnpacker {
    const std::vector<uint8_t> &bits;
    size_t pos = 0;
  public:
    explicit BitUnpacker(const std::vector<uint8_t> &b)
        : bits(b)
    {
    }

    inline bool read_bit()
    {
        return (pos < bits.size()) ? (bits[pos++] & 1U) : false;
    }

    inline uint32_t read_bits(size_t num_bits, uint32_t offset = 0)
    {
        uint32_t val = 0;
        for (size_t i = 0; i < num_bits && pos < bits.size(); ++i)
            val = (val << 1) | (bits[pos++] & 1U);
        return val + offset;
    }
};

void scramble(std::vector<uint8_t> &bits, uint16_t seed = 0xACE1);
void descramble(std::vector<uint8_t> &bits, uint16_t seed = 0xACE1);
void descramble_llr(std::vector<float> &llr_values, uint16_t seed = 0xACE1);

std::vector<uint8_t> encode(const std::vector<uint8_t> &data);

std::vector<std::complex<float>> generate_zc(int L, int q);
std::vector<std::complex<float>> scaled_ifft_output(const FFTWPlan &ifft, size_t active_count, float tx_scale = 0.5f,
                                                    float boost = 1);
