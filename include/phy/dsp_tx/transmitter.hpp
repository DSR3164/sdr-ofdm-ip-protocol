#pragma once

#include "phy/dsp_common.hpp"
#include "phy/grid.hpp"

#include <cstddef>

inline void append_symbol(const std::vector<std::complex<float>> &symbol, size_t cp, std::vector<int16_t> &buffer)
{
    for (size_t i = symbol.size() - cp; i < symbol.size(); ++i)
    {
        buffer.push_back(clip(symbol[i].real()));
        buffer.push_back(clip(symbol[i].imag()));
    }
    for (const auto &sample : symbol)
    {
        buffer.push_back(clip(sample.real()));
        buffer.push_back(clip(sample.imag()));
    }
}

bool build_frame(Grid &grid, FFTWPlan &ifft, const std::vector<std::complex<float>> &zc, std::vector<uint8_t> &input, Modulation mod, std::vector<int16_t> &buffer);
