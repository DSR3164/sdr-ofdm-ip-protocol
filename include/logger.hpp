#pragma once

#include <iomanip>
#include <iostream>
#include <spdlog/fmt/bundled/color.h>
#include <spdlog/sinks/stdout_color_sinks.h>
#include <spdlog/spdlog.h>
#include <sstream>

namespace logs
{
    extern spdlog::logger &sdr;
    extern spdlog::logger &tun;
    extern spdlog::logger &gui;
    extern spdlog::logger &dsp;
    extern spdlog::logger &main;
    extern spdlog::logger &socket;
    extern spdlog::logger &scheduler;
} // namespace logs

// Reset and style
constexpr const char *RESET = "\033[0m";
constexpr const char *BOLD = "\033[1m";
constexpr const char *DIM = "\033[2m";
constexpr const char *ITALIC = "\033[3m";
constexpr const char *UNDERLINE = "\033[4m";

// Base colors
constexpr const char *BLACK = "\033[30m";
constexpr const char *RED = "\033[31m";
constexpr const char *GREEN = "\033[32m";
constexpr const char *YELLOW = "\033[33m";
constexpr const char *BLUE = "\033[34m";
constexpr const char *MAGENTA = "\033[35m";
constexpr const char *CYAN = "\033[36m";
constexpr const char *WHITE = "\033[37m";

// Bright color
constexpr const char *GRAY = "\033[90m";
constexpr const char *BRIGHT_RED = "\033[91m";
constexpr const char *BRIGHT_GREEN = "\033[92m";
constexpr const char *BRIGHT_YELLOW = "\033[93m";
constexpr const char *BRIGHT_BLUE = "\033[94m";
constexpr const char *BRIGHT_MAGENTA = "\033[95m";
constexpr const char *BRIGHT_CYAN = "\033[96m";
constexpr const char *BRIGHT_WHITE = "\033[97m";

// For critical msg
constexpr const char *BG_RED = "\033[41m";
constexpr const char *BG_YELLOW = "\033[43m";
constexpr const char *BG_BLUE = "\033[44m";

inline bool use_color()
{
    static const bool on = isatty(STDOUT_FILENO) && !std::getenv("NO_COLOR");
    return on;
}

inline std::string paint(const char *code, const std::string &s)
{
    return use_color() ? std::string(code) + s + RESET : s;
}

inline size_t display_width(const std::string &s)
{
    size_t n = 0;
    for (unsigned char c : s)
        if ((c & 0xC0) != 0x80)
            ++n;
    return n;
}

inline std::string pad(const std::string &s, size_t width)
{
    const size_t w = display_width(s);
    return s + std::string(w < width ? width - w : 0, ' ');
}

inline std::string num(double v, int precision = 0)
{
    std::ostringstream os;
    os << std::fixed << std::setprecision(precision) << v;
    return os.str();
}

inline void section(const std::string &title)
{
    std::cout << "\n"
              << paint(BOLD, paint(BLUE, "▍ " + title)) << "\n";
}

inline void row(const std::string &label, const std::string &value, const char *color = CYAN, const std::string &note = "")
{
    std::cout << "  " << paint(DIM, pad(label, 30)) << paint(color, value);
    if (!note.empty())
        std::cout << "  " << paint(DIM, note);
    std::cout << "\n";
}

inline std::string frame_bar(size_t total, size_t zc, size_t hdr, size_t cell = 4)
{
    std::string out;
    for (size_t i = 0; i < total; ++i)
    {
        const char *color = (i < zc) ? MAGENTA : (i < zc + hdr) ? YELLOW
                                                                : GREEN;
        std::string block;
        for (size_t j = 0; j + 1 < cell; ++j)
            block += "█";
        block += "▉";
        out += paint(color, block);
    }
    return out;
}
