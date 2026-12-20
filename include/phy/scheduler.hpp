#pragma once

#include "phy/grid.hpp"
#include "phy/resource_grid.hpp"
#include "phy/scheduler_stats.hpp"
#include "ip/scheduled_frame.hpp"
#include "ip/tx_queue.hpp"

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

class Scheduler {
  public:
    Scheduler(const Grid &grid, TxQueue &queue, Modulation modulation, bool measure_latency = false);

    // The returned view is valid until the next schedule() call.
    std::span<Allocation> schedule();

    // Owner thread only. The next schedule() overwrites these counters.
    [[nodiscard]] const SchedulerFrameStats &last_stats() const noexcept { return last_stats_; }
    [[nodiscard]] SchedulerCapacity capacity() const noexcept { return { n_rbs_, available_re_ }; }

    bool add_user(uint16_t rnti);
    bool remove_user(uint16_t rnti);

    void clear_users();

    size_t user_count() const;
  private:
    static constexpr size_t max_deferred = 12;
    bool get_pending_frames(size_t limit);
    struct PayloadEstimate {
        size_t rb_count;
        size_t re_count;
    };

    PayloadEstimate estimate_payload(size_t needed_bits, size_t last_rb, Modulation mod) const;

    TxQueue &queue_;
    Modulation modulation_;
    size_t n_rbs_;
    ResourceGrid resource_grid_;
    std::vector<std::vector<RB>> available_rb_re_per_symbol_;
    size_t total_capacity_ = 0;
    size_t available_re_ = 0;
    SchedulerFrameStats last_stats_;
    bool measure_latency_;

    std::vector<uint16_t> rntis_;
    std::vector<ScheduledFrame> pending_frames_;
    std::vector<ScheduledFrame> deferred_frames_;
    std::vector<Allocation> allocation_map_;

    size_t next_user_ = 0;
};
