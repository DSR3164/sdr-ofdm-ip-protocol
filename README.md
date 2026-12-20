
# SDR Wireless Tunnel

[![Language: C++20](https://img.shields.io/badge/Language-C%2B%2B20-blue.svg)](https://isocpp.org/)
[![PHY: OFDM FDD](https://img.shields.io/badge/PHY-OFDM%20FDD-purple.svg)](#phy-parameters)
![Hardware: USRP / UHD](https://img.shields.io/badge/Hardware-USRP%20%7C%20UHD-orange.svg)
[![Build: CMake](https://img.shields.io/badge/Build-CMake-red.svg)](https://cmake.org/)
[![License: MIT](https://img.shields.io/badge/License-MIT-yellow.svg)](https://opensource.org/licenses/MIT)

> An experimental SDR system that carries IP packets over the air using a custom OFDM modem.
> Research/learning project — not production software.

---

## What is this?

A proof-of-concept that turns two SDR devices into a wireless IP link.
The application reads IP packets from a Linux TUN interface, encapsulates and
encodes them, maps the resulting bits onto OFDM resource elements, transmits
baseband IQ samples through a USRP, and reconstructs the original IP packets
at the receiving node.

The project implements its own PHY and link-layer framing rather than relying
on an existing cellular stack. Its resource-grid and control-channel design
is LTE-inspired, but this is **not an LTE-compliant implementation**.

The current `uhd` branch uses **UHD** as its SDR hardware API and targets
UHD-compatible USRP devices. The hardware backend currently opens channel 0
for RX and TX.

---

## Architecture

The application is split into network, scheduling, PHY/DSP, and SDR hardware
stages. The main process starts dedicated worker threads that exchange data
through shared queues and double buffers.

The system connects Linux TUN interfaces over a radio link. It frames IP packets at the MAC layer, schedules radio resources, and uses UHD to transmit and receive I/Q samples.

```mermaid
---
config:
  block:
    padding: 18
---
block-beta
    columns 3

    TX["TX ↓"]                         space          RX["RX ↑"]
    T1("Read IP packets from TUN")      space          R5("Write IP packets to TUN")
    T2("MAC framing + TX queue")        space          R4("CRC check + IP reassembly")
    T3("RB scheduling + grid mapping") space          R3("Demodulation + FEC decoding")
    T4("OFDM: IFFT + cyclic prefix")    space          R2("Sync · CFO correction · FFT · EQ")
    T5("UHD TX: I/Q samples")          RF["RF link"]  R1("UHD RX: I/Q samples")

    T1 --> T2
    T2 --> T3
    T3 --> T4
    T4 --> T5
    T5 --> RF
    RF --> R1
    R1 --> R2
    R2 --> R3
    R3 --> R4
    R4 --> R5

    style TX fill:#1d4ed8,stroke:#1d4ed8,color:#ffffff
    style RX fill:#0f766e,stroke:#0f766e,color:#ffffff
    style RF fill:#fc5b5b,stroke:#5e1010,color:#f2f2f2
```

### Main worker threads

| Thread | Responsibility |
| ---------------- | ------------------------------------------------------ |
| `tun_tx_thread` | Reads IP packets from TUN, performs MAC framing and FEC encoding, and puts scheduled frames into the TX queue. |
| `tun_rx_thread` | Receives decoded PHY data, performs FEC decoding and MAC/IP processing, reassembles fragmented packets, and writes them to TUN. |
| `scheduler_thread` | Takes queued frames and assigns resource blocks (RBs) to their RNTIs according to the available resource elements and selected modulation. |
| `dsp_tx_thread` | Applies scheduler allocations to the resource grid, encodes control information, maps data and pilots, and generates OFDM time-domain samples. |
| `dsp_rx_thread` | Detects and synchronizes received frames, estimates carrier-frequency offset and channel response, equalizes symbols, and demodulates control/data. |
| `sdr_rx_thread` | Reads complex integer IQ samples from the UHD RX streamer and passes them to RX DSP. |
| `sdr_tx_thread` | Takes IQ sample buffers from TX DSP and sends them through the UHD TX streamer. |
| `control_bridge_thread` | Receives GUI lifecycle/control signals over ZeroMQ. |
| `gui_bridge_supervisor_thread` | Starts and stops the optional telemetry bridges while the GUI is connected. |

The SDR RX/TX streams are separate from the DSP RX/TX workers. This keeps
hardware streaming and signal processing in independent stages.

### TX path

1. The TUN worker reads an IP packet and adds the project's MAC frame header
   and CRC16. Packets that exceed the configured PHY payload size are split
   into fragments.
2. The frame is convolutionally encoded, punctured according to the selected
   code rate, and interleaved. The resulting bits are queued with an RNTI and
   a control/data flag.
3. The scheduler takes a batch from the TX queue. It estimates the required
   number of RBs from the available data REs in each OFDM symbol and the
   selected modulation, then assigns contiguous RB ranges to queued frames.
   Control frames use QPSK; data frames use the configured modulation.
4. TX DSP applies those allocations to the resource grid. It maps data and
   pilots to their resource elements, generates DCI describing each
   allocation, modulates the symbols, performs the IFFT, and adds the cyclic
   prefix.
5. The UHD TX worker streams the resulting interleaved CS16 IQ samples to the
   USRP.

### RX path

1. UHD continuously receives CS16 IQ samples and passes them to RX DSP.
2. RX DSP searches for the OFDM cyclic prefix and synchronization sequence,
   estimates coarse carrier-frequency offset, performs FFT processing,
   estimates the channel, and equalizes received symbols.
3. The receiver decodes the control information to determine the allocation
   (RNTI, RB range, symbol range, modulation, and payload bit count), then
   extracts and demodulates the corresponding data.
4. The decoded soft bits are descrambled, deinterleaved, depunctured, and
   passed to the Viterbi decoder.
5. The TUN RX worker validates the MAC frame and CRC, handles registration
   messages, reassembles fragmented IP packets, and writes complete packets
   to the TUN interface.

### User registration

The link supports a base-station (BS) role and user-equipment (UE) role.
A UE sends a JOIN control frame before sending user data. The BS handles the
request and responds with JOIN_ACK containing the assigned RNTI and IP
configuration. Data frames carry source and destination RNTIs so the BS can
associate radio resources and received traffic with registered users.

This is a lightweight project-specific registration mechanism, not cellular
network authentication or a complete standardized MAC protocol.

---

## PHY Parameters

The checked-in `config/sdr.conf` selects the following operating profile:

| Parameter | Value |
| ------------------- | ----------------------------------- |
| Waveform | OFDM |
| Sample rate | 7.68 MSPS |
| FFT size | 512 |
| Active subcarriers | 300 |
| Resource blocks | 25 (12 subcarriers per RB) |
| Subcarrier spacing | 15 kHz |
| Pilot spacing | 26 subcarriers |
| Cyclic prefix | 32 samples |
| Frame structure | 14 OFDM symbols |
| Synchronization | Zadoff-Chu sequence in the first symbol |
| Control region | Reserved symbols at the beginning of the frame |
| Data region | Remaining OFDM symbols, excluding pilots |
| Modulation | QAM64 (configurable) |
| FEC | Convolutional coding with puncturing (rate 1/2 or 3/4) |
| Duplex mode | FDD |
| FDD frequency separation | 100 MHz in the default A/B profile |
| Hardware API | UHD |

The FFT size determines the number of resource blocks supported by the
current grid implementation:

| FFT size | Resource blocks | Active subcarriers |
| -------- | --------------- | ----------------- |
| 128 | 6 | 72 |
| 256 | 15 | 180 |
| 512 | 25 | 300 |
| 1024 | 50 | 600 |
| 2048 | 100 | 1200 |

Each resource block contains 12 subcarriers. The number of usable data REs is
lower than the total number of active subcarriers because synchronization,
control information, and pilot REs occupy part of the grid.

These are software configuration values, not guaranteed RF bandwidth or
throughput figures. Actual performance depends on the selected modulation,
FEC rate, hardware, channel conditions, and host processing.

---

## Stack

| Layer | Library / technology |
| ---------------- | -------------------------- |
| Language | C++20 |
| SDR hardware | UHD (USRP) |
| Network tunnel | Linux TUN (`/dev/net/tun`) |
| DSP / FFT | FFTW3 |
| IPC / GUI bridge | ZeroMQ |
| GUI | Dear ImGui + ImPlot |
| Windowing / graphics | SDL2 + OpenGL + GLEW |
| Logging | spdlog |
| CLI options | cxxopts |
| Build system | CMake |

---

## Building

### Dependencies (Ubuntu / Debian)

Install the compiler, CMake, UHD development files/runtime tools, FFTW, and
the GUI dependencies:

```bash
sudo apt update
sudo apt install \
  build-essential \
  cmake \
  libuhd-dev \
  uhd-host \
  libfftw3-dev \
  libsdl2-dev \
  libglew-dev \
  libopengl-dev
```

Make sure the USRP is visible to UHD before starting the application. For
example, use `uhd_find_devices` to check device discovery.

### Clone and build

```bash
git clone https://github.com/DSR3164/sdr-ofdm-ip-protocol
cd sdr-ofdm-ip-protocol
cmake -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j$(nproc)
```

The build uses CMake FetchContent to download several dependencies
(ImGui, ImPlot, ZeroMQ, spdlog, and cxxopts). The first build therefore
requires an internet connection.

### Speeding up rebuilds (recommended)

The project can use `ccache` for selected third-party targets. Install it
before configuring the build:

```bash
sudo apt install ccache
ccache -M 20G
```

If you already configured the build without ccache, rerun CMake after
installing it.

---

## Configuration

The application accepts command-line options and a configuration file.
By default it looks for `../config/sdr.conf` relative to the working
directory.

Show all available options:

```bash
sudo ./soip --help
```

Print the calculated PHY parameters and exit (does not start the radio):

```bash
./soip --info
```

### Main options

| Option | Description | Default |
| ---------------- | -------------------------- | ---------------- |
| `-c, --config` | Path to configuration file | `../config/sdr.conf` |
| `-n, --node` | Node role: `A` or `B` | — |
| `-m, --modulation` | `BPSK`, `QPSK`, `QAM16`, `QAM64`, `QAM256` | `QAM64` |
| `--rate` | FEC code rate: `1/2` or `3/4` | `3/4` |
| `-r, --rx` | RX center frequency in Hz | — |
| `-t, --tx` | TX center frequency in Hz | — |
| `--rxgain` | RX gain in dB | `25` |
| `--txgain` | TX gain in dB | `45` |
| `--sample-rate` | SDR sample rate in samples/s | `7680000` |
| `--n-subcarriers` | OFDM FFT size | `512` |
| `--pilot-spacing` | Pilot spacing | `26` |
| `--n-cp` | Cyclic-prefix length in samples | `32` |
| `-i, --ip` | Local node IP address | `10.0.0.2` |
| `--log-level` | Global log level | `info` |
| `--log-sdr`, `--log-tun`, `--log-dsp`, `--log-sched`, `--log-main`, `--log-socket`, `--log-gui` | Per-component log levels | inherit global level |

When `--node` is used, the application selects the default IP address and
RX/TX frequencies for that role. Do not combine `--node` with `--rx` or
`--tx`; set the frequencies explicitly instead if you need a custom pair.

The checked-in `config/sdr.conf` is:

```ini
node = A
modulation = QAM64
rxgain = 40.0
txgain = 79.0

sample-rate = 7.68e6
n-subcarriers = 512
pilot-spacing = 26
n-cp = 32
offset = -2

log-level = info
log-main = debug
```

### Default A/B radio profile

The default node roles form an FDD pair. Each node transmits on the other
node's receive frequency:

| Node | IP address | RX frequency | TX frequency |
| ---- | ---------- | ------------ | ------------ |
| A (BS) | `10.0.0.1` | 2.200 GHz | 2.300 GHz |
| B (UE) | `10.0.0.2` | 2.300 GHz | 2.200 GHz |

The default frequency separation is 100 MHz. Make sure the selected
frequencies, gains, and bandwidth comply with your hardware and local
radio regulations.

---

## Running

Run the core application with elevated privileges because it creates and
uses a Linux TUN interface and accesses the SDR device.

**Node A (base station):**

```bash
cd build
sudo ./soip --node A
```

**Node B (user equipment):**

```bash
cd build
sudo ./soip --node B
```

Both ends must use compatible PHY settings (FFT size, sample rate, pilot
spacing, cyclic prefix, modulation, and FEC rate) and matching RF frequencies.
The two nodes must be able to receive each other's TX frequency.

**Headless mode:** the core application does not require the GUI:

```bash
sudo ./soip --node A
```

**With GUI:** start the GUI as a separate process. The core detects its
control connection and starts the telemetry bridges automatically:

```bash
sudo ./gui &
sudo ./soip --node A
```

The GUI can be started or stopped independently; it is not part of the
radio data path.

---

### Scheduler efficiency

Sequential scheduling retries older deferred PDUs first and can skip a large PDU to fit a smaller one. Each plan examines at most `number of RB + 12` candidates (including retries and oversize drops) and carries at most 12 PDUs into the next frame. Extra traffic stays in `TxQueue`; if it fills, `push_ip_packet` rejects the entire incoming IP packet. TX QUEUE reports rejected PDUs and IP packets over the selected windows, plus depth and the normal admission limit at the last snapshot. Priority traffic can exceed that limit. These losses are not scheduler drops.

On a configured two-node SDR test bench, from the repository root:

```sh
python3 scripts/test.py sched -m QAM64 --duration 30 --bitrate 20M --packet-size 1200
```

Like `speed`, this requires root, TUN, network namespaces and iperf3, and stops existing `soip` and `iperf3` processes. UDP runs from A to B (`-R`); packet size is UDP payload bytes. Only A gets `--sched-stats --log-sched info`. The runner uses `config/sdr.conf` unless overridden via `--soip-args`. It adds one second on each side of the requested interval (minimum 3 s). The report uses only complete scheduler windows inside the interval, based on the arrival of iperf3 interval reports and Linux monotonic time. Actual coverage is printed.

`SCHED_STATS` records plans, not successful Grid/UHD transmissions. Latency runs from TxQueue enqueue timestamp to allocation, including deferrals. Schedule time includes queue access and instrumentation, not Grid or TX buffer waits. `main` logs approximately once per second; a slow reader extends the current window. The last partial window is discarded.

Use `scripts/parse_sched_test.py --log-a PATH` with `--start-ns` and `--end-ns` from `sched_window.txt` to reproduce the report; omitting both includes warm-up and shutdown. Offline checks: `python3 -B -m unittest scripts/test_parse_sched_test.py`.

## GUI

The GUI is optional. It receives telemetry from the core application over
ZeroMQ and does not perform the radio processing itself.

**PHY / DSP view:**

- Received signal samples and spectrum-related data
- Equalized constellation symbols
- Cyclic-prefix correlation
- Zadoff-Chu synchronization correlation
- Resource-grid map
- PHY synchronization and packet-processing statistics

**IP / MAC view:**

- Received IP packet bytes
- MAC frame information
- Registered users, including their RNTI and IP address

---

## Status & Goals

This is an experimental implementation, not a finished product. The current
code includes a working UHD-based SDR path, OFDM synchronization and
modulation/demodulation, a resource grid and RB scheduler, project-specific
MAC framing, UE registration, and a separate optional GUI.

Areas for further work include:

- [ ] Adaptive modulation and coding based on channel quality
- [ ] More robust channel estimation and synchronization
- [ ] Improved scheduling and resource-allocation policies
- [ ] HARQ / retransmission support
- [ ] Throughput and range benchmarks across different USRP devices

Contributions, ideas, and results from your own hardware setups are welcome.

---

## License

MIT © 2026 Excalibur

<div align="center">
  <sub>Built with a custom spectrum analyzer, questionable sleep schedule, and an unreasonable amount of coffee ☕</sub>
</div>
