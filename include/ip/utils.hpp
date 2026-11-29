#pragma once

#include "common.hpp"
#include "ip/ip_layer.hpp"

#include <cstdint>
#include <span>
#include <vector>

struct SchedulerUser {
    uint16_t rnti;
    uint32_t ip;
};

std::vector<SchedulerUser> get_scheduler_users();

template <std::unsigned_integral T, bool MSB_FIRST = true>
void xor_mask(std::span<uint8_t> bits, T mask)
{
    constexpr size_t num_bits = sizeof(T) * 8;

    if (bits.size() < num_bits)
    {
        throw std::invalid_argument("Bit buffer is smaller than mask bit-width");
    }

    for (size_t i = 0; i < num_bits; ++i)
    {
        size_t shift = MSB_FIRST ? (num_bits - 1 - i) : i;
        uint8_t mask_bit = static_cast<uint8_t>((mask >> shift) & 1);
        bits[i] ^= mask_bit;
    }
}

template <typename T>
std::vector<uint8_t> byte_to_bits(const std::vector<T> &data, int16_t r)
{
    std::vector<uint8_t> bits;
    bits.reserve(data.size() * r);

    for (size_t i = 0; i < data.size(); ++i)
    {
        for (int j = r - 1; j >= 0; --j)
        {
            bits.push_back(static_cast<uint8_t>((data[i] >> j) & 1));
        }
    }
    return bits;
}

template <typename T>
std::vector<T> bits_to_bytes(const std::vector<uint8_t> &bits, int16_t r)
{
    size_t full_elements = bits.size() / r;
    std::vector<T> result(full_elements, 0);

    for (size_t i = 0; i < full_elements * r; ++i)
    {
        if (bits[i])
        {
            result[i / r] |= (static_cast<T>(1) << ((r - 1) - (i % r)));
        }
    }
    return result;
}

size_t calculate_mtu(const SharedData &data);
std::vector<uint8_t> encode_phy_frame(SharedData &data, std::vector<uint8_t> &frame, size_t current_bps);
void send_phy_frame(SharedData &data, std::vector<uint8_t> &bits);
std::vector<ClientInfo> get_clients_snapshot();