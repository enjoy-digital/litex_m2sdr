#
# This file is part of LiteX-M2SDR.
#
# Copyright (c) 2026 Enjoy-Digital <enjoy-digital.fr>
# SPDX-License-Identifier: BSD-2-Clause

"""Example of a board module (doc/manual/18_adding_a_board.md).

A board outside this repository is an SDRBoard subclass registered with register_board(), in a
module given to litex_m2sdr.py with --board-module:

    ./litex_m2sdr.py --board-module=doc/examples/example_board.py --board=example --revision=r01 --with-pcie

To stay buildable without other hardware, this example runs on the LiteX-M2SDR hardware
(platform, clocking, PCIe of M2SDRBoard) and replaces the AD9361 by a stand-in RFIC core: TX
samples looped back to RX, 16-bit samples, with one control register. A real board gives its own
platform and hooks (create_platform(), create_crg(), ...) and its RFIC core.
"""

from migen import *

from litex.gen import *

from litex.soc.interconnect     import stream
from litex.soc.interconnect.csr import *

from litepcie.common import dma_layout

from litex_m2sdr.boards             import register_board
from litex_m2sdr.boards.base        import SDRBoard, BOARD_ID_EXTERNAL, RFIC_TYPE_EXTERNAL
from litex_m2sdr.boards.m2sdr       import M2SDRBoard
from litex_m2sdr.gateware.rfic_core import RFICCore

# Example RFIC Core --------------------------------------------------------------------------------

class ExampleRFIC(RFICCore):
    """Stand-in RFIC core: TX samples looped back to RX when enabled (RFICCore interface)."""
    rfic_type   = RFIC_TYPE_EXTERNAL
    sample_bits = 16

    def __init__(self, data_width=64):
        self.sink   = stream.Endpoint(dma_layout(data_width)) # TX samples (sys).
        self.source = stream.Endpoint(dma_layout(data_width)) # RX samples (sys).
        self.tx_fifo_no_priming = Signal()
        self.control = CSRStorage(fields=[
            CSRField("loopback", size=1, offset=0, reset=1, description="TX to RX loopback."),
        ])

        # # #

        self.comb += If(self.control.fields.loopback,
            self.sink.connect(self.source),
        ).Else(
            self.sink.ready.eq(1),
        )

# Example Board ------------------------------------------------------------------------------------

class ExampleBoard(M2SDRBoard):
    # Identity.
    name        = "example"
    board_id    = BOARD_ID_EXTERNAL
    revision_id = 1

    # Features: PCIe only.
    features    = {"pcie"}
    pcie_lanes  = [1, 2, 4]

    # RFIC.
    rfic_type   = RFIC_TYPE_EXTERNAL
    sample_bits = 16

    # CSR locations of the board blocks (reserved board locations: 50-56, 60-63).
    csr_map     = {"example_rfic": 50}

    def __init__(self, revision=None):
        M2SDRBoard.__init__(self, variant="m2")
        self.revision = revision

    # SDRBoard identity (M2SDRBoard names its builds by variant).
    ident      = SDRBoard.ident
    build_name = SDRBoard.build_name

    # RFICs: the factory returns the core, BaseSoC adds it (see the naming rule of SDRBoard).
    def create_rfics(self, soc, sys_clk_freq):
        return [("example_rfic", ExampleRFIC(data_width=self.datapath_width()))]

register_board("example", ExampleBoard)
