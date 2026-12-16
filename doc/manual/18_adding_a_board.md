# Adding a board {#adding-a-board}

The gateware and the software of this project can run on boards other than the LiteX-M2SDR. A
board brings its FPGA platform, its clocking and its RFIC; the project brings the rest: host
links, board time, timestamps, timed TX, DMA, registers, library, utilities and SoapySDR driver.
This chapter is for the developer of such a board, which can live in a package of its own.

## At a glance {#board-glance}

| Item | Value |
|---------------------|-------------------------------------------------------------------------------|
| Board descriptor | Subclass of `SDRBoard` (`litex_m2sdr/boards/base.py`) |
| Registration | `register_board(name, cls)`, module given with `--board-module` |
| RFIC core | Subclass of `RFICCore` (`litex_m2sdr/gateware/rfic_core.py`) |
| Capability IDs | Board ID `0x80`-`0xff`, RFIC type `0x8`-`0xf` |
| Register locations | Board blocks at locations 50-56 and 60-63 |
| Host software | libm2sdr RFIC backend, `m2sdr_rfic_register()` |
| Example | `doc/examples/example_board.py`, `doc/examples/example_rfic_backend.c` |

## What a board provides {#board-overview}

The SoC is the same for every board (`BaseSoC`, `litex_m2sdr/soc.py`). It asks its board for
what differs through a board descriptor, an object with attributes and methods. The descriptor of
the LiteX-M2SDR is `M2SDRBoard`; another board subclasses `SDRBoard` and overrides what it has.

The steps of a new board:

1. Describe the board: identity, supported host links, RFIC, register locations.
2. Give its platform and clocking: pins, clock and reset generator, time clock.
3. Write its RFIC core, with the interface of `RFICCore`.
4. Register the board, and build it with `--board-module` and `--board`.
5. Write the libm2sdr backend of its RFIC, registered by the application.

## The board descriptor {#board-descriptor}

The attributes describe the board. The SoC reads them to check the options of a build and to
fill the [capability registers](#soc-capability), from which the host software learns the board.

| Attribute | Meaning |
|-------------------------------|---------------------------------------------------------------------|
| `name` | Name of the board on the command line (`--board`) |
| `board_id`, `revision_id` | Board ID and revision of the capability board register |
| `features` | Host links and options the board supports: `pcie`, `eth`, `sata`, `usb3`, ... |
| `pcie_lanes`, `pcie_gens` | Supported PCIe lanes and generations, the first one is the default |
| `fpga_family` | `s7` (7-Series), `usp` (UltraScale+), or the name of another family |
| `toolchains` | FPGA toolchains (`--toolchain`), the first one is the default |
| `rfic_type`, `rfic_count`, `rfic_streams`, `sample_bits` | RFIC of the board, see [RFIC core](#board-rfic) |
| `csr_map`, `csr_address_width` | Register locations of the board blocks, see [Register locations](#board-csr) |

The board revision is a constructor argument (`--revision`). It goes into the build name, and
the board can use it to select pins or parts.

The methods are of two kinds. A factory (`create_*`) returns a block, or None when the board has
none: the SoC stores it under a fixed name. A hook (`connect_*`, `add_*`) only wires the SoC:
connections, pads, constraints.

| Method | The board gives |
|----------------------------------------|------------------------------------------------------------|
| `create_platform()` | The LiteX platform: FPGA, pins, toolchain |
| `create_crg()` | The clock and reset generator of the system clock |
| `create_si5351()`, `create_clk10_discipline()` | The clock chips of the LiteX-M2SDR, None elsewhere |
| `create_time_generator()` | The board time, on the time clock of the board |
| `create_pps_input()` | An external PPS input, if the board has one |
| `create_flash_cs_n()`, `create_flash()` | The SPI Flash of the bitstream |
| `create_icap()`, `create_xadc()`, `create_dna()` | The FPGA utilities of the family, None without them |
| `create_usb3()` | The USB3 host link: USB3-PIPE on a transceiver by default |
| `create_qpll()`                        | The QPLL shared by the transceivers, None without one      |
| `create_pcie_phy()`, `configure_pcie_phy()` | The PCIe PHY and its configuration |
| `create_rfics()` | The RFIC cores, see [RFIC core](#board-rfic) |
| `add_io()` | The board pins outside the SoC: RF switches, filters, amplifiers |
| `add_timing_constraints()` | The timing constraints of the board clocks |
| `measurement_clocks()` | The board clocks measured by the clock measurement block |

A factory returns its block directly, as `return Block(...)`. The names of the signals in the
Verilog come from the Python code that creates them, and this rule gives a board block the
names it would have in the SoC. Constraints by name then work across boards.

### USB3 link {#board-usb3}

`create_usb3()` returns the USB3 host link. The default one is the USB3-PIPE device on a
transceiver of the FPGA. A board with a USB3 chip, a FIFO bridge for example, returns a module
with the same interface: the sample streams `sink` and `source`, `tx_framed`, the enable of the RX
stream (`rx_streamer.enable`), the control register `_control` and `bus`, its master on the SoC bus.

## RFIC core {#board-rfic}

The RFIC core connects the RFIC to the sample streams of the SoC. It has the interface of
`RFICCore`, which [The RFIC interface](#rfic) describes for the AD9361.

| Member | Role |
|-------------------------------|---------------------------------------------------------------------|
| `sink` | TX samples to the RFIC, system clock domain |
| `source` | RX samples from the RFIC, system clock domain |
| `tx_fifo_no_priming` | Input: the TX header holds the frames, the TX FIFO does not wait |
| `add_tx_gating(lead)` | RF TX enable from the timed TX bursts, optional |
| `rfic_type`, `sample_bits` | RFIC type and significant bits of the samples |

The samples are SC16 words, I and Q interleaved per channel, with the channels in order. A sample
has `sample_bits` significant bits, sign-extended: 12 on the AD9361, 16 on the RFICs that use
the full width.

`create_rfics()` returns the cores as a list of names and cores. The SoC builds one datapath
chain per stream of these cores: TX/RX header, host loopback and PCIe DMA channel. A core with
several 2T2R streams, a 4T4R RFIC for example, lists them in `ports`.

| Chain | Path |
|--------------|---------------------------------------------------------------------------------|
| 0 | The historical path: crossbar to PCIe, Ethernet, SATA and USB3 |
| 1 and above | Header `header{k}`, loopback `txrx_loopback{k}` and PCIe DMA channel k |

The host finds the chain of a device in its DMA channel: `/dev/m2sdrN` is chain N. The
capability chains register gives the chain count and the streams per RFIC.

## Capability IDs {#board-ids}

The host software tells the boards apart by the capability board register. The IDs of the
boards and RFICs outside this repository are in ranges of their own.

| Field | This repository | Other boards and RFICs |
|----------------|-------------------------------------|--------------------------------------------|
| Board ID | `0x00`: LiteX-M2SDR | `0x80`-`0xff` |
| RFIC type | `0x0`: AD9361 | `0x8`-`0xf` |
| Variant | `m2`, `baseboard`, `rpi5hat` | `other` |

A bitstream built before the board register reads 0 there, as the LiteX-M2SDR. The software
configures the SI5351 clock generator only for board ID `0x00`: a board without one has a fixed
RFIC reference ([Timing](#timing)).

## Register locations {#board-csr}

Each block of registers sits at a fixed location of the CSR bus, so that the addresses of
`csr.h` stay the same from one build to the next ([Register map](#soc-csr)). The blocks of a
board take the locations reserved for boards.

| Locations | Use |
|---------------|-------------------------------------------------------------------------------------|
| 0-43, 57-59 | The SoC; 57-59 are the PCIe DMA channels 1 to 3 |
| 50-56, 60-63 | The board blocks |
| 64-127 | The board blocks, with `csr_address_width = 16` (no SATA host buffer) |

The SoC checks the board map before the build: a location outside the board ranges, or used
twice, stops it. The committed `csr.h` is a superset of the reference builds
(`scripts/gen_csr_superset.py`); a board outside this repository keeps the header of its own.

## Registering and building {#board-build}

A board registers itself under its name, in a Python module. The build script imports the module
given with `--board-module`, a module name or a `.py` file, before it reads `--board`.

```python
from litex_m2sdr.boards      import register_board
from litex_m2sdr.boards.base import SDRBoard

class MyBoard(SDRBoard):
    name = "my_board"
    ...

register_board("my_board", MyBoard)
```

```sh
./litex_m2sdr.py --board-module=my_boards.py --board=my_board --revision=r01 --with-pcie --build
```

The example of `doc/examples/example_board.py` is buildable as it is. It runs on the LiteX-M2SDR
hardware, replaces the AD9361 by a stand-in RFIC core with one register block at location 50,
and loops TX back to RX. The tests build it and check its capability registers.

```sh
./litex_m2sdr.py --board-module=doc/examples/example_board.py --board=example --with-pcie
```

A board package with software of its own keeps the generated headers there and builds out of
this repository: `--software-dir`, `--output-dir` and `--csr-csv` ([Building the
gateware](#building-gateware)).

`BaseSoC` takes the board as an argument too, for a script of the board package:
`BaseSoC(board=MyBoard(revision="r01"), with_pcie=True)`.

## Host software {#board-software}

The kernel driver, the transports and the streaming are the same for every board. The RF part of
the library dispatches to an RFIC backend: the AD9361 code for RFIC type `0x0`, the backend
registered for the type otherwise ([RFIC backends](#sw-lib-rfic)).

A backend is a table of functions, `struct m2sdr_rfic_ops`, registered by the application before
`m2sdr_open()` with `m2sdr_rfic_register()`, with the name of the board ID
(`m2sdr_board_register_name()`) and, when the FPGA is not a 7-Series, the scaling of its sensors
(`m2sdr_board_register_sensors()`). A function left NULL returns `M2SDR_ERR_UNSUPPORTED`. `doc/examples/example_rfic_backend.c` is the backend of the example
board.

| Function | Role |
|------------------------------|----------------------------------------------------------------------|
| `get_info` | Channels, sample bits, ranges, profile sample rates, RX AGC |
| `apply_config` | Full bring-up: clock chips, RFIC, data link |
| `set_frequency`, `set_sample_rate`, `set_bandwidth`, `set_gain`, ... | Run-time settings |
| `list_antennas`, `set_antenna`, `get_antenna` | RF ports, on a board with several per channel |
| `set_data_loopback`, `get_data_loopback` | TX to RX loopback in the RFIC core |
| `set_sample_format` | Sample format of the RFIC core, SC16 only when NULL |
| `close` | Release of the backend state |

A board with another USB device than the USB3-PIPE one registers its link before the first open, with
`liteusb_register_link()` (`liteusb.h`): the VID:PID, the Bulk endpoints of the samples, and the
functions that reach the SoC bus through the chip. The devices are then found as the others (`usb:`).

Over USB, each register access is a round trip. `m2sdr_reg_batch()` takes a sequence of writes, reads
and polls, which a link can send in one transfer: an RFIC backend uses it for its SPI accesses.

The SoapySDR driver configures a backend RFIC through the library. Its sample rates and ranges
come from `get_info` ([SoapySDR](#fw-soapy)), any rate of the range when the RFIC has no profile
rates, and its antennas from `list_antennas`. The utilities that program the AD9361 or the SI5351
directly are for the LiteX-M2SDR.

## In the code {#board-code}

| File | Content |
|------|---------|
| `litex_m2sdr/boards/base.py` | `SDRBoard`, capability IDs, register locations |
| `litex_m2sdr/boards/__init__.py` | Board registry |
| `litex_m2sdr/boards/m2sdr.py` | The LiteX-M2SDR descriptor, a complete example |
| `litex_m2sdr/gateware/rfic_core.py` | `RFICCore`, `RFICStreamPort` |
| `litex_m2sdr/soc.py` | `BaseSoC` and its calls to the board |
| `libm2sdr/m2sdr_rfic.h` | Backend table and registration |
| `doc/examples/` | Example board and backend |
| `test/test_example_board.py` | Build of the example board, compile of its backend |

## Where to go next {#board-next}

[The SoC](#soc) describes the blocks every board gets, [The RFIC interface](#rfic) the core of the
LiteX-M2SDR, [Building the gateware](#building-gateware) the build flow and the extension of the
datapath, and [Software](#software) the library the backend plugs into.
