#pragma once

#include "common.hpp"

#include <cxxopts.hpp>
#include <optional>
#include <spdlog/spdlog.h>

enum class Node
{
    A,
    B
};

struct LogConfig {
    spdlog::level::level_enum sdr = spdlog::level::info;
    spdlog::level::level_enum tun = spdlog::level::info;
    spdlog::level::level_enum gui = spdlog::level::info;
    spdlog::level::level_enum dsp = spdlog::level::info;
    spdlog::level::level_enum main = spdlog::level::info;
    spdlog::level::level_enum sched = spdlog::level::info;
    spdlog::level::level_enum socket = spdlog::level::info;
    void set_all(spdlog::level::level_enum level)
    {
        sdr = level;
        tun = level;
        gui = level;
        dsp = level;
        main = level;
        sched = level;
        socket = level;
    }
};

struct CliConfig {
    DSP dsp;
    double master_clock_rate = 0;
    CodeRate code_rate = CodeRate::R_3_4;
    std::optional<Node> node;
    std::optional<double> rx_freq;
    std::optional<double> tx_freq;
    std::optional<float> rx_gain;
    std::optional<float> tx_gain;
    std::optional<std::string> ip;
    LogConfig log;
    bool show_info = false;
    bool sched_stats = false;
};

std::optional<CliConfig> parse_cli(int argc, char *argv[]);

void print_channel_info(const CliConfig &cfg, const SharedData &data);

void set_cli_opts(SharedData &data, CliConfig &cfg);
