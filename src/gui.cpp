#include "cli.hpp"
#include "gui/app.hpp"
#include "bridges.hpp"

#include <functional>
#include <string>
#include <thread>
#include <vector>

extern std::atomic_bool quit;

int main(int argc, char *argv[])
{
    std::vector<std::string> all_sockets;
    found_sockets(all_sockets);
    Buffers bufs(1920 * 2);
    socketData sock(false);

    DSP dsp_config;
    std::optional<CliConfig> cfg;
    try
    {
        cfg = parse_cli(argc, argv);
    }
    catch (const std::exception &e)
    {
        logs::main.error("Invalid configuration: {}", e.what());
        return 1;
    }

    if (cfg.has_value())
        dsp_config = cfg.value().dsp;

    if (getuid() != 0)
    {
        logs::main.critical("Please run with sudo or as root");
        return 0;
    }

    {
        ThreadJoiner control{ "control", std::jthread(run_control_bridge_server, std::ref(sock)), "gui" };
        ThreadJoiner gui{ "gui", std::jthread(run_gui, std::ref(bufs), std::ref(dsp_config), std::ref(all_sockets), std::ref(sock), std::ref(quit)), "gui" };
        ThreadJoiner dsp_bridge{ "dsp_bridge", std::jthread(run_dsp_bridge, std::ref(bufs), std::ref(sock)), "gui" };
        ThreadJoiner ip_brigde{ "ip_brigde", std::jthread(run_ip_brigde, std::ref(bufs), std::ref(sock)), "gui" };
        ThreadJoiner stats_bridge{ "stats_bridge", std::jthread(run_stats_bridge, std::ref(bufs), std::ref(sock)), "gui" };

        while (!quit)
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }

    logs::gui.info("All threads joined. Exiting.");
    return 0;
}
