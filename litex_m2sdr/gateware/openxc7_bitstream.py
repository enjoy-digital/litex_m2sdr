#!/usr/bin/env python3
#
# This file is part of LiteX-M2SDR.
#
# Copyright (c) 2024-2026 Enjoy-Digital <enjoy-digital.fr>
# SPDX-License-Identifier: BSD-2-Clause

"""LVDS input termination of the openXC7 build, until openXC7/nextpnr writes it (openXC7/nextpnr#247).

The Project X-Ray database of openXC7 has the feature (IOB_Y0.LVDS_25.DIFF_TERM, openXC7/prjxray-db#49)
but nextpnr does not write it yet: it is added to the FASM, before the bitstream is assembled, for
the pairs with DIFF_TERM TRUE in the XDC (AD9361 data interface, which does not come in without it).

    openxc7_bitstream.py --xdc top.xdc --package-pins package_pins.csv top.fasm
"""

import argparse
import csv
import re

FEATURE = "IOB_Y0.LVDS_25.DIFF_TERM"

def diff_term_tiles(xdc, package_pins):
    """IOB tiles of the ports with DIFF_TERM TRUE."""
    loc, term = {}, set()
    for line in open(xdc):
        m = re.match(r"set_property\s+(\S+)\s+(\S+)\s+\[get_ports\s+\{?(.+?)\}?\s*\]$", line.strip())
        if m is None:
            continue
        prop, value, port = m.groups()
        if prop == "LOC":
            loc[port] = value
        elif prop == "DIFF_TERM" and value.upper() == "TRUE":
            term.add(port)
    pin_tile = {row[0]: row[3] for row in csv.reader(open(package_pins)) if len(row) > 3}
    return sorted({pin_tile[loc[port]] for port in term if port in loc})

def add_diff_term(fasm, xdc, package_pins):
    lines = open(fasm).read().rstrip("\n").split("\n")
    tiles = diff_term_tiles(xdc, package_pins)
    lines += [f"{tile}.{FEATURE}" for tile in tiles if f"{tile}.{FEATURE}" not in lines]
    open(fasm, "w").write("\n".join(lines) + "\n")
    print(f"openxc7_bitstream: {len(tiles)} terminated LVDS pairs.")

def main():
    parser = argparse.ArgumentParser(description="openXC7 build: LVDS input termination in the FASM.")
    parser.add_argument("--xdc",          required=True, help="Constraints of the build.")
    parser.add_argument("--package-pins", required=True, help="package_pins.csv of the part (Project X-Ray).")
    parser.add_argument("fasm",                          help="FASM of the build (changed in place).")
    args = parser.parse_args()
    add_diff_term(args.fasm, args.xdc, args.package_pins)

if __name__ == "__main__":
    main()
