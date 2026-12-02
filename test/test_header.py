#!/usr/bin/env python3
#
# This file is part of LiteX-M2SDR.
#
# Copyright (c) 2026 Enjoy-Digital <enjoy-digital.fr>
# SPDX-License-Identifier: BSD-2-Clause

from migen import *
from migen.sim import passive
import random

from litex.gen.sim import run_simulation

from litex_m2sdr.gateware.header import HeaderInserterExtractor

# Header Inserter/Extractor Tests -----------------------------------------------------------------


def test_header_inserter():
    """Verify inserter emits header/timestamp then payload with correct framing flags."""
    dut = HeaderInserterExtractor(mode="inserter", data_width=64, with_csr=False)

    payload = [0x100, 0x101, 0x102]
    header = 0x1122334455667788
    timestamp = 0x0123456789ABCDEF
    captured = []

    def gen():
        yield dut.enable.eq(1)
        yield dut.header_enable.eq(1)
        yield dut.frame_cycles.eq(len(payload))
        yield dut.header.eq(header)
        yield dut.timestamp.eq(timestamp)
        yield dut.source.ready.eq(1)

        for i, word in enumerate(payload):
            while not (yield dut.sink.ready):
                yield
            yield dut.sink.valid.eq(1)
            yield dut.sink.first.eq(i == 0)
            yield dut.sink.last.eq(i == len(payload) - 1)
            yield dut.sink.data.eq(word)
            yield
            yield dut.sink.valid.eq(0)
            yield dut.sink.first.eq(0)
            yield dut.sink.last.eq(0)
            yield

        for _ in range(8):
            yield

    @passive
    def mon():
        while True:
            if (yield dut.source.valid) and (yield dut.source.ready):
                captured.append(((yield dut.source.data), (yield dut.source.first), (yield dut.source.last)))
            yield

    run_simulation(dut, [gen(), mon()])

    assert [w for w, _, _ in captured[:5]] == [header, timestamp] + payload
    assert [f for _, f, _ in captured[:5]] == [1, 0, 0, 0, 0]
    assert [l for _, _, l in captured[:5]] == [0, 0, 0, 0, 1]


def test_header_extractor():
    """Verify extractor captures header/timestamp and forwards payload framing correctly."""
    dut = HeaderInserterExtractor(mode="extractor", data_width=64, with_csr=False)

    header = 0xA1A2A3A4A5A6A7A8
    timestamp = 0x0F1E2D3C4B5A6978
    payload = [0x200, 0x201, 0x202]
    out_payload = []
    updates = []

    def gen():
        yield dut.enable.eq(1)
        yield dut.header_enable.eq(1)
        yield dut.frame_cycles.eq(len(payload))
        yield dut.source.ready.eq(1)
        # Release the timed-TX gate immediately: FPGA time == air-time -> forward the frame
        # the cycle it is due (the extractor holds each frame until dut.time reaches the
        # captured timestamp; see the gate tests below).
        yield dut.time.eq(timestamp)

        sequence = [header, timestamp] + payload
        for i, word in enumerate(sequence):
            while not (yield dut.sink.ready):
                yield
            yield dut.sink.valid.eq(1)
            yield dut.sink.first.eq(i == 0)
            yield dut.sink.last.eq(i == len(sequence) - 1)
            yield dut.sink.data.eq(word)
            yield
            yield dut.sink.valid.eq(0)
            yield dut.sink.first.eq(0)
            yield dut.sink.last.eq(0)
            yield

        for _ in range(8):
            yield

    @passive
    def mon():
        while True:
            if (yield dut.update):
                updates.append(((yield dut.header), (yield dut.timestamp)))
            if (yield dut.source.valid) and (yield dut.source.ready):
                out_payload.append(((yield dut.source.data), (yield dut.source.last)))
            yield

    run_simulation(dut, [gen(), mon()])

    assert updates
    assert updates[-1] == (header, timestamp)
    assert [w for w, _ in out_payload[:3]] == payload
    assert [l for _, l in out_payload[:3]] == [0, 0, 1]


def test_header_inserter_reset_drains_then_starts_on_header():
    """In reset (stream disabled), the inserter drains its sink and sends nothing downstream, even
    with the source stalled; the first word sent after the reset is a header."""
    dut = HeaderInserterExtractor(mode="inserter", data_width=64, with_csr=False)

    header = 0x1122334455667788
    drained = []
    captured = []

    def gen():
        yield dut.enable.eq(1)
        yield dut.header_enable.eq(1)
        yield dut.frame_cycles.eq(4)
        yield dut.header.eq(header)
        yield dut.timestamp.eq(0x1000)
        yield dut.sink.valid.eq(1)
        yield dut.sink.data.eq(0xdead)

        # Stream disabled: reset asserted, source stalled.
        yield dut.reset.eq(1)
        yield dut.source.ready.eq(0)
        for _ in range(16):
            yield
            drained.append((yield dut.sink.ready))
            assert (yield dut.source.valid) == 0

        # Stream enabled.
        yield dut.sink.data.eq(0xbeef)
        yield dut.reset.eq(0)
        yield dut.source.ready.eq(1)
        for _ in range(12):
            yield

    @passive
    def mon():
        while True:
            if (yield dut.source.valid) and (yield dut.source.ready):
                captured.append((yield dut.source.data))
            yield

    run_simulation(dut, [gen(), mon()])

    assert all(drained[1:])
    assert captured[0] == header
    assert captured[1] == 0x1000
    assert set(captured[2:6]) == {0xbeef}


def test_header_inserter_single_word_128():
    """128-bit: the inserter emits the whole header ([timestamp|sync] in ONE word, low half =
    sync = first buffer bytes) and then the payload, with correct framing flags."""
    dut = HeaderInserterExtractor(mode="inserter", data_width=128, with_csr=False)

    payload = [0x100, 0x101, 0x102]
    header = 0x1122334455667788
    timestamp = 0x0123456789ABCDEF
    captured = []

    def gen():
        yield dut.enable.eq(1)
        yield dut.header_enable.eq(1)
        yield dut.frame_cycles.eq(len(payload))
        yield dut.header.eq(header)
        yield dut.timestamp.eq(timestamp)
        yield dut.source.ready.eq(1)

        for i, word in enumerate(payload):
            while not (yield dut.sink.ready):
                yield
            yield dut.sink.valid.eq(1)
            yield dut.sink.first.eq(i == 0)
            yield dut.sink.last.eq(i == len(payload) - 1)
            yield dut.sink.data.eq(word)
            yield
            yield dut.sink.valid.eq(0)
            yield dut.sink.first.eq(0)
            yield dut.sink.last.eq(0)
            yield

        for _ in range(8):
            yield

    @passive
    def mon():
        while True:
            if (yield dut.source.valid) and (yield dut.source.ready):
                captured.append(((yield dut.source.data), (yield dut.source.first), (yield dut.source.last)))
            yield

    run_simulation(dut, [gen(), mon()])

    assert [w for w, _, _ in captured[:4]] == [(timestamp << 64) | header] + payload
    assert [f for _, f, _ in captured[:4]] == [1, 0, 0, 0]
    assert [l for _, _, l in captured[:4]] == [0, 0, 0, 1]


def test_header_extractor_single_word_128():
    """128-bit: the extractor captures sync + timestamp from the single header word and
    forwards the payload with correct framing flags."""
    dut = HeaderInserterExtractor(mode="extractor", data_width=128, with_csr=False)

    header = 0xA1A2A3A4A5A6A7A8
    timestamp = 0x0F1E2D3C4B5A6978
    payload = [0x200, 0x201, 0x202]
    out_payload = []
    updates = []

    def gen():
        yield dut.enable.eq(1)
        yield dut.header_enable.eq(1)
        yield dut.frame_cycles.eq(len(payload))
        yield dut.source.ready.eq(1)
        # Release the timed-TX gate immediately (FPGA time == air-time, see the gate tests).
        yield dut.time.eq(timestamp)

        sequence = [(timestamp << 64) | header] + payload
        for i, word in enumerate(sequence):
            while not (yield dut.sink.ready):
                yield
            yield dut.sink.valid.eq(1)
            yield dut.sink.first.eq(i == 0)
            yield dut.sink.last.eq(i == len(sequence) - 1)
            yield dut.sink.data.eq(word)
            yield
            yield dut.sink.valid.eq(0)
            yield dut.sink.first.eq(0)
            yield dut.sink.last.eq(0)
            yield

        for _ in range(8):
            yield

    @passive
    def mon():
        while True:
            if (yield dut.update):
                updates.append(((yield dut.header), (yield dut.timestamp)))
            if (yield dut.source.valid) and (yield dut.source.ready):
                out_payload.append(((yield dut.source.data), (yield dut.source.last)))
            yield

    run_simulation(dut, [gen(), mon()])

    assert updates
    assert updates[-1] == (header, timestamp)
    assert [w for w, _ in out_payload[:3]] == payload
    assert [l for _, l in out_payload[:3]] == [0, 0, 1]


def test_header_inserter_header_disabled_passthrough():
    """Verify inserter is payload passthrough when header insertion is disabled."""
    dut = HeaderInserterExtractor(mode="inserter", data_width=64, with_csr=False)
    payload = [0x10, 0x11, 0x12, 0x13]
    out = []

    def gen():
        yield dut.enable.eq(1)
        yield dut.header_enable.eq(0)
        yield dut.frame_cycles.eq(len(payload))
        yield dut.source.ready.eq(1)
        for i, word in enumerate(payload):
            while not (yield dut.sink.ready):
                yield
            yield dut.sink.valid.eq(1)
            yield dut.sink.first.eq(i == 0)
            yield dut.sink.last.eq(i == len(payload) - 1)
            yield dut.sink.data.eq(word)
            yield
            yield dut.sink.valid.eq(0)
            yield
        for _ in range(4):
            yield

    @passive
    def mon():
        while True:
            if (yield dut.source.valid) and (yield dut.source.ready):
                out.append(((yield dut.source.data), (yield dut.source.first), (yield dut.source.last)))
            yield

    run_simulation(dut, [gen(), mon()])
    assert [w for w, _, _ in out] == payload
    assert [f for _, f, _ in out] == [0, 0, 0, 0]
    assert [l for _, _, l in out] == [0, 0, 0, 1]


def test_header_inserter_random_backpressure_stress():
    """Stress inserter under random output backpressure and check frame boundaries."""
    random.seed(0xC0DE)
    dut = HeaderInserterExtractor(mode="inserter", data_width=64, with_csr=False)
    payload = [0x100 + i for i in range(12)]
    out = []
    done_sending = [False]
    hold_ready = [False]

    def gen():
        yield dut.enable.eq(1)
        yield dut.header_enable.eq(1)
        yield dut.frame_cycles.eq(len(payload))
        yield dut.header.eq(0x1234567890ABCDEF)
        yield dut.timestamp.eq(0x0BADF00DCAFEBABE)

        for i, word in enumerate(payload):
            while not (yield dut.sink.ready):
                yield
            hold_ready[0] = True
            yield dut.sink.valid.eq(1)
            yield dut.sink.first.eq(i == 0)
            yield dut.sink.last.eq(i == len(payload) - 1)
            yield dut.sink.data.eq(word)
            yield
            yield dut.sink.valid.eq(0)
            yield dut.sink.first.eq(0)
            yield dut.sink.last.eq(0)
            hold_ready[0] = False
            yield

        done_sending[0] = True
        for _ in range(128):
            yield

    @passive
    def ready_stress():
        while True:
            if done_sending[0]:
                yield dut.source.ready.eq(1)
            elif hold_ready[0]:
                yield dut.source.ready.eq(1)
            else:
                yield dut.source.ready.eq(0 if random.random() < 0.25 else 1)
            yield

    @passive
    def mon():
        while True:
            if (yield dut.source.valid) and (yield dut.source.ready):
                out.append(((yield dut.source.data), (yield dut.source.last)))
            yield

    run_simulation(dut, [gen(), ready_stress(), mon()])

    # Detect frame boundaries from source.last and validate each frame structure.
    frames = []
    cur = []
    for w, l in out:
        cur.append(w)
        if l:
            frames.append(cur)
            cur = []
    assert frames
    first = frames[0]
    assert first[:2] == [0x1234567890ABCDEF, 0x0BADF00DCAFEBABE]
    assert first[2:2 + len(payload)] == payload


def test_header_inserter_frame_invariants_per_cycle():
    """Check per-cycle invariants for first frame: header, timestamp, payload, last."""
    dut = HeaderInserterExtractor(mode="inserter", data_width=64, with_csr=False)
    payload = [0xAA, 0xBB, 0xCC, 0xDD]
    accepted = []

    def gen():
        yield dut.enable.eq(1)
        yield dut.header_enable.eq(1)
        yield dut.frame_cycles.eq(len(payload))
        yield dut.header.eq(0x1111111122222222)
        yield dut.timestamp.eq(0x3333333344444444)
        yield dut.source.ready.eq(1)
        for i, w in enumerate(payload):
            while not (yield dut.sink.ready):
                yield
            yield dut.sink.valid.eq(1)
            yield dut.sink.first.eq(i == 0)
            yield dut.sink.last.eq(i == len(payload) - 1)
            yield dut.sink.data.eq(w)
            yield
            yield dut.sink.valid.eq(0)
            yield dut.sink.first.eq(0)
            yield dut.sink.last.eq(0)
            yield
        for _ in range(16):
            yield

    @passive
    def mon():
        while True:
            if (yield dut.source.valid) and (yield dut.source.ready):
                accepted.append({
                    "data":  (yield dut.source.data),
                    "first": (yield dut.source.first),
                    "last":  (yield dut.source.last),
                })
            yield

    run_simulation(dut, [gen(), mon()])

    # First frame structure invariant: [header, timestamp, payload...last]
    frame = accepted[:2 + len(payload)]
    assert len(frame) == 2 + len(payload)
    assert frame[0]["data"] == 0x1111111122222222 and frame[0]["first"] == 1 and frame[0]["last"] == 0
    assert frame[1]["data"] == 0x3333333344444444 and frame[1]["first"] == 0 and frame[1]["last"] == 0
    assert [x["data"] for x in frame[2:]] == payload
    assert [x["first"] for x in frame[2:]] == [0] * len(payload)
    assert [x["last"] for x in frame[2:]] == [0, 0, 0, 1]


def test_header_inserter_zero_frame_cycles_behaves_as_single_word_frames():
    """Verify frame_cycles=0 corner case behaves as one-word payload frames."""
    dut = HeaderInserterExtractor(mode="inserter", data_width=64, with_csr=False)
    out = []

    def gen():
        yield dut.enable.eq(1)
        yield dut.header_enable.eq(1)
        yield dut.frame_cycles.eq(0)  # Corner case under test.
        yield dut.header.eq(0xAAAA0000AAAA0000)
        yield dut.timestamp.eq(0xBBBB0000BBBB0000)
        yield dut.source.ready.eq(1)

        for i, w in enumerate([0x10, 0x11]):
            while not (yield dut.sink.ready):
                yield
            yield dut.sink.valid.eq(1)
            yield dut.sink.first.eq(i == 0)
            yield dut.sink.last.eq(1)
            yield dut.sink.data.eq(w)
            yield
            yield dut.sink.valid.eq(0)
            yield dut.sink.first.eq(0)
            yield dut.sink.last.eq(0)
            yield
        for _ in range(16):
            yield

    @passive
    def mon():
        while True:
            if (yield dut.source.valid) and (yield dut.source.ready):
                out.append(((yield dut.source.data), (yield dut.source.last)))
            yield

    run_simulation(dut, [gen(), mon()])

    # Expect: header/timestamp before each payload beat, and payload beat marked last.
    first_frame = out[:3]
    second_frame = out[3:6]
    assert [w for w, _ in first_frame] == [0xAAAA0000AAAA0000, 0xBBBB0000BBBB0000, 0x10]
    assert [l for _, l in first_frame] == [0, 0, 1]
    assert [w for w, _ in second_frame] == [0xAAAA0000AAAA0000, 0xBBBB0000BBBB0000, 0x11]
    assert [l for _, l in second_frame] == [0, 0, 1]


def test_header_extractor_header_disabled_passthrough():
    """Verify extractor is payload passthrough when header extraction is disabled."""
    dut = HeaderInserterExtractor(mode="extractor", data_width=64, with_csr=False)
    out = []

    def gen():
        yield dut.enable.eq(1)
        yield dut.header_enable.eq(0)
        yield dut.frame_cycles.eq(4)
        yield dut.source.ready.eq(1)

        for i, word in enumerate([0x20, 0x21, 0x22, 0x23]):
            while not (yield dut.sink.ready):
                yield
            yield dut.sink.valid.eq(1)
            yield dut.sink.first.eq(i == 0)
            yield dut.sink.last.eq(i == 3)
            yield dut.sink.data.eq(word)
            yield
            yield dut.sink.valid.eq(0)
            yield dut.sink.first.eq(0)
            yield dut.sink.last.eq(0)
            yield

        for _ in range(4):
            yield

    @passive
    def mon():
        while True:
            if (yield dut.source.valid) and (yield dut.source.ready):
                out.append(((yield dut.source.data), (yield dut.source.first), (yield dut.source.last)))
            yield

    run_simulation(dut, [gen(), mon()])

    assert [w for w, _, _ in out] == [0x20, 0x21, 0x22, 0x23]
    assert [f for _, f, _ in out] == [0, 0, 0, 0]
    assert [l for _, _, l in out] == [0, 0, 0, 1]


# Timed-TX Gate (extractor) Tests ------------------------------------------------------------------
#
# The extractor holds each captured frame until (dut.time + dut.tx_offset) reaches the frame's
# air-time (the captured header timestamp), then forwards it. timestamp 0 is the "untimed /
# transmit immediately" sentinel; a frame already past its air-time on arrival is dropped whole
# and counted in dut.underflow. Payload is forwarded only after the gate releases.

def _gate_frame_words(data_width, header, timestamp, payload):
    """Wire words for one framed buffer: 128-bit packs [timestamp|sync] into one header word,
    64-bit uses a sync word then a timestamp word."""
    if data_width == 128:
        return [((timestamp << 64) | header)] + list(payload)
    return [header, timestamp] + list(payload)


def _run_gate(timestamp, time_start, time_release=None, tx_offset=0, frame_cycles=3,
              data_width=64):
    """Push one framed buffer through the extractor gate. dut.time starts at time_start and,
    if time_release is given, is raised to it after the frame is captured (models the FPGA
    time crossing the air-time while the frame is held). Returns (out_payload, underflow)."""
    dut = HeaderInserterExtractor(mode="extractor", data_width=data_width, with_csr=False)
    header  = 0xA1A2A3A4A5A6A7A8
    payload = [0x300 + i for i in range(frame_cycles)]
    words   = _gate_frame_words(data_width, header, timestamp, payload)
    out     = []
    result  = {}

    def gen_sink():
        yield dut.enable.eq(1)
        yield dut.header_enable.eq(1)
        yield dut.frame_cycles.eq(frame_cycles)
        yield dut.tx_offset.eq(tx_offset)
        yield dut.source.ready.eq(1)
        for i, word in enumerate(words):
            guard = 0
            while not (yield dut.sink.ready):
                yield
                guard += 1
                assert guard < 500, "gate never accepted the payload (stuck in WAIT?)"
            yield dut.sink.valid.eq(1)
            yield dut.sink.first.eq(i == 0)
            yield dut.sink.last.eq(i == len(words) - 1)
            yield dut.sink.data.eq(word)
            yield
            yield dut.sink.valid.eq(0)
            yield dut.sink.first.eq(0)
            yield dut.sink.last.eq(0)
            yield
        for _ in range(12):
            yield
        result["underflow"] = (yield dut.underflow)

    @passive
    def gen_time():
        yield dut.time.eq(time_start)
        for _ in range(24):
            yield
        if time_release is not None:
            yield dut.time.eq(time_release)
        while True:
            yield

    @passive
    def mon():
        while True:
            if (yield dut.source.valid) and (yield dut.source.ready):
                out.append((yield dut.source.data))
            yield

    run_simulation(dut, [gen_sink(), gen_time(), mon()])
    return out, result.get("underflow", 0)


def test_gate_untimed_passthrough():
    """timestamp 0 (untimed) transmits immediately, even with FPGA time far ahead."""
    payload = [0x300, 0x301, 0x302]
    for dw in (64, 128):
        out, underflow = _run_gate(timestamp=0, time_start=1_000_000, data_width=dw)
        assert out == payload, (dw, out)
        assert underflow == 0, (dw, underflow)


def test_gate_release_at_exact_time():
    """A timed frame whose air-time equals the current FPGA time forwards immediately."""
    payload = [0x300, 0x301, 0x302]
    for dw in (64, 128):
        out, underflow = _run_gate(timestamp=5000, time_start=5000, data_width=dw)
        assert out == payload, (dw, out)
        assert underflow == 0, (dw, underflow)


def test_gate_hold_then_release():
    """A timed frame is held (no output) while FPGA time < air-time, then forwarded the
    moment time crosses the air-time."""
    payload = [0x300, 0x301, 0x302]
    for dw in (64, 128):
        # time starts below the air-time (held), then rises to exactly the air-time.
        out, underflow = _run_gate(timestamp=5000, time_start=1000, time_release=5000,
                                   data_width=dw)
        assert out == payload, (dw, out)
        assert underflow == 0, (dw, underflow)


def test_gate_drop_when_late():
    """A timed frame already past its air-time on arrival is dropped: the extractor airs ZEROS
    for the frame's whole duration (paced to the RFIC sample rate, like a real frame -- NOT
    fast-drained, which would race the DMA reader) and counts one TX underflow."""
    for dw in (64, 128):
        out, underflow = _run_gate(timestamp=5000, time_start=9000, data_width=dw)
        assert out == [0, 0, 0], (dw, out)  # frame_cycles=3 zero words aired for the dropped frame
        assert underflow == 1, (dw, underflow)


def test_gate_tx_offset_shifts_release():
    """tx_offset is added to FPGA time before comparing to the air-time: with time=air-time-
    offset the frame is due now and forwards."""
    payload = [0x300, 0x301, 0x302]
    for dw in (64, 128):
        out, underflow = _run_gate(timestamp=5000, time_start=4000, tx_offset=1000,
                                   data_width=dw)
        assert out == payload, (dw, out)
        assert underflow == 0, (dw, underflow)


def _run_gate_frames(frames, time_start, time_release=None, frame_cycles=3, data_width=64):
    """Push several framed buffers through the extractor gate. dut.time starts at time_start and,
    if time_release is given, is raised to it after the frames are captured (models FPGA time
    crossing the air-times while frames are held). Frame boundaries are driven by sink.first +
    frame_cycles (the gate keys on the header, not sink.last).
    frames is a list of (timestamp, payload). Returns (out_payload, final_underflow)."""
    dut    = HeaderInserterExtractor(mode="extractor", data_width=data_width, with_csr=False)
    header = 0xA1A2A3A4A5A6A7A8
    words  = []
    starts = set()
    for ts, payload in frames:
        starts.add(len(words))
        words += _gate_frame_words(data_width, header, ts, payload)
    out    = []
    result = {}

    def gen_sink():
        yield dut.enable.eq(1)
        yield dut.header_enable.eq(1)
        yield dut.frame_cycles.eq(frame_cycles)
        yield dut.source.ready.eq(1)
        for i, word in enumerate(words):
            guard = 0
            while not (yield dut.sink.ready):
                yield
                guard += 1
                assert guard < 500, "gate never accepted the payload (stuck in WAIT?)"
            yield dut.sink.valid.eq(1)
            yield dut.sink.first.eq(1 if i in starts else 0)
            yield dut.sink.data.eq(word)
            yield
            yield dut.sink.valid.eq(0)
            yield dut.sink.first.eq(0)
            yield
        for _ in range(16):
            yield
        result["underflow"] = (yield dut.underflow)

    @passive
    def gen_time():
        yield dut.time.eq(time_start)
        for _ in range(24):
            yield
        if time_release is not None:
            yield dut.time.eq(time_release)
        while True:
            yield

    @passive
    def mon():
        while True:
            if (yield dut.source.valid) and (yield dut.source.ready):
                out.append((yield dut.source.data))
            yield

    run_simulation(dut, [gen_sink(), gen_time(), mon()])
    return out, result.get("underflow", 0)


def test_gate_back_to_back_timed_air():
    """Two consecutive TIMED frames both air as FPGA time rises past their air-times -- the gate
    re-anchors on the second header rather than staying latched on the first frame's air-time."""
    for dw in (64, 128):
        frames = [(5000, [0x300, 0x301, 0x302]), (8000, [0x400, 0x401, 0x402])]
        out, underflow = _run_gate_frames(frames, time_start=1000, time_release=8000,
                                          data_width=dw)
        assert out == [0x300, 0x301, 0x302, 0x400, 0x401, 0x402], (dw, out)
        assert underflow == 0, (dw, underflow)


def test_gate_wait_overshoot_release():
    """FPGA time jumps PAST the air-time in one step (time_release strictly greater than the
    timestamp): the held frame still releases -- exercises the WAIT `gate_now >= timestamp` branch
    on its strict-greater side (the GATE-state check only ever sees `==`)."""
    payload = [0x300, 0x301, 0x302]
    for dw in (64, 128):
        out, underflow = _run_gate(timestamp=5000, time_start=1000, time_release=6000,
                                   data_width=dw)
        assert out == payload, (dw, out)
        assert underflow == 0, (dw, underflow)


def test_gate_drop_recovers():
    """A late frame drops (airs zeros, underflow++), then the next untimed frame airs normally,
    confirming the gate re-anchors on the following header after a drop."""
    for dw in (64, 128):
        frames = [(5000, [0x300, 0x301, 0x302]),   # air-time in the past -> dropped
                  (0,    [0x400, 0x401, 0x402])]    # untimed -> immediate
        out, underflow = _run_gate_frames(frames, time_start=9000, data_width=dw)
        assert out == [0, 0, 0, 0x400, 0x401, 0x402], (dw, out)
        assert underflow == 1, (dw, underflow)


def test_gate_drop_frame_cycles_gt3_reanchors():
    """A dropped frame airs EXACTLY frame_cycles zero words (here 5, not the default 3) and the
    gate re-anchors on the next header, so the following untimed 5-word frame airs intact."""
    for dw in (64, 128):
        frames = [(5000, [0x300 + i for i in range(5)]),   # late -> dropped (5 zero words)
                  (0,    [0x400 + i for i in range(5)])]    # untimed -> immediate
        out, underflow = _run_gate_frames(frames, time_start=9000, frame_cycles=5, data_width=dw)
        assert out == [0]*5 + [0x400, 0x401, 0x402, 0x403, 0x404], (dw, out)
        assert underflow == 1, (dw, underflow)


# RX Timestamp Plane (inserter rx_offset) Tests ----------------------------------------------------
#
# The inserter stamps each buffer with its time input referred back to the antenna plane:
# stamp = time - rx_offset (clamped at 0), the mirror of the extractor's tx_offset. With both
# offsets calibrated, TX and RX timestamps share one reference plane.

def _run_inserter_stamp(timestamp, rx_offset):
    """Push one framed buffer through the inserter and return the captured stamp word."""
    dut = HeaderInserterExtractor(mode="inserter", data_width=64, with_csr=False)
    payload  = [0x100, 0x101, 0x102]
    header   = 0x1122334455667788
    captured = []

    def gen():
        yield dut.enable.eq(1)
        yield dut.header_enable.eq(1)
        yield dut.frame_cycles.eq(len(payload))
        yield dut.header.eq(header)
        yield dut.timestamp.eq(timestamp)
        yield dut.rx_offset.eq(rx_offset)
        yield dut.source.ready.eq(1)

        for i, word in enumerate(payload):
            while not (yield dut.sink.ready):
                yield
            yield dut.sink.valid.eq(1)
            yield dut.sink.first.eq(i == 0)
            yield dut.sink.last.eq(i == len(payload) - 1)
            yield dut.sink.data.eq(word)
            yield
            yield dut.sink.valid.eq(0)
            yield dut.sink.first.eq(0)
            yield dut.sink.last.eq(0)
            yield

        for _ in range(8):
            yield

    @passive
    def mon():
        while True:
            if (yield dut.source.valid) and (yield dut.source.ready):
                captured.append((yield dut.source.data))
            yield

    run_simulation(dut, [gen(), mon()])
    assert captured[0] == header, captured
    return captured[1]


def test_header_inserter_rx_offset_zero_is_bitexact():
    """rx_offset = 0 (the reset value) stamps the time input unchanged -- pre-rx_offset
    behavior is preserved bit-exactly."""
    assert _run_inserter_stamp(timestamp=0x0123456789ABCDEF, rx_offset=0) == 0x0123456789ABCDEF


def test_header_inserter_rx_offset_shifts_timestamp():
    """rx_offset is subtracted from the time input before insertion, referring the stamp
    back to the antenna plane."""
    assert _run_inserter_stamp(timestamp=1_000_000, rx_offset=1_500) == 998_500


def test_header_inserter_rx_offset_clamps_at_zero():
    """A boot-time stamp (time still below rx_offset) clamps to 0 instead of wrapping to a
    huge bogus value."""
    assert _run_inserter_stamp(timestamp=1_000, rx_offset=1_500) == 0


def test_gate_tx_lead():
    """lead is set while a held timed frame airs within tx_lead ns, and not for untimed frames."""
    for dw in (64, 128):
        for timestamp, time_start, expect in [
            (5000, 1000, False), # Air-time 4000 ns away, lead 1000 ns: no lead while held.
            (5000, 4500, True),  # Air-time 500 ns away: lead.
            (0,    4500, False), # Untimed frame: no lead.
        ]:
            dut = HeaderInserterExtractor(mode="extractor", data_width=dw, with_csr=False)
            words = _gate_frame_words(dw, 0xA1A2A3A4A5A6A7A8, timestamp, [0x300, 0x301, 0x302])
            seen = []

            def gen():
                yield dut.enable.eq(1)
                yield dut.header_enable.eq(1)
                yield dut.frame_cycles.eq(3)
                yield dut.tx_lead.eq(1000)
                yield dut.time.eq(time_start)
                yield dut.source.ready.eq(1)
                for i, word in enumerate(words[:2 if dw == 64 else 1]):
                    while not (yield dut.sink.ready):
                        yield
                    yield dut.sink.valid.eq(1)
                    yield dut.sink.first.eq(i == 0)
                    yield dut.sink.data.eq(word)
                    yield
                    yield dut.sink.valid.eq(0)
                    yield
                for _ in range(16):
                    seen.append((yield dut.lead))
                    yield

            run_simulation(dut, gen())
            assert any(seen) == expect, (dw, timestamp, time_start, seen)

def _extractor_resyncs(frames, frame_cycles=3):
    """Untimed frames (timestamp 0) into the extractor: (resyncs, payload words out)."""
    dut = HeaderInserterExtractor(mode="extractor", data_width=64, with_csr=False)
    out = []

    def gen():
        yield dut.enable.eq(1)
        yield dut.header_enable.eq(1)
        yield dut.frame_cycles.eq(frame_cycles)
        yield dut.source.ready.eq(1)
        for words in frames:
            for i, word in enumerate(words):
                yield dut.sink.valid.eq(1)
                yield dut.sink.first.eq(i == 0)
                yield dut.sink.data.eq(word)
                yield
                while not (yield dut.sink.ready):
                    yield
        yield dut.sink.valid.eq(0)
        for _ in range(8):
            yield

    @passive
    def mon():
        while True:
            if (yield dut.source.valid) and (yield dut.source.ready):
                out.append((yield dut.source.data))
            yield

    resyncs = []
    def end():
        for _ in range(400):
            yield
        resyncs.append((yield dut.resyncs))

    run_simulation(dut, [gen(), mon(), end()])
    return resyncs[0], out

def test_header_extractor_no_resync_on_whole_frames():
    sync = 0x5aa5_5aa5_5aa5_5aa5
    frames = [[sync, 0, 0x100 + 3*n, 0x101 + 3*n, 0x102 + 3*n] for n in range(3)]
    resyncs, out = _extractor_resyncs(frames)
    assert resyncs == 0
    assert out == [0x100 + i for i in range(9)]

def test_header_extractor_counts_a_resync_after_lost_data():
    # The second frame lost a word (a datagram on Ethernet): the extractor completes it with the
    # start of the third frame, skips the rest of the third frame and finds the fourth: one resync.
    sync = 0x5aa5_5aa5_5aa5_5aa5
    frames = [
        [sync, 0, 0x100, 0x101, 0x102],
        [sync, 0, 0x110,        0x112],
        [sync, 0, 0x120, 0x121, 0x122],
        [sync, 0, 0x130, 0x131, 0x132],
    ]
    resyncs, out = _extractor_resyncs(frames)
    assert resyncs == 1
    assert out[:3] == [0x100, 0x101, 0x102]
    assert out[-3:] == [0x130, 0x131, 0x132]
    assert 0x120 not in out
