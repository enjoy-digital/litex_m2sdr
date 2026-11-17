```{=latex}
\part{The gateware}
```

```{=html}
<h1 class="part">Part III. The gateware</h1>
```

# The SoC {#soc}

This chapter describes the FPGA design as a whole: the target script `litex_m2sdr.py`, its two
variants, its clock domains and the blocks it assembles. Read it before changing the gateware or
when a register of the board has to be traced back to the block that owns it.

The sample path is detailed in [The RFIC interface](#rfic) and [Streaming](#streaming), the host
links in [Host links](#host-links) and the clock discipline in [Timing](#timing).

## At a glance {#soc-glance}

| Item               | Value                                                                  |
|---------------------------------|---------------------------------------------------------------------------------------------------------------------|
| Target script      | `litex_m2sdr.py` (command line), class `BaseSoC` in `litex_m2sdr/soc.py` |
| Platform           | `litex_m2sdr_platform.py`, XC7A200T in SBG484 package, speed grade -3  |
| SoC type           | `SoCMini`: no CPU, registers driven by the host bridges                |
| Variants           | `m2` (M.2 slot) and `baseboard` (LiteX Acorn Baseboard Mini)           |
| System clock       | 125 MHz, or 100 MHz with 1000BASE-X or 5GBASE-R Ethernet               |
| Register bus       | CSR bus, 32-bit, block locations set by one map                        |
| Sample datapath    | 64-bit streams; 128-bit in the oversampling build                      |
| Toolchain          | Vivado                                                                 |

## Overview {#soc-overview}

The gateware is a LiteX SoC without a CPU. The host is the processor: it reads and writes the
registers of the FPGA through a host bridge and exchanges samples through a host link. The
[LiteX primer](#litex-primer) introduces these two notions.

![Blocks of the SoC. The top row carries the samples in both directions; the bottom row is
reached through the CSR bus only, from a host link or from JTAG. The board time feeds the
timestamps of the header.](soc_blocks.svg)

One script builds every configuration. The options select the host links, the timing features
and the debug probes, and the script refuses most of the combinations that the hardware cannot
provide. [Option rules](#soc-rules) also lists the ones it accepts although they do not work.
The complete list of options is in [Build options](#build-options); the commands that build and
load a bitstream are in [Building the gateware](#building-gateware).

## Variants {#soc-variants}

A variant tells the gateware what the M.2 connector is plugged into. It is selected with
`--variant` and changes the use of the four transceiver lanes of the connector.

| Variant     | Carrier                    | PCIe lanes            | Other transceiver uses     |
|-----------------------------------|------------------------------------|-------------------------------|------------------------------------------------|
| `m2`        | M.2 slot                   | 1, 2 or 4 (lanes 0-3) | None                       |
| `baseboard` | LiteX Acorn Baseboard Mini | 1 (lane 3)            | 2 SFP (lanes 2 and 1), SATA (lane 0) |

The `baseboard` variant adds the SFP and SATA pins to the platform (`_io_baseboard`). Ethernet,
SATA, White Rabbit and USB3 therefore need this variant: the script stops with an error when one
of them is requested with `m2`.

On the `m2` variant with 2 or 4 lanes, the script places each transceiver channel on the pin of
its M.2 lane (`M2_PCIE_GT_LOCS`). Lanes 1 and 2 are swapped on the board compared with the
default order of the PCIe core, and a link built without these constraints trains with one lane
only.

The carriers and their connectors are described in [Carriers](#carriers).

## Option rules {#soc-rules}

`BaseSoC` checks the options before it builds anything.

| Option                       | Rule                                                              |
|----------------------------------------------------------------------------|--------------------------------------------------------------------------|
| `--with-eth`, `--with-sata`  | Need the `baseboard` variant                                      |
| `--with-pcie`                | PCIe, SATA and one of Ethernet or White Rabbit cannot all be enabled |
| `--with-white-rabbit`        | Needs the `baseboard` variant and an SFP. Excludes `--with-eth` and `--with-eth-ptp` |
| `--with-rfic-oversampling`   | Excludes `--with-eth` and `--with-sata`                           |
| `--with-usb3`                | Needs the `baseboard` variant and a system clock of 125 MHz or less (below: the USB3 PIPE on a 125 MHz clock of its own, [openXC7](#build-openxc7)). Excludes Ethernet, SATA, White Rabbit and the oversampling mode |
| `--with-pcie-ptm`            | Needs `--with-pcie` and one lane                                  |
| `--with-eth-ptp`             | Needs `--with-eth`                                                |
| `--with-eth-ptp-rfic-clock`  | Needs `--with-eth-ptp`. Excludes White Rabbit                     |
| `--pps-input`                | The values `tp1` and `tp2` exclude `--with-gpio`                  |
| `--pcie-lanes`               | 2 and 4 need the `m2` variant                                     |
| `--sata-gen`                 | The value 3 needs a system clock of 150 MHz or more               |

The second rule comes from the transceiver PLL. The four lanes share one QPLL that has two
channels, so PCIe, Ethernet or White Rabbit, and SATA cannot all be enabled in one bitstream.
USB3 takes a channel too, and the script accepts it alone or with PCIe.
[Host links](#host-links) explains which pairs can coexist.

Every rule stops the script with a `ValueError` and a message that names the options. The SATA
rule is checked later than the others, when the SATA core is added, against the system clock of
the build, which `--sys-clk-freq` can raise.

Some of these rules protect against a bitstream that would elaborate and not work.

| Combination                                   | Reason of the refusal                                   |
|-----------------------------------------------------------------|-----------------------------------------------------------------------|
| Oversampling with `--with-eth` or `--with-sata` | The Ethernet and SATA streamers are 64 bits wide, see [Limits of the build](#rfic-oversampling-limits) |
| `--with-eth` with `--with-white-rabbit`       | The two cores use the same QPLL channel, see [Host links](#host-links) |
| `--pcie-lanes` 2 or 4 on the `baseboard` variant | The baseboard has one PCIe lane                      |

The tests of the option rules are in `test/test_cli_args.py`.

The command line and the class do not have the same default for PCIe. `BaseSoC` enables PCIe
when it is instantiated from Python without arguments; the script enables it only with
`--with-pcie`.

## Clock domains {#soc-clocks}

The clock and reset generator (`CRG`) and the cores of the sample path create the clock
domains of the design. The transceiver clocks
of the host links are in [Host links](#host-links).

| Domain        | Source                                | Frequency              | Use                                   |
|------------------------------------|------------------------------------------|---------------------------------|---------------------------------------|
| `sys`         | 100 MHz oscillator, PLL               | 125 or 100 MHz         | Registers, streams, host link cores   |
| `idelay`, `clk200` | Same PLL                         | 200 MHz                | Delay calibration, MMCM phase shift   |
| `clk100`      | 100 MHz oscillator, direct            | 100 MHz                | Input of the White Rabbit MMCMs       |
| `clk10`       | 100 MHz oscillator, dedicated MMCM    | 10 MHz                 | 10 MHz reference for the SI5351C      |
| `time`        | SI5351 output `si5351_clk1`           | 100 MHz                | Board time counter                    |
| `rfic`        | `DATA_CLK` of the AD9361              | Up to 245.76 MHz, 491.52 MHz in oversampling mode | RFIC PHY and its FIFOs |
| `refclk_eth`  | PLL from `sys`, or `sys` itself       | 125 or 103.125 MHz     | Ethernet transceiver reference        |
| `refclk_sata` | PLL from `sys`                        | 150 MHz                | SATA transceiver reference            |
| `refclk_pcie` | Reference clock of the M.2 connector  | 100 MHz                | PCIe transceiver reference            |
| `oob`         | Same PLL as `sys`, USB3 builds        | `sys` divided by 8     | Low-frequency signalling of USB3      |

The system clock is 125 MHz by default. The script lowers it to 100 MHz when Ethernet is enabled
with the 1000BASE-X or 5GBASE-R PHY, and keeps 125 MHz with 2500BASE-X, where the Ethernet
reference is the system clock itself. `--sys-clk-freq` overrides the choice. A USB3 build needs
125 MHz, the reference of its transceiver PLL.

The 10 MHz clock has its own MMCM so that its phase can be shifted in fine steps while the design
runs. This is how the gateware steers the reference of the SI5351C version of the board; the
mechanism is described in [Timing](#timing). With White Rabbit, the 10 MHz clock is derived from
the recovered White Rabbit clock by another MMCM.

The 200 MHz clock always exists because the MMCM phase shift interfaces use it. The delay
calibration block (`IDELAYCTRL`) is only instantiated in the oversampling mode, the build
that uses input delays.

The `time` and `rfic` clocks come from outside the FPGA and are asynchronous to `sys`. Every
signal that crosses to or from them goes through a clock domain crossing block, and the timing
constraints declare the pairs asynchronous. [Clock domain crossings](#streaming-cdc) lists the
blocks.

## Blocks {#soc-blocks}

`BaseSoC` instantiates these blocks, in the order of the script. The blocks marked SoC are in
the sections that follow.

| Attribute            | Class                     | Enabled by             | Chapter                |
|--------------------------------------------|--------------------------------------------|-------------------|------------------------------------------|
| `crg`                | `CRG`                     | Always                 | [SoC](#soc)     |
| `qpll`               | `SharedQPLL`              | Always                 | [Links](#host-links)   |
| `capability`         | `Capability`              | Always                 | [SoC](#soc) |
| `si5351`             | `SI5351`                  | Always                 | [Timing](#timing)      |
| `clk10_discipline`   | MMCM phase discipline     | No White Rabbit        | [Timing](#timing)      |
| `time_gen`           | `TimeGenerator`           | Always                 | [Stream](#streaming) |
| `pps_in`, `pps_gen`  | `PPSInput`, `PPSGenerator` | Always                | [Timing](#timing)      |
| `jtagbone`           | LiteX JTAGBone            | Default                | [Links](#host-links) |
| `icap`, `flash`      | `ICAP`, `S7SPIFlash`      | Always                 | [SoC](#soc)      |
| `xadc`, `dna`        | `S7SystemMonitor`, `S7DNA` | Always                | [SoC](#soc)       |
| `pcie_phy`, `pcie_dma0` | LitePCIe               | PCIe option          | [Links](#host-links)   |
| `eth_phy`, streamers | LiteEth                   | Ethernet option           | [Links](#host-links)   |
| `sata_phy`, streamers | LiteSATA                 | SATA option          | [Links](#host-links)   |
| `usb3`               | `USB3`                    | USB3 option            | [Links](#host-links)   |
| `ad9361`             | `AD9361RFIC`              | Always                 | [RFIC](#rfic)          |
| `header`             | `TXRXHeader`              | Always                 | [Stream](#streaming) |
| `txrx_loopback`      | `TXRXLoopback`            | Always                 | [Stream](#streaming) |
| `crossbar`           | LiteX stream crossbar     | Always                 | [Stream](#streaming) |
| `leds`               | `StatusLed`               | Always                 | [SoC](#soc)        |
| `gpio`               | `GPIO`                    | GPIO option          | [SoC](#soc)       |
| `clk_measurement`    | Clock measurement         | Always                 | [RFIC](#rfic) |
| `analyzer`           | LiteScope analyzer        | One probe option       | [SoC](#soc)     |

JTAGBone is present unless `--without-jtagbone` is given.

The SoC is created with an identifier string that contains the variant and the build date:
"LiteX-M2SDR SoC / m2 variant / built on" followed by the date. The utilities print it, which is
the quickest way to check which bitstream a board runs.

## Register map {#soc-csr}

Most blocks with registers have a fixed location on the CSR bus. The locations are declared in
one dictionary at the top of `BaseSoC` (`SoCCore.csr_map`), and a location is a slot of `0x800`
bytes: the block at location 13 starts at `0x6800`. The dictionary fills
the locations 0 to 41, 43 and 57 to 59.

| Location | Block              | Location | Block               |
|--------------------|-----------------------------------------------|--------------------|--------------------------------------------------------------|
| 0        | `ctrl`             | 21       | `gpio`              |
| 1        | `uart`             | 22       | `usb3`              |
| 2        | `icap`             | 23       | `header`            |
| 3        | `flash_cs_n`       | 24       | `ad9361`            |
| 4        | `xadc`             | 25       | `crossbar`          |
| 5        | `dna`              | 26       | `sata_identify`     |
| 6        | `flash`            | 27       | `sata_mem2sector`   |
| 7        | `leds`             | 28       | `sata_sector2mem`   |
| 8        | `identifier_mem`   | 29       | `sata_rx_streamer`  |
| 9        | `timer0`           | 30       | `clk_measurement`   |
| 10       | `pcie_phy`         | 31       | `analyzer`          |
| 11       | `pcie_msi`         | 32       | `sata_tx_streamer`  |
| 12       | `pcie_dma0`        | 33       | `txrx_loopback`     |
| 13       | `capability`       | 34       | `ptm_requester`     |
| 14       | `eth_phy`          | 35       | `eth_rx_mode`       |
| 15       | `eth_rx_streamer`  | 36       | `vrt_streamer`      |
| 16       | `eth_tx_streamer`  | 37       | `eth_ptp`           |
| 17       | `time_gen`         | 38       | `ptp_discipline`    |
| 18       | `sata_phy`         | 39       | `ptp_identity`      |
| 19       | `sata_core`        | 40       | `clk10_discipline`  |
| 20       | `si5351`           | 41       | `ptp_clk10_discipline` |
|          |                    | 43       | `eth_tx_status`     |
|          |                    | 44       | `eth_rdma`          |
|          |                    | 57-59    | `pcie_dma1` to `pcie_dma3` |

The extra DMA channels (`--pcie-dmas`) have fixed locations: `pcie_dma1` starts at `0x1c800` in
every build that has it.

The locations 50 to 56 and 60 to 63 are reserved for the blocks of the boards: a board declares
them in its `csr_map` (`litex_m2sdr/boards/base.py`), and BaseSoC rejects a location outside this
range or already used. With `csr_address_width=16`, the locations above 63 are board locations too.

The map is a superset. A block of the table keeps its location whether the option that enables it
is set or not, so it starts at the same address in every bitstream that contains it. The software
reads the [capability registers](#soc-capability) to learn which optional blocks are present.

### Locations that move {#soc-csr-moving}

Two blocks are not in the dictionary. LiteX gives them the first free locations, which start
at location 42, `0x15000`. Their order is fixed, `main` then `pps_in`, so the address of `pps_in`
depends on `main`.

| Build                                  | `main`     | `pps_in`  |
|---------------------------------------------------|----------------------|----------------------|
| Without SATA                           | Absent     | `0x15000` |
| With SATA                              | `0x15000`  | `0x15800` |

These addresses were read on elaborations of the script with PCIe, Ethernet, USB3, SATA and two
DMA channels. In a White Rabbit build the `pps_in` registers are absent. A DFX build reserves the
second DMA channel (`pcie_dma1`, fixed location) and places `rfic_dfx` in the next free location
after `pps_in`: `0x16800`, or `0x17000` with SATA.

`main` holds the registers that the SoC declares itself. `main_sata_streamer_control` is its
first register in a SATA build. With `--with-eth-vrt`, `main_eth_rx_mode` comes first, at
`0x15000`, and the SATA register moves to `0x15004`.

The offsets inside a block can move too. The rule for a new register is to append it after the
existing ones, so that the older registers keep their offsets. The timed TX registers of the
header follow it, and so do the three `ad9361_active_*` registers.

The `ad9361_active_*` registers are created after the PRBS and saturation counter registers of
the block (`add_active_settings()`). The SPI registers therefore keep their addresses:
`ad9361_spi_control` is at `0xc010`, and the three registers are at `0xc04c`, `0xc050` and
`0xc054`.

One case remains in this block. The oversampling PHY has more registers than the standard PHY,
so the registers that follow it are shifted by `0x20` in the `--with-rfic-oversampling` build:
`ad9361_prbs_tx` is at `0xc044` instead of `0xc024`.

### The committed register header {#soc-csr-header}

The software is built against the header `litex_m2sdr/software/kernel/csr.h`. The repository
holds a copy of it, meant as a superset of the builds, and the target script rewrites it at each
run. A test keeps the copy and the gateware in agreement (`test/test_csr_map.py`).

`scripts/gen_csr_superset.py` generates the committed copy: it elaborates reference builds
(`m2` PCIe x1, x4, PTM and x4 with four DMA channels, `baseboard` Ethernet with and without PTP), merges their registers
with the ones of the committed header, so that the registers of the builds it does not elaborate
are kept, and fails when a name has two values. A register of the committed header that a
reference build has at the same address under another name, renamed by its core, is dropped. Run it with `--write` after a register change,
instead of committing the header of one build; without `--write` it only checks the header
(`test/test_csr_superset.py`). When a build has rewritten the working copy, the script and the
test read the committed header from git.

```sh
./scripts/gen_csr_superset.py --write
```

The test elaborates two builds, the `m2` variant with PCIe on four lanes and the `baseboard`
variant with Ethernet. Every register that both the build and the header define must have the
same address, and the SPI registers of the RFIC must be among them. A change that moves a
register of these two builds therefore fails the tests.

The test does not cover the other builds. An elaboration of each one gives
this result against the committed header.

| Build                            | Against the committed header                              |
|-----------------------------------------------|-----------------------------------------------------------------------------|
| PCIe, also with two DMA channels | Same addresses                                            |
| Ethernet                         | Same addresses                                            |
| USB3, alone or with PCIe         | Same addresses                                            |
| SATA                             | Four registers differ                                     |
| Oversampling mode                | The registers after the PHY in the `ad9361` block differ  |

In a SATA build, `sata_tx_streamer_start`, `sata_tx_streamer_done` and `sata_tx_streamer_error`
are one register further than in the header, which has no `sata_tx_streamer_pace`. The header
also has `main_sata_streamer_control` at `0xb000`, the address of the `usb3` block, while a SATA
build has it at `0x15000` or `0x15004`.

> For a SATA or an oversampling bitstream, build the software against the `csr.h` of the run
> that built the bitstream. Software built from a clean checkout starts the SATA player and
> resets the SATA streamers at the wrong addresses, and reads the PRBS and saturation counter
> registers of an oversampling build at the wrong addresses.

The registers that the header does not define at all, such as `pps_in`, the VRT streamer and
the USB3 debug registers, have no C definition: read them by name with the register file of the
build ([Access to a running board](#debug-access)).

The register bus is 15 bits wide in words, which gives room for 64 locations. The registers of
every block are listed in [Registers](#registers).

## Capability registers {#soc-capability}

The software cannot guess what a bitstream contains, so the gateware tells it. A small block of
read-only registers holds the build configuration as constants (`Capability`).

| Register                 | Content                                                            |
|------------------------------------------------------------------------|------------------------------------------------------------------------------|
| `capability_api_version` | Version of the register interface, major in bits 31:16, minor in bits 15:0. The value is `0x00010000`, version 1.0 |
| `capability_features`    | One bit per optional feature, see the next table                   |
| `capability_pcie_config` | PCIe speed (bits 1:0, Gen1 to Gen4), lanes (bits 3:2, x1 to x8), PTM (bit 4), DMA channels minus one (bits 6:5) |
| `capability_eth_config`  | Ethernet speed (bits 1:0), PTP (bit 2), PTP RFIC clock (bit 3)     |
| `capability_sata_config` | SATA generation (bits 1:0), mode (bits 3:2)                        |
| `capability_board_info`  | Variant (bits 1:0), JTAGBone (bit 2), Ethernet SFP (bit 3), White Rabbit SFP (bit 4), USB3 SFP (bit 5) |
| `capability_flash_image_size` | Size of a bitstream image in the SPI Flash, offset of the operational image |
| `capability_board`       | Board ID (bits 7:0, `0x00`: LiteX-M2SDR, `0x80`-`0xff`: boards outside this repository), revision (bits 15:8), RFIC type (bits 19:16, `0x0`: AD9361), RFIC count (bits 23:20), FPGA index (bits 25:24), sample bits (bits 30:26) |
| `capability_chains`      | TX/RX datapath chains (bits 3:0, one PCIe DMA channel each), chains per RFIC (bits 7:4) |

`capability_features` has these bits.

| Bit | Field                | Set when                                              |
|-----------|--------------------------------------------------------|-----------------------------------------------------------------------------------|
| 0   | `pcie`               | `--with-pcie`                                         |
| 1   | `eth`                | `--with-eth`                                          |
| 2   | `sata`               | `--with-sata`                                         |
| 3   | `gpio`               | `--with-gpio`                                         |
| 4   | `wr`                 | `--with-white-rabbit`                                 |
| 5   | `jtagbone`           | JTAGBone present                                      |
| 6   | `eth_ptp`            | `--with-eth-ptp`                                      |
| 7   | `eth_ptp_rfic_clock` | `--with-eth-ptp-rfic-clock`                           |
| 8   | `timed_tx`           | Always; timed TX also needs a host link with the TX header |
| 9   | `rfic_oversampling`  | `--with-rfic-oversampling`                            |
| 10  | `usb3`               | `--with-usb3`                                         |
| 11  | `usb3_tx_header`     | `--with-usb3`: the USB3 TX stream carries the TX header |
| 12  | `stream_counters`    | Always: the RFIC stream loss counters are present     |
| 13  | `eth_tx_header`      | `--with-eth`: the Ethernet TX stream carries the TX header |
| 14  | `eth_tx_status`      | `--with-eth`: the Ethernet TX FIFO level and dropped datagrams are readable |
| 19  | `dfx`                | `--with-dfx` ([Reconfigurable processing](#streaming-dfx)) |

The configuration registers are meaningful only when the matching feature bit is set. The PCIe
speed field is 0 for Gen1 and 1 for Gen2; the lanes field is 0, 1 or 2 for x1, x2 or x4.

The Ethernet speed field is 0, 1 or 2 for 1 Gbps, 2.5 Gbps or 5 Gbps. The SATA mode is always 2,
read and write.

The library reads these registers when it opens a board, and `m2sdr_util info` prints them. A
feature that is absent is reported as unsupported instead of failing on a missing register.

The `timed_tx` bit says that the registers of the gate exist, not that the gate can be used: see
[Contract with the host](#streaming-timed-tx-contract).

## Flash and multiboot {#soc-flash}

The configuration flash holds two bitstreams so that a failed update does not leave the board
without a working design. The platform is created with `build_multiboot=True` and every build
produces three images.

| File                        | Flash offset | Role                                                |
|-----------------------------------------------------------------------|-------------------------------|-----------------------------------------------|
| `<build>.bin`               | `0x000000`   | Single image, written by `--flash`                  |
| `<build>_fallback.bin`      | `0x000000`   | First image loaded; jumps to the operational image  |
| `<build>_operational.bin`   | `0x800000`   | Image used in normal operation                      |

The fallback image contains the address of the operational image and the FPGA loads the
operational image from it. The two multiboot images are built with the configuration fallback
enabled and a configuration watchdog; the single image is not. When the operational image is
missing or corrupt, the FPGA returns to the fallback image, which holds the same design.

The image size is 8 MiB, `0x800000`, for the XC7A200T (`Platform.image_size`).

`--flash-multiboot` writes the two images over JTAG and verifies them. The host can also update
the operational image through the host link, without a JTAG cable, because the flash is
reachable from the registers:

- The SPI flash core runs the flash at 25 MHz (`flash`), with a separate register for the chip
  select (`flash_cs_n`).
- The configuration access port can restart the FPGA configuration from a register write
  (`icap`, with its reload command), so the new image is loaded without a power cycle.

The image size is also exported to the software as the constant `FLASH_IMAGE_SIZE`. The update
procedure for a release image is in [Getting started](#getting-started).

All bitstreams are compressed, use the four-wire SPI mode at a configuration rate of 33 MHz,
except the fallback image which uses the single-wire mode, and pull the unused pins down.

## Monitoring and identity {#soc-xadc}

The system monitor reads the die temperature and the supply voltages of the FPGA (`xadc`). The
registers hold raw 12-bit values that the utilities convert.

| Register            | Quantity                       |
|------------------------------------------------------------------------------------|------------------------------------------------------------------|
| `xadc_temperature`  | Die temperature                |
| `xadc_vccint`       | Core supply                    |
| `xadc_vccaux`       | Auxiliary supply               |
| `xadc_vccbram`      | Block RAM supply               |

The bitstream also enables the over-temperature shutdown of the FPGA, so a board without enough
cooling powers its FPGA down instead of overheating. [Hardware](#hardware) gives the thermal
recommendations.

The device identifier of the FPGA is read through `dna_id`. It is unique to each FPGA: the
utilities use it as a serial number, and the PTP core derives its clock identity from it.

## Status LED {#soc-led}

The board has one user LED and the gateware uses its brightness to show three things at once:
whether the design is ready, the PPS, and the traffic (`StatusLed`).

| Layer      | Condition                                        | Effect                                      |
|----------------------------|----------------------------------------------------------------------|-----------------------------------------------------|
| Not ready  | Board time stopped or zero, or no host link up   | Double pulse every second                   |
| Ready      | Board time running, one host link up             | Slow, dim breathing                         |
| PPS        | Pulse of the internal PPS generator              | Bright flash of 80 ms                       |
| Activity   | Samples moving on the TX or RX stream            | Bright flashes of 10 ms, every 40 ms        |

The brightest layer wins at each instant. The host link condition only applies to the links the
bitstream contains, PCIe and Ethernet: a build without any of them is ready as soon as the board
time runs.

The LED can also be driven by hand for tests, with three registers. The script
`scripts/test_led.py` uses them.

| Register        | Role                                                       |
|--------------------------------|------------------------------------------------------------------|
| `leds_control`  | Manual mode: every input is replaced by a register bit     |
| `leds_pulse`    | Injects single events                                      |
| `leds_status`   | Brightness level                                           |

## GPIO {#soc-gpio}

The GPIO block gives the host digital inputs and outputs that are sampled with the RFIC clock,
so they line up with the samples. It is built with `--with-gpio` and uses the two test points
TP1 and TP2 of the board, which is why the option excludes a PPS input on these test points.

The register `gpio_control` has three bits.

| Bit | Field      | Role                                                                    |
|-----------|-----------------------|----------------------------------------------------------------------------------|
| 0   | `enable`   | Inserts the GPIO bits in the RX samples and extracts them from the TX samples |
| 1   | `source`   | Selects what drives the pins, see the next table                        |
| 2   | `loopback` | Returns the outputs to the inputs inside the FPGA, for tests            |

The block has two sources.

| `source` | Mode             | Outputs come from                 | Inputs go to                      |
|------------------------|----------------------------|------------------------------------------------------|---------------------------------------------|
| 0        | Stream           | Spare bits of the TX samples      | Spare bits of the RX samples      |
| 1        | Register         | `gpio__o` and `gpio_oe`           | `gpio__i`                         |

The stream mode uses the fact that a sample of the AD9361 has 12 bits and travels in a 16-bit
field. In the TX stream, bits 15:12 of the I field carry four output values and bits 15:12 of the
Q field carry the four output enables.

In the RX stream, bits 15:12 of the I field carry the four input values and bits 15:12 of the Q
field are zero.

Each channel slot of a sample word has its own four bits. The first slot is driven on the first
edge of the RFIC clock and the second slot on the second edge, with double data rate input/output
cells.

The host must mask bits 15:12 of the RX samples whenever `enable` is set, in both sources, since
they no longer extend the sign. In register mode the RX samples carry the GPIO inputs too, and
the pins are driven even when `enable` is 0.

The logic handles four bits; the platform connects two pins, so bits 0 and 1 reach TP1 and TP2.
The stream mode needs the SC16 format: the SC8 format has no spare bits.

The GPIO stages work on one group of samples, 64 bits, in the `rfic` domain, between the PHY and
the converters of the oversampling build. The stream mode therefore applies to each group in both
builds.

## Probes {#soc-probes}

A LiteScope logic analyzer can be added to a build to capture internal signals. The probe
options are mutually exclusive: one bitstream has at most one analyzer, at location 31 of the
register map.

| Option                     | Signals                                              | Clock domain  | Depth |
|------------------------------------------------------------------|--------------------------------------|--------------------------------|--------------|
| `--with-pcie-probe`        | PCIe reset, reference clock, link rate, width, LTSSM | `sys`         | 4096  |
| `--with-pcie-dma-probe`    | PPS, DMA sink and source, synchronizer, header resets | `sys`        | 1024  |
| `--with-si5351-i2c-probe`  | I2C pins, master streams, sequencer                  | `sys`         | 4096  |
| `--with-eth-phy-rx-probe`  | Two raw 10-bit RX symbols of the Ethernet PHY        | `eth_rx_half` | 4096  |
| `--with-eth-tx-probe`      | Stream entering the Ethernet TX streamer             | `sys`         | 1024  |
| `--with-eth-tx-gate-probe` | Timed-TX gate, TX and RFIC FIFO levels, loss counters, RFIC TX underflow | `sys` | 8192 |
| `--with-ad9361-spi-probe`  | SPI pins of the AD9361                               | `sys`         | 4096  |
| `--with-ad9361-data-probe` | PHY TX and RX samples, PRBS synchronisation          | `rfic`        | 4096  |

The signal list of a build is written to `test/analyzer.csv`. `BaseSoC` also has a method for a
probe on the SATA DMA bus, `add_pcie_slave_probe()`, which has no command line option yet. The use
of the probes is described in [Debugging](#debugging).

## Build name and timing {#soc-build}

The build directory is named after the options, so that several configurations can live side by
side under `build/`. The name starts with `litex_m2sdr_<variant>` and receives one suffix per
option, for example `_pcie_x1`, `_eth`, `_eth_2500basex`, `_ptp`, `_sata`, `_usb3`, `_white_rabbit` or
`_rfic_oversampling`.

The 125 MHz system clock is the critical domain of the design. The script asks Vivado for the
timing-oriented placement and routing directives and for the physical optimisation passes after
placement and after routing. Synthesis directives are left at their defaults.

> A bitstream that does not meet timing must not be loaded. A marginal design can sample the
> AD9361 interface wrongly, and the symptom is an RFIC that looks dead.

The constraints follow one pattern. The board clocks get a period in the platform
(`Platform.do_finalize()`), the RFIC clock gets the period that matches the build, and each pair
of unrelated clocks is declared asynchronous with a guarded command that does nothing when one of
the clocks does not exist in the build.

Slow pins such as SPI, I2C and the control pins of the AD9361 are excluded from timing.

The period of the RFIC clock depends on the configuration (`get_rfic_clk_freq()`).

| Build                          | RFIC clock constraint | Sizing case                    |
|----------------------------------------------------------|--------------------------------------------|------------------------------------------------|
| PCIe or SATA, standard         | 245.76 MHz            | 2T2R at 61.44 MSPS             |
| PCIe, oversampling             | 491.52 MHz            | 2T2R at 122.88 MSPS            |
| Ethernet 1000BASE-X            | 122.88 MHz            | 2T2R at 30.72 MSPS, SC8        |
| Ethernet 2500BASE-X, 5GBASE-R  | 245.76 MHz            | 2T2R at 61.44 MSPS, SC8        |

The Ethernet builds are limited by the rate of the link, not by the RFIC, so their constraint is
relaxed to the highest sample rate the link can carry. The function returns the Ethernet value
before it looks at the oversampling option, one reason why the two
[must not be combined](#soc-rules).

## In the code {#soc-code}

| File                                  | Content                                                     |
|-------------------------------------------------------------------------------------------------|-----------------------------------------------------|
| `litex_m2sdr.py`                      | `BaseSoC`, probes, `main()` with the options                |
| `litex_m2sdr/boards/base.py`          | `SDRBoard`: hooks of `BaseSoC` for what differs per board   |
| `litex_m2sdr/boards/m2sdr.py`         | `M2SDRBoard` and its `CRG`, SI5351, time clock, PPS, Flash  |
| `litex_m2sdr/gateware/constraints.py` | Guarded Vivado timing exceptions                            |
| `litex_m2sdr_platform.py`             | Pins, M.2 connector, bitstream settings, programmer         |
| `litex_m2sdr/gateware/capability.py`  | `Capability`                                                |
| `litex_m2sdr/gateware/led.py`         | `StatusLed` and its effect helpers                          |
| `litex_m2sdr/gateware/gpio.py`        | `GPIO`, `GPIORXPacker`, `GPIOTXUnpacker`                    |
| `test/test_cli_args.py`               | Option rules, clock policy, lane placement                  |
| `test/test_capability.py`, `test_led.py`, `test_gpio.py` | Unit tests of the blocks                 |

## Where to go next {#soc-next}

[The RFIC interface](#rfic) follows the samples to the pins of the AD9361, and
[Streaming](#streaming) follows them to the host.
