#!/usr/bin/env python3
#
# This file is part of LiteX-M2SDR.
#
# Copyright (c) 2026 Enjoy-Digital <enjoy-digital.fr>
# SPDX-License-Identifier: BSD-2-Clause

import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "scripts"))

from gen_csr_superset import CSRHeader, generate, read_committed_header

# Tests --------------------------------------------------------------------------------------------

def test_csr_header_round_trip():
    # Parsing and rendering the committed header keeps all its definitions and their order.
    text     = read_committed_header()
    rendered = CSRHeader.parse(text).render([])
    defines  = lambda t: [l for l in t.splitlines() if l.startswith("#define CSR_")]
    assert defines(rendered) == defines(text)

def test_csr_header_is_superset_of_reference_builds():
    # The committed header defines every register of the reference builds , at the
    # same address: regenerate it with ./scripts/gen_csr_superset.py --write.
    text, conflicts = generate()
    assert conflicts == []
    assert text == read_committed_header()

def test_csr_header_drops_renamed_registers():
    # A register of the previous header that a reference build has at the same address under
    # another name (renamed by the core) is dropped with its fields; the others are kept.
    previous = CSRHeader.parse("\n".join([
        "/* PHY Registers */",
        "#define CSR_PHY_PHY_STATUS_ADDR 0x5000L",
        "#define CSR_PHY_PHY_STATUS_SIZE 1",
        "#define CSR_PHY_OTHER_ADDR 0x5004L",
        "#define CSR_PHY_OTHER_SIZE 1",
        "/* PHY Fields */",
        "#define CSR_PHY_PHY_STATUS_LINK_OFFSET 0",
        "#define CSR_PHY_PHY_STATUS_LINK_SIZE 1",
    ]))
    built = CSRHeader.parse("\n".join([
        "/* PHY Registers */",
        "#define CSR_PHY_STATUS_ADDR 0x5000L",
        "#define CSR_PHY_STATUS_SIZE 1",
    ]))
    assert previous.drop_renamed(built) == ["CSR_PHY_PHY_STATUS"]
    assert list(previous.blocks["PHY"]["regs"])   == ["CSR_PHY_OTHER_ADDR", "CSR_PHY_OTHER_SIZE"]
    assert list(previous.blocks["PHY"]["fields"]) == []
