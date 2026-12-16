#pragma once

#include "phy/grid.hpp"
#include "phy/sdr.hpp"
#include "phy/types.hpp"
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

template <typename T>
class DoubleBuffer {
  public:
    DoubleBuffer(std::string name = "", size_t reserve_size = 1920 * 2)
        : buffer_name(std::move(name))
    {
        buff[0].resize(reserve_size);
        buff[1].resize(reserve_size);
    }
    ~DoubleBuffer() = default;

    int read(std::vector<T> &buffer, bool blocking = false)
    {
        uint8_t s = state.load(std::memory_order_acquire);
        if (blocking)
        {
            while (s == STATE_EMPTY)
            {
                state.wait(STATE_EMPTY, std::memory_order_acquire);
                s = state.load(std::memory_order_acquire);
            }
        }
        if (s == STATE_STOPPED || s == STATE_EMPTY)
            return -1;

        int ri = read_index.load(std::memory_order_relaxed);
        buffer = buff[ri];

        uint8_t expected = STATE_READY;
        if (!state.compare_exchange_strong(expected, STATE_EMPTY, std::memory_order_release))
        {
            state.notify_all();
            return -1;
        }

        state.notify_one();
        return 0;
    }

    int write(const std::vector<T> &buffer, bool blocking = false)
    {
        uint8_t s = state.load(std::memory_order_acquire);
        if (blocking)
        {
            while (s == STATE_READY)
            {
                state.wait(STATE_READY, std::memory_order_acquire);
                s = state.load(std::memory_order_acquire);
            }
        }
        if (s == STATE_STOPPED)
            return -1;

        bool was_unread = (s == STATE_READY);
        int wi = write_index.load(std::memory_order_relaxed);
        buff[wi] = buffer;
        read_index.store(wi, std::memory_order_relaxed);
        write_index.store(wi ^ 1, std::memory_order_relaxed);

        uint8_t expected = s;
        while (!state.compare_exchange_weak(expected, STATE_READY, std::memory_order_release))
        {
            if (expected == STATE_STOPPED)
            {
                state.notify_all();
                return -1;
            }
        }

        state.notify_one();
        if (was_unread && !buffer_name.empty())
            logs::main.debug("[{}] overwriting data detected", fmt::format(fmt::fg(fmt::color::red), "{}", buffer_name));
        return 0;
    }

    std::vector<T> &get_write_buffer()
    {
        int index = write_index.load(std::memory_order_relaxed);
        return buff[index];
    }

    int swap(bool blocking = false)
    {
        uint8_t s = state.load(std::memory_order_acquire);
        if (blocking)
        {
            while (s == STATE_READY)
            {
                state.wait(STATE_READY, std::memory_order_acquire);
                s = state.load(std::memory_order_acquire);
            }
        }
        if (s == STATE_STOPPED)
            return -1;

        bool was_unread = (s == STATE_READY);
        int wi = write_index.load(std::memory_order_relaxed);
        read_index.store(wi, std::memory_order_relaxed);
        write_index.store(wi ^ 1, std::memory_order_relaxed);

        uint8_t expected = s;
        while (!state.compare_exchange_weak(expected, STATE_READY, std::memory_order_release))
        {
            if (expected == STATE_STOPPED)
            {
                state.notify_all();
                return -1;
            }
        }

        state.notify_one();
        if (was_unread && !buffer_name.empty())
            logs::main.warn("[{}] overwriting data detected", buffer_name);
        return 0;
    }

    bool is_ready() const
    {
        return state.load(std::memory_order_acquire) == STATE_READY;
    }

    void notify()
    {
        state.notify_all();
    }

    void stop()
    {
        state.store(STATE_STOPPED, std::memory_order_seq_cst);
        state.notify_all();
    }
  private:
    static constexpr uint8_t STATE_EMPTY = 0;
    static constexpr uint8_t STATE_READY = 1;
    static constexpr uint8_t STATE_STOPPED = 2;

    std::vector<T> buff[2];
    std::atomic<int> write_index{ 0 };
    std::atomic<int> read_index{ 1 };
    std::atomic<uint8_t> state{ STATE_EMPTY };
    std::string buffer_name;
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
    std::atomic<uint16_t> my_rnti{ 0xFFFF };

    DSP dsp;
    Grid grid;
    SDR sdr;

    DoubleBuffer<uint8_t> ip_phy{ "data_ip_phy" };
    DoubleBuffer<float> phy_ip{ "data_phy_ip" };
    DoubleBuffer<int16_t> sdr_dsp_tx{ "data_sdr_dsp_tx" };
    DoubleBuffer<int16_t> sdr_dsp_rx{ "data_sdr_dsp_rx" };

    DoubleBuffer<Allocation> l2_l1{ "data_l2_l1" };
    TxQueue tx_queue{ 16, std::chrono::microseconds(500), 512 };

    DoubleBuffer<std::complex<float>> dsp_sockets_raw;
    DoubleBuffer<std::complex<float>> dsp_sockets_symbols;
    DoubleBuffer<std::complex<float>> channel;
    DoubleBuffer<DLChannel> grid_map;
    DoubleBuffer<double> corr;
    DoubleBuffer<double> zc;
    DoubleBuffer<uint8_t> ip_sockets_bytes;
    DoubleBuffer<uint8_t> users_sockets_bytes;

    StatsHistory<60000> history;
    StatsSnapshot snap;

    size_t mtu{ 0 };
    std::shared_ptr<TunDevice> tun;
    int tun_fd;
    std::string ip_addr;
    std::string tun_name;

    PunctConfig punct_cfg;

    void stop_all_buffers()
    {
        l2_l1.stop();
        ip_phy.stop();
        phy_ip.stop();
        sdr_dsp_tx.stop();
        sdr_dsp_rx.stop();
        dsp_sockets_raw.stop();
        dsp_sockets_symbols.stop();
        ip_sockets_bytes.stop();
        users_sockets_bytes.stop();
    }

    static SDRConfig sync_cfg(SDRConfig cfg, const DSP &dsp) noexcept
    {
        if (cfg.sample_rate != dsp.sample_rate)
        {
            cfg.sample_rate = dsp.sample_rate;
            cfg.buffer_size = static_cast<int>(cfg.sample_rate / 1e3f);
            cfg.tx_bandwidth = cfg.sample_rate;
            cfg.rx_bandwidth = cfg.sample_rate;
            cfg.num_rbs = rbs_from_fft(dsp.ofdm_cfg.n_subcarriers);
        }
        cfg.lo_offset = dsp.lo_offset;
        return cfg;
    }

    SharedData(DSP dsp, SDRConfig cfg, int /*tag*/)
        : dsp(dsp),
          grid(this->dsp),
          sdr(cfg, stop),
          dsp_sockets_raw("", cfg.buffer_size * 2),
          dsp_sockets_symbols("", cfg.buffer_size * 2)
    {
    }

    explicit SharedData(DSP dsp = DSP{}, SDRConfig cfg = SDRConfig{})
        : SharedData(dsp, sync_cfg(cfg, dsp), 0)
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
