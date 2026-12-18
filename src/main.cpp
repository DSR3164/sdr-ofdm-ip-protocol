#include "cli.hpp"
#include "common.hpp"
#include "sockets.hpp"
#include "phy/dsp.hpp"
#include "phy/phy_layer.hpp"
#include "phy/scheduler.hpp"
#include "ip/ip_layer.hpp"
#include "ip/utils.hpp"
#include "bridges.hpp"

#include <atomic>
#include <csignal>
#include <fftw3.h>
#include <functional>
#include <thread>

extern std::atomic_bool is_gui_run;

std::atomic<bool> *stop_ptr = nullptr;
SharedData *data_ptr = nullptr;

void signal_handler(int signum)
{
    std::printf("\n");
    if (stop_ptr)
        stop_ptr->store(true);
    if (data_ptr)
        data_ptr->stop_all_buffers();
    logs::main.info("Signal {} received, stopping threads...", signum);
}

int main(int argc, char *argv[])
{
    std::optional<CliConfig> cfg;
    try
    {
        cfg = parse_cli(argc, argv);
    }
    catch (const std::exception &e)
    {
        std::cerr << "Invalid configuration: " << e.what() << '\n';
        return 1;
    }
    if (!cfg)
        return 0;
    auto config = cfg.value();

    SDRConfig radio{};
    radio.master_clock_rate = config.master_clock_rate;
    SharedData data(config.dsp, radio);
    set_cli_opts(data, config);

    data.mtu = calculate_mtu(data);
    stop_ptr = &data.stop;
    data_ptr = &data;

    if (config.show_info)
    {
        print_channel_info(config, data);
        if (stop_ptr)
            stop_ptr->store(true);
        if (data_ptr)
            data_ptr->stop_all_buffers();
        return 0;
    }

    std::signal(SIGINT, signal_handler);
    std::signal(SIGTERM, signal_handler);

    if (getuid() != 0)
    {
        logs::main.critical("Please run with sudo or as root");
        return 0;
    }

    socketData socket;

    if (!data.sdr.init())
    {
        logs::sdr.error("Initialization error");
        return 1;
    }

    ThreadJoiner tun_tx{ "tun_tx", std::jthread(run_tun_tx, std::ref(data)), "main" };
    ThreadJoiner rx_thread{ "tun_rx", std::jthread(run_tun_rx, std::ref(data)), "main" };
    ThreadJoiner sdr_rx{ "sdr_rx", std::jthread(run_sdr_rx, std::ref(data)), "main" };

    ThreadJoiner scheduler{ "scheduler", std::jthread(run_scheduler, std::ref(data)), "main" };
    ThreadJoiner sdr_tx{ "sdr_tx", std::jthread(run_sdr_tx, std::ref(data)), "main" };
    ThreadJoiner dsp_tx{ "dsp_tx", std::jthread(run_dsp_tx, std::ref(data)), "main" };
    ThreadJoiner dsp_rx{ "dsp_rx", std::jthread(run_dsp_rx, std::ref(data)), "main" };
    ThreadJoiner control{ "control", std::jthread(run_control_bridge_client, std::ref(data), std::ref(socket)), "main" };
    ThreadJoiner gui_bridge_supervisor{ "gui_bridge_supervisor", std::jthread(run_gui_bridge_supervisor, std::ref(data), std::ref(socket)), "main" };

    while (!data.stop.load())
        std::this_thread::sleep_for(std::chrono::seconds(1));

    logs::main.info("All threads joined. Exiting.");
    return 0;
}
