#
# This file is part of LiteX-M2SDR.
#
# Copyright (c) 2026 Enjoy-Digital <enjoy-digital.fr>
# SPDX-License-Identifier: BSD-2-Clause

"""Boards running the LiteX-M2SDR gateware (see base.py).

The LiteX-M2SDR is built in; other boards (SDRBoard subclasses) are registered with
register_board(), from Python or from a module given to litex_m2sdr.py with --board-module.
"""

import importlib
import importlib.util
import os

# Registry -----------------------------------------------------------------------------------------

BOARD_NAMES = ["m2sdr"] # Choices of --board (registered boards appended).

_boards = {}

def register_board(name, board_cls):
    """Register a board: name of --board, SDRBoard subclass built with board_cls(revision=...)."""
    if name == "m2sdr":
        raise ValueError("Board name m2sdr is the LiteX-M2SDR.")
    _boards[name] = board_cls
    if name not in BOARD_NAMES:
        BOARD_NAMES.append(name)

def load_board_module(module):
    """Import a module that registers boards: Python module name or path of a .py file."""
    if module.endswith(".py") or os.path.sep in module:
        name = os.path.splitext(os.path.basename(module))[0]
        spec = importlib.util.spec_from_file_location(name, module)
        if spec is None:
            raise ValueError(f"Board module {module} not found.")
        mod  = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(mod)
        return mod
    return importlib.import_module(module)

def get_board(name, variant="m2", revision=None):
    """Board descriptor from its name (--board), with its variant (M2SDR) or revision (others)."""
    if name == "m2sdr":
        # Imported lazily: each board pulls in its platform and gateware.
        from litex_m2sdr.boards.m2sdr import M2SDRBoard
        return M2SDRBoard(variant=variant)
    if name not in _boards:
        raise ValueError(f"Unknown board {name}, supported: {', '.join(BOARD_NAMES)}.")
    return _boards[name](revision=revision)
