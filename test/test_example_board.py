#!/usr/bin/env python3

#
# This file is part of LiteX-M2SDR.
#
# Copyright (c) 2026 Enjoy-Digital <enjoy-digital.fr>
# SPDX-License-Identifier: BSD-2-Clause

import sys
import shutil
import subprocess
from pathlib import Path

import pytest

from litex.soc.integration.builder import Builder

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT))

from litex_m2sdr        import boards
from litex_m2sdr.boards import BOARD_NAMES, get_board, load_board_module
from litex_m2sdr.soc    import BaseSoC

EXAMPLES = ROOT / "doc" / "examples"
USER     = ROOT / "litex_m2sdr" / "software" / "user"

@pytest.fixture
def registry():
    """Board registry restored after the test."""
    names, registered = list(BOARD_NAMES), dict(boards._boards)
    yield
    BOARD_NAMES[:] = names
    boards._boards.clear()
    boards._boards.update(registered)

# Tests --------------------------------------------------------------------------------------------

def test_example_board_builds(registry, tmp_path):
    """The example board of the Adding a board chapter elaborates, with its IDs and CSR location."""
    load_board_module(str(EXAMPLES / "example_board.py"))
    board = get_board("example", revision="r01")
    soc   = BaseSoC(board=board, with_pcie=True)
    Builder(soc, output_dir=str(tmp_path / "build"), compile_software=False).build(
        build_name=board.build_name(), run=False)

    assert board.build_name() == "litex_example_r01"
    assert not hasattr(soc, "ad9361")
    assert soc.csr.locs["example_rfic"] == 50
    fields = soc.capability._board.fields
    assert fields.board_id.reset.value    == 0x80
    assert fields.revision.reset.value    == 1
    assert fields.rfic_type.reset.value   == 0x8
    assert fields.sample_bits.reset.value == 16

@pytest.mark.skipif(shutil.which("cc") is None, reason="no C compiler")
def test_example_backend_compiles():
    """The example libm2sdr backend compiles against the library headers (libm2sdr/, kernel/)."""
    subprocess.run(["cc", "-fsyntax-only", "-Wall", "-Werror",
        f"-I{USER / 'libm2sdr'}", f"-I{USER.parent / 'kernel'}",
        str(EXAMPLES / "example_rfic_backend.c")], check=True)
