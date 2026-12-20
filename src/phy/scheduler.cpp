#include "phy/scheduler.hpp"
#include "logger.hpp"

#include <algorithm>
#include <utility>

Scheduler::Scheduler(const Grid &grid, TxQueue &queue, Modulation modulation)
    : queue_(queue),
      modulation_(modulation),
      n_rbs_(grid.num_rbs()),
      resource_grid_(grid.num_symbols(), n_rbs_, grid.n_fft()),
      available_rb_re_per_symbol_(grid.available_rb_re_per_symbol())
{
    for (const auto &symbol : available_rb_re_per_symbol_)
        for (const auto &rb : symbol)
            total_capacity_ += rb.re * get_bits_per_symbol(modulation_);

    allocation_map_.reserve(n_rbs_);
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

bool Scheduler::get_pending_frames()
{
    rntis_.clear();

    if (queue_.pop_batch(pending_frames_) == 0)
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

std::span<Allocation> Scheduler::schedule()
{
    allocation_map_.clear();
    if (available_rb_re_per_symbol_.empty())
        return {};

    for (size_t rb = 0; rb < n_rbs_; ++rb)
        resource_grid_.release_rb(rb);

    size_t last_rb = 0;
    while (resource_grid_.get_remaining_rb_num() != 0)
    {
        if (pending_frames_.empty() && !get_pending_frames())
            break;

        for (auto &frame : pending_frames_)
        {
            M modulation = frame.is_control_msg ? M::QPSK : modulation_;
            if (frame.is_control_msg)
                logs::scheduler.trace("Controla massege received, modulation {}", mod_to_string(modulation));
            size_t needed_rb = estimate_payload(frame.payload.size(), last_rb, modulation);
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
                resource_grid_.allocate_rb(rb, frame.rnti);

            allocation_map_.push_back({
                frame.rnti, rb_start, needed_rb, 2, 12,
                modulation, DLChannel::DATA, std::move(frame.payload)
            });
            last_rb += needed_rb;
        }
        pending_frames_.clear();
    }
    pending_frames_.swap(deferred_frames_);
    logs::scheduler.trace("Scheduling completed: allocated {} RB, generated {} allocations", last_rb, allocation_map_.size());
    return allocation_map_;
}

size_t Scheduler::estimate_payload(size_t needed_bits, size_t last_rb, Modulation mod) const
{
    size_t start_rb = last_rb;
    size_t needed_rb_num = 1;
    size_t rb_capacity_bits = 0;

    while (needed_rb_num <= n_rbs_ - last_rb)
    {
        for (const auto &ofdm_symbol : available_rb_re_per_symbol_)
            rb_capacity_bits += ofdm_symbol[start_rb].re * get_bits_per_symbol(mod);

        if (needed_bits <= rb_capacity_bits)
            return needed_rb_num;

        needed_rb_num++;
        start_rb++;
    }

    if (needed_bits > total_capacity_)
    {
        logs::scheduler.trace("needed_bits[{}] > total_capacity[{}]", needed_bits, total_capacity_);
        return n_rbs_ + 1;
    }

    return 0;
}

size_t Scheduler::user_count() const
{
    return rntis_.size();
}
