#
# This file is part of LiteX-M2SDR.
#
# Copyright (c) 2024-2026 Enjoy-Digital <enjoy-digital.fr>
# SPDX-License-Identifier: BSD-2-Clause

from litex.gen import *

from litex.soc.interconnect.csr import *

# Capability ---------------------------------------------------------------------------------------

class Capability(LiteXModule):
    """Expose build-time feature and configuration CSRs to software."""
    def __init__(self, api_version_str,
        # PCIe.
        pcie_enabled, pcie_speed, pcie_lanes, pcie_ptm,
        # Ethernet.
        eth_enabled, eth_speed, eth_ptp, eth_ptp_rfic_clock,
        # SATA.
        sata_enabled, sata_gen, sata_mode,
        # GPIO.
        gpio_enabled,
        # White Rabbit.
        wr_enabled,
        # Timed TX.
        timed_tx,
        # Board.
        variant, jtagbone, eth_sfp, wr_sfp,
        # RFIC.
        rfic_oversampling=0,
        # USB3.
        usb3_enabled=False, usb3_sfp=0, usb3_tx_header=False,
        # Stream.
        stream_counters=False, eth_tx_header=False, eth_tx_status=False,
        eth_rdma=False, eth_rdma_tx_rc=False,
        # RFIC TX gating.
        txnrx_auto=False,
        # TX losses.
        tx_loss_counters=False,
        # Flash.
        flash_image_size=0,
        # Board identification (see litex_m2sdr/boards/base.py).
        board_id=0, board_revision=0, rfic_type=0, rfic_count=1, fpga_index=0, sample_bits=12,
        rfic_streams=1,
        # PCIe DMAs.
        pcie_dmas=1,
        # Dynamic Function eXchange.
        dfx_enabled=False):

        # API Version.
        # ------------
        major, minor   = map(int, api_version_str.split('.'))
        api_version    = (major << 16) | minor
        self._api_version = CSRStatus(32,
            description = "API Version of the gateware (e.g., 0x0100 for v1.0).",
            reset       = api_version
        )
        # Features.
        # ---------
        self._features = CSRStatus(32, fields=[
            CSRField("pcie",     size=1, offset=0, reset=int(pcie_enabled), description="PCIe     is present."),
            CSRField("eth",      size=1, offset=1, reset=int(eth_enabled),  description="Ethernet is present."),
            CSRField("sata",     size=1, offset=2, reset=int(sata_enabled), description="SATA     is present."),
            CSRField("gpio",     size=1, offset=3, reset=int(gpio_enabled), description="GPIO     is present."),
            CSRField("wr",       size=1, offset=4, reset=int(wr_enabled),   description="White Rabbit is present."),
            CSRField("jtagbone", size=1, offset=5, reset=int(jtagbone),     description="JTAGBone is present."),
            CSRField("eth_ptp",  size=1, offset=6, reset=int(eth_ptp),      description="Ethernet PTP time discipline is present."),
            CSRField("eth_ptp_rfic_clock", size=1, offset=7, reset=int(eth_ptp_rfic_clock),
                description="Ethernet PTP can discipline the RFIC reference clock path."),
            CSRField("timed_tx", size=1, offset=8, reset=int(timed_tx),
                description="Hardware timed-TX gate (and its timestamp-offset CSRs) is present."),
            CSRField("rfic_oversampling", size=1, offset=9, reset=int(rfic_oversampling),
                description="RFIC oversampling datapath (128-bit, 491.52 MHz, 2T2R@122.88) is present."),
            CSRField("usb3", size=1, offset=10, reset=int(usb3_enabled),
                description="USB3 (SFP-to-USB3 adapter) is present."),
            CSRField("usb3_tx_header", size=1, offset=11, reset=int(usb3_tx_header),
                description="USB3 TX stream marks its frames: TX header and hardware timed TX over USB3."),
            CSRField("stream_counters", size=1, offset=12, reset=int(stream_counters),
                description="RFIC stream loss counters (RX overflow, TX underflow) are present."),
            CSRField("eth_tx_header", size=1, offset=13, reset=int(eth_tx_header),
                description="Ethernet TX stream marks its buffers: TX header and hardware timed TX over Ethernet."),
            CSRField("eth_tx_status", size=1, offset=14, reset=int(eth_tx_status),
                description="Ethernet TX FIFO level and dropped datagrams are readable: flow control of the host."),
            CSRField("txnrx_auto", size=1, offset=15, reset=int(txnrx_auto),
                description="TX gating of the RFIC on the TXNRX pin (ad9361 txnrx_control, header tx_lead)."),
            CSRField("tx_loss_counters", size=1, offset=16, reset=int(tx_loss_counters),
                description="TX losses before the gate are counted: header tx_resyncs, Ethernet MAC receive errors (eth_tx_status)."),
            CSRField("eth_rdma", size=1, offset=17, reset=int(eth_rdma),
                description="Ethernet sample streams over RDMA (RoCEv2 SEND messages, eth_rdma) are present."),
            CSRField("eth_rdma_tx_rc", size=1, offset=18, reset=int(eth_rdma_tx_rc),
                description="RDMA TX stream of the host on a Reliable Connection queue pair (else Unreliable Connection)."),
            CSRField("dfx", size=1, offset=19, reset=int(dfx_enabled),
                description="TX/RX datapath Dynamic Function eXchange is present."),
            # Reserved bits for future features.
        ], description="Hardware feature presence bitfield.")

        # PCIe Config.
        # ------------
        pcie_speed_map  = {"gen1": 0, "gen2": 1, "gen3": 2, "gen4": 3}
        pcie_lanes_map  = {1: 0, 2: 1, 4: 2, 8: 3}
        pcie_speed_value = pcie_speed_map[pcie_speed] if pcie_enabled else 0
        pcie_lanes_value = pcie_lanes_map[pcie_lanes] if pcie_enabled else 0
        self._pcie_config = CSRStatus(32, fields=[
            CSRField("speed", size=2, offset=0, reset=pcie_speed_value, values=[
                ("``0b00``", "Gen1"),
                ("``0b01``", "Gen2"),
                ("``0b10``", "Gen3"),
                ("``0b11``", "Gen4"),
            ], description="PCIe speed configuration."),
            CSRField("lanes", size=2, offset=2, reset=pcie_lanes_value, values=[
                ("``0b00``", "X1"),
                ("``0b01``", "X2"),
                ("``0b10``", "X4"),
                ("``0b11``", "X8"),
            ], description="PCIe lanes configuration."),
            CSRField("ptm", size=1, offset=4, reset=pcie_ptm, values=[
                ("``0``", "PTM disabled or not present."),
                ("``1``", "PTM enabled."),
            ], description="PCIe Precision Time Measurement (PTM) enable status."),
            CSRField("dmas", size=2, offset=5, reset=(pcie_dmas - 1) if pcie_enabled else 0,
                description="Number of PCIe DMA channels minus one (DMA n: MSIs 2n/2n+1, SATA MSIs after the DMAs)."),
            # Reserved bits.
        ], description="PCIe configuration. Valid only if features.pcie is set.")

        # Ethernet Config.
        # ----------------
        eth_speed_map  = {"1000basex": 0, "2500basex": 1, "5000baser": 2}
        eth_speed_value = eth_speed_map[eth_speed] if eth_enabled else 0
        self._eth_config = CSRStatus(32, fields=[
            CSRField("speed", size=2, offset=0, reset=eth_speed_value, values=[
                ("``0b00``", "1Gbps"),
                ("``0b01``", "2.5Gbps"),
                ("``0b10``", "5Gbps"),
                ("``0b11``", "Reserved"),
            ], description="Ethernet speed configuration."),
            CSRField("ptp", size=1, offset=2, reset=int(eth_ptp), description="Ethernet PTP time discipline build support."),
            CSRField("ptp_rfic_clock", size=1, offset=3, reset=int(eth_ptp_rfic_clock),
                description="PTP-to-RFIC-reference clock discipline build support."),
            # Reserved bits.
        ], description="Ethernet configuration. Valid only if features.eth is set.")

        # SATA Config.
        # ------------
        sata_gen_map  = {
            "gen1": 0,
            "gen2": 1,
            "gen3": 2,
        }
        sata_mode_map = {
            "read-only":  0,
            "write-only": 1,
            "read+write": 2,
        }
        sata_gen_value  = sata_gen_map[sata_gen] if sata_enabled else 0
        sata_mode_value = sata_mode_map[sata_mode] if sata_enabled else 0
        self._sata_config = CSRStatus(32, fields=[
            CSRField("gen", size=2, offset=0, reset=sata_gen_value, values=[
                ("``0b00``", "Gen1"),
                ("``0b01``", "Gen2"),
                ("``0b10``", "Gen3"),
                ("``0b11``", "Reserved"),
            ], description="SATA generation configuration."),
            CSRField("mode", size=2, offset=2, reset=sata_mode_value, values=[
                ("``0b00``", "Read-only"),
                ("``0b01``", "Write-only"),
                ("``0b10``", "Read+Write"),
                ("``0b11``", "Reserved"),
            ], description="SATA mode configuration."),
            # Reserved bits.
        ], description="SATA configuration. Valid only if features.sata is set.")

        # Board Info.
        # -----------
        variant_map   = {"m2": 0, "baseboard": 1, "rpi5hat": 2, "other": 3}
        variant_value = variant_map.get(variant, 0)
        self._board_info = CSRStatus(32, fields=[
            CSRField("variant",  size=2, offset=0, reset=variant_value, values=[
                ("``0b00``", "M.2"),
                ("``0b01``", "Baseboard"),
                ("``0b10``", "RPI5Hat"),
                ("``0b11``", "Other board (see board register)."),
            ], description="Board variant."),
            CSRField("jtagbone", size=1, offset=2, reset=int(jtagbone), description="JTAGBone enabled."),
            CSRField("eth_sfp",  size=1, offset=3, reset=int(eth_sfp),  description="Ethernet SFP index."),
            CSRField("wr_sfp",   size=1, offset=4, reset=int(wr_sfp),   description="White Rabbit SFP index."),
            CSRField("usb3_sfp", size=1, offset=5, reset=int(usb3_sfp), description="USB3 SFP index."),
            # Reserved bits.
        ], description="Board-level configuration.")

        # Flash.
        # ------
        self._flash_image_size = CSRStatus(32, reset=flash_image_size, description="Size of a bitstream image in the SPI Flash, offset of the operational image (0: unknown).")

        # Board.
        # ------
        self._board = CSRStatus(32, fields=[
            CSRField("board_id",    size=8, offset=0,  reset=board_id, values=[
                ("``0x00``",          "LiteX-M2SDR."),
                ("``0x80``-``0xff``", "Board outside this repository."),
            ], description="Board ID."),
            CSRField("revision",    size=8, offset=8,  reset=board_revision, description="Board revision (board specific)."),
            CSRField("rfic_type",   size=4, offset=16, reset=rfic_type, values=[
                ("``0x0``",         "AD9361."),
                ("``0x8``-``0xf``", "RFIC supported outside this repository."),
            ], description="RFIC type."),
            CSRField("rfic_count",  size=4, offset=20, reset=rfic_count,  description="Number of RFICs."),
            CSRField("fpga_index",  size=2, offset=24, reset=fpga_index,  description="FPGA index on multi-FPGA boards (0: main FPGA)."),
            CSRField("sample_bits", size=5, offset=26, reset=sample_bits, description="RFIC sample resolution in bits (12: AD9361)."),
        ], description="Board identification.")

        # Chains.
        # -------
        self._chains = CSRStatus(32, fields=[
            CSRField("count",        size=4, offset=0, reset=rfic_count*rfic_streams,
                description="Number of TX/RX datapath chains (chain k: header{k}, txrx_loopback{k}, PCIe DMA k)."),
            CSRField("rfic_streams", size=4, offset=4, reset=rfic_streams,
                description="Chains per RFIC (chain k: RFIC k / rfic_streams, stream k % rfic_streams)."),
        ], description="TX/RX datapath chains.")
