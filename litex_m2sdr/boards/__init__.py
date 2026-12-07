#
# This file is part of LiteX-M2SDR.
#
# Copyright (c) 2026 Enjoy-Digital <enjoy-digital.fr>
# SPDX-License-Identifier: BSD-2-Clause

"""Boards running the LiteX-M2SDR gateware (see base.py)."""

# Registry -----------------------------------------------------------------------------------------

BOARD_NAMES = ["m2sdr"]

def get_board(name, variant="m2"):
    """Board descriptor from its name (--board), with its variant (M2SDR)."""
    # Imported lazily: each board pulls in its platform and gateware.
    from litex_m2sdr.boards.m2sdr import M2SDRBoard
    boards = {
        "m2sdr" : M2SDRBoard,
    }
    if name not in boards:
        raise ValueError(f"Unknown board {name}, supported: {', '.join(boards)}.")
    return boards[name](variant=variant)
