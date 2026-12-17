#pragma once

#include <array>
#include <cstdint>
#include <span>
#include <vector>

std::vector<uint8_t> calculateCRC16(const std::vector<uint8_t> &data);
std::array<uint8_t, 2> calculateCRC16(std::span<const uint8_t> data);
