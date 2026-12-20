#pragma once

#include "ip/tx_queue.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>

struct SchedulerCapacity {
    size_t total_rb = 0;
    size_t available_re = 0;
};

// One scheduling decision, not a confirmation from Grid or UHD.
struct SchedulerFrameStats {
    size_t allocated_rb = 0;
    size_t allocated_re = 0;

    // Encoded PDU bits before padding and capacity at each allocation's modulation.
    size_t payload_bits = 0;
    size_t allocated_bits = 0;

    // Counts ScheduledFrame objects, not IP packets. Retries are not dequeued again.
    size_t dequeued = 0;
    size_t scheduled_data = 0;
    size_t scheduled_control = 0;
    size_t defer_events = 0;
    size_t dropped = 0;

    // Internal backlog only, excluding TxQueue.
    size_t pending_begin = 0;
    size_t pending_end = 0;

    uint64_t latency_sum_ns = 0;
    uint64_t latency_max_ns = 0;
    size_t latency_samples = 0;

    [[nodiscard]] size_t scheduled() const noexcept
    {
        return scheduled_data + scheduled_control;
    }
};

struct SchedulerStatsWindow {
    uint64_t start_ns = 0, end_ns = 0;
    TxQueue::Stats queue{};
    uint64_t frames = 0, empty = 0, full = 0, backlog = 0, underfilled = 0;
    uint64_t rb_total = 0, rb_allocated = 0, re_total = 0, re_allocated = 0;
    uint64_t backlog_rb_total = 0, backlog_rb_allocated = 0;
    uint64_t payload_bits = 0, allocated_bits = 0;
    uint64_t dequeued = 0, scheduled_data = 0, scheduled_control = 0, defer_events = 0, dropped = 0;
    uint64_t pending_begin = 0, pending_end = 0, pending_max = 0, pending_sum = 0;
    uint64_t schedule_sum_ns = 0, schedule_max_ns = 0;
    uint64_t latency_sum_ns = 0, latency_max_ns = 0, latency_samples = 0;
};

// Single producer (dsp_tx) and single consumer (main). Each release hands
// ownership of the slot to the other thread until its copy is complete.
class SchedulerStatsMailbox {
  public:
    bool try_publish(const SchedulerStatsWindow &window) noexcept
    {
        if (ready_.load(std::memory_order_acquire))
            return false;
        slot_ = window;
        ready_.store(true, std::memory_order_release);
        return true;
    }

    bool try_read(SchedulerStatsWindow &out) noexcept
    {
        if (!ready_.load(std::memory_order_acquire))
            return false;
        out = slot_;
        ready_.store(false, std::memory_order_release);
        return true;
    }
  private:
    SchedulerStatsWindow slot_;
    std::atomic<bool> ready_{ false };
};

class SchedulerStatsAccumulator {
  public:
    using Clock = std::chrono::steady_clock;

    explicit SchedulerStatsAccumulator(SchedulerCapacity capacity)
        : capacity_(capacity)
    {
    }

    bool try_start(const TxQueue &queue) { return queue.try_stats(previous_); }

    void observe(const SchedulerFrameStats &f, Clock::time_point start, Clock::time_point end, SchedulerStatsMailbox &mailbox, const TxQueue &queue)
    {
        using namespace std::chrono;
        auto &w = window_;
        if (!w.frames)
        {
            if (!w.start_ns)
                w.start_ns = duration_cast<nanoseconds>(start.time_since_epoch()).count();
            w.pending_begin = f.pending_begin;
        }
        ++w.frames;
        w.empty += f.scheduled() == 0;
        w.full += f.allocated_rb == capacity_.total_rb;
        if (f.pending_end)
        {
            ++w.backlog;
            w.underfilled += f.allocated_rb < capacity_.total_rb;
            w.backlog_rb_total += capacity_.total_rb;
            w.backlog_rb_allocated += f.allocated_rb;
        }
        w.rb_total += capacity_.total_rb;
        w.rb_allocated += f.allocated_rb;
        w.re_total += capacity_.available_re;
        w.re_allocated += f.allocated_re;
        w.payload_bits += f.payload_bits;
        w.allocated_bits += f.allocated_bits;
        w.dequeued += f.dequeued;
        w.scheduled_data += f.scheduled_data;
        w.scheduled_control += f.scheduled_control;
        w.defer_events += f.defer_events;
        w.dropped += f.dropped;
        w.pending_end = f.pending_end;
        w.pending_sum += f.pending_end;
        w.pending_max = std::max(w.pending_max, w.pending_end);
        w.latency_sum_ns += f.latency_sum_ns;
        w.latency_max_ns = std::max(w.latency_max_ns, f.latency_max_ns);
        w.latency_samples += f.latency_samples;
        const uint64_t elapsed = duration_cast<nanoseconds>(end - start).count();
        w.schedule_sum_ns += elapsed;
        w.schedule_max_ns = std::max(w.schedule_max_ns, elapsed);
        w.end_ns = duration_cast<nanoseconds>(end.time_since_epoch()).count();

        // Extend the window instead of blocking TX or dropping observations.
        TxQueue::Stats current;
        if (w.end_ns - w.start_ns < 1'000'000'000 || !queue.try_stats(current))
            return;

        w.queue = current;
        w.queue.rejected_pdu -= previous_.rejected_pdu;
        w.queue.rejected_ip -= previous_.rejected_ip;
        if (mailbox.try_publish(w))
        {
            previous_ = current;
            w = SchedulerStatsWindow{ .start_ns = w.end_ns };
        }
    }
  private:
    SchedulerCapacity capacity_;
    SchedulerStatsWindow window_;
    TxQueue::Stats previous_;
};
