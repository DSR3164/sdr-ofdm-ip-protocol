#pragma once

#include "app.hpp"

inline std::vector<float> get_magnitudes(const std::vector<std::complex<float>> &signal)
{
    std::vector<float> mag(signal.size());
    std::transform(signal.begin(), signal.end(), mag.begin(), [](const std::complex<float> &c)
                   { return std::abs(c); });
    return mag;
}

void phy_dev(App &app, Buffers &data);
