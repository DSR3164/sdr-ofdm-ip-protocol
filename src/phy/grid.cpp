#include "common.hpp"
#include "phy/dsp_tx/modulator.hpp"
#include "phy/grid.hpp"
#include "ip/crc.hpp"
#include "ip/utils.hpp"

#include <algorithm>
#include <complex>
#include <cstddef>
#include <cstdint>
#include <fftw3.h>
#include <numeric>
#include <span>
#include <sys/ioctl.h>
#include <unistd.h>
#include <vector>

std::optional<DCI> Grid::apply_allocation(const Allocation &alloc)
{
    std::vector<std::complex<float>> symbols;
    auto status = can_allocate(alloc);
    if (status != AllocStatus::OK)
    {
        logs::dsp.warn("Cannot allocate: alloc.rb_count={} alloc.sym_count={} {} status={}", alloc.rb_count, alloc.sym_count, mod_to_string(alloc.mod), status_to_string(status));
        return std::nullopt;
    }

    DCI dci{
        alloc.rnti,
        encode_riv(num_rbs_, alloc.rb_start, alloc.rb_count),
        encode_sliv(alloc.sym_start, alloc.sym_count),
        alloc.mod
    };

    modulate(alloc.mod, alloc.data_bits, symbols);

    size_t sym_idx = 0;
    for (size_t sym = alloc.sym_start; sym < alloc.sym_start + alloc.sym_count; ++sym)
    {
        for (size_t sc = alloc.rb_start * SC_PER_RB; sc < (alloc.rb_start + alloc.rb_count) * SC_PER_RB; ++sc)
        {
            auto &type = type_at(sym, sc);
            if (type == DLChannel::EMPTY_DATA && sym_idx < symbols.size())
            {
                sample_at(sym, sc) = symbols[sym_idx++];
                type = DLChannel::DATA;
            }
            else if (type == DLChannel::PILOT)
                sample_at(sym, sc) = get_pilot(alloc.mod);
        }
    }
    return dci;
}

void Grid::apply_dci(const DCI &dci)
{
    constexpr size_t dci_payload_bits = 27;
    constexpr size_t crc_bits = 16;
    constexpr size_t total_bits = dci_payload_bits + crc_bits;
    constexpr M mod = M::QAM64;
    constexpr size_t num_symbols = (total_bits + 5) / 6;
    static BitPacker p(total_bits);
    static std::vector<std::complex<float>> symbols(num_symbols);

    p.push_bits(dci.riv, 16);
    p.push_bits(dci.sliv, 7);
    p.push_bits(static_cast<uint32_t>(dci.mod), 4);

    auto crc = calculateCRC16(p.bits);
    xor_mask(crc, dci.rnti);

    modulate(mod, p.bits, symbols);

    size_t symbols_idx = 0;
    for (size_t sym = 1; sym < num_ctrl_symbols_ && symbols_idx < symbols.size(); ++sym)
    {
        for (size_t sc = 0; sc < num_subcarriers_ && symbols_idx < symbols.size(); ++sc)
        {
            if (type_at(sym, sc) == DLChannel::EMPTY_CTRL)
            {
                sample_at(sym, sc) = symbols[symbols_idx++];
                type_at(sym, sc) = DLChannel::CTRL;
            }
        }
    }
    p.reset();
}

void Grid::apply_dci(std::span<const std::complex<float>> dci_symbols, size_t first_sym)
{
    size_t dci_idx = 0;
    for (size_t sym = first_sym; sym < num_ctrl_symbols_ && dci_idx < dci_symbols.size(); ++sym)
    {
        for (size_t sc = 0; sc < num_subcarriers_ && dci_idx < dci_symbols.size(); ++sc)
        {
            if (type_at(sym, sc) == DLChannel::EMPTY_CTRL)
            {
                sample_at(sym, sc) = dci_symbols[dci_idx++];
                type_at(sym, sc) = DLChannel::CTRL;
            }
        }
    }
}

void Grid::render_symbol_to_ifft(size_t sym, FFTWPlan &ifft) const
{
    std::fill_n(reinterpret_cast<std::complex<float> *>(ifft.in), n_fft_, std::complex<float>{ 0.0f, 0.0f });

    const size_t half_sc = num_subcarriers_ / 2;
    auto *in_ptr = reinterpret_cast<std::complex<float> *>(ifft.in);

    for (size_t i = 0; i < half_sc; ++i)
        in_ptr[1 + i] = sample_at(sym, i);

    for (size_t i = 0; i < half_sc; ++i)
        in_ptr[n_fft_ - half_sc + i] = sample_at(sym, half_sc + i);

    fftwf_execute(ifft.plan);
}

void Grid::import_symbol_from_fft(size_t sym, const FFTWPlan &fft)
{
    const size_t half_sc = num_subcarriers_ / 2;
    const auto *out_ptr = reinterpret_cast<const std::complex<float> *>(fft.out);

    for (size_t i = 0; i < half_sc; ++i)
        sample_at(sym, i) = out_ptr[1 + i];

    for (size_t i = 0; i < half_sc; ++i)
        sample_at(sym, half_sc + i) = out_ptr[n_fft_ - half_sc + i];
}

void Grid::export_to_time_domain(FFTWPlan &ifft, std::vector<int16_t> &tx_buffer) const
{
    const float scale = 1.0f / std::sqrt(static_cast<float>(num_subcarriers_));
    for (size_t sym = 0; sym < num_symbols_; ++sym)
    {
        render_symbol_to_ifft(sym, ifft);

        for (size_t i = n_fft_ - cp_len_; i < n_fft_; ++i)
        {
            tx_buffer.push_back(clip(ifft.out[i][0] * scale));
            tx_buffer.push_back(clip(ifft.out[i][1] * scale));
        }

        for (size_t i = 0; i < n_fft_; ++i)
        {
            tx_buffer.push_back(clip(ifft.out[i][0] * scale));
            tx_buffer.push_back(clip(ifft.out[i][1] * scale));
        }
    }
}
std::vector<std::vector<RB>> Grid::available_rb_re_per_symbol() const
{
    std::vector<std::vector<RB>> result(num_symbols_, std::vector<RB>(num_rbs_));
    for (size_t sym = 0; sym < num_symbols_; ++sym)
        for (size_t rb = 0; rb < num_rbs_; ++rb)
            result[sym][rb] = {
                rb,
                static_cast<size_t>(std::ranges::count(get_rb_map(sym, rb), DLChannel::EMPTY_DATA))
            };
    return result;
}

size_t Grid::get_available_data_re() const
{
    return std::ranges::count(map_, DLChannel::EMPTY_DATA);
}

size_t Grid::calculate_tun_mtu(Modulation mod, const PunctConfig &punct_cfg, size_t overhead_bytes) const
{
    const size_t data_subs = data_subcarriers().size();
    const size_t bps = get_bits_per_symbol(mod);
    if (bps == 0 || data_subs == 0 || punct_cfg.kept == 0)
        return 0;

    const size_t num_ofdm_symbols = num_data_symbols();
    const size_t bits_per_frame = data_subs * bps * num_ofdm_symbols;

    constexpr int n_code = 2;
    const size_t raw_payload_bits = (bits_per_frame * punct_cfg.period) / (n_code * punct_cfg.kept);
    const size_t raw_payload_bytes = raw_payload_bits / 8;

    if (raw_payload_bytes <= overhead_bytes)
        return 0;

    int result = static_cast<int>(raw_payload_bytes - overhead_bytes);
    int aligned = result & ~7;
    if (aligned < 16 && result >= 16)
        aligned = result;

    return static_cast<size_t>(std::max(0, aligned));
}

AllocStatus Grid::can_allocate(const Allocation &alloc) const
{
    size_t re_counter = 0;
    size_t ds = alloc.data_bits.size();
    size_t bps = get_bits_per_symbol(alloc.mod);

    if (alloc.rb_count == 0 || alloc.sym_count == 0)
        return AllocStatus::OUT_OF_BOUNDS_RB;

    if (alloc.rb_start + alloc.rb_count > num_rbs_)
        return AllocStatus::OUT_OF_BOUNDS_RB;

    if (alloc.sym_start + alloc.sym_count > num_symbols_)
        return AllocStatus::OUT_OF_BOUNDS_SYM;

    for (size_t sym = alloc.sym_start; sym < alloc.sym_start + alloc.sym_count; ++sym)
    {
        for (size_t rb = alloc.rb_start; rb < alloc.rb_start + alloc.rb_count; ++rb)
        {
            for (auto type : get_rb_map(sym, rb))
            {
                if (type != DLChannel::EMPTY_DATA && type != DLChannel::PILOT)
                {
                    const bool type_ctrl = type == DLChannel::CTRL || type == DLChannel::EMPTY_CTRL;
                    return (type_ctrl) ? AllocStatus::COLLISION_WITH_CTRL
                                       : AllocStatus::OVERLAP_DETECTED;
                }
                if (type == DLChannel::EMPTY_DATA)
                    re_counter++;
            }
        }
    }

    if (((ds + (bps - 1)) / bps) > re_counter)
        return AllocStatus::PAYLOAD_SIZE_MISMATCH;

    return AllocStatus::OK;
}

void Grid::reset()
{
    std::ranges::fill(samples_, std::complex<float>{ 0.0f, 0.0f });
    std::ranges::fill(map_, DLChannel::EMPTY_DATA);
    pilots_by_sym_.assign(num_symbols_, {});
    data_by_sym_.assign(num_symbols_, {});
    if (num_subcarriers_ == 0 || pilot_spacing_ == 0)
        return;

    const size_t half = num_subcarriers_ / 2;
    const auto pilot = get_pilot(M::BPSK);

    auto pss = get_symbol_map(0);
    std::ranges::fill(pss, DLChannel::SS);

    for (size_t sym = 0; sym < num_symbols_; ++sym)
    {
        auto row = get_symbol_map(sym);
        auto samples = get_symbol_samples(sym);

        if (sym == 0)
        {
            std::ranges::fill(row, DLChannel::SS);
            continue;
        }
        if (sym < num_ctrl_symbols_)
            std::ranges::fill(row, DLChannel::EMPTY_CTRL);

        for (size_t sc = 0; sc < num_subcarriers_; ++sc)
        {
            if (row[sc] != DLChannel::EMPTY_CTRL && row[sc] != DLChannel::SS)
                row[sc] = DLChannel::EMPTY_DATA;
            if (sc % pilot_spacing_ == 0 || sc == half - 1 || sc == half || sc == num_subcarriers_ - 1)
            {
                row[sc] = DLChannel::PILOT;
                samples[sc] = pilot;
            }
        }
    }
    build_tables_();
}

void Grid::build_tables_()
{
    for (size_t sym = 1; sym < num_symbols_; ++sym)
        for (size_t sc = 0; sc < num_subcarriers_; ++sc)
        {
            const auto t = type_at(sym, sc);
            if (t == DLChannel::PILOT)
                pilots_by_sym_[sym].push_back(sc_to_fft(sc));
            else if (t == DLChannel::EMPTY_DATA || t == DLChannel::EMPTY_CTRL)
                data_by_sym_[sym].push_back(sc_to_fft(sc));
        }
}

static size_t rbs_from_fft(size_t n_fft)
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
    case 2048:
        return 100;
    default:
        logs::dsp.error("Unsupported FFT size: {}. Use 128/256/512/1024/2048.", n_fft);
        return 0;
    }
}

Grid::Grid(const DSP::OFDMConfig &config, size_t num_symbols, size_t num_ctrl_symbols)
    : Grid(config.n_subcarriers, config.n_cp, config.pilot_spacing, num_symbols, num_ctrl_symbols)
{
}

Grid::Grid(size_t n_fft, size_t cp_len, size_t ps, size_t num_symbols, size_t num_ctrl_symbols)
    : n_fft_(n_fft),
      cp_len_(cp_len),
      pilot_spacing_(ps),
      num_rbs_(rbs_from_fft(n_fft)),
      num_symbols_(num_symbols),
      num_ctrl_symbols_(num_ctrl_symbols),
      num_subcarriers_(num_rbs_ * SC_PER_RB),
      samples_(num_symbols * num_subcarriers_, { 0.0f, 0.0f }),
      map_(num_symbols * num_subcarriers_, DLChannel::EMPTY_DATA)
{
    reset();
}

void Grid::build_carrier_tables_()
{
    if (num_rbs_ == 0)
        return;

    const size_t half = num_subcarriers_ / 2;

    auto assign_carrier = [&](size_t fft_idx, size_t v_idx)
    {
        if (v_idx % pilot_spacing_ == 0 || fft_idx == half || fft_idx == n_fft_ - half || fft_idx == n_fft_ - 1)
            pilots_uniform_.push_back(fft_idx);
        else
            data_uniform_.push_back(fft_idx);
    };

    size_t idx = 0;

    for (size_t k = 1; k <= half; ++k)
        assign_carrier(k, idx++);

    for (size_t k = n_fft_ - half; k < n_fft_; ++k)
        assign_carrier(k, idx++);

    for (size_t sc = 0; sc < num_subcarriers_; ++sc)
    {
        if (sc % 2 == 0)
            pilots_dmrs_.push_back(sc_to_fft(sc));
        else
            data_dmrs_.push_back(sc_to_fft(sc));
    }

    for (size_t sc = 0; sc < num_subcarriers_; ++sc)
        data_pure_.push_back(sc_to_fft(sc));
}

std::vector<std::complex<float>> ofdm_zadoff_chu_symbol(const Grid &grid, FFTWPlan &ifft)
{
    const size_t length = grid.zc_len();
    const size_t half = length / 2;
    const size_t zc_seq_len = length + 1;
    size_t root = 25;
    while (std::gcd(zc_seq_len, root) != 1)
        ++root;

    const auto zc = generate_zc(length + 1, root);
    ifft.clear();

    for (size_t i = 0; i < half; ++i)
    {
        ifft.in[1 + i][0] = zc[half + i].real();
        ifft.in[1 + i][1] = zc[half + i].imag();
    }

    for (size_t i = 0; i < half; ++i)
    {
        ifft.in[grid.n_fft() - half + i][0] = zc[i].real();
        ifft.in[grid.n_fft() - half + i][1] = zc[i].imag();
    }

    fftwf_execute(ifft.plan);
    auto output = scaled_ifft_output(ifft, length);
    for (auto &sample : output)
        sample = { static_cast<float>(clip(sample.real())), static_cast<float>(clip(sample.imag())) };
    return output;
}

std::vector<std::complex<float>> ofdm_zadoff_chu_symbol(const Grid &grid)
{
    FFTWPlan ifft(grid.n_fft(), FFTWPlan::Inverse);
    return ofdm_zadoff_chu_symbol(grid, ifft);
}
