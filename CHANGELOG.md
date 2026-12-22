# CHANGELOG

## Introduction

The LiteX M2 SDR project is actively under development. We maintain this changelog to allow users and potential clients of the hardware to follow the project's progress and stay up to date with the latest features and improvements. Date-named bitstream archive releases complement the development summaries below.

[> 2026-05-15 First Date-Named Release
--------------------------------------
**Feature Status at Release**
- Release artifacts: first date-named, timing-checked archives are provided for the supported core M.2 PCIe and Acorn Baseboard Ethernet images, with CSR exports and per-build manifests.
- M.2 PCIe: PCIe Gen2 x1 and x2 images are provided for the M.2 form factor; PCIe-only images keep the 125MHz system clock.
- Baseboard Ethernet: 1000BaseX Etherbone control and LiteEth UDP RX/TX sample streaming are supported on the Acorn Baseboard Mini.
- Baseboard PCIe + Ethernet: a combined PCIe Gen2 x1 + 1000BaseX Ethernet image is provided and uses a 100MHz system clock for timing margin.
- Ethernet PTP: the baseboard Ethernet PTP image disciplines the board `time_gen` clock for timestamps, PPS, and host-visible board time.
- PTP RFIC reference: the dedicated baseboard PTP RFIC-reference image exposes the FPGA `clk10` MMCM discipline loop and SI5351C FPGA-fed `10MHz` input mode.
- Host software: `libm2sdr`, `m2sdr_util`, SoapySDR, `m2sdr_play`, and the FM helper utilities include the matching Ethernet/PTP/RFIC-reference controls and examples.
- Source-build options: White Rabbit, SATA, VRT, 2.5G Ethernet, PCIe x4, and oversampling images remain available from source but are outside this first release artifact set.

[> 2026 Q4 to date (Oct - Dec)
------------------------------
**OCUDU Radio Plugin (Prototype)**
- `litex_m2sdr/software/ocudu/`: `libocudu_radio_m2sdr.so`, a radio for the OCUDU 5G base station (`device_driver: m2sdr`), built on `libm2sdr` only: RX timestamps on the sample grid, TX through the timed TX stream. Run with srsUE in 1T1R at 23.04 MSPS, FDD and TDD; 2T2R checked in loopback only.

**libm2sdr: Timed TX Stream**
- `m2sdr_tx_timed_start()` / `m2sdr_tx_timed_write()` / `m2sdr_tx_timed_write_fn()`: continuous timed TX through the hardware gate (PCIe, USB3) for native applications, the supervision the SoapySDR driver had on its own: one stamp per burst, overlapping and gapped timed writes, bursts too late to be met dropped, and a check of where the next sample airs that catches a late stream up and stamps it again (strict mode for a terminal). The board time of the check comes from `m2sdr_sync_rx()` with the RX sample grid, or from `m2sdr_tx_timed_set_rx_time()`. `m2sdr_tx_timed_get_stats()` counts the late writes, catch-ups and new stamps.
- SoapySDR: the hardware timed TX goes through it; its own copy of the logic is removed.
- A burst whose stamped buffer reached the gate late stayed late for good when that was within the 500 us tolerance of a base station, and the check could take it as its reference. The check now reads the drop counter of the gate: such a burst is caught up and stamped again, and so is one whose stamp never reached the gate. Measured sample by sample in AD9361 loopback with a 5G base station (OCUDU radio plugin): downlink on time at least 98.9 % of the time in 20 starts of 20; before, it ended late by 0.1 to 1.1 ms in 13 starts of 16. `missed_stamps` in the statistics.
- Flash access over PCIe crashed (`refclk_ppm=stored` at the open of a SoapySDR device): the PCIe handle was read as a LiteUSB connection.

**Boards With Other USB3 Links And Toolchains**
- `SDRBoard.create_usb3()`: the USB3 host link comes from the board (USB3-PIPE on an SFP cage by default), for the boards with a USB3 chip. `SDRBoard.toolchains`: toolchains of the board, the first one is the default of `--toolchain` (`trellis` added). `create_icap()`, `create_dna()` can return None.
- `libliteusb`: `liteusb_register_link()` for the USB devices with another access to the SoC bus. `m2sdr_reg_batch()`: sequence of register writes, reads and polls, in one transfer when the link can.
- RFIC backends: `set_sample_format` (`M2SDR_RFIC_HAS_SAMPLE_FORMAT`). SoapySDR gives the channel counts of the backend, and the FPGA sensors only when the board has them.
- `m2sdr_sync_rx_flush()` also drops the samples held by a USB chip (128KB). `m2sdr_util info` no longer waits forever for an ICAP that the board does not have.
- LiteX-M2SDR: gateware unchanged.

**USB3 Streams And Flash Fixes**
- The RX stream is stopped in the gateware before its USB transfers are cancelled: they were cancelled while the board was sending.
- `m2sdr_util` SPI Flash commands over USB3: the LiteUSB handle was taken for an Etherbone one.
**Kernel: Interrupt Rate Per Direction**
- Module parameters `dma_rx_buffer_per_irq` and `dma_tx_buffer_per_irq` (per DMA channel, 0 = follow `dma_buffer_per_irq`, which keeps its meaning): `dma_rx_buffer_per_irq=1` hands each RX buffer to the application as soon as it is written while TX keeps one interrupt every 8 buffers. RX delivery lag at 23.04 MSPS 1T1R: p50 390 us / p99 679 us with one interrupt every 8 buffers, 13 / 16 us with `dma_rx_buffer_per_irq=1` (same as an interrupt per buffer both ways, with half the interrupts). Suggested in #200.

**Gateware / m2sdr_util Fixes (#200)**
- SI5351: the `version`, `ss_en` and `clkin_src` control bits are synchronized into the clock domains that use them (they came straight from a `sys`-domain CSR). Contributed in #200.
- `ad9361-loopback-test` / `fpga-phy-loopback-test`: the RX pattern search starts from the newest position. Scanning from the oldest one took milliseconds, longer than the TX lead of the test, and the TX underflow it caused failed the test at every rate (about 10 stale buffers right after the warmup).

**libm2sdr: Sample-Exact RX Timestamps**
- `m2sdr_set_rx_sample_grid(dev, rate, channels)`: `m2sdr_sync_rx()` returns timestamps on the sample grid (whole sample periods advancing with the samples delivered), like the SoapySDR driver. Raw header stamps jitter by about half a sample against the sample clock, and with `refclk_ppm_mode=rfic` the board time drifts by a few ppb (the AD9361 baseband PLL and the Q8.24 time increment both round the trim): rounded to samples they gave up to ~7,900 off-by-one indexes per second at 30.72 MSPS. The grid follows the hardware time through a filtered difference with hysteresis (one-sample steps for a drift, re-anchoring after lost buffers). Off by default.
- `m2sdr_samples_to_ns()` / `m2sdr_ns_to_samples()`: exact conversions between sample indexes and board time (128-bit arithmetic).

**Ethernet RDMA (RoCEv2) Sample Streams**
- Gateware: `--with-eth-rdma` adds the RoCEv2 streamer of LiteEth next to the raw UDP streamers (`eth_rdma`, capability bits `eth_rdma`/`eth_rdma_tx_rc`): RX frames as Unreliable Connection SEND messages, TX on a Reliable Connection (`--eth-rdma-tx-mode=rc`, default: RNR NAK flow control on the TX FIFO, no host pacing, nothing dropped) or an Unreliable Connection (`uc`); `--eth-rdma-mtu`.
- Software: RDMA stream backend in `libm2sdr` when libibverbs is found (`make RDMA=0` leaves it out; SoapySDR `ENABLE_LITEETH_RDMA`), selected with `m2sdr_liteeth_set_rdma()` or `M2SDR_ETH_RDMA=1`; registers stay on Etherbone. `m2sdr_rdma_test` (stream loopback and RX checks on the verbs helper `libliteeth/liteeth_rdma.c`).
- Gateware: the sys/RFIC clock crossing is constrained by clock signal (the name-based group missed the RFIC clock when Vivado named its net `rfic_clk_1`).
- Manual: RDMA streams (Host links), RDMA helper (Software), RDMA debugging, measurements.

**m2sdr_util Loopback Tests: Several TX Buffers Per Call**
- `fpga-loopback-test`, `fpga-phy-loopback-test` and `ad9361-loopback-test` write 4 buffers per `m2sdr_sync_tx()` call (one USB TX transfer), and refill their window by such batches. Over USB3 they reach 377 MB/s per direction instead of 319 MB/s, and `ad9361-loopback-test` passes at 46.08 MSPS in 2T2R. The AD9361 test searches the TX pattern up to 512 buffers behind (128 before), the RX lag measured at this rate being ~100 buffers.

**Autotest: PCIe Lanes Of The Gateware**
- `autotest.py` takes the expected PCIe link width from the `PCIe Lanes` of `m2sdr_util info` and scales the DMA loopback threshold with it (2.5Gbps per lane): a M.2 board with a x1 or x2 image (the released ones) no longer fails the PCIe speed and DMA loopback checks, which assumed x4.

**FPGA Sensors Of The Board**
- libm2sdr: `m2sdr_board_register_sensors(board_id, &scale)` for the board IDs `0x80`-`0xff`: `m2sdr_get_fpga_sensors()`, `m2sdr_util info` and SoapySDR give the right temperature and supplies on a board whose FPGA is not a 7-Series. LiteX-M2SDR: unchanged.

**Adding A Board**
- Manual: Adding a board chapter (board descriptor, RFIC core, capability IDs, register locations, registration and build, libm2sdr backend), with a buildable example board and backend (`doc/examples/`), checked by `test/test_example_board.py`.

**Build Script Output Directories**
- `litex_m2sdr.py --output-dir` (builds, `build` by default), `--csr-csv` (`scripts/csr.csv`) and `--software-dir` (generated `csr.h`/`soc.h`/`mem.h`): a board package builds out of this repository. The default software directory is the one of the package from any working directory (it was relative to the working directory); `--rescan` too.
**Board Names**
- libm2sdr: `m2sdr_board_register_name(board_id, name)` for the board IDs `0x80`-`0xff` (`m2sdr_rfic.h`), `m2sdr_board_name()`, `board_name` in `m2sdr_get_rfic_info()`. `m2sdr_util info` prints the name of the board and of the registered RFIC backend; the SoapySDR hardware key of a board outside this repository starts with its name (`LiteX-M2SDR-board-0x..` without one). LiteX-M2SDR: unchanged.
**Kernel Driver: UltraScale+ Device IDs**
- The kernel driver also binds to the PCIe device IDs of the LitePCIe UltraScale+ PHY (Gen2/Gen3/Gen4, x1 to x16, those of the LitePCIe driver), for the boards outside this repository. LiteX-M2SDR: unchanged.
**Board QPLL Hook**
- `SDRBoard.create_qpll()`: the QPLL shared by the 7-Series transceivers comes from the board (`SharedQPLL` by default); a board without one returns None and its PCIe PHY keeps its own PLL. Generated gateware unchanged.

**SoC Module And External Boards**
- `BaseSoC` (and `get_rfic_clk_freq()`, `get_eth_phy_kwargs()`) moved to `litex_m2sdr/soc.py`; `litex_m2sdr.py` is the command line and still exports them. Generated gateware unchanged.
- Board registry open to other packages: `litex_m2sdr.boards.register_board(name, SDRBoard subclass)`, `litex_m2sdr.py --board-module=<module or .py file>` (repeatable) and `--revision` (`SDRBoard(revision=...)`, in the build name).

**SoapySDR On Backend RFICs**
- SoapySDR configures the RFICs of the libm2sdr backends through libm2sdr: sample rates (profile rates or range), frequency/bandwidth/gain ranges and gain modes from `m2sdr_get_rfic_info()`, RX gains clipped, `sample_bits` samples (Q15 for 16-bit), RX of some channels of the chain, attach with `bypass_init=1`. LiteX-M2SDR (AD9361): unchanged.
- `m2sdr_rfic_info`: discrete sample rates (`sample_rates`, `sample_rate_count`) and `rx_agc`.

**SI5351 Only When Present**
- libm2sdr, `m2sdr_util`, `m2sdr_scan` and SoapySDR configure the SI5351 only on the LiteX-M2SDR (board ID `0x00` of the capability board register, also on the gateware without it): `m2sdr_board_has_si5351()`. Boards without SI5351: `internal` clock source only, `refclk_ppm` and the SI5351 commands unsupported.

**libm2sdr RFIC Backends**
- The RF API dispatches to an RFIC backend selected from the capability board register: AD9361 code for the RFIC type `0x0` (and the gateware without the register, unchanged), the backend registered with `m2sdr_rfic_register()` for the types `0x8`-`0xf` (`libm2sdr/m2sdr_rfic.h`, installed), `M2SDR_ERR_UNSUPPORTED` without one. Backends get the RFIC/stream of the device from the PCIe DMA channel of the node (`LITEPCIE_IOCTL_CHAN_INFO`) and the `chains` register.
- `m2sdr_get_rfic_info()`: RFIC type/name, channels, sample bits, ranges, board ID/revision, RFIC index/stream.

**Multi-Chain Datapaths**
- An RFIC core can have several stream ports (`RFICStreamPort`, `RFICCore.ports`) and a board several RFIC cores: BaseSoC builds one datapath chain per port, chain k>=1 with `header{k}`, `txrx_loopback{k}` and PCIe DMA k (`add_rfic_chains()`, `--pcie-dmas` raised to the chain count, `SDRBoard.rfic_streams`/`chain_count`).
- Capability: `pcie_config.dmas` (DMA channels minus one) and the `chains` register (chain count, chains per RFIC), appended; both read 0 (one DMA, one chain) on the previous gateware. `m2sdr_util info` prints them.
- Kernel driver: DMA channel count from `capability.pcie_config.dmas` (up to 4, `DMA_CHANNELS` of `soc.h` on the previous gateware), DMA/SATA MSI numbers from the channel count, `LITEPCIE_IOCTL_CHAN_INFO` (DMA channel of a device node). `csr.h` defines `pcie_dma1`-`pcie_dma3` (4-DMA reference build).
- LiteX-M2SDR gateware: only the two capability fields change (constants).

**RFIC Core Interface**
- `gateware/rfic_core.py`: `RFICCore`, what BaseSoC uses of an RFIC core (TX/RX streams and their width, sample bits, TX FIFO priming, RX format reset, measured clock, TX gating, timing constraints). `AD9361RFIC` implements it. A board can give its own RFIC core (`SDRBoard.create_rfics()`, the AD9361 of BaseSoC by default); the header, loopback, crossbar and PCIe DMA widths come from the RFIC/board (`SDRBoard.datapath_width()`). RFIC oversampling is a board feature. Generated gateware unchanged.

**CSR Locations**
- Fixed CSR locations for the extra PCIe DMA channels (`pcie_dma1`-`pcie_dma3`: 57-59, `pcie_dma1` at `0x1c800`; they took the first free locations before, and shifted `pps_in`). Locations 50-56 and 60-63 reserved for the board blocks (`SDRBoard.csr_map`, checked by BaseSoC).
- `scripts/gen_csr_superset.py` generates the committed `csr.h` as a superset of reference builds and of the previous header (`test/test_csr_superset.py`); the header gains the registers/fields of the current LiteX cores (flash SPI error, Ethernet PCS status, I2C bus error, `ad9361` TXNRX auto), and the `pcie_phy` registers take the names of the current LiteX PCIe PHY (`CSR_PCIE_PHY_LINK_STATUS_*`... instead of `CSR_PCIE_PHY_PHY_*`, same addresses, not used by the host software).

**Board Register**
- Added `capability.board` (read-only, appended): board ID (`0x00`: LiteX-M2SDR, `0x80`-`0xff`: boards outside this repository), board revision, RFIC type (`0x0`: AD9361, `0x8`-`0xf`: RFICs supported outside this repository), RFIC count, FPGA index and sample resolution, from the board descriptor. `capability.board_info.variant` `0b11` is "other board". `m2sdr_util info` prints the board and RFIC (and the RPI5Hat variant, shown as "Reserved" before).

**Board FPGA Family**
- The board descriptor also creates the FPGA utilities (ICAP, XADC, DNA) and the PCIe PHY with its configuration and timing constraints (7-Series implementations by default), and gives the supported PCIe generations, the FPGA family, an optional default system clock and the CSR bus address width. `--pcie-gen` and `--pcie-lanes` default to the board (Gen2 x1 on the LiteX-M2SDR, as before); Gen3/Gen4 are rejected on 7-Series. `capability.pcie_config` encodes Gen3/Gen4 and x8, decoded by `m2sdr_util` and SoapySDR. The generated gateware of the LiteX-M2SDR builds is unchanged.

**Board Abstraction**
- Added `litex_m2sdr/boards/`: what differs between boards (platform, CRG, clock chips, time clock, PPS input, SPI Flash, PCIe pads and lane placement, board IOs and timing constraints, measured clocks) is an `SDRBoard` descriptor whose hooks `BaseSoC` calls; `BaseSoC(board=...)` defaults to the LiteX-M2SDR board (`M2SDRBoard`, in its `--variant`). New `--board` option (`m2sdr`, default). The generated gateware of the LiteX-M2SDR builds is unchanged (same Verilog and constraints, constraint order aside).

**Board Time**
- Added `time_gen.time_inc_nominal` (read-only, appended): the nominal Q8.24 increment of the time clock of the gateware. The kernel PTP clock (`adjfine`), libm2sdr RF init and SoapySDR take the nominal increment from it instead of assuming the 100 MHz time clock of the M2SDR (10 ns); a gateware with a time clock at another frequency keeps a correct time after the RF init. Older bitstreams without the register keep the 10 ns default. New `m2sdr_get_time_inc_nominal()` and `m2sdr_time_inc_for_refclk_nominal()`; `m2sdr_time_inc_for_refclk()` is unchanged.

**Flash**
- Added `capability.flash_image_size` (read-only, appended): size of a bitstream image in the SPI Flash, the offset of the operational image. `m2sdr_util flash-write` and `flash-read` take their default offset from it, and from `CONFIG_FLASH_IMAGE_SIZE` of `soc.h` with an older bitstream, so one host software build works with gateware of different flash layouts.

**PCIe Resources**
- Reduced the FPGA resources of the PCIe core: the completions of all the request tags share one block RAM and the DMA descriptor tables are in block RAM (LitePCIe `cmp_bufs_shared` and `dma_table_buffered`). In a standalone synthesis of the PCIe endpoint, this saves about 1300 LUTs and 9 block RAM tiles at x1 and x2, and about 1400 LUTs and 17 block RAM tiles at x4. It needs a LiteX and a LitePCIe that provide these options.

**Host Software Layout**
- Changed the layout of `litex_m2sdr/software/user/`: its top level now holds the utilities only. Their support code (`m2sdr_cli`, `m2sdr_tool`, `m2sdr_host_queue`, `m2sdr_sata_*`) is in `libm2sdr/`, private to the build (in `libm2sdr.a`, not in `libm2sdr.so` nor in the installed headers); `kissfft` and the `cimgui` submodule are in `third_party/`; the Python programs are in `python/`; `imgui.ini` is no longer tracked. In an existing clone, run `git submodule sync` then `git submodule update --init --recursive litex_m2sdr/software/user/third_party/cimgui`, and delete the old `litex_m2sdr/software/user/cimgui` directory.

**Gateware Build**
- Added `--toolchain=openxc7`: experimental build with the open-source openXC7 flow (Yosys, nextpnr, Project X-Ray). Validated on the board with openXC7/nextpnr: the baseboard SoC without host link (50 MHz, over JTAG) and with USB3 (62.5 MHz: enumeration, CSRs, 2T2R 30.72 MSPS RX stream). Bitstreams are also produced for M.2 PCIe x1 (with `--pcie-ip-sources`) and baseboard SATA, not tested on a board. The Vivado builds are unchanged.
- USB3 with a system clock below 125 MHz: the USB3 PIPE and SerDes on a 125 MHz clock of their own, the link layer, core and SoC in sys on 64-bit words.
- Added `bench/usb3_bringup.py`: USB3-only design (with the USB3-PIPE bench SoC and JTAGBone) to validate USB3 on a toolchain before the complete SoC.
- openXC7: requires openXC7/nextpnr (the archived nextpnr-xilinx is no longer supported); the build now uses the same primitives as the Vivado one (BUFGMUX, IDDR, LUT RAMs, MMCM range, GTP reference clock wiring) instead of replacing them, and nextpnr derives the clocks through the PLLs and MMCMs. `--openxc7-fabric-iddr` removed.
- openXC7: with the current openXC7/nextpnr and Project X-Ray database, the pull resistors (`PULLUP`) and the GTP fabric reference clock are written by nextpnr: the IO translation and the GTP bitstream fix-up are removed, and the remaining bitstream step only adds the LVDS input termination to the FASM.
- openXC7: no build steps of its own left: the LVDS input termination, FPGA DNA and XADC are handled by openXC7/nextpnr (openXC7/nextpnr#273: #247, #249, #250), the 8b/10b checker ROM style by USB3-PIPE and LiteX. The XADC and the DNA now work in openXC7 builds.
- Added `--nextpnr-seed` (openXC7 builds): the USB3 link depends on the placement of the 250 MHz GTP RX logic, another seed fixes a build that does not enumerate.

**Low Sample Rates**
- Fixed RX aliasing below `2.5 MSPS`: the AD9361 RX and TX FIRs now use their dedicated tables, x4 below `1.25 MSPS` and x2 from `1.25` to `2.5 MSPS`, in `libm2sdr` as in the SoapySDR driver. The RX level is about `6 dB` higher below `1.25 MSPS` than above, with the same signal to noise ratio; between `1.25` and `2.5 MSPS` it differs from earlier versions of `libm2sdr`.

**USB3 Host Link**
- Added hardware timed TX over USB3: the USB3 TX stream carries the TX header, and the timed-TX gate holds each timed buffer as on PCIe (capability bit `usb3_tx_header`; an older USB3 bitstream keeps the software timeline).
- Added the rates above `61.44 MSPS` over USB3 in 1T1R on the standard bitstream, up to `122.88 MSPS` in SC8; the SoapySDR driver accepts such a rate before the stream is set up.
- Added stream loss counters at the RFIC (RX overflow, TX underflow, capability bit `stream_counters`): the stream statistics of `libm2sdr` and the SoapySDR stream status report the samples lost in the FPGA over USB3 and Ethernet.
- Fixed the USB3 TX rate with small writes (one buffer per call: `279` to `308 MB/s` in full duplex) and the `m2sdr_util` AD9361 loopback and PRBS tests over USB3.

**SoapySDR Driver**
- Fixed `tx_strict_timing=1` with more than one DMA buffer per interrupt (`dma_buffer_per_irq` above 1). The timing check counted the queued TX buffers with the reader position of the last interrupt, up to `dma_buffer_per_irq - 1` buffers behind, and took its on-time reference from a single reading: a stream that was on time read over 100 us late, and was "caught up" several times a second, each time dropping about 0.4 ms of samples (4G 2T2R terminal at 20 MHz, one interrupt every 4 buffers: TCP uplink 12 instead of 47 Mbit/s). The check now reads the live reader position (one register read per check) and takes the median of 8 readings as its reference. With one interrupt every 4 buffers on a 4-core terminal host, the 2T2R 20 MHz downlink goes from 32-39 to 63-75 Mbit/s (TCP, cabled, downlink MCS cap 20). The 2T2R notes of the srsRAN section of the manual give the host settings, and now put `nof_phy_threads` in `[phy]`, where srsUE reads it.
- Fixed hardware timed TX for a timed write that starts a few samples before the end of the previous one, as srsUE does at each change of its timing advance. The driver stamped the partly filled buffer with a time in the past: the gate dropped it and the burst lost its timing, by up to several buffers. The new samples now overwrite the end of the previous write and the burst goes on, on time to the sample. With `tx_strict_timing=1`, an offset of more than 100 us that persists over four checks is now corrected too (it was left up to 500 us). The uplink of a 4G 2T2R terminal at 20 MHz stayed 180 us late after srsUE wrote late under load, and the session failed; it now holds (cabled, TCP 32 to 39 down / 47 up).
- Added `refclk_ppm_mode=rfic` (`m2sdr_rf --refclk-ppm-mode rfic`, `M2SDR_REFCLK_PPM_MODE_RFIC` in `libm2sdr`): the reference clock error is compensated in the AD9361 (LOs and sample clock) and in the board time, and the SI5351 keeps its nominal table. The SI5351 trim modulates the reference at a low frequency (about `400 Hz` per ppm of trim); between two boards at `2478 MHz` it gave `2.2` degrees rms of phase wander within `1 ms`, against `0.5` degree in the new mode, and the SNR of a `10 MHz` OFDM signal went from `24.5` to `27 dB`.
- SoapySDR: `refclk_ppm_mode` now defaults to `rfic` when `refclk_ppm` is given at the open (it was `si5351`). srsRAN 4G over a cable, 20 MHz FDD, both boards trimmed: downlink SNR from `24` to `26-27 dB`, TCP downlink from `53-55` to `68-69 Mbit/s`. Without `refclk_ppm` at the open nothing changes. An application that writes the setting `refclk_ppm` while streaming after an open with a trim now passes `refclk_ppm_mode=si5351`. `libm2sdr` and `m2sdr_rf` keep their default.
- Fixed the board with SigDigger: its device selection (`device=LiteXM2SDR,serial=...`) was taken for a network host name, and its request for the external clock reference, made on every device, left the RFIC without a reference when none was connected. `device` is an identifier only when it looks like one, `serial` selects a board among those found, and the `external` and `fpga` clock sources are refused when no clock reaches the reference input (`m2sdr_rf --sync external` stops with the reason instead of timing out).
- Fixed two devices open on one board in a process (SigDigger lists the board while it opens it): they are opened one after the other, the RFIC is initialised by the first and powered down by the last.
- Fixed the enumeration of a board whose serial is zero (FPGA DNA reading 0, ex: openXC7 builds): an out of range `substr()` aborted the discovery of every LiteX-M2SDR device. `gqrx_liteeth.sh` takes any device identifier with `LITEX_M2SDR_DEVICE` (ex: `usb:path=2-2`).
- Fixed several boards open in one process with the SoapySDR driver: the AD9361 commands of every board went to the board opened first (the SPI identifier of a board was read at the wrong place, an empty C structure having a size in C++ only).
- Fixed zero-filled gaps in TX streams that keep the DMA ring full (no `tx_ring_buffers`, ex: an untimed writer): `libm2sdr` cleared, behind the reader count of the last interrupt, buffers whose slot already held newer samples. A band-limited signal sent at `23.04 MSPS` and received by a second board had about `1.3 %` of its `256`-sample chunks lost (one or two buffers at a time), in `1T1R` and `2T2R`; none after the fix. Applications that stay a few ms ahead of the reader (srsRAN) were not affected.

**Signal Analysis**
- Added `m2sdr_analyzer`: spectrum with traces, markers and a waterfall, channel power, ACPR, occupied bandwidth, tone figures (SNR, SINAD, SFDR, THD) and time-domain statistics, on the board RX or on a SigMF or raw capture, in a Dear ImGui window or as a text or JSON report without a display. The measurements are in libm2sdr (`m2sdr_analysis.h`).
- Added the phase noise of a carrier to `m2sdr_analyzer`: L(f) and amplitude noise against the offset, integrated phase error, jitter, residual FM and spurs, with a floor of the board stored per board and drawn under the trace.
- Added the demodulation of single-carrier PSK and QAM signals to `m2sdr_analyzer` (BPSK to 256QAM, symbol rate, roll-off and modulation found from the signal): constellation, eye diagrams, EVM, MER, magnitude and phase errors, origin offset, I/Q gain imbalance and quadrature error.
- Added the analysis of an LTE downlink carrier to `m2sdr_analyzer` (FDD, normal cyclic prefix): cell identity, MIB decoded from the PBCH, carrier offset, RSRP, EVM of the reference signals and of the PBCH, resource grid, and the modulation, EVM and constellation of each block of data, for a cell of one or two antenna ports. With two ports, a block in transmit diversity or with one precoded layer is read; a block of two layers is reported as in use and not read.
- Added the reception of a DVB-T multiplex to `m2sdr_analyzer` (2k and 8k, EN 300 744): mode and guard interval, carrier offset (1/6 MHz network offsets included), TPS (constellation, code rates, hierarchy, cell), MER over all carriers and per carrier against the C/N needed, channel response and echo profile, and a live MER trace to place an antenna (short captures once the TPS is read, captured while the one before is analysed: about twenty results a second); `--watch` prints the same figures one line per capture without a display.
- Added the reception of a DVB-T2 multiplex to `m2sdr_analyzer` (1k to 32k, normal and extended, EN 302 755): P1 and T2 frame length, FFT size and guard interval, pilot pattern PP1 to PP8, carrier offset, pilot MER from the continual pilots, constellation of the data cells (rotated ones detected, without a data MER) and their MER, channel and echoes, `--report --dvbt2` and `--watch`; S1/S2 and L1 are not decoded.
- Added the reception of a DAB/DAB+ ensemble to `m2sdr_analyzer` (mode I, EN 300 401): frame sync on the null symbol, carrier offset, MER of the pi/4-DQPSK carriers over all and per carrier, SNR on the carriers from the null symbols, channel response and echo profile from the phase reference, a band III block selector, `--report --dab` and `--watch`.
- Added 5G NR SSBs to `m2sdr_analyzer` (`--nr`, view): SSBs found anywhere in the capture at 15 or 30 kHz, PCI, SSB index from the PBCH DM-RS, SS-RSRP, SS-SINR, DM-RS and PBCH EVM, carrier offset, timing, grid of the strongest SSB; the MIB is not decoded.
- Added GSM to `m2sdr_analyzer` (`--gsm`, view): FCCH and SCH of a BCCH carrier, BSIC, frame number, carrier offset, phase error of each bit against the ideal GMSK, ARFCN helper (850, 900, 1800, 1900).
- Added TETRA to `m2sdr_analyzer` (`--tetra`, view): slots of a base station carrier with their burst, power and MER, carrier offset, constellation, SYNC PDU of the BSCH (colour code, TN/FN/MN, MCC, MNC).
- Added the stability of a carrier to `m2sdr_analyzer` (Timing): fine frequency and phase per capture, offset in ppb from a nominal frequency, drift, overlapping Allan and modified Allan deviations over the captures and inside a capture, plotted log-log with the slopes of the power-law noises, `--report --adev` and `--watch`. In libm2sdr: `m2sdr_carrier_estimate()` and the `m2sdr_adev_series_*()` accumulator (`m2sdr_analysis_timing.h`).
- Added GPS L1 C/A acquisition to `m2sdr_analyzer` (Timing): PRN 1 to 32 detected with their C/N0, Doppler and code phase, at 2.048 or 4.096 MSPS, and a jamming indicator (level, noise density, spectral flatness, J/N, narrowband lines, notched out before the acquisition), `--report --gnss` and `--watch`. In libm2sdr: `m2sdr_gnss_analyse()` and `m2sdr_gnss_jamming()`.
- Grouped the tabs of the `m2sdr_analyzer` window by category (Spectrum, Signal, Cellular, Broadcast), each with the tabs of its views; the code of the analyzer is split in `analyzer/`, one file per mode behind a registry.
- Added FM broadcast to `m2sdr_analyzer` (`--fm`, view FM): carrier offset, level and CNR, peak and percentile deviation, MPX power per ITU-R BS.412 with its 60 s mean, pilot level and frequency error, L+R and L-R levels, stereo separation on a test tone, RDS (PI, PTY, PS, RadioText, groups, block error rate, level) decoded live across captures, and audio SNR; `--report --fm` and `--watch`.
- Added a pulse analysis to `m2sdr_analyzer` (Monitoring, `--pulses`): pulses of radar, DFS patterns or pulsed interferers found over an adaptive noise floor, each one's width, rise and fall, power, frequency, chirp and CW/LFM modulation, and the train: constant or staggered PRI, PRF and duty cycle, with an envelope view, a PRI histogram, a table of the pulses and `--watch`.
- Added an EMC pre-compliance mode to `m2sdr_analyzer` (Monitoring, `--emc`): the CISPR 16-1-1 receiver of bands A, B and C/D over a span (RBW, peak, quasi-peak and average detectors), limit lines and antenna/cable factors from text files, margins and pass/fail; uncalibrated by default, and its CISPR constants to be checked against the standard.
- Added a Wi-Fi view to `m2sdr_analyzer` (802.11 OFDM, 20 MHz, `--wifi`): networks from the beacons (BSSID, SSID), packets with their rate, level, SNR, EVM and carrier offset, the L-SIG and HT-SIG, the legacy data decoded to the MAC header with its FCS, airtime, channel and EVM per carrier, constellation, a channel selector and `--watch`.
- Added an ADS-B view to `m2sdr_analyzer` (1090 MHz, `--adsb`, 2.4 MSPS): DF17/DF18 squitters with CRC-24 and one-bit correction, aircraft kept over the captures (callsign, altitude, velocity, CPR positions, with `--adsb-ref`), level, SNR, message rate and `--watch`.
- Added a LoRa view to `m2sdr_analyzer` (`--lora`, 1 MSPS, 868 MHz channels): packets at SF7 to SF12 and 125, 250 and 500 kHz with their carrier offset, RSSI, SNR, sync word, symbols and airtime, channel busy time and `--watch`.
- Added the capture of both RX channels to `m2sdr_analyzer` for the modes that compare them (board 2T2R, or a file of two channels), sample for sample, and the Two channels category.
- Added the coherence of RX1 and RX2 to `m2sdr_analyzer` (`--coherence`): coherence, gain, phase and delay between them over frequency, and their ripple, a check of the board, cables and antennas on one source.
- Added direction finding with two antennas to `m2sdr_analyzer` (`--df`): angle of arrival from the phase between RX1 and RX2, every candidate beyond lambda/2, beamscan and MUSIC pseudo-spectra, and a calibration from a source at broadside stored per board and frequency.
- Added the 2x2 channel of an LTE cell of two antenna ports to `m2sdr_analyzer` (`--mimo`): channel matrix per resource block from the reference signals of ports 0 and 1 on RX1 and RX2, singular values, condition number, rank estimate and path powers.
- Added the lab modes to `m2sdr_analyzer` (Lab tab, the board transmits a stimulus to a device between TX and RX, through cables and attenuators): a generic TX path that loops a periodic stimulus while capturing, and `--lab-stimulus-out` to write it.
- Added the sweep to `m2sdr_analyzer`: |S21|, phase and group delay of a device over a span (stepped tones or chirp), with a thru calibration kept per board (`--sweep`, `--sweep-thru-save`).
- Added the compression to `m2sdr_analyzer`: gain against the input level from a staircase of tone levels in one capture, small-signal gain, P1dB and P3dB (`--compression`).
- Added the two-tone IMD to `m2sdr_analyzer`: IM3 and IM5, OIP3, IIP3, IP5 and spurs (`--imd`).
- Added the AM/AM to `m2sdr_analyzer`: AM/AM and AM/PM curves and scatter, EVM and ACLR of a device driven by OFDM-like noise or QAM (`--amam`). The lab measurements are in libm2sdr (`m2sdr_analysis_lab.h`).
- `m2sdr_analyzer --report` now fails (exit 1) when `--df-cal-store` or `--sweep-thru-save` could not store, as `--pn-floor-save` does.
- The signal processing of `libm2sdr` is built with `-fcx-limited-range`: the pragma used so far was ignored by GCC (5G NR report 183 to 117 ms, GPS 350 to 201 ms).
- `m2sdr_gen` generates its samples 2.5 to 5 times faster for the tone, the white noise and the PRBS (100 to 170 MSPS on a desktop CPU, from 30 to 70), with the same samples; a tone of negative frequency keeps its phase within a turn.
- `m2sdr_gen` generates OFDM twice faster and QAM 3.5 times faster (about 75 MSPS on a desktop CPU, from 40 and 20), with the same samples: four OFDM symbols per FFT call (kiss_fft in its SIMD mode), four QAM samples at a time with the pulses of the positions that come back kept.
- Added `m2sdr_gen --signal qam`: random PSK or QAM symbols under a root raised cosine, as a test source. `m2sdr_gen` now sends at the sample rate over Ethernet, where it used to send as fast as the host could and the board dropped most of the datagrams, and reports the TX underflows counted by the FPGA.

**FM Utilities**
- Reworked `m2sdr_fm_tx` and `m2sdr_fm_rx` on a modulator and a demodulator in `libm2sdr` (`m2sdr_fm.h`), with offline tests (`make test-fm`): about 14 times less CPU time at `1 MSPS`.
- Added stereo decoding to `m2sdr_fm_rx` (pilot PLL): `--mode stereo` wrote the mono signal on both channels. Added a channel filter and a 15 kHz audio low-pass, which removes the pilot from the audio.
- Fixed `m2sdr_fm_tx`: deviation steps of `244 Hz` that silenced quiet audio, a pre-emphasis that kept oscillating at half the sample rate after a step in the audio, text written on stdout in front of the I/Q samples, and audio above 15 kHz reaching the pilot. The audio is now limited to the deviation after the pre-emphasis.
- Fixed `m2sdr_fm_radio.py`: its `m2sdr_rf` options were not accepted, so the frequency and the gain were not applied.
- Added RDS (EN 50067 / IEC 62106) to `m2sdr_fm_tx` and `m2sdr_fm_rx`: the transmitter sends PI, PTY, the PS name, RadioText and the clock time (`--rds-pi`, `--rds-ps`, `--rds-rt`, `--rds-pty`, `--rds-ct`, groups 0A, 2A and 4A) on a 57 kHz subcarrier locked on the pilot, and `m2sdr_fm_rx --rds` decodes and prints them. Checked offline, not yet on a receiver nor on a broadcast station.

**Calibration**
- Added `m2sdr_cal`: scans bands for LTE and GSM carriers, measures the error of the reference clock on LTE carriers (PSS and cyclic prefix) and GSM carriers (FCCH), trims the reference and stores the result in a file or in the SPI flash. `m2sdr_rf --refclk-ppm stored` uses the record, and `m2sdr_cal measure --refclk-ppm stored` checks it. The estimators and the record are in libm2sdr (`m2sdr_cal.h`).

**Ethernet Host Link**
- Added hardware timed TX over Ethernet (capability bit `eth_tx_header`) and RX timestamps on the raw UDP stream: the gateware finds the TX header at the start of a datagram, and `libm2sdr` aligns its RX buffers on the frames of the FPGA, through lost datagrams.
- Qualified 1000BASE-X at `116 MB/s` in full duplex (2T2R `14.5 MSPS` in SC16, `29 MSPS` in SC8).
- Added flow control of the Ethernet TX stream (capability bit `eth_tx_status`): the gateware gives the level of its TX FIFO and the datagrams it dropped, and `libm2sdr` holds `m2sdr_sync_tx()` and `m2sdr_submit_buffer()` back on that level, so the host sends at the rate of the sample clock of the board and no datagram is dropped. Without it, `m2sdr_play` and `m2sdr_gen` sent as fast as the host could and the signal was sent in pieces.
- Added counters of the Ethernet TX losses before the timed-TX gate (capability bit `tx_loss_counters`): the frames the MAC received damaged (`eth_tx_status_mac_crc_errors`, `eth_tx_status_mac_preamble_errors`) and the frames the gate lost data in (`header_tx_resyncs`), and a LiteScope probe of the path from the TX FIFO to the RFIC (`--with-eth-tx-gate-probe`).
- With an older gateware, `m2sdr_play` sends at the sample rate on the clock of the host, from the SigMF metadata or `--sample-rate`.
- Fixed the start of an Ethernet RX stream: about `110 KB` of old samples, left in the RFIC RX FIFO, opened it with compressed timestamps. The gateware drains them while the UDP streamer is disabled, and `libm2sdr` waits `10 ms` for it before enabling the streamer.
- Fixed a loss of the Ethernet control link: a full TX FIFO stalled the receive path of the whole LiteEth core, so the board stopped answering while the timed TX gate held a frame. The datagrams that do not fit are now dropped.
- Fixed the TX stream of the SoapySDR driver over Ethernet when the first write comes late after the activation, or after a pause: the driver paced its writes from the activation and sent the samples of the delay at once, and the TX FIFO dropped them (about `8%` of a 4 s stream written `300 ms` after the activation). The pacing now starts again from the write when it is behind by more than half of the FIFO.
- Fixed the sample streams of several Ethernet boards on one host, and of two programs on one board: they all received on UDP port 2345, and one of them took the datagrams of the others. A stream that finds the port taken receives on a free one and tells it to the board.

[> 2026 Q2 to date (Apr - Jun)
------------------------------
**Runtime Host Stack, SATA Workflows, Wide RFIC Modes, and Stability Hardening**
- Added Ethernet PTP board-time discipline for baseboard Ethernet builds while keeping `time_gen` as the single exported logical hardware clock for timestamps, PPS, and host-visible time.
- Exposed PTP feature discovery and control across gateware and host software with capability bits, runtime status/tuning controls, learned master identity reporting, and host-side time ownership rules.
- Added an explicit SI5351C FPGA-fed `10MHz` `CLKIN` mode plus a `clk10` MMCM phase-discipline backend for PTP-referenced RFIC clock operation.
- Consolidated host access around `libm2sdr`, including runtime PCIe/Ethernet backend selection, shared device discovery/identifier parsing, CMake/pkg-config metadata, and SoapySDR integration through the common library.
- Added date-named release archives with timing-gated packaging, manifests, and a GitHub release helper for the first supported PCIe/Ethernet image set.
- Reworked SATA into userspace workflows: PCIe DMA host-copy ioctls, Ethernet utility streaming, named capture/import/export commands, SigMF metadata handling, workflow documentation, and transport validation tooling.
- Removed the obsolete in-kernel LiteSATA block path from `m2sdr.ko`; SATA host access now goes through the supported userspace `m2sdr_sata` paths.
- Added RFIC wide-bandwidth operation: rates above `61.44 MSPS` select the AD9361 wide data-port mode with widened baseband filters, PRBS-verified interface bring-up, and support for the 1T1R/2T2R channel layouts.
- Added rounded SC8 conversion and an experimental BFP8 RFIC transport format, with host/gateware support, format-loss evaluation tooling, documentation, plots, and regression tests.
- Improved SoapySDR streaming with timed TX/RX support for srsRAN-style scheduling, RX hardware timestamp headers, LiteEth UDP/VRT paths, constructor/setup rollback fixes, and capability-aware PCIe high-rate bit packing.
- Hardened gateware CDC and RFIC diagnostic paths with reusable value/strobe crossings, 64-bit CSR handshakes, PTP discipline crossings, 1T1R-aware PRBS TX/RX checks, SI5351 flush bounds, and clearer PCIe/header/backpressure behavior.
- Hardened kernel and host transport code with DMA memory barriers, atomic DMA locking, stricter mmap update validation, DMA ring resync, stale TX flush fixes, LiteEth datagram truncation checks, and non-spinning socket backpressure handling.
- Expanded regression coverage around PTP, `clk10` discipline, SI5351/LiteI2C interactions, release packaging, SATA host I/O, CDC helpers, RFIC sample-format loss, and Ethernet-enabled build defaults.

[> 2026 Q1 (Jan - Mar)
----------------------
**CI Hardening, Host API Consolidation, and Diagnostic Tooling**
- Expanded gateware simulation and CI coverage with broader edge-case/backpressure testing, consolidated gateware test execution, and software build checks for the kernel driver, user utilities, and SoapySDR module.
- Reorganized CI-safe simulations under `test/`, moved board-dependent helpers under `scripts/`, and refreshed the top-level, kernel, and software documentation to match the updated workflows.
- Introduced the public `libm2sdr` C API as the common host layer for user utilities and the SoapySDR module, including shared-library/pkg-config packaging, examples, and build/install integration.
- Hardened `libm2sdr` with stricter validation and error reporting, explicit backend/transport accessors, per-device RF state ownership, safer DMA header helpers, and dedicated unit/sanitizer/cppcheck coverage.
- Unified user-space CLI/device handling across PCIe and Etherbone modes and standardized common long-form options such as `--device`, `--sample-rate`, `--rx-freq`, `--tx-freq`, and `--format`.
- Added the `m2sdr_scan` wideband scanner with an ImGui/SDL/OpenGL UI, preset save/load support, headless CSV/PPM export, and cleaner UI support file organization.
- Added native RF diagnostics and generation utilities with `m2sdr_check` for IQ inspection and `m2sdr_gen` basic OFDM waveform support.
- Added SigMF support across `m2sdr_record`, `m2sdr_play`, and `m2sdr_check`, introduced the `m2sdr_sigmf` inspection/validation utility, and moved the shared SigMF/JSON support into `libm2sdr`.
- Integrated an optional PCIe link reset workaround to improve bring-up robustness on some host platforms.

[> 2025 Q4 (Oct - Dec)
----------------------
**PTM Time Sync, SATA Host Integration, and Clocking Refinements**
- Integrated PCIe PTM/PTP support across gateware and kernel/user software, including improved hardware time generation and reporting.
- Added early SATA host integration over PCIe DMA and improved stability in polling/IRQ paths.
- Enhanced kernel compatibility and build robustness across Linux versions (including newer and older kernel API changes).
- Improved Ethernet and SoapySDR paths with UDP RX/TX integration, stream cleanup fixes, and safer DMA buffer teardown.
- Expanded SI5351/RefClk handling with cleaned default configurations, additional 40MHz options, and source/frequency selection support.
- Improved target/debug workflows with PCIe probe visibility, LTSSM test support, and configurable probe depth.

[> 2025 Q3 (Jul - Sep)
----------------------
**White Rabbit Integration, FM Utilities, and LiteI2C Migration**
- Added initial White Rabbit support with PCIe PTM, WR firmware, WR console.
- Introduced FM utilities (m2sdr_fm_tx/rx) with stereo, pre-emphasis, piping modes; replaced Python with C.
- Migrated SI5351 to LiteI2C with sequencer, adaptations, presence checks, and register utilities.
- Enhanced README with diagram, contents table, capabilities overview, and prerequisites.
- Made GPIO optional/default-disabled.
- Fixes: Overtemp power down, AD9361 signals, SI5351 for WR 10MHz, optimized PPS, timing cleanups.

[> 2025 Q2 (Apr - Jun)
----------------------
**GPIO Integration, Streaming Enhancements, and Stability Improvements**
- Added GPIO gateware with packing/unpacking and utilities incl. PPS output.
- Enhanced SoapySDR with LiteEth TX, dynamic oversampling, scaling/deinterleaving fixes, and build configs.
- Improved installation with Makefile rules for binaries/libs/headers and external platform reuse.
- Updated OrangePi/RPi docs with restructured kernel instructions.
- Integrated Capability module for API/hardware info and device reset support.
- Optimized Etherbone with bulk transfers, verification, and remote probing.
- Fixed timing constraints, CRG paths, PCIe rescan, and GPIO mapping.

[> 2025 Q1 (Jan - Mar)
----------------------
**Enhanced Hardware and Software Integration with New Diagnostic Tools**
- Enhanced gateware with optional CSR in measurement module and added simultaneous clock latching capability.
- Improved software ecosystem by introducing `libliteeth` for Etherbone files and adapting SoapySDR driver to use it.
- Optimized power usage by defaulting to 2 PCIe lanes for the M2 variant.
- Extended sample rate support down to 0.5 Msps with FIR Interpolation/Decimation on AD9361, including LTE/5G NR options.
- Added initial dashboard and test utilities (e.g., AGC, DMA, clock panels) for better hardware monitoring and debugging.
- Integrated hardware time generation with `TimeGenerator` module and PPS support for timestamp coherency.
- Improved documentation and installation process, including Raspberry Pi 5 support and updated README for commercial availability.

[> 2024 Q4 (Oct - Dec)
----------------------
**Networking Enhancements and Sample Rate Flexibility**
- Introduced Ethernet-based streaming and control options alongside PCIe, with dynamic IP configuration.
- Enhanced sample rate handling with 122.88MSPS support and oversampling tests for AD9361.
- Added runtime switching between 1T1R and 2T2R modes in SoapySDR driver.
- Fixed key bugs (e.g., RX vs TX mix-up) and improved stability with mutexes for gain/bandwidth settings.
- Expanded hardware support with additional pullups on SI5351 I2C and IOMMU passthrough tips.

[> 2024 Q3 (Jul - Sep)
----------------------
**Ethernet Streaming and Multi-Protocol Support**
- Added initial UDP streaming for RF RX samples over Ethernet.
- Implemented crossbar in target to streamline stream multiplexing/demultiplexing between Comms and RFIC.
- Enabled external 10MHz ClkIn support via uFL for SI5351 and tested SI5351C configuration.
- Supported simultaneous PCIe, Ethernet (1000BaseX/2500BaseX), and SATA with SharedQPLL module.
- Added OrangePi 5 Max documentation for broader platform compatibility.

[> 2024 Q2 (Apr - Jun)
----------------------
**Performance Boosts and Mode Flexibility**
- Introduced multiboot bitstream flashing and switched to 4 PCIe lanes by default for improved performance.
- Added 8-bit mode support in gateware and software, with automatic TX/RX delay calibration.
- Integrated SPI Flash support for updates over PCIe and AD9361 temperature sensor in SoapySDR.
- Enhanced clocking with SI5351_EN control and 2500BaseX Ethernet support.
- Improved RFIC oversampling options and timestamp handling with 64-bit counter optimization.

[> 2024 Q1 (Jan - Mar)
----------------------
**Project Foundation and Connectivity Setup**
- Initial project setup with SI5351 clocking (148.5MHz/148.35MHz) and 1000BaseX Etherbone support.
- Added AD9361 SPI integration and basic RFIC connectivity with debug tools (LiteScope).
- Established PCIe X1 support and foundational software utilities (e.g., `litex_m2sdr_rf`, `liblitexm2sdr`).
- Laid groundwork with platform and target definitions, including JTAG and SFP support.
