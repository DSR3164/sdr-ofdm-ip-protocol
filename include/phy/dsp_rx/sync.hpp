#pragma once

#include "phy/dsp_common.hpp"
#include "phy/grid.hpp"
#include "phy/types.hpp"

#include <array>
#include <cmath>
#include <complex>
#include <span>
#include <vector>

inline void correct_cfo(std::span<const std::complex<float>> samples, size_t first, double epsilon,
                        std::span<std::complex<float>> output)
{
    constexpr size_t width = 8;
    std::array<std::complex<float>, width> phase;
    const auto step = std::polar(1.f, float(-epsilon * width));
    for (size_t j = 0; j < width; ++j)
        phase[j] = std::polar(1.f, float(-epsilon * (first + j)));

    size_t i = 0;
    for (; i + width <= samples.size(); i += width)
    {
        for (size_t j = 0; j < width; ++j)
        {
            output[i + j] = samples[i + j] * phase[j];
            phase[j] *= step;
        }
    }
    for (size_t j = 0; i < samples.size(); ++i, ++j)
        output[i] = samples[i] * phase[j];
}

inline void correct_cfo(std::span<std::complex<float>> samples, size_t first, double epsilon)
{
    correct_cfo(samples, first, epsilon, samples);
}

inline double cfo_est(std::span<const std::complex<float>> signal, size_t zc_start, size_t following_symbols, const Grid &grid, double fallback)
{
    std::complex<float> correlation = 0.0f;
    double total_energy = 0.0;
    auto accumulate = [&](size_t start)
    {
        if (start + grid.symbol_length() > signal.size())
            return;
        for (size_t i = 0; i < grid.cp_len(); ++i)
        {
            const std::complex<float> prefix(signal[start + i]);
            const std::complex<float> tail(signal[start + i + grid.n_fft()]);
            correlation += std::conj(prefix) * tail;
            total_energy += 0.5 * (std::norm(prefix) + std::norm(tail));
        }
    };
    if (zc_start >= grid.cp_len())
        accumulate(zc_start - grid.cp_len());
    for (size_t s = 0; s < following_symbols; ++s)
        accumulate(zc_start + grid.n_fft() + s * grid.symbol_length());
    if (total_energy <= 1e-12 || std::abs(correlation) < 0.15 * total_energy)
        return fallback;
    return std::arg(correlation) / static_cast<double>(grid.n_fft());
}

size_t correlation_fft_length(size_t signal_length, size_t reference_length);

class ZCCorrFFT {
  private:
    int refine_peak(std::span<const std::complex<float>> signal, long coarse) const;
    size_t reference_length_;
    size_t max_signal_length_;
    size_t decim_;
    std::vector<float> taps_;
    std::vector<std::complex<float>> reference_td_;
    size_t ref_d_len_;
    FFTWPlan forward_;
    FFTWPlan backward_;
    std::vector<std::complex<float>> reference_spectrum_;
    std::vector<double> prefix_;
    double reference_energy_ = 0.0;
    size_t band_half_;
    size_t M_;
    std::vector<std::complex<float>> dec_;
    double reference_energy_d_ = 0.0;
  public:
    std::vector<double> metrics_;
    ZCCorrFFT(size_t signal_length, const std::vector<std::complex<float>> &reference, size_t n_fft, size_t half);
    std::vector<double> get_interpolated_metrics(size_t target_size) const;
    void interpolate_metrics(std::vector<double> &out, size_t target_size) const;

    int find_peak(std::span<const std::complex<float>> signal, float threshold, int min_start = 0);
};

inline int ofdm_cp_corr(const std::vector<std::complex<float>> &r, int N, int Lcp, std::vector<double> &plato)
{
    int size = r.size();
    double max_metric = 0.0f;
    int max_index = -1;

    std::complex<double> P = 0.0;
    double R = 0.0;
    double R_cp = 0.0;

    for (int i = 0; i < Lcp; i++)
    {
        P += r[i] * std::conj(r[i + N]);
        R += std::norm(r[i + N]);
        R_cp += std::norm(r[i]);
    }
    for (int d = 0; d < size - N - Lcp; d++)
    {

        double denom = 0.5f * (R_cp + R);
        double metric = std::norm(P) / (denom * denom + 1e-12f);

        if (metric > max_metric && metric > 0.85)
        {
            max_metric = metric;
            max_index = d;
        }

        if (d + 1 >= size - N - Lcp)
            break;

        P -= r[d] * std::conj(r[d + N]);
        P += r[d + Lcp] * std::conj(r[d + N + Lcp]);

        R -= std::norm(r[d + N]);
        R += std::norm(r[d + N + Lcp]);

        R_cp -= std::norm(r[d]);
        R_cp += std::norm(r[d + Lcp]);
        plato[d] = static_cast<double>(metric);
    }

    return max_index;
}

inline void split_to_float(const std::complex<float> *__restrict src, float *__restrict dst_re, float *__restrict dst_im, size_t n)
{
    const float *raw_src = reinterpret_cast<const float *>(src);

    for (size_t i = 0; i < n; ++i)
    {
        dst_re[i] = raw_src[2 * i];
        dst_im[i] = raw_src[2 * i + 1];
    }
}

inline int zc_sync(const std::vector<std::complex<float>> &for_ofdm, const std::vector<std::complex<float>> &zadoff_chu, const float zc_energy, float threshold, int cp_index, int Lcp)
{
    auto N = zadoff_chu.size();
    auto L = for_ofdm.size();
    int sym_len = N + Lcp;

    static std::vector<float> r_re(L);
    static std::vector<float> r_im(L);
    static std::vector<float> zc_re(N);
    static std::vector<float> zc_im(N);

    split_to_float(for_ofdm.data(), r_re.data(), r_im.data(), L);
    split_to_float(zadoff_chu.data(), zc_re.data(), zc_im.data(), N);

    float max_norm = -1.f;
    int best_idx = -1;

    for (int k = 1; k * sym_len <= cp_index; ++k)
    {
        int center = cp_index - k * sym_len;

        for (int offset = -1.1 * Lcp; offset <= 1.1 * Lcp; ++offset)
        {
            int n = center + offset;
            if (n < 0 || n + (int)N > (int)L)
                continue;

            float sum_re = 0.0f;
            float sum_im = 0.0f;
            float sig_energy = 0.0f;

            for (size_t i = 0; i < N; ++i)
            {
                float sr = r_re[n + i];
                float si = r_im[n + i];
                float zr = zc_re[i];
                float zi = zc_im[i];

                sum_re += sr * zr + si * zi;
                sum_im += si * zr - sr * zi;
                sig_energy += sr * sr + si * si;
            }

            float corr = sum_re * sum_re + sum_im * sum_im;
            float norm = corr / (sig_energy * zc_energy + 1e-12f);

            if (norm > max_norm && norm > threshold)
            {
                max_norm = norm;
                best_idx = n;
            }
            else if (best_idx > 0 && norm < threshold)
                return best_idx;
        }
    }

    return best_idx;
}

inline float coarse_cfo(std::vector<std::complex<float>> &r, int max_index, int N, int Lcp, float fs)
{
    if (max_index < 0)
        return 0;
    std::complex<float> P = 0.0f;
    for (int i = 0; i < Lcp; ++i)
        P += r[max_index + i] * std::conj(r[max_index + i + N]);

    float epsilon = std::arg(P) / (tau);

    float cfo_hz = epsilon * fs / N;

    for (size_t n = 0; n < r.size(); ++n)
    {
        float phase = tau * cfo_hz * n / fs;
        r[n] *= std::complex<float>(std::cos(phase), std::sin(phase));
    }

    return cfo_hz;
}

inline int refine_cp_corr(const std::vector<std::complex<float>> &r, int N, int Lcp, int center, int radius)
{
    const int size = static_cast<int>(r.size());
    const int start_d = std::max(0, center - radius);
    const int end_d = std::min(size - N - Lcp - 1, center + radius);

    if (start_d > end_d)
        return -1;

    std::complex<double> P = 0.0;
    double R = 0.0;
    double R_cp = 0.0;

    for (int i = 0; i < Lcp; ++i)
    {
        P += r[start_d + i] * std::conj(r[start_d + i + N]);
        R += std::norm(r[start_d + i + N]);
        R_cp += std::norm(r[start_d + i]);
    }

    double max_metric = -1.0;
    int best_d = -1;

    for (int d = start_d; d <= end_d; ++d)
    {
        const double denom = 0.5 * (R_cp + R);
        const double metric = std::norm(P) / (denom * denom + 1e-12);

        if (metric > max_metric && metric > 0.85)
        {
            max_metric = metric;
            best_d = d;
        }

        if (d == end_d)
            break;

        P -= r[d] * std::conj(r[d + N]);
        P += r[d + Lcp] * std::conj(r[d + N + Lcp]);
        R -= std::norm(r[d + N]);
        R += std::norm(r[d + N + Lcp]);
        R_cp -= std::norm(r[d]);
        R_cp += std::norm(r[d + Lcp]);
    }

    return best_d;
}

inline int zc_sync_full(const std::vector<std::complex<float>> &for_ofdm, const std::vector<std::complex<float>> &zadoff_chu, const float zc_energy, std::vector<double> &plato, float threshold)
{
    auto N = zadoff_chu.size();
    auto L = for_ofdm.size();
    static std::vector<float> r_re(L);
    static std::vector<float> r_im(L);
    static std::vector<float> zc_re(N);
    static std::vector<float> zc_im(N);

    split_to_float(for_ofdm.data(), r_re.data(), r_im.data(), r_im.size());
    split_to_float(zadoff_chu.data(), zc_re.data(), zc_im.data(), zc_im.size());

    float max_norm = -1.f;
    int best_idx = -1;

    for (size_t n = 0; n <= L - N; ++n)
    {
        float sum_re = 0.0f;
        float sum_im = 0.0f;
        float sig_energy = 0.0f;

        for (size_t k = 0; k < N; ++k)
        {
            float sr = r_re[n + k];
            float si = r_im[n + k];
            float zr = zc_re[k];
            float zi = zc_im[k];

            sum_re += sr * zr + si * zi;
            sum_im += si * zr - sr * zi;

            sig_energy += sr * sr + si * si;
        }

        float corr = sum_re * sum_re + sum_im * sum_im;
        float norm = corr / (sig_energy * zc_energy + 1e-12f);

        plato[n] = static_cast<double>(norm);

        if (norm > max_norm && norm > threshold)
        {
            max_norm = norm;
            best_idx = n;
        }
    }

    return best_idx;
}
