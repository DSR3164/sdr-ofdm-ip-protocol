#include "cli.hpp"
#include "logger.hpp"
#include "phy/dsp_common.hpp"
#include "phy/grid.hpp"
#include "ip/ip_layer.hpp"
#include "config.hpp"

#include <cmath>
#include <cstdlib>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <string>
#include <unistd.h>

static Modulation stringToModulation(const std::string &str)
{
    if (str == "BPSK")
        return Modulation::BPSK;
    if (str == "QPSK")
        return Modulation::QPSK;
    if (str == "QAM16")
        return Modulation::QAM16;
    if (str == "QAM64")
        return Modulation::QAM64;
    if (str == "QAM256")
        return Modulation::QAM256;
    logs::dsp.error("Unknown modulation: " + str);
    return Modulation::BPSK;
}

static spdlog::level::level_enum parseLevel(const std::string &name, const std::string &val)
{
    auto level = spdlog::level::from_str(val);
    if (level == spdlog::level::off && val != "off")
        logs::main.error("Unknown log level for " + name + ": '" + val + "'");
    return level;
}

std::optional<CliConfig> parse_cli(int argc, char *argv[])
{
    cxxopts::Options options("soip", "Software Defined Radio application");

    // clang-format off
    options.add_options()
    ("c,config", "Path to config file", cxxopts::value<std::string>()->default_value("../config/sdr.conf"))
    ("m,modulation", "Modulation scheme (BPSK, QPSK, QAM16, QAM64)", cxxopts::value<std::string>()->default_value("QAM64"))
    ("rate", "FEC code rate (1/2 or 3/4)", cxxopts::value<std::string>()->default_value("3/4"))
    ("n,node", "Base Node settings (A / B)", cxxopts::value<std::string>())
    ("r,rx", "Set RX frequency (Hz)", cxxopts::value<double>())
    ("t,tx", "Set TX frequency (Hz)", cxxopts::value<double>())
    ("rg,rxgain", "Set RX Gain (dB)", cxxopts::value<float>()->default_value("25.0"))
    ("tg,txgain", "Set TX Gain (dB)", cxxopts::value<float>()->default_value("45.0"))
    ("rb", "OFDM bandwidth preset in resource blocks (25, 50, 75, 100)", cxxopts::value<int>())
    ("master-clock-rate", "B200 master clock in Hz (default: 2 x sample rate with RB, 0 = UHD auto)", cxxopts::value<double>())
    ("sample-rate", "SDR sample rate (Hz)", cxxopts::value<float>()->default_value("7680000"))
    ("lo-offset", "SDR LO offset (Hz)", cxxopts::value<float>()->default_value("6000000"))
    ("n-subcarriers", "Number of OFDM subcarriers", cxxopts::value<size_t>()->default_value("512"))
    ("tx-boost-db", "Extra IFFT gain before peak limiting [0, 6] dB", cxxopts::value<float>()->default_value("0"))
    ("tx-scale", "TX fraction of SC16 range (0, 1]", cxxopts::value<float>()->default_value("0.5"))
    ("pilot-spacing", "Pilot subcarrier spacing", cxxopts::value<size_t>()->default_value("26"))
    ("n-cp", "Cyclic prefix length", cxxopts::value<size_t>()->default_value("32"))
    ("cfo", "Initial CFO offset", cxxopts::value<float>()->default_value("0.0"))
    ("offset", "Timing offset", cxxopts::value<int>()->default_value("-2"))
    ("i,ip", "Set IP Adress", cxxopts::value<std::string>()->default_value("10.0.0.2"))
    ("log-level", "Log level for all (trace/debug/info/warn/error/critical)", cxxopts::value<std::string>()->default_value("info"))
    ("log-sdr", "Log level for SDR", cxxopts::value<std::string>())
    ("log-tun", "Log level for TUN", cxxopts::value<std::string>())
    ("log-gui", "Log level for GUI", cxxopts::value<std::string>())
    ("log-dsp", "Log level for DSP", cxxopts::value<std::string>())
    ("log-main", "Log level for MAIN", cxxopts::value<std::string>())
    ("log-sched", "Log level for SCHD", cxxopts::value<std::string>())
    ("log-socket", "Log level for SOCKET", cxxopts::value<std::string>())
    ("sched-stats", "Measure scheduler timing and log one-second SCHD windows at info level")
    ("info", "Print calculated PHY/IP channel parameters and exit")
    ("h,help", "Print usage");
    // clang-format on

    cxxopts::ParseResult result;
    result = options.parse(argc, argv);

    if (result.count("help"))
    {
        std::cout << options.help() << std::endl;
        return std::nullopt;
    }

    const std::string config_path = result["config"].as<std::string>();
    const bool config_explicit = result.count("config") > 0;

    if (config_explicit || std::filesystem::exists(config_path))
    {
        auto file_cfg = load_config(config_path);
        if (result.count("rb"))
        {
            for (auto key : { "sample-rate", "n-subcarriers", "n-cp", "lo-offset" })
                file_cfg.erase(key);
        }
        else if (result.count("sample-rate") || result.count("n-subcarriers") || result.count("n-cp"))
            file_cfg.erase("rb");
        auto file_args = config_to_args(file_cfg);
        std::vector<const char *> merged_argv;
        merged_argv.push_back(argv[0]);
        for (const auto &a : file_args)
            merged_argv.push_back(a.c_str());
        for (int i = 1; i < argc; ++i)
            merged_argv.push_back(argv[i]);

        int merged_argc = static_cast<int>(merged_argv.size());

        result = options.parse(merged_argc, const_cast<char **>(merged_argv.data()));
    }

    CliConfig cfg;

    const auto global = result["log-level"].as<std::string>();
    auto base = parseLevel("global", global);
    cfg.log.set_all(base);

    if (result.count("log-sdr"))
        cfg.log.sdr = parseLevel("sdr", result["log-sdr"].as<std::string>());
    if (result.count("log-tun"))
        cfg.log.tun = parseLevel("tun", result["log-tun"].as<std::string>());
    if (result.count("log-gui"))
        cfg.log.gui = parseLevel("gui", result["log-gui"].as<std::string>());
    if (result.count("log-dsp"))
        cfg.log.dsp = parseLevel("dsp", result["log-dsp"].as<std::string>());
    if (result.count("log-main"))
        cfg.log.main = parseLevel("main", result["log-main"].as<std::string>());
    if (result.count("log-sched"))
        cfg.log.sched = parseLevel("sched", result["log-sched"].as<std::string>());
    if (result.count("log-socket"))
        cfg.log.socket = parseLevel("socket", result["log-socket"].as<std::string>());

    const auto rate_str = result["rate"].as<std::string>();
    if (rate_str == "1/2")
        cfg.code_rate = CodeRate::R_1_2;
    else if (rate_str == "3/4")
        cfg.code_rate = CodeRate::R_3_4;
    else
    {
        std::cerr << "Unknown code rate: '" << rate_str << "', expected 1/2 or 3/4" << std::endl;
        return std::nullopt;
    }

    if (result.count("n"))
    {
        const auto &node = result["n"].as<std::string>();
        if (node == "A" || node == "a")
            cfg.node = Node::A;
        else if (node == "B" || node == "b")
            cfg.node = Node::B;
        else
        {
            std::cerr << "Unknown node: '" << node << "', expected A or B" << std::endl;
            return std::nullopt;
        }
    }
    if (result.count("rx"))
        cfg.rx_freq = result["rx"].as<double>();
    if (result.count("tx"))
        cfg.tx_freq = result["tx"].as<double>();

    if (result.count("rxgain"))
        cfg.rx_gain = result["rxgain"].as<float>();
    if (result.count("txgain"))
        cfg.tx_gain = result["txgain"].as<float>();

    if (result.count("ip") && !result.count("n"))
        cfg.ip = result["ip"].as<std::string>();

    cfg.sched_stats = result.count("sched-stats") != 0;
    if (result.count("info"))
        cfg.show_info = true;

    cfg.dsp.tx_boost_db = result["tx-boost-db"].as<float>();
    if (!(cfg.dsp.tx_boost_db >= 0 && cfg.dsp.tx_boost_db <= 6))
    {
        std::cerr << "--tx-boost-db must be in [0, 6]" << std::endl;
        return std::nullopt;
    }
    cfg.dsp.tx_scale = result["tx-scale"].as<float>();
    if (!(cfg.dsp.tx_scale > 0 && cfg.dsp.tx_scale <= 1))
    {
        std::cerr << "--tx-scale must be in (0, 1]" << std::endl;
        return std::nullopt;
    }
    if (result.count("rb"))
    {
        const int rb = result["rb"].as<int>();
        if (rb != 25 && rb != 50 && rb != 75 && rb != 100)
            throw std::invalid_argument("--rb must be 25, 50, 75 or 100");
        if (result.count("sample-rate") || result.count("n-subcarriers") || result.count("n-cp"))
            throw std::invalid_argument("--rb conflicts with --sample-rate, --n-subcarriers and --n-cp");

        const int units = rb / 25;
        cfg.dsp.sample_rate = units * 7.68e6f;
        cfg.dsp.ofdm_cfg.n_subcarriers = units * 512;
        cfg.dsp.ofdm_cfg.n_cp = units * 32;
        cfg.dsp.lo_offset = (units + 1) * 2e6f;
        cfg.master_clock_rate = 2 * cfg.dsp.sample_rate;
    }
    else
    {
        cfg.dsp.sample_rate = result["sample-rate"].as<float>();
        cfg.dsp.ofdm_cfg.n_subcarriers = result["n-subcarriers"].as<size_t>();
        cfg.dsp.ofdm_cfg.n_cp = result["n-cp"].as<size_t>();
    }
    if (result.count("lo-offset"))
        cfg.dsp.lo_offset = result["lo-offset"].as<float>();
    if (result.count("master-clock-rate"))
        cfg.master_clock_rate = result["master-clock-rate"].as<double>();
    if (cfg.master_clock_rate != 0)
    {
        const double rate = cfg.master_clock_rate;
        const double fs = cfg.dsp.sample_rate;
        if (!(rate >= 5e6 && rate <= 61.44e6 && fs > 0 && fs <= rate)
            || std::abs(rate - std::round(rate / fs) * fs) > 0.5)
            throw std::invalid_argument("--master-clock-rate must be 0 or 5e6..61.44e6 Hz and an integer multiple of --sample-rate");
    }
    cfg.dsp.offset = result["offset"].as<int>();
    cfg.dsp.ofdm_cfg.mod = stringToModulation(result["modulation"].as<std::string>());
    cfg.dsp.ofdm_cfg.pilot_spacing = result["pilot-spacing"].as<size_t>();

    return cfg;
}

void set_cli_opts(SharedData &data, CliConfig &cfg)
{
    data.punct_cfg = make_punct_config(cfg.code_rate);

    logs::sdr.set_level(cfg.log.sdr);
    logs::tun.set_level(cfg.log.tun);
    logs::gui.set_level(cfg.log.gui);
    logs::dsp.set_level(cfg.log.dsp);
    logs::main.set_level(cfg.log.main);
    logs::scheduler.set_level(cfg.log.sched);
    data.sched_stats_enabled = cfg.sched_stats;
    logs::socket.set_level(cfg.log.socket);

    if (cfg.node == Node::A)
    {
        logs::main.info("Starting node [{}]", fmt::format(fmt::fg(fmt::color::orange), "A"));
        data.sdr.set_rx_freq(cfg.rx_freq.value_or(2800e6));
        data.sdr.set_tx_freq(cfg.tx_freq.value_or(3200e6));
        data.ip_addr = "10.0.0.1";
    }
    else if (cfg.node == Node::B)
    {
        logs::main.info("Starting node [{}]", fmt::format(fmt::fg(fmt::color::orange), "B"));
        data.sdr.set_rx_freq(cfg.tx_freq.value_or(3200e6));
        data.sdr.set_tx_freq(cfg.rx_freq.value_or(2800e6));
        data.ip_addr = "10.0.0.2";
    }
    logs::dsp.info("Set {} modulation", mod_to_string(cfg.dsp.ofdm_cfg.mod));

    if (cfg.rx_gain.has_value())
        data.sdr.set_rx_gain(*cfg.rx_gain);
    if (cfg.tx_gain.has_value())
        data.sdr.set_tx_gain(*cfg.tx_gain);

    if (cfg.ip.has_value())
        data.ip_addr = *cfg.ip;
}

void print_channel_info(const CliConfig &cfg, const SharedData &data)
{
    const auto &config = data.dsp;
    Grid grid(config);

    const size_t n_fft = grid.n_fft();
    const size_t cp_len = grid.cp_len();
    const size_t num_rbs = grid.num_rbs();
    const size_t active_sc = grid.active_count();
    const size_t data_subs = grid.data_subcarriers().size();
    const size_t pilot_subs = grid.pilots().size();
    const size_t guard_sc = n_fft - active_sc;

    const size_t bps = get_bits_per_symbol(cfg.dsp.ofdm_cfg.mod);
    const float sample_rate = data.dsp.sample_rate;
    const float subcarrier_spacing_khz = (sample_rate / static_cast<float>(n_fft)) / 1000.0f;
    const float occupied_bw_mhz = (static_cast<float>(active_sc) * subcarrier_spacing_khz) / 1000.0f;

    const size_t symbol_samples = n_fft + cp_len;
    const double symbol_duration_us = (static_cast<double>(symbol_samples) / sample_rate) * 1e6;

    constexpr size_t zc_symbols = 1;
    const size_t num_ofdm_symbols = grid.num_data_symbols();
    const size_t hdr_coded_bits = data_subs * bps;
    const size_t header_symbols = 1;
    const size_t total_frame_symbols = grid.num_symbols();
    const double frame_duration_us = total_frame_symbols * symbol_duration_us;
    const double frames_per_sec = 1e6 / frame_duration_us;

    constexpr int n_code = 2;
    const size_t bits_per_frame = data_subs * bps * num_ofdm_symbols;
    const size_t raw_payload_bits = (bits_per_frame * data.punct_cfg.period) / (n_code * data.punct_cfg.kept);
    const size_t raw_payload_bytes = raw_payload_bits / 8;

    constexpr size_t overhead_bytes = sizeof(FrameHeader) + 2; // FrameHeader + CRC16
    const size_t mtu = grid.calculate_tun_mtu(cfg.dsp.ofdm_cfg.mod, data.punct_cfg, overhead_bytes);

    const double raw_phy_bitrate_mbps = (static_cast<double>(bits_per_frame) * frames_per_sec) / 1e6;
    const double fec_phy_bitrate_mbps = (static_cast<double>(raw_payload_bits) * frames_per_sec) / 1e6;
    const double max_ip_goodput_mbps = (static_cast<double>(mtu * 8) * frames_per_sec) / 1e6;
    const double rec_iperf_target_mbps = std::round((max_ip_goodput_mbps * 0.95) * 10.0) / 10.0;

    const std::string rate_name = (cfg.code_rate == CodeRate::R_3_4) ? "3/4" : "1/2";

    std::cout << "\n"
              << paint(BOLD, paint(CYAN, "══════════ Параметры радиоканала ══════════")) << "\n";

    section("Спектр и OFDM");
    row("Частота дискретизации", num(sample_rate / 1e6, 2) + " МГц");
    row("LO offset", num(data.dsp.lo_offset / 1e6, 2) + " МГц");
    row("Master clock (запрос)", cfg.master_clock_rate ? num(cfg.master_clock_rate / 1e6, 6) + " МГц" : "UHD auto");
    row("Размер FFT", std::to_string(n_fft), CYAN, "поднесущих");
    row("Циклический префикс", std::to_string(cp_len) + " отсч.", CYAN, "(" + num((static_cast<double>(cp_len) / sample_rate) * 1e6, 2) + " мкс)");
    row("Шаг поднесущих", num(subcarrier_spacing_khz, 2) + " кГц");
    row("Ресурсных блоков", std::to_string(num_rbs), CYAN, "по " + std::to_string(Grid::SC_PER_RB) + " поднесущих");
    row("Активных поднесущих", std::to_string(active_sc), CYAN, "(" + num(occupied_bw_mhz, 2) + " МГц занято)");
    row("  данные", std::to_string(data_subs), GREEN);
    row("  пилоты", std::to_string(pilot_subs), YELLOW);
    row("Защитные полосы", std::to_string(guard_sc) + " подн.", CYAN, "(" + num((static_cast<double>(guard_sc) / n_fft) * 100.0, 1) + "% полосы)");

    section("Структура кадра");
    std::cout << "  " << frame_bar(total_frame_symbols, zc_symbols, header_symbols) << "\n";
    std::cout << "  " << paint(MAGENTA, "▇") << paint(DIM, " SYNC   ")
              << paint(YELLOW, "▇") << paint(DIM, " CTRL   ")
              << paint(GREEN, "▇") << paint(DIM, " DATA ") << "\n\n";
    row("OFDM-символ", std::to_string(symbol_samples) + " отсч.", CYAN, "(" + num(symbol_duration_us, 2) + " мкс)");
    row("Синхро (Zadoff-Chu)", std::to_string(zc_symbols) + " симв.", MAGENTA, "(" + num(zc_symbols * symbol_duration_us, 2) + " мкс)");
    row("PHY-заголовок", std::to_string(header_symbols) + " симв.", YELLOW, "QAM64, " + std::to_string(hdr_coded_bits) + " бит");
    row("Символы данных", std::to_string(num_ofdm_symbols) + " симв.", GREEN);
    row("Длина кадра", std::to_string(total_frame_symbols) + " симв.", CYAN, "(" + num(frame_duration_us, 2) + " мкс)");
    row("Частота кадров", num(frames_per_sec, 2) + " кадр/с");

    section("Модуляция и кодирование");
    row("Модуляция", mod_to_string(cfg.dsp.ofdm_cfg.mod), MAGENTA, "(" + std::to_string(bps) + " бит/симв.)");
    row("Скорость FEC", rate_name, MAGENTA, "puncturing " + std::to_string(data.punct_cfg.kept) + "/" + std::to_string(data.punct_cfg.period));
    row("Бит на кадр (сырых)", std::to_string(bits_per_frame));
    row("Байт после FEC", std::to_string(raw_payload_bytes));
    row("Оверхед протокола", std::to_string(overhead_bytes) + " байт", CYAN, "FrameHeader=" + std::to_string(sizeof(FrameHeader)) + " + CRC=2");
    row("MTU интерфейса", std::to_string(mtu) + " байт", GREEN);

    section("Пропускная способность");
    row("Сырой битрейт PHY", num(raw_phy_bitrate_mbps, 2) + " Мбит/с", CYAN, "в эфире");
    row("Полезный битрейт PHY", num(fec_phy_bitrate_mbps, 2) + " Мбит/с", CYAN, "после FEC");
    row("Макс. goodput (IP)", paint(BOLD, num(max_ip_goodput_mbps, 2) + " Мбит/с"), GREEN);
    row("Target для iperf3", "≤ " + num(rec_iperf_target_mbps, 1) + " Мбит/с", YELLOW);
    std::cout << "\n  " << paint(RED, "⚠ ") << paint(DIM, "при битрейте выше " + num(max_ip_goodput_mbps, 2) + " Мбит/с неизбежны потери от перегрузки") << "\n";

    std::cout << "\n"
              << paint(CYAN, "═══════════════════════════════════════════") << "\n\n";
}
