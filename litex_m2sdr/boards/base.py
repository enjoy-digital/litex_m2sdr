#
# This file is part of LiteX-M2SDR.
#
# Copyright (c) 2026 Enjoy-Digital <enjoy-digital.fr>
# SPDX-License-Identifier: BSD-2-Clause

"""SDR board descriptor: what differs between the boards running the LiteX-M2SDR gateware.

BaseSoC (litex_m2sdr/soc.py) builds the parts that are common to all the boards (time/PPS, host
links, capability, TX/RX datapath, LEDs, probes...) and calls the hooks of its board for the
rest: platform, clocking (CRG, clock chips), time clock, PPS input, SPI Flash, PCIe pads and
transceiver locations, board IOs, board timing constraints, measured clocks.
"""

from migen import *

from litex.soc.cores.gpio      import GPIOOut
from litex.soc.cores.spi_flash import S7SPIFlash
from litex.soc.cores.icap      import ICAP
from litex.soc.cores.xadc      import S7SystemMonitor
from litex.soc.cores.dna       import S7DNA

from litepcie.phy.s7pciephy import S7PCIEPHY

from litex_m2sdr.gateware.time import TimeGenerator
from litex_m2sdr.gateware.qpll import SharedQPLL
from litex_m2sdr.gateware.usb3 import USB3, USB3_VID, USB3_PID
from litex_m2sdr.gateware.pcie import add_s7_pcie_timing_constraints

# Capability IDs -----------------------------------------------------------------------------------

# Board IDs and RFIC types of the capability board register. The boards and RFICs supported outside
# this repository use the external ranges.
BOARD_ID_M2SDR     = 0x00
BOARD_ID_EXTERNAL  = 0x80 # 0x80-0xff.

RFIC_TYPE_AD9361   = 0x0
RFIC_TYPE_EXTERNAL = 0x8  # 0x8-0xf.

# CSR Locations ------------------------------------------------------------------------------------

# CSR locations reserved for the blocks of the boards (SDRBoard.csr_map): 50-56 and 60-63, and all
# the locations above 63 with csr_address_width=16. The SoC uses 0-43 and 57-59 (extra PCIe DMA
# channels); the blocks that are not in the CSR map (main, pps_in) take the first free locations,
# from 42 (see doc/manual/07_soc.md).
BOARD_CSR_LOCATIONS = [*range(50, 57), *range(60, 64)]

# SDR Board ---------------------------------------------------------------------------------------

class SDRBoard:
    """SDR board descriptor.

    Naming rule (Migen): the names of the signals in the generated Verilog come from the Python stack
    at their creation. To give the gateware of a board the names it would have if it was created in
    BaseSoC.__init__ (stable names across boards/refactors, constraints by name), the board does not
    create gateware in its own frames:
    - Factories (create_*) return the module directly (``return Module(...)``) and BaseSoC stores it
      (``self.x = board.create_x(self)``); they return None when the board does not have it.
    - Hooks (connect_*, add_*) only wire the SoC (comb, bus, pads, constraints).
    The SoC is passed as ``soc``, never as ``self``.
    """
    # Identity.
    name        = None              # Name on the command line (--board).
    variant     = "other"           # Capability variant (carrier of the LiteX-M2SDR, "other" elsewhere).
    board_id    = BOARD_ID_EXTERNAL # Capability board ID (BOARD_ID_xxx).
    revision_id = 0                 # Capability board revision (board specific).
    fpga_index  = 0                 # FPGA index on multi-FPGA boards (0: main FPGA).

    # Features: host links and options the board supports, checked by BaseSoC.
    # (pcie, pcie_ptm, eth, sata, usb3, wr, gpio, pps_input, rfic_oversampling).
    features    = {"pcie"}
    pcie_lanes  = [1]              # Supported PCIe lane counts (first: default).
    pcie_gens   = [2, 1]           # Supported PCIe generations (first: default).

    # FPGA family ("s7": 7-Series, "usp": UltraScale+) and default system clock (None: from the
    # host links, see litex_m2sdr/soc.py).
    fpga_family  = "s7"
    sys_clk_freq = None

    # FPGA toolchains (first: default).
    toolchains   = ["vivado", "openxc7"]

    # CSR bus address width: 15 gives 64 locations of 0x800 bytes (0x20000, the SATA host buffer
    # follows), 16 gives 128 locations on the boards that need more blocks (no SATA there). The
    # addresses of the blocks (location * 0x800) do not depend on it.
    csr_address_width = 15

    # CSR locations of the board blocks ({name: location}, locations from BOARD_CSR_LOCATIONS).
    csr_map           = {}

    # RFIC.
    rfic_type    = RFIC_TYPE_AD9361
    rfic_count   = 1
    rfic_streams = 1               # TX/RX chains per RFIC (2T2R streams of a 4T4R RFIC...).
    sample_bits  = 12              # Significant bits of the SC16 samples.

    @property
    def chain_count(self):
        """TX/RX datapath chains (one PCIe DMA channel each)."""
        return self.rfic_count*self.rfic_streams

    def __init__(self, revision=None):
        self.revision = revision # Board revision (--revision), board specific.

    def __del__(self):
        # Migen's tracer skips the objects with a __del__ method when it names signals from the
        # stack (migen/fhdl/tracer.py, trace_back): the frames of the board methods then do not add
        # the board class to the names of the gateware their factories return (see class docstring).
        pass

    # Identity -------------------------------------------------------------------------------------

    def ident(self):
        return f"LiteX-M2SDR SoC / {self.name} board"

    def build_name(self):
        r = f"litex_{self.name}"
        if self.revision is not None:
            r += f"_{self.revision}"
        return r.replace("-", "_") # Build name is the Verilog top module name.

    # Checks ---------------------------------------------------------------------------------------

    def check(self, with_pcie=False, with_pcie_ptm=False, pcie_lanes=1, with_eth=False,
        with_sata=False, with_usb3=False, with_white_rabbit=False, with_gpio=False,
        with_rfic_oversampling=False, **kwargs):
        """Reject the options the board does not support (BaseSoC keyword arguments)."""
        options = {
            "pcie"              : ("PCIe",              with_pcie),
            "pcie_ptm"          : ("PCIe PTM",          with_pcie_ptm),
            "eth"               : ("Ethernet",          with_eth),
            "sata"              : ("SATA",              with_sata),
            "usb3"              : ("USB3",              with_usb3),
            "wr"                : ("White Rabbit",      with_white_rabbit),
            "gpio"              : ("GPIO",              with_gpio),
            "rfic_oversampling" : ("RFIC oversampling", with_rfic_oversampling),
        }
        for feature, (description, enabled) in options.items():
            if enabled and feature not in self.features:
                raise ValueError(f"{description} is not supported on the {self.name} board.")
        toolchain = kwargs.get("toolchain", self.toolchains[0])
        if toolchain not in self.toolchains:
            raise ValueError(f"The {self.name} board supports the {'/'.join(self.toolchains)} toolchain(s): "
                f"use --toolchain={self.toolchains[0]}.")
        pcie_gen = kwargs.get("pcie_gen", self.pcie_gens[0])
        if with_pcie and (pcie_gen > 2) and (self.fpga_family == "s7"):
            raise ValueError(f"PCIe Gen{pcie_gen} needs an UltraScale+ FPGA.")
        if with_pcie and pcie_gen not in self.pcie_gens:
            raise ValueError(f"The {self.name} board supports PCIe Gen{'/Gen'.join(map(str, self.pcie_gens))}: "
                f"use --pcie-gen={self.pcie_gens[0]}.")
        if with_pcie and pcie_lanes not in self.pcie_lanes:
            raise ValueError(f"The {self.name} board supports PCIe x{'/x'.join(map(str, self.pcie_lanes))}: "
                f"use --pcie-lanes={self.pcie_lanes[0]}.")

    def check_csr_map(self, soc_csr_map):
        """Return the board CSR locations, checked against the SoC ones and the reserved locations."""
        for name, location in self.csr_map.items():
            if (location not in BOARD_CSR_LOCATIONS) and (location < 64):
                raise ValueError(f"CSR location {location} of {name} is not a board location "
                    f"(50-56, 60-63, or above 63).")
            if location >= 2**(self.csr_address_width - 9):
                raise ValueError(f"CSR location {location} of {name} needs a larger csr_address_width.")
            for soc_name, soc_location in soc_csr_map.items():
                if (soc_location == location) and (soc_name != name):
                    raise ValueError(f"CSR location {location} of {name} is used by {soc_name}.")
        if len(set(self.csr_map.values())) != len(self.csr_map):
            raise ValueError(f"The {self.name} board CSR map uses a location twice.")
        return self.csr_map

    # RFICs ----------------------------------------------------------------------------------------

    def datapath_width(self, with_rfic_oversampling=False):
        """Width of the RFIC sample datapath (header, loopback, crossbar, PCIe DMA)."""
        return 128 if with_rfic_oversampling else 64

    def create_rfics(self, soc, sys_clk_freq):
        """RFIC cores of the board as a list of (name, RFICCore), None for the AD9361 of BaseSoC."""
        return None

    # Platform -------------------------------------------------------------------------------------

    def create_platform(self, toolchain="vivado"):
        raise NotImplementedError

    # Clocking -------------------------------------------------------------------------------------

    def create_crg(self, soc, sys_clk_freq, **kwargs):
        raise NotImplementedError

    def create_si5351(self, soc):
        """SI5351 clock generator (M2SDR)."""
        return None

    def create_clk10_discipline(self, soc, sys_clk_freq, with_white_rabbit=False):
        """Phase discipline of the 10MHz output clock (M2SDR)."""
        return None

    def connect_clocking(self, soc):
        """Wire the clock chips/disciplines created above."""
        pass

    def create_time_generator(self, soc, sys_clk_freq):
        """Time generator on the time clock of the board (default: sys clock, no CDC)."""
        return TimeGenerator(
            clk      = ClockSignal("sys"),
            clk_freq = sys_clk_freq,
            with_csr = True,
        )

    def connect_time_generator(self, soc):
        pass

    # PPS / Flash ----------------------------------------------------------------------------------

    def create_pps_input(self, soc, pps_input):
        """External PPS input of the board (optional)."""
        return None

    def create_flash_cs_n(self, soc):
        """SPI Flash chip select, as a separate GPIO (default: cs_n of the "flash" pads).

        As on the LiteX-M2SDR, only this GPIO drives the chip select: the host keeps it low over
        the transfers of a Flash command (m2sdr_flash.c), the chip select of the SPI master is not
        connected.
        """
        self.flash_pads = soc.platform.request("flash")
        return GPIOOut(self.flash_pads.cs_n)

    def create_flash(self, soc, sys_clk_freq):
        class FlashPads: pass
        pads = FlashPads() # Flash pads without cs_n (see create_flash_cs_n).
        for name in ["mosi", "miso", "vpp", "hold"]:
            if hasattr(self.flash_pads, name):
                setattr(pads, name, getattr(self.flash_pads, name))
        return S7SPIFlash(pads, sys_clk_freq, 25e6)

    # FPGA Utilities -------------------------------------------------------------------------------
    # None on a board without them.

    def create_icap(self, soc, sys_clk_freq):
        return ICAP()

    def create_xadc(self, soc):
        return S7SystemMonitor()

    def create_dna(self, soc):
        return S7DNA()

    # Shared QPLL ----------------------------------------------------------------------------------

    def create_qpll(self, platform, **kwargs):
        """QPLL shared by the 7-Series transceivers (PCIe, Ethernet, SATA, USB3), None on a board
        without one (the PCIe PHY then uses its own PLL)."""
        return SharedQPLL(platform, **kwargs)

    # USB3 -----------------------------------------------------------------------------------------

    def create_usb3(self, soc, platform, sys_clk_freq, sfp=0, vid=USB3_VID, pid=USB3_PID, with_debug=False):
        """USB3 host link: FPGA transceiver on an SFP cage (USB3-PIPE) by default. A board with
        another USB3 device (ex: a FIFO bridge chip) returns a module with the same interface: the
        sample streams (sink, source), tx_framed, the enable of the RX stream (rx_streamer.enable),
        the control register (_control) and the master of the SoC bus (bus)."""
        return USB3(platform,
            sfp_pads     = platform.request("sfp", sfp),
            qpll_channel = soc.qpll.get_channel("usb3"),
            refclk_freq  = 125e6,
            sys_clk      = soc.crg.cd_sys.clk,
            sys_clk_freq = sys_clk_freq,
            pipe_clk     = getattr(getattr(soc.crg, "cd_usb3", None), "clk", None),
            data_width   = 64,
            vid          = vid,
            pid          = pid,
            with_debug   = with_debug,
        )

    # PCIe -----------------------------------------------------------------------------------------

    def request_pcie_pads(self, platform, pcie_lanes):
        return platform.request(f"pcie_x{pcie_lanes}")

    def pcie_phy_data_width(self, pcie_lanes):
        """Data width of the PCIe PHY (and of the LitePCIe endpoint)."""
        return {1: 64, 2: 64, 4: 128}[pcie_lanes]

    def create_pcie_phy(self, soc, pcie_lanes, pcie_gen, with_pcie_ptm=False):
        """PCIe PHY (7-Series hard IP); configured by configure_pcie_phy()."""
        return S7PCIEPHY(soc.platform, self.request_pcie_pads(soc.platform, pcie_lanes),
            data_width                = self.pcie_phy_data_width(pcie_lanes),
            bar0_size                 = 0x10_0000,
            with_ptm                  = with_pcie_ptm,
            cd                        = "sys",
            pclk_mux_direct_from_mmcm = (pcie_lanes == 1),
        )

    def configure_pcie_phy(self, soc, pcie_lanes, pcie_gen):
        phy = soc.pcie_phy
        soc.comb += ClockSignal("refclk_pcie").eq(phy.pcie_refclk)
        self.add_pcie_gt_constraints(soc, pcie_lanes)
        phy.update_config({
            "PCIe_Blk_Locn"            : "X0Y0",
            "Base_Class_Menu"          : "Wireless_controller",
            "Sub_Class_Interface_Menu" : "RF_controller",
            "Class_Code_Base"          : "0D",
            "Class_Code_Sub"           : "10",
            "Bar0_Scale"               : "Megabytes",
            "Bar0_Size"                : 1,
            "Link_Speed"               : {1: "2.5_GT/s", 2: "5.0_GT/s"}[pcie_gen],
            "Trgt_Link_Speed"          : {1: "4'h1",     2: "4'h2"}[pcie_gen],
        })

    def add_pcie_timing_constraints(self, soc, pcie_lanes):
        add_s7_pcie_timing_constraints(soc.platform, pcie_lanes=pcie_lanes)

    def add_pcie_gt_constraints(self, soc, pcie_lanes):
        pass

    # IOs / Constraints / Measurements -------------------------------------------------------------

    def add_io(self, soc):
        """Board IOs outside the common SoC (RF switches, filters...): wiring only."""
        pass

    def add_timing_constraints(self, soc, with_white_rabbit=False):
        pass

    def measurement_clocks(self, soc):
        """Board clocks measured by clk_measurement (clk2, clk4, clk5)."""
        return {"clk2": 0, "clk4": 0, "clk5": ClockSignal("clk10")}
