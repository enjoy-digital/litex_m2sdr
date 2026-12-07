#!/usr/bin/env python3
#
# This file is part of LiteX-M2SDR.
#
# Copyright (c) 2026 Enjoy-Digital <enjoy-digital.fr>
# SPDX-License-Identifier: BSD-2-Clause

import sys
import importlib.util
from pathlib import Path

import pytest

from migen import *

from litex.soc.interconnect        import stream
from litex.soc.integration.builder import Builder

from litepcie.common import dma_layout

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT))

from litex_m2sdr.boards.m2sdr         import M2SDRBoard
from litex_m2sdr.gateware.rfic_core   import RFICCore
from litex_m2sdr.gateware.ad9361.core import AD9361RFIC

# Helpers ------------------------------------------------------------------------------------------

def load_soc_module():
    spec    = importlib.util.spec_from_file_location("litex_m2sdr_soc_rfic", ROOT / "litex_m2sdr.py")
    soc_mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(soc_mod)
    return soc_mod

class DummyRFIC(RFICCore):
    """RFIC core with the interface only: TX samples looped back to RX."""
    rfic_type   = 0x8
    sample_bits = 16

    def __init__(self, data_width=64):
        self.sink   = stream.Endpoint(dma_layout(data_width))
        self.source = stream.Endpoint(dma_layout(data_width))
        self.tx_fifo_no_priming = Signal()

        # # #

        self.comb += self.sink.connect(self.source)

class DummyRFICBoard(M2SDRBoard):
    name = "dummy_rfic"

    def create_rfics(self, soc, sys_clk_freq):
        return [("dummy_rfic", DummyRFIC())]

# Tests --------------------------------------------------------------------------------------------

def test_ad9361_implements_the_rfic_core_interface():
    assert issubclass(AD9361RFIC, RFICCore)
    assert AD9361RFIC.rfic_type   == 0x0
    assert AD9361RFIC.sample_bits == 12

def test_soc_with_a_board_rfic_core(tmp_path):
    soc = load_soc_module().BaseSoC(board=DummyRFICBoard(), with_pcie=True)
    Builder(soc, output_dir=str(tmp_path / "build"), compile_software=False).build(run=False)
    assert not hasattr(soc, "ad9361")
    assert isinstance(soc.dummy_rfic, DummyRFIC)
    assert len(soc.header.tx.sink.data)       == 64
    assert len(soc.crossbar.mux.source.data) == 64

def test_soc_rejects_several_rfic_cores():
    class Board(DummyRFICBoard):
        def create_rfics(self, soc, sys_clk_freq):
            return [("rfic0", DummyRFIC()), ("rfic1", DummyRFIC())]
    with pytest.raises(ValueError, match="Only one RFIC core"):
        load_soc_module().BaseSoC(board=Board(), with_pcie=True)
