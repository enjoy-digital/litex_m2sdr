#!/usr/bin/env python3
#
# This file is part of LiteX-M2SDR.
#
# Copyright (c) 2026 Enjoy-Digital <enjoy-digital.fr>
# SPDX-License-Identifier: BSD-2-Clause

import csv
import importlib.util
from pathlib import Path

import pytest

from litex.soc.integration.builder import Builder

pytest.importorskip("liteeth.frontend.rocev2", reason="LiteEth without the RoCEv2 streamer.")

ROOT = Path(__file__).resolve().parents[1]

# Helpers ------------------------------------------------------------------------------------------

def _load_soc_module():
    spec   = importlib.util.spec_from_file_location("litex_m2sdr_soc", ROOT / "litex_m2sdr.py")
    module = importlib.util.module_from_spec(spec)
    assert spec.loader is not None
    spec.loader.exec_module(module)
    return module

def _build(tmp_path, name, **kwargs):
    soc_mod = _load_soc_module()
    soc     = soc_mod.BaseSoC(
        variant       = "baseboard",
        with_pcie     = False,
        with_eth      = True,
        eth_sfp       = 0,
        with_jtagbone = False,
        **kwargs,
    )
    builder = Builder(
        soc,
        output_dir       = tmp_path / name,
        compile_software = False,
        csr_csv          = str(tmp_path / f"{name}.csv"),
    )
    builder.build(run=False)
    with open(tmp_path / f"{name}.csv") as f:
        rows = [row for row in csv.reader(f) if row and not row[0].startswith("#")]
    registers = {row[1]: row[2] for row in rows if row[0] == "csr_register"}
    return soc, registers

# Ethernet RDMA SoC Tests --------------------------------------------------------------------------

RDMA_REGISTERS = [
    "eth_rdma_control",
    "eth_rdma_ip_address",
    "eth_rdma_tx_dest_qp",
    "eth_rdma_tx_psn",
    "eth_rdma_rx_qp",
    "eth_rdma_rx_dest_qp",
    "eth_rdma_rx_psn",
    "eth_rdma_rx_rnr_timer",
    "eth_rdma_tx_packets",
    "eth_rdma_rx_packets",
    "eth_rdma_rx_psn_errors",
    "eth_rdma_rx_no_room",
    "eth_rdma_pmtu",
]

@pytest.mark.parametrize("tx_mode", ["rc", "uc"])
def test_eth_rdma_soc_registers_and_capability(tmp_path, tx_mode):
    """An RDMA build has the registers of the RDMA streamer and says so in its capabilities."""
    soc, registers = _build(tmp_path, "rdma", with_eth_rdma=True, eth_rdma_tx_mode=tx_mode)
    for name in RDMA_REGISTERS:
        assert name in registers, f"{name} is missing."

    features = soc.capability._features.fields
    assert features.eth_rdma.reset.value == 1
    assert features.eth_rdma_tx_rc.reset.value == int(tx_mode == "rc")
    assert soc.eth_rdma.rx.source is soc.eth_rdma.source


def test_eth_rdma_soc_keeps_the_csr_map_of_an_ethernet_build(tmp_path):
    """RDMA only adds registers: the ones of an Ethernet build keep their addresses."""
    soc, registers      = _build(tmp_path, "eth")
    _,   rdma_registers = _build(tmp_path, "rdma", with_eth_rdma=True)

    assert soc.capability._features.fields.eth_rdma.reset.value == 0
    assert not [name for name in registers if name.startswith("eth_rdma")]
    for name, address in registers.items():
        assert rdma_registers.get(name) == address, f"{name} moved or disappeared."


def test_eth_rdma_requires_ethernet():
    soc_mod = _load_soc_module()
    with pytest.raises(ValueError, match="RDMA requires --with-eth"):
        soc_mod.BaseSoC(variant="baseboard", with_pcie=True, with_eth=False, with_eth_rdma=True)
