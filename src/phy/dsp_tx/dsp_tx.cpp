#include "common.hpp"
#include "logger.hpp"
#include "phy/dsp_common.hpp"
#include "phy/dsp_tx/dsp_tx.hpp"
#include "phy/resource_grid.hpp"
#include "phy/scheduler.hpp"
#include "phy/types.hpp"

#include <chrono>
#include <cstddef>
#include <spdlog/fmt/bundled/color.h>
#include <spdlog/spdlog.h>
#include <thread>
#include <vector>

int run_dsp_tx(SharedData &data)
{
    logs::dsp.info("[{}] Starting", fmt::format(fmt::fg(fmt::color::cyan), "TX"));
    std::vector<uint8_t> bits;
    std::vector<int16_t> buffer(data.dsp.sample_rate / 1e3, 0);

    auto &grid = data.grid;
    auto mod = data.dsp.ofdm_cfg.mod;
    std::vector<Allocation> allocation_map;

    while (!has_flag(data.sdr.get_flags(), Flags::IS_ACTIVE))
        std::this_thread::sleep_for(std::chrono::milliseconds(100));

    while (!data.stop.load())
    {
        data.l2_l1.read(allocation_map);
        grid.apply_allocations(allocation_map);
        data.grid_map.write(grid.get_map());

        grid.frame(buffer);
        data.l2_l1.notify();

        logs::dsp.trace("[{}] modulate {} samples", fmt::format(fmt::fg(fmt::color::cyan), "OFDM"), buffer.size());
        data.sdr_dsp_tx.write(buffer, true);
    }

    return 0;
}
