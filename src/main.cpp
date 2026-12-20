#include "cli.hpp"
#include "common.hpp"
#include "sockets.hpp"
#include "phy/dsp.hpp"
#include "phy/phy_layer.hpp"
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

static void log_scheduler_stats(SchedulerStatsMailbox &mailbox)
{
    SchedulerStatsWindow w;
    if (!mailbox.try_read(w))
        return;

    logs::scheduler.info(
        "SCHED_STATS start_ns={} end_ns={} frames={} empty={} full={} backlog={} underfilled={} "
        "rb_total={} rb_allocated={} re_total={} re_allocated={} backlog_rb_total={} backlog_rb_allocated={} "
        "payload_bits={} allocated_bits={} dequeued={} scheduled_data={} scheduled_control={} defer_events={} dropped={} "
        "pending_begin={} pending_end={} pending_max={} pending_sum={} schedule_sum_ns={} schedule_max_ns={} "
        "latency_sum_ns={} latency_max_ns={} latency_samples={} "
        "txq_rejected_pdu={} txq_rejected_ip={} txq_depth={} txq_limit={}",
        w.start_ns, w.end_ns, w.frames, w.empty, w.full, w.backlog, w.underfilled,
        w.rb_total, w.rb_allocated, w.re_total, w.re_allocated, w.backlog_rb_total, w.backlog_rb_allocated,
        w.payload_bits, w.allocated_bits, w.dequeued, w.scheduled_data, w.scheduled_control, w.defer_events, w.dropped,
        w.pending_begin, w.pending_end, w.pending_max, w.pending_sum, w.schedule_sum_ns, w.schedule_max_ns,
        w.latency_sum_ns, w.latency_max_ns, w.latency_samples,
        w.queue.rejected_pdu, w.queue.rejected_ip, w.queue.depth, w.queue.limit
    );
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

    ThreadJoiner sdr_tx{ "sdr_tx", std::jthread(run_sdr_tx, std::ref(data)), "main" };
    ThreadJoiner dsp_tx{ "dsp_tx", std::jthread(run_dsp_tx, std::ref(data)), "main" };
    ThreadJoiner dsp_rx{ "dsp_rx", std::jthread(run_dsp_rx, std::ref(data)), "main" };
    ThreadJoiner control{ "control", std::jthread(run_control_bridge_client, std::ref(data), std::ref(socket)), "main" };
    ThreadJoiner gui_bridge_supervisor{ "gui_bridge_supervisor", std::jthread(run_gui_bridge_supervisor, std::ref(data), std::ref(socket)), "main" };

    while (!data.stop.load())
    {
        if (config.sched_stats)
            log_scheduler_stats(data.sched_stats);
        std::this_thread::sleep_for(std::chrono::milliseconds(config.sched_stats ? 100 : 1000));
    }
    if (config.sched_stats)
    {
        dsp_tx.m_thread.join();
        log_scheduler_stats(data.sched_stats);
    }

    logs::main.info("All threads joined. Exiting.");
    return 0;
}
