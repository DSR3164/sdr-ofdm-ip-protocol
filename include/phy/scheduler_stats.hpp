#pragma once

#include <cstddef>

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

    [[nodiscard]] size_t scheduled() const noexcept
    {
        return scheduled_data + scheduled_control;
    }
};
