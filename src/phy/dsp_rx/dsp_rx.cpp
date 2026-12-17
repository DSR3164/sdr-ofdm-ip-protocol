#include "logger.hpp"
#include "phy/dsp_common.hpp"
#include "phy/dsp_rx/demodulator.hpp"
#include "phy/dsp_rx/dsp_rx.hpp"
#include "phy/dsp_rx/equalizer.hpp"
#include "phy/dsp_rx/sync.hpp"
#include "phy/resource_grid.hpp"
#include "phy/scheduler.hpp"

#include <atomic>
#include <chrono>
#include <cmath>
#include <span>
#include <spdlog/fmt/bundled/color.h>
#include <spdlog/spdlog.h>
#include <thread>
#include <vector>

int run_dsp_rx(SharedData &data)
{
    logs::dsp.info("[{}] Starting", fmt::format(fmt::fg(fmt::color::cyan), "RX"));
    auto &dsp = data.dsp;
    dsp.sample_rate = data.sdr.get_sample_rate();
    auto buff_size = data.sdr.get_buffer_size();

    auto &grid = data.grid;
    FFTWPlan fft(dsp.ofdm_cfg.n_subcarriers, FFTWPlan::Forward);

    std::chrono::steady_clock::time_point start;
    std::chrono::steady_clock::time_point end;
    auto clock = std::chrono::steady_clock::now();
    const bool is_bs = data.ip_addr.ends_with(".1");
    uint16_t rnti = is_bs ? 0 : 0xFFFF;

    std::chrono::nanoseconds duration{};

    const int N = grid.n_fft();
    const int CP = grid.cp_len();
    const int boundary = buff_size + CP;

    float zc_energy = 0.0f;
    std::vector<int16_t> temp_a(buff_size * 2, 0);
    std::vector<int16_t> temp_b(buff_size * 2, 0);

    std::vector<std::complex<float>> raw_a(buff_size);
    std::vector<std::complex<float>> raw_b(buff_size);
    std::vector<std::complex<float>> header_symbols_raw(N);
    std::vector<std::complex<float>> header_symbols_equalized(N);
    std::vector<std::complex<float>> current_symbol(N);
    std::vector<std::vector<std::complex<float>>> symbols(grid.num_symbols());

    std::vector<std::complex<float>> for_processing;
    std::vector<std::complex<float>> equalized;
    equalized.reserve(buff_size * 2);
    for_processing.reserve(buff_size * 2);

    std::vector<std::complex<float>> zadoff_chu = grid.ofdm_zadoff_chu_symbol();
    const int zc_len = static_cast<int>(zadoff_chu.size());

    std::vector<std::complex<float>> channel_1sym;
    const float *zptr = reinterpret_cast<const float *>(zadoff_chu.data());
    for (size_t n = 0; n < zadoff_chu.size() * 2; ++n)
        zc_energy += zptr[n] * zptr[n];

    ZCCorrFFT zc_corr_fft(buff_size * 2, zadoff_chu, grid.n_fft(), grid.zc_len() / 2);

    auto convert = [](const std::vector<int16_t> &src, std::vector<std::complex<float>> &dst)
    {
        size_t n = src.size() / 2;
        dst.resize(n);
        const int16_t *p = src.data();
        for (size_t i = 0; i < n; ++i, p += 2)
            dst[i] = { static_cast<float>(p[0]), static_cast<float>(p[1]) };
    };

    auto skip = [&]()
    {
        std::swap(raw_a, raw_b);
    };

    while (!has_flag(data.sdr.get_flags(), Flags::IS_ACTIVE))
        std::this_thread::sleep_for(std::chrono::milliseconds(100));

    while (!data.stop.load())
    {
        data.sdr_dsp_rx.read(temp_b, true);
        convert(temp_b, raw_b);

        for_processing.clear();
        for_processing.insert(for_processing.end(), raw_a.begin(), raw_a.end());
        for_processing.insert(for_processing.end(), raw_b.begin(), raw_b.end());
        const bool gui = data.is_gui_run.load(std::memory_order_relaxed);
        if (gui && !data.dsp_sockets_raw.is_ready())
            data.dsp_sockets_raw.write(for_processing);

        std::atomic_signal_fence(std::memory_order_seq_cst);
        start = std::chrono::steady_clock::now();
        std::atomic_signal_fence(std::memory_order_seq_cst);

        int zc_idx = zc_corr_fft.find_peak(for_processing, 0.3f, CP);
        if (zc_idx < 0 || zc_idx >= boundary)
        {
            skip();
            continue;
        }

        const int fine_cp = refine_cp_corr(for_processing, N, CP, zc_idx, CP * 1.5);
        if (fine_cp >= 0)
            zc_idx = fine_cp + CP;

        const int first = zc_idx + zc_len + CP + dsp.offset;
        const size_t length = (grid.num_symbols() - 1) * (N + CP) - CP;
        if (zc_idx >= boundary || first < 0 || first + length > for_processing.size())
        {
            skip();
            continue;
        }

        data.snap.cp_found = fine_cp >= 0;
        data.snap.zc_found = true;
        data.snap.cp_pos = fine_cp >= 0 ? fine_cp + CP : -1;
        data.snap.zc_pos = zc_idx;
        if (gui && !data.corr.is_ready())
        {
            data.corr.get_write_buffer().assign(buff_size * 2, 1.0);
            data.corr.swap();
        }
        if (gui && !data.zc.is_ready())
        {
            zc_corr_fft.interpolate_metrics(data.zc.get_write_buffer(), buff_size * 2);
            data.zc.swap();
        }

        dsp.max_index = zc_idx;

        double epsilon = cfo_est(for_processing, zc_idx, 5, grid, 0.0);
        data.snap.cfo = epsilon * data.sdr.get_sample_rate() / tau;

        if (std::abs(epsilon) > 1e-4)
            correct_cfo(std::span(for_processing).subspan(first, length), first, epsilon);

        int next = first;

        for (size_t i = 0; i < static_cast<size_t>(N); ++i)
        {
            fft.in[i][0] = std::real(for_processing[next + i]);
            fft.in[i][1] = std::imag(for_processing[next + i]);
        }
        fftwf_execute(fft.plan);
        for (size_t i = 0; i < static_cast<size_t>(N); ++i)
            header_symbols_raw[i] = std::complex<float>(fft.out[i][0], fft.out[i][1]);

        ofdm_equalize(1, header_symbols_raw, header_symbols_equalized, grid, Modulation::QPSK, channel_1sym);
        const bool publish_channel = gui && !data.channel.is_ready();
        auto &channel = data.channel.get_write_buffer();
        if (publish_channel)
        {
            channel.assign(N * grid.num_symbols(), {});
            std::copy(channel_1sym.begin(), channel_1sym.end(), channel.begin());
        }

        const uint16_t new_rnti = is_bs ? 0 : data.my_rnti.load();
        if (new_rnti != rnti)
        {
            rnti = new_rnti;
            logs::dsp.info("RNTI set to {}", rnti);
        }

        size_t data_sc = grid.data_subcarriers().size();
        auto ctrl_symbols = std::span(header_symbols_equalized).first(data_sc);
        auto dci_candidate = grid.decode_dci(ctrl_symbols, rnti);
        if (dci_candidate.empty())
        {
            logs::dsp.trace("No decoded DCI");
            skip();
            continue;
        }

        for (auto &symbol : symbols)
            symbol.clear();
        auto &packets = data.phy_ip.get_write_buffer();
        packets.resize(dci_candidate.size());
        size_t count = 0;
        for (const auto &dci : dci_candidate)
        {
            auto [rb_start, rb_count] = decode_riv(grid.num_rbs(), dci.riv);
            auto [sym_start, sym_count] = decode_sliv(dci.sliv);

            logs::dsp.trace("Decoded DCI      RNTI = {}, {}", dci.rnti, mod_to_string(dci.mod));
            logs::dsp.trace("Get data on sym start = {},  sym count = {}", sym_start, sym_count);
            logs::dsp.trace("             RB start = {},   RB count = {}", rb_start, rb_count);
            logs::dsp.trace("                 bits = {}", dci.bits);

            equalized.clear();
            for (size_t symbol = sym_start; symbol < sym_start + sym_count; ++symbol)
            {
                auto &values = symbols[symbol];
                if (values.empty())
                {
                    const size_t offset = first + (symbol - 1) * (N + CP);
                    for (size_t i = 0; i < static_cast<size_t>(N); ++i)
                    {
                        fft.in[i][0] = std::real(for_processing[offset + i]);
                        fft.in[i][1] = std::imag(for_processing[offset + i]);
                    }
                    fftwf_execute(fft.plan);
                    for (size_t i = 0; i < static_cast<size_t>(N); ++i)
                        current_symbol[i] = std::complex<float>(fft.out[i][0], fft.out[i][1]);

                    ofdm_equalize(symbol, current_symbol, values, grid, dci.mod, channel_1sym);
                    if (publish_channel)
                        std::copy(channel_1sym.begin(), channel_1sym.end(), channel.begin() + symbol * N);
                }
                auto slice = grid.rb_slice(values, rb_start, rb_count);
                equalized.insert(equalized.end(), slice.begin(), slice.end());
            }

            if (dci.bits > equalized.size() * get_bits_per_symbol(dci.mod))
                continue;
            auto &llr = packets[count++];
            demodulate_unweighted(dci.mod, equalized, llr);
            if (gui && !data.dsp_sockets_symbols.is_ready())
                data.dsp_sockets_symbols.write(std::move(equalized));
            llr.resize(dci.bits);
            descramble_llr(llr);
        }
        if (publish_channel)
            data.channel.swap();
        packets.resize(count);
        if (count)
            data.phy_ip.swap();

        std::atomic_signal_fence(std::memory_order_seq_cst);
        end = std::chrono::steady_clock::now();
        std::atomic_signal_fence(std::memory_order_seq_cst);
        duration = std::chrono::duration_cast<std::chrono::nanoseconds>(end - start);

        if ((std::chrono::steady_clock::now().time_since_epoch().count() - clock.time_since_epoch().count()) > 1e9)
        {
            clock = std::chrono::steady_clock::now();
            StatsSnapshot log;
            data.history.get_last(log);
            auto hist = data.history.get_summary();

            logs::dsp.debug(
                "Stats: ZC_idx: {} CFO: {:.0f} ZC_!F: {} TIME: {:.2f}us",
                data.snap.zc_pos, data.snap.cfo,
                hist.zc_not_found, hist.mean_time_us
            );
            logs::tun.debug(
                "{}: {:.4f}%, packets found: {}, packets lost: {}", fmt::format(fg(fmt::color::red), "PL"),
                hist.packet_loss, hist.packet_found, hist.packet_lost
            );
        }
        data.snap.processing_time_us = duration.count() / 1e3;
        std::swap(raw_a, raw_b);
    }
    logs::dsp.info("Closing DSP thread");
    return 0;
}
