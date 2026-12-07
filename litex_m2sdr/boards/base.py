#
# This file is part of LiteX-M2SDR.
#
# Copyright (c) 2026 Enjoy-Digital <enjoy-digital.fr>
# SPDX-License-Identifier: BSD-2-Clause

"""SDR board descriptor: what differs between the boards running the LiteX-M2SDR gateware.

BaseSoC (litex_m2sdr.py) builds the parts that are common to all the boards (time/PPS, host
links, capability, TX/RX datapath, LEDs, probes...) and calls the hooks of its board for the
rest: platform, clocking (CRG, clock chips), time clock, PPS input, SPI Flash, PCIe pads and
transceiver locations, board IOs, board timing constraints, measured clocks.
"""

from migen import *

from litex.soc.cores.gpio      import GPIOOut
from litex.soc.cores.spi_flash import S7SPIFlash

from litex_m2sdr.gateware.time import TimeGenerator

# Board --------------------------------------------------------------------------------------------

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
    name        = None             # Name on the command line (--board).
    variant     = "m2"             # Capability variant (carrier of the LiteX-M2SDR).

    # Features: host links and options the board supports, checked by BaseSoC.
    # (pcie, pcie_ptm, eth, sata, usb3, wr, gpio, pps_input).
    features    = {"pcie"}
    pcie_lanes  = [1]              # Supported PCIe lane counts.

    def __del__(self):
        # Migen's tracer skips the objects with a __del__ method when it names signals from the
        # stack (migen/fhdl/tracer.py, trace_back): the frames of the board methods then do not add
        # the board class to the names of the gateware their factories return (see class docstring).
        pass

    # Identity -------------------------------------------------------------------------------------

    def ident(self):
        return f"LiteX-M2SDR SoC / {self.name} board"

    def build_name(self):
        return f"litex_{self.name}"

    # Checks ---------------------------------------------------------------------------------------

    def check(self, with_pcie=False, with_pcie_ptm=False, pcie_lanes=1, with_eth=False,
        with_sata=False, with_usb3=False, with_white_rabbit=False, with_gpio=False, **kwargs):
        """Reject the options the board does not support (BaseSoC keyword arguments)."""
        options = {
            "pcie"     : ("PCIe",         with_pcie),
            "pcie_ptm" : ("PCIe PTM",     with_pcie_ptm),
            "eth"      : ("Ethernet",     with_eth),
            "sata"     : ("SATA",         with_sata),
            "usb3"     : ("USB3",         with_usb3),
            "wr"       : ("White Rabbit", with_white_rabbit),
            "gpio"     : ("GPIO",         with_gpio),
        }
        for feature, (description, enabled) in options.items():
            if enabled and feature not in self.features:
                raise ValueError(f"{description} is not supported on the {self.name} board.")
        if with_pcie and pcie_lanes not in self.pcie_lanes:
            raise ValueError(f"The {self.name} board supports PCIe x{'/x'.join(map(str, self.pcie_lanes))}: "
                f"use --pcie-lanes={self.pcie_lanes[0]}.")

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

    # PCIe -----------------------------------------------------------------------------------------

    def request_pcie_pads(self, platform, pcie_lanes):
        return platform.request(f"pcie_x{pcie_lanes}")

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
