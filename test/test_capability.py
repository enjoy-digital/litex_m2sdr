#!/usr/bin/env python3
#
# This file is part of LiteX-M2SDR.
#
# Copyright (c) 2026 Enjoy-Digital <enjoy-digital.fr>
# SPDX-License-Identifier: BSD-2-Clause

from litex_m2sdr.gateware.capability import Capability

# Capability Tests --------------------------------------------------------------------------------


def test_capability_builds_with_valid_configuration():
    """Check Capability CSR block instantiates with a representative valid config."""
    dut = Capability(
        api_version_str="1.2",
        pcie_enabled=True,
        pcie_speed="gen2",
        pcie_lanes=4,
        pcie_ptm=True,
        eth_enabled=True,
        eth_speed="1000basex",
        eth_ptp=True,
        eth_ptp_rfic_clock=True,
        sata_enabled=True,
        sata_gen="gen2",
        sata_mode="read+write",
        gpio_enabled=True,
        dfx_enabled=True,
        wr_enabled=False,
        timed_tx=True,
        variant="m2",
        jtagbone=True,
        eth_sfp=0,
        wr_sfp=1,
    )
    assert dut is not None


def test_capability_encodes_5000baser_speed():
    dut = Capability(
        api_version_str="1.2",
        pcie_enabled=False,
        pcie_speed="gen1",
        pcie_lanes=1,
        pcie_ptm=False,
        eth_enabled=True,
        eth_speed="5000baser",
        eth_ptp=False,
        eth_ptp_rfic_clock=False,
        sata_enabled=False,
        sata_gen="gen1",
        sata_mode="read-only",
        gpio_enabled=False,
        wr_enabled=False,
        timed_tx=True,
        variant="baseboard",
        jtagbone=True,
        eth_sfp=0,
        wr_sfp=1,
    )

    assert dut._eth_config.fields.speed.reset.value == 2


def test_capability_reports_the_flash_image_size():
    """The host reads the offset of the operational image from the gateware (0: unknown)."""
    kwargs = dict(
        api_version_str="1.2",
        pcie_enabled=True,
        pcie_speed="gen2",
        pcie_lanes=1,
        pcie_ptm=False,
        eth_enabled=False,
        eth_speed="1000basex",
        eth_ptp=False,
        eth_ptp_rfic_clock=False,
        sata_enabled=False,
        sata_gen="gen1",
        sata_mode="read-only",
        gpio_enabled=False,
        wr_enabled=False,
        timed_tx=True,
        variant="m2",
        jtagbone=True,
        eth_sfp=0,
        wr_sfp=1,
    )
    assert Capability(**kwargs)._flash_image_size.status.reset.value == 0
    dut = Capability(**kwargs, flash_image_size=0x00800000)
    assert dut._flash_image_size.status.reset.value == 0x00800000


def test_capability_encodes_pcie_gen3_gen4_and_x8():
    """PCIe speed Gen3/Gen4 and x8 lanes encodings (UltraScale+ boards)."""
    kwargs = dict(
        api_version_str="1.2",
        pcie_enabled=True,
        pcie_ptm=False,
        eth_enabled=False,
        eth_speed="1000basex",
        eth_ptp=False,
        eth_ptp_rfic_clock=False,
        sata_enabled=False,
        sata_gen="gen1",
        sata_mode="read-only",
        gpio_enabled=False,
        wr_enabled=False,
        timed_tx=True,
        variant="m2",
        jtagbone=True,
        eth_sfp=0,
        wr_sfp=1,
    )
    for speed, lanes, speed_value, lanes_value in [("gen2", 4, 1, 2), ("gen3", 8, 2, 3), ("gen4", 8, 3, 3)]:
        dut = Capability(**kwargs, pcie_speed=speed, pcie_lanes=lanes)
        assert dut._pcie_config.fields.speed.reset.value == speed_value
        assert dut._pcie_config.fields.lanes.reset.value == lanes_value


def test_capability_reports_the_board():
    """Board register: LiteX-M2SDR defaults, and a board outside this repository."""
    kwargs = dict(
        api_version_str="1.2",
        pcie_enabled=True,
        pcie_speed="gen2",
        pcie_lanes=1,
        pcie_ptm=False,
        eth_enabled=False,
        eth_speed="1000basex",
        eth_ptp=False,
        eth_ptp_rfic_clock=False,
        sata_enabled=False,
        sata_gen="gen1",
        sata_mode="read-only",
        gpio_enabled=False,
        wr_enabled=False,
        timed_tx=True,
        jtagbone=True,
        eth_sfp=0,
        wr_sfp=1,
    )
    dut = Capability(**kwargs, variant="m2")
    fields = dut._board.fields
    assert fields.board_id.reset.value    == 0x00
    assert fields.rfic_type.reset.value   == 0x0
    assert fields.rfic_count.reset.value  == 1
    assert fields.sample_bits.reset.value == 12

    dut = Capability(**kwargs, variant="other", board_id=0x80, board_revision=2, rfic_type=0x8,
        rfic_count=2, fpga_index=1, sample_bits=16)
    fields = dut._board.fields
    assert dut._board_info.fields.variant.reset.value == 3
    assert fields.board_id.reset.value    == 0x80
    assert fields.revision.reset.value    == 2
    assert fields.rfic_type.reset.value   == 0x8
    assert fields.rfic_count.reset.value  == 2
    assert fields.fpga_index.reset.value  == 1
    assert fields.sample_bits.reset.value == 16
