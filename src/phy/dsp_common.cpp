#include "logger.hpp"
#include "phy/dsp_common.hpp"
#include "ip/utils.hpp"

#include <stdexcept>

std::mutex &fftw_mutex()
{
    static std::mutex mutex;
    return mutex;
}

FFTWPlan::FFTWPlan(int size, Direction direction)
    : size(size)
{
    if (size == 0 || size > std::numeric_limits<int>::max())
        logs::dsp.critical("Invalid FFT length");

    std::scoped_lock lock(fftw_mutex());

    in = static_cast<fftwf_complex *>(fftwf_malloc(sizeof(fftwf_complex) * size));
    out = static_cast<fftwf_complex *>(fftwf_malloc(sizeof(fftwf_complex) * size));

    if (!in || !out)
    {
        fftwf_free(in);
        fftwf_free(out);
        logs::dsp.critical("FFT plan allocation error");
    }

    int sign = (direction == Forward) ? FFTW_FORWARD : FFTW_BACKWARD;
    plan = fftwf_plan_dft_1d(static_cast<int>(size), in, out, sign, FFTW_MEASURE);

    if (!plan)
    {
        fftwf_free(in);
        fftwf_free(out);
        logs::dsp.critical("fftwf_plan_dft_1d failed");
    }
}

FFTWPlan::~FFTWPlan()
{
    std::scoped_lock lock(fftw_mutex());
    fftwf_destroy_plan(plan);
    fftwf_free(in);
    fftwf_free(out);
}

void FFTWPlan::clear()
{
    for (size_t i = 0; i < size; ++i)
    {
        in[i][0] = 0.0f;
        in[i][1] = 0.0f;
    }
}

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

std::vector<uint8_t> packFrameHeader(const DSPFrameHeader &header)
{
    std::vector<uint8_t> bits(header_raw_bits, 0);
    uint8_t mod_val = static_cast<uint8_t>(header.modulation) - 1;
    bits[0] = (mod_val >> 1) & 1;
    bits[1] = mod_val & 1;
    for (int i = 0; i < 4; ++i)
        bits[2 + i] = (header.ofdm_symbols_count >> (3 - i)) & 1;
    for (int i = 0; i < 16; ++i)
        bits[6 + i] = (header.bits_count >> (15 - i)) & 1;
    return bits;
}

bool unpackFrameHeader(const std::vector<uint8_t> &bits, const size_t data_re, DSPFrameHeader &header)
{
    if (bits.size() < 22)
    {
        logs::dsp.warn("Header is less than should be (got {} bits)", bits.size());
        return false;
    }

    DSPFrameHeader candidate;
    candidate.modulation = static_cast<Modulation>(((bits[0] << 1) | bits[1]) + 1);
    for (size_t i = 0; i < 4; ++i)
        candidate.ofdm_symbols_count |= static_cast<uint8_t>(bits[2 + i] << (3 - i));
    for (size_t i = 0; i < 16; ++i)
        candidate.bits_count |= static_cast<uint16_t>(bits[6 + i] << (15 - i));

    const size_t bps = get_bits_per_symbol(candidate.modulation);
    if (bps == 0 || candidate.bits_count == 0 || candidate.ofdm_symbols_count == 0 || candidate.ofdm_symbols_count > max_data_symbols)
        return false;
    if (ceil_div(candidate.bits_count, data_re * bps) != candidate.ofdm_symbols_count)
        return false;

    header = candidate;
    return true;
}

std::vector<uint8_t> encode(const std::vector<uint8_t> &data)
{
    auto bytes = bits_to_bytes<uint8_t>(data, 8);
    auto encoded = conv_encoder(bytes);
    auto bits = byte_to_bits(encoded, 8);
    auto inter = interleaving_(bits);
    return inter;
}

size_t encoded_header_length()
{
    const auto encoded = encode(std::vector<uint8_t>(header_raw_bits, 0));
    if (encoded.empty())
        logs::dsp.error("Header encoder returned no bits");
    return encoded.size();
}

bool decode(std::vector<float> &llr, size_t encoded_size, std::vector<uint8_t> &bits)
{
    if (llr.size() < encoded_size)
        return false;
    llr.resize(encoded_size);
    descramble_llr(llr);
    auto bytes = viterbi_decoder_llr(deinterleaving_float(llr));
    if (bytes.size() < header_raw_bits / 8)
        return false;
    bytes.resize(header_raw_bits / 8);
    bits = byte_to_bits(bytes, 8);
    return bits.size() == header_raw_bits;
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
