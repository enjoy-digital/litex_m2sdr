#
# This file is part of LiteX-M2SDR.
#
# Copyright (c) 2024-2026 Enjoy-Digital <enjoy-digital.fr>
# SPDX-License-Identifier: BSD-2-Clause

from migen import *
from migen.genlib.cdc import MultiReg, PulseSynchronizer

from litex.gen import *

from litex.soc.interconnect     import stream
from litex.soc.interconnect.csr import *

from litepcie.common import *

from litex_m2sdr.gateware.gpio      import GPIORXPacker, GPIOTXUnpacker
from litex_m2sdr.gateware.rfic_core import RFICCore

from litex_m2sdr.gateware.cdc import ClockDomainCrossingRegistered

from litex_m2sdr.gateware.ad9361.phy              import AD9361PHY
from litex_m2sdr.gateware.ad9361.phy_oversampling import AD9361OversamplingPHY
from litex_m2sdr.gateware.ad9361.spi     import AD9361SPIMaster
from litex_m2sdr.gateware.ad9361.bitmode import AD9361TXBitMode, AD9361RXBitMode
from litex_m2sdr.gateware.ad9361.bitmode import _sign_extend
from litex_m2sdr.gateware.ad9361.prbs    import AD9361PRBSGenerator, AD9361PRBSChecker
from litex_m2sdr.gateware.ad9361.prbs    import AD9361PRBS1R1TGenerator, AD9361PRBS1R1TChecker
from litex_m2sdr.gateware.ad9361.agc     import (
    AGC_DEFAULT_HIGH_THRESHOLD,
    AGC_DEFAULT_LOW_THRESHOLD,
    AGCSaturationCount,
)

# Architecture -------------------------------------------------------------------------------------
#
# The AD9361 PHY has the following simplified architecture:
#                                                                 ┌───────────────────┐
#                                                                 │                   │
#                                                                 │     SPI Core      ├──► SPI
#                                                                 │                   │
#                                                                 └───────────────────┘
#                               ┌────────────┐  ┌───┐
#                               │            │  │   │      ┌──────────────────────────┐
#                               │  RX PRBS   ◄──┤   │      │                          │
#                               │            │  │ D │      │          ┌───────────┐   │
#                               └────────────┘  │ E │      │          │  RX Data  │   │
#                                               │ M ◄──────┼──────────┤    2:1    ◄───┼── RX Data
#                ┌──────┐  ┌──────┐   ┌──────┐  │ U │      │          │    DDR    │   │
#     Source     │      │  │12-bit│   │      │  │ X │      │          └───────────┘   │
#    (To DMA) ◄──┤ BUF  ◄──┤ 8-bit◄───┤ CDC  ◄──┤   ◄─┐    │                    X6    │
#                │      │  │ mode │   │      │  │   │ │    │                          │  From AD9361
#                └──────┘  └──────┘   └──────┘  └───┘ │    │                          │
#                                                     │    │          ┌───────────┐   │
#                                                     │    │          │  RX Clk   │   │
#                                                     │    │      ┌───┤    BUF    ◄───┼── RX Clk
#                                                    T│    │      │   │           │   │
#                                                    X│    │      │   └───────────┘   │
#                                                    -│    │      │                   │
#                                                    R│    │      │                   │
#                                                    X│    │      │RFIC Clk           │
#                                                    -│    │      │                   │
#                                                    L│    │      │                   │
#                                                    o│    │      │                   │
#                                                    o│    │      │   ┌───────────┐   │
#                                                    p│    │      │   │  TX Clk   │   │
#                                                    b│    │      └───►    2:1    ├───┼─► TX Clk
#                                                    a│    │          │    DDR    │   │
#                                                    c│    │          └───────────┘   │
#                                                    k│    │                          │
#                              ┌────────────┐  ┌───┐  │    │                          │
#                              │            │  │   │  │    │                          │  To AD9361
#                              │  TX PRBS   ├──►   │  │    │                          │
#                              │            │  │   │  │    │          ┌───────────┐   │
#                              └────────────┘  │ M │  │    │          │  TX Data  │   │
#                                              │ U ├──┴────┼──────────►    2:1    ├───┼─► TX Data
#                ┌──────┐  ┌──────┐  ┌──────┐  │ X │       │          │    DDR    │   │
#    Sink        │      │  │12-bit│  │      │  │   │       │          └───────────┘   │
#   (From DMA) ──►  BUF ├──► 8-bit├──► CDC  ├──►   │       │                    X6    │
#                │      │  │ mode │  │      │  │   │       │                          │
#                └──────┘  └──────┘  └──────┘  └───┘       │            PHY           │
#                                                          └──────────────────────────┘
# - The rfic_clk is recovered from the AD9361 RX Clk through a Clk buffer.
# - The rfic_clk is used for both TX/RX.
# - 2:1 Serialization/Deserialiation is used on TX/RX.
# - RX sampling (on the FPGA) is adjusted through AD9361 registers.
# - TX sampling (on the AD931) is adjusted through AD9361 registers.
# - An optional TX-RX loopback is implemented.
# - Sink/Source stream operate in sys_clk domain @ 64-bit and are converted to/from rfic_clk.

# AD9361 RFIC --------------------------------------------------------------------------------------

class AD9361RFICStreamBypass(LiteXModule):
    def __init__(self, data_width=64):
        self.sink   = stream.Endpoint(dma_layout(data_width))
        self.source = stream.Endpoint(dma_layout(data_width))

        # # #

        self.comb += self.sink.connect(self.source)


class AD9361StreamCounters(LiteXModule):
    """Counts the words lost at the PHY (rfic domain), with the counters in the sys domain.

    RX: a word presented by the PHY (rx_valid) and not taken (rx_ready low) is lost. An event is
    the first lost word after a taken one; the lost words are counted by 16.
    TX: the PHY asks for a word (tx_ready) and gets none (tx_valid low) after having been given
    words: one event per interruption.
    """
    def __init__(self):
        self.rx_valid = Signal() # i (rfic).
        self.rx_ready = Signal() # i (rfic).
        self.tx_valid = Signal() # i (rfic).
        self.tx_ready = Signal() # i (rfic).

        self.rx_overflow_events  = Signal(32) # o (sys).
        self.rx_overflow_words   = Signal(32) # o (sys).
        self.tx_underflow_events = Signal(32) # o (sys).

        # # #

        # rfic domain: as little logic as possible (491.52MHz in the oversampling build).
        rx_dropping = Signal()
        rx_drop_cnt = Signal(4)
        rx_event    = Signal()
        rx_words16  = Signal()
        tx_had_data = Signal()
        tx_event    = Signal()
        self.sync.rfic += [
            rx_event.eq(0),
            rx_words16.eq(0),
            If(self.rx_valid,
                rx_dropping.eq(~self.rx_ready),
                If(~self.rx_ready,
                    rx_event.eq(~rx_dropping),
                    rx_drop_cnt.eq(rx_drop_cnt + 1),
                    rx_words16.eq(rx_drop_cnt == 15),
                )
            ),
            tx_event.eq(0),
            If(self.tx_ready,
                tx_had_data.eq(self.tx_valid),
                tx_event.eq(~self.tx_valid & tx_had_data),
            ),
        ]

        # sys domain: counters.
        for name, pulse, count, step in [
            ("rx_event",   rx_event,   self.rx_overflow_events,  1),
            ("rx_words16", rx_words16, self.rx_overflow_words,   16),
            ("tx_event",   tx_event,   self.tx_underflow_events, 1),
        ]:
            ps = PulseSynchronizer("rfic", "sys")
            self.add_module(name=f"{name}_ps", module=ps)
            self.comb += ps.i.eq(pulse)
            self.sync += If(ps.o, count.eq(count + step))


# AD9361 TX Sample Delay ----------------------------------------------------------------------------

class AD9361TXSampleDelay(LiteXModule):
    """Delays a sample stream by depth samples: a ring in RAM advanced on each sample (advance).
    o is the sample written depth advances ago (read before the write of the same address)."""
    def __init__(self, depth=256, width=48):
        self.advance = Signal()
        self.i       = Signal(width)
        self.o       = Signal(width)

        # # #

        # Block RAM, pipelined on both sides so neither the write data nor the read reaches timing
        # closure through the RAM's hard setup/clock-to-out at the 128-bit rfic clock (2.034 ns):
        # - Read: a sync-read port with the output registered lets the inferred BRAM use its output
        #   register (DO_REG) -- read clock-to-out into a pipeline register.
        # - Write: the data is registered (i_r) so the BRAM data input (DIADI, no input register on
        #   7-series) is driven reg->reg with zero logic; the tx_in Cat/mux LUT upstream then ends at
        #   an ordinary FF setup instead of the BRAM's ~0.58 ns write-data setup.
        # Both registers are advance-gated (the write only happens on advance, and tx_in is 0 in the
        # pauses between advances -- a free-running i_r would latch stale data). Each adds one advance
        # of delay, so the ring is depth-2 and the net delay stays depth (depth >= 3).
        mem = Memory(width, depth - 2)
        rd  = mem.get_port(write_capable=True, async_read=False)
        self.specials += mem, rd
        addr = Signal(max=depth - 2)
        i_r  = Signal(width)
        self.sync += If(self.advance, i_r.eq(self.i))
        self.comb += [
            rd.adr.eq(addr),
            rd.dat_w.eq(i_r),
            rd.we.eq(self.advance),
        ]
        self.sync += If(self.advance,
            self.o.eq(rd.dat_r),
            addr.eq(Mux(addr == depth - 3, 0, addr + 1)),
        )

# AD9361 TXNRX Auto ---------------------------------------------------------------------------------

class AD9361TXNRXAuto(LiteXModule):
    """Turns the transmitter of the AD9361 on only while there is something to transmit.

    For TDD (RX and TX on the same frequency): a transmitter that stays on between bursts airs its
    own noise and raises the noise floor of its own receiver. With the ENSM in FDD independent
    mode (pin control, set by the software), the TXNRX pin turns the TX path on and off, and this
    module drives it:
    - lead:  the timed-TX gate holds a stamped burst whose air-time is less than the lead time
             away (input from the TX header extractor): the TX path powers up before the burst.
    - data:  non-zero samples enter the TX sample delay or leave it for the PHY (rfic domain):
             the TX path is on from the delay before they air until they are out.
    - hold:  the TX path stays on hold_cycles (sys clock) after the last of them, so that zero
             samples inside a burst and the end of the burst go out.
    Between bursts the DMA ring carries zero buffers, or nothing: TX goes off.
    """
    def __init__(self, data_width=64, activity_cycles=256):
        self.lead        = Signal()           # i (sys):  a timed burst airs within the lead time.
        self.tx_valid    = Signal()           # i (rfic): PHY word slot.
        self.tx_data     = Signal(data_width) # i (rfic): sample entering the delay (ia/qa/ib/qb).
        self.tx_data_out = Signal(data_width) # i (rfic): sample leaving the delay, to the PHY.
        self.hold_cycles = Signal(32)         # i (sys):  TX on time after the last non-zero sample.
        self.txnrx       = Signal()           # o (sys):  TXNRX pin (1: TX on).

        # # #

        # Non-zero samples (rfic), in registered steps: the samples come straight from the TX
        # FIFO, and its block RAM, the compare and the counter below in one cycle missed the rfic
        # clock of the USB3 builds (WNS -0.58 ns). tx_data_out is also an async LUTRAM read off a
        # high-fanout address (AD9361TXSampleDelay), so in the 128-bit oversampling build reducing
        # it in the same cycle missed again (WNS -1.156 ns @ 2.034 ns): register the wide words
        # first so the read and the (chunk != 0) reduce never share a cycle. This only times TX
        # power-up (stretched over activity_cycles + hold_cycles below), so one extra rfic cycle on
        # the detect is immaterial; the PHY uses the unregistered samples.
        tx_data_r     = Signal(data_width)
        tx_data_out_r = Signal(data_width)
        tx_valid_r    = Signal()
        self.sync.rfic += [
            tx_data_r.eq(self.tx_data),
            tx_data_out_r.eq(self.tx_data_out),
            tx_valid_r.eq(self.tx_valid),
        ]
        chunks     = [d[i:i + 16] for d in [tx_data_r, tx_data_out_r]
                                  for i in range(0, data_width, 16)]
        tx_chunks  = Signal(len(chunks))
        tx_nonzero = Signal()
        self.sync.rfic += [
            tx_chunks.eq(Cat(*[tx_valid_r & (chunk != 0) for chunk in chunks])),
            tx_nonzero.eq(tx_chunks != 0),
        ]

        # Stretched over activity_cycles rfic cycles so the level crosses to sys (MultiReg)
        # whatever the sample rate.
        active_rfic  = Signal()
        active_count = Signal(max=activity_cycles + 1)
        self.sync.rfic += [
            active_rfic.eq(active_count != 0),
            If(tx_nonzero,
                active_count.eq(activity_cycles)
            ).Elif(active_count != 0,
                active_count.eq(active_count - 1)
            )
        ]
        active = Signal()
        self.specials += MultiReg(active_rfic, active)

        # TX on while lead or active, then for hold_cycles.
        hold = Signal(32)
        self.sync += [
            If(self.lead | active,
                hold.eq(self.hold_cycles),
                self.txnrx.eq(1)
            ).Elif(hold != 0,
                hold.eq(hold - 1)
            ).Else(
                self.txnrx.eq(0)
            )
        ]

# AD9361 RFIC --------------------------------------------------------------------------------------

class AD9361RFIC(RFICCore):
    # RFIC Core interface (see gateware/rfic_core.py).
    rfic_type   = 0x0 # RFIC_TYPE_AD9361.
    sample_bits = 12
    nchannels   = 2

    @property
    def rx_format_reset(self):
        # BFP8/8-bit RX blocks re-aligned on the host stream start.
        return self.rx_bitmode.reset

    @property
    def meas_clk(self):
        return self.rfic_meas_clk

    def __init__(self, rfic_pads, spi_pads, sys_clk_freq,
        with_tx_fifo = False, tx_fifo_depth = 8192,
        with_rx_fifo = False, rx_fifo_depth = 8192,
        oversampling = False):
        # oversampling=True selects the 2T2R @ 122.88 MSPS PHY (phy_oversampling.py: OSERDESE2 TX,
        # per-lane RX deskew, no internal loopback) and runs the DMA-facing datapath (sink/source,
        # buffers, bitmode, CDC) at 128-bit = two (ia,qa,ib,qb) groups per word, halving the
        # sys-domain word rate so 2T2R @ 122.88 MSPS fits the 64-bit @ 125MHz fabric. The PHY
        # serializer stays 64-bit (one group); a 128->64 scatter (TX) and 64->128 gather (RX) sit
        # at the PHY boundary in the rfic domain (which has 4x headroom at 491.52MHz). The default
        # keeps the standard PHY (phy.py) and the 64-bit datapath unchanged.
        self.oversampling = oversampling
        dw = 128 if oversampling else 64
        # Stream Endpoints -------------------------------------------------------------------------
        self.sink   = stream.Endpoint(dma_layout(dw))
        self.source = stream.Endpoint(dma_layout(dw))

        # Config/Control/Status registers ----------------------------------------------------------
        self._config = CSRStorage(fields=[
            CSRField("rst_n",  size=1, offset=0, values=[
                ("``0b0``", "Reset the AD9361."),
                ("``0b1``", "Enable the AD9361."),
            ]),
            CSRField("enable", size=1, offset=1, values=[
                ("``0b0``", "AD9361 disabled."),
                ("``0b1``", "AD9361 enabled."),
            ]),
            CSRField("txnrx",  size=1, offset=4, values=[
                ("``0b0``", "Set to TX mode."),
                ("``0b1``", "Set to RX mode."),
            ]),
            CSRField("en_agc", size=1, offset=5, values=[
                ("``0b0``", "Disable AGC."),
                ("``0b1``", "Enable AGC."),
            ]),
        ])
        self._ctrl = CSRStorage(fields=[
            CSRField("ctrl", size=4, offset=0, values=[
                ("``0b0000``", "All control pins low."),
                ("``0b1111``", "All control pins high."),
            ], description="AD9361's control pins.")
        ])
        self._stat = CSRStatus(fields=[
            CSRField("stat", size=8, offset=0, values=[
                ("``0b00000000``", "All status pins low."),
                ("``0b11111111``", "All status pins high."),
            ], description="AD9361's status pins.")
        ])
        self._bitmode = CSRStorage(fields=[
            CSRField("mode", size=2, offset=0, values=[
                ("``0b00``", "12-bit mode in SC16/Q11 transport containers."),
                ("``0b01``", " 8-bit mode in SC8/Q7 transport containers."),
                ("``0b10``", "BFP8 block-floating transport mode."),
            ], description="Sample format.")
        ])

        # # #

        # Clocking ---------------------------------------------------------------------------------
        self.cd_rfic = ClockDomain("rfic")

        # SPI --------------------------------------------------------------------------------------
        self.spi = AD9361SPIMaster(spi_pads, data_width=24, clk_divider=8)

        # Config / Status --------------------------------------------------------------------------
        # TXNRX pin: the CSR value, or the automatic TX gating of add_txnrx_auto() when enabled.
        self.txnrx = Signal() # TXNRX pin value (sys).
        self.comb += self.txnrx.eq(self._config.fields.txnrx)
        self.sync += [
            # AD9361 Control.
            rfic_pads.rst_n.eq(self._config.fields.rst_n),
            rfic_pads.enable.eq(self._config.fields.enable),
            rfic_pads.txnrx.eq(self.txnrx),
            rfic_pads.en_agc.eq(self._config.fields.en_agc),

            # AD9361 Control/Status IOs.
            rfic_pads.ctrl.eq(self._ctrl.storage),
            self._stat.fields.stat.eq(rfic_pads.stat),
        ]

        # PHY --------------------------------------------------------------------------------------
        # Standard PHY (phy.py) for all rates up to 61.44 MSPS 2T2R / 122.88 MSPS 1T1R; the
        # oversampling PHY (phy_oversampling.py) for 2T2R @ 122.88 MSPS (491.52 MHz DATA_CLK).
        if oversampling:
            self.phy = AD9361OversamplingPHY(rfic_pads)
        else:
            self.phy = AD9361PHY(rfic_pads)
        # rfic clock for MultiClkMeasurement: the oversampling PHY provides a /4 divided
        # (clock, increment) pair since a free-running 64-bit counter does not close timing at
        # 491.52 MHz; the standard PHY's rfic clock is counted directly.
        self.rfic_meas_clk = getattr(self.phy, "meas_clk", ClockSignal("rfic"))

        # TX/RX UnPacker/Packer (GPIOs) ------------------------------------------------------------

        self.gpio_tx_unpacker = gpio_tx_unpacker = GPIOTXUnpacker()
        self.gpio_rx_packer   = gpio_rx_packer   = GPIORXPacker()

        # Cross domain crossing --------------------------------------------------------------------
        if oversampling:
            # Registered-flags CDC FIFOs: keep the pointer synchronizers out of the memory port
            # address/enable cones so the rfic side closes timing at 491.52MHz (see gateware/cdc.py).
            self.tx_cdc = tx_cdc = ClockDomainCrossingRegistered(
                layout  = dma_layout(dw),
                cd_from = "sys",
                cd_to   = "rfic",
                # Read in the rfic domain at 491.52MHz: registered_read selects the 128-bit mux
                # with the REGISTERED read pointer (reg -> mux -> reg) so the read closes
                # single-cycle at this rate; the one-cycle bubble it introduces is harmless since
                # the scatter pulls only ~1-in-8. register_storage uses an FF array (LUTRAM's
                # write clock would violate the RAMD32 min low-pulse-width at 491.52MHz).
                register_storage = True,
                registered_read  = True,
            )
            self.rx_cdc = rx_cdc = ClockDomainCrossingRegistered(
                layout  = dma_layout(dw),
                cd_from = "rfic",
                cd_to   = "sys",
                # rfic_clk-clocked LUTRAM writes violate the RAMD32 min low-pulse-width at 491.52MHz.
                register_storage = True,
            )
        else:
            self.tx_cdc = tx_cdc = stream.ClockDomainCrossing(
                layout  = dma_layout(dw),
                cd_from = "sys",
                cd_to   = "rfic",
                with_common_rst = True
            )
            self.rx_cdc = rx_cdc = stream.ClockDomainCrossing(
                layout  = dma_layout(dw),
                cd_from = "rfic",
                cd_to   = "sys",
                with_common_rst = True
            )

        # Buffers (For Timings) --------------------------------------------------------------------
        self.tx_buffer = tx_buffer = stream.Buffer(dma_layout(dw))
        self.rx_buffer = rx_buffer = stream.Buffer(dma_layout(dw))
        self.tx_rfic_fifo_started = tx_rfic_fifo_started = Signal()
        self.tx_fifo_no_priming   = Signal() # i (sys).
        if with_tx_fifo:
            self.tx_rfic_fifo = tx_rfic_fifo = ClockDomainsRenamer("rfic")(
                stream.SyncFIFO(dma_layout(dw), depth=tx_fifo_depth, buffered=True)
            )
            tx_fifo_start_level = max(1, tx_fifo_depth//2)
            tx_rfic_fifo_primed = Signal()
            self.comb += tx_rfic_fifo_primed.eq(tx_rfic_fifo.level >= tx_fifo_start_level)
            # With tx_fifo_no_priming (TX header enabled), the FIFO forwards as soon as it holds
            # data: a frame released by the timed-TX gate must not wait for the start level.
            tx_fifo_no_priming_rfic = Signal()
            self.specials += MultiReg(self.tx_fifo_no_priming, tx_fifo_no_priming_rfic, odomain="rfic")
            self.sync.rfic += [
                If(tx_rfic_fifo_primed | tx_fifo_no_priming_rfic,
                    tx_rfic_fifo_started.eq(1)
                ).Elif(tx_rfic_fifo.level == 0,
                    tx_rfic_fifo_started.eq(0)
                )
            ]
        else:
            self.tx_rfic_fifo = tx_rfic_fifo = AD9361RFICStreamBypass(dw)
            self.comb += tx_rfic_fifo_started.eq(1)

        if with_rx_fifo:
            self.rx_rfic_fifo = rx_rfic_fifo = ClockDomainsRenamer("rfic")(
                stream.SyncFIFO(dma_layout(dw), depth=rx_fifo_depth, buffered=True)
            )
        else:
            self.rx_rfic_fifo = rx_rfic_fifo = AD9361RFICStreamBypass(dw)

        # BitMode ----------------------------------------------------------------------------------
        self.tx_bitmode = tx_bitmode = AD9361TXBitMode(data_width=dw)
        self.rx_bitmode = rx_bitmode = ResetInserter()(AD9361RXBitMode(data_width=dw))
        self.comb += tx_bitmode.mode.eq(self._bitmode.fields.mode)
        self.comb += rx_bitmode.mode.eq(self._bitmode.fields.mode)

        # Data Flow --------------------------------------------------------------------------------

        # TX.
        # ---
        # Sink -> TX Buffer -> TX BitMode -> TX CDC -> optional TX RFIC FIFO -> [oversampling:
        # 128->64 scatter] -> GPIOTXUnpacker -> PHY. The PHY serializer is always 64-bit (one
        # group); with oversampling the scatter splits each 128-bit (two-group) word into two
        # 64-bit words in the rfic domain (which has 4x headroom at 491.52MHz).
        tx_stages = [self.sink, tx_buffer, tx_bitmode, tx_cdc, tx_rfic_fifo]
        if oversampling:
            self.tx_scatter = tx_scatter = ClockDomainsRenamer("rfic")(stream.Converter(128, 64))
            tx_stages.append(tx_scatter)
        tx_stages.append(gpio_tx_unpacker)
        self.tx_pipeline = stream.Pipeline(*tx_stages)
        # Word from the TX FIFO for the PHY (the TX sample delay of add_txnrx_auto() feeds the
        # PHY every word slot, with zeros when there is none).
        self.tx_phy_valid = Signal()
        self.comb += [
            self.tx_phy_valid.eq(gpio_tx_unpacker.source.valid & tx_rfic_fifo_started),
            self.phy.sink.valid.eq(self.tx_phy_valid),
            gpio_tx_unpacker.source.ready.eq(self.phy.sink.ready & tx_rfic_fifo_started),
            self.phy.sink.ia.eq(gpio_tx_unpacker.source.data[0*16:1*16]),
            self.phy.sink.qa.eq(gpio_tx_unpacker.source.data[1*16:2*16]),
            self.phy.sink.ib.eq(gpio_tx_unpacker.source.data[2*16:3*16]),
            self.phy.sink.qb.eq(gpio_tx_unpacker.source.data[3*16:4*16]),
        ]

        # RX.
        # ---
        # PHY -> GPIORXPacker -> [oversampling: 64->128 gather] -> optional RX RFIC FIFO ->
        # RX CDC -> RX BitMode -> RX Buffer -> Source. The gather pairs two 64-bit (one-group)
        # words into a 128-bit (two-group) word in the rfic domain.
        self.comb += [
            self.phy.source.connect(gpio_rx_packer.sink, keep={"valid", "ready"}),
            gpio_rx_packer.sink.data[0*16:1*16].eq(_sign_extend(self.phy.source.ia, 16)),
            gpio_rx_packer.sink.data[1*16:2*16].eq(_sign_extend(self.phy.source.qa, 16)),
            gpio_rx_packer.sink.data[2*16:3*16].eq(_sign_extend(self.phy.source.ib, 16)),
            gpio_rx_packer.sink.data[3*16:4*16].eq(_sign_extend(self.phy.source.qb, 16)),
        ]
        rx_stages = [gpio_rx_packer]
        if oversampling:
            # Register the rfic-domain RX stream BEFORE the gather. rx_valid (phy.source.valid)
            # is a PHY-domain FF that the placer clusters near the LVDS IOBs; it fans out to the
            # 64->128 gather's 128-bit output-register clears (source_payload_data[*].R), and that
            # long IOB->fabric route is the rfic_clk WNS limiter at 491.52MHz. A local Buffer
            # (same "for timings" pattern as tx_buffer/rx_buffer) lets the gather be driven by a
            # fabric FF placed next to it.
            self.rx_gather_ibuf = rx_gather_ibuf = ClockDomainsRenamer("rfic")(stream.Buffer(dma_layout(64)))
            rx_stages.append(rx_gather_ibuf)
            self.rx_gather = rx_gather = ClockDomainsRenamer("rfic")(stream.Converter(64, 128))
            rx_stages.append(rx_gather)
        rx_stages += [rx_rfic_fifo, rx_cdc, rx_bitmode, rx_buffer, self.source]
        self.rx_pipeline = stream.Pipeline(*rx_stages)

    def add_timing_constraints(self, platform):
        """Vivado timing exceptions for the oversampling (491.52 MHz rfic_clk) datapath.

        A no-op on the standard build. The exceptions cover the registered-flags CDC FIFOs and
        the retimed PRBS checkers of this core; the PHY adds its own (serializer clock groups,
        reset synchronizer) through its add_timing_constraints().

        - TX CDC FIFO output register read in the rfic domain: its read-address cone is re-read
          every cycle, but the read pointer only advances when the consumer handshakes - the PHY
          takes one group every 4 rfic_clk cycles, and the 128->64 scatter pulls a CDC word only
          every ~8 cycles - so dout is stable for many cycles before use. Relax its setup to 2
          cycles (hold 0). Scoped -from rfic_clk so the sys-side RX CDC output register (read
          back-to-back) is NOT relaxed.
        - The PRBS checkers' compare/re-seed recurrence captures on a ce the PHY asserts at most
          once per 4 rfic_clk cycles, retimed so both compare operands are stable two cycles
          before every capture by construction: the recurrence paths into the state registers
          are exact 2-cycle paths (error_r's gating flop forces the cone low on every other
          cycle). The 1R1T checker's reference pair gets the same exception (it additionally
          never carries meaningful data at 491.52 MHz: 1R1T caps DATA_CLK at 245.76 MHz).
        """
        if not self.oversampling:
            return
        platform.toolchain.pre_placement_commands += [
            "set_multicycle_path 2 -setup -from [get_clocks rfic_clk] "
            "-to [get_cells -hierarchical -filter {{NAME =~ *storage_*_dat1_reg* || "
            "NAME =~ *tx_cdc*dout*_reg*}}]",
            "set_multicycle_path 1 -hold  -from [get_clocks rfic_clk] "
            "-to [get_cells -hierarchical -filter {{NAME =~ *storage_*_dat1_reg* || "
            "NAME =~ *tx_cdc*dout*_reg*}}]",
            "set_multicycle_path 2 -setup "
            "-to [get_cells -hierarchical -filter {{NAME =~ *ad9361prbschecker*state_reg* || "
            "NAME =~ *ad9361prbschecker*error_r_reg*}}]",
            "set_multicycle_path 1 -hold "
            "-to [get_cells -hierarchical -filter {{NAME =~ *ad9361prbschecker*state_reg* || "
            "NAME =~ *ad9361prbschecker*error_r_reg*}}]",
            "set_multicycle_path 2 -setup "
            "-to [get_cells -hierarchical -filter {{NAME =~ *prbs_checker_1r1t_state* || "
            "NAME =~ *prbs_checker_1r1t_error_r*}}]",
            "set_multicycle_path 1 -hold "
            "-to [get_cells -hierarchical -filter {{NAME =~ *prbs_checker_1r1t_state* || "
            "NAME =~ *prbs_checker_1r1t_error_r*}}]",
        ]
        self.phy.add_timing_constraints(platform)

    def add_prbs(self):
        self.prbs_tx = CSRStorage(fields=[
            CSRField("enable", size=1, offset= 0, values=[
                ("``0b0``", "Disable PRBS TX."),
                ("``0b1``", "Enable  PRBS TX."),
            ])])
        self.prbs_rx = CSRStatus(fields=[
            CSRField("synced", size=1, offset= 0, values=[
                ("``0b0``", "PRBS RX Out-of-Sync."),
                ("``0b1``", "PRBS_RX Synchronized."),
            ])])

        # # #

        phy = self.phy
        mode_rfic = Signal()
        prbs_tx_enable = Signal()
        self.specials += [
            MultiReg(phy.control.fields.mode, mode_rfic, odomain="rfic"),
            MultiReg(self.prbs_tx.fields.enable, prbs_tx_enable, odomain="rfic"),
        ]

        # PRBS TX.
        # --------
        prbs_generator_2r2t = AD9361PRBSGenerator()
        prbs_generator_2r2t = ResetInserter()(prbs_generator_2r2t)
        prbs_generator_2r2t = ClockDomainsRenamer("rfic")(prbs_generator_2r2t)
        prbs_generator_1r1t = AD9361PRBS1R1TGenerator()
        prbs_generator_1r1t = ResetInserter()(prbs_generator_1r1t)
        prbs_generator_1r1t = ClockDomainsRenamer("rfic")(prbs_generator_1r1t)
        self.submodules += prbs_generator_2r2t
        self.submodules += prbs_generator_1r1t
        self.comb += [
            prbs_generator_2r2t.reset.eq(~prbs_tx_enable | mode_rfic),
            prbs_generator_1r1t.reset.eq(~prbs_tx_enable | ~mode_rfic),
            prbs_generator_2r2t.ce.eq(phy.sink.ready),
            prbs_generator_1r1t.ce.eq(phy.sink.ready),
            If(prbs_tx_enable,
                phy.sink.valid.eq(1),
                If(mode_rfic,
                    phy.sink.ia.eq(prbs_generator_1r1t.o),
                    phy.sink.qa.eq(prbs_generator_1r1t.o),
                    phy.sink.ib.eq(prbs_generator_1r1t.o_next),
                    phy.sink.qb.eq(prbs_generator_1r1t.o_next),
                ).Else(
                    phy.sink.ia.eq(prbs_generator_2r2t.o),
                    phy.sink.qa.eq(prbs_generator_2r2t.o),
                    phy.sink.ib.eq(prbs_generator_2r2t.o),
                    phy.sink.qb.eq(prbs_generator_2r2t.o),
                )
            )
        ]

        # PRBS RX.
        # --------
        # 2R2T mode: each lane (channel) carries the full PRBS sequence; check
        # ia/ib independently. 1R1T mode: the a/b slots carry two consecutive
        # samples of ONE stream (each lane sees every other PRBS value), so a
        # dedicated interleaved checker is required. Select by PHY mode.

        synced_2r2t = Signal()
        self.comb += synced_2r2t.eq(1)  # default; cleared below when a lane checker is unsynced
        for data in [phy.source.ia, phy.source.ib]:
            prbs_checker = AD9361PRBSChecker()
            prbs_checker = ClockDomainsRenamer("rfic")(prbs_checker)
            self.submodules += prbs_checker
            self.comb += [
                prbs_checker.i.eq(data),
                prbs_checker.ce.eq(phy.source.valid),
                If(~prbs_checker.synced,
                    synced_2r2t.eq(0)
                ),
            ]

        prbs_checker_1r1t = AD9361PRBS1R1TChecker()
        prbs_checker_1r1t = ClockDomainsRenamer("rfic")(prbs_checker_1r1t)
        self.submodules += prbs_checker_1r1t
        self.comb += [
            prbs_checker_1r1t.ia.eq(phy.source.ia),
            prbs_checker_1r1t.ib.eq(phy.source.ib),
            prbs_checker_1r1t.ce.eq(phy.source.valid),
        ]

        synced = Signal()
        self.comb += synced.eq(Mux(mode_rfic, prbs_checker_1r1t.synced, synced_2r2t))
        self.specials += MultiReg(synced, self.prbs_rx.fields.synced)

    def add_agc(self):
        rx_cdc = self.rx_cdc
        # One (ia, qa, ib, qb) group per 64 bits: the 128-bit (oversampling) datapath carries two
        # groups per word and both are observed (still one event per accepted word).
        def iqs(channel):
            data = rx_cdc.source.data
            return [data[64*g + 16*n:64*g + 16*(n + 1)]
                for g in range(len(data)//64)
                for n in [2*channel, 2*channel + 1]]
        self.agc_count_rx1_low = AGCSaturationCount(
            ce  = rx_cdc.source.valid & rx_cdc.source.ready,
            iqs = iqs(channel=0),
            threshold_reset = AGC_DEFAULT_LOW_THRESHOLD,
        )
        self.agc_count_rx1_high = AGCSaturationCount(
            ce  = rx_cdc.source.valid & rx_cdc.source.ready,
            iqs = iqs(channel=0),
            threshold_reset = AGC_DEFAULT_HIGH_THRESHOLD,
        )
        self.agc_count_rx2_low = AGCSaturationCount(
            ce  = rx_cdc.source.valid & rx_cdc.source.ready,
            iqs = iqs(channel=1),
            threshold_reset = AGC_DEFAULT_LOW_THRESHOLD,
        )
        self.agc_count_rx2_high = AGCSaturationCount(
            ce  = rx_cdc.source.valid & rx_cdc.source.ready,
            iqs = iqs(channel=1),
            threshold_reset = AGC_DEFAULT_HIGH_THRESHOLD,
        )

    def add_stream_counters(self):
        # Samples lost at the RFIC, whatever the host link: the PHY cannot wait.
        # - RX overflow: the PHY presents a word that the RX stream does not take (FIFOs full,
        #   host link not reading fast enough): the word is lost.
        # - TX underflow: the PHY asks for a word and the TX stream, which was providing words,
        #   has none: zeros are transmitted until the stream resumes. The end of a transmission
        #   counts as one, the software accounts for the ones it causes.
        # The counters are free-running and wrap: the software works on differences. Added after
        # the active settings: keeps the AD9361 CSR map (and csr.h) of the previous gateware.
        self._rx_overflow_events = CSRStatus(32,
            description="RX overflow events: times the RX stream started losing words.")
        self._rx_overflow_words = CSRStatus(32,
            description="RX words lost (64-bit words, counted by 16).")
        self._tx_underflow_events = CSRStatus(32,
            description="TX underflow events: times the TX stream ran dry after providing words.")

        # # #

        self.stream_counters = counters = AD9361StreamCounters()
        self.comb += [
            counters.rx_valid.eq(self.phy.source.valid),
            counters.rx_ready.eq(self.phy.source.ready),
            counters.tx_valid.eq(self.tx_phy_valid),
            counters.tx_ready.eq(self.phy.sink.ready),
            self._rx_overflow_events.status.eq(counters.rx_overflow_events),
            self._rx_overflow_words.status.eq(counters.rx_overflow_words),
            self._tx_underflow_events.status.eq(counters.tx_underflow_events),
        ]

    def add_txnrx_auto(self, lead, delay_samples=256):
        """Automatic TX gating on the TXNRX pin (TDD), see AD9361TXNRXAuto.

        lead: sys-domain input, a timed burst airs within the lead time (TX header extractor).
        Added after the stream counters: keeps the AD9361 CSR map (and csr.h) of the previous
        gateware. Disabled at reset: the pin keeps the CSR value (config.txnrx).
        """
        self._txnrx_control = CSRStorage(fields=[
            CSRField("auto", size=1, offset=0, values=[
                ("``0b0``", "TXNRX pin from config.txnrx."),
                ("``0b1``", "TXNRX pin driven by the TX activity (TDD, ENSM in pin control)."),
            ]),
        ])
        self._txnrx_hold = CSRStorage(32, reset=1250, description=
            "TX on time (sys clock cycles) after the last non-zero TX sample, in auto mode.")

        # # #

        self.txnrx_auto = txnrx_auto = AD9361TXNRXAuto()
        self.comb += [
            txnrx_auto.lead.eq(lead),
            txnrx_auto.hold_cycles.eq(self._txnrx_hold.storage),
        ]
        # Lead without a timestamp (continuous streams): in auto mode the samples go to the PHY
        # through a delay of delay_samples PHY words and the activity is detected before it, so
        # TX turns on before the first non-zero sample airs (a PHY word is one sample period in
        # 2R2T, two in 1R1T: 256 words are 22 us at 11.52 MSPS in 2R2T). The delay (rfic domain,
        # LUTRAM ring) advances on each word slot of the PHY, with a zero word when the TX FIFO
        # has none: a pause of the stream (between timed bursts) neither holds the end of a burst
        # in the delay nor airs it at the start of the next one. The delay adds to the TX latency
        # in auto mode only: the software adds it to the gate offset (tx_offset).
        self.tx_delay = tx_delay = ClockDomainsRenamer("rfic")(AD9361TXSampleDelay(delay_samples))
        tx_slot   = Signal()
        tx_in     = Signal(48)
        auto_rfic = Signal()
        self.specials += MultiReg(self._txnrx_control.fields.auto, auto_rfic, odomain="rfic")
        self.comb += [
            tx_slot.eq(self.phy.sink.ready),
            If(self.tx_phy_valid,
                tx_in.eq(Cat(self.gpio_tx_unpacker.source.data[0*16:0*16+12], self.gpio_tx_unpacker.source.data[1*16:1*16+12],
                             self.gpio_tx_unpacker.source.data[2*16:2*16+12], self.gpio_tx_unpacker.source.data[3*16:3*16+12])),
            ),
            tx_delay.advance.eq(tx_slot & auto_rfic),
            tx_delay.i.eq(tx_in),
            txnrx_auto.tx_valid.eq(tx_slot),
            txnrx_auto.tx_data.eq(tx_in),
            txnrx_auto.tx_data_out.eq(Mux(auto_rfic, tx_delay.o, 0)),
            If(auto_rfic,
                self.phy.sink.valid.eq(1),
                self.phy.sink.ia.eq(tx_delay.o[0:12]),
                self.phy.sink.qa.eq(tx_delay.o[12:24]),
                self.phy.sink.ib.eq(tx_delay.o[24:36]),
                self.phy.sink.qb.eq(tx_delay.o[36:48]),
            ),
        ]
        self.comb += If(self._txnrx_control.fields.auto, self.txnrx.eq(txnrx_auto.txnrx))


    # RFIC Core interface: TX gating on the TXNRX pin (alias, no extra frame for the Migen names).
    add_tx_gating = add_txnrx_auto
    def add_active_settings(self):
        # Last stream settings programmed by host software. These scratch CSRs let an independent
        # SATA control process describe and size the stream already configured by GQRX without
        # touching the RFIC. Added after the PRBS/AGC CSRs: keeps the AD9361 CSR map (and csr.h)
        # of the previous gateware.
        self._active_sample_rate = CSRStorage(32,
            description="Active host stream sample rate in samples/s.")
        self._active_rx_frequency_khz = CSRStorage(32,
            description="Active RX center frequency in kHz.")
        self._active_bandwidth = CSRStorage(32,
            description="Active RX bandwidth in Hz.")
