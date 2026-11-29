#include "phy/dsp_common.hpp"
#include "phy/grid.hpp"
#include "ip/ip_layer.hpp"
#include "ip/utils.hpp"

size_t calculate_mtu(const SharedData &data)
{
    Grid grid(data.dsp.ofdm_cfg);
    const size_t overhead_bytes = sizeof(FrameHeader) + 4;
    const size_t mtu = grid.calculate_tun_mtu(data.dsp.ofdm_cfg.mod, data.punct_cfg, overhead_bytes);

    logs::tun.debug("MTU debug: data_subs={}, ps={}, mod={}, mtu={}", grid.data_subcarriers().size(), grid.pilot_spacing(), static_cast<int>(data.dsp.ofdm_cfg.mod), mtu);

    return mtu;
}

void send_phy_frame(SharedData &data, std::vector<uint8_t> &frame, size_t max_frame_bytes, size_t c)
{
    auto encoded = conv_encoder(frame);
    auto bits = byte_to_bits(encoded, 8);
    bits = puncture(bits, data.punct_cfg);
    bits = interleaving_(bits, c);

    data.ip_phy.write(bits, true);
}
