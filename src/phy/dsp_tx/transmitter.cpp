#include "phy/dsp_tx/modulator.hpp"
#include "phy/dsp_tx/transmitter.hpp"
#include "phy/resource_grid.hpp"

#include <algorithm>
#include <cstddef>
#include <stdexcept>

void OFDMTransmitter::append_ofdm_symbol(
    std::span<const std::complex<float>> symbols,
    Modulation mod,
    std::vector<int16_t> &buffer
)
{
    if (symbols.size() > grid_.data.size())
        throw std::invalid_argument(
            "OFDM symbol has too many data carriers"
        );

    ResourceGrid resource_grid(1, grid_.num_rbs, grid_.n);

    resource_grid.fill_symbol(
        0,
        symbols,
        grid_.pilots,
        get_pilot(mod)
    );

    std::vector<Complex> bins;
    resource_grid.to_bins(0, bins);

    ifft_.clear();

    for (size_t k = 0; k < grid_.n; ++k)
    {
        ifft_.in[k][0] = bins[k].real();
        ifft_.in[k][1] = bins[k].imag();
    }

    fftwf_execute(ifft_.plan);

    append_symbol(
        scaled_ifft_output(ifft_, grid_.active_count()),
        grid_.cp,
        buffer
    );
}

OFDMTransmitter::OFDMTransmitter(const DSP::OFDMConfig &config)
    : grid_(config),
      ifft_(grid_.n, false),
      zadoff_chu_(ofdm_zadoff_chu_symbol(grid_, ifft_)),
      header_coded_bits_(encoded_header_length()),
      header_symbols_(ceil_div(header_coded_bits_, grid_.data.size() * get_bits_per_symbol(Modulation::QPSK)))
{
}

bool OFDMTransmitter::matches(const DSP::OFDMConfig &config) const
{
    return grid_.n == config.n_subcarriers && grid_.cp == config.n_cp && grid_.spacing == config.pilot_spacing;
}

void OFDMTransmitter::ofdm(const std::vector<uint8_t> &input, Modulation mod, std::vector<int16_t> &buffer)
{
    buffer.clear();
    const size_t bps = get_bits_per_symbol(mod);
    if (bps == 0 || input.empty() || input.size() > max_payload_bits || std::any_of(input.begin(), input.end(), [](uint8_t bit)
                                                                                    { return bit > 1; }))
        logs::dsp.warn("Invalid payload or payload exceeds 65535 bits");
    const size_t count = ceil_div(input.size(), grid_.data.size() * bps);
    if (count > max_data_symbols)
        logs::dsp.warn("Payload exceeds the 15-symbol PHY header limit");

    DSPFrameHeader header;
    header.modulation = mod;
    header.ofdm_symbols_count = static_cast<uint8_t>(count);
    header.bits_count = static_cast<uint16_t>(input.size());
    auto header_bits = encode(packFrameHeader(header));
    if (header_bits.size() != header_coded_bits_)
        logs::dsp.warn("Header encoder length changed");
    const size_t hdr_bps = get_bits_per_symbol(Modulation::QPSK);
    header_bits.resize(header_symbols_ * grid_.data.size() * hdr_bps, 0);
    scramble(header_bits);
    std::vector<std::complex<float>> header_symbols;
    modulate(Modulation::QPSK, header_bits, header_symbols);

    auto bits = input;
    scramble(bits);
    bits.resize(count * grid_.data.size() * bps, 0);
    std::vector<std::complex<float>> symbols;
    modulate(mod, bits, symbols);
    buffer.reserve((1 + header_symbols_ + count) * grid_.symbol_length() * 2);
    append_symbol(zadoff_chu_, grid_.cp, buffer);
    for (size_t s = 0; s < header_symbols_; ++s)
        append_ofdm_symbol(std::span<const std::complex<float>>(header_symbols).subspan(s * grid_.data.size(), grid_.data.size()), Modulation::QPSK, buffer);
    for (size_t s = 0; s < count; ++s)
    {
        const size_t start = s * grid_.data.size();
        append_ofdm_symbol(std::span<const std::complex<float>>(symbols).subspan(start, std::min(grid_.data.size(), symbols.size() - start)), mod, buffer);
    }
}

size_t OFDMTransmitter::get_num_rb() const
{
    return grid_.num_rbs;
}

size_t OFDMTransmitter::get_num_fft() const
{
    return grid_.n;
}

size_t OFDMTransmitter::get_data_subcarriers() const
{
    return grid_.data.size();
}
