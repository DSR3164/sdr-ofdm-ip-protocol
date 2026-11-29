#pragma once

#include "phy/sdr.hpp"
#include "ip/fec_codec.hpp"
#include "ip/tun_layer.hpp"
#include "ip/tx_queue.hpp"

#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <string>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#include <utility>
#include <vector>

enum class Modulation
{
    BPSK,
    QPSK,
    QAM16,
    QAM64,
    QAM256,
};
using M = Modulation;

inline const std::string mod_to_string(Modulation mod)
{
    switch (mod)
    {
    case Modulation::BPSK:
        return "BPSK";
    case Modulation::QPSK:
        return "QPSK";
    case Modulation::QAM16:
        return "QAM16";
    case Modulation::QAM64:
        return "QAM64";
    case Modulation::QAM256:
        return "QAM256";
    default:
        return "ERROR";
    }
}

inline int pin_to_core(int core_id = -1)
{
    static const long num_cores = []()
    {
        long n = sysconf(_SC_NPROCESSORS_ONLN);
        return (n > 0) ? n : 1;
    }();

    static std::mutex mtx;
    static std::vector<bool> local_used(num_cores, false);
    static int lock_fd = open("/tmp/soip_cores.lock", O_RDWR | O_CREAT | O_CLOEXEC, 0666);

    if (core_id >= num_cores || core_id >= CPU_SETSIZE)
    {
        logs::main.critical("Invalid core_id {} (max {})", core_id, num_cores - 1);
        return -1;
    }

    if (core_id < 0)
    {
        std::lock_guard<std::mutex> lock(mtx);

        auto try_acquire = [&](long idx) -> bool
        {
            if (local_used[idx])
                return false;
            if (lock_fd >= 0)
            {
                struct flock fl{};
                fl.l_type = F_WRLCK;
                fl.l_whence = SEEK_SET;
                fl.l_start = idx;
                fl.l_len = 1;
                if (fcntl(lock_fd, F_SETLK, &fl) != 0)
                {
                    return false;
                }
            }
            local_used[idx] = true;
            return true;
        };

        // Сначала чётные, затем нечётные
        for (int pass = 0; pass < 2 && core_id < 0; ++pass)
        {
            for (long i = pass; i < num_cores; i += 2)
            {
                if (try_acquire(i))
                {
                    core_id = static_cast<int>(i);
                    break;
                }
            }
        }

        if (core_id < 0)
        {
            core_id = static_cast<int>(getpid() % num_cores);
        }
    }

    cpu_set_t cpuset;
    CPU_ZERO(&cpuset);
    CPU_SET(core_id, &cpuset);

    if (pthread_setaffinity_np(pthread_self(), sizeof(cpu_set_t), &cpuset) != 0)
    {
        logs::main.critical("Pin to core {} error", core_id);
        return -1;
    }

    logs::main.info("Pin to core {}", core_id);
    return core_id;
}

struct DSP {
    float cfo = 0.0f;
    int max_index = 0;
    int offset = -2;
    float sample_rate = 7.68e6f;
    struct OFDMConfig {
        Modulation mod = Modulation::QAM16;
        size_t n_subcarriers = 512;
        size_t pilot_spacing = 19;
        size_t n_cp = 32;
    } ofdm_cfg;
};

enum class DLChannel : uint8_t
{
    EMPTY_DATA = 0,
    EMPTY_CTRL,
    PILOT,
    GUARD,
    DATA,
    CTRL,
    SS
};

struct Allocation {
    uint16_t rnti = 0;
    size_t rb_start = 0;
    size_t rb_count = 0;
    size_t sym_start = 0;
    size_t sym_count = 0;
    Modulation mod = M::BPSK;
    DLChannel channel = DLChannel::DATA;

    std::vector<uint8_t> data_bits;
};

template <typename T>
class DoubleBuffer {
  public:
    DoubleBuffer(size_t reserve_size = 1920 * 2)
    {
        buff[0].resize(reserve_size);
        buff[1].resize(reserve_size);
    }
    ~DoubleBuffer() = default;

    int read(std::vector<T> &buffer, bool blocking = false)
    {
        if (blocking)
        {
            while (!ready.load(std::memory_order_acquire) && !stopped.load(std::memory_order_acquire))
                ready.wait(false, std::memory_order_acquire);
            if (stopped.load())
                return -1;
        }
        else if (!ready.load(std::memory_order_acquire))
            return -1;
        int ri = read_index.load(std::memory_order_relaxed);
        buffer = buff[ri];
        ready.store(false, std::memory_order_release);
        if (blocking)
            ready.notify_one();
        return 0;
    }
    int write(std::vector<T> &buffer, bool blocking = false)
    {
        if (blocking)
        {
            while (ready.load(std::memory_order_acquire) && !stopped.load(std::memory_order_acquire))
                ready.wait(true, std::memory_order_acquire);
            if (stopped.load())
                return -1;
        }
        int wi = write_index.load(std::memory_order_relaxed);
        buff[wi] = buffer;
        read_index.store(wi, std::memory_order_relaxed);
        write_index.store(wi ^ 1, std::memory_order_relaxed);
        ready.store(true, std::memory_order_release);
        if (blocking)
            ready.notify_one();
        return 0;
    }
    std::vector<T> &get_write_buffer()
    {
        int index = write_index.load(std::memory_order_relaxed);
        return buff[index];
    }
    int swap(bool blocking = false)
    {
        if (blocking)
        {
            while (ready.load(std::memory_order_acquire) && !stopped.load(std::memory_order_acquire))
                ready.wait(true, std::memory_order_acquire);
            if (stopped.load())
                return -1;
        }
        int wi = write_index.load(std::memory_order_relaxed);
        read_index.store(wi, std::memory_order_relaxed);
        write_index.store(wi ^ 1, std::memory_order_relaxed);
        ready.store(true, std::memory_order_release);
        if (blocking)
            ready.notify_one();
        return 0;
    }
    bool is_ready() const
    {
        return ready.load(std::memory_order_relaxed);
    }
    void stop()
    {
        stopped.store(true, std::memory_order_seq_cst);
        ready.store(false);
        ready.notify_all();
        ready.store(true);
        ready.notify_all();
    }
  private:
    std::vector<T> buff[2];
    std::atomic<int> write_index{ 0 };
    std::atomic<int> read_index{ 1 };
    std::atomic<bool> ready{ false };
    std::atomic<bool> stopped{ false };
};

struct StatsSummary {
    uint32_t zc_not_found = 0;
    uint32_t cp_not_found = 0;
    uint32_t cfo_jumped = 0;
    uint32_t packet_found = 0;
    uint32_t packet_lost = 0;
    float packet_loss = 0;
    float mean_time_us = 0.0f;
};

struct StatsSnapshot {
    int16_t cp_pos = -1;
    int16_t zc_pos = -1;
    bool cp_found = false;
    bool zc_found = false;
    bool is_packet = false;
    bool is_previous_packet_lost = false;
    float processing_time_us = 0.0f;
    float cfo = 0.0f;

    void reset()
    {
        *this = {};
    }
};

template <size_t N>
struct StatsHistory {
    std::atomic<size_t> zc_not_found{ 0 };
    std::atomic<size_t> cp_not_found{ 0 };
    std::atomic<size_t> packet_found{ 0 };
    std::atomic<size_t> packet_lost{ 0 };

    std::array<StatsSnapshot, N> buffer;
    std::atomic<size_t> head = 0;
    std::atomic<StatsSnapshot *> latest = nullptr;

    void push(StatsSnapshot s)
    {
        if (!s.zc_found && s.cp_found)
            zc_not_found.fetch_add(1, std::memory_order_relaxed);
        if (!s.cp_found)
            cp_not_found.fetch_add(1, std::memory_order_relaxed);
        if (s.is_packet)
            packet_found.fetch_add(1, std::memory_order_relaxed);
        if (s.is_previous_packet_lost)
            packet_lost.fetch_add(1, std::memory_order_relaxed);

        size_t idx = head.fetch_add(1, std::memory_order_relaxed) % N;
        buffer[idx] = s;
        latest.store(&buffer[idx], std::memory_order_release);
    }

    bool get_last(StatsSnapshot &out)
    {
        auto *p = latest.load(std::memory_order_acquire);
        if (!p)
            return false;
        out = *p;
        return true;
    }

    StatsSummary get_summary() const
    {
        StatsSummary res;
        size_t current_head = head.load(std::memory_order_relaxed);
        size_t count = std::min(current_head, N);

        res.zc_not_found = zc_not_found.load(std::memory_order_relaxed);
        res.cp_not_found = cp_not_found.load(std::memory_order_relaxed);
        res.packet_found = packet_found.load(std::memory_order_relaxed);
        res.packet_lost = packet_lost.load(std::memory_order_relaxed);

        if (count == 0)
            return res;

        size_t start = (current_head > N) ? (current_head % N) : 0;
        for (size_t i = 0; i < count; ++i)
        {
            size_t idx = (start + i) % N;
            const auto &current = buffer[idx];
            res.mean_time_us += current.processing_time_us;
            if (i > 0)
            {
                size_t prev_idx = (start + i - 1) % N;
                const auto &prev = buffer[prev_idx];

                if (current.cp_found && prev.cp_found)
                    if (std::abs(current.cfo - prev.cfo) > 500.0f)
                        res.cfo_jumped++;
            }
        }
        if ((res.packet_lost + res.packet_found) != 0)
            res.packet_loss = (res.packet_lost * 100.0f) / (res.packet_lost + res.packet_found);
        res.mean_time_us /= count;

        return res;
    }
};

struct SharedData {
    std::atomic<bool> stop{ false };
    std::atomic<bool> is_gui_run{ false };

    SDR sdr;
    DSP dsp;

    DoubleBuffer<uint8_t> ip_phy;
    DoubleBuffer<float> phy_ip;
    DoubleBuffer<Allocation> l2_l1;

    TxQueue tx_queue{ 16, std::chrono::microseconds(500), 512 };

    DoubleBuffer<int16_t> sdr_dsp_tx;
    DoubleBuffer<int16_t> sdr_dsp_rx;

    DoubleBuffer<std::complex<float>> dsp_sockets_raw;
    DoubleBuffer<std::complex<float>> dsp_sockets_symbols;
    DoubleBuffer<DLChannel> grid;
    DoubleBuffer<double> corr;
    DoubleBuffer<double> zc;
    DoubleBuffer<uint8_t> ip_sockets_bytes;
    DoubleBuffer<uint8_t> users_sockets_bytes;

    StatsHistory<60000> history;
    StatsSnapshot snap;

    std::shared_ptr<TunDevice> tun;
    int tun_fd;
    std::string ip_addr;
    std::string tun_name;

    PunctConfig punct_cfg;

    void stop_all_buffers()
    {
        ip_phy.stop();
        phy_ip.stop();
        sdr_dsp_tx.stop();
        sdr_dsp_rx.stop();
        dsp_sockets_raw.stop();
        dsp_sockets_symbols.stop();
        ip_sockets_bytes.stop();
        users_sockets_bytes.stop();
    }

    SharedData(SDRConfig cfg = SDRConfig{})
        : sdr(cfg, stop),
          dsp_sockets_raw(cfg.buffer_size * 2),
          dsp_sockets_symbols(cfg.buffer_size * 2)
    {
    }
};

struct ThreadJoiner {
    std::string m_name;
    std::jthread m_thread;
    std::string m_log;
    ThreadJoiner(std::string name, std::jthread thread, std::string log)
        : m_name(std::move(name)),
          m_thread(std::move(thread)),
          m_log(std::move(log))
    {
    }
    ~ThreadJoiner()
    {
        if (m_log == "main")
            logs::main.info("Joining thread: {}", m_name.c_str());
        if (m_log == "gui")
            logs::gui.info("Joining thread: {}", m_name.c_str());
    }
};
