# LiteX M2SDR SoapySDR Driver

> [!Note]
> This directory contains a [SoapySDR](https://github.com/pothosware/SoapySDR) hardware driver for the **LiteX-M2SDR** board. It provides a straightforward way to discover, configure, and stream data from M2SDR devices within SoapySDR-compatible applications (GNU Radio, GQRX, etc.).

---

## Overview

The SoapySDR driver builds on the **LiteX-M2SDR** software stack, integrating with:
- **`m2sdr`** kernel driver (built on LitePCIe) for DMA-based streaming over PCIe.
- **Etherbone/LiteEth UDP** routines for remote control and UDP/VRT streaming over Ethernet.
- M2SDR board-specific controls (sample rate, frequency, gains, etc.).

The module is built once and selects PCIe or Ethernet at runtime from the device arguments.

For building and installing instructions, **refer to the main LiteX-M2SDR README** which covers the general software setup. Once you have all dependencies and environment ready, simply build this module with your usual CMake workflow.

---

## Usage

Once installed, the driver will be automatically loaded by SoapySDR. You can then:

1. **Find/Probe SoapySDR**
   ```bash
   SoapySDRUtil --find="driver=LiteXM2SDR"
   ```
   This enumerates PCIe devices and probes the default Ethernet target
   (`192.168.1.50:1234`) so a mixed PCIe/Ethernet setup can appear in one
   Soapy device list.

   To scan specific Ethernet targets during discovery, pass a semicolon-separated
   list or set the matching environment variable:
   ```bash
   SoapySDRUtil --find="driver=LiteXM2SDR,eth_ips=192.168.1.50;192.168.1.51:1234"
   LITEXM2SDR_ETH_IPS=192.168.1.50,192.168.1.51 SoapySDRUtil --find="driver=LiteXM2SDR"
   ```

   ```bash
   SoapySDRUtil --probe="driver=LiteXM2SDR"
   ```
   This probes the first discovered M2SDR board and should list the capabilities and configuration parameters.

   For an Ethernet board, pass the board IP explicitly:
   ```bash
   SoapySDRUtil --probe="driver=LiteXM2SDR,eth_ip=192.168.1.50"
   ```

   For a specific PCIe node, pass the device path explicitly:
   ```bash
   SoapySDRUtil --probe="driver=LiteXM2SDR,path=/dev/m2sdr1"
   ```

2. **Run SoapySDR Applications**
   - **GNU Radio**: Load `Soapy` blocks in GRC or run `gnuradio-companion`. Select `SoapySDR` source/sink blocks with `driver=LiteXM2SDR`.
   - **GQRX**: Configure Soapy as the input device, specifying the `LiteXM2SDR` driver if multiple Soapy devices are present.
   - **Custom Tools**: Use the standard SoapySDR C++/Python API to open the `LiteXM2SDR` device, set parameters, and read/write streams.

---

## Configuration Knobs (SoapySDR Args)

You can pass device arguments to configure the driver. These are most useful when probing or selecting the device:

- **RX AGC mode**: `rx_agc_mode=slow|fast|hybrid|mgc`
  Use `rx_agc_mode0`/`rx_agc_mode1` or `rx0_agc_mode`/`rx1_agc_mode` for per-channel defaults.
- **RX AGC pin**: `rx_agc_pin=on|off` drives the FPGA-connected AD9361 `RF_EN_AGC` pin for pin-controlled gain flows.
- **Auto bandwidth**: `auto_bandwidth=on|off` updates the AD9361 analog bandwidth when the sample rate changes.
  The derived bandwidth follows the requested sample rate and is clamped to the AD9361 `200 kHz` to `56 MHz` range. The default is `off`.
- **Device selection**: `path=/dev/m2sdr0` for PCIe, `eth_ip=192.168.1.50` for Ethernet, or `dev_id=pcie:/dev/m2sdr0` / `dev_id=eth:192.168.1.50:1234` for an explicit libm2sdr identifier.
- **Ethernet discovery**: default discovery probes `192.168.1.50:1234` after PCIe. Use `eth_ips=ip[;ip[:port]...]` or `LITEXM2SDR_ETH_IPS` to override the discovery list, and `eth_discovery=0` to disable Ethernet discovery.
- **Antenna selection**: RX uses `A_BALANCED`, TX uses `A`
  The driver intentionally exposes only the board-connected RF ports, not the full AD9361 antenna enum.
- **Per-channel antenna**: `rx_antenna0=A_BALANCED`, `rx_antenna1=A_BALANCED`, `tx_antenna0=A`, `tx_antenna1=A`
- **Bit mode**: `bitmode=8|16`
- **AD9361 1x FIR profile**: `ad9361_fir_profile=legacy|bypass|match|wide`
  - Rates above `61.44 MSPS` automatically use the wide-bandwidth data-port mode; these profiles affect the AD9361 `1x` FIR path used by that mode.
- **USB3 packing and rates above `61.44 MSPS`**
  - Without `bitmode`, USB3 uses 8-bit packing above `40 MSPS` with two channels and above `80 MSPS` with one channel, so that the stream fits the link.
  - A standard bitstream runs the rates above `61.44 MSPS` (up to `122.88 MSPS`) with one channel. The rate can be set before or after `setupStream()`: set before, it is applied when the single-channel stream is set up, and `getSampleRate()` returns it meanwhile. Two channels at such a rate are refused.
- **PCIe high-rate packing**: `bitmode=8|16`
  - Above `61.44 MSPS`, PCIe x1 capability defaults to 8-bit packing to reduce DMA bandwidth, while PCIe x2/x4 capability keeps 16-bit packing by default. Request `bitmode=8`, `bitmode=16`, or a `CS8` stream explicitly to override the default.
- **Clock source**: `clock_source=internal|external|fpga`
  - `internal` keeps the local XO path.
  - `external` selects the SI5351C `10MHz` CLKIN from the uFL connector.
  - `fpga` selects the SI5351C `10MHz` CLKIN from the FPGA `clk10` path.
    On Ethernet PTP builds that also enable `--with-eth-ptp-rfic-clock`, use
    `m2sdr_util -i 192.168.1.50 ptp-clock10-config enable on` and wait for
    the clk10 loop to lock before opening SoapySDR with `clock_source=fpga`.
  - The same sources are exposed through the standard SoapySDR clocking API
    (`listClockSources()`/`setClockSource()`/`getClockSource()`), so UHD
    applications going through SoapyUHD (e.g. srsRAN) can select and query
    the reference. Runtime switching is rejected while streams are open.
  - Reference and LO lock state are reported as sensors: the board-level
    `ref_locked` sensor follows the selected reference (SI5351 CLKIN
    presence, plus the clk10 discipline state for `fpga`), and each RX/TX
    channel reports an AD9361 `lo_locked` VCO lock-detect sensor, matching
    what srsRAN's UHD backend polls after each retune.
- **TX digital scale**: `tx_scale=0.25`
  - Multiplies CF32 TX samples before the conversion to the 12-bit samples of the RFIC, which saturates. For applications whose baseband peaks go beyond full scale and that have no back-off setting (srsUE in 5G SA mode). srsRAN Project has its own: `ru_sdr: amplitude_control: tx_gain_backoff`.
- **RF bandwidth scale**: `rf_bandwidth_scale=1.75`
  - The automatic RF bandwidth (set from the sample rate when the application does not set one) is the sample rate times this scale (default 1.0, range 0.5 to 4). With the analog filters at the sample rate, a signal that fills most of it (5G NR 10 MHz at 11.52 MSPS: 9.36 MHz) loses SNR at the edges; 1.75 doubled the PDSCH SNR measured by srsUE.
- **TX gating (TDD)**: `tx_gating=1`, optionally `tx_gating_lead_ns=20000` and `tx_gating_hold_ns=10000`
  - The transmitter of the RFIC is on only around the samples to send, instead of all the time the TX stream is active: from the lead time before a timed burst airs to the hold time after its last non-zero sample. The gateware drives the TXNRX pin and the AD9361 state machine is in FDD independent mode (pin control). For TDD, where RX and TX share one frequency: a transmitter left on between bursts airs its own noise and raises the noise floor of its own receiver by about 10 dB. Needs a gateware with the `txnrx_auto` feature; ignored otherwise.
  - So that TX is on before the samples air, they reach the RFIC through a delay of 256 sample periods in 2T2R, 512 in 1T1R. The automatic `tx_offset` includes it. An explicit `tx_offset` is the whole offset: calibrate it with `tx_gating=1`.
- **RF frequency offset (tests)**: `rf_freq_offset=HZ`, or per direction `tx_freq_offset=HZ` and `rx_freq_offset=HZ`
  - Added to every RF frequency the application sets; the application still reads back the frequency it asked for. For lab tests of software that only accepts frequencies of standard bands: with the same offset on both ends, the signal on the air moves (e.g. a 5G band n3 FDD cell moved into the 2.4 GHz ISM band, with different offsets for the downlink and the uplink since the band's duplex gap is wider than the ISM band). A warning is logged at open.
- **Reference clock trim**: `refclk_ppm=-5.75` or `refclk_ppm=stored`
  - Compensates a measured reference clock error in ppm (positive = clock runs fast) by trimming the SI5351 PLL feedback multiplier, correcting the AD9361 reference and all derived clocks (LOs and sample clocks) together with ~`2e-4ppm` resolution.
  - Useful on the internal XO to remove the CFO caused by the crystal tolerance without switching to an external reference: measure the offset on a known-good signal (`ppm = -offset_hz / carrier_hz * 1e6`) and pass it as a per-board calibration constant.
  - `refclk_ppm=stored` takes the calibration record of the board, written by `m2sdr_cal measure --store` (SPI flash first, then its file); the open fails without a record. This is the way to trim the reference from an application that only passes device arguments, such as srsRAN: `device_args = driver=LiteXM2SDR,refclk_ppm=stored`.
  - Also exposed as a runtime setting: `writeSetting("refclk_ppm", "-5.75")` retrims while streams stay open, `readSetting("refclk_ppm")` returns the applied value, and `getSettingInfo()` reports the `+-100ppm` range together with the glitch-free window of the active clock topology. Within the window (about `+87/-144ppm` on the internal XO at `38.4MHz`, `+41/-52ppm` on a `10MHz` CLKIN, with the integer `40MHz` tables pinned at the positive edge) a retrim moves only the fractional PLL field in a single I2C burst, so a periodic loop (e.g. tracking a gNB SSB) can follow reference drift without phase hits; outside it the feedback is re-centred on the target, which still lands exactly but is not glitch-free for that one update (logged).
  - `refclk_ppm_mode` selects where a `refclk_ppm` given at the open is applied: `rfic` (the default in that case) compensates the error in the AD9361, `si5351` trims the SI5351 PLL. Without `refclk_ppm` at the open the default is `si5351`, so that the run-time setting above stays available. The trim of the SI5351 PLL moves it off its nominal ratio by a small fraction, which modulates the clock at a low frequency (about `400Hz` per ppm of trim): several degrees of phase wander on a `2.4GHz` LO, and a lower EVM on OFDM signals (measured between two boards at `2478MHz`, 10 MHz OFDM, trims of `0.5` and `4.9ppm`: `2.2` degrees rms of phase wander within 1 ms, `0.5` degree with `rfic`; SNR seen by a receiver `24.5dB`, `27dB` with `rfic`). With `rfic`, the SI5351 keeps its nominal table, the AD9361 computes its LOs and its sample clock from the real frequency of its reference, and the board time advances by the real period of its clock. Limits: the other SI5351 outputs keep the reference error, the board time and the sample clock agree within about `0.01ppm` (they are exactly in step with `si5351`), and `refclk_ppm` cannot be written at run time: an application that retrims while streaming opens with `refclk_ppm_mode=si5351`.
- **Ethernet RX mode** (Ethernet devices): `eth_mode=udp|vrt`
  - `vrt` enables FPGA VRT RX streaming and Soapy RX will parse/strip VRT signal headers.
  - TX streaming remains raw-UDP only; `eth_mode=vrt` is RX-focused.
- **VRT UDP port override** (Etherbone + `eth_mode=vrt`): `vrt_port=4991`
- **LiteEth TX pacing**: `tx_pacing=rate|none`
  - `rate` is the default and submits TX UDP buffers according to the configured TX sample rate. Pacing follows the board clock (periodically re-anchored through hardware time reads) so long runs do not drift with the host oscillator.
  - `none` keeps TX submissions unpaced for link stress tests.
- **Timed TX**: `timed_tx=auto|hardware|software|off`
  - `auto` (default) engages the **hardware timed-TX gate** when the gateware advertises it (capability features CSR, read at open; PCIe, and USB3 with a gateware that carries the TX header) and falls back to `software` otherwise.
  - `hardware`: each timed `writeStream()` stamps its air-time into the per-buffer DMA header and the FPGA gate holds the buffer until board time reaches it — the timestamp you pass with `SOAPY_SDR_HAS_TIME` *is* the on-air time, deterministic to the 10 ns grid. A buffer that reaches the gate after its air-time is dropped whole (the RFIC airs zeros for it) and reported as `SOAPY_SDR_UNDERFLOW` via `readStreamStatus()`, rather than airing late. Untimed writes carry air-time `0`, which the gate passes through immediately, so continuous streaming is unaffected. Requesting `hardware` explicitly on gateware without the gate fails at `setupStream()`.
  - `software` honors `SOAPY_SDR_HAS_TIME` on `writeStream()` with a host-side timeline: gaps up to the requested timestamp are zero-filled and writes later than `tx_late_margin_ns` return `SOAPY_SDR_TIME_ERROR`.
  - `tx_lead_buffers=N` (default `0`, software mode): schedules the timeline `N` MTUs ahead of board time at activation. The hardware emits samples as soon as DMA delivers them, so any lead shifts actual emission that far **before** the requested timestamps — keep `0` for applications that need absolute TX timing (srsRAN) and already write ahead of time.
  - `tx_latency_ns=K` (default `0`, negative allowed, software mode): constant trim for the DMA/RFIC pipeline latency, calibratable with an RF/FPGA loopback.
  - `tx_late_margin_ns=M` (software mode): lateness tolerance before a timed write is rejected (default: one MTU duration).
  - `tx_strict_timing=1` (default `0`, hardware mode): for a terminal (e.g. srsUE), which must hit its UL slots within the cyclic prefix. A continuing burst is checked now and then against an on-time reference and caught up when late; with this option the reference is measured only after an early stamp that the gate held (a few hundred µs of samples dropped at activation), and every burst restart (underflow, end of burst, write too close to its time) is caught up to slightly early and stamped again, so the stream is back to its exact air-times instead of staying a fraction of a millisecond late.
  - In hardware mode the TX path is the timed TX stream of libm2sdr (`m2sdr_tx_timed_write_fn()`, see the manual, *Continuous timed TX*): the same checks are available to native applications.
- **Timed-TX calibration** (hardware mode): `tx_offset=<ns>`
  - Compensates the deterministic TX pipeline latency (gate → RFIC → antenna) so a requested air-time *X* actually airs at *X*. Unset, the driver derives a default from the active sample rate and channel layout (~43 RFIC cycles for 1T1R, ~38 for 2T2R: about 1.4 µs / 1.2 µs at 30.72 MSPS, 0.35 µs at 122.88 MSPS 1T1R).
  - The exact figure is board- and rate-specific; measure it with `scripts/timed_tx_selftest` over a TX→RX loopback (it prints the calibrated `tx_offset`) and pass that value. Note the loopback measures the tx+rx pipeline **sum**, so this calibration aligns the TX air-times to the RX timestamps — the self-consistency closed-loop applications need. Reference measurements (one board, cabled loopback, mean/std of the on-air latency): 1T1R 1358/19 ns at 30.72, 694/10 at 61.44, 373/5 at 122.88; 2T2R 1215/10 at 30.72, 627/8 at 61.44. After programming the calibrated value the residual air-time error was 3 ns mean / 8.5 ns std.
- **RX timestamp plane** (PCIe): `rx_offset=<ns>`
  - The mirror of `tx_offset`: subtracted in gateware from the RX header stamps so they refer to the antenna instead of the DMA plane. Only needed for *absolute* antenna-plane timing (TDOA, multi-board alignment against PPS/White Rabbit); TX↔RX self-consistency is already given by the loopback-calibrated `tx_offset`. Splitting the loopback sum into its TX and RX parts needs an external time reference. Default `0` keeps the historical stamping.
- **RX DMA headers** (PCIe): `rx_dma_header=1|0`
  - `1` (default) uses the FPGA per-buffer hardware timestamps for RX time reporting when the gateware supports them (probed at open; falls back to software accounting otherwise).
- **Interface delay calibration**: `calibrate_delay=1|0`
  - `0` (default) keeps the AD9361 digital-interface clock/data delays from the driver defaults, which suit most boards.
  - `1` runs the PRBS delay scan (same procedure as `m2sdr_rf --calibrate-delay`, a few seconds at open) for boards whose timing eye sits at the edge of the defaults and RX/TX capture zeros or noise otherwise. The calibrated delays are persisted in the stored AD9361 init parameters, so later RFIC re-initializations (e.g. channel-mode changes) program them again. Ignored with `bypass_init=1`.
- **Initial sample rate**: `init_samplerate=5e6`
  - Sample rate (and RF bandwidth) programmed by the RF init at open, before the application sets its own (default `30.72e6`). A lower value avoids running the RFIC at full rate when the link or the host cannot sustain it (for example over USB3 while bringing a setup up). Ignored with `bypass_init=1`.
- **Attach without RF init**: `bypass_init=1`
  - Opens the device without initializing the SI5351 and the AD9361, for example after `m2sdr_rf` configured them. The driver starts from the sample rates and LO frequencies read back from the AD9361, and later `setSampleRate()`/`setFrequency()` calls reconfigure it as usual. The AD9361 must already be out of reset (opening fails otherwise), and it is left running on close.

Example:
```bash
SoapySDRUtil --probe="driver=LiteXM2SDR,rx_agc_mode=fast,bitmode=8"
```

Example (122.88 MSPS edge-flatness A/B test):
```bash
SoapySDRUtil --probe="driver=LiteXM2SDR,bitmode=8,ad9361_fir_profile=wide"
```

Example (Etherbone control + Soapy RX over FPGA VRT):
```bash
SoapySDRUtil --probe="driver=LiteXM2SDR,eth_ip=192.168.1.50,eth_mode=vrt,vrt_port=4991"
```

Example (Ethernet PTP-disciplined FPGA 10MHz RFIC reference):
```bash
SoapySDRUtil --probe="driver=LiteXM2SDR,eth_ip=192.168.1.50,clock_source=fpga"
```

When the bitstream was built with `--with-eth --with-eth-ptp`, the Soapy driver also exposes:

- Time sources: `internal`, `ptp`
- Device sensors: `ptp_locked`, `ptp_time_locked`, `ptp_holdover`, `ptp_state`, `ptp_master_ip`, `ptp_master_clock_id`, `ptp_master_port`, `ptp_master_port_id`, `ptp_last_error_ns`

Example:
```bash
SoapySDRUtil --probe="driver=LiteXM2SDR"
```
The probe output will list the available time sources and the additional PTP sensors when Ethernet PTP support is present in the FPGA image.

For PCIe/PTM host-time synchronization, build the gateware with
`--with-pcie --pcie-lanes=1 --with-pcie-ptm` and run
`scripts/m2sdr_pcie_time_sync.py` on the host. The helper drives the M2SDR PHC
from `CLOCK_REALTIME` through `phc2sys`; Soapy then observes the same board
hardware time as the rest of the host stack.

---

## srsRAN 4G

The driver works with srsRAN 4G (srsENB/srsUE) through srsRAN's SoapySDR RF
adapter. srsRAN streams CF32, schedules every TX subframe ~4 ms ahead with
`SOAPY_SDR_HAS_TIME` on the first write of each send, and derives its TX time
from the RX timestamps — both paths are served by the hardware RX timestamps
(PCIe DMA headers / Ethernet VRT) and the software timed-TX placement.

Example `enb.conf` / `ue.conf` RF section (PCIe):

```ini
[rf]
device_name = soapy
device_args = driver=LiteXM2SDR
tx_gain = 60
rx_gain = 40
# time_adv_nsamples = auto    # increase if "L" (late) indicators appear
```

For an Ethernet board use `device_args = driver=LiteXM2SDR,eth_ip=192.168.1.50`.
PCIe is recommended for LTE: raw-UDP RX carries no hardware timestamps
(`eth_mode=vrt` does, but VRT is RX-only).

Notes:
- All LTE sample rates (1.92 / 3.84 / 5.76 / 11.52 / 15.36 / 23.04 MSPS) are
  within the supported range; the AD9361 FIR decimation is selected
  automatically.
- Do **not** pass LimeSDR-style `rxant=`/`txant=` antenna arguments: the board
  exposes `A_BALANCED` (RX) and `A` (TX) only, and unknown names make the
  driver throw at open.
- RX gain defaults to manual mode, so srsRAN's gain settings apply directly.
- Console indicators: `L`/`T` = TX timed write arrived late (raise
  `time_adv_nsamples` or check CPU load), `U` = TX underflow, `O` = RX
  overflow. They should be absent or rare in steady state.
- Keep `tx_lead_buffers=0` (the default): srsRAN's own scheduling advance
  provides the queue slack, and a non-zero lead shifts the actual emission
  ahead of the requested timestamps, breaking the DL/UL subframe alignment.

---

## Test Utilities

This repository includes several Python utilities to help test and demonstrate the capabilities of the LiteX-M2SDR SoapySDR driver:

- **test_time.py**
  Sets and reads the LiteXM2SDR hardware time (in nanoseconds). It can set the hardware time to the current time (or a specified value) and then repeatedly read and display the hardware time along with its local date/time representation.

  *Usage Example:*
  ```bash
  ./test_time.py --set now --interval 0.2 --duration 5
  ```

- **test_play.py**
  Transmits I/Q samples using the SoapySDR driver. It supports two modes:
  - **Tone Generation**: Generates and transmits a continuous tone.
  - **File Playback**: Plays back a file of raw CF32 samples, with support for looping.

  *Usage Example:*
  ```bash
  ./test_play.py --samplerate 4e6 --bandwidth 56e6 --freq 2.4e9 --att 20 --channel 0 --tone-freq 1e6 --ampl 0.8 --secs 5
  ```

- **test_record.py**
  Records I/Q samples and writes them as raw CF32 data to a file. Optionally, it can check and print timestamp information, including differences between consecutive timestamps.

  *Usage Example:*
  ```bash
  ./test_record.py --samplerate 4e6 --bandwidth 56e6 --freq 2.4e9 --gain 20 --channel 0 --secs 5 --check-ts output.bin
  ```
---

## File Structure

```
./
├── CMakeLists.txt
├── LiteXM2SDRDevice.cpp
├── LiteXM2SDRDevice.hpp
├── LiteXM2SDRRegistration.cpp
├── LiteXM2SDRStreaming.cpp
├── test_play.py
├── test_record.py
└── test_time.py
```

- **CMakeLists.txt**
  Defines the build steps and dependencies for the SoapySDR module.

- **LiteXM2SDRDevice.cpp/hpp**
  Main SoapySDR device class, providing sample rate/frequency/gain setups, device controls, etc.

- **LiteXM2SDRRegistration.cpp**
  Handles SoapySDR plugin registration and device enumeration.

- **LiteXM2SDRStreaming.cpp**
  Implements SoapySDR streaming methods (activateStream, readStream, writeStream…) with runtime dispatch between PCIe DMA and LiteEth UDP/VRT paths.

- **test_play.py, test_record.py, test_time.py**
  Python scripts to test and demonstrate transmission, recording, and hardware time functionality using the LiteXM2SDR SoapySDR driver.

---

## Notes & Tips

- **Single module**: The installed SoapySDR module handles PCIe DMA and Ethernet UDP/VRT paths. Select the transport with `path=`, `eth_ip=`, or `dev_id=`.
- **Multiple Boards**: If multiple M2SDR boards are present, SoapySDR enumerates PCIe devices and the configured Ethernet discovery targets. Specify which one to use via device arguments (e.g. `driver=LiteXM2SDR,path=/dev/m2sdr1` or `driver=LiteXM2SDR,dev_id=eth:192.168.1.50:1234`).
- **Ethernet/Etherbone**: Ethernet discovery is bounded to configured targets, not a subnet scan. Use `eth_ips=...` or `LITEXM2SDR_ETH_IPS=...` for non-default Ethernet addresses.

---

## Contributing & Feedback

We welcome feedback and contributions! If you find any issues or wish to add improvements, please open an issue or pull request on the [litex_m2sdr](https://github.com/enjoy-digital/litex_m2sdr) repository. 🤗

Enjoy your **LiteX-M2SDR** board with SoapySDR!
