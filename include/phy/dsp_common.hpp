#pragma once

#include "common.hpp"
#include "logger.hpp"

#include <algorithm>
#include <complex>
#include <cstddef>
#include <cstdint>
#include <fftw3.h>
#include <limits>
#include <mutex>
#include <numbers>
#include <vector>

constexpr auto pi = std::numbers::pi_v<float>;
constexpr auto tau = std::numbers::pi_v<float> * 2.0f;

constexpr size_t header_raw_bits = 32;
constexpr size_t max_data_symbols = 15;
constexpr size_t max_payload_bits = std::numeric_limits<uint16_t>::max();

class Grid;

[[nodiscard]] constexpr size_t get_bits_per_symbol(Modulation mod) noexcept
{
    switch (mod)
    {
    case Modulation::BPSK:
        return 1;
    case Modulation::QPSK:
        return 2;
    case Modulation::QAM16:
        return 4;
    case Modulation::QAM64:
        return 6;
    case Modulation::QAM256:
        return 8;
    }
    return 0;
}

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

inline int16_t clip(float x)
{
    return static_cast<int16_t>(std::clamp(x, -16384.0f, 16384.0f));
}

inline size_t ceil_div(size_t value, size_t divisor)
{
    return value / divisor + static_cast<size_t>(value % divisor != 0);
}

std::mutex &fftw_mutex();

struct FFTWPlan {
    size_t size;
    fftwf_complex *in = nullptr;
    fftwf_complex *out = nullptr;
    fftwf_plan plan = nullptr;

    enum class Direction : bool
    {
        Inverse = false,
        Forward = true
    };
    using enum Direction;

    FFTWPlan(int size, Direction direction = Forward);
    ~FFTWPlan();

    FFTWPlan(const FFTWPlan &) = delete;
    FFTWPlan &operator=(const FFTWPlan &) = delete;
    FFTWPlan(FFTWPlan &&) = delete;
    FFTWPlan &operator=(FFTWPlan &&) = delete;

    void clear();
};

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
    assert(rb_count >= 1 && rb_start + rb_count <= total_rbs);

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

enum class AllocStatus : uint8_t
{
    OK = 0,
    OUT_OF_BOUNDS_RB,
    OUT_OF_BOUNDS_SYM,
    COLLISION_WITH_CTRL,
    OVERLAP_DETECTED,
    PAYLOAD_SIZE_MISMATCH
};

inline const std::string status_to_string(AllocStatus status)
{
    switch (status)
    {
    case AllocStatus::OK:
        return "OK";
    case AllocStatus::OUT_OF_BOUNDS_RB:
        return "OUT_OF_BOUNDS_RB";
    case AllocStatus::OUT_OF_BOUNDS_SYM:
        return "OUT_OF_BOUNDS_SYM";
    case AllocStatus::COLLISION_WITH_CTRL:
        return "COLLISION_WITH_CTRL";
    case AllocStatus::OVERLAP_DETECTED:
        return "OVERLAP_DETECTED";
    case AllocStatus::PAYLOAD_SIZE_MISMATCH:
        return "PAYLOAD_SIZE_MISMATCH";
    default:
        return "ERROR";
    }
}

struct DCI {
    uint16_t rnti = 0;
    uint16_t riv = 0;
    uint8_t sliv = 0;
    Modulation mod = M::QAM64;
    uint16_t bits = 0;
    // TODO: uint8_t mcs;
    // TODO: uint8_t harq_id;
    // TODO: uint8_t ndi;
};

struct SlotTxPlan {
    size_t slot_idx = 0;
    std::vector<Allocation> entries;

    void clear() { entries.clear(); }

    void add(Allocation &&alloc)
    {
        entries.push_back(std::move(alloc));
    }
};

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

void scramble(std::vector<uint8_t> &bits, uint8_t seed = 0x5B);
void descramble(std::vector<uint8_t> &bits, uint8_t seed = 0x5B);
void descramble_llr(std::vector<float> &llr_values, uint8_t seed = 0x5B);

struct DSPFrameHeader {
    Modulation modulation = Modulation::QAM64;
    uint8_t ofdm_symbols_count = 0;
    uint16_t bits_count = 0;

    DSPFrameHeader(M modulation = M::BPSK, uint8_t ofmd_symbols_count = 0, uint16_t bits_count = 0)
        : modulation(modulation),
          ofdm_symbols_count(ofmd_symbols_count),
          bits_count(bits_count)
    {
    }
};

std::vector<uint8_t> packFrameHeader(const DSPFrameHeader &header);
bool unpackFrameHeader(const std::vector<uint8_t> &bits, const size_t data_re, DSPFrameHeader &header);

std::vector<uint8_t> encode(const std::vector<uint8_t> &data);
size_t encoded_header_length();
bool decode(std::vector<float> &llr, size_t encoded_size, std::vector<uint8_t> &bits);

std::vector<std::complex<float>> generate_zc(int L, int q);
std::vector<std::complex<float>> scaled_ifft_output(const FFTWPlan &ifft, size_t active_count);
std::vector<std::complex<float>> ofdm_zadoff_chu_symbol(const Grid &grid, FFTWPlan &ifft);
std::vector<std::complex<float>> ofdm_zadoff_chu_symbol(const Grid &grid);
