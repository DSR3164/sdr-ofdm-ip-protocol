#include "common.hpp"
#include "logger.hpp"
#include "phy/dsp_tx/dsp_tx.hpp"
#include "phy/dsp_tx/transmitter.hpp"
#include "phy/resource_grid.hpp"
#include "phy/scheduler.hpp"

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
    std::vector<int16_t> buffer;

    Grid grid(data.dsp.ofdm_cfg);
    FFTWPlan plan(grid.n_fft(), FFTWPlan::Inverse);
    const auto zc = ofdm_zadoff_chu_symbol(grid, plan);

    // Scheduler input data
    std::vector<Allocation> allocation_map;
    size_t num_rb = grid.num_rbs();
    size_t num_fft = grid.n_fft();
    size_t num_data = grid.data_subcarriers().size();
    auto available_rb_re_per_symbol = grid.available_rb_re_per_symbol();
    Scheduler scheduler(num_rb, num_data);
    ResourceGrid resource_grid(num_ofdm_symbols, num_rb, num_fft);

    while (!has_flag(data.sdr.get_flags(), Flags::IS_ACTIVE))
        std::this_thread::sleep_for(std::chrono::milliseconds(100));

    while (!data.stop.load())
    {
        // Выход с планировщика
        allocation_map = scheduler.scheduler_output(resource_grid, data, available_rb_re_per_symbol);
        data.l2_l1.read(allocation_map, false);

        data.ip_phy.read(bits, true);
        logs::dsp.trace("Get {} bits | {} bytes from [MAC]", bits.size(), bits.size() / 8);

        build_frame(grid, plan, zc, bits, data.dsp.ofdm_cfg.mod, buffer);

        logs::dsp.trace("[{}] modulate {} samples", fmt::format(fmt::fg(fmt::color::cyan), "OFDM"), buffer.size());
        data.sdr_dsp_tx.write(buffer);
        data.grid.write(grid.get_map());
        grid.reset();
    }

    return 0;
}
