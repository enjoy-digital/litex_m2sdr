# Build options {#build-options}

This appendix lists every option of the target script, as `./litex_m2sdr.py --help` prints
them, with their defaults. The chapters explain when to use them:
[Building the gateware](#building-gateware) for the commands, [The SoC](#soc) for what each
option builds and for the rules between options ([Option rules](#soc-rules)).

An option without a value is a switch, off by default. `BaseSoC` takes the same settings as
keyword arguments: `--with-eth` is `with_eth=True`, `--eth-phy=2500basex` is
`eth_phy="2500basex"`. The exceptions are noted in the tables.

## Variant and actions {#opt-actions}

| Option | Default | Effect |
|----------------------------|-------------------------|---------------------------------------|
| `--variant` | `m2` | Carrier: `m2` or `baseboard` ([Variants](#soc-variants)) |
| `--toolchain` | `vivado` | FPGA toolchain: `vivado` or `openxc7`, experimental ([openXC7](#build-openxc7)) |
| `--sys-clk-freq` | see below | System clock frequency in Hz |
| `--build` | off | Run Vivado and build the bitstream |
| `--load` | off | Load the bitstream over JTAG |
| `--flash` | off | Write the single image at offset 0 of the flash, over JTAG |
| `--flash-multiboot` | off | Write and verify the fallback and operational images, over JTAG |
| `--reset` | off | Reset the FPGA through the JTAG programmer |
| `--rescan` | off | Rescan the PCIe bus and reload the driver after the load or the flash |
| `--driver` | off | Copy the generic LitePCIe driver over the software of the repository |
| `--output-dir` | `build` | Base directory of the builds, one sub-directory per build |
| `--csr-csv` | `scripts/csr.csv` | Register map of the build, in CSV |
| `--software-dir` | package | Software directory that receives the generated headers (`litex_m2sdr/software` by default) |
| `--without-jtagbone` | off | Remove the JTAGBone host bridge |

The default system clock is 125 MHz, except 100 MHz with `--with-eth`; a `--eth-phy=2500basex`
build stays at 125 MHz ([System clock](#build-sysclk)). The action options are described in
[Loading and flashing](#build-load); they are not arguments of `BaseSoC`, and
`--without-jtagbone` is its `with_jtagbone=False`.

`BaseSoC` uses 125 MHz unless `sys_clk_freq` is given: pass `sys_clk_freq=int(100e6)` for an
Ethernet build. `--wr-status` and `--wr-firmware-target` are handled by the script, and `wr_sfp`
has no automatic value in `BaseSoC`.

## RFIC {#opt-rfic}

| Option | Default | Effect |
|-------------------------------------------------|-------------|--------------------------------------|
| `--with-rfic-oversampling` | off | Experimental: oversampling PHY and 128-bit sample path, for 2T2R at 122.88 MSPS |

The oversampling mode is Experimental ([Status](#intro-status)). It is meant for the `m2`
variant with PCIe on two or four lanes ([Oversampling mode](#rfic-oversampling)). The script
refuses it with Ethernet, SATA or USB3. The BFP8 format does not exist on this build.

## PCIe {#opt-pcie}

| Option | Default | Effect |
|-------------------------------------------------------|-------------|--------------------------------|
| `--with-pcie` | off | PCIe host link: register access and DMA streaming |
| `--pcie-gen` | `2` | PCIe generation: `1` or `2` |
| `--pcie-lanes` | `1` | Lanes: `1`, `2` or `4`; one lane only on the baseboard |
| `--pcie-dmas` | `1` | DMA channels; channel 0 carries the samples |
| `--pcie-ip-sources` | none | Directory of the Vivado-generated PCIe core, required with openXC7 |
| `--with-pcie-ptm` | off | PCIe PTM requester; needs `--with-pcie`, PCIe Gen2 x1 only |
| `--with-pcie-reset-workaround` | off | Toggle the PCIe reset until the link is up |
| `--with-dfx` | off | The user processing hook becomes a reconfigurable partition; reserves DMA channel 1 |
| `--dfx-pblock` | X1Y1 | Slice range of the partition; its DSP and RAM columns are added |

The default region of `--dfx-pblock` is the clock region X1Y1, `SLICE_X84Y50:SLICE_X163Y99`.

`--pcie-dmas` above 1 serves the designs that extend the gateware
([Extending the gateware](#build-extend)). The PPS input of the start synchroniser of every
channel is connected. PCIe is off by default on
the command line, but `BaseSoC` has `with_pcie=True` as its default.

On the `baseboard` variant, `--pcie-lanes=2` or `4` is refused with an error.

## Ethernet {#opt-eth}

| Option | Default | Effect |
|----------------------------------------------|-------------------------|-----------------------------|
| `--with-eth` | off | Ethernet host link: Etherbone and UDP streaming |
| `--eth-sfp` | `0` | SFP cage of the baseboard: `0` or `1` |
| `--eth-phy` | `1000basex` | PHY: `1000basex`, `2500basex` or `5000baser` |
| `--eth-local-ip` | `192.168.1.50` | IP address of the board |
| `--eth-udp-port` | `2345` | UDP port of the sample streams |
| `--with-eth-ptp` | off | PTP, with the discipline of the board time |
| `--eth-ptp-p2p` | off | PTP peer-to-peer delay mode, instead of end-to-end |
| `--eth-ptp-no-igmp` | off | No IGMP reports for the PTP multicast groups |
| `--eth-ptp-igmp-interval` | `2.0` | Interval of the IGMP reports, in seconds |
| `--with-eth-ptp-rfic-clock` | off | PTP discipline of the FPGA 10 MHz clock that feeds the clock generator |
| `--with-eth-vrt` | off | VRT streamer on the RX path; not selected after load |
| `--with-eth-rdma` | off | RDMA (RoCEv2) sample streams, next to the raw UDP ones |
| `--eth-rdma-mtu` | `1024` | RDMA path MTU, payload bytes per packet: `256`, `512` or `1024` |
| `--eth-rdma-tx-mode` | `rc` | Queue pair of the TX stream of the host: `rc` (reliable, flow control) or `uc` |
| `--vrt-dst-ip` | `239.168.1.100` | Destination IP address of the VRT packets |
| `--vrt-dst-port` | `4991` | Destination UDP port of the VRT packets |

Ethernet needs the `baseboard` variant. `--eth-ptp-no-igmp` is `eth_ptp_igmp=False` in
`BaseSoC`. The PHYs and the streaming are in [Host links](#host-links), PTP in
[Time synchronisation](#timing); the `5000baser` PHY is Experimental
([Status](#intro-status)). The software selects the VRT route when it is built
against the `csr.h` of the build ([VRT streaming](#flow-eth-vrt)). `--with-eth-rdma` needs a
LiteEth with the RoCEv2 streamer ([RDMA streams](#links-eth-rdma)).

## SATA {#opt-sata}

| Option | Default | Effect |
|---------------------------------|------------------|-------------------------------------------------|
| `--with-sata` | off | SATA storage on the baseboard |
| `--sata-gen` | `2` | SATA generation: `1`, `2` or `3`; `3` needs `--sys-clk-freq` of 150e6 or more |

SATA needs the `baseboard` variant and cannot be built with both PCIe and Ethernet. Generation 3
needs a system clock of at least 150 MHz, above the defaults: `--sata-gen=3` alone is always
refused, and also needs `--sys-clk-freq` ([System clock](#build-sysclk)).

## USB3 {#opt-usb3}

| Option | Default | Effect |
|---------------------------------|------------------|-------------------------------------------------|
| `--with-usb3` | off | USB3 host link through an SFP to USB3 adapter on the baseboard |
| `--usb3-sfp` | `0` | SFP cage of the adapter: `0` or `1` |
| `--usb3-vid` | `0x1d50` | USB vendor identifier |
| `--usb3-pid` | `0x605a` | USB product identifier |
| `--with-usb3-debug` | off | Debug registers of the USB3 PHY, transceiver and device core |

USB3 needs the `baseboard` variant and a system clock of 125 MHz, the default without Ethernet, or less: the USB3 PIPE then runs on a 125 MHz clock of its own ([openXC7](#build-openxc7)).
It can be built alone or with PCIe; the script refuses it with Ethernet, SATA, White Rabbit and
the oversampling mode. The build needs the USB3-PIPE package. The link is described in
[USB3 host link](#links-usb3).

## GPIO and PPS {#opt-gpio}

| Option | Default | Effect |
|----------------------------|---------------|---------------------------------------------------------|
| `--with-gpio` | off | GPIO core on the two test points of the board |
| `--pps-input` | `m2` | PPS input pin: `m2` (M.2 connector), `tp1` or `tp2` (test points) |

A PPS input on a test point excludes `--with-gpio`, which uses the same pins
([Hardware](#hardware)). The GPIO core is 4 bits wide and only bits 0 and 1 reach a pin. The PPS
input is only monitored: it does not set the board time yet.

## White Rabbit {#opt-wr}

| Option | Default | Effect |
|----------------------------------------|------------------------|------------------------------------|
| `--with-white-rabbit` | off | Experimental: White Rabbit core on an SFP cage of the baseboard |
| `--wr-sfp` | automatic | SFP cage: `0` or `1`; the first free one by default |
| `--wr-dac-bits` | `16` | Width of the phase-shift control word of the clocking |
| `--wr-nic-dir` | environment | Path of the `litex_wr_nic` checkout |
| `--wr-firmware` | none | Path of the firmware image of the core |
| `--wr-firmware-target` | `acorn` | Firmware build target, used with `--build` |
| `--wr-cpu-type` | `urv` | CPU of the core: `urv` or `vexriscv` |
| `--wr-cpu-variant` | none | CPU variant, `lite`, for `vexriscv` only |
| `--wr-cpu-memory` | `private` | CPU memory: `private` or `integrated` |
| `--wr-cpu-boot` | `embedded` | Firmware source: `embedded` or `host`; `host` needs `integrated` |
| `--wr-status` | off | Print the resolved White Rabbit environment |
| `--wr-ext-clk10-port` | none | Vivado port of an external 10 MHz clock to constrain |
| `--wr-ext-clk10-period` | `100.0` | Period of that clock in ns |
| `--wr-ext-clk10-name` | `wr_ext_clk10` | Name of that clock in the constraints |

`--wr-nic-dir` defaults to the `LITEX_WR_NIC_DIR` environment variable. Without both, the script
looks for a `litex_wr_nic` directory in the repository, then next to it. `--wr-status` alone
prints the environment and exits without elaborating the SoC.

White Rabbit is Experimental ([Status](#intro-status)). It needs the `baseboard` variant and
excludes `--with-eth` and `--with-eth-ptp` ([Time synchronisation](#timing)): Ethernet and White
Rabbit would share one PLL channel and its reset.

## LiteScope probes {#opt-probes}

The probe options are mutually exclusive: a build holds one LiteScope analyzer at most.
[Probes](#soc-probes) gives the signals, the clock domain and the depth of each, and
[LiteScope](#debug-litescope) their use.

| Option | Probe |
|-------------------------------------------------------|---------------------------------------------|
| `--with-pcie-probe` | PCIe reset, reference clock and link training state |
| `--with-pcie-dma-probe` | PCIe DMA streams, PPS and header resets |
| `--with-si5351-i2c-probe` | I2C bus and sequencer of the clock generator |
| `--with-eth-phy-rx-probe` | Raw RX symbols of the Ethernet PHY |
| `--with-eth-tx-probe` | Stream entering the Ethernet TX streamer |
| `--with-eth-tx-gate-probe` | Ethernet TX path from the TX FIFO to the RFIC: timed-TX gate, FIFO levels, loss counters |
| `--with-ad9361-spi-probe` | SPI pins of the AD9361 |
| `--with-ad9361-data-probe` | TX and RX samples of the RFIC PHY |

## Other tools {#opt-others}

| Tool | Options in |
|------------------------------------------------------|----------------------------------------------|
| `release.py` | [Release archives](#build-release): `--nobuild` |
| `scripts/github_release.py` | [Publishing a release](#build-publish) |
| `litex_m2sdr/software/flash.py` | [Flashing over PCIe](#build-flash-pcie) |
| `scripts/flash_release.py` | [Flashing a release image](#gs-flash) |
| `litex_m2sdr/software/build.py` | [Getting started](#getting-started) |
| Hardware scripts of `scripts/` | [Hardware scripts](#debug-scripts) |
