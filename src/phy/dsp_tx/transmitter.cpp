#include "phy/dsp_tx/modulator.hpp"
#include "phy/dsp_tx/transmitter.hpp"
#include "phy/resource_grid.hpp"

#include <algorithm>
#include <cstddef>
#include <stdexcept>

inline void pad_to_symbol(std::vector<uint8_t> &bits, size_t bps)
{
    if (bps == 0)
        return;
    const size_t rem = bits.size() % bps;
    if (rem != 0)
        bits.resize(bits.size() + (bps - rem), 0);
}

bool build_frame(Grid &grid, FFTWPlan &ifft, const std::vector<std::complex<float>> &zc, std::vector<uint8_t> &input, Modulation mod, std::vector<int16_t> &buffer)
{
    buffer.clear();

    constexpr size_t pss_symbols = 1;
    const size_t ctrl = grid.num_ctrl_symbols();
    const size_t bps = get_bits_per_symbol(mod);
    const size_t sc_per_sym = grid.data_subcarriers().size();
    if (bps == 0 || sc_per_sym == 0 || input.empty() || input.size() > max_payload_bits
        || std::any_of(input.begin(), input.end(), [](uint8_t bit)
                       { return bit > 1; }))
    {
        logs::dsp.warn("Invalid payload or payload exceeds 65535 bits");
        return false;
    }

    const size_t count = ceil_div(input.size(), sc_per_sym * bps);

    std::vector<uint8_t> header_bits = encode(
        packFrameHeader(DSPFrameHeader{ mod, static_cast<uint8_t>(count), static_cast<uint16_t>(input.size()) })
    );
    constexpr size_t hdr_bps = 2;
    const size_t header_symbols = ceil_div(header_bits.size(), sc_per_sym * hdr_bps);
    if ((grid.num_ctrl_symbols() + count) > grid.num_symbols())
    {
        logs::dsp.warn("Frame does not fit the grid: header_symbols={} ctrl={} count={} num_symbols={}", header_symbols, grid.num_ctrl_symbols(), count, grid.num_symbols());
        return false;
    }

    scramble(header_bits);
    std::vector<std::complex<float>> header_qam;
    pad_to_symbol(header_bits, get_bits_per_symbol(M::QPSK));
    modulate(Modulation::QPSK, header_bits, header_qam);

    scramble(input);
    std::vector<std::complex<float>> data_qam;
    pad_to_symbol(input, get_bits_per_symbol(mod));
    modulate(mod, input, data_qam);

    grid.reset();
    grid.apply_dci(header_qam, pss_symbols);

    Allocation alloc{
        .rnti = 0,
        .rb_start = 0,
        .rb_count = grid.num_rbs(),
        .sym_start = 2,
        .sym_count = count,
        .mod = mod,
        .data_bits = input,
    };

    auto result = grid.apply_allocation(alloc);

    if (not result.has_value())
    {
        logs::dsp.warn("Frame wasnt sent");
        return false;
    }

    const size_t total = ctrl + count;
    buffer.reserve(total * grid.symbol_length() * 2);
    append_symbol(zc, grid.cp_len(), buffer);
    for (size_t sym = pss_symbols; sym < total; ++sym)
    {
        grid.render_symbol_to_ifft(sym, ifft);
        append_symbol(scaled_ifft_output(ifft, grid.active_count()), grid.cp_len(), buffer);
    }

    return true;
}
