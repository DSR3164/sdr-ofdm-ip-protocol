#include "phy/dsp_rx/sync.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <stdexcept>

size_t correlation_fft_length(size_t signal_length, size_t reference_length)
{
    const size_t required = signal_length + reference_length - 1;
    size_t result = 1;
    while (result < required)
    {
        if (result > static_cast<size_t>(std::numeric_limits<int>::max()) / 2)
            logs::dsp.warn("Correlation FFT is too large");

        result *= 2;
    }
    return result;
}

size_t pick_decimation(size_t n_fft, size_t half)
{
    size_t d = 1;
    while (d * 8 * (half + 1) <= n_fft)
        d *= 2;
    return d;
}

std::vector<float> design_lowpass(size_t d)
{
    const size_t len = 8 * d + 1;
    const double c = (len - 1) / 2.0;
    const double fc = 0.5 / static_cast<double>(d);
    constexpr double pi = 3.14159265358979323846;
    std::vector<float> h(len);
    double sum = 0.0;
    for (size_t j = 0; j < len; ++j)
    {
        const double x = static_cast<double>(j) - c;
        const double arg = 2.0 * pi * fc * x;
        const double sinc = (x == 0.0) ? 1.0 : std::sin(arg) / arg;
        const double win = 0.54 - 0.46 * std::cos(2.0 * pi * j / (len - 1));
        h[j] = static_cast<float>(2.0 * fc * sinc * win);
        sum += h[j];
    }
    for (auto &v : h)
        v = static_cast<float>(v / sum);
    return h;
}

void decimate(std::span<const std::complex<float>> x, const std::vector<float> &h, size_t d, std::vector<std::complex<float>> &out)
{
    const long len = static_cast<long>(h.size());
    const long c = (len - 1) / 2;
    const long n = static_cast<long>(x.size());
    const size_t count = (x.size() + d - 1) / d;
    out.resize(count);
    for (size_t k = 0; k < count; ++k)
    {
        const long base = static_cast<long>(k * d) - c;
        const long j0 = std::max(0L, -base);
        const long j1 = std::min(len, n - base);
        float re = 0.0f, im = 0.0f;
        for (long j = j0; j < j1; ++j)
        {
            re += h[j] * x[base + j].real();
            im += h[j] * x[base + j].imag();
        }
        out[k] = { re, im };
    }
}

ZCCorrFFT::ZCCorrFFT(size_t signal_length, const std::vector<std::complex<float>> &reference, size_t n_fft, size_t half)
    : reference_length_(reference.size()),
      max_signal_length_(signal_length),
      decim_(pick_decimation(n_fft, half)),
      taps_(design_lowpass(decim_)),
      reference_td_(reference),
      ref_d_len_((reference.size() + decim_ - 1) / decim_),
      forward_(correlation_fft_length((signal_length + decim_ - 1) / decim_, ref_d_len_)),
      backward_(forward_.size, FFTWPlan::Inverse),
      reference_spectrum_(forward_.size),
      prefix_((signal_length + decim_ - 1) / decim_ + 1)
{
    for (const auto &r : reference)
        reference_energy_ += std::norm(r);
    if (reference_energy_ <= 0.0)
        logs::dsp.warn("Zero-energy synchronization reference");

    std::vector<std::complex<float>> ref_d;
    decimate(reference, taps_, decim_, ref_d);
    for (const auto &r : ref_d)
        reference_energy_d_ += std::norm(r);

    forward_.clear();
    for (size_t i = 0; i < ref_d.size(); ++i)
    {
        forward_.in[i][0] = ref_d[i].real();
        forward_.in[i][1] = ref_d[i].imag();
    }
    fftwf_execute(forward_.plan);
    for (size_t i = 0; i < forward_.size; ++i)
        reference_spectrum_[i] = { forward_.out[i][0], -forward_.out[i][1] };
}

int ZCCorrFFT::find_peak(std::span<const std::complex<float>> signal, float threshold, int min_start)
{
    if (signal.size() <= reference_length_)
        return -1;
    if (signal.size() > max_signal_length_)
        logs::dsp.warn("Correlation input exceeds the planned size");

    decimate(signal, taps_, decim_, dec_);
    const size_t nd = dec_.size();
    if (nd <= ref_d_len_)
        return -1;

    forward_.clear();
    for (size_t i = 0; i < nd; ++i)
    {
        forward_.in[i][0] = dec_[i].real();
        forward_.in[i][1] = dec_[i].imag();
    }
    fftwf_execute(forward_.plan);
    for (size_t i = 0; i < forward_.size; ++i)
    {
        const std::complex<float> v = std::complex<float>(forward_.out[i][0], forward_.out[i][1]) * reference_spectrum_[i];
        backward_.in[i][0] = v.real();
        backward_.in[i][1] = v.imag();
    }
    fftwf_execute(backward_.plan);

    prefix_[0] = 0.0;
    for (size_t i = 0; i < nd; ++i)
        prefix_[i + 1] = prefix_[i] + std::norm(dec_[i]);

    const size_t count = nd - ref_d_len_ + 1;
    metrics_.resize(count);
    const double normalization = 1.0 / static_cast<double>(forward_.size);
    const float norm_sq = static_cast<float>(normalization * normalization);
    const float inv_ref = 1.0f / static_cast<float>(reference_energy_d_);
    for (size_t i = 0; i < count; ++i)
    {
        const double energy = prefix_[i + ref_d_len_] - prefix_[i];
        const float re = backward_.out[i][0];
        const float im = backward_.out[i][1];
        const float corr_mag_sq = (re * re + im * im) * norm_sq;
        metrics_[i] = (energy > 1e-6) ? static_cast<float>(corr_mag_sq * inv_ref / energy) : 0.0f;
    }

    for (size_t i = 0; i + 1 < count; ++i)
        if (metrics_[i] >= threshold && (i == 0 || metrics_[i] >= metrics_[i - 1]) && metrics_[i] >= metrics_[i + 1])
        {
            const int peak = refine_peak(signal, static_cast<long>(i * decim_));
            if (peak >= min_start)
                return peak;
        }
    return -1;
}

int ZCCorrFFT::refine_peak(std::span<const std::complex<float>> signal, long coarse) const
{
    const long last = static_cast<long>(signal.size() - reference_length_);
    const long lo = std::max(0L, coarse - static_cast<long>(decim_));
    const long hi = std::min(last, coarse + static_cast<long>(decim_));

    double energy = 0.0;
    for (size_t k = 0; k < reference_length_; ++k)
        energy += std::norm(signal[lo + k]);

    long best = lo;
    double best_metric = -1.0;
    for (long n = lo; n <= hi; ++n)
    {
        if (n != lo)
            energy += std::norm(signal[n + reference_length_ - 1]) - std::norm(signal[n - 1]);
        std::complex<float> acc{ 0.0f, 0.0f };
        for (size_t k = 0; k < reference_length_; ++k)
            acc += signal[n + k] * std::conj(reference_td_[k]);
        const double metric = (energy > 1e-6)
                                  ? static_cast<double>(std::norm(acc)) / (reference_energy_ * energy)
                                  : 0.0;
        if (metric > best_metric)
        {
            best_metric = metric;
            best = n;
        }
    }
    return static_cast<int>(best);
}

void ZCCorrFFT::interpolate_metrics(std::vector<double> &out, size_t target_size) const
{
    out.assign(target_size, 0.0f);
    if (metrics_.empty() || decim_ == 0)
        return;

    const size_t max_blocks = std::min(metrics_.size(), target_size / decim_);
    for (size_t i = 0; i < max_blocks; ++i)
    {
        std::fill_n(out.begin() + i * decim_, decim_, metrics_[i]);
    }

    const size_t rem_start = max_blocks * decim_;
    if (rem_start < target_size && max_blocks < metrics_.size())
    {
        std::fill(out.begin() + rem_start, out.end(), metrics_[max_blocks]);
    }
}

std::vector<double> ZCCorrFFT::get_interpolated_metrics(size_t target_size) const
{
    std::vector<double> out;
    interpolate_metrics(out, target_size);
    return out;
}
