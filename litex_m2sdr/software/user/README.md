# LiteX M2SDR Linux User-Space Utilities

> [!Note]
> This README describes the user-space tools provided by the **LiteX-M2SDR** project and shows examples of how to use them in typical TX/RX scenarios. The utilities rely on several libraries:

- **ad9361/**: Code adapted from the Analog Devices AD9361 driver, handling low-level RFIC configuration/registers.
- **liblitepcie/**: Part of [LitePCIe](https://github.com/enjoy-digital/litepcie), managing DMA operations and PCIe driver communication.
- **libm2sdr/**: Board-specific support for the M2SDR, integrating device configuration (SI5351, AD9361, etc.) and exposing higher-level APIs to these utilities.

The public `libm2sdr` C API is documented in `../../doc/libm2sdr/README.md` and is now the common device/streaming layer used by the user tools and the SoapySDR module. It is built as one runtime PCIe/Ethernet library, so external applications should only need to link `libm2sdr`.

---

## Overview of utilities

The user-space code is intentionally layered:

- `libm2sdr/` is the public device/RF/streaming API for host applications.
- `m2sdr_util`, `m2sdr_rf`, `m2sdr_play`, `m2sdr_record`, `m2sdr_check`, and `m2sdr_gpio` are application wrappers built on top of `libm2sdr` plus the shared CLI/header helpers in `m2sdr_cli.*` and `m2sdr_tool.*`.
- `m2sdr_fm_tx` and `m2sdr_fm_rx` are transport-independent FM helpers and are built in both PCIe and LiteEth user builds.
- `liblitepcie/` and `libliteeth/` remain transport helper source trees used under `libm2sdr` and by a few lower-level tools.
- The SoapySDR module also uses `libm2sdr`, so feature additions in the library tend to propagate to both the CLI tools and Soapy path.

New user tools should start from the shared helpers instead of adding another
local parser or DMA-header copy. Direct CSR and DMA access is still acceptable
for low-level diagnostics and performance-sensitive PCIe paths, but keep that
code behind a tool-local helper so the public command behavior remains
transport-neutral where possible.

If you want to understand or extend the host stack, start with:

- `libm2sdr/m2sdr.h` for the public API surface.
- `libm2sdr/m2sdr_device.c` for open/close, capability, and register access.
- `libm2sdr/m2sdr_stream.c` for sync streaming and metadata/header handling.
- `libm2sdr/m2sdr_rf.c` for RF configuration helpers built around the AD9361 code.

For application development, prefer starting from `../../doc/libm2sdr/example_sync_rx.c`, `../../doc/libm2sdr/example_sync_tx.c`, or the higher-level wrappers below rather than adding new direct CSR access.

## CLI conventions

The user utilities now follow a mostly shared CLI vocabulary:

- `--device <dev-id>` selects an explicit device such as `pcie:/dev/m2sdr0` or `eth:192.168.1.50:1234`.
- `-c` / `--device-num` remains the short PCIe shorthand for `/dev/m2sdrN`.
- `--ip` and `--port` remain available on Etherbone-capable tools.
- A default build can open both transports. Prefer explicit `--device`, `-c`, or `--ip` arguments in scripts so the same binary behaves the same way regardless of how it was compiled.
- Hyphenated long options are preferred: use `--sample-rate`, `--rx-freq`, `--tx-freq`, `--rx-gain`, `--tx-att`, `--refclk-freq`, etc.
- TX control uses positive attenuation values across the user tools and SoapySDR path: use `--tx-att` natively and `ATT` in SoapySDR.
- Streaming-oriented tools that support both SC16 and SC8 expose `--format sc16|sc8`. Older `--8bit` / `-8` forms are kept as compatibility aliases where applicable.
- Some tools still accept `-z` / `--zero-copy` for compatibility, but the current sync API hides transport-specific zero-copy behavior.
- On gateware builds that enable Ethernet PTP time discipline (`--with-eth --with-eth-ptp`), `m2sdr_util info` reports the current PTP lock/holdover state and `m2sdr_util --watch ptp-status` shows the live lock, identity, and counter state.
- `m2sdr_util --json ptp-status` emits machine-readable status for automation and `m2sdr_util ptp-smoke` provides a bounded pass/fail lock and error check. Use the tcpdump-backed helper script when protocol message visibility is needed.
- `m2sdr_util ptp-config` exposes the runtime servo controls (enable/holdover, thresholds, lock-loss/coarse-step deglitching, trims, gains) and can clear the board-side discipline/identity counters. The default discipline disables runtime coarse rewrites after acquisition, and near-one-second runtime coarse excursions are always ignored so LiteEth TSU second-step glitches are not copied into board time.
- Builds with `--with-eth-ptp-rfic-clock` also expose `m2sdr_util ptp-clock10-status` and `m2sdr_util ptp-clock10-config` for the optional PTP-to-FPGA-10MHz PI monitor/discipline loop used by the SI5351C FPGA clock-source path.
- The public `libm2sdr` API exposes `m2sdr_get_ptp_status()`, `m2sdr_get_ptp_discipline_config()`, `m2sdr_set_ptp_discipline_config()`, `m2sdr_clear_ptp_counters()`, plus the matching `m2sdr_get_ptp_clock10_*()` helpers when the PTP clk10 block is present.
- When Ethernet PTP actively owns the board clock, host-side absolute time writes are rejected to avoid conflicting masters.

## Layout

The top level of this directory holds the utilities; the rest is in subdirectories.

| Path | Holds |
|--------------------------|---------------------------------------------------------------------|
| `m2sdr_*.c` | The utilities, one file each |
| `libm2sdr/` | The host library, and the support code of the utilities: command line, host queue, SATA capture volumes |
| `liblitepcie/`, `libliteeth/`, `libliteusb/` | Access to the board over PCIe, Ethernet and USB3 |
| `ad9361/` | Driver of the RFIC |
| `scan_ui/` | Plot and window helpers of the graphical utilities |
| `third_party/` | `kissfft` and the `cimgui` submodule |
| `python/` | Python programs |
| `tests/` | Unit tests, run by `make core-tests` |

The support code of the utilities is part of `libm2sdr.a` only: it is neither in `libm2sdr.so` nor in the installed headers.

## Build dependencies

Core user tools build with the standard C/C++ toolchain and do not require the optional audio or GUI packages.

`m2sdr_fm_tx` and `m2sdr_fm_rx` additionally require:
- `pkg-config`
- libsndfile development headers/libraries (`libsndfile1-dev`)
- libsamplerate development headers/libraries (`libsamplerate0-dev`)

`m2sdr_scan`, `m2sdr_check` and the window of `m2sdr_analyzer` additionally require:
- `pkg-config`
- SDL2 development headers/libraries (`libsdl2-dev`)
- OpenGL development headers/libraries (`libgl1-mesa-dev`)
- libpng development headers/libraries for `m2sdr_scan` (`libpng-dev`)
- a populated `software/user/third_party/cimgui/` directory containing the pinned `cimgui` and Dear ImGui sources

On Debian/Ubuntu:
~~~~
sudo apt install pkg-config libsndfile1-dev libsamplerate0-dev libsdl2-dev libgl1-mesa-dev libpng-dev
~~~~

The RDMA (RoCEv2) streams of the Ethernet boards and `m2sdr_rdma_test` additionally require libibverbs (`libibverbs-dev`, with `rdma-core` at run time); `make RDMA=0` builds without them.

Populate the pinned `cimgui` submodule from the repository root with:
~~~~
git submodule update --init --recursive litex_m2sdr/software/user/third_party/cimgui
~~~~

In a clone made before the submodule moved to `third_party/`, run `git submodule sync` first; the old `litex_m2sdr/software/user/cimgui` directory can then be deleted.

Use `../build.py --clean` when you want a full kernel/user/Soapy rebuild.

The default user build is `INTERFACE=USE_RUNTIME` and compiles one set of
tools plus one `libm2sdr` with both LitePCIe and LiteEth support:

~~~~
make
~~~~

Use explicit device arguments to choose the transport at runtime:

~~~~
./m2sdr_util --device pcie:/dev/m2sdr0 info
./m2sdr_util --device eth:192.168.1.50:1234 info
./m2sdr_util -i 192.168.1.50 info
~~~~

`INTERFACE=USE_LITEPCIE` and `INTERFACE=USE_LITEETH` remain available when
you need to test legacy/default transport behavior, but they are no longer
required just to build PCIe or Ethernet-capable binaries.

These dependencies are only needed for optional tools. When libsndfile/libsamplerate are not available, `m2sdr_fm_tx` and `m2sdr_fm_rx` are skipped by the `Makefile`. When SDL2 is not available, or when `software/user/third_party/cimgui/` is missing, `m2sdr_scan` and `m2sdr_check` are skipped. When libpng is not available, `m2sdr_scan` is skipped. The core CLI tools, `libm2sdr`, and the SoapySDR module still build.

### m2sdr_util
General-purpose utility that provides board information, basic tests, and SPI flash operations.

**Usage**:
~~~~
m2sdr_util [options] cmd [args...]
~~~~

**Commands** include:
- **list** / **devices**
  Discover reachable PCIe and configured Ethernet boards.
- **info** / **show-info**
  Get board information (FPGA version, gateware build, etc.).
- **reg-read** / **reg-write**
  Read/write FPGA registers.
- **agc-status**
  Show the FPGA-connected `RF_EN_AGC` pin state and the RX1/RX2 low/high AGC saturation counters.
- **agc-counter** / **agc-clear**
  Configure or clear the FPGA AGC saturation counters.
- **dma-test**
  Test DMA transfers between host and FPGA.
- **scratch-test**
  Check scratch register for basic read/write.
- **clk-test**
  Measure on-board clock frequencies, including the FPGA 10 MHz clock when the loaded gateware exposes it.
- **ptp-status** / **ptp-status --json**
  Show Ethernet PTP lock, board-time discipline, learned master identity, and board-time discipline counters. The JSON form is intended for lab automation.
- **ptp-smoke**
  Run a bounded PTP pass/fail check for lock and board-time error.
- **ptp-config**
  Show or update PTP board-time discipline fields such as `enable`, `holdover`, `update-cycles`, `unlock-misses`, and `coarse-confirm`; use `ptp-config clear-counters` to reset PTP counters.
- **ptp-clock10-status** / **ptp-clock10-status --json**
  Show the optional PTP-to-FPGA-10MHz monitor/discipline state exposed by `--with-eth-ptp-rfic-clock`. The alias **ptp-rfic-clock-status** is also accepted.
- **ptp-clock10-config**
  Show or update the optional clk10 discipline fields such as `enable`, `holdover`, `invert`, `update-cycles`, `p-gain`, `i-gain`, `rate-limit`, and `lock-window-ticks`; use `ptp-clock10-config align` to realign the 1 Hz marker on the next PTP reference edge and `ptp-clock10-config clear-counters` to reset clk10 counters. The alias **ptp-rfic-clock-config** is also accepted.
- **fpga-loopback-test**
  Test host TX -> FPGA stream loopback -> host RX. This isolates the Ethernet
  or PCIe stream path from the AD9361.
- **fpga-phy-loopback-test**
  Test host TX -> FPGA AD9361 PHY data loopback -> host RX.
- **ad9361-loopback-test**
  Test host TX -> AD9361 internal digital loopback -> host RX.
- **eth-rx-rate-sweep**
  Sweep RFIC sample rates and measure LiteEth RX throughput.
- **ad9361-prbs-test**
  Test FPGA PRBS TX -> AD9361 internal loopback -> FPGA/host RX.
- **led-status**, **led-control**, **led-pulse**, **led-release**
  Inspect or override the user LED CSR block from the host side.
  `led-control` and `led-pulse` take raw bitmasks from `software/kernel/csr.h`.
- **vcxo-test**
  Test/characterize the VCXO output frequency.
- **si5351-init**, **si5351-dump**, **si5351-read**, **si5351-write**
  Initialize, dump, read, or write the SI5351 clock generator.
- **si5351-ppm-test `[CLOCK_SOURCE] [REFCLK_HZ] [SPAN_PPM] [STEP_PPM]`**
  Step the SI5351 ppm trim around 0 and report measured vs commanded ppm and LO lock. Run `m2sdr_rf` first.
- **ad9361-dump**, **ad9361-read**, **ad9361-write**
  Dump AD9361 register space for debugging.
- **ad9361-port-dump**, **ad9361-ensm-dump**
  Dump the AD9361 port configuration or ENSM state.
- **ad9361-tx-att `[DB [CH]]`**, **ad9361-rx-gain `[DB [CH [LO_MHZ]]]`**
  Show or change the TX attenuation or the manual RX gain at runtime, without
  re-initializing the RFIC, eg while a SoapySDR application is streaming (to
  emulate a fading or a lost link). CH is 1 or 2 (default both), LO_MHZ selects
  the RX gain table band (default 2400). The streaming application keeps its own
  cached gain values.
- **flash-write** / **flash-read**
  Write to/read from the on-board SPI Flash. Over Ethernet,
  `M2SDR_FLASH_LEGACY=1` selects the slower register-by-register path and
  `M2SDR_FLASH_GAP_FRAMES=N` overrides the pacing frames after each SPI start.
- **flash-reload**
  Reload the FPGA image from SPI Flash.

Example usage:
~~~~
./m2sdr_util info
./m2sdr_util dma-test
./m2sdr_util scratch-test
./m2sdr_util led-status
./m2sdr_util led-control 0x407
./m2sdr_util led-pulse 0x4
./m2sdr_util flash-read backup.bin 0x100000
~~~~

Ethernet PTP bring-up and RFIC-reference clock checks:

~~~~
make m2sdr_util
./m2sdr_util -i 192.168.1.50 info
./m2sdr_util -i 192.168.1.50 ptp-status
./m2sdr_util -i 192.168.1.50 --json ptp-status
./m2sdr_util -i 192.168.1.50 ptp-config

# Only present in gateware built with --with-eth-ptp-rfic-clock.
./m2sdr_util -i 192.168.1.50 ptp-clock10-config
./m2sdr_util -i 192.168.1.50 ptp-clock10-config enable on
./m2sdr_util -i 192.168.1.50 ptp-clock10-config align
./m2sdr_util -i 192.168.1.50 --watch ptp-clock10-status
~~~~

Use `scripts/m2sdr_ptp_check.py smoke --with-clock10` or the longer `soak`
mode from the repository root when you need tcpdump-backed validation and
JSON/CSV logs. See the Timing chapter of the manual (`doc/manual/11_timing.md`) for the full direct-cable PTP
workflow; known-good `ptp4l` configurations are in `doc/ptp/`.

Loopback diagnostics use compact progress by default and accept `--verbose` for
the detailed RF setup logs and counter table. They reset the FPGA streaming
datapath at startup/cleanup, so they can be run after Gqrx/Soapy without
inheriting stream headers, test loopbacks, PRBS TX, or 8-bit packing. For
Ethernet/baseboard testing:

~~~~
make m2sdr_util
./m2sdr_util -i 192.168.1.50 info

# Host TX -> FPGA AD9361 PHY data loopback -> host RX.
./m2sdr_util -i 192.168.1.50 \
    --duration 4 --pace=rx --sample-rate 1920000 --window 32 \
    fpga-phy-loopback-test

# Host TX -> AD9361 internal digital loopback -> host RX.
./m2sdr_util -i 192.168.1.50 \
    --duration 8 --pace=rx --sample-rate 1920000 --window 32 \
    ad9361-loopback-test

# Detailed/debug output.
./m2sdr_util -i 192.168.1.50 --verbose \
    --duration 4 --pace=rx --sample-rate 1920000 --window 32 \
    fpga-phy-loopback-test
~~~~

Example compact output:

~~~~
[> FPGA PHY loopback test:
Device      : eth:192.168.1.50:1234
Sample rate : 1920000 S/s
Duration    : 4 s
Mode        : pace=rx, window=32 buffers
Path        : host TX -> FPGA RFIC data loopback -> host RX
RX 0.12 Gbps | checked 1811 buffers | errors 0
PASS: checked 7434 buffers, 0 errors, RX 0.12 Gbps
Note: synchronized after skipping ... startup lanes; discarded 1 stale startup buffer.
~~~~

The pure FPGA stream loopback can be used as an Ethernet/PCIe stream stress
test:

~~~~
./m2sdr_util -i 192.168.1.50 \
    --duration 3 --pace=rate --sample-rate 30720000 --window 32 \
    fpga-loopback-test
~~~~

For a broader Ethernet debug flow and interpretation of LiteEth UDP counters,
see the Debugging chapter of the manual (`doc/manual/17_debugging.md`).

---

### m2sdr_rf
Tool to initialize or configure the AD936x-based RF front-end.

**Usage**:
~~~~
m2sdr_rf [options]
~~~~

**Relevant options**:
- `--sync mode` (`internal`, `external`, or `fpga`, default=`internal`)
- `--refclk-freq hz` AD9361 reference clock generated by SI5351 (typically `38400000` or `40000000`)
  With `--sync external`, the SI5351C input is an external `10MHz` CLKIN from the uFL connector. With `--sync fpga`, the SI5351C input is the FPGA-generated `clk10` path. In both cases, `--refclk-freq` remains the generated AD9361 RefClk.
- `--refclk-ppm ppm|stored` compensate a measured reference clock error (positive = clock runs fast, default=`0`); `stored` takes the calibration record of the board (see `m2sdr_cal`)
  The SI5351 PLL feedback multiplier is trimmed by the given ratio, so the AD9361 RefClk and all derived clocks (LOs and sample clocks) are corrected together with ~`2e-4ppm` resolution. Useful on the internal XO to remove the CFO caused by the crystal tolerance without switching to an external reference: measure the offset on a known-good signal (`ppm = -offset_hz / carrier_hz * 1e6`) and pass it here as a calibration constant.
  Runtime retrims (`m2sdr_set_refclk_ppm()`) move only the fractional field of the PLL feedback in a single I2C burst, so a periodic loop can track a drifting reference glitch-free, without a PLL reset and without phase hits in the samples. The glitch-free window around the nominal table depends on the clock source: about `+87/-144ppm` with the internal XO at `38.4MHz`, about `+41/-52ppm` on an external/FPGA `10MHz` CLKIN, while the integer `40MHz` tables sit on the window's positive edge (any positive trim re-centres first). Outside the window the PLL feedback is re-centred on the target: the trim still lands exactly and opens a fresh window around the new operating point, but that one update is not glitch-free (it is logged). `m2sdr_get_refclk_ppm()` and `m2sdr_get_refclk_ppm_window()` let a tracking loop read back the applied trim and plan around the window. Each trim stays relative to the nominal table, never cumulative.
- `--refclk-ppm-mode si5351|rfic` where the reference clock error is compensated (default=`si5351`)
  `rfic` leaves the SI5351 on its nominal table and compensates in the AD9361 (LOs and sample clock computed from the real frequency of the reference) and in the board time (real period of its clock). The SI5351 trim modulates the clock at a low frequency (about `400Hz` per ppm of trim), which shows as phase wander on the LOs; `rfic` avoids it. Limits: the other SI5351 outputs keep the reference error, the board time and the sample clock agree within about `0.01ppm`, and there is no runtime retrim (`m2sdr_set_refclk_ppm()` returns `M2SDR_ERR_UNSUPPORTED`).
- `--sample-rate sps` (default=`30720000`, accepts `30.72e6` or `20M`)
  Rates above `61.44e6` (up to `122.88e6`) select the wide-bandwidth mode; 2T2R at `122.88e6` needs gateware built with `--with-rfic-oversampling`.
- `--channel-layout mode` (`1t1r` or `2t2r`, default=`2t2r`)
- `--bandwidth bw` (default=`56000000`)
- `--tx-freq freq` (default=`2400000000`)
- `--rx-freq freq` (default=`2400000000`)
- `--tx-att att` (default=`20` dB, preferred positive TX attenuation)
- `--rx-gain-mode mode` set both RX gain-control modes (`manual`, `slow`, `fast`, or `hybrid`)
- `--rx-gain-mode1 mode`, `--rx-gain-mode2 mode` set per-channel RX gain-control modes
- `--rx-gain gain` force manual RX gain mode and apply the requested gain
- `--rx-gain1 gain`, `--rx-gain2 gain` same, per RX channel
- `--rx-agc-pin bool` drive the FPGA-connected AD9361 `RF_EN_AGC` pin
- `--loopback enable` (enables internal loopback path)
- `--bist-tx-tone`, `--bist-rx-tone`, `--bist-prbs` (built-in self-tests)
- `--bist-tone-freq hz` frequency of the BIST tone
- `--calibrate-delay` scan and program the FPGA<->AD9361 RX clock-data delay using PRBS, then attempt the TX delay scan
  If no valid TX window is found, the calibrated RX delay is kept and the previous TX delay is left unchanged.
- `--format sc16|sc8|bfp8` (default=`sc16`; `--8bit` is a legacy alias for `--format sc8`)

Example usage:
~~~~
./m2sdr_rf --sample-rate=30720000 \\
           --bandwidth=20000000 \\
           --tx-freq=2400000000 \\
           --rx-freq=2400000000 \\
           --tx-att=10 \\
           --rx-gain=10
~~~~

External 10MHz synchronization example:
~~~~
./m2sdr_rf --sync=external --refclk-freq=38400000
~~~~

FPGA-generated 10MHz synchronization example, for builds where the FPGA clk10
path is present and the PTP clk10 loop has already been enabled and locked:
~~~~
./m2sdr_rf --sync=fpga --refclk-freq=38400000
~~~~

Explicit FPGA<->AD9361 interface delay calibration example:
~~~~
./m2sdr_rf --calibrate-delay --sample-rate=30720000
~~~~
This calibrates RX first and then attempts TX with the calibrated RX delay kept active.
If the TX scan does not find a valid window, `m2sdr_rf` still keeps the new RX delay and leaves TX at its previous value.

---

### m2sdr_cal

Measures the error of the reference clock against cellular downlink carriers (LTE: PSS and
cyclic prefix; GSM: FCCH bursts), trims the reference and stores the result.

```bash
m2sdr_cal [options] scan [BAND...]
m2sdr_cal [options] measure SIGNAL...
m2sdr_cal [options] show
m2sdr_cal [options] clear
```

Bands (`scan`): `lte1`, `lte3`, `lte7`, `lte8`, `lte20`, `lte28`, `gsm900`, `gsm1800` and others (see `--help`), or a range `lte:START-STOP`, `gsm:START-STOP` in Hz. Without a band, the bands in use in Europe. The scan lists the carriers usable for the calibration and prints the `measure` command for them.

Signals (`measure`): `lte:FREQ` (centre of the carrier, Hz), `earfcn:N`, `gsm:FREQ` (carrier with a BCCH), `arfcn:N`.

Relevant options:
- `--duration S`, `--repeat N` (capture length and count per signal, default `0.5` and `3`)
- `--max-ppm PPM` (largest error searched, default `15`)
- `--rx-gain DB` (manual gain; default: slow AGC), `--channel N` (RX `1` or `2`)
- `--sync MODE`, `--refclk-freq HZ` (as `m2sdr_rf`)
- `--refclk-ppm PPM|stored` (`measure`: trim the reference first and report what remains, to check a value or the stored record)
- `--apply` (trim the reference by the result and measure again)
- `--store` (file `~/.config/litex_m2sdr/cal_<dna>.bin`, or `--file PATH`)
- `--store-flash` (SPI flash of the board, `--flash-offset N`, default `0x00ff0000`; asks first, `-y` to skip)
- `show --ppm` (print the stored value only)

Examples:
```bash
./m2sdr_cal scan
./m2sdr_cal scan lte20 gsm900
./m2sdr_cal measure lte:816e6 earfcn:1300 arfcn:85
./m2sdr_cal measure --apply --store earfcn:1300 arfcn:85
./m2sdr_rf --refclk-ppm stored
./m2sdr_cal measure --refclk-ppm stored earfcn:1300
```

### m2sdr_gen
Generates and streams a tone, white noise, PRBS, or basic OFDM signal directly to the FPGA’s TX path in real-time (DMA TX).
Also supports GPIO/PPS (pulse-per-second) toggling on a selected GPIO pin.

**Usage**:
~~~~
m2sdr_gen [options]
~~~~

**Relevant options**:
- `-c device_num` or `--device <dev-id>`
- `--sample-rate`
- `--signal`
- `--tone-freq`
- `--ofdm-fft-size`
- `--ofdm-cp-len`
- `--ofdm-carriers`
- `--ofdm-modulation`
- `--ofdm-seed`
- `--amplitude`
- `--zero-copy`
- `--pps-freq`
- `--gpio-pin` (0 to 3 accepted; the board has two GPIO pins, 0 = TP1 and 1 = TP2)
- `--format sc16|sc8`
- `--enable-header`

Example usage without PPS:
~~~~
./m2sdr_gen --sample-rate 30720000 --signal tone --tone-freq 1e6 --amplitude 0.5
./m2sdr_gen --sample-rate 30720000 --signal white --amplitude 0.5
./m2sdr_gen --sample-rate 30720000 --signal prbs --amplitude 0.5
./m2sdr_gen --sample-rate 30720000 --signal ofdm --ofdm-fft-size 1024 --ofdm-cp-len 128 --ofdm-carriers 800 --ofdm-modulation qpsk --amplitude 0.5
./m2sdr_gen --sample-rate 1920000 --signal qam --qam-modulation 16qam --qam-symbol-rate 120000 --qam-rolloff 0.35
~~~~

OFDM mode currently generates repeated random OFDM symbols in real time with configurable FFT size, cyclic prefix length, occupied carrier count, modulation (`qpsk` or `16qam`), and PRBS seed. It is intended as a simple waveform generator rather than a complete framed modem/PHY.

Example usage with PPS on GPIO pin 0:
~~~~
./m2sdr_gen --device pcie:/dev/m2sdr0 --sample-rate 30720000 --signal tone --tone-freq 1e6 --amplitude 0.5 --pps-freq 1.0 --gpio-pin 0
~~~~

---

### m2sdr_play
Streams an I/Q samples file to the FPGA’s TX path (DMA TX). Supports piping from stdin with filename as `-`.
This is the simplest utility to read when you want a file-backed `libm2sdr` TX example.

**Usage**:
~~~~
m2sdr_play [options] filename [loops]
~~~~
- **filename**: Binary file of I/Q samples (or `-` for stdin).
- **loops**: Number of times to loop playback (default=1).

Common playback options:
- `--format sc16|sc8`
- `--timed-start`
- `--host-buffers N`
- `--prefill N`
- `--sample-rate HZ` (older gateware only: pace the stream over Ethernet on the host clock; taken from a SigMF file when not given. With the `eth_tx_status` capability, libm2sdr paces on the TX FIFO of the board and no rate is needed)
- `--no-flow-control` (Ethernet: do not hold the stream back on the TX FIFO of the board)

SigMF input:
- `--capture-index`

`filename` can be a raw sample file, a `.sigmf-data` file, a `.sigmf-meta` file, or a SigMF basename when adjacent SigMF files exist.
For SigMF inputs, `core:dataset` is honored and resolved relative to the metadata file when needed.
M2SDR-specific SigMF datasets with `core:header_bytes=16` are also accepted and replayed with timestamps restored into TX metadata.
Use `--host-buffers` to decouple input file/pipe reads from the TX loop.
`--prefill` waits for a number of queued DMA buffers before playback starts,
which can be useful when the input source has bursty latency. This is mainly
useful for playback from stdin, slower/shared storage, or another process that
can briefly stall; it does not increase sustained throughput.

Example usage:
~~~~
./m2sdr_play --format sc16 tx_file.bin 10
./m2sdr_play --host-buffers 64 --prefill 16 tx_file.bin 1
./m2sdr_play capture.sigmf-meta 10
./m2sdr_play --capture-index 1 capture.sigmf-meta 1
./m2sdr_play --capture-index 2 framed_capture.sigmf-meta 0
~~~~

---

### m2sdr_record
Streams samples from the FPGA’s RX path back to a file on the host (DMA RX). Supports piping to stdout with filename as `-`.
This is the matching `libm2sdr` RX example, including optional timestamp/header handling.

**Usage**:
~~~~
m2sdr_record [options] filename size
~~~~
- **filename**: Destination file for captured I/Q samples (or `-` for stdout).
- **size**: Optional byte limit to capture.

Common capture options:
- `--format sc16|sc8`
- `--enable-header`
- `--strip-header`
- `--host-buffers N`

SigMF output:
- `--sigmf`
- `--sample-rate`
- `--center-freq`
- `--nchannels`
- `--description`
- `--author`
- `--hw`

SigMF annotations:
- `--annotation-label`
- `--annotation-comment`
- `--annotation-start`
- `--annotation-count`
- `--annotation-freq-low`
- `--annotation-freq-high`
- `--annotation-add`
- `--annotate-ts-jumps`
- `--ts-jump-threshold-pct`

Use `--host-buffers` to decouple RX DMA draining from host file/stdout writes.
The default queue policy blocks when the queue is full and preserves output
ordering. This is mainly useful when writing to a pipe, stdout consumer, or
storage target that can briefly stall; it does not compensate for a sink that
is continuously slower than the RX stream.

Example usage:
~~~~
./m2sdr_record --enable-header --strip-header rx_file.bin 2000000
./m2sdr_record --host-buffers 64 rx_file.bin 2000000
./m2sdr_record --sigmf --sample-rate 30720000 --center-freq 2400000000 --enable-header --strip-header capture 2000000
./m2sdr_record --sigmf --sample-rate 30720000 --annotation-label burst --annotation-comment "loopback capture" capture 2000000
./m2sdr_record --sigmf --sample-rate 30720000 --annotation-label burst-a --annotation-start 0 --annotation-count 8192 --annotation-add --annotation-label burst-b --annotation-start 16384 --annotation-count 8192 capture 2000000
./m2sdr_record --sigmf --enable-header --strip-header --annotate-ts-jumps capture 2000000
~~~~

Current SigMF support writes SigMF 1.2.6 `.sigmf-data` + `.sigmf-meta` pairs and expects stripped sample payloads when DMA headers are enabled.

---

### m2sdr_analyzer
Signal analyser on the board RX or on a recording: spectrum with markers, channel power, ACPR, occupied bandwidth, tone figures, time-domain statistics and the phase noise of a carrier. It only receives, unless `--tx-tone` is given. `--report` works without a display; the window needs SDL2 and cimgui.

**Usage**:
```bash
m2sdr_analyzer [options]                # Board RX
m2sdr_analyzer [options] --file PATH    # SigMF or raw capture
```

Relevant options:
- `--freq HZ`, `--sample-rate HZ`, `--bandwidth HZ`, `--rx-gain DB` (default: slow AGC), `--channel N`
- `--refclk-ppm PPM|stored|none` (default: the calibration record of the board when it has one)
- `--file PATH`, with `--format sc16|sc8`, `--nbits N`, `--nchannels N`, `--frame-header`, `--frame-size N`, `--capture-index N`, `--offset S` for raw files
- `--fft-len N`, `--window hann|flattop|blackman-harris|rect`, `--averages N`
- `--channel-bw HZ`, `--channel-offset HZ`, `--channel-spacing HZ` (channel power, ACPR, occupied bandwidth)
- `--ref-offset DB` (added to the levels, to read dBm at the connector)
- `--report`, `--json`, `--export-csv PATH` (one capture, no display)
- `--phase-noise` (with `--report`), `--pn-samples N`, `--pn-from HZ`, `--pn-to HZ` (phase noise of the strongest carrier, integration limits)
- `--pn-floor PATH`, `--pn-floor-save` (floor of the board, default `~/.config/litex_m2sdr/pn_floor_<dna>.csv`)
- `--tx-tone`, `--tx-att DB` (test tone of the RFIC on TX, for a cable from TX to RX; the one case where the utility transmits)
- `--demod` (with `--report`), `--modulation NAME`, `--symbol-rate HZ`, `--rolloff A`, `--pulse rrc|rc|rect`, `--demod-samples N` (PSK/QAM demodulation: EVM, MER, I/Q errors; found from the signal by default)
- `--lte` (with `--report`: LTE downlink carrier, FDD, normal cyclic prefix: cell, MIB, EVM, data blocks; sample rate 1.92, 3.84, 7.68, 15.36 or 30.72 MSPS)
- `--no-rf-init` (leave the RFIC as `m2sdr_rf` set it)
- `--view spectrum|time|statistics|phase-noise|modulation|lte` (view shown first)

Window: left click places the selected marker, the wheel zooms, a right drag moves the span, a double click shows it all. Space runs or stops, `P` puts the marker on the peak, `F` shows the full span, `R` restarts the traces.

Examples:
```bash
./m2sdr_analyzer --freq 1852.5e6 --sample-rate 7.68e6
./m2sdr_analyzer --freq 2.45e9 --report --channel-bw 1e6
./m2sdr_analyzer --file capture.sigmf-meta
./m2sdr_analyzer --freq 2449.9e6 --sample-rate 1.92e6 --view phase-noise
./m2sdr_analyzer --freq 2449.9e6 --sample-rate 1.92e6 --report --phase-noise
./m2sdr_analyzer --freq 2449.9e6 --sample-rate 1.92e6 --view modulation
./m2sdr_analyzer --file capture.sigmf-meta --report --demod
./m2sdr_analyzer --freq 1852.5e6 --sample-rate 7.68e6 --view lte
./m2sdr_analyzer --file tone.bin --nchannels 1 --sample-rate 1e6 --report --json
```

---

### m2sdr_check
Native GUI utility to inspect recorded I/Q sample files.

**Usage**:
~~~~
m2sdr_check [options] filename
~~~~

`filename` can be a raw sample file, a `.sigmf-data` file, a `.sigmf-meta` file, or a SigMF basename when adjacent SigMF files exist.
For SigMF inputs, `core:dataset` is honored and resolved relative to the metadata file when needed.
M2SDR-specific SigMF datasets with `core:header_bytes=16` are also accepted for inspection.

Inspection options:
- `--nchannels`
- `--nbits`
- `--sample-rate`
- `--format sc16|sc8`
- `--frame-header`
- `--frame-size`
- `--max-samples`

SigMF input:
- `--capture-index`

The GUI provides:
- time-domain I/Q and magnitude plots
- constellation view
- FFT spectrum view
- I/Q histograms
- DC offset / RMS / clipping / timestamp summary
- SigMF capture layout and capture details panels
- SigMF capture-boundary markers in time view
- SigMF capture-center markers in spectrum view

Example usage:
~~~~
./m2sdr_check rx_file.bin --nchannels 2 --nbits 12 --sample-rate 30720000
./m2sdr_check rx_file.bin --nchannels 2 --nbits 12 --sample-rate 30720000 --frame-header --frame-size 245760
./m2sdr_check capture.sigmf-meta
./m2sdr_check --capture-index 1 capture.sigmf-meta
~~~~

---

### m2sdr_sigmf
Small text utility to inspect SigMF metadata without opening the GUI. It also reports M2SDR SATA extension fields when present.

**Usage**:
~~~~
m2sdr_sigmf [--validate] [--strict] [--ci] <sigmf-meta|sigmf-data|basename>
~~~~

Example usage:
~~~~
./m2sdr_sigmf capture.sigmf-meta
./m2sdr_sigmf --validate capture.sigmf-meta
./m2sdr_sigmf --validate --strict --ci capture.sigmf-meta
./m2sdr_sigmf --validate --strict framed_capture.sigmf-meta
~~~~

---

### m2sdr_sata
Workflow-first tool for SATA capture, host import/export, and RF/host replay.
Named entries carry SigMF metadata by default. Raw sector operations are still
available under the `diag` namespace for validation and debugging.

The named capture area is called the SATA Capture Volume. It deliberately stays
smaller than a general file system: it records contiguous sector ranges for the
hardware streamers, keeps SigMF metadata beside each capture for interoperability,
and avoids FAT/ext complexity so validation and recovery remain straightforward.

**Usage**:
~~~~
m2sdr_sata [options] cmd [args...]
~~~~

**Commands** include:
- **info**
  Show transport, SATA link, drive, SATA Capture Volume, and host I/O status.
- **init `[--force]`**
  Initialize the SATA Capture Volume. Use `--force` to reset a non-empty volume; data sectors are not erased.
- **list**
  List named captures with size and estimated duration when metadata is available.
- **show `NAME`**
  Show sector ranges, SigMF metadata storage, and RF/sample metadata for a named capture.
- **delete `NAME`**
  Remove a named capture from the SATA Capture Volume without erasing its sectors.
- **check**
  Check capture volume names and sector overlaps.
- **capture `NAME --seconds SEC|--size BYTES [RF options]`**
  Configure RF, record RX to SATA, and add a named SATA Capture Volume entry.
- **capture-current `NAME --seconds SEC|--size BYTES [metadata overrides]`**
  Tap the active GQRX/host RX stream to SATA without retuning or interrupting it.
- **capture-start `NAME --seconds SEC|--size BYTES [RF options]`**
  Start a named RX-to-SATA capture and return immediately.
- **import `NAME FILE|SIGMF [metadata options]`**
  Import a raw file or SigMF dataset and register it.
- **export `NAME PATH [--raw]`**
  Export SigMF metadata+data by default; `--raw` writes only sample payload.
- **play `NAME [RF overrides]`**
  Replay SATA contents to the RF TX path, using stored SigMF metadata when present.
- **serve `NAME [--dst pcie|eth]`**
  Replay SATA contents through loopback to the normal host RX path for tools such as GQRX/Soapy.
- **stop `RX|TX|BOTH`**
  Reset selected SATA streamer(s).
- **diag `...`**
  Raw sector, route, pattern, header, and throughput diagnostics.

Example usage:
~~~~
./m2sdr_sata -i 192.168.1.50 info
./m2sdr_sata -i 192.168.1.50 init
./m2sdr_sata -i 192.168.1.50 --dry-run capture fm_test --seconds 2 --sample-rate 4M --format sc16 --channel-layout 1t1r --rx-freq 100M --rx-gain 20 --bandwidth 5M
./m2sdr_sata -i 192.168.1.50 capture fm_test --seconds 2 --sample-rate 4M --format sc16 --channel-layout 1t1r --rx-freq 100M --rx-gain 20 --bandwidth 5M
./m2sdr_sata -i 192.168.1.50 list
./m2sdr_sata -i 192.168.1.50 show fm_test
./m2sdr_sata -i 192.168.1.50 export fm_test /tmp/fm_test.sigmf-meta
./m2sdr_sata -i 192.168.1.50 export fm_test /tmp/fm_test.sc16 --raw
./m2sdr_sata -i 192.168.1.50 import tx_test /tmp/tx.sc16 --sample-rate 4M --format sc16 --channel-layout 1t1r --tx-freq 2400M --tx-att 20
./m2sdr_sata -i 192.168.1.50 import tx_sigmf /tmp/tx.sigmf-meta
./m2sdr_sata -i 192.168.1.50 play tx_sigmf
./m2sdr_sata -i 192.168.1.50 serve fm_test
~~~~

Ethernet+SATA builds include enough Etherbone buffering for the default
host-buffer burst size. From the repository root:
~~~~
./litex_m2sdr.py --variant=baseboard --with-eth --eth-sfp=0 --with-sata --build --load
cd litex_m2sdr/software/user
./m2sdr_sata -i 192.168.1.50 diag etherbone-bench
./m2sdr_sata -i 192.168.1.50 --pattern counter diag pattern-write 0x260000 8192
./m2sdr_sata -i 192.168.1.50 --pattern counter diag pattern-check 0x260000 8192
~~~~

See the Workflows chapter of the manual (`doc/manual/16_workflows.md`) for the complete
workflow. Known-good PCIe/Ethernet SATA validation results are in its Performance appendix
(`doc/manual/D_performance.md`).

---

### m2sdr_gpio
Provides GPIO control for the M2SDR board, including configuration, loopback mode, and CSR/DMA mode selection. This tool allows for setting output data, output enable bits, and reading back the 4-bit GPIO input. The GPIO core is 4 bits wide; only bits 0 and 1 reach a pin of the board (test points TP1 and TP2).

**Usage**:
~~~~
m2sdr_gpio [options]
~~~~

**Options**:
- `--device <dev-id>` or `--device-num N`
- `--enable`
- `--loopback`
- `--source dma|csr`
- `--output-data`
- `--output-enable`

Example usage:
~~~~
./m2sdr_gpio --device-num 0 --enable --source csr --output-data 0x2 --output-enable 0x3
~~~~

---

### m2sdr_rdma_test
Checks the RDMA (RoCEv2) sample streams of an Ethernet board built with `--with-eth-rdma`, from a host with an RDMA adapter on the link to the board. Built when libibverbs is found (`make RDMA=0` leaves it out, with the RDMA streams of `libm2sdr`).

**Usage**:
~~~~
m2sdr_rdma_test [options] loopback|rx
~~~~

**Options**:
- `-i, --ip ADDR`, `-p, --port PORT`: Etherbone address and port of the board
- `-t, --time SECONDS`
- `-r, --rate MBPS`: TX rate of `loopback` (default: not paced, on a Reliable Connection TX stream)
- `-s, --size BYTES`: TX message size of `loopback`
- `-u, --unreliable`: TX on an Unreliable Connection queue pair

Example usage:
~~~~
./m2sdr_rdma_test -i 192.168.1.50 -t 20 loopback    # Counter through the stream loopback of the FPGA
./m2sdr_rdma_test -i 192.168.1.50 -t 20 rx          # RX stream of the RFIC (configure it with m2sdr_rf)
M2SDR_ETH_RDMA=1 ./m2sdr_record --device eth:192.168.1.50 rx.bin   # The other tools, over RDMA
~~~~

See the Host links and Software chapters of the manual (`doc/manual/10_host_links.md`, `doc/manual/13_software.md`).

---

### m2sdr_fm_tx
FM modulates a WAV audio file or piped raw PCM into interleaved 16-bit I/Q samples for transmission.

**Usage**:
~~~~
m2sdr_fm_tx [options] input output
~~~~
- **input**: WAV file or `-` for stdin (use with ffmpeg for MP3/raw PCM).
- **output**: I/Q bin file or `-` for stdout.

**Options**:
- `--sample-rate` (short: `-s`, default=1000000; at least 64000 in mono and 128000 in stereo)
- `--deviation` (short: `-d`, default=75000: deviation of full-scale audio)
- `--bits` (short: `-b`, default=12)
- `--format` (values: `sc16|sc8`, default=sc16; `-8`/`--sc8` selects 8-bit I/Q samples)
- `--emphasis` (short: `-e`, values: `us|eu|none`, default=eu; `eu` is 50 us, `us` is 75 us)
- `--mode` (short: `-m`, values: `mono|stereo`, default=mono)
- `--input-channels` (short: `-i`, for stdin)
- `--input-sample-rate` (short: `-f`, for stdin, default=44100)
- `--rds` (enable RDS with the default identification and name; any option below also enables it)
- `--rds-pi` (Programme Identification, four hexadecimal digits, default=1000)
- `--rds-ps` (Programme Service name, up to 8 characters, default=M2SDR)
- `--rds-rt` (RadioText, up to 64 characters)
- `--rds-pty` (Programme Type, 0 to 31, default=0)
- `--rds-ct` (clock time each minute: `now` for the system clock, or a UTC time in seconds since 1970)

The audio is resampled, pre-emphasized, limited to full scale, low-pass filtered at 15 kHz and,
in stereo, multiplexed with a 19 kHz pilot at 10 % and the L-R subcarrier at 38 kHz. The
pre-emphasis raises the high frequencies (14 dB at 15 kHz with 50 us): leave headroom in the
source. The number of limited samples is reported at the end. Messages go to stderr, stdout
carries only the I/Q samples.

RDS is sent on a 57 kHz subcarrier locked on the third harmonic of the pilot, at 4 % of the
deviation (3 kHz), taken from the audio: groups 0A (PI, PTY, PS), 2A (RadioText) and 4A (clock
time, at each minute), per EN 50067 / IEC 62106. It needs a sample rate of 128000 at least.

~~~~
./m2sdr_fm_tx --mode stereo --rds-pi F212 --rds-ps "M2SDR FM" --rds-rt "Hello from the LiteX-M2SDR" --rds-ct now music.wav - | ./m2sdr_play -
~~~~

Example:
~~~~
ffmpeg -i music.mp3 -f s16le -ac 2 -ar 44100 - | ./m2sdr_fm_tx --sample-rate 1000000 --deviation 75000 --bits 12 --emphasis eu --mode stereo --input-channels 2 --input-sample-rate 44100 - - | ./m2sdr_play -
~~~~

Ethernet TX example on the baseboard:
~~~~
make m2sdr_rf m2sdr_play m2sdr_fm_tx

./m2sdr_rf -i 192.168.1.50 \
    --format sc16 \
    --channel-layout 1t1r \
    --sample-rate 1000000 \
    --bandwidth 1500000 \
    --tx-freq 100000000 \
    --rx-freq 100000000 \
    --tx-att 20

ffmpeg -re -stream_loop -1 -i music.mp3 -f s16le -ac 1 -ar 44100 - \
| ./m2sdr_fm_tx \
    --sample-rate 1000000 \
    --deviation 75000 \
    --bits 12 \
    --emphasis eu \
    --mode mono \
    --input-channels 1 \
    --input-sample-rate 44100 \
    - - \
| ./m2sdr_play -i 192.168.1.50 --format sc16 -
~~~~

Use an attenuated or otherwise controlled RF path when transmitting in the FM broadcast band.

---

### m2sdr_fm_rx
FM demodulates interleaved 16-bit I/Q samples into WAV audio or piped raw PCM.

**Usage**:
~~~~
m2sdr_fm_rx [options] input output
~~~~
- **input**: I/Q bin file or `-` for stdin.
- **output**: WAV file or `-` for stdout (pipe to ffplay/ffmpeg for playback).

**Options**:
- `--sample-rate` (short: `-s`, default=1000000; at least 64000 in mono and 128000 in stereo)
- `--deviation` (short: `-d`, default=75000: deviation of full-scale audio)
- `--bits` (short: `-b`, accepted for symmetry with `m2sdr_fm_tx`: the level of the samples does not matter)
- `--format` (values: `sc16|sc8`, default=sc16; `-8`/`--sc8` selects 8-bit I/Q samples)
- `--emphasis` (short: `-e`, values: `us|eu|none`, default=eu; `eu` is 50 us, `us` is 75 us)
- `--mode` (short: `-m`, values: `mono|stereo`, default=mono)
- `--rds` (short: `-r`, decode RDS and print it on stderr)

The receiver filters the channel (about 200 kHz wide), demodulates, applies the de-emphasis and
a 15 kHz low-pass, and writes 16-bit audio at 44100 Hz. In stereo it locks on the 19 kHz pilot
and decodes the two channels; without a pilot, both channels carry the mono signal.

With `--rds`, the receiver decodes the 57 kHz subcarrier, in mono as in stereo, and prints a
line each time a field changes, then the number of groups and of wrong blocks at the end.
Blocks with a wrong checkword are dropped, not corrected.

~~~~
./m2sdr_record - | ./m2sdr_fm_rx --sample-rate 1000000 --mode stereo --rds - station.wav
RDS: PI=F212 PTY=10 (Pop music) PS="M2SDR FM" RT="Hello from the LiteX-M2SDR" CT=2026-11-17 13:35 +01:00
~~~~

Both utilities use the modulator and demodulator of libm2sdr (`libm2sdr/m2sdr_fm.h`).
`make test-fm` runs their offline tests: tones through the modulator and the demodulator, then
through the two utilities with files and pipes; for RDS, the blocks against the tables of
EN 50067, the decoder on a reference signal written from the standard, and encoder to decoder
with noise, a tuning offset and a sample clock error.

Example:
~~~~
./m2sdr_record - | ./m2sdr_fm_rx --sample-rate 1000000 --deviation 75000 --bits 12 --emphasis eu --mode stereo - - | ffmpeg -f s16le -ac 2 -ar 44100 -i - -f alsa default
~~~~

---

### m2sdr_scan
Interactive wideband RF scanner with real-time spectrum + waterfall display (Dear ImGui UI).

**Usage**:
~~~~
m2sdr_scan [options]
~~~~

**Key options**:
- `--device <dev-id>` or `--device-num N`
- `--refclk-freq hz`
- `--start-freq hz`
- `--stop-freq hz`
- `--sample-rate hz`
- `--fft-len n`
- `--lines n`
- `--display N`
- `--rx-gain db`
- `--preset-load file`
- `--preset-save file`
- `--no-ui`
- `--export-csv file`
- `--export-png file`

Example:
~~~~
./m2sdr_scan --start-freq 88000000 --stop-freq 108000000 --sample-rate 15360000 --fft-len 16384
~~~~

Headless export example:
~~~~
./m2sdr_scan --preset-load fm_band.scan \\
             --no-ui \\
             --export-csv fm_band.csv \\
             --export-png fm_band.png
~~~~

Notes:
- Runtime controls (range, sample rate, FFT, overlap, gain, settle, palettes, peak tools) are available directly in the UI.
- `F8` moves the window to the next monitor and keeps maximized mode; `Shift+F8` expands it across all monitors.
- `F11` toggles a borderless fullscreen span across all monitors.
- `--preset-save` writes a simple text preset file containing the current scan settings.
- In headless/non-GUI build environments without SDL2, this binary is not built.
- A populated `software/user/third_party/cimgui/` submodule is also required for the build. From the repository root, use `git submodule update --init --recursive litex_m2sdr/software/user/third_party/cimgui`.

---

## Example End-to-End Workflow

Below is a quick guide to **generate** a tone, **initialize** the RF, **record** samples back, and **analyze** the captured data.

1. **Generate the tone**
   ~~~~
   ./m2sdr_gen --sample-rate 30720000 --signal tone --tone-freq 1000000 --amplitude 0.8
   ~~~~

2. **Initialize the RF**
   ~~~~
   ./m2sdr_rf --sample-rate=30720000 \\
              --bandwidth=40000000 \\
              --tx-freq=2400000000 \\
              --rx-freq=2400000000 \\
              --tx-att=10 \\
              --rx-gain=10 \\
              --loopback=1
   ~~~~
   *(Here `--loopback=1` enables internal loopback for testing.)*

3. **Record the RX**
   ~~~~
   ./m2sdr_record rx_file.bin 20000
   ~~~~
   *(Starts capturing 20000 bytes while `m2sdr_gen` is active.)*

4. **Analyze the captured data**
   ~~~~
   ./m2sdr_check rx_file.bin --nchannels 2 --nbits 12 --sample-rate 30720000
   ~~~~
   If loopback is active (or you have an over-the-air setup), you’ll see the received waveform in the time-domain, constellation, and spectrum views.

---

## Additional Notes

- **Zero-Copy DMA Mode**
  Some tools still accept a `-z` flag for CLI compatibility, but the `libm2sdr` sync API currently hides transport-specific zero-copy details. Treat it as a compatibility knob unless the utility documentation says otherwise.
- **Device Selection**
  If you have multiple M2SDRs, use `--device pcie:/dev/m2sdrN` or the shorter `--device-num N` form on PCIe tools.
- **API-first development**
  New host applications should generally use `libm2sdr` directly and only drop to raw CSR helpers for bring-up or diagnostics that are not covered by the public API yet.

Happy hacking and enjoy your LiteX M2SDR board! 🤗
