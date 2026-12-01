#include "common.hpp"
#include "logger.hpp"
#include "phy/scheduler.hpp"
#include "ip/scheduled_frame.hpp"
#include "ip/tx_queue.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <stdexcept>
#include <vector>

Scheduler::Scheduler(size_t n_rbs, size_t data_subcarriers)
    : n_rbs_(n_rbs),
      data_subcarriers_(data_subcarriers)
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
    if (rnti == 0)
    {
        logs::scheduler.critical("Can't add RNTI {}, becouse RNTI 0 is reserved", rnti);
        return false;
    }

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
    // logs::scheduler.info("TxQueue size: {}", data.tx_queue.size());
    // logs::scheduler.info("Pending frames size: {}", pending_frames_.size());
    // logs::scheduler.info("Deffered frames size: {}", deferred_frames_.size());

    rntis_.clear();

    if (not deferred_frames_.empty())
        return false;

    num_pending_frames_ = data.tx_queue.pop_batch(pending_frames_);
    if (num_pending_frames_ == 0)
    {
        return false;
    }

    for (const auto &frame : pending_frames_)
    {
        logs::scheduler.info(
            "Pending frame: RNTI={}, payload size={}",
            frame.rnti,
            frame.payload.size()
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
    scheduler_allocation_.clear();

    for (size_t rb = 0; rb < n_rbs_; ++rb)
        grid.release_rb(rb);

    bool is_pending_frames = false;
    if (deferred_frames_.empty() && pending_frames_.empty())
        is_pending_frames = get_pending_frames(data);

    size_t last_rb = 0;
    if (is_pending_frames)
    {
        for (size_t i = 0; i < pending_frames_.size(); ++i)
        {
            size_t needed_rb = estimate_payload(pending_frames_[i].payload, available_rb_re_per_symbol, last_rb);
            if (needed_rb == 0 or needed_rb > n_rbs_)
                continue;

            if (last_rb + needed_rb > n_rbs_)
            {
                deferred_frames_.push_back(pending_frames_[i]);
                continue;
            }

            size_t rb_start = last_rb;
            for (size_t rb = rb_start; rb < rb_start + needed_rb; ++rb)
                grid.allocate_rb(rb, pending_frames_[i].rnti);

            scheduler_allocation_.emplace_back(
                pending_frames_[i].rnti,
                rb_start,
                needed_rb,
                pending_frames_[i].payload
            );

            last_rb += needed_rb;
        }
        pending_frames_.clear();
    }
    else
    {
        if (!deferred_frames_.empty())
        {
            std::vector<ScheduledFrame> remaining_frames;
            remaining_frames.reserve(deferred_frames_.size());
            for (size_t i = 0; i < deferred_frames_.size(); ++i)
            {
                size_t needed_rb = estimate_payload(deferred_frames_[i].payload, available_rb_re_per_symbol, last_rb);
                if (needed_rb == 0)
                    continue;

                if (last_rb + needed_rb > n_rbs_)
                {
                    remaining_frames.push_back(deferred_frames_[i]);
                    continue;
                }
                size_t rb_start = last_rb;
                for (size_t rb = rb_start; rb < rb_start + needed_rb; ++rb)
                    grid.allocate_rb(rb, deferred_frames_[i].rnti);

                scheduler_allocation_.emplace_back(
                    deferred_frames_[i].rnti,
                    rb_start,
                    needed_rb,
                    deferred_frames_[i].payload
                );

                last_rb += needed_rb;
            }
            deferred_frames_ = remaining_frames;
        }
    }

    return last_rb;
}

std::vector<Allocation> Scheduler::scheduler_output(ResourceGrid &grid, SharedData &data, const std::vector<std::vector<RB>> &available_rb_re_per_symbol)
{
    allocation_map_.clear();
    size_t rb_allocated = sequential_scheduling(grid, data, available_rb_re_per_symbol);
    for (const auto &scheduler_allocation : scheduler_allocation_)
    {
        Allocation allocation{
            scheduler_allocation.rnti,
            scheduler_allocation.rb_start,
            scheduler_allocation.rb_num,
            0,
            12,
            Modulation::QAM64,
            DLChannel::DATA,
            scheduler_allocation.payload
        };
        allocation_map_.push_back(allocation);
    }
    return allocation_map_;
}

size_t Scheduler::estimate_payload(const std::vector<uint8_t> &payload, const std::vector<std::vector<RB>> &available_rb_re_per_symbol, const size_t last_rb)
{
    if (available_rb_re_per_symbol.empty())
        logs::scheduler.warn("No available RB");

    if (last_rb >= n_rbs_)
        return last_rb;

    size_t needed_bits = payload.size();
    size_t start_rb = last_rb;
    size_t needed_rb_num = 0;
    size_t rb_capacity_bits = 0;

    while (true)
    {
        if (start_rb >= n_rbs_)
        {
            logs::scheduler.warn("Frame payload need {} RB, when {} left", needed_rb_num, n_rbs_ - last_rb);
            return 0;
        }

        for (const auto &ofdm_symbol : available_rb_re_per_symbol)
            rb_capacity_bits += ofdm_symbol[start_rb].re * 4; // QAM64(6 bits per RE)

        needed_rb_num++;

        if (needed_bits <= rb_capacity_bits)
            return needed_rb_num;

        start_rb++;
    }
}

size_t Scheduler::user_count() const
{
    return rntis_.size();
}