#
# This file is part of LiteX-M2SDR.
#
# Copyright (c) 2026 Enjoy-Digital <enjoy-digital.fr>
# SPDX-License-Identifier: BSD-2-Clause

"""RFIC core interface: what BaseSoC uses of an RFIC core (AD9361RFIC, or the RFIC of a board).

BaseSoC connects the RFIC core to the TX/RX header, the host loopback and the crossbar to the host
links (PCIe/Ethernet/SATA/USB3), through the add_rfic_datapath() extension hook.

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
