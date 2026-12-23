#include "ip/fec_codec.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#ifdef __AVX2__
#include <immintrin.h>
#endif
#include <vector>

std::vector<uint8_t> conv_encoder(const std::vector<uint8_t> &bytes)
{
    if (bytes.empty())
        return {};

    const size_t out_bits = bytes.size() * 8 * n;
    std::vector<uint8_t> encoded_bytes((out_bits + 7) / 8, 0);

    // MSB first, so the final m bits are the low bits of the last byte.
    static_assert(m <= 8);
    uint8_t state = bytes.back() & (num_states - 1);
    size_t byte_in_pos = 0;
    size_t byte_out_pos = 0;
    int bit_in_pos = 0;
    int bit_out_pos = 0;

    auto encode_bit = [&](uint8_t u)
    {
        uint8_t win = (state << 1) | u;
        uint8_t b1 = (__builtin_popcount(win & g_1)) % 2;
        uint8_t b2 = (__builtin_popcount(win & g_2)) % 2;
        encoded_bytes[byte_out_pos] |= (b1 << (7 - bit_out_pos));
        if (++bit_out_pos == 8)
        {
            bit_out_pos = 0;
            byte_out_pos++;
        }
        encoded_bytes[byte_out_pos] |= (b2 << (7 - bit_out_pos));
        if (++bit_out_pos == 8)
        {
            bit_out_pos = 0;
            byte_out_pos++;
        }
        state = win & ((1 << m) - 1);
    };

    while (byte_in_pos < bytes.size())
    {
        uint8_t u = (bytes[byte_in_pos] >> (7 - bit_in_pos)) & 1U;
        if (++bit_in_pos == 8)
        {
            bit_in_pos = 0;
            byte_in_pos++;
        }
        encode_bit(u);
    }

    return encoded_bytes;
}

#if defined(__GNUC__) && !defined(__clang__) && defined(__FAST_MATH__)
__attribute__((optimize("no-associative-math")))
#endif
std::vector<uint8_t>
viterbi_decoder_llr(const std::vector<float> &llr)
{
    static_assert(g_1 == 7 && g_2 == 5 && n == 2 && num_states == 4);
    const size_t steps = llr.size() / 2;
    if (steps == 0 || llr.size() % (8 * n) != 0)
        return {};

    constexpr float unreachable = std::numeric_limits<float>::infinity();
    float best_metric = VINF_F;
    unsigned state = 0;

#if defined(__AVX2__) && defined(__GNUC__) && !defined(__clang__) && defined(__FAST_MATH__)
    // Each 128-bit lane tracks the four states for one starting hypothesis.
    // Store four traceback decisions per hypothesis in a single 16-bit word.
    thread_local std::vector<uint16_t> history;
    history.resize(steps);
    const auto inf = _mm256_set1_ps(unreachable);
    auto paths01 = _mm256_blend_ps(inf, _mm256_setzero_ps(), 0x21);
    auto paths23 = _mm256_blend_ps(inf, _mm256_setzero_ps(), 0x84);
    for (size_t t = 0; t < steps; ++t)
    {
        const float x = llr[2 * t], y = llr[2 * t + 1];
        const float sum = x + y;
        const auto branch = _mm256_setr_ps(-sum, sum, x, y, -sum, sum, x, y);
        const auto other = _mm256_permute_ps(branch, _MM_SHUFFLE(2, 3, 0, 1));
        const auto correction = _mm256_setr_ps(0, 0, y, x, 0, 0, y, x);
        const auto swapped = _mm256_permute_ps(correction, _MM_SHUFFLE(2, 3, 0, 1));
        auto advance = [&](__m256 &metrics)
        {
            const auto a = _mm256_sub_ps(_mm256_add_ps(_mm256_unpacklo_ps(metrics, metrics), branch), correction);
            const auto b = _mm256_sub_ps(_mm256_add_ps(_mm256_unpackhi_ps(metrics, metrics), other), swapped);
            metrics = _mm256_min_ps(a, b);
            const auto invalid = _mm256_cmp_ps(metrics, _mm256_set1_ps(VINF_F), _CMP_GE_OQ);
            if (_mm256_movemask_ps(invalid))
                metrics = _mm256_blendv_ps(metrics, inf, invalid);
            return _mm256_movemask_ps(_mm256_cmp_ps(b, a, _CMP_LT_OQ));
        };
        history[t] = advance(paths01) | (advance(paths23) << 8);
    }

    alignas(32) float costs[num_states * num_states];
    _mm256_store_ps(costs, paths01);
    _mm256_store_ps(costs + 8, paths23);
    for (unsigned start = 0; start < num_states; ++start)
    {
        const float closed = costs[start * num_states + start];
        if (closed < best_metric)
        {
            best_metric = closed;
            state = start;
        }
    }
    const unsigned shift = state * num_states;
    const auto &best_history = history;
#else
    constexpr unsigned shift = 0;
    thread_local std::vector<uint8_t> history, best_history;
    history.resize(steps);
    best_history.resize(steps);
    // Exact tail-biting ML search. Only paths returning to their start compete.
    for (unsigned start = 0; start < num_states; ++start)
    {
        alignas(16) float costs[num_states] = { unreachable, unreachable, unreachable, unreachable };
        costs[start] = 0;
        auto &[d0, d1, d2, d3] = costs;
        for (size_t t = 0; t < steps; ++t)
        {
            const float x = llr[2 * t], y = llr[2 * t + 1];
            const float sum = x + y;

            const float a0 = d0 - sum, b0 = d2 + sum;
            const float a1 = d0 + sum, b1 = d2 - sum;
#if defined(__GNUC__) && !defined(__clang__) && defined(__FAST_MATH__)
            const float a2 = (d1 + x) - y, b2 = (d3 + y) - x;
            const float a3 = (d1 + y) - x, b3 = (d3 + x) - y;
#else
            const float diff = x - y;
            const float a2 = d1 + diff, b2 = d3 - diff;
            const float a3 = d1 - diff, b3 = d3 + diff;
#endif
            history[t] = (b0 < a0) | ((b1 < a1) << 1) | ((b2 < a2) << 2) | ((b3 < a3) << 3);
            d0 = std::min(a0, b0);
            d1 = std::min(a1, b1);
            d2 = std::min(a2, b2);
            d3 = std::min(a3, b3);

            if (std::max(std::max(d0, d1), std::max(d2, d3)) >= VINF_F)
            {
                if (d0 >= VINF_F)
                    d0 = unreachable;
                if (d1 >= VINF_F)
                    d1 = unreachable;
                if (d2 >= VINF_F)
                    d2 = unreachable;
                if (d3 >= VINF_F)
                    d3 = unreachable;
            }
        }
        if (costs[start] < best_metric)
        {
            best_metric = costs[start];
            state = start;
            best_history.swap(history);
        }
    }
#endif
    if (best_metric >= VINF_F)
        return {};

    std::vector<uint8_t> decoded_bytes((steps + 7) / 8, 0);
    for (size_t t = steps; t-- > 0;)
    {
        decoded_bytes[t / 8] |= (state & 1U) << (7 - t % 8);
        const unsigned high = (best_history[t] >> (shift + state)) & 1U;
        state = (state >> 1) | (high << 1);
    }
    return decoded_bytes;
}

std::vector<uint8_t> interleaving_(const std::vector<uint8_t> &input)
{
    constexpr size_t C = 8;

    const size_t n = input.size();
    const size_t rows = (n + C - 1) / C;

    std::vector<uint8_t> out;
    out.reserve(n);

    for (size_t col = 0; col < C; ++col)
    {
        for (size_t row = 0; row < rows; ++row)
        {
            const size_t idx = row * C + col;

            if (idx < n)
                out.push_back(input[idx]);
        }
    }

    return out;
}

std::vector<float> deinterleaving_float(const std::vector<float> &input)
{
    constexpr size_t C = 8;

    const size_t n = input.size();
    const size_t rows = n / C;
    const size_t tail = n % C;
    std::vector<float> out(n);

    std::array<size_t, C> offsets;
    for (size_t col = 0; col < C; ++col)
        offsets[col] = col * rows + std::min(col, tail);
    for (size_t row = 0; row < rows; ++row)
        for (size_t col = 0; col < C; ++col)
            out[row * C + col] = input[offsets[col] + row];
    for (size_t col = 0; col < tail; ++col)
        out[rows * C + col] = input[offsets[col] + rows];

    return out;
}

PunctConfig make_punct_config(CodeRate rate)
{
    switch (rate)
    {
    case CodeRate::R_1_2:
        return PunctConfig{ 2, 2, { true, true, false, false, false, false } };
    case CodeRate::R_3_4:
        return PunctConfig{ 6, 4, { true, true, false, true, true, false } };
    }
    return PunctConfig{ 2, 2, { true, true, false, false, false, false } };
}

std::vector<uint8_t> puncture(const std::vector<uint8_t> &coded_bits, const PunctConfig &cfg)
{
    std::vector<uint8_t> out;
    out.reserve(coded_bits.size());

    for (size_t i = 0; i < coded_bits.size(); ++i)
        if (cfg.mask[i % cfg.period])
            out.push_back(coded_bits[i]);

    return out;
}

std::vector<float> depuncture(const std::vector<float> &llr, const PunctConfig &cfg)
{
    size_t periods = (llr.size() + cfg.kept - 1) / cfg.kept;
    std::vector<float> out(periods * cfg.period, 0.0f);

    if (cfg.period == 6 && cfg.kept == 4 && cfg.mask == make_punct_config(CodeRate::R_3_4).mask)
    {
        size_t i = 0, j = 0;
        for (; i + 4 <= llr.size(); i += 4, j += 6)
        {
            out[j] = llr[i];
            out[j + 1] = llr[i + 1];
            out[j + 3] = llr[i + 2];
            out[j + 4] = llr[i + 3];
        }
        for (size_t k = 0; i < llr.size(); ++k)
            if (cfg.mask[k])
                out[j + k] = llr[i++];
        // Mask 110110 keeps 2, 3 or 4 bits for 1, 2 or 3 trellis steps.
        // Never extend a partial period past the tail-biting boundary.
        switch (llr.size() % 4)
        {
        case 1:
            return {};
        case 2:
            out.resize(j + 2);
            break;
        case 3:
            out.resize(j + 4);
            break;
        }
        return out;
    }
    size_t in_idx = 0;
    for (size_t i = 0; i < out.size() && in_idx < llr.size(); ++i)
        if (cfg.mask[i % cfg.period])
            out[i] = llr[in_idx++];

    return out;
}
