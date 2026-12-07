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

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT))

from litex_m2sdr.boards      import BOARD_NAMES, get_board
from litex_m2sdr.boards.base import SDRBoard, BOARD_ID_M2SDR, BOARD_ID_EXTERNAL

# Helpers ------------------------------------------------------------------------------------------

def load_soc_module():
    spec    = importlib.util.spec_from_file_location("litex_m2sdr_soc_boards", ROOT / "litex_m2sdr.py")
    soc_mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(soc_mod)
    return soc_mod

# Registry -----------------------------------------------------------------------------------------

def test_registry():
    assert BOARD_NAMES == ["m2sdr"]
    assert get_board("m2sdr").variant == "m2"
    with pytest.raises(ValueError, match="Unknown board"):
        get_board("sdr42")

def test_build_names():
    # M2SDR build names are unchanged by the board abstraction.
    assert get_board("m2sdr", variant="m2").build_name()        == "litex_m2sdr_m2"
    assert get_board("m2sdr", variant="baseboard").build_name() == "litex_m2sdr_baseboard"
    assert get_board("m2sdr", variant="rpi5hat").build_name()   == "litex_m2sdr_rpi5hat"

# Checks -------------------------------------------------------------------------------------------

class PCIeOnlyBoard(SDRBoard):
    name       = "pcie_only"
    features   = {"pcie"}
    pcie_lanes = [1]

@pytest.mark.parametrize("kwargs, message", [
    (dict(with_eth=True),                "Ethernet is not supported on the pcie_only board"),
    (dict(with_sata=True),               "SATA is not supported on the pcie_only board"),
    (dict(with_white_rabbit=True),       "White Rabbit is not supported on the pcie_only board"),
    (dict(with_pcie=True, pcie_lanes=4), "supports PCIe x1"),
])
def test_board_rejects_unsupported_options(kwargs, message):
    with pytest.raises(ValueError, match=message):
        PCIeOnlyBoard().check(**kwargs)

def test_m2sdr_accepts_its_options():
    get_board("m2sdr").check(with_pcie=True, pcie_lanes=4, with_pcie_ptm=True, with_eth=True,
        with_sata=True, with_usb3=True, with_white_rabbit=True, with_gpio=True)

# SoC ----------------------------------------------------------------------------------------------

def test_soc_defaults_to_the_m2sdr_board():
    soc_mod = load_soc_module()
    soc     = soc_mod.BaseSoC(with_pcie=True)
    assert soc.board.name    == "m2sdr"
    assert soc.board.variant == "m2"
    assert soc.platform.device.startswith("xc7a200t")
    assert soc.capability._flash_image_size.status.reset.value == 0x00800000
    assert soc.capability._board.fields.board_id.reset.value   == BOARD_ID_M2SDR
    assert soc.capability._board.fields.rfic_count.reset.value == 1

def test_board_without_shared_qpll(tmp_path):
    """A board can have no shared QPLL (create_qpll() returns None): the PCIe PHY keeps its own."""
    from litex.soc.integration.builder import Builder
    from litex_m2sdr.boards.m2sdr      import M2SDRBoard

    class NoQPLLBoard(M2SDRBoard):
        def create_qpll(self, platform, **kwargs):
            return None

    soc = load_soc_module().BaseSoC(board=NoQPLLBoard(), with_pcie=True)
    Builder(soc, output_dir=str(tmp_path / "build"), compile_software=False).build(run=False)
    assert soc.qpll is None
    verilog = next((tmp_path / "build" / "gateware").glob("*.v")).read_text()
    assert "GTPE2_COMMON" not in verilog

# FPGA Family / PCIe Generation --------------------------------------------------------------------

def test_board_rejects_pcie_gen3_on_7series():
    with pytest.raises(ValueError, match="PCIe Gen3 needs an UltraScale\\+ FPGA"):
        get_board("m2sdr").check(with_pcie=True, pcie_lanes=1, pcie_gen=3)

def test_board_defaults():
    board = get_board("m2sdr")
    assert board.fpga_family       == "s7"
    assert board.pcie_gens[0]      == 2
    assert board.pcie_lanes[0]     == 1
    assert board.csr_address_width == 15
    assert board.sys_clk_freq is None

def test_board_ids():
    assert get_board("m2sdr").board_id == BOARD_ID_M2SDR
    assert PCIeOnlyBoard().board_id    == BOARD_ID_EXTERNAL
    assert PCIeOnlyBoard().variant     == "other"

# CSR Locations ------------------------------------------------------------------------------------

def test_board_csr_locations():
    soc_csr_map = load_soc_module().BaseSoC.csr_map
    class Board(SDRBoard):
        name    = "test"
        csr_map = {"rfic0": 50, "rfic1": 51, "board": 60}
    assert Board().check_csr_map(soc_csr_map) == Board.csr_map
    for csr_map, message in [
        ({"rfic0": 44},              "not a board location"),
        ({"rfic0": 57},              "not a board location"),
        ({"rfic0": 64},              "larger csr_address_width"),
        ({"rfic0": 50, "rfic1": 50}, "location twice"),
    ]:
        Board.csr_map = csr_map
        with pytest.raises(ValueError, match=message):
            Board().check_csr_map(soc_csr_map)

def test_extra_pcie_dmas_have_fixed_locations(tmp_path):
    from litex.soc.integration.builder import Builder
    soc = load_soc_module().BaseSoC(with_pcie=True, pcie_lanes=4, pcie_dmas=2)
    Builder(soc, output_dir=str(tmp_path / "build"), compile_software=False).build(run=False)
    assert soc.csr.locs["pcie_dma1"] == 57
    assert soc.csr.locs["pps_in"]    == 42
