#!/usr/bin/env python3
#
# This file is part of LiteX-M2SDR.
#
# SPDX-License-Identifier: BSD-2-Clause

import importlib.util
from pathlib import Path

from litex.soc.integration.builder import Builder

ROOT = Path(__file__).resolve().parents[1]

# Helpers ------------------------------------------------------------------------------------------

def _load_soc_module():
    spec   = importlib.util.spec_from_file_location("litex_m2sdr_soc", ROOT / "litex_m2sdr.py")
    module = importlib.util.module_from_spec(spec)
    assert spec.loader is not None
    spec.loader.exec_module(module)
    return module

# Ethernet Clock Constraint Tests ------------------------------------------------------------------

def test_1000basex_mac_clocks_stay_generated_clocks_of_the_transceiver(tmp_path):
    """Validate that a 1000BASE-X build declares only the transceiver clocks: eth_tx/eth_rx and the
    half-rate clocks of the gearbox must all be derived from them by the PHY's PLLs, and the three
    clock families must be asynchronous with their generated clocks."""
    soc_mod = _load_soc_module()
    soc     = soc_mod.BaseSoC(
        variant       = "baseboard",
        with_pcie     = False,
        with_eth      = True,
        eth_sfp       = 0,
        with_jtagbone = False,
    )
    builder = Builder(soc,
        output_dir       = tmp_path / "build",
        compile_software = False,
        csr_csv          = str(tmp_path / "csr.csv"),
    )
    vns = builder.build(run=False)

    gateware = tmp_path / "build" / "gateware"
    xdc      = next(gateware.glob("*.xdc")).read_text()
    tcl      = next(gateware.glob("*.tcl")).read_text()

    sys_clk  = vns.get_name(soc.crg.cd_sys.clk)
    txoutclk = vns.get_name(soc.eth_phy.txoutclk)
    rxoutclk = vns.get_name(soc.eth_phy.rxoutclk)

    assert f"create_clock -name {txoutclk}" in xdc
    assert f"create_clock -name {rxoutclk}" in xdc
    assert "create_clock -name eth_tx_clk" not in xdc
    assert "create_clock -name eth_rx_clk" not in xdc

    groups = [line for line in tcl.splitlines()
        if line.startswith("set_clock_groups -asynchronous") and "-include_generated_clocks" in line]
    assert len(groups) == 1
    for net in (sys_clk, txoutclk, rxoutclk):
        assert f"-group [get_clocks -include_generated_clocks -of_objects [get_nets {net}]]" in groups[0]
