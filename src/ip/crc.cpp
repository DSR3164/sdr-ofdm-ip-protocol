#include "ip/crc.hpp"

namespace
{
    constexpr auto crc_table = []
    {
        std::array<uint16_t, 256> table{};
        for (unsigned i = 0; i < table.size(); ++i)
        {
            uint16_t crc = i << 8;
            for (int bit = 0; bit < 8; ++bit)
                crc = (crc << 1) ^ ((crc & 0x8000) ? 0x1021 : 0);
            table[i] = crc;
        }
        return table;
    }();
} // namespace

std::array<uint8_t, 2> calculateCRC16(std::span<const uint8_t> data)
{
    uint16_t crc = 0xFFFF;
    for (uint8_t byte : data)
        crc = (crc << 8) ^ crc_table[(crc >> 8) ^ byte];
    return { static_cast<uint8_t>(crc >> 8), static_cast<uint8_t>(crc) };
}

std::vector<uint8_t> calculateCRC16(const std::vector<uint8_t> &data)
{
    const auto crc = calculateCRC16(std::span<const uint8_t>(data));
    return { crc[0], crc[1] };
}
