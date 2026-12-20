#include "logger.hpp"
#include "phy/scheduler.hpp"

#include <algorithm>
#include <utility>

Scheduler::Scheduler(const Grid &grid, TxQueue &queue, Modulation modulation, bool measure_latency)
    : queue_(queue),
      modulation_(modulation),
      n_rbs_(grid.num_rbs()),
      resource_grid_(grid.num_symbols(), n_rbs_, grid.n_fft()),
      available_rb_re_per_symbol_(grid.available_rb_re_per_symbol()),
      measure_latency_(measure_latency)
{
    for (const auto &symbol : available_rb_re_per_symbol_)
        for (const auto &rb : symbol)
            available_re_ += rb.re;
    total_capacity_ = available_re_ * get_bits_per_symbol(modulation_);

    allocation_map_.reserve(n_rbs_);
    pending_frames_.reserve(max_deferred);
    deferred_frames_.reserve(max_deferred);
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

bool Scheduler::get_pending_frames(size_t limit)
{
    rntis_.clear();

    const size_t count = queue_.pop_batch(pending_frames_, limit);
    last_stats_.dequeued += count;
    if (count == 0)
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
    last_stats_ = {};
    last_stats_.pending_begin = pending_frames_.size();
    allocation_map_.clear();
    if (available_rb_re_per_symbol_.empty())
    {
        last_stats_.pending_end = last_stats_.pending_begin;
        return {};
    }

    for (size_t rb = 0; rb < n_rbs_; ++rb)
        resource_grid_.release_rb(rb);

    size_t last_rb = 0;
    // Allow one successful allocation per RB plus a bounded search for a fit.
    size_t candidates_left = n_rbs_ + max_deferred;
    while (last_rb < n_rbs_ && candidates_left && deferred_frames_.size() < max_deferred)
    {
        // Retry older PDUs first. Reserve space for every fetched PDU in case
        // the entire batch fails to fit, even if the first one fills the grid.
        const size_t limit = std::min(candidates_left, max_deferred - deferred_frames_.size());
        if (pending_frames_.empty() && !get_pending_frames(limit))
            break;
        candidates_left -= pending_frames_.size();

        for (auto &frame : pending_frames_)
        {
            M modulation = frame.is_control_msg ? M::QPSK : modulation_;
            if (frame.is_control_msg)
                logs::scheduler.trace("Controla massege received, modulation {}", mod_to_string(modulation));
            const size_t payload_bits = frame.payload.size();
            const auto [needed_rb, re_count] = estimate_payload(payload_bits, last_rb, modulation);
            if (needed_rb > n_rbs_)
            {
                ++last_stats_.dropped;
                logs::scheduler.debug("Can't fit current RNTI[{}] payload into frame. RNTI[{}] payload[{} bits] need {} RB, when {} is maximum, discard RNTI[{}] payload", frame.rnti, frame.rnti, frame.payload.size(), needed_rb, n_rbs_, frame.rnti);
                continue;
            }

            if (needed_rb == 0)
            {
                logs::scheduler.trace("Deffered current RNTI[{}] frame. RNTI payload[{}] need {} RB, when {} is maximum", frame.rnti, frame.rnti, needed_rb, n_rbs_, frame.rnti);
                deferred_frames_.emplace_back(std::move(frame));
                ++last_stats_.defer_events;
                continue;
            }

            size_t rb_start = last_rb;
            for (size_t rb = rb_start; rb < rb_start + needed_rb; ++rb)
                resource_grid_.allocate_rb(rb, frame.rnti);

            allocation_map_.push_back({ frame.rnti, rb_start, needed_rb, 2, 12, modulation, DLChannel::DATA, std::move(frame.payload) });
            if (measure_latency_)
            {
                using namespace std::chrono;
                const uint64_t ns = duration_cast<nanoseconds>(steady_clock::now() - frame.enqueued).count();
                last_stats_.latency_sum_ns += ns;
                last_stats_.latency_max_ns = std::max(last_stats_.latency_max_ns, ns);
                ++last_stats_.latency_samples;
            }
            last_rb += needed_rb;
            last_stats_.payload_bits += payload_bits;
            last_stats_.allocated_re += re_count;
            last_stats_.allocated_bits += re_count * get_bits_per_symbol(modulation);
            if (frame.is_control_msg)
                ++last_stats_.scheduled_control;
            else
                ++last_stats_.scheduled_data;
        }
        pending_frames_.clear();
    }
    pending_frames_.swap(deferred_frames_);
    last_stats_.allocated_rb = last_rb;
    last_stats_.pending_end = pending_frames_.size();
    logs::scheduler.trace("Scheduling completed: allocated {} RB, generated {} allocations", last_rb, allocation_map_.size());
    return allocation_map_;
}

Scheduler::PayloadEstimate Scheduler::estimate_payload(size_t needed_bits, size_t last_rb, Modulation mod) const
{
    size_t start_rb = last_rb;
    size_t needed_rb_num = 1;
    size_t re_count = 0;
    const auto bits_per_re = get_bits_per_symbol(mod);

    while (needed_rb_num <= n_rbs_ - last_rb)
    {
        for (const auto &ofdm_symbol : available_rb_re_per_symbol_)
            re_count += ofdm_symbol[start_rb].re;

        if (needed_bits <= re_count * bits_per_re)
            return { needed_rb_num, re_count };

        needed_rb_num++;
        start_rb++;
    }

    if (needed_bits > total_capacity_)
    {
        logs::scheduler.trace("needed_bits[{}] > total_capacity[{}]", needed_bits, total_capacity_);
        return { n_rbs_ + 1, 0 };
    }

    return { 0, 0 };
}

size_t Scheduler::user_count() const
{
    return rntis_.size();
}
