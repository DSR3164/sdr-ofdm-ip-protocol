#include "common.hpp"
#include "phy/dsp_common.hpp"
#include "phy/dsp_rx/demodulator.hpp"
#include "phy/dsp_tx/modulator.hpp"
#include "phy/dsp_tx/transmitter.hpp"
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

struct DCIFields {
    static constexpr M mod = M::QAM64;
    static constexpr size_t riv_b = 16;
    static constexpr size_t sliv_b = 7;
    static constexpr size_t mod_b = 3;
    static constexpr size_t bits_b = 15;
    static constexpr size_t crc_bits = 16;
    static constexpr size_t dci_payload_bits = riv_b + sliv_b + mod_b + bits_b;
    static constexpr size_t total_bits = dci_payload_bits + crc_bits;
    static constexpr size_t bps = get_bits_per_symbol(mod);
    static constexpr size_t num_symbols = (total_bits + bps - 1) / bps;
    static constexpr size_t padded_bits = num_symbols * bps;
};

size_t Grid::last_used_symbol() const
{
    for (size_t sym = num_symbols_; sym-- > num_ctrl_symbols_;)
    {
        const auto row = get_symbol_map(sym);
        const bool used = std::ranges::any_of(row, [](DLChannel t)
                                              { return (t == DLChannel::DATA || t == DLChannel::CTRL); });
        if (used)
            return sym + 1;
    }
    return num_ctrl_symbols_;
}

std::span<const std::complex<float>>
Grid::rb_slice(std::span<const std::complex<float>> equalized, size_t rb_start, size_t rb_count) const
{
    if (rb_start + rb_count > num_rbs_ || rb_data_offset_.size() != num_rbs_ + 1)
        return {};

    const size_t from = rb_data_offset_[rb_start];
    const size_t to = rb_data_offset_[rb_start + rb_count];
    if (to > equalized.size())
        return {};
    return equalized.subspan(from, to - from);
}

void Grid::apply_allocations(std::span<Allocation> allocations)
{
    for (auto &alloc : allocations)
    {
        auto result = apply_allocation(alloc);

        if (not result.has_value())
        {
            logs::dsp.debug("Allocation was not applied [{}]", status_to_string(can_allocate(alloc)));
            logs::dsp.debug("\tRNTI [{}]\tModulation", alloc.rnti, mod_to_string(alloc.mod));
            logs::dsp.debug("\tBytes [{}]", (alloc.data_bits.size() + 7) / 8);
            continue;
        }

        apply_dci(result.value());
    }
};

void Grid::frame(std::vector<int16_t> &buffer)
{
    buffer.clear();
    append_symbol(zadoff_chu, cp_len(), buffer);
    for (size_t sym = 1; sym < last_used_symbol(); ++sym)
    {
        render_symbol_to_ifft(sym, plan);
        append_symbol(scaled_ifft_output(plan, active_count()), cp_len(), buffer);
    }
};

std::optional<DCI> Grid::apply_allocation(Allocation &alloc)
{
    std::vector<std::complex<float>> symbols;
    auto status = can_allocate(alloc);
    if (status != AllocStatus::OK)
    {
        logs::dsp.warn("Cannot allocate: alloc.rb_count={} alloc.sym_count={} {} status={}", alloc.rb_count, alloc.sym_count, mod_to_string(alloc.mod), status_to_string(status));
        return std::nullopt;
    }

    const uint16_t bits = alloc.data_bits.size();

    DCI dci{
        alloc.rnti,
        encode_riv(num_rbs_, alloc.rb_start, alloc.rb_count),
        encode_sliv(alloc.sym_start, alloc.sym_count),
        alloc.mod,
        bits,
    };

    logs::dsp.trace("Encoded DCI {}, {}", dci.rnti, mod_to_string(dci.mod));
    logs::dsp.trace("Get data on sym start = {},  sym count = {}", alloc.sym_start, alloc.sym_count);
    logs::dsp.trace("             RB start = {},   RB count = {}", alloc.rb_start, alloc.rb_count);
    logs::dsp.trace("                 bits = {}", bits);

    scramble(alloc.data_bits);
    pad_to_symbol(alloc.data_bits, get_bits_per_symbol(alloc.mod));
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
    static BitPacker p(DCIFields::padded_bits);
    static std::vector<std::complex<float>> symbols(DCIFields::num_symbols);

    p.push_bits(dci.riv, DCIFields::riv_b);
    p.push_bits(dci.sliv, DCIFields::sliv_b);
    p.push_bits(static_cast<uint32_t>(dci.mod), DCIFields::mod_b);
    p.push_bits(dci.bits, DCIFields::bits_b);

    auto crc = calculateCRC16(p.bits);
    xor_mask(crc, dci.rnti);

    p.push_bits((crc[0] << 8) | crc[1], 16);
    if (p.bits.size() < DCIFields::padded_bits)
        p.bits.insert(p.bits.end(), DCIFields::padded_bits - p.bits.size(), 0);

    scramble(p.bits);
    modulate(DCIFields::mod, p.bits, symbols);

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

std::optional<DCI> Grid::decode_dci(std::span<const std::complex<float>> dci_symbols, uint16_t rnti) const
{
    std::vector<uint8_t> bits;
    std::vector<float> llr;

    for (size_t n = 0; n + DCIFields::num_symbols <= dci_symbols.size(); n += DCIFields::num_symbols)
    {
        demodulate(DCIFields::mod, dci_symbols.subspan(n, DCIFields::num_symbols), bits, llr);
        if (bits.size() < DCIFields::total_bits)
            continue;

        descramble(bits);
        const std::vector<uint8_t> payload(bits.begin(), bits.begin() + DCIFields::dci_payload_bits);
        auto crc = calculateCRC16(payload);
        auto crc_broadcast = calculateCRC16(payload);
        xor_mask(crc, rnti);
        xor_mask(crc_broadcast, static_cast<uint16_t>(0));
        const uint32_t expected = (static_cast<uint32_t>(crc[0]) << 8) | crc[1];
        const uint32_t broadcast = (static_cast<uint32_t>(crc_broadcast[0]) << 8) | crc_broadcast[1];

        BitUnpacker u(bits);
        const uint16_t riv = u.read_bits(DCIFields::riv_b);
        const uint8_t sliv = u.read_bits(DCIFields::sliv_b);
        const uint32_t mod_val = u.read_bits(DCIFields::mod_b);
        const uint16_t bits_count = u.read_bits(DCIFields::bits_b);
        const uint32_t rx_crc = u.read_bits(DCIFields::crc_bits);

        if ((rx_crc != expected) && (rx_crc != broadcast))
            continue;

        return DCI{ rnti, riv, sliv, static_cast<M>(mod_val), bits_count };
    }
    return std::nullopt;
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
    rb_data_offset_.assign(num_rbs_ + 1, 0);
    if (num_symbols_ > num_ctrl_symbols_)
    {
        const size_t sym = num_ctrl_symbols_;
        for (size_t rb = 0; rb < num_rbs_; ++rb)
        {
            const auto m = get_rb_map(sym, rb);
            rb_data_offset_[rb + 1] = rb_data_offset_[rb] + (m.size() - std::ranges::count(m, DLChannel::PILOT));
        }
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
      map_(num_symbols * num_subcarriers_, DLChannel::EMPTY_DATA),
      plan(n_fft, FFTWPlan::Inverse)
{
    zadoff_chu = ofdm_zadoff_chu_symbol();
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

std::vector<std::complex<float>> Grid::ofdm_zadoff_chu_symbol()
{
    const size_t length = zc_len();
    const size_t half = length / 2;
    const size_t zc_seq_len = length;
    size_t root = 25;
    while (std::gcd(zc_seq_len, root) != 1)
        ++root;

    const auto zc = generate_zc(length, root);
    plan.clear();

    for (size_t i = 0; i < half; ++i)
    {
        plan.in[1 + i][0] = zc[half + i].real();
        plan.in[1 + i][1] = zc[half + i].imag();
    }

    for (size_t i = 0; i < half; ++i)
    {
        plan.in[n_fft() - half + i][0] = zc[i].real();
        plan.in[n_fft() - half + i][1] = zc[i].imag();
    }

    fftwf_execute(plan.plan);
    auto output = scaled_ifft_output(plan, length - 1);
    for (auto &sample : output)
        sample = { static_cast<float>(clip(sample.real())), static_cast<float>(clip(sample.imag())) };
    return output;
}

std::vector<std::complex<float>> ofdm_zadoff_chu_symbol(const Grid &grid)
{
    FFTWPlan ifft(grid.n_fft(), FFTWPlan::Inverse);
    return ofdm_zadoff_chu_symbol(grid, ifft);
}
