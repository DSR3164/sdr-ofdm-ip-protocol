#include "cli.hpp"
#include "phy/scheduler.hpp"
#include "ip/ip_layer.hpp"

#include <algorithm>
#include <charconv>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <initializer_list>
#include <iostream>
#include <map>
#include <spdlog/fmt/fmt.h>
#include <stdexcept>
#include <string_view>
#include <tuple>
#include <unistd.h>
#include <vector>

namespace
{
    constexpr uint64_t frame_ns = 1'000'000; // One TX buffer, see SharedData::sync_cfg.

    struct Event {
        uint64_t time, sequence;
        uint16_t rnti, size;
    };

    struct DeliveryPlan {
        uint64_t completed = 0, planned_bytes = 0, rejected_bytes = 0, max_ns = 0;
        double sum_ns = 0;
        std::map<uint64_t, uint64_t> histogram;

        void complete(const Event &event, uint64_t now)
        {
            const auto delay = now - event.time;
            ++completed;
            planned_bytes += event.size;
            sum_ns += delay;
            max_ns = std::max(max_ns, delay);
            ++histogram[(delay - 1) / 10'000 + 1]; // Upper bounds in 10 µs bins.
        }

        double percentile_ms(unsigned percent) const
        {
            uint64_t seen = 0;
            for (const auto &[bin, count] : histogram)
            {
                seen += count;
                if (seen * 100 >= completed * percent)
                    return bin / 100.0;
            }
            return 0;
        }
    };

    struct User : DeliveryPlan {
        uint64_t packets = 0, rejected = 0, scheduled = 0, rb = 0, bytes = 0;
    };

    struct PendingPacket {
        Event event;
        size_t remaining;
    };

    class Trace {
        std::ifstream input;
        std::string line;
        uint64_t number = 0, duration_ns = 0;
        std::pair<uint64_t, uint16_t> previous{};

        bool read_line()
        {
            if (!std::getline(input, line))
            {
                if (input.bad())
                    throw std::runtime_error("trace read failed");
                return false;
            }
            ++number;
            if (!line.empty() && line.back() == '\r')
                line.pop_back();
            return true;
        }
      public:
        explicit Trace(const std::string &path)
            : input(path)
        {
            constexpr std::string_view prefix = "# duration_ns:";
            while (read_line() && line.starts_with('#'))
            {
                if (!line.starts_with(prefix))
                    continue;
                if (duration_ns)
                    fail("duplicate duration_ns");
                const auto start = line.find_first_not_of(" \t", prefix.size());
                if (start == std::string::npos)
                    fail("missing duration_ns value");
                const char *end = line.data() + line.size();
                auto [ptr, error] = std::from_chars(line.data() + start, end, duration_ns);
                if (error != std::errc{} || ptr != end || !duration_ns)
                    fail("invalid duration_ns");
            }
            if (line != "timestamp_ns,rnti,sequence,udp_size")
                throw std::runtime_error("cannot open trace or invalid CSV header: " + path);
        }

        uint64_t frame_count(const cxxopts::ParseResult &args) const
        {
            const auto required = duration_ns / frame_ns + (duration_ns % frame_ns != 0);
            if (!required && !args.count("frames"))
                throw std::invalid_argument("trace has no duration_ns; specify --frames for legacy CSV");
            const auto count = args.count("frames") ? args["frames"].as<uint64_t>() : required;
            if (!count || count > UINT64_MAX / frame_ns || count < required)
                throw std::invalid_argument("invalid --frames: must be positive and cover the entire trace");
            if (required && count > required)
                std::cerr << fmt::format("[WARN] Трасса: {:.9g} с · Симуляция: {:.3f} с · Дополнительно без входного трафика: {:.9g} с\n", duration_ns / 1e9, count / 1000.0, (count * frame_ns - duration_ns) / 1e9);
            return count;
        }

        [[noreturn]] void fail(const char *reason) const
        {
            throw std::runtime_error("CSV line " + std::to_string(number) + ": " + reason);
        }

        bool next(Event &event)
        {
            if (!read_line())
                return false;
            const char *pos = line.data(), *end = pos + line.size();
            auto field = [&](auto &value, bool last = false)
            {
                auto [ptr, error] = std::from_chars(pos, end, value);
                if (error != std::errc{} || (last ? ptr != end : ptr == end || *ptr != ','))
                    fail("invalid numeric field");
                pos = last ? ptr : ptr + 1;
            };
            field(event.time);
            if (duration_ns && event.time >= duration_ns)
                fail("event outside duration_ns");
            field(event.rnti);
            field(event.sequence);
            field(event.size, true);
            if (event.rnti < MIN_UE_RNTI || event.rnti > MAX_UE_RNTI || !event.size || event.size > 65507)
                fail("invalid RNTI or UDP size");
            const auto key = std::pair{ event.time, event.rnti };
            if (key < previous)
                fail("events out of order");
            previous = key;
            return true;
        }
    };

    struct Report {
        static constexpr int inner = 99;
        std::vector<int> widths{ 17, 17, 17, 17, 17 };
        bool color = isatty(STDOUT_FILENO) && !std::getenv("NO_COLOR");

        void border(const char *left, const char *joint, const char *right) const
        {
            std::cout << left;
            for (size_t i = 0; i < widths.size(); ++i)
            {
                if (i)
                    std::cout << joint;
                for (int j = 0; j < widths[i] + 2; ++j)
                    std::cout << "─";
            }
            std::cout << right << '\n';
        }

        void print(const std::string &text, const char *style = "") const
        {
            if (color && *style)
                std::cout << "\033[" << style << 'm' << text << "\033[0m\n";
            else
                std::cout << text << '\n';
        }

        void title(const char *text) const { print(fmt::format("│{:^{}}│", text, inner), "1;36"); }
        void line(const std::string &text, const char *style = "") const
        {
            print(fmt::format("│ {:<{}} │", text, inner - 2), style);
        }

        void row(std::initializer_list<std::string> cells, const char *style = "", bool header = false) const
        {
            std::string text = "│";
            size_t i = 0;
            for (const auto &cell : cells)
            {
                const int width = widths.at(i++);
                text += header ? fmt::format(" {:^{}} │", cell, width) : fmt::format(" {:>{}} │", cell, width);
            }
            print(text, style);
        }
    };

    void simulate(Trace &trace, const CliConfig &cfg, uint64_t frames, bool raw)
    {
        Grid grid(cfg.dsp);
        const auto mod = cfg.dsp.ofdm_cfg.mod;
        const auto punct = make_punct_config(cfg.code_rate);
        const auto mtu = grid.calculate_tun_mtu(mod, punct, sizeof(FrameHeader) + 4);
        TxQueue queue;
        Scheduler scheduler(grid, queue, mod);
        const auto capacity = scheduler.capacity();
        if (mtu <= 2 || !capacity.available_re || !capacity.total_rb)
            throw std::runtime_error("invalid grid or MTU");

        User total{};
        std::map<uint16_t, User> users;
        std::map<std::pair<uint16_t, uint64_t>, PendingPacket> inflight;
        uint64_t depth_sum = 0;
        size_t depth_max = 0;
        std::map<uint16_t, std::vector<size_t>> lengths;
        uint64_t offered = 0, scheduled = 0, dropped = 0, deferred = 0;
        uint64_t rb = 0, re = 0, bits = 0, allocated = 0, active = 0;
        Event event{};
        bool more = trace.next(event);
        for (uint64_t i = 1; i <= frames; ++i)
        {
            while (more && event.time < i * frame_ns)
            {
                auto &user = users[event.rnti];
                if (event.sequence != user.packets)
                    trace.fail("sequence must start at zero and increase by one per UE");
                ++user.packets;
                user.bytes += event.size;
                // DATA placement depends on encoded length, not on bit values.
                auto &sizes = lengths[event.size];
                if (sizes.empty())
                {
                    uint16_t seq = 0;
                    std::vector<uint8_t> ip(20 + 8 + event.size);
                    for (const auto &pdu : encode_ip_packet(std::move(ip), BS_RNTI, event.rnti, seq, mtu, punct))
                        sizes.push_back(pdu.payload.size());
                }
                std::vector<ScheduledFrame> packet;
                packet.reserve(sizes.size());
                // The simulator never modulates these buffers. Carry the local packet ID
                // through Scheduler moves without changing the production frame format.
                bool fits = true;
                for (size_t size : sizes)
                {
                    if (size < sizeof(event.sequence))
                        throw std::runtime_error("PDU too small for simulation ID");
                    packet.push_back({ event.rnti, false, std::vector<uint8_t>(size) });
                    std::memcpy(packet.back().payload.data(), &event.sequence, sizeof(event.sequence));
                    fits &= size <= capacity.available_re * get_bits_per_symbol(mod);
                }
                offered += packet.size();
                if (!queue.push_ip_packet(std::move(packet)))
                {
                    ++user.rejected;
                    user.rejected_bytes += event.size;
                }
                else if (fits) // An oversized fragment is dropped and can never complete its packet.
                    inflight.emplace(std::pair{ event.rnti, event.sequence }, PendingPacket{ event, sizes.size() });
                more = trace.next(event);
            }
            const auto depth = queue.size();
            depth_sum += depth;
            depth_max = std::max(depth_max, depth);
            for (const auto &a : scheduler.schedule())
            {
                auto &user = users.at(a.rnti);
                ++user.scheduled;
                user.rb += a.rb_count;
                uint64_t sequence;
                std::memcpy(&sequence, a.data_bits.data(), sizeof(sequence));
                auto it = inflight.find({ a.rnti, sequence });
                if (it != inflight.end() && --it->second.remaining == 0)
                {
                    user.complete(it->second.event, i * frame_ns);
                    total.complete(it->second.event, i * frame_ns);
                    inflight.erase(it);
                }
            }
            const auto &s = scheduler.last_stats();
            active += s.scheduled_data != 0;
            scheduled += s.scheduled_data;
            dropped += s.dropped;
            deferred += s.defer_events;
            rb += s.allocated_rb;
            re += s.allocated_re;
            bits += s.payload_bits;
            allocated += s.allocated_bits;
        }
        if (more)
            trace.fail("event outside --frames interval");
        TxQueue::Stats q;
        const auto pending = scheduler.last_stats().pending_end;
        if (!queue.try_stats(q) || offered != q.rejected_pdu + scheduled + dropped + q.depth + pending)
            throw std::runtime_error("PDU balance violated");
        const double total_re = double(frames) * capacity.available_re;
        const double active_rb = active ? rb / (double(active) * capacity.total_rb) : 0;
        const double active_re = active ? re / (double(active) * capacity.available_re) : 0;
        for (const auto &[id, u] : users)
        {
            total.packets += u.packets;
            total.bytes += u.bytes;
            total.rejected_bytes += u.rejected_bytes;
        }
        const auto mbps = [frames](uint64_t bytes)
        { return bytes * 0.008 / frames; };
        const double depth_mean = double(depth_sum) / frames;
        if (!raw)
        {
            Report report;
            total.scheduled = scheduled;
            total.rejected = q.rejected_ip;
            total.rb = rb;
            auto share = [](uint64_t count, double base)
            {
                return base ? fmt::format("{:.2f}% ({})", 100.0 * count / base, count) : std::string("N/A (0)");
            };
            report.border("┌", "─", "┐");
            report.title("SCHED · ЭФФЕКТИВНОСТЬ ПЛАНИРОВЩИКА · СИМУЛЯЦИЯ DL");
            report.line(fmt::format("Длительность: {:.3f} с  ·  Кадров: {}  ·  UE: {}", frames / 1000.0, frames, users.size()));
            report.line(fmt::format("Активных кадров: {}  ·  Пустых кадров: {}", active, frames - active));
            report.line(fmt::format("На кадр: {} RB  ·  {} DATA RE  ·  MTU: {} байт", capacity.total_rb, capacity.available_re, mtu));
            report.border("├", "┬", "┤");
            report.row({ "Интервал", "Занято RB", "Занято RE", "Биты PDU", "Вся DATA-сетка" }, "1", true);
            report.border("├", "┼", "┤");
            report.row({ "ИТОГО", fmt::format("{:.4f}", rb / (double(frames) * capacity.total_rb)), fmt::format("{:.4f}", re / total_re), allocated ? fmt::format("{:.4f}", double(bits) / allocated) : "N/A", fmt::format("{:.4f}", bits / (total_re * get_bits_per_symbol(mod))) }, "1;36");
            const auto active_grid = active ? bits / (double(active) * capacity.available_re * get_bits_per_symbol(mod)) : 0;
            report.row({ "Активные кадры", active ? fmt::format("{:.4f}", active_rb) : "N/A", active ? fmt::format("{:.4f}", active_re) : "N/A", allocated ? fmt::format("{:.4f}", double(bits) / allocated) : "N/A", active ? fmt::format("{:.4f}", active_grid) : "N/A" });
            report.border("├", "┴", "┤");
            report.line("Доли 0–1: биты PDU от выделенной ёмкости и от всей ёмкости DATA соответственно.", "2");
            report.line(fmt::format("Поступило PDU: {}  ·  Запланировано DATA: {}  ·  Событий переноса: {}", offered, scheduled, deferred));
            report.line(fmt::format("Отброшено планировщиком: {}  ·  Ждут внутри Scheduler: {} PDU", dropped, pending), dropped ? "33" : "");
            report.border("├", "─", "┤");
            report.title("TX QUEUE");
            report.line(fmt::format("Перед планированием: в среднем {:.2f} PDU  ·  Максимум: {} PDU (без Scheduler)", depth_mean, depth_max));
            report.line(fmt::format("Отказы до передачи: {} из {} IP-пакетов  ·  В них PDU: {}", share(q.rejected_ip, total.packets), total.packets, q.rejected_pdu), q.rejected_pdu ? "33" : "32");
            report.line(fmt::format("Ещё ждут: {} PDU  ·  TxQueue: {}  ·  Scheduler: {}", q.depth + pending, q.depth, pending));
            report.line(fmt::format("Глубина на конец выборки: {} PDU  ·  Лимит обычной очереди: {} PDU", q.depth, q.limit));
            report.border("├", "─", "┤");
            report.title("ПОЛЬЗОВАТЕЛИ DL");
            report.line("Вход — UDP за всё окно. Отказы — от поступивших IP. В скобках — число пакетов или RB.", "2");
            report.widths = { 6, 12, 13, 18, 11, 22 };
            report.border("├", "┬", "┤");
            report.row({ "RNTI", "Вход, Мбит/с", "Поступило IP", "Отказы IP", "План PDU", "RB от всей сетки" }, "1", true);
            report.border("├", "┼", "┤");
            auto user_row = [&](const std::string &label, const User &u, const char *style = "")
            {
                report.row({ label, fmt::format("{:.3f}", u.bytes * 0.008 / frames), std::to_string(u.packets), share(u.rejected, u.packets), std::to_string(u.scheduled), share(u.rb, double(frames) * capacity.total_rb) }, style);
            };
            for (const auto &[id, u] : users)
                user_row(std::to_string(id), u);
            report.border("├", "┼", "┤");
            user_row("ИТОГО", total, "1;36");
            report.border("├", "┴", "┤");
            report.title("UDP · СКОРОСТЬ И ЗАДЕРЖКА ПЛАНИРОВАНИЯ");
            report.line("В «План» входят пакеты, для которых выделены все нужные ресурсы. Доставка не проверяется.", "2");
            report.line("Задержка (мс) — от поступления пакета до выделения ресурсов для его последней части.", "2");
            report.widths = { 6, 12, 12, 12, 9, 9, 9, 7 };
            report.border("├", "┬", "┤");
            report.row({ "RNTI", "Вход, Мбит/с", "План, Мбит/с", "Отказ байт", "Средняя", "p95", "p99", "Макс." }, "1", true);
            report.border("├", "┼", "┤");
            auto plan_row = [&](const std::string &label, const User &u, const char *style = "")
            {
                auto delay = [&](double ms)
                { return u.completed ? fmt::format("{:.2f}", ms) : "N/A"; };
                report.row({ label, fmt::format("{:.3f}", mbps(u.bytes)), fmt::format("{:.3f}", mbps(u.planned_bytes)), u.bytes ? fmt::format("{:.2f}%", 100.0 * u.rejected_bytes / u.bytes) : "N/A", delay(u.sum_ns / std::max<uint64_t>(1, u.completed) / 1e6), delay(u.percentile_ms(95)), delay(u.percentile_ms(99)), delay(u.max_ns / 1e6) }, style);
            };
            for (const auto &[id, u] : users)
                plan_row(std::to_string(id), u);
            report.border("├", "┼", "┤");
            plan_row("ИТОГО", total, "1;36");
            report.border("└", "┴", "┘");
            report.print("[ OK ] Баланс PDU проверен.", "1;32");
            return;
        }
        std::cout << "frames=" << frames << " rb_per_frame=" << capacity.total_rb << " re_per_frame=" << capacity.available_re
                  << " mtu=" << mtu << '\n'
                  << "active_frames=" << active << " empty_frames=" << frames - active
                  << " rb_util_active=" << active_rb << " re_util_active=" << active_re << '\n'
                  << "offered_pdu=" << offered << " scheduled_pdu=" << scheduled << " dropped_pdu=" << dropped
                  << " rejected_ip=" << q.rejected_ip << " rejected_pdu=" << q.rejected_pdu << " queue_end=" << q.depth
                  << " pending_end=" << pending << " defer_events=" << deferred << '\n'
                  << "rb_util=" << rb / (double(frames) * capacity.total_rb) << " re_util=" << re / total_re
                  << " fill=" << (allocated ? double(bits) / allocated : 0.0)
                  << " grid_util=" << bits / (total_re * get_bits_per_symbol(mod)) << '\n';
        auto print_plan = [&](const User &u)
        {
            std::cout << " planned_ip=" << u.completed << " planned_udp_bytes=" << u.planned_bytes
                      << " planned_mbps=" << mbps(u.planned_bytes) << " rejected_udp_bytes=" << u.rejected_bytes
                      << " offered_udp_bytes=" << u.bytes;
            if (u.completed)
                std::cout << " delay_mean_ms=" << u.sum_ns / u.completed / 1e6 << " delay_p95_ms=" << u.percentile_ms(95)
                          << " delay_p99_ms=" << u.percentile_ms(99) << " delay_max_ms=" << u.max_ns / 1e6;
            std::cout << '\n';
        };
        std::cout << "queue_mean=" << depth_mean << " queue_max=" << depth_max;
        print_plan(total);
        for (const auto &[id, u] : users)
        {
            std::cout << "rnti=" << id << " offered_ip=" << u.packets << " rejected_ip=" << u.rejected
                      << " scheduled_pdu=" << u.scheduled << " rb=" << u.rb;
            print_plan(u);
        }
    }
} // namespace

int main(int argc, char **argv)
try
{
    cxxopts::Options options("scheduler_sim", "Offline DL scheduling, no TUN or radio");
    options.add_options()("trace", "Generator CSV", cxxopts::value<std::string>())("frames", "1 ms frames (default: trace duration; required for legacy CSV)", cxxopts::value<uint64_t>())("config", "PHY configuration", cxxopts::value<std::string>()->default_value("config/sdr.conf"))("h,help", "Usage");
    options.add_options()("raw", "Print machine-readable key=value counters");
    auto args = options.parse(argc, argv);
    if (args.count("help"))
    {
        std::cout << options.help() << '\n';
        return 0;
    }
    if (!args.count("trace") || !args.unmatched().empty())
        throw std::invalid_argument("expected --trace FILE [--frames positive_count] [--config FILE]");
    Trace trace(args["trace"].as<std::string>());
    const auto frames = trace.frame_count(args);
    std::string option = "--config", path = args["config"].as<std::string>();
    char *phy_args[] = { argv[0], option.data(), path.data(), nullptr };
    auto cfg = parse_cli(3, phy_args);
    if (!cfg)
        return 1;
    simulate(trace, *cfg, frames, args.count("raw") != 0);
    return 0;
}
catch (const std::exception &error)
{
    std::cerr << "scheduler_sim: " << error.what() << '\n';
    return 1;
}
