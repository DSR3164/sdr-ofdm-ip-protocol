#include "common.hpp"
#include "logger.hpp"
#include "phy/dsp_common.hpp"
#include "phy/dsp_tx/dsp_tx.hpp"
#include "phy/scheduler.hpp"
#include "phy/types.hpp"

#include <chrono>
#include <spdlog/fmt/bundled/color.h>
#include <spdlog/spdlog.h>
#include <thread>
#include <vector>

int run_dsp_tx(SharedData &data)
{
    logs::dsp.info("[{}] Starting", fmt::format(fmt::fg(fmt::color::cyan), "TX"));
    std::vector<int16_t> buffer(data.dsp.sample_rate / 1e3, 0);

    auto &grid = data.grid;
    Scheduler scheduler(grid, data.tx_queue, data.dsp.ofdm_cfg.mod);

    while (!has_flag(data.sdr.get_flags(), Flags::IS_ACTIVE))
        std::this_thread::sleep_for(std::chrono::milliseconds(100));

    while (!data.stop.load())
    {
        grid.apply_allocations(scheduler.schedule());

        if (data.is_gui_run.load(std::memory_order_relaxed) && !data.grid_map.is_ready())
            data.grid_map.write(grid.get_map());
        grid.frame(buffer);

        logs::dsp.trace("[{}] modulate {} samples", fmt::format(fmt::fg(fmt::color::cyan), "OFDM"), buffer.size());
        data.sdr_dsp_tx.write(std::move(buffer), true);
    }

    return 0;
}
