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
    std::vector<int16_t> buffer;

    auto &grid = data.grid;
    auto mod = data.dsp.ofdm_cfg.mod;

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
        logs::dsp.debug("Get {} bits | {} bytes from [MAC]", bits.size(), bits.size() / 8);

        const size_t bps = get_bits_per_symbol(mod);
        const size_t needed_re = ceil_div(bits.size(), bps);
        const size_t sym_start = grid.num_ctrl_symbols();
        const size_t first_sym_cap = grid.data_subcarriers(sym_start).size();
        size_t sym_count = 0;
        size_t rb_count = 0;

        if (needed_re <= first_sym_cap)
        {
            sym_count = 1;
            const auto avail = grid.available_rb_re_per_symbol();
            size_t acc_re = 0;
            for (const auto &rb_info : avail[sym_start])
            {
                acc_re += rb_info.re;
                rb_count++;
                if (acc_re >= needed_re)
                    break;
            }
        }
        else
        {
            rb_count = grid.num_rbs();
            const auto avail = grid.available_rb_re_per_symbol();
            size_t acc_re = 0;
            for (size_t s = sym_start; s < grid.num_symbols(); ++s)
            {
                for (size_t rb = 0; rb < rb_count; ++rb) // rb_start == 0, avail[s][rb].rb == rb
                    acc_re += avail[s][rb].re;
                sym_count++;
                if (acc_re >= needed_re)
                    break;
            }

            if (acc_re < needed_re)
            {
                logs::dsp.warn("Payload does not fit in remaining grid symbols");
                return false;
            }
        }

        Allocation alloc{
            .rnti = DCIFields::broadcast_rnti,
            .rb_start = 0,
            .rb_count = 25,
            .sym_start = 2,
            .sym_count = 12,
            .mod = mod,
            .data_bits = bits,
        };

        std::vector<Allocation> allocs(1, alloc);

        grid.apply_allocations(allocs);
        grid.frame(buffer);

        logs::dsp.trace("[{}] modulate {} samples", fmt::format(fmt::fg(fmt::color::cyan), "OFDM"), buffer.size());
        data.sdr_dsp_tx.write(buffer);
        data.grid_map.write(grid.get_map());
        grid.reset();
    }

    return 0;
}
