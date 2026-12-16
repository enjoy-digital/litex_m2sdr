#!/usr/bin/env python3

#
# This file is part of LiteX-M2SDR.
#
# Copyright (c) 2026 Enjoy-Digital <enjoy-digital.fr>
# SPDX-License-Identifier: BSD-2-Clause

import os
import sys
import importlib.util
from pathlib import Path

import pytest

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT))

from litex_m2sdr         import boards
from litex_m2sdr.boards  import BOARD_NAMES, get_board, register_board
from litex_m2sdr.boards.base  import SDRBoard
from litex_m2sdr.boards.m2sdr import M2SDRBoard

# Helpers ------------------------------------------------------------------------------------------

def load_script_module():
    spec   = importlib.util.spec_from_file_location("litex_m2sdr_script", ROOT / "litex_m2sdr.py")
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module

class ExternalBoard(SDRBoard):
    name     = "external"
    board_id = 0x80

@pytest.fixture
def registry():
    """Board registry restored after the test."""
    names, registered = list(BOARD_NAMES), dict(boards._boards)
    yield
    BOARD_NAMES[:] = names
    boards._boards.clear()
    boards._boards.update(registered)

# Tests --------------------------------------------------------------------------------------------

def test_script_reexports_the_soc_module():
    from litex_m2sdr.soc import BaseSoC, get_rfic_clk_freq
    script = load_script_module()
    assert script.BaseSoC           is BaseSoC
    assert script.get_rfic_clk_freq is get_rfic_clk_freq

def test_m2sdr_is_built_in(registry):
    board = get_board("m2sdr", variant="baseboard")
    assert isinstance(board, M2SDRBoard)
    assert board.build_name() == "litex_m2sdr_baseboard"
    with pytest.raises(ValueError, match="LiteX-M2SDR"):
        register_board("m2sdr", ExternalBoard)

def test_registered_board(registry):
    register_board("external", ExternalBoard)
    assert "external" in BOARD_NAMES
    board = get_board("external", revision="r01")
    assert isinstance(board, ExternalBoard)
    assert board.revision     == "r01"
    assert board.build_name() == "litex_external_r01"
    assert get_board("external").build_name() == "litex_external"
    with pytest.raises(ValueError, match="Unknown board"):
        get_board("unknown")

def test_main_with_a_board_module(registry, tmp_path, monkeypatch):
    module = tmp_path / "my_boards.py"
    module.write_text(
        "from litex_m2sdr.boards      import register_board\n"
        "from litex_m2sdr.boards.base import SDRBoard\n"
        "class MyBoard(SDRBoard):\n"
        "    name = 'my_board'\n"
        "register_board('my_board', MyBoard)\n"
    )
    script   = load_script_module()
    captured = {}

    class FakeSoC:
        def __init__(self, **kwargs):
            captured.update(kwargs)

    class FakeBuilder:
        def __init__(self, soc, **kwargs):
            self.gateware_dir = str(tmp_path / "gateware")

        def build(self, build_name, run):
            captured["build_name"] = build_name

    monkeypatch.setattr(script, "BaseSoC", FakeSoC)
    monkeypatch.setattr(script, "Builder", FakeBuilder)
    monkeypatch.setattr(script, "generate_litepcie_software", lambda *args, **kwargs: None)
    monkeypatch.setattr(sys, "argv", ["litex_m2sdr.py", f"--board-module={module}",
        "--board=my_board", "--revision=r02", "--with-pcie"])
    script.main()

    assert type(captured["board"]).__name__ == "MyBoard"
    assert captured["board"].revision       == "r02"
    assert captured["build_name"].startswith("litex_my_board_r02")

def test_toolchain_of_the_board(registry, tmp_path, monkeypatch):
    """Default toolchain from the board, the others refused."""
    script   = load_script_module()
    captured = {}

    class NextpnrBoard(ExternalBoard):
        toolchains = ["trellis"]

    class FakeSoC:
        def __init__(self, **kwargs):
            captured.update(kwargs)

    class FakeBuilder:
        def __init__(self, soc, **kwargs):
            self.gateware_dir = str(tmp_path / "gateware")

        def build(self, build_name, run, **kwargs):
            captured.update(build_name=build_name, build_kwargs=kwargs)

    monkeypatch.setattr(script, "BaseSoC", FakeSoC)
    monkeypatch.setattr(script, "Builder", FakeBuilder)
    monkeypatch.setattr(script, "generate_litepcie_software", lambda *args, **kwargs: None)
    register_board("external", NextpnrBoard)
    monkeypatch.setattr(sys, "argv", ["litex_m2sdr.py", "--board=external", "--with-pcie", "--nextpnr-seed=3"])
    script.main()
    assert captured["toolchain"]    == "trellis"
    assert captured["build_kwargs"] == {"seed": 3}
    assert "trellis" not in captured["build_name"]
    with pytest.raises(ValueError, match="supports the trellis toolchain"):
        NextpnrBoard().check(with_pcie=True, toolchain="vivado")

    monkeypatch.setattr(sys, "argv", ["litex_m2sdr.py", "--with-pcie"])
    script.main()
    assert captured["toolchain"] == "vivado"
    with pytest.raises(ValueError, match="supports the vivado/openxc7 toolchain"):
        get_board("m2sdr").check(with_pcie=True, toolchain="trellis")

def test_usb3_needs_the_baseboard(registry):
    with pytest.raises(ValueError, match="--variant=baseboard"):
        get_board("m2sdr", variant="m2").create_usb3(None, None, 125e6)

@pytest.mark.parametrize("options, output_dir, csr_csv, software_dir", [
    ([], "build", "scripts/csr.csv", None),
    (["--output-dir=out", "--csr-csv=out/csr.csv", "--software-dir=sw"], "out", "out/csr.csv", "sw"),
])
def test_main_output_directories(tmp_path, monkeypatch, options, output_dir, csr_csv, software_dir):
    """Build directory, CSR map and generated software headers: defaults and options. The default
    software directory is the one of the package, also from another working directory."""
    script   = load_script_module()
    captured = {}

    class FakeSoC:
        def __init__(self, **kwargs):
            pass

    class FakeBuilder:
        def __init__(self, soc, output_dir, csr_csv, **kwargs):
            captured.update(output_dir=output_dir, csr_csv=csr_csv)
            self.gateware_dir = os.path.join(output_dir, "gateware")

        def build(self, build_name, run):
            pass

    monkeypatch.chdir(tmp_path)
    monkeypatch.setattr(script, "BaseSoC", FakeSoC)
    monkeypatch.setattr(script, "Builder", FakeBuilder)
    monkeypatch.setattr(script, "generate_litepcie_software",
        lambda soc, dst, **kwargs: captured.update(software_dir=dst))
    monkeypatch.setattr(sys, "argv", ["litex_m2sdr.py", "--with-pcie"] + options)
    script.main()

    assert os.path.dirname(captured["output_dir"]) == output_dir
    assert captured["csr_csv"]      == csr_csv
    assert captured["software_dir"] == (software_dir or str(ROOT / "litex_m2sdr" / "software"))
