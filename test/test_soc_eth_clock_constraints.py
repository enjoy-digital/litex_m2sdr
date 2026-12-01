#!/usr/bin/env python3
#
# This file is part of LiteX-M2SDR.
#
# SPDX-License-Identifier: BSD-2-Clause

import importlib.util
from pathlib import Path

import pytest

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

@pytest.mark.parametrize("eth_phy", ["1000basex", "2500basex"])
def test_basex_mac_clocks_stay_generated_clocks_of_the_transceiver(tmp_path, eth_phy):
    """Validate that a 1000BASE-X/2500BASE-X build declares only the transceiver clocks: eth_tx/eth_rx
    and the half-rate clocks of the gearbox must all be derived from them by the PHY's PLLs/MMCMs, and
    sys, the TX clocks and the RX clocks must be asynchronous to each other."""
    soc_mod = _load_soc_module()
    soc     = soc_mod.BaseSoC(
        variant       = "baseboard",
        sys_clk_freq  = int(125e6) if eth_phy == "2500basex" else int(100e6),
        with_pcie     = False,
        with_eth      = True,
        eth_phy       = eth_phy,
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

    def net(sig):
        return vns.get_name(sig)

    phy      = soc.eth_phy
    sys_clk  = net(soc.crg.cd_sys.clk)
    tx_clks  = [net(phy.cd_eth_tx.clk), net(phy.cd_eth_tx_half.clk)]
    rx_clks  = [net(phy.cd_eth_rx.clk), net(phy.cd_eth_rx_half.clk)]

    # Only the transceiver's output clocks are declared, at half the eth_tx/eth_rx rate.
    for outclk, freq in [(phy.txoutclk, phy.tx_clk_freq/2), (phy.rxoutclk, phy.rx_clk_freq/2)]:
        assert f"create_clock -name {net(outclk)} -period {1e9/freq}" in xdc
    for clk in tx_clks + rx_clks:
        assert f"create_clock -name {clk} " not in xdc

    # sys, TX and RX are asynchronous to each other; the clocks of one direction stay related.
    def groups(a, b):
        return (f"-group [get_clocks -of [get_nets {a}]] -group [get_clocks -of [get_nets {b}]]" in xdc or
                f"-group [get_clocks -of [get_nets {b}]] -group [get_clocks -of [get_nets {a}]]" in xdc)
    for clk in tx_clks + rx_clks:
        assert groups(sys_clk, clk)
    for tx_clk in tx_clks:
        for rx_clk in rx_clks:
            assert groups(tx_clk, rx_clk)
    for a, b in [tx_clks, rx_clks]:
        assert not groups(a, b)
