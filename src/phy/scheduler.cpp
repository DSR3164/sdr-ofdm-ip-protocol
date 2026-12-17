#include "common.hpp"
#include "logger.hpp"
#include "phy/dsp_common.hpp"
#include "phy/grid.hpp"
#include "phy/scheduler.hpp"
#include "phy/types.hpp"
#include "ip/scheduled_frame.hpp"
#include "ip/tx_queue.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <stdexcept>
#include <thread>
#include <utility>
#include <vector>

Scheduler::Scheduler(size_t n_rbs, size_t data_subcarriers)
    : n_rbs_(n_rbs),
      data_subcarriers_(data_subcarriers),
      num_pending_frames_(0),
      total_capacity(0)
{
    if (n_rbs == 0)
    {
        throw std::invalid_argument(
            "Scheduler must have at least one RB"
        );
    }

    deferred_frames_.reserve(16);
}

bool Scheduler::add_user(uint16_t rnti)
{
    // BS RNTI = 0, можно прописать логику
    // if (rnti == 0)
    // {
    // }

    if (std::find(rntis_.begin(), rntis_.end(), rnti) != rntis_.end())
    {
        return false;
    }

    rntis_.push_back(rnti);

    return true;
}

bool Scheduler::remove_user(uint16_t rnti)
{
    auto it = std::find(rntis_.begin(), rntis_.end(), rnti);

    if (it == rntis_.end())
    {
        return false;
    }

    size_t index = std::distance(rntis_.begin(), it);

    rntis_.erase(it);

    if (rntis_.empty())
    {
        next_user_ = 0;
    }
    else
    {
        if (index < next_user_)
        {
            --next_user_;
        }

        next_user_ %= rntis_.size();
    }

    return true;
}

void Scheduler::clear_users()
{
    rntis_.clear();
    next_user_ = 0;
}

bool Scheduler::get_pending_frames(SharedData &data)
{
    rntis_.clear();

    num_pending_frames_ = data.tx_queue.pop_batch(pending_frames_);
    if (num_pending_frames_ == 0)
        return false;

    for (const auto &frame : pending_frames_)
    {
        logs::scheduler.trace(
            "Pending frame: RNTI={}, payload size={}, type={}",
            frame.rnti,
            frame.payload.size(),
            (frame.is_control_msg ? "CTRL" : "DATA")
        );

        if (not add_user(frame.rnti))
            continue;
    }

    // TODO:
    // В будущем тут стоит добавить вызов `get_scheduler_users()` для получения RNTI <-> IP

    return true;
}

size_t Scheduler::sequential_scheduling(ResourceGrid &grid, SharedData &data, const std::vector<std::vector<RB>> &available_rb_re_per_symbol)
{
    if (available_rb_re_per_symbol.empty())
    {
        logs::scheduler.trace("No available RB");
        return 0;
    }

    scheduler_allocation_.clear();

    for (size_t rb = 0; rb < n_rbs_; ++rb)
        grid.release_rb(rb);

    calc_total_grid_capacity(available_rb_re_per_symbol, data.dsp.ofdm_cfg.mod);

    size_t last_rb = 0;
    while (grid.get_remaining_rb_num() != 0)
    {
        bool is_pending_frames = !pending_frames_.empty();
        if (!is_pending_frames)
            is_pending_frames = get_pending_frames(data);

        if (!is_pending_frames)
        {
            logs::scheduler.trace("MAC queue is empty, skipping scheduling");
            pending_frames_ = std::move(deferred_frames_);
            deferred_frames_.clear();
            return last_rb;
        }

        for (auto &frame : pending_frames_)
        {
            M modulation = frame.is_control_msg ? M::QPSK : data.dsp.ofdm_cfg.mod;
            if (frame.is_control_msg)
                logs::scheduler.trace("Controla massege received, modulation {}", mod_to_string(modulation));
            size_t needed_rb = estimate_payload(frame.payload, available_rb_re_per_symbol, last_rb, modulation);
            if (needed_rb > n_rbs_)
            {
                logs::scheduler.debug("Can't fit current RNTI[{}] payload into frame. RNTI[{}] payload[{} bits] need {} RB, when {} is maximum, discard RNTI[{}] payload", frame.rnti, frame.rnti, frame.payload.size(), needed_rb, n_rbs_, frame.rnti);
                continue;
            }

            if (needed_rb == 0)
            {
                logs::scheduler.trace("Deffered current RNTI[{}] frame. RNTI payload[{}] need {} RB, when {} is maximum", frame.rnti, frame.rnti, needed_rb, n_rbs_, frame.rnti);
                deferred_frames_.emplace_back(std::move(frame));
                continue;
            }

            size_t rb_start = last_rb;
            for (size_t rb = rb_start; rb < rb_start + needed_rb; ++rb)
                grid.allocate_rb(rb, frame.rnti);

            scheduler_allocation_.emplace_back(
                frame.rnti,
                rb_start,
                needed_rb,
                std::move(frame.payload),
                modulation
            );
            last_rb += needed_rb;
        }
        pending_frames_.clear();
    }
    pending_frames_ = std::move(deferred_frames_);
    deferred_frames_.clear();
    return last_rb;
}

std::vector<Allocation> Scheduler::scheduler_output(ResourceGrid &grid, SharedData &data, const std::vector<std::vector<RB>> &available_rb_re_per_symbol)
{
    allocation_map_.clear();
    size_t rb_allocated = sequential_scheduling(grid, data, available_rb_re_per_symbol);

    if (rb_allocated == 0)
    {
        logs::scheduler.trace("0 RB allocated, scheduler return empty vector");
        return {};
    }

    for (const auto &scheduler_allocation : scheduler_allocation_)
    {
        Allocation allocation{
            scheduler_allocation.rnti,
            scheduler_allocation.rb_start,
            scheduler_allocation.rb_num,
            2,
            12,
            scheduler_allocation.modulation,
            DLChannel::DATA,
            scheduler_allocation.payload
        };
        allocation_map_.push_back(allocation);
    }
    logs::scheduler.trace(
        "Scheduling completed: allocated {} RB, generated {} allocations",
        rb_allocated,
        allocation_map_.size()
    );
    return allocation_map_;
}

size_t Scheduler::estimate_payload(const std::vector<uint8_t> &payload, const std::vector<std::vector<RB>> &available_rb_re_per_symbol, const size_t last_rb, Modulation mod)
{
    size_t needed_bits = payload.size();
    size_t start_rb = last_rb;
    size_t needed_rb_num = 1;
    size_t rb_capacity_bits = 0;

    while (needed_rb_num <= n_rbs_ - last_rb)
    {
        for (const auto &ofdm_symbol : available_rb_re_per_symbol)
            rb_capacity_bits += ofdm_symbol[start_rb].re * get_bits_per_symbol(mod);

        if (needed_bits <= rb_capacity_bits)
            return needed_rb_num;

        needed_rb_num++;
        start_rb++;
    }

    if (needed_bits > total_capacity)
    {
        logs::scheduler.trace("needed_bits[{}] > total_capacity[{}]", needed_bits, total_capacity);
        return n_rbs_ + 1;
    }

    return 0;
}

void Scheduler::calc_total_grid_capacity(const std::vector<std::vector<RB>> &available_rb_re_per_symbol, Modulation mod)
{
    total_capacity = 0;
    int cnt_re = 0;
    int cnt_rb = 0;
    for (const auto &symbol : available_rb_re_per_symbol)
        for (const auto &rb : symbol)
        {
            cnt_rb++;
            cnt_re += rb.re;
            total_capacity += rb.re * get_bits_per_symbol(mod);
        }
    logs::scheduler.trace("total_capacity: {}, re: {}, rb: {}", total_capacity, cnt_re, cnt_rb);
}

size_t Scheduler::user_count() const
{
    return rntis_.size();
}

int run_scheduler(SharedData &data)
{
    // Scheduler input data
    std::vector<Allocation> allocation_map;
    size_t num_rb = data.grid.num_rbs();
    size_t num_fft = data.grid.n_fft();
    size_t num_data = data.grid.data_subcarriers().size();
    Scheduler scheduler(num_rb, num_data);
    ResourceGrid resource_grid(num_ofdm_symbols, num_rb, num_fft);

    logs::scheduler.info("Scheduler module starter successfully. Params: RB {}, FFT_SIZE {}, DATA_SUBS {}", num_rb, num_fft, num_data);

    const auto available_rb_re_per_symbol = data.grid.available_rb_re_per_symbol();
    while (!data.stop.load())
    {
        allocation_map = scheduler.scheduler_output(resource_grid, data, available_rb_re_per_symbol);
        data.l2_l1.write(std::move(allocation_map), true);
    }
    return 0;
}