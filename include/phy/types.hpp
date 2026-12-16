#pragma once

#include <cstddef>
#include <cstdint>
#include <fftw3.h>
#include <mutex>
#include <string>
#include <vector>

enum class Modulation
{
    BPSK,
    QPSK,
    QAM16,
    QAM64,
    QAM256,
};

using M = Modulation;

enum class DLChannel : uint8_t
{
    EMPTY_DATA = 0,
    EMPTY_CTRL,
    PILOT,
    GUARD,
    DATA,
    CTRL,
    SS
};

struct DSP {
    float cfo = 0.0f;
    int max_index = 0;
    int offset = -2;
    float sample_rate = 7.68e6f;
    float lo_offset = 6e6f;
    float tx_scale = 0.5f;
    float tx_boost_db = 0;

    struct OFDMConfig {
        Modulation mod = Modulation::QAM16;
        size_t n_subcarriers = 512;
        size_t pilot_spacing = 19;
        size_t n_cp = 32;
    } ofdm_cfg;
};

struct Allocation {
    uint16_t rnti = 0;
    size_t rb_start = 0;
    size_t rb_count = 0;
    size_t sym_start = 0;
    size_t sym_count = 0;
    Modulation mod = M::BPSK;
    DLChannel channel = DLChannel::DATA;

    std::vector<uint8_t> data_bits;
};

enum class AllocStatus : uint8_t
{
    OK = 0,
    OUT_OF_BOUNDS_RB,
    OUT_OF_BOUNDS_SYM,
    COLLISION_WITH_CTRL,
    OVERLAP_DETECTED,
    PAYLOAD_SIZE_MISMATCH
};

struct DCI {
    uint16_t rnti = 0;
    uint16_t riv = 0;
    uint8_t sliv = 0;
    Modulation mod = M::QAM64;
    size_t bits = 0;
    // TODO: uint8_t mcs;
    // TODO: uint8_t harq_id;
    // TODO: uint8_t ndi;
};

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

inline const std::string mod_to_string(Modulation mod)
{
    switch (mod)
    {
    case Modulation::BPSK:
        return "BPSK";
    case Modulation::QPSK:
        return "QPSK";
    case Modulation::QAM16:
        return "QAM16";
    case Modulation::QAM64:
        return "QAM64";
    case Modulation::QAM256:
        return "QAM256";
    default:
        return "ERROR";
    }
}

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

inline size_t rbs_from_fft(size_t n_fft)
{
    switch (n_fft)
    {
    case 128:
        return 6;
    case 256:
        return 15;
    case 512:
        return 25;
    case 1024:
        return 50;
    case 1536:
        return 75;
    case 2048:
        return 100;
    default:
        return 0;
    }
}

struct DCIFields {
    static constexpr M mod = M::QPSK;
    static constexpr size_t riv_b = 16;
    static constexpr size_t sliv_b = 7;
    static constexpr size_t mod_b = 3;
    static constexpr size_t bits_b = 20;
    static constexpr size_t crc_bits = 16;
    static constexpr size_t dci_payload_bits = riv_b + sliv_b + mod_b + bits_b;
    static constexpr size_t total_bits = dci_payload_bits + crc_bits;
    static constexpr size_t bps = get_bits_per_symbol(mod);
    static constexpr size_t num_symbols = (total_bits + bps - 1) / bps;
    static constexpr size_t padded_bits = num_symbols * bps;
    static constexpr uint16_t broadcast_rnti = 0xFFFF;
};
