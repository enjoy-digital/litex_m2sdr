#
# This file is part of LiteX-M2SDR.
#
# Copyright (c) 2024-2026 Enjoy-Digital <enjoy-digital.fr>
# SPDX-License-Identifier: BSD-2-Clause

"""Synthesis and bitstream steps of the openXC7 build (Yosys + openXC7/nextpnr + Project
X-Ray, experimental), shared by the SoC and the bring-up designs."""

import os

def add_openxc7_flow(platform):
    """Adapt the LiteX openxc7 toolchain of the platform to the design (openXC7/nextpnr)."""
    toolchain = platform.toolchain

    # The 8b/10b checker ROMs of USB3-PIPE in block RAMs (250MHz RX clock, see USB3): Yosys only
    # does it for such small ROMs with the attribute.
    toolchain._yosys_cmds += [
        "hierarchy -top {build_name}",
        "setattr -set rom_style \"block\" m:*rx_8b10b_checker_rom*",
    ]

    # LVDS input termination added to the FASM before the bitstream is assembled, until
    # openXC7/nextpnr writes it: see openxc7_bitstream.py.
    fixup             = "python3 " + os.path.join(os.path.dirname(os.path.abspath(__file__)), "openxc7_bitstream.py")
    bitstream_options = toolchain._build_openxc7_bitstream_options
    def bitstream_options_with_fixup(prjxray_db_arg_dir):
        bitstream_options(prjxray_db_arg_dir)
        db_root = os.path.join(prjxray_db_arg_dir, toolchain._xc7family)
        top     = toolchain._build_name
        toolchain._pre_packer_cmd = [fixup] + toolchain._pre_packer_cmd
        toolchain._pre_packer_opts[fixup] = (
            f"--xdc {top}.xdc --package-pins {db_root}/{toolchain.openxc7_part}/package_pins.csv {top}.fasm")
    toolchain._build_openxc7_bitstream_options = bitstream_options_with_fixup
