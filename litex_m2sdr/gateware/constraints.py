#
# This file is part of LiteX-M2SDR.
#
# Copyright (c) 2026 Enjoy-Digital <enjoy-digital.fr>
# SPDX-License-Identifier: BSD-2-Clause

"""Guarded Vivado timing exceptions, shared by the SoC and the boards.

The clocks are looked up by name patterns at pre-placement: a constraint whose clocks do not exist
in a given build (option disabled, other board) is skipped instead of failing the build. The other
toolchains have no such constraints: nothing is added.
"""

# Helpers ------------------------------------------------------------------------------------------

def add_guarded_async_clock_groups(platform, clk0, clk1):
    if not hasattr(platform.toolchain, "pre_placement_commands"):
        return
    clk0 = "{{" + clk0 + "}}"
    clk1 = "{{" + clk1 + "}}"
    platform.toolchain.pre_placement_commands += [
        f"set _clk0 [get_clocks -quiet {clk0}]",
        f"set _clk1 [get_clocks -quiet {clk1}]",
        "if {{[llength $_clk0] && [llength $_clk1]}} {{",
        "    set_clock_groups -asynchronous -group $_clk0 -group $_clk1",
        "}}",
    ]

def add_guarded_false_path(platform, clk0, clk1):
    if not hasattr(platform.toolchain, "pre_placement_commands"):
        return
    clk0 = "{{" + clk0 + "}}"
    clk1 = "{{" + clk1 + "}}"
    platform.toolchain.pre_placement_commands += [
        f"set _clk0 [get_clocks -quiet {clk0}]",
        f"set _clk1 [get_clocks -quiet {clk1}]",
        "if {{[llength $_clk0] && [llength $_clk1]}} {{",
        "    set_false_path -from $_clk0 -to $_clk1",
        "}}",
    ]
