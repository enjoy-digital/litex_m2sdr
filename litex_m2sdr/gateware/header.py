#
# This file is part of LiteX-M2SDR.
#
# Copyright (c) 2024-2026 Enjoy-Digital <enjoy-digital.fr>
# SPDX-License-Identifier: BSD-2-Clause

from migen import *

from litex.gen import *

from litepcie.common import *

from litex.soc.interconnect import stream
from litex.soc.interconnect.csr import *

# Header Inserter/Extractor ------------------------------------------------------------------------

class HeaderInserterExtractor(LiteXModule):
    def __init__(self, mode="inserter", data_width=64, with_csr=True):
        # The DMA header is a fixed 16 bytes (sync word + ns timestamp). At 64-bit it occupies
        # two stream words (HEADER then TIMESTAMP states); at 128-bit it fits in one word
        # ([timestamp(64) | sync(64)], low half = sync = first buffer bytes), so the FSM emits/
        # captures it in a single HEADER state. 128-bit is used by the wide (Oversampling) path
        # so the sys-domain word rate halves (2T2R @ 122.88 MSPS fits the 64-bit @ 125MHz fabric).
        assert data_width in [64, 128]
        assert mode in ["inserter", "extractor"]
        self.data_width = data_width
        single_word = (data_width == 128)
        self.sink   = sink   = stream.Endpoint(dma_layout(data_width)) # i
        self.source = source = stream.Endpoint(dma_layout(data_width)) # o

        self.reset         = Signal() # i

        self.update        = Signal()   # o
        self.header        = Signal(64) # i (Inserter) / o (Extractor)
        self.timestamp     = Signal(64) # i (Inserter) / o (Extractor)

        self.enable        = Signal()   # i (CSR).
        self.header_enable = Signal()   # i (CSR).
        self.frame_cycles  = Signal(32) # i (CSR).

        # Timed-TX gate (extractor only). Hold each frame until the FPGA time (+ tx_offset,
        # the calibrated TX-pipeline latency) reaches the frame's air-time (header ns
        # timestamp), then release so the signal is ON THE AIR at exactly the timestamp.
        # A frame that arrives already past its air-time is dropped entirely (no tolerance
        # window) and counted as a TX underflow. The PHY airs zeros during any hold or drop
        # ("Clear to avoid spurs" in phy.py), so gaps are clean.
        self.mode           = mode
        self.time           = Signal(64) # i  FPGA time (ns).
        self.tx_offset      = Signal(64) # i  CSR: TX pipeline offset (ns).
        self.underflow      = Signal(32) # o  TX underflow count: timed frames that missed
                                         #    their air-time (dropped -> RFIC aired zeros).
        self.resyncs        = Signal(32) # o  TX resync count: times words were skipped to find
                                         #    the start of a frame (lost data before the gate).

        # RX timestamp plane correction (inserter only), the mirror of tx_offset: the inserted
        # timestamp marks the cycle the buffer starts forming (DMA plane), so rx_offset is
        # subtracted to refer it back to when the first sample was at the ANTENNA (fixed RX
        # pipeline latency: antenna -> ADC -> deserializer -> unpacker -> DMA). With both
        # calibrated, TX and RX timestamps share one reference plane. Reset 0 keeps the
        # current stamping bit-exact.
        self.rx_offset      = Signal(64) # i  CSR: RX pipeline offset (ns).

        # TX lead (extractor only), for the TX gating of the RFIC (TDD): lead is set while the
        # gate holds a timed frame whose air-time is less than tx_lead ns away, so the TX path
        # can power up before the burst airs.
        self.tx_lead        = Signal(32) # i  CSR: TX lead time (ns).
        self.lead           = Signal()   # o  A timed frame airs within tx_lead.

        if with_csr:
            self.add_csr()

        # # #

        # Signals.
        # --------
        cycles = Signal(32)
        frame_cycles_eff = Signal(32)
        self.comb += frame_cycles_eff.eq(Mux(self.frame_cycles == 0, 1, self.frame_cycles))
        # Release reference: the frame airs at self.time + tx_offset, so this is what the FSM
        # compares against the requested air-time (self.timestamp).
        #
        # Registered on the sys clock (not combinational): tx_offset is a CSR register and this
        # 64-bit add feeds three 64-bit comparisons that select the FSM next-state. The sys clock
        # is the design's critical domain, so keeping the whole CSR -> 64-bit adder -> 64-bit
        # comparator -> FSM chain in one cycle costs timing slack; registering splits it into
        # (CSR -> adder -> flop) and (flop -> comparator -> FSM). The one added sys-clock cycle of
        # release latency is a fixed constant, absorbed by the tx_offset calibration.
        gate_now = Signal(64)
        self.sync += gate_now.eq(self.time + self.tx_offset)
        self.gate_now = gate_now

        # Inserted stamp: timestamp input (the live FPGA time) referred back to the antenna
        # plane. Registered on the sys clock for the same timing reason as gate_now; the one
        # added cycle is a fixed constant absorbed by the rx_offset calibration. Clamped at 0
        # so a boot-time stamp (time still below rx_offset) cannot wrap to a huge bogus value.
        stamp_time = Signal(64)
        self.sync += stamp_time.eq(
            Mux(self.timestamp >= self.rx_offset, self.timestamp - self.rx_offset, 0))
        self.stamp_time = stamp_time

        # FSM.
        # ----
        self.fsm = fsm = ResetInserter()(FSM(reset_state="RESET"))
        self.comb += self.fsm.reset.eq(self.reset | ~self.enable)

        # Reset.
        reset_actions = [
            NextValue(cycles, 0),
            NextState("IDLE"),
        ]
        if mode == "inserter":
            # Drain the upstream while an explicit reset is asserted so the
            # producer does not stall against a held-in-reset inserter. (The
            # mode selection is an elaboration-time constant, hence the
            # Python conditional.)
            reset_actions.append(sink.ready.eq(self.reset))
        fsm.act("RESET", *reset_actions)

        # Idle.
        fsm.act("IDLE",
            NextValue(cycles, 0),
            If(self.header_enable,
                NextState("HEADER")
            ).Else(
                NextState("FRAME")
            )
        )

        # Inserter specific.
        if mode == "inserter":
            if single_word:
                # 128-bit: sync + timestamp (antenna-plane corrected, see stamp_time above) in
                # one word -> straight to FRAME.
                fsm.act("HEADER",
                    source.valid.eq(1),
                    source.first.eq(1),
                    source.data[0:64].eq(self.header),
                    source.data[64:128].eq(stamp_time),
                    If(source.valid & source.ready,
                        NextValue(self.update, 1),
                        NextState("FRAME"),
                    )
                )
            else:
                # 64-bit: sync word, then timestamp word.
                fsm.act("HEADER",
                    source.valid.eq(1),
                    source.first.eq(1),
                    source.data[0:64].eq(self.header),
                    If(source.valid & source.ready,
                        NextState("TIMESTAMP"),
                    )
                )
                # Timestamp (antenna-plane corrected, see stamp_time above).
                fsm.act("TIMESTAMP",
                    source.valid.eq(1),
                    source.data[0:64].eq(stamp_time),
                    If(source.valid & source.ready,
                        NextValue(self.update, 1),
                        NextState("FRAME"),
                    )
                )

        # Extractor specific.
        if mode == "extractor":
            if single_word:
                # 128-bit: capture sync + timestamp from one word, then enter the timed gate.
                fsm.act("HEADER",
                    sink.ready.eq(1),
                    If(sink.valid & sink.ready & sink.first,
                        NextValue(self.header, sink.data[0:64]),
                        NextValue(self.timestamp, sink.data[64:128]),
                        NextValue(self.update, 1),
                        NextState("GATE")
                    )
                )
            else:
                # 64-bit: sync word, then timestamp word. On timestamp capture, enter the timed
                # gate instead of the frame directly.
                fsm.act("HEADER",
                    sink.ready.eq(1),
                    If(sink.valid & sink.ready & sink.first,
                        NextValue(self.header, sink.data[0:64]),
                        NextState("TIMESTAMP")
                    )
                )
                fsm.act("TIMESTAMP",
                    sink.ready.eq(1),
                    If(sink.valid & sink.ready,
                        NextValue(self.timestamp, sink.data[0:64]),
                        NextValue(self.update, 1),
                        NextState("GATE")
                    )
                )

            # Resyncs: the extractor skips the words that do not start a frame, counted once per
            # skipped run. A packet link that lost data (an Ethernet datagram) completes a frame
            # with the start of the next one, whose rest is skipped: the RFIC airs zeros for it.
            skipping = Signal()
            self.sync += [
                If(fsm.ongoing("HEADER") & sink.valid,
                    skipping.eq(~sink.first),
                    If(~sink.first & ~skipping,
                        self.resyncs.eq(self.resyncs + 1)
                    )
                )
            ]

            # Timed gate. Decide on arrival (no tolerance window):
            #  - timestamp == 0  -> UNTIMED: transmit immediately (pass-through). Continuous
            #    streaming clients (and any writer that does not set a per-buffer air-time)
            #    leave the header timestamp at 0; they must stream with zero added latency, so
            #    0 bypasses the gate. 0 is never a legitimate air-time (the FPGA time counter is
            #    0-based at power-on, so air-time 0 is always in the past) -> safe sentinel.
            #  - air-time still ahead -> WAIT (hold); exactly now -> release; already passed
            #    (frame arrived too late to hit its air-time) -> DROP.
            # A held frame releases the exact cycle the FPGA time reaches its air-time
            # (deterministic to the time tick).
            fsm.act("GATE",
                If(self.timestamp == 0,
                    NextState("FRAME")
                ).Elif(gate_now < self.timestamp,
                    NextState("WAIT")
                ).Elif(gate_now == self.timestamp,
                    NextState("FRAME")
                ).Else(
                    NextState("DROP")
                )
            )
            # Lead: registered, like gate_now (one more sys-clock cycle, within the lead time).
            self.sync += self.lead.eq(fsm.ongoing("WAIT") & (self.timestamp != 0) &
                (gate_now + self.tx_lead >= self.timestamp))
            fsm.act("WAIT",
                # Hold (RFIC airs zeros); release the cycle the FPGA time reaches the air-time.
                If(gate_now >= self.timestamp,
                    NextState("FRAME")
                )
            )
            fsm.act("DROP",
                # A late frame is dropped by airing ZEROS for its whole duration, PACED to the RFIC
                # sample rate exactly like FRAME (advance on source.valid & source.ready) -- NOT
                # drained at sink.ready=1 (fabric/DMA speed). Fast-draining empties the TX DMA ring
                # far faster than real time, so the LOOP-mode reader races ahead of the host
                # (reader_hw_count >> host submit) -> m2sdr_sync_tx -11 UNDERFLOW; and once ANY frame
                # is late every later frame is late too, each fast-dropped -> unrecoverable positive
                # feedback (the timed-TX storm). Pacing makes a dropped slot cost one frame air-time,
                # so the reader stays real-time-locked. source.data is 0 by default in non-FRAME
                # states, so the RFIC airs zeros; only the 1-bit valid/last/ready are added here.
                source.valid.eq(sink.valid),
                source.last.eq(cycles == (frame_cycles_eff - 1)),
                sink.ready.eq(source.ready),
                If(source.valid & source.ready,
                    NextValue(cycles, cycles + 1),
                    If(cycles == (frame_cycles_eff - 1),
                        NextValue(cycles, 0),
                        NextValue(self.underflow, self.underflow + 1),
                        NextState("HEADER")
                    )
                )
            )

        # Frame.
        fsm.act("FRAME",
            sink.connect(source, omit={"first"}),
            NextValue(self.update, 0),
            If(self.header_enable,
                source.first.eq((cycles == 0) & (mode == "extractor")),
                source.last.eq( cycles == (frame_cycles_eff - 1)),
                If(source.valid & source.ready,
                    NextValue(cycles, cycles + 1),
                    If(source.last,
                        NextValue(cycles, 0),
                        NextState("HEADER")
                    )
                )
            )
        )

    def add_csr(self, default_enable=1, default_header_enable=0, default_frame_cycles=None):
        # One DMA buffer (8192 B) minus the header words, in stream words of data_width/8 bytes:
        # 64-bit -> 8192/8 - 2 header words = 1022; 128-bit -> 8192/16 - 1 header word = 511.
        if default_frame_cycles is None:
            bytes_per_word = self.data_width // 8
            header_words   = 1 if self.data_width == 128 else 2
            default_frame_cycles = 8192 // bytes_per_word - header_words
        self._control = CSRStorage(fields=[
            CSRField("enable", size=1, offset=0, values=[
                ("``0b0``", "Module Disabled."),
                ("``0b1``", "Module Enabled."),
            ], reset=default_enable),
            CSRField("header_enable", size=1, offset=1, values=[
                ("``0b0``", "Header Inserter/Extractor Disabled."),
                ("``0b1``", "Header Inserter/Extractor Enabled."),
            ], reset=default_header_enable),
        ])
        self._frame_cycles = CSRStorage(32, description="Frame Cycles (stream words of data_width/8 bytes)", reset=int(default_frame_cycles))

        # # #

        self.comb += [
            self.enable.eq(self._control.fields.enable),
            self.header_enable.eq(self._control.fields.header_enable),
            self.frame_cycles.eq(self._frame_cycles.storage),
        ]

        # The timed-TX gate and timestamp-plane CSRs (tx_offset/tx_underflow/rx_offset) are
        # declared by TXRXHeader AFTER the pre-existing CSRs, so the HEADER CSR map stays
        # backward-compatible: software built against an older csr.h keeps addressing every
        # pre-gate register correctly on new gateware and vice versa.

# TX Header Packet Marker --------------------------------------------------------------------------

class TXHeaderPacketMarker(LiteXModule):
    """Marks the frames of a TX stream received as packets (Ethernet UDP datagrams).

    The TX header extractor finds the header of a host buffer with the first-word marker, which
    the PCIe DMA gives. A packet link gives the end of each packet: the host sends a buffer as
    several packets, and the header (sync word, then timestamp) starts the first one. first is
    set on the first word of a packet when it is the sync word.

    Counting the words of a buffer would not survive a lost packet. With the sync word, the
    extractor finds the next buffer again: it waits for first after each frame. The sample
    formats cannot give the sync word at the start of a packet (12-bit samples in 16-bit lanes).
    """
    def __init__(self, data_width=64, sync_word=0x5aa5_5aa5_5aa5_5aa5):
        self.sink   = sink   = stream.Endpoint([("data", data_width)]) # i, with last (end of packet).
        self.source = source = stream.Endpoint(dma_layout(data_width)) # o, with first (start of frame).

        self.reset  = Signal() # i: stream disabled, the next word starts a packet.

        # # #

        packet_start = Signal(reset=1)
        self.sync += [
            If(self.reset,
                packet_start.eq(1)
            ).Elif(sink.valid & sink.ready,
                packet_start.eq(sink.last)
            )
        ]
        self.comb += [
            sink.connect(source, keep={"valid", "ready", "data"}),
            source.first.eq(packet_start & (sink.data[:64] == sync_word)),
        ]

# TX Header Extractor ------------------------------------------------------------------------------

class TXHeaderExtractor(HeaderInserterExtractor):
    def __init__(self, data_width=128, with_csr=True):
        HeaderInserterExtractor.__init__(self,
            mode       = "extractor",
            data_width = data_width,
            with_csr   = with_csr,
        )

# RX Header Inserter -------------------------------------------------------------------------------

class RXHeaderInserter(HeaderInserterExtractor):
    def __init__(self, data_width=128, with_csr=True):
        HeaderInserterExtractor.__init__(self,
            mode       = "inserter",
            data_width = data_width,
            with_csr   = with_csr,
        )

# TX/RX Header -------------------------------------------------------------------------------------

class TXRXHeader(LiteXModule):
    def __init__(self, data_width, with_csr=True):
        # TX.
        self.tx = TXHeaderExtractor(data_width, with_csr)

        # RX.
        self.rx = RXHeaderInserter(data_width, with_csr)

        # CSR.
        if with_csr:
            self.last_tx_header    = CSRStatus(64, description="Last TX Header.")
            self.last_tx_timestamp = CSRStatus(64, description="Last TX Timestamp.")
            self.last_rx_header    = CSRStatus(64, description="Last RX Header.")
            self.last_rx_timestamp = CSRStatus(64, description="Last RX Timestamp.")
            # Timed-TX gate / timestamp-plane CSRs. Declared AFTER the pre-existing CSRs on
            # purpose: they are appended at the end of the HEADER CSR block, so every register
            # above keeps its pre-gate address and software built against either csr.h vintage
            # keeps addressing the common registers correctly (presence of the gate is
            # advertised through the capability features CSR, not probed by address).
            self._tx_offset    = CSRStorage(64, reset=0, description=
                "Timed-TX pipeline offset (ns): added to the FPGA time before comparing against the "
                "header air-time so the signal is on the air at exactly the timestamp (loopback-calibrated).")
            self._tx_underflow = CSRStatus(32, description=
                "TX underflow count: timed frames that missed their air-time (dropped whole; "
                "the RFIC aired zeros for them).")
            self._rx_offset    = CSRStorage(64, reset=0, description=
                "RX timestamp offset (ns): subtracted from the FPGA time before insertion into the "
                "RX header, referring the stamp back to the antenna plane (the mirror of tx_offset).")
            # TX lead for the TX gating of the RFIC (TDD), appended after the gate CSRs.
            self._tx_lead      = CSRStorage(32, reset=20000, description=
                "TX lead time (ns): the TX path of the RFIC is turned on this long before a timed "
                "frame airs, when the TX gating of the RFIC (ad9361 txnrx_control.auto) is enabled.")
            # TX resyncs, appended after the TX lead.
            self._tx_resyncs   = CSRStatus(32, description=
                "TX resync count: times the TX header extractor skipped words to find the start of a "
                "frame, after data lost before the gate (free-running). The frame whose start was "
                "lost is not transmitted, the RFIC airs zeros in its place.")
            self.comb += [
                self.tx.tx_offset.eq(self._tx_offset.storage),
                self._tx_underflow.status.eq(self.tx.underflow),
                self.rx.rx_offset.eq(self._rx_offset.storage),
                self.tx.tx_lead.eq(self._tx_lead.storage),
                self._tx_resyncs.status.eq(self.tx.resyncs),
            ]
            self.sync += [
                # Reset.
                If(self.tx.reset,
                    self.last_tx_header.status.eq(0),
                    self.last_tx_timestamp.status.eq(0),
                ),
                If(self.rx.reset,
                    self.last_rx_header.status.eq(0),
                    self.last_rx_timestamp.status.eq(0),
                ),
                # TX Update.
                If(self.tx.update,
                    self.last_tx_header.status.eq(self.tx.header),
                    self.last_tx_timestamp.status.eq(self.tx.timestamp),
                ),
                # RX Update (stamp_time: the antenna-plane value actually inserted).
                If(self.rx.update,
                    self.last_rx_header.status.eq(self.rx.header),
                    self.last_rx_timestamp.status.eq(self.rx.stamp_time),
                )
            ]
