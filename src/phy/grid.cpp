#include "logger.hpp"
#include "phy/dsp_common.hpp"
#include "phy/dsp_rx/demodulator.hpp"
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
    if (allocations.empty())
    {
        logs::dsp.trace("No allocations for current slot");
        is_current_frame_has_allocations = false;
        return;
    }
    else
    {
        logs::dsp.trace("Get {} allocations", allocations.size());
    }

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
        is_current_frame_has_allocations = true;
    }
};

inline void write_symbol(const std::vector<std::complex<float>> &symbol, size_t cp, int16_t *dst)
{
    const size_t n = symbol.size();
    size_t idx = 0;

    for (size_t i = n - cp; i < n; ++i)
    {
        dst[idx++] = clip(symbol[i].real());
        dst[idx++] = clip(symbol[i].imag());
    }
    for (size_t i = 0; i < n; ++i)
    {
        dst[idx++] = clip(symbol[i].real());
        dst[idx++] = clip(symbol[i].imag());
    }
}

void Grid::frame(std::vector<int16_t> &buffer)
{
    const size_t sym_stride = symbol_length() * 2;
    buffer.assign(buffer_size * 2, 0);

    if (!is_current_frame_has_allocations)
        return;

    write_symbol(zadoff_chu, cp_len_, buffer.data());

    for (size_t sym = 1; sym < num_symbols_; ++sym)
    {
        if (!symbol_has_data(sym))
            continue;

        render_symbol_to_ifft(sym, plan);
        write_symbol(scaled_ifft_output(plan, active_count(), tx_scale_, tx_boost_), cp_len_, buffer.data() + sym * sym_stride);
    }
    reset();
}

void Grid::empty_frame(std::vector<int16_t> &buffer) const
{
    const size_t total_int16 = 14 * (n_fft_ + cp_len()) * 2;
    buffer.assign(total_int16, 0);
}

std::optional<DCI> Grid::apply_allocation(Allocation &alloc)
{
    std::vector<std::complex<float>> symbols;
    auto status = can_allocate(alloc);
    if (status != AllocStatus::OK)
    {
        logs::dsp.warn("Cannot allocate: alloc.rb_count={} alloc.sym_count={} {} status={}", alloc.rb_count, alloc.sym_count, mod_to_string(alloc.mod), status_to_string(status));
        return std::nullopt;
    }

    const size_t bits = alloc.data_bits.size();

    size_t free_re = 0;
    for (size_t sym = alloc.sym_start; sym < alloc.sym_start + alloc.sym_count; ++sym)
    {
        for (size_t sc = alloc.rb_start * SC_PER_RB; sc < (alloc.rb_start + alloc.rb_count) * SC_PER_RB; ++sc)
        {
            if (type_at(sym, sc) == DLChannel::EMPTY_DATA)
            {
                ++free_re;
            }
        }
    }
    const size_t bits_used = free_re * get_bits_per_symbol(alloc.mod);
    alloc.data_bits.resize(bits_used, 0);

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

std::vector<DCI> Grid::decode_dci(std::span<const std::complex<float>> dci_symbols, uint16_t rnti) const
{
    static std::vector<uint8_t> bits(DCIFields::total_bits);
    static std::vector<float> llr(DCIFields::total_bits);
    static std::vector<DCI> dcis;
    constexpr float MIN_DCI_ENERGY = 0.05f;

    dcis.reserve(dci_symbols.size() / DCIFields::num_symbols);
    dcis.clear();
    for (size_t n = 0; n + DCIFields::num_symbols <= dci_symbols.size(); n += DCIFields::num_symbols)
    {
        double energy = 0.0;

        for (const auto &s : dci_symbols.subspan(n, DCIFields::num_symbols))
            energy += std::norm(s);

        energy /= DCIFields::num_symbols;

        if (energy < MIN_DCI_ENERGY)
            continue;

        demodulate(DCIFields::mod, dci_symbols.subspan(n, DCIFields::num_symbols), bits, llr);
        if (bits.size() < DCIFields::total_bits)
            continue;

        descramble(bits);
        // const std::vector<uint8_t> payload(bits.begin(), bits.begin() + DCIFields::dci_payload_bits);
        const std::span<const uint8_t> payload(bits.data(), DCIFields::dci_payload_bits);
        auto crc = calculateCRC16(payload);
        auto crc_broadcast = crc;
        xor_mask(crc, rnti);
        xor_mask(crc_broadcast, DCIFields::broadcast_rnti);
        const uint32_t expected = (static_cast<uint32_t>(crc[0]) << 8) | crc[1];
        const uint32_t broadcast = (static_cast<uint32_t>(crc_broadcast[0]) << 8) | crc_broadcast[1];

        BitUnpacker u(bits);
        const uint16_t riv = u.read_bits(DCIFields::riv_b);
        const uint8_t sliv = u.read_bits(DCIFields::sliv_b);
        const uint32_t mod_val = u.read_bits(DCIFields::mod_b);
        const uint32_t bits_count = u.read_bits(DCIFields::bits_b);
        const uint32_t rx_crc = u.read_bits(DCIFields::crc_bits);

        uint16_t decoded_rnti;

        if (rx_crc == expected)
            decoded_rnti = rnti;
        else if (rx_crc == broadcast)
            decoded_rnti = DCIFields::broadcast_rnti;
        else
            continue;

        logs::dsp.trace(
            "DCI cand: n={}, rx_crc=0x{:04X}, exp=0x{:04X}, bc=0x{:04X}, "
            "riv=0x{:04X}, sliv=0x{:02X}, mod={}, bits={}, bits.size()={}, energy={:.4f}",
            n, rx_crc, expected, broadcast, riv, sliv, mod_val, bits_count, bits.size(), energy
        );

        const size_t N = num_rbs();
        if (riv >= N * (N + 1) / 2)
            continue;

        const auto m = static_cast<M>(mod_val);
        if (m != M::QPSK && m != M::QAM16 && m != M::QAM64 && m != M::QAM256)
            continue;

        const auto [sym_start, sym_count] = decode_sliv(sliv);
        if (sym_count == 0 || sym_start < num_ctrl_symbols() || sym_start + sym_count > num_symbols())
            continue;

        const size_t max_bits = data_subcarriers().size() * num_data_symbols() * get_bits_per_symbol(m);
        if (bits_count == 0 || bits_count > max_bits)
            continue;

        dcis.push_back(DCI{ decoded_rnti, riv, sliv, m, bits_count });
    }
    return dcis;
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
                samples[sc] = generate_pilot(sym, sc_to_fft(sc));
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

Grid::Grid(const DSP &config, size_t num_symbols, size_t num_ctrl_symbols)
    : Grid(config.ofdm_cfg.n_subcarriers, config.ofdm_cfg.n_cp, config.ofdm_cfg.pilot_spacing, num_symbols, num_ctrl_symbols, (config.sample_rate / 1e3), config.tx_scale, config.tx_boost_db)
{
}

Grid::Grid(size_t n_fft, size_t cp_len, size_t ps, size_t num_symbols, size_t num_ctrl_symbols, size_t buffer, float tx_scale, float tx_boost_db)
    : n_fft_(n_fft),
      cp_len_(cp_len),
      pilot_spacing_(ps),
      num_rbs_(rbs_from_fft(n_fft)),
      num_symbols_(num_symbols),
      num_ctrl_symbols_(num_ctrl_symbols),
      num_subcarriers_(num_rbs_ * SC_PER_RB),
      buffer_size(buffer),
      tx_scale_(tx_scale),
      tx_boost_(std::pow(10.f, tx_boost_db / 20.f)),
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
    auto output = scaled_ifft_output(plan, length - 1, tx_scale_, tx_boost_);
    for (auto &sample : output)
        sample = { static_cast<float>(clip(sample.real())), static_cast<float>(clip(sample.imag())) };
    return output;
}
