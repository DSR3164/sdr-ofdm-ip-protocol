#include "ip/ip_layer.hpp"
#include "ip/utils.hpp"

size_t calculate_mtu(const SharedData &data)
{
    auto &grid = data.grid;
    const size_t overhead_bytes = sizeof(FrameHeader) + 4;
    const size_t mtu = grid.calculate_tun_mtu(data.dsp.ofdm_cfg.mod, data.punct_cfg, overhead_bytes);

    logs::tun.debug("MTU debug: data_subs={}, ps={}, mod={}, mtu={}", grid.data_subcarriers().size(), grid.pilot_spacing(), static_cast<int>(data.dsp.ofdm_cfg.mod), mtu);

    return mtu;
}

std::vector<uint8_t> encode_phy_frame(SharedData &data, std::vector<uint8_t> &frame, size_t current_bps)
{

    auto encoded = conv_encoder(frame);
    auto bits = byte_to_bits(encoded, 8);
    bits = puncture(bits, data.punct_cfg);
    bits = interleaving_(bits, current_bps);

    return bits;
}

void send_phy_frame(SharedData &data, std::vector<uint8_t> &bits)
{
    data.ip_phy.write(bits, true);
}
