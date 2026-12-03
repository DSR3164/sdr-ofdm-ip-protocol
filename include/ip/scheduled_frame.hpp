#pragma once

#include <chrono>
#include <cstdint>
#include <vector>

struct ScheduledFrame {
    bool is_conrol{ false };
    uint16_t rnti{ 0 };
    std::vector<uint8_t> payload{};
    std::chrono::steady_clock::time_point enqueued{};
};
