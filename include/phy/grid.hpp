#pragma once

#include "phy/types.hpp"
#include "ip/fec_codec.hpp"

#include <algorithm>
#include <complex>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

struct RB {
    size_t rb; // index RB
    size_t re; // available RE
};

class Grid {
  public:
    explicit Grid(const DSP &config, size_t num_symbols = 14, size_t num_ctrl_symbols = 2);

    Grid(size_t n_fft, size_t cp_len, size_t pilot_spacing, size_t num_symbols, size_t num_ctrl_symbols = 1, size_t buffer = 7680, float tx_scale = 0.5f, float tx_boost_db = 0);

    static constexpr size_t SC_PER_RB = 12;

    void frame(std::vector<int16_t> &buffer);
    void empty_frame(std::vector<int16_t> &buffer) const;

    [[nodiscard]] size_t n_fft() const noexcept { return n_fft_; }
    [[nodiscard]] size_t cp_len() const noexcept { return cp_len_; }
    [[nodiscard]] size_t zc_len() const noexcept { return 63; }
    [[nodiscard]] size_t pilot_spacing() const noexcept { return pilot_spacing_; }
    [[nodiscard]] size_t symbol_length() const noexcept { return n_fft_ + cp_len_; }
    [[nodiscard]] size_t active_count() const noexcept { return num_subcarriers_; }
    [[nodiscard]] size_t right_zone_end() const noexcept { return num_subcarriers_ / 2; }
    [[nodiscard]] size_t left_zone_start() const noexcept { return n_fft_ - (num_subcarriers_ / 2); }

    [[nodiscard]] size_t sc_to_fft(size_t sc) const noexcept
    {
        const size_t half = num_subcarriers_ / 2;
        return (sc < half) ? (1 + sc) : (n_fft_ - half + (sc - half));
    }
    [[nodiscard]] size_t fft_to_sc(size_t k) const noexcept
    {
        const size_t half = num_subcarriers_ / 2;
        return (k <= half) ? (k - 1) : (k - n_fft_ + num_subcarriers_);
    }

    [[nodiscard]] size_t last_used_symbol() const;
    [[nodiscard]] size_t num_symbols() const noexcept { return num_symbols_; }
    [[nodiscard]] size_t num_data_symbols() const noexcept { return num_symbols_ - num_ctrl_symbols_; }
    [[nodiscard]] size_t num_rbs() const noexcept { return num_rbs_; }
    [[nodiscard]] size_t num_subcarriers() const noexcept { return num_subcarriers_; }
    [[nodiscard]] size_t num_ctrl_symbols() const noexcept { return num_ctrl_symbols_; }
    [[nodiscard]] const std::vector<size_t> &pilots(size_t sym) const { return pilots_by_sym_[sym]; }
    [[nodiscard]] const std::vector<size_t> &data_subcarriers(size_t sym) const { return data_by_sym_[sym]; }
    [[nodiscard]] const std::vector<size_t> &pilots() const { return pilots(num_ctrl_symbols_); }
    [[nodiscard]] const std::vector<size_t> &data_subcarriers() const { return data_subcarriers(num_ctrl_symbols_); }
    [[nodiscard]] std::span<const std::complex<float>> rb_slice(std::span<const std::complex<float>> equalized, size_t rb_start, size_t rb_count) const;

    [[nodiscard]] std::vector<std::vector<RB>> available_rb_re_per_symbol() const;
    [[nodiscard]] size_t get_available_data_re() const;
    [[nodiscard]] size_t calculate_tun_mtu(Modulation mod, const PunctConfig &punct_cfg, size_t overhead_bytes = 12) const;

    void reset();
    [[nodiscard]] AllocStatus can_allocate(const Allocation &alloc) const;
    void apply_allocations(std::span<Allocation> allocations);
    std::optional<DCI> apply_allocation(Allocation &alloc);
    void apply_dci(const DCI &dci);
    void apply_dci(std::span<const std::complex<float>> dci_symbols, size_t first_sym);
    std::vector<DCI> decode_dci(std::span<const std::complex<float>> dci_symbols, uint16_t rnti) const;

    DLChannel &type_at(size_t sym, size_t sc)
    {
        return map_[sym * num_subcarriers_ + sc];
    }
    DLChannel type_at(size_t sym, size_t sc) const
    {
        return map_[sym * num_subcarriers_ + sc];
    }
    std::complex<float> &sample_at(size_t sym, size_t sc)
    {
        return samples_[sym * num_subcarriers_ + sc];
    }
    const std::complex<float> &sample_at(size_t sym, size_t sc) const
    {
        return samples_[sym * num_subcarriers_ + sc];
    }

    std::span<DLChannel> get_rb_map(size_t sym, size_t rb)
    {
        return { &map_[sym * num_subcarriers_ + rb * SC_PER_RB], SC_PER_RB };
    }
    std::span<const DLChannel> get_rb_map(size_t sym, size_t rb) const
    {
        return { &map_[sym * num_subcarriers_ + rb * SC_PER_RB], SC_PER_RB };
    }
    std::span<std::complex<float>> get_rb_samples(size_t sym, size_t rb)
    {
        return { &samples_[sym * num_subcarriers_ + rb * SC_PER_RB], SC_PER_RB };
    }
    std::span<const std::complex<float>> get_rb_samples(size_t sym, size_t rb) const
    {
        return { &samples_[sym * num_subcarriers_ + rb * SC_PER_RB], SC_PER_RB };
    }

    std::span<DLChannel> get_symbol_map(size_t sym)
    {
        return { &map_[sym * num_subcarriers_], num_subcarriers_ };
    }
    std::span<const DLChannel> get_symbol_map(size_t sym) const
    {
        return { &map_[sym * num_subcarriers_], num_subcarriers_ };
    }
    std::span<std::complex<float>> get_symbol_samples(size_t sym)
    {
        return { &samples_[sym * num_subcarriers_], num_subcarriers_ };
    }
    std::span<const std::complex<float>> get_symbol_samples(size_t sym) const
    {
        return { &samples_[sym * num_subcarriers_], num_subcarriers_ };
    }
    [[nodiscard]] bool symbol_has_data(size_t sym) const noexcept
    {
        auto sym_map = get_symbol_map(sym);
        return std::any_of(sym_map.begin(), sym_map.end(), [](DLChannel ch)
                           { return ch == DLChannel::DATA || ch == DLChannel::CTRL; });
    }

    template <typename Func>
    void for_each_sc(size_t sym, DLChannel target_type, Func &&callback)
    {
        const size_t row_offset = sym * num_subcarriers_;
        for (size_t sc = 0; sc < num_subcarriers_; ++sc)
        {
            if (map_[row_offset + sc] == target_type)
                callback(sc, samples_[row_offset + sc]);
        }
    }

    void import_symbol_from_fft(size_t sym, const FFTWPlan &fft);

    void render_symbol_to_ifft(size_t sym, FFTWPlan &ifft) const;
    void export_to_time_domain(FFTWPlan &ifft, std::vector<int16_t> &tx_buffer) const;
    const std::vector<std::complex<float>> &ofdm_zadoff_chu_symbol() const noexcept { return zadoff_chu; }

    std::vector<DLChannel> &get_map() { return map_; }
  private:
    size_t n_fft_;
    size_t cp_len_;
    size_t pilot_spacing_;
    size_t num_rbs_;
    size_t buffer_size;
    float tx_scale_, tx_boost_;

    size_t num_symbols_;
    size_t num_ctrl_symbols_;
    size_t num_subcarriers_;

    std::vector<std::complex<float>> samples_;
    std::vector<DLChannel> map_;
    std::vector<DLChannel> empty_map_;
    std::vector<std::complex<float>> empty_samples_;

    std::vector<size_t> rb_data_offset_;
    std::vector<size_t> pilots_uniform_;
    std::vector<size_t> data_uniform_;
    std::vector<size_t> pilots_dmrs_;
    std::vector<size_t> data_dmrs_;
    std::vector<size_t> data_pure_;

    std::vector<std::vector<size_t>> pilots_by_sym_;
    std::vector<std::vector<size_t>> data_by_sym_;
    std::vector<std::complex<float>> zadoff_chu;
    bool is_current_frame_has_allocations{ false };
    std::vector<std::complex<float>> build_zadoff_chu_();
    void build_tables_();
    void build_carrier_tables_();

    FFTWPlan plan;
};
