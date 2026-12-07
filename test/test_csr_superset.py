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
