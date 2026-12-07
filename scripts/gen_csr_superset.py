#!/usr/bin/env python3

#
# This file is part of LiteX-M2SDR.
#
# Copyright (c) 2026 Enjoy-Digital <enjoy-digital.fr>
# SPDX-License-Identifier: BSD-2-Clause

"""Generate the committed register header (litex_m2sdr/software/kernel/csr.h) as a superset.

The host software is built against one csr.h for all the builds and boards: the header has to
define every register of each of them, at the address it has in each of them. This script
elaborates a set of reference builds (no toolchain run), merges their registers with the ones of
the committed header (so that registers of builds that cannot be elaborated here, ex USB3 or White
Rabbit without their dependencies, are kept) and fails when a name has two different values.

Usage:
    ./scripts/gen_csr_superset.py           # Check: exit 1 if the committed header is not the superset.
    ./scripts/gen_csr_superset.py --write   # Rewrite the committed header.
"""

import os
import re
import sys
import argparse
import tempfile
import importlib.util
from collections import OrderedDict
from pathlib import Path

ROOT  = Path(__file__).resolve().parents[1]
CSR_H = ROOT / "litex_m2sdr" / "software" / "kernel" / "csr.h"

# Reference Builds ---------------------------------------------------------------------------------

# (Description, target script, BaseSoC keyword arguments). Builds whose registers move against the
# committed header (SATA, RFIC oversampling, see doc/manual/07_soc.md) are not part of the superset.
REFERENCE_BUILDS = [
    ("m2 PCIe x1",              "litex_m2sdr.py", dict(variant="m2",        with_pcie=True, pcie_lanes=1)),
    ("m2 PCIe x4",              "litex_m2sdr.py", dict(variant="m2",        with_pcie=True, pcie_lanes=4)),
    ("m2 PCIe x1 PTM",          "litex_m2sdr.py", dict(variant="m2",        with_pcie=True, with_pcie_ptm=True)),
    ("baseboard Ethernet",      "litex_m2sdr.py", dict(variant="baseboard", with_pcie=False, with_eth=True)),
    ("baseboard Ethernet PTP",  "litex_m2sdr.py", dict(variant="baseboard", with_pcie=False, with_eth=True, with_eth_ptp=True)),
]

# Blocks whose layout depends on the FPGA family (board fpga_family): the superset keeps the
# 7-Series layout. The host does not use the pcie_phy registers (link speed/width from the
# capability) and reads 64 bits of the DNA (the 64 MSBs of the 96-bit UltraScale+ DNA).
FAMILY_SPECIFIC_BLOCKS = {"pcie_phy", "dna"}

# Blocks whose location depends on the build (first free locations after the CSR map, see
# doc/manual/07_soc.md "Locations that move"): not part of the header.
EXCLUDED_BLOCKS = {"MAIN", "PPS_IN"}

# Header Parsing/Generation ------------------------------------------------------------------------

_define_re = re.compile(r"#define (CSR_\w+) (\S+)")

class CSRHeader:
    """Registers/fields of a csr.h, by block: {block: {"base": str, "regs": OD, "fields": OD}}."""
    def __init__(self):
        self.blocks = OrderedDict()

    @classmethod
    def parse(cls, text):
        h       = cls()
        block   = None
        section = None
        for line in text.splitlines():
            m = re.match(r"/\* (\w+) (Registers|Fields) \*/", line)
            if m:
                block   = m.group(1)
                section = m.group(2)
                h.blocks.setdefault(block, {"base": None, "regs": OrderedDict(), "fields": OrderedDict()})
                continue
            m = _define_re.match(line)
            if not m or block is None:
                continue
            name, value = m.groups()
            b = h.blocks[block]
            if section == "Registers":
                if name == f"CSR_{block}_BASE":
                    b["base"] = value
                else:
                    b["regs"][name] = value
            else:
                b["fields"][name] = value
        return h

    def merge(self, other, origin, conflicts):
        for block, ob in other.blocks.items():
            if block in EXCLUDED_BLOCKS and block not in self.blocks:
                continue
            b = self.blocks.setdefault(block, {"base": None, "regs": OrderedDict(), "fields": OrderedDict()})
            if ob["base"] is not None:
                if b["base"] is not None and b["base"] != ob["base"]:
                    conflicts.append(f"{origin}: CSR_{block}_BASE {ob['base']} != {b['base']}")
                b["base"] = b["base"] or ob["base"]
            for kind in ["regs", "fields"]:
                for name, value in ob[kind].items():
                    if name in b[kind] and b[kind][name] != value:
                        conflicts.append(f"{origin}: {name} {value} != {b[kind][name]}")
                    else:
                        b[kind].setdefault(name, value)

    def _sorted_regs(self, regs):
        # Keep _ADDR/_SIZE pairs together, ordered by address.
        addrs = [(int(v.rstrip("L"), 0), n[:-len("_ADDR")]) for n, v in regs.items() if n.endswith("_ADDR")]
        out   = []
        for _, reg in sorted(addrs):
            out.append((f"{reg}_ADDR", regs[f"{reg}_ADDR"]))
            if f"{reg}_SIZE" in regs:
                out.append((f"{reg}_SIZE", regs[f"{reg}_SIZE"]))
        return out

    def render(self, origins):
        lines = [
            "//--------------------------------------------------------------------------------",
            "// Generated by scripts/gen_csr_superset.py: superset of the registers of the builds:",
        ]
        lines += [f"// - {origin}" for origin in origins]
        lines += [
            "//--------------------------------------------------------------------------------",
            "",
            "//--------------------------------------------------------------------------------",
            "// CSR Includes.",
            "//--------------------------------------------------------------------------------",
            "",
            "#ifndef __GENERATED_CSR_H",
            "#define __GENERATED_CSR_H",
            "",
            "//--------------------------------------------------------------------------------",
            "// CSR Registers/Fields Definition.",
            "//--------------------------------------------------------------------------------",
            "",
        ]
        def base_key(item):
            block, b = item
            return (int(b["base"].rstrip("L"), 0) if b["base"] else 0, block)
        for block, b in sorted(self.blocks.items(), key=base_key):
            lines.append(f"/* {block} Registers */")
            if b["base"] is not None:
                lines.append(f"#define CSR_{block}_BASE {b['base']}")
            for name, value in self._sorted_regs(b["regs"]):
                lines.append(f"#define {name} {value}")
            lines.append("")
            lines.append(f"/* {block} Fields */")
            for name, value in b["fields"].items():
                lines.append(f"#define {name} {value}")
            lines.append("")
        lines.append("#endif /* ! __GENERATED_CSR_H */")
        return "\n".join(lines) + "\n"

# Build Elaboration --------------------------------------------------------------------------------

def _load_target(script):
    sys.path.insert(0, str(ROOT))
    spec   = importlib.util.spec_from_file_location(f"_target_{Path(script).stem}", ROOT / script)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module

def elaborate_csr_header(script, kwargs):
    """Return (csr.h text, FPGA family of the build)."""
    from litex.soc.integration.builder import Builder
    from litex.soc.integration.export  import get_csr_header
    module = _load_target(script)
    kwargs = dict(kwargs)
    if "board" in kwargs:
        # (name, revision): board descriptor (litex_m2sdr/boards).
        from litex_m2sdr.boards import get_board
        name, revision = kwargs["board"]
        kwargs["board"] = get_board(name, revision=revision)
    soc    = module.BaseSoC(**kwargs)
    with tempfile.TemporaryDirectory() as tmp:
        builder = Builder(soc,
            output_dir       = os.path.join(tmp, "build"),
            compile_software = False,
            csr_csv          = os.path.join(tmp, "csr.csv"),
        )
        builder.build(run=False)
    text = get_csr_header(soc.csr_regions, soc.constants,
        with_csr_base_define  = False,
        with_access_functions = False,
    )
    return text, getattr(kwargs.get("board"), "fpga_family", "s7")

def generate(builds=REFERENCE_BUILDS, base_text=None):
    """Return (header text, conflicts)."""
    base_text = CSR_H.read_text() if base_text is None else base_text
    superset  = CSRHeader.parse(base_text)
    conflicts = []
    origins   = ["previously committed header (builds not elaborated here, ex USB3/White Rabbit)"]
    for description, script, kwargs in builds:
        text, family = elaborate_csr_header(script, kwargs)
        header = CSRHeader.parse(text)
        if family != "s7":
            for block in FAMILY_SPECIFIC_BLOCKS:
                header.blocks.pop(block.upper(), None) # Blocks named in upper case in csr.h.
        superset.merge(header, description, conflicts)
        origins.append(description)
    return superset.render(origins), conflicts

# Main ---------------------------------------------------------------------------------------------

def main():
    parser = argparse.ArgumentParser(description="Generate the superset csr.h of the host software.")
    parser.add_argument("--write", action="store_true", help="Rewrite litex_m2sdr/software/kernel/csr.h.")
    args = parser.parse_args()

    text, conflicts = generate()
    if conflicts:
        print("Register conflicts between the builds:", file=sys.stderr)
        for conflict in conflicts:
            print(f"  {conflict}", file=sys.stderr)
        sys.exit(1)
    if args.write:
        CSR_H.write_text(text)
        print(f"{CSR_H} written.")
    else:
        current = CSRHeader.parse(CSR_H.read_text())
        merged  = CSRHeader.parse(text)
        missing = [n for blk, b in merged.blocks.items() for k in ["regs", "fields"] for n in b[k]
            if n not in current.blocks.get(blk, {}).get(k, {})]
        if missing:
            print(f"{CSR_H} is missing {len(missing)} definitions (run with --write):", file=sys.stderr)
            for name in missing[:20]:
                print(f"  {name}", file=sys.stderr)
            sys.exit(1)
        print(f"{CSR_H} is a superset of the reference builds.")

if __name__ == "__main__":
    main()
