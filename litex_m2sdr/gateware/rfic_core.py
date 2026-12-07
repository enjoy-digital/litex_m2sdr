#
# This file is part of LiteX-M2SDR.
#
# Copyright (c) 2026 Enjoy-Digital <enjoy-digital.fr>
# SPDX-License-Identifier: BSD-2-Clause

"""RFIC core interface: what BaseSoC uses of an RFIC core (AD9361RFIC, or the RFIC of a board).

BaseSoC builds one datapath chain per stream port of the RFIC cores (``ports``: the core itself by
default, several RFICStreamPort for a core with several 2T2R streams, ex a 4T4R RFIC), each with its
TX/RX header, host loopback and DMA: chain 0 is the historical one (crossbar to PCIe/Ethernet/SATA/
USB3, through the add_rfic_datapath() extension hook), chains k>=1 use header{k}/txrx_loopback{k}
and PCIe DMA k.

Streams (sys clock domain, ``dma_layout(data_width)``):
- ``sink``   : TX samples to the RFIC.
- ``source`` : RX samples from the RFIC.
  Samples are SC16 words, I/Q interleaved per channel and channels in order (2 channels:
  I0 Q0 I1 Q1 per 64 bits), ``sample_bits`` significant bits (sign-extended).

Controls/Status:
- ``tx_fifo_no_priming`` : Signal (sys, input) TX header enabled: frames wait in the timed-TX gate,
  the TX FIFO does not wait for priming.
- ``rx_format_reset``    : Signal (sys, input) re-aligns the RX sample format (packed modes) on the
  host stream start, or None.
- ``meas_clk``           : clock measured by the SoC clock measurement (clk3).

Methods:
- ``add_tx_gating(lead)``             : RF TX enable from the timed TX bursts (``lead``: sys input,
  a burst airs within the lead time).
- ``add_timing_constraints(platform)``: clocks/IO exceptions of the core.
"""

from migen import *

from litex.gen import *

from litex.soc.interconnect import stream

from litepcie.common import dma_layout

# RFIC Core ----------------------------------------------------------------------------------------

class RFICCore(LiteXModule):
    # Description (capability board register, host software).
    rfic_type   = None # litex_m2sdr.boards.base.RFIC_TYPE_xxx.
    sample_bits = 12   # Significant bits of the SC16 samples.
    nchannels   = 2    # Channels per direction.

    @property
    def data_width(self):
        return len(self.sink.data)

    @property
    def rx_format_reset(self):
        return None

    @property
    def meas_clk(self):
        return ClockSignal("sys")

    def add_tx_gating(self, lead):
        pass

    def add_timing_constraints(self, platform):
        pass

    @property
    def ports(self):
        """Stream ports of the core, one datapath chain each (default: the core itself)."""
        return [self]

# RFIC Stream Port ---------------------------------------------------------------------------------

class RFICStreamPort(LiteXModule):
    """One 2T2R stream of a multi-stream RFIC core (one datapath chain), same interface as RFICCore
    for the chain (sink/source in sys, tx_fifo_no_priming, add_tx_gating)."""
    def __init__(self, data_width=128):
        self.sink   = stream.Endpoint(dma_layout(data_width)) # TX samples (sys).
        self.source = stream.Endpoint(dma_layout(data_width)) # RX samples (sys).
        self.tx_fifo_no_priming = Signal()
        self.tx_gating_lead     = None # TX gating lead of the chain header (see add_tx_gating).

    @property
    def data_width(self):
        return len(self.sink.data)

    @property
    def rx_format_reset(self):
        return None

    @property
    def ports(self):
        return [self]

    def add_tx_gating(self, lead):
        self.tx_gating_lead = lead
