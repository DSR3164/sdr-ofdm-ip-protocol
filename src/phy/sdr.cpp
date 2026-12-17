#include "logger.hpp"
#include "phy/sdr.hpp"

#include <cmath>
#include <cstdint>
#include <stdexcept>
#include <uhd/types/device_addr.hpp>
#include <uhd/utils/log.hpp>
#include <uhd/utils/log_add.hpp>

SDR::SDR(const SDRConfig &config, std::atomic<bool> &stop_condition)
    : cond(stop_condition),
      cfg(config)
{
    scan();
    uhd::log::set_console_level(uhd::log::off);

    uhd::log::add_logger("spdlog_bridge", [](const auto &info)
                         {
        std::string msg = info.component.empty()
            ? info.message
            : fmt::format("[{}] {}", info.component, info.message);

        const std::string prefix = "[B200] ";
        if (msg.rfind(prefix, 0) == 0) {
            msg.erase(0, prefix.length());
        }
            
        if (!msg.empty() && msg.back() == '\n') {
            msg.pop_back();
        }

        if (info.verbosity == uhd::log::info) {
            if (msg.find("Asking for clock rate") != std::string::npos ||
                msg.find("Detect") != std::string::npos ||
                msg.find("Actually got clock rate") != std::string::npos ||
                msg.find("Operating over") != std::string::npos ||
                msg.find("Setting master clock rate") != std::string::npos) {
            }
            else
                return;
        }

        if (!msg.empty() && msg.back() == '\n') {
            msg.pop_back();
        }

        switch (info.verbosity) {
            case uhd::log::trace:   logs::sdr.trace(msg); break;
            case uhd::log::debug:   logs::sdr.debug(msg); break;
            case uhd::log::info:    logs::sdr.info(msg); break;
            case uhd::log::warning: logs::sdr.warn(msg); break;
            case uhd::log::error:   logs::sdr.error(msg); break;
            case uhd::log::fatal:   logs::sdr.critical(msg); break;
            default: break;
        } });
}

/*!
 * \brief Initialize SDR device and configure RX/TX streams.
 *
 * Creates a SoapySDR device using internally stored arguments (`args`),
 * applies configuration from `cfg` (sample rate, frequency, gain),
 * and initializes RX and/or TX streams in CS16 format.
 *
 * Streams are activated immediately after creation.
 *
 * \return true on success, false if device creation failed.
 */
bool SDR::init() try
{
    if (cond.load())
        return false;

    auto device_args = args;
    if (cfg.master_clock_rate > 0)
    {
        device_args["master_clock_rate"] = fmt::format("{}", cfg.master_clock_rate);
        logs::sdr.info("Requested master clock: {:.6f} MHz", cfg.master_clock_rate / 1e6);
        if (cfg.master_clock_rate > 56e6)
            logs::sdr.warn("Experimental B200 clock above the recommended 56 MHz");
    }
    usrp = uhd::usrp::multi_usrp::make(device_args);

    if (!usrp)
    {
        logs::sdr.error("Failed to create USRP");
        return false;
    }

    double useful_bw = cfg.num_rbs * 12.0 * 15e3;
    double bandwidth = 2.0 * (std::abs(cfg.lo_offset) + (useful_bw / 2.0)) * 1.15;

    uhd::tune_request_t rx_tune(cfg.rx_freq, cfg.lo_offset);
    uhd::tune_request_t tx_tune(cfg.tx_freq, cfg.lo_offset);

    // RX
    usrp->set_rx_rate(cfg.sample_rate, 0);
    usrp->set_rx_freq(rx_tune, 0);
    usrp->set_rx_gain(cfg.rx_gain, 0);
    usrp->set_rx_bandwidth(bandwidth, 0);

    // TX
    usrp->set_tx_rate(cfg.sample_rate, 0);
    usrp->set_tx_freq(tx_tune, 0);
    usrp->set_tx_gain(cfg.tx_gain, 0);
    usrp->set_tx_bandwidth(bandwidth, 0);

    const double mcr = usrp->get_master_clock_rate();
    const double rx_rate = usrp->get_rx_rate(0);
    const double tx_rate = usrp->get_tx_rate(0);
    logs::sdr.info("UHD actual MCR={:.6f} MHz RX={:.6f} MS/s TX={:.6f} MS/s",
                   mcr / 1e6, rx_rate / 1e6, tx_rate / 1e6);
    if (cfg.master_clock_rate > 0 &&
        (std::abs(mcr - cfg.master_clock_rate) > 0.5 ||
         std::abs(rx_rate - cfg.sample_rate) > 0.5 || std::abs(tx_rate - cfg.sample_rate) > 0.5))
    {
        logs::sdr.error("UHD rate mismatch, expected master clock {} Hz and samples {} Hz",
                        cfg.master_clock_rate, cfg.sample_rate);
        return false;
    }

    logs::sdr.info("RX bandwidth: {:.3f} MHz", usrp->get_rx_bandwidth(0) / 1e6);
    logs::sdr.info("TX bandwidth: {:.3f} MHz", usrp->get_tx_bandwidth(0) / 1e6);
    logs::sdr.info("SDR LO offset: {:.3f} MHz", cfg.lo_offset / 1e6);

    if (cfg.enable_rx)
    {
        uhd::stream_args_t stream_args;
        stream_args.cpu_format = "sc16";
        stream_args.otw_format = "sc16";
        stream_args.channels = { 0 };

        rxStream = usrp->get_rx_stream(stream_args);
    }

    if (cfg.enable_tx)
    {
        uhd::stream_args_t stream_args;
        stream_args.cpu_format = "sc16";
        stream_args.otw_format = "sc16";
        stream_args.channels = { 0 };

        txStream = usrp->get_tx_stream(stream_args);

        logs::sdr.info(
            "[{}] stream is active",
            fmt::format(fg(fmt::color::cyan), "TX")
        );
    }

    flags |= Flags::IS_ACTIVE;

    return true;
}
catch (const std::exception &e)
{
    logs::sdr.error("UHD initialization failed: {}", e.what());
    return false;
}

void SDR::start_rx()
{
    if (!rxStream)
        logs::sdr.critical("RX Stream init error");

    uhd::stream_cmd_t stream_cmd(uhd::stream_cmd_t::STREAM_MODE_START_CONTINUOUS);
    stream_cmd.stream_now = true;
    rxStream->issue_stream_cmd(stream_cmd);
    logs::sdr.info(
        "[{}] stream is active",
        fmt::format(fg(fmt::color::cyan), "RX")
    );
}

void SDR::stop_rx()
{
    if (!rxStream)
        return;
    uhd::stream_cmd_t cmd(uhd::stream_cmd_t::STREAM_MODE_STOP_CONTINUOUS);
    cmd.stream_now = true;
    rxStream->issue_stream_cmd(cmd);
}

/*!
 * \brief Read samples from SDR RX stream.
 *
 * Reads interleaved IQ samples (CS16) into the provided buffer.
 * The buffer must be preallocated with at least `cfg.buffer_size` elements.
 *
 * \param[out] recv Buffer for received samples.
 * \return Number of elements read, or negative value on error.
 */
int SDR::readstream(std::vector<int16_t> &recv)
{
    if (cond.load())
    {
        recv.clear();
        return 0;
    }
    if (!rxStream || cfg.buffer_size <= 0)
        logs::sdr.error("Invalid RX stream or buffer size");

    const auto requested = static_cast<size_t>(cfg.buffer_size);
    recv.resize(requested * 2);

    size_t offset = 0;
    while (offset < requested && !cond.load())
    {
        uhd::rx_metadata_t md;
        const auto received = rxStream->recv(recv.data() + 2 * offset, requested - offset, md, 0.05, true);
        if (received > requested - offset)
            logs::sdr.error("UHD returned too many RX samples");

        if (md.error_code == uhd::rx_metadata_t::ERROR_CODE_NONE || md.error_code == uhd::rx_metadata_t::ERROR_CODE_TIMEOUT)
        {
            offset += received;
            if (received == 0 || md.error_code == uhd::rx_metadata_t::ERROR_CODE_TIMEOUT)
                break;
            continue;
        }

        recv.clear();
        if (md.error_code == uhd::rx_metadata_t::ERROR_CODE_OVERFLOW)
            return -2;
        logs::sdr.error(md.strerror());
    }

    recv.resize(offset * 2);
    return static_cast<int>(offset);
}

/*!
 * \brief Write samples to SDR TX stream.
 *
 * Sends interleaved IQ samples (CS16) from the provided buffer.
 * The buffer must contain at least `cfg.buffer_size` elements.
 *
 * \param[in] send Buffer with samples to transmit.
 * \return Number of elements written, or negative value on error.
 */
int SDR::writestream(std::vector<int16_t> &send)
{
    if (!txStream)
        logs::sdr.critical("TX Stream init error");
    if (send.size() % 2 != 0 || send.size() / 2 > static_cast<size_t>(std::numeric_limits<int>::max()))
        logs::sdr.error("Invalid TX I/Q buffer length");

    const size_t total = send.size() / 2;
    const size_t packet_size = txStream->get_max_num_samps();
    if (packet_size == 0)
        logs::sdr.error("Invalid UHD TX packet size");

    size_t offset = 0;
    auto last_progress = std::chrono::steady_clock::now();
    while (offset < total && !cond.load())
    {
        uhd::tx_metadata_t md;
        md.start_of_burst = !tx_burst_started_;
        md.end_of_burst = false;
        md.has_time_spec = false;
        const size_t requested = std::min(packet_size, total - offset);
        const size_t sent = txStream->send(send.data() + 2 * offset, requested, md, 0.05);
        if (sent > requested)
            logs::sdr.error("UHD returned too many TX samples");
        if (sent == 0)
        {
            if (std::chrono::steady_clock::now() - last_progress >= std::chrono::milliseconds(500))
                logs::sdr.warn("TX has made no progress for 500 ms");
            continue;
        }
        tx_burst_started_ = true;
        offset += sent;
        last_progress = std::chrono::steady_clock::now();
    }
    return static_cast<int>(offset);
}

uint32_t SDR::poll_tx_events()
{
    uint32_t events = 0;
    if (!txStream)
        return events;

    for (int i = 0; i < 32; ++i)
    {
        uhd::async_metadata_t md;
        if (!txStream->recv_async_msg(md, 0.0))
            break;
        if (md.event_code != uhd::async_metadata_t::EVENT_CODE_BURST_ACK)
            events |= static_cast<std::uint32_t>(md.event_code);
    }
    return events;
}

/*!
 * \brief Deinitialize SDR device and release resources.
 *
 * Deactivates and closes RX/TX streams (if active),
 * then destroys the underlying SoapySDR device.
 *
 * Safe to call multiple times.
 *
 * \return true if deinitialization was performed, false if device was not initialized.
 */
bool SDR::deinit()
{
    if (usrp == nullptr)
        return false;

    if (rxStream)
    {
        uhd::stream_cmd_t stream_cmd(
            uhd::stream_cmd_t::STREAM_MODE_STOP_CONTINUOUS
        );

        rxStream->issue_stream_cmd(stream_cmd);

        rxStream = nullptr;
    }

    if (txStream)
    {
        txStream = nullptr;
    }

    logs::sdr.info(
        "Delete USRP: {}",
        args.to_string()
    );

    usrp.reset();

    remove_flag(Flags::IS_ACTIVE);
    remove_flag(Flags::FOUND);

    return true;
}

/*!
 * \brief Reinitialize SDR device if requested.
 *
 * If the REINIT flag is set, performs full deinitialization
 * followed by initialization and clears the flag.
 *
 * \return true if reinitialization was performed successfully,
 *         false otherwise.
 */
bool SDR::reinit()
{
    if (!has_flag(flags, Flags::REINIT))
        return false;
    if (SDR::deinit())
        if (SDR::init())
        {
            remove_flag(Flags::REINIT);
            return true;
        }
    return false;
}

void SDR::scan()
{
    auto list = uhd::device::find(uhd::device_addr_t{});

    if (!list.empty())
    {
        args = list[0];

        logs::sdr.info(
            "Found USRP: {}",
            args.to_string()
        );

        if (cfg.init_on_start)
            flags |= Flags::FOUND;
    }
}

void SDR::wait_connection()
{
    while (!has_flag(flags, Flags::FOUND))
    {
        if (connection_retries == 1)
            logs::sdr.warn("No SDR devices detected. Waiting for any available connection...");
        if (cond.load())
        {
            logs::sdr.info("Closing SDR thread");
            return;
        }
        scan();
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        connection_retries++;
    }
    connection_retries = 0;
}

bool SDR::check_connection()
{
    if (!usrp || !has_flag(flags, Flags::IS_ACTIVE))
        return false;

    auto msg = fmt::format(
        fg(fmt::color::green),
        "waiting for connection..."
    );

    logs::sdr.warn(
        "USRP seems to be disconnected, trying to find it"
    );

    auto found = uhd::device::find(args);

    if (found.empty())
    {
        if (cfg.exit_on_error)
        {
            msg = fmt::format(
                fg(fmt::color::red),
                "closing application"
            );

            logs::sdr.critical(
                "USRP was disconnected, {}",
                msg
            );

            return false;
        }

        if (deinit())
        {
            logs::sdr.critical(
                "USRP was disconnected, {}",
                msg
            );

            wait_connection();

            if (!init())
                return false;
        }
    }

    return true;
}

/*!
 * \brief Add driver-specific arguments to SoapySDR configuration.
 *
 * Modifies internal `args` with parameters required by the driver
 * (e.g. direct buffer mode, timestamping, loopback).
 * Also sets stream flags and timeout.
 *
 * \return Always returns 0.
 */
int SDR::add_args()
{
    timeout = 0.4;
    time_delay_ns = 2e6;

    return 0;
}

/*!
 * \brief Apply runtime configuration changes to SDR device.
 *
 * Applies pending configuration updates based on internal flags:
 * - frequency (TX/RX)
 * - bandwidth (TX/RX)
 * - gain (TX/RX)
 * - sample rate
 *
 * After applying each parameter, the corresponding flag is cleared.
 *
 * Does nothing if device is not initialized.
 */
void SDR::apply_runtime()
{
    if (!usrp)
        return;

    if ((flags & Flags::APPLY_FREQUENCY) != Flags::None)
    {
        usrp->set_tx_freq(cfg.tx_freq, 0);
        usrp->set_rx_freq(cfg.rx_freq, 0);

        remove_flag(Flags::APPLY_FREQUENCY);
    }

    if ((flags & Flags::APPLY_BANDWIDTH) != Flags::None)
    {
        usrp->set_tx_bandwidth(cfg.tx_bandwidth, 0);
        usrp->set_rx_bandwidth(cfg.rx_bandwidth, 0);

        remove_flag(Flags::APPLY_BANDWIDTH);
    }

    if ((flags & Flags::APPLY_GAIN) != Flags::None)
    {
        usrp->set_tx_gain(cfg.tx_gain, 0);
        usrp->set_rx_gain(cfg.rx_gain, 0);

        remove_flag(Flags::APPLY_GAIN);
    }

    if ((flags & Flags::APPLY_SAMPLE_RATE) != Flags::None)
    {
        usrp->set_rx_rate(cfg.sample_rate, 0);
        usrp->set_tx_rate(cfg.sample_rate, 0);

        remove_flag(Flags::APPLY_SAMPLE_RATE);
    }
}
