#!/usr/bin/env python3

#
# This file is part of LiteX-M2SDR.
#
# Copyright (c) 2024-2026 Enjoy-Digital <enjoy-digital.fr>
# SPDX-License-Identifier: BSD-2-Clause

import glob
import inspect
import os
import sys
import argparse
import subprocess

from migen import *
from migen.genlib.cdc import MultiReg

from litex.gen import *
from litex.build.generic_platform import Subsignal, Pins

from litex.soc.interconnect.csr import *
from litex.soc.interconnect     import stream, wishbone

from litex.soc.integration.soc_core import *
from litex.soc.integration.builder  import *
from litex.soc.integration.soc      import SoCBusHandler
from litex.soc.integration.soc      import SoCRegion

from litex.soc.cores.clock     import *
from litex.soc.cores.icap      import ICAP
from litex.soc.cores.xadc      import S7SystemMonitor
from litex.soc.cores.dna       import S7DNA
from litex.soc.cores.gpio      import GPIOOut
from litex.soc.cores.spi_flash import S7SPIFlash

from litex.build.generic_platform import IOStandard

from litepcie.common            import *
from litepcie.phy.s7pciephy     import S7PCIEPHY
from liteeth.phy.a7_1000basex import A7_1000BASEX, A7_2500BASEX
from liteeth.core             import LiteEthUDPIPCore
from liteeth.frontend.stream  import LiteEthStream2UDPTX, LiteEthUDP2StreamRX
from liteeth.core.ptp         import LiteEthPTP

from litesata.phy                  import LiteSATAPHY
from litesata.core                 import LiteSATACore
from litesata.frontend.arbitration import LiteSATACrossbar
from litesata.frontend.identify    import LiteSATAIdentify, LiteSATAIdentifyCSR
from litescope import LiteScopeAnalyzer

from litex_m2sdr import Platform, _io_baseboard, M2_PCIE_GT_LOCS

from litex_m2sdr.gateware.capability       import Capability
from litex_m2sdr.gateware.clock_discipline import MMCMPhaseDiscipline, PTPClock10Discipline
from litex_m2sdr.gateware.si5351           import SI5351
from litex_m2sdr.gateware.ad9361.core import AD9361RFIC
from litex_m2sdr.gateware.qpll        import SharedQPLL
from litex_m2sdr.gateware.time        import TimeGenerator, TimeNsToPS
from litex_m2sdr.gateware.ptp_discipline import PTPTimeDiscipline, TimeDisciplineCDC
from litex_m2sdr.gateware.ptp_identity   import PTPIdentityTracker
from litex_m2sdr.gateware.pps         import PPSGenerator, PPSInput
from litex_m2sdr.gateware.pcie        import (
    PCIeLinkResetWorkaround,
    LitePCIeWishboneBurstReadSlave,
    add_s7_pcie_timing_constraints,
)
from litex_m2sdr.gateware.header      import TXRXHeader, TXHeaderPacketMarker
from litex_m2sdr.gateware.udp         import UDPPacketDropper, UDPTXStatus
from litex_m2sdr.gateware.etherbone   import SharedLiteEthEtherbone
from litex_m2sdr.gateware.led         import StatusLed
from litex_m2sdr.gateware.measurement import MultiClkMeasurement
from litex_m2sdr.gateware.gpio        import GPIO
from litex_m2sdr.gateware.loopback    import TXRXLoopback
from litex_m2sdr.gateware.rfic        import RFICDataPacketizer
from litex_m2sdr.gateware.vrt         import VRTSignalPacketStreamer
from litex_m2sdr.gateware.usb3        import USB3, USB3_VID, USB3_PID
from litex_m2sdr.gateware.sata        import (
    SATA_HOST_BUFFER_BASE, SATA_HOST_BUFFER_SIZE, SATAHostBuffer,
    SATADMAMemoryRouter,
    M2SDRLiteSATASector2MemDMA, M2SDRLiteSATAMem2SectorDMA,
    M2SDRLiteSATAStream2Sectors, M2SDRLiteSATASectors2Stream, SATAStreamTap)

from litex_m2sdr.software import generate_litepcie_software

# Supports 128-word host-buffer records plus Etherbone address/header margin.
ETH_ETHERBONE_BUFFER_DEPTH = 160

# White Rabbit Integration Loader ------------------------------------------------------------------

def _iter_wr_nic_import_candidates(root_dir, wr_nic_dir=None):
    candidates = []
    if wr_nic_dir:
        candidates.append(wr_nic_dir)
    env_dir = os.environ.get("LITEX_WR_NIC_DIR")
    if env_dir:
        candidates.append(env_dir)
    candidates += [
        os.path.join(root_dir, "litex_wr_nic"),
        os.path.join(os.path.dirname(root_dir), "litex_wr_nic"),
    ]

    seen = set()
    for candidate in candidates:
        if not candidate:
            continue
        candidate = os.path.abspath(candidate)
        if candidate in seen:
            continue
        seen.add(candidate)
        yield candidate


def _load_prepare_wr_environment(root_dir, wr_nic_dir=None):
    # Inserting at the front reverses priority: process fallbacks first so an
    # explicit checkout wins over a stale sibling or an installed package.
    candidates = list(_iter_wr_nic_import_candidates(root_dir, wr_nic_dir))
    for candidate in reversed(candidates):
        for path in (os.path.dirname(candidate), candidate):
            if path in sys.path:
                sys.path.remove(path)
            sys.path.insert(0, path)

    try:
        from litex_wr_nic.integration import prepare_wr_environment
    except ImportError as error:
        msg  = "White Rabbit support requires the litex_wr_nic Python package. "
        msg += "Install it, set LITEX_WR_NIC_DIR, or keep a sibling ../litex_wr_nic checkout."
        raise SystemExit(msg) from error

    return prepare_wr_environment

# RFIC Clock Policy --------------------------------------------------------------------------------

def get_rfic_clk_freq(with_eth=False, eth_phy="1000basex", with_rfic_oversampling=False):
    if with_eth:
        # Ethernet builds are limited by streaming bandwidth. Size the RFIC clock for 2T2R SC8:
        # 1000BASE-X -> 30.72MSPS, 2500BASE-X/5GBASE-R -> 61.44MSPS.
        return {
            "1000basex" : 122.88e6,
            "2500basex" : 245.76e6,
            "5000baser" : 245.76e6,
        }[eth_phy]
    return {
        False : 245.76e6, # Max rfic_clk for  61.44MSPS / 2T2R.
        True  : 491.52e6, # Max rfic_clk for 122.88MSPS / 2T2R (Oversampling).
    }[with_rfic_oversampling]

def get_eth_phy_kwargs(eth_phy):
    if eth_phy == "2500basex":
        # Keep the clocking and accelerated Clause-37 timers used by the original Acorn
        # Baseboard Mini 2.5G bring-up. Some copper SFPs do not complete autonegotiation
        # with wall-clock-scaled 2.5G timers.
        return {
            "tx_cm_type"       : "MMCM",
            "rx_cm_type"       : "MMCM",
            "pcs_kwargs"       : {"eth_tx_clk_freq": 125e6},
            "with_pcs_buffers" : True,
        }
    return {}

# CRG ----------------------------------------------------------------------------------------------

class CRG(LiteXModule):
    def __init__(self, platform, sys_clk_freq, with_eth=False, eth_refclk_freq=125e6,
        eth_refclk_direct=False, with_sata=False, with_white_rabbit=False, with_idelayctrl=False,
        with_usb3=False):
        self.rst              = Signal()
        self.cd_sys           = ClockDomain()
        self.cd_clk10         = ClockDomain()

        self.cd_clk100        = ClockDomain(reset_less=True)
        self.cd_clk200        = ClockDomain()
        self.cd_idelay        = ClockDomain()

        self.cd_refclk_pcie   = ClockDomain()
        self.cd_refclk_eth    = ClockDomain()
        self.cd_refclk_sata   = ClockDomain()
        self.cd_oob           = ClockDomain()

        self.cd_clk_125m_gtp  = ClockDomain()
        self.cd_clk_62m5_dmtd = ClockDomain()
        self.cd_clk10m_in     = ClockDomain()
        self.cd_clk62m5_in    = ClockDomain()

        # # #


        # Clk / Rst.
        # ----------
        clk100 = platform.request("clk100")

        # PLL.
        # ----
        self.pll = pll = S7PLL(speedgrade=-3)
        self.comb += self.pll.reset.eq(self.rst)
        pll.register_clkin(clk100, 100e6)
        pll.create_clkout(self.cd_sys,    sys_clk_freq)
        if not with_white_rabbit:
            # Keep clk10 on a dedicated MMCM so the SI5351C FPGA CLKIN path can be phase-steered later.
            self.clk10_mmcm = clk10_mmcm = S7MMCM(speedgrade=-3, fractional=False)
            self.comb += clk10_mmcm.reset.eq(self.rst)
            clk10_mmcm.register_clkin(clk100, 100e6)
            clk10_mmcm.expose_dps("clk200", with_csr=False)
            clk10_mmcm.create_clkout(self.cd_clk10, 10e6, margin=0)
            clk10_mmcm.params.update(p_CLKOUT0_USE_FINE_PS="TRUE")
        pll.create_clkout(self.cd_idelay, 200e6)
        self.comb += [
            self.cd_clk200.clk.eq(self.cd_idelay.clk),
            self.cd_clk200.rst.eq(self.cd_idelay.rst),
            self.cd_clk100.clk.eq(pll.clkin),
        ]
        # IDelayCtrl: only when IDELAY/ODELAY primitives are used (the oversampling PHY's per-lane
        # RX deskew IDELAYE2s, which need it calibrated by the 200 MHz reference; without it Vivado's
        # DRC PLIDC-10 stops placement). An unused IDELAYCTRL can remain unplaced in Vivado, so other
        # targets keep only its 200 MHz clock, which also supplies the MMCM phase-shift interfaces.
        if with_idelayctrl:
            self.idelayctrl = S7IDELAYCTRL(self.cd_idelay)

        # Ethernet PLL.
        # -------------
        # WR's tunable MMCM owns refclk_eth when enabled.
        if eth_refclk_direct and not with_white_rabbit:
            if sys_clk_freq != eth_refclk_freq:
                raise ValueError("A direct Ethernet reference requires sys_clk_freq == eth_refclk_freq.")
            self.comb += [
                self.cd_refclk_eth.clk.eq(self.cd_sys.clk),
                self.cd_refclk_eth.rst.eq(self.cd_sys.rst),
            ]
        elif (with_eth or with_sata) and not with_white_rabbit:
            self.eth_pll = eth_pll = S7PLL()
            eth_pll.register_clkin(self.cd_sys.clk, sys_clk_freq)
            eth_pll.create_clkout(self.cd_refclk_eth, eth_refclk_freq, margin=0)

        # USB3 Clocks.
        # ------------
        # OOB clock (LFPS detection) at sys_clk_freq/8. The QPLL GTGREFCLK reference is the 125MHz
        # sys clock: the 100MHz oscillator through a BUFG gave USB3 link errors/Recoveries as soon
        # as the AD9361 ran at 30.72MSPS (clean with the sys clock).
        # With a slower sys clock (FPGA toolchains that do not reach 125MHz on the Core), the USB3
        # PIPE/SerDes and the QPLL reference are on a 125MHz usb3 clock of the same PLL.
        if with_usb3:
            usb3_clk_freq = 125e6
            if sys_clk_freq != usb3_clk_freq:
                self.cd_usb3 = ClockDomain()
                pll.create_clkout(self.cd_usb3, usb3_clk_freq, margin=0)
            pll.create_clkout(self.cd_oob, usb3_clk_freq/8, margin=0)

        # SATA PLL.
        # ---------
        if with_sata or with_eth:
            self.sata_pll = sata_pll = S7PLL()
            sata_pll.register_clkin(self.cd_sys.clk, sys_clk_freq)
            sata_pll.create_clkout(self.cd_refclk_sata, 150e6, margin=0)

        # White Rabbit MMCMs.
        # -------------------
        if with_white_rabbit:
            # RefClk MMCM (125MHz).
            # Fine phase shifting requires integer feedback/output division (UG472).
            self.refclk_mmcm = S7MMCM(speedgrade=-3, fractional=False)
            self.comb += self.refclk_mmcm.reset.eq(self.rst)
            self.refclk_mmcm.register_clkin(ClockSignal("clk100"), 100e6)
            self.refclk_mmcm.expose_dps("clk200", with_csr=False)

            self.refclk_mmcm.create_clkout(self.cd_clk_125m_gtp,  125e6, margin=0)
            self.refclk_mmcm.params.update(p_CLKOUT0_USE_FINE_PS="TRUE")

            self.refclk_mmcm.create_clkout(self.cd_refclk_eth,  125e6, margin=0)
            self.refclk_mmcm.params.update(p_CLKOUT1_USE_FINE_PS="TRUE")

            # DMTD MMCM (62.5MHz).
            self.dmtd_mmcm = S7MMCM(speedgrade=-3, fractional=False)
            self.comb += self.dmtd_mmcm.reset.eq(self.rst)
            self.dmtd_mmcm.register_clkin(ClockSignal("clk100"), 100e6)
            self.dmtd_mmcm.create_clkout(self.cd_clk_62m5_dmtd, 62.5e6, margin=0)
            self.dmtd_mmcm.expose_dps("clk200", with_csr=False)
            self.dmtd_mmcm.params.update(p_CLKOUT0_USE_FINE_PS="TRUE")

# BaseSoC ------------------------------------------------------------------------------------------

class BaseSoC(SoCMini):
    SoCCore.csr_map = {
        # SoC.
        "ctrl"             :  0,
        "uart"             :  1,
        "icap"             :  2,
        "flash_cs_n"       :  3,
        "xadc"             :  4,
        "dna"              :  5,
        "flash"            :  6,
        "leds"             :  7,
        "identifier_mem"   :  8,
        "timer0"           :  9,

        # Capability.
        "capability"       : 13,

        # Time.
        "time_gen"         : 17,

        # PCIe.
        "pcie_phy"         : 10,
        "pcie_msi"         : 11,
        "pcie_dma0"        : 12,
        "ptm_requester"    : 34,

        # Eth.
        "eth_phy"          : 14,
        "eth_rx_streamer"  : 15,
        "eth_tx_streamer"  : 16,
        "eth_tx_status"    : 43,
        "eth_ptp"          : 37,
        "ptp_discipline"   : 38,
        "ptp_identity"     : 39,

        # SATA.
        "sata_phy"         : 18,
        "sata_core"        : 19,
        "sata_identify"    : 26,
        "sata_mem2sector"  : 27,
        "sata_sector2mem"  : 28,
        "sata_rx_streamer" : 29,
        "sata_tx_streamer" : 32,

        # USB3.
        "usb3"             : 22,

        # GPIO.
        "gpio"             : 21,

        # SDR.
        "si5351"           : 20,
        "clk10_discipline" : 40,
        "ptp_clk10_discipline" : 41,
        "header"           : 23,
        "ad9361"           : 24,
        "crossbar"         : 25,
        "txrx_loopback"    : 33,

        # Measurements/Analyzer.
        "clk_measurement"  : 30,
        "analyzer"         : 31,
        "eth_rx_mode"      : 35,
        "vrt_streamer"     : 36,
    }

    def __init__(self, variant="m2", sys_clk_freq=int(125e6),
        with_pcie              = True,  with_pcie_ptm=False, pcie_gen=2, pcie_lanes=1, pcie_dmas=1, with_pcie_reset_workaround=False,
        with_eth               = False, eth_sfp=0, eth_phy="1000basex", eth_local_ip="192.168.1.50", eth_udp_port=2345,
        with_eth_ptp           = False, eth_ptp_p2p=False, eth_ptp_igmp=True, eth_ptp_igmp_interval=2,
        with_eth_ptp_rfic_clock = False,
        with_eth_vrt           = False, vrt_dst_ip="239.168.1.100", vrt_dst_port=4991,
        with_sata              = False, sata_gen=2,
        with_usb3              = False, usb3_sfp=0, usb3_vid=USB3_VID, usb3_pid=USB3_PID, with_usb3_debug=False,
        with_white_rabbit      = False, wr_sfp=None, wr_dac_bits=16, wr_firmware=None,
        wr_nic_dir             = None,
        wr_cpu_type            = "urv", wr_cpu_variant=None, wr_cpu_memory="private", wr_cpu_boot="embedded",
        wr_ext_clk10_port      = None,  wr_ext_clk10_period=100.0, wr_ext_clk10_name="wr_ext_clk10",
        with_jtagbone          = True,
        with_gpio              = False,
        pps_input              = "m2",
        with_rfic_oversampling = False,
        toolchain              = "vivado",
        pcie_ip_sources        = None,
    ):
        if pps_input in ("tp1", "tp2") and with_gpio:
            raise ValueError("PPS input on TP1/TP2 cannot be used with --with-gpio.")

        if with_pcie_ptm and not with_pcie:
            raise ValueError("PCIe PTM requires PCIe to be enabled")

        if with_pcie and (variant in ["baseboard", "rpi5hat"]) and (pcie_lanes != 1):
            raise ValueError("The baseboard variant has one PCIe lane: use --pcie-lanes=1.")

        if with_rfic_oversampling and (with_eth or with_sata):
            msg  = "The RFIC oversampling datapath is 128-bit and supports PCIe only: "
            msg += "the Ethernet and SATA streamers are 64-bit. "
            msg += "Use --with-rfic-oversampling without --with-eth and --with-sata."
            raise ValueError(msg)

        # Platform ---------------------------------------------------------------------------------

        platform = Platform(build_multiboot=True, toolchain=toolchain)
        platform.rfic_clk_freq = get_rfic_clk_freq(
            with_eth               = with_eth,
            eth_phy                = eth_phy,
            with_rfic_oversampling = with_rfic_oversampling,
        )
        if variant in ["baseboard", "rpi5hat"]:
            platform.add_extension(_io_baseboard)
        if (with_eth or with_sata) and (variant != "baseboard"):
            msg = "Ethernet and SATA are only supported when mounted in the LiteX Acorn Baseboard Mini! "
            msg += "Available here: https://enjoy-digital-shop.myshopify.com/products/litex-acorn-baseboard-mini"
            raise ValueError(msg)
        if with_pcie and (with_eth or with_white_rabbit) and with_sata:
            msg = "PCIe, Ethernet/White-Rabbit, and SATA cannot be enabled together: "
            msg += "the shared QPLL has two channels. Use Ethernet+SATA without PCIe, "
            msg += "or disable one SerDes protocol."
            raise ValueError(msg)

        if with_usb3:
            if variant != "baseboard":
                raise ValueError("USB3 is only supported with --variant=baseboard (requires baseboard SFP resources).")
            if with_eth or with_sata or with_white_rabbit:
                raise ValueError("USB3 cannot be combined with Ethernet, SATA or White Rabbit (yet).")
            if with_rfic_oversampling:
                raise ValueError("USB3 bandwidth (~440MB/s) does not allow the RFIC oversampling datapath.")
            if sys_clk_freq > 125e6:
                raise ValueError("USB3 requires sys_clk_freq <= 125MHz (125MHz: PIPE/Core in sys, lower: PIPE on a 125MHz clock).")

        if with_white_rabbit and (variant not in ["baseboard", "rpi5hat"]):
            raise ValueError("White Rabbit is only supported with --variant=baseboard/rpi5hat (requires baseboard/rpi5hat SFP resources).")
        if with_white_rabbit and (wr_sfp is None):
            raise ValueError("White Rabbit SFP must be resolved before BaseSoC initialization.")
        if with_eth_ptp and not with_eth:
            raise ValueError("Ethernet PTP requires --with-eth.")
        if with_eth_ptp and with_white_rabbit:
            raise ValueError("Ethernet PTP and White Rabbit cannot both own the board time generator in the same build yet.")
        if with_eth_ptp_rfic_clock and not with_eth_ptp:
            raise ValueError("PTP RFIC clock discipline requires --with-eth-ptp.")
        if with_eth_ptp_rfic_clock and with_white_rabbit:
            raise ValueError("PTP RFIC clock discipline uses the non-White-Rabbit clk10 MMCM path.")
        if with_eth and with_white_rabbit:
            msg  = "Ethernet and White Rabbit cannot be enabled together: "
            msg += "both use the Ethernet channel of the shared QPLL and drive its reset."
            raise ValueError(msg)

        # SoCMini ----------------------------------------------------------------------------------

        SoCMini.__init__(self, platform, sys_clk_freq,
            ident             = f"LiteX-M2SDR SoC / {variant} variant / built on",
            ident_version     = True,
            csr_address_width = 15,
        )

        # Clocking ---------------------------------------------------------------------------------

        # 1000BASE-X/2500BASE-X match the Acorn 2.5G bring-up's 125MHz reference and x25 QPLL
        # divider configuration; 5GBASE-R uses a 103.125MHz reference for the 5.15625Gbaud
        # line rate (x25 QPLL -> 2.578125GHz VCO).
        eth_refclk_freq = {
            "1000basex" : 125e6,
            "2500basex" : 125e6,
            "5000baser" : 103.125e6,
        }[eth_phy] if with_eth else 125e6

        # General.
        self.crg = CRG(platform, sys_clk_freq,
            with_eth          = with_eth,
            eth_refclk_freq   = eth_refclk_freq,
            eth_refclk_direct = with_eth and (eth_phy == "2500basex"),
            with_sata         = with_sata,
            with_white_rabbit = with_white_rabbit,
            with_idelayctrl   = with_rfic_oversampling,
            with_usb3         = with_usb3,
        )

        # Shared QPLL.
        self.qpll = SharedQPLL(platform,
            with_pcie       = with_pcie,
            with_eth        = with_eth | with_white_rabbit,
            eth_phy         = eth_phy,
            eth_refclk_freq = eth_refclk_freq,
            eth_refclk_direct = with_eth and (eth_phy == "2500basex"),
            with_sata       = with_sata,
            with_usb3       = with_usb3,
            usb3_refclk_cd  = "sys" if sys_clk_freq == 125e6 else "usb3",
        )

        # Capability -------------------------------------------------------------------------------

        capability_wr_sfp = 0 if wr_sfp is None else wr_sfp
        self.capability = Capability(
            # API Version.
            api_version_str = "1.0",

            # PCIe Capabilities.
            pcie_enabled    = with_pcie,
            pcie_speed      = {1: "gen1", 2: "gen2"}[pcie_gen],
            pcie_lanes      = pcie_lanes,
            pcie_ptm        = with_pcie_ptm,

            # Ethernet Capabilities.
            eth_enabled     = with_eth,
            eth_speed       = eth_phy,
            eth_ptp         = with_eth_ptp,
            eth_ptp_rfic_clock = with_eth_ptp_rfic_clock,

            # SATA Capabilities.
            sata_enabled    = with_sata,
            sata_gen        = {1: "gen1", 2: "gen2", 3: "gen3"}[sata_gen],
            sata_mode       = "read+write",

            # GPIO Capabilities.
            gpio_enabled    = with_gpio,

            # White Rabbit Capabilities.
            wr_enabled      = with_white_rabbit,

            # USB3 Capabilities.
            usb3_enabled    = with_usb3,
            usb3_tx_header  = with_usb3,

            # RFIC stream loss counters (RX overflow, TX underflow), unconditional.
            stream_counters = True,

            # TX gating of the RFIC on the TXNRX pin (TDD), unconditional.
            txnrx_auto      = True,

            # Ethernet TX stream marks its buffers: TX header and hardware timed TX.
            eth_tx_header   = with_eth,

            # Ethernet TX FIFO level and dropped datagrams, for the flow control of the host.
            eth_tx_status   = with_eth,

            # Losses of the TX stream before the gate: header resyncs, Ethernet MAC receive errors.
            tx_loss_counters = True,

            # Timed TX (the TXRXHeader timed-TX gate is unconditional in this gateware).
            timed_tx        = True,

            # Flash.
            flash_image_size = platform.image_size,

            # RFIC.
            rfic_oversampling = with_rfic_oversampling,

            # Board.
            variant        = variant,
            jtagbone       = with_jtagbone,
            eth_sfp        = eth_sfp,
            wr_sfp         = capability_wr_sfp,
            usb3_sfp       = usb3_sfp,
        )

        # SI5351 Clock Generator -------------------------------------------------------------------

        # SI5351 Control.
        si5351_pads   = platform.request("si5351")
        si5351_i2c_base = self.get_csr_address("si5351")
        self.si5351 = SI5351(pads=si5351_pads, i2c_base=si5351_i2c_base)
        self.bus.add_master(name="si5351", master=self.si5351.sequencer.bus)

        # SI5351 ClkIn Ext/uFL.
        self.comb += self.si5351.clkin_ufl.eq(platform.request("sync_clk_in"))

        # SI5351 ClkIn/Out.
        si5351_clk0   = platform.request("si5351_clk0")
        si5351_clk1   = platform.request("si5351_clk1")

        # Clk10 Phase Discipline ----------------------------------------------------------------

        if not with_white_rabbit:
            self.clk10_discipline = MMCMPhaseDiscipline(sys_clk_freq=sys_clk_freq, psclk_domain="clk200")
            self.comb += [
                self.crg.clk10_mmcm.psen.eq(self.clk10_discipline.psen),
                self.crg.clk10_mmcm.psincdec.eq(self.clk10_discipline.psincdec),
                self.clk10_discipline.psdone.eq(self.crg.clk10_mmcm.psdone),
            ]

        # Time Generator ---------------------------------------------------------------------------

        self.time_gen = TimeGenerator(
            clk      = si5351_clk1,
            clk_freq = 100e6,
            with_csr = True,
        )
        self.time_gen.add_cdc()

        # PPS Generator ----------------------------------------------------------------------------

        if pps_input == "m2":
            pps_pad = platform.request("pps_in")
        else:
            pps_pad = platform.request(f"pps_in_{pps_input}")
        self.pps_in = PPSInput(pps_pad)

        self.pps_gen = PPSGenerator(
            clk_freq = sys_clk_freq,
            time     = self.time_gen.time,
            reset    = self.time_gen.time_change,
        )
        self.time_s_vrt  = Signal(32)
        self.time_ps_vrt = Signal(64)
        self.time_ns_to_ps = TimeNsToPS(
            time_ns = self.time_gen.time,
            time_s  = self.time_s_vrt,
            time_ps = self.time_ps_vrt,
        )
        self.comb += self.time_s_vrt.eq(self.pps_gen.count)

        # JTAGBone ---------------------------------------------------------------------------------

        if with_jtagbone:
            self.add_jtagbone()

        # ICAP -------------------------------------------------------------------------------------

        self.icap = ICAP()
        self.icap.add_reload()

        # XADC -------------------------------------------------------------------------------------

        self.xadc = S7SystemMonitor()

        # DNA --------------------------------------------------------------------------------------

        self.dna = S7DNA()

        # SPI Flash --------------------------------------------------------------------------------

        self.flash_cs_n = GPIOOut(platform.request("flash_cs_n"))
        self.flash      = S7SPIFlash(platform.request("flash"), sys_clk_freq, 25e6)
        self.add_config("FLASH_IMAGE_SIZE", platform.image_size)

        # PCIe -------------------------------------------------------------------------------------

        if with_pcie:
            # PHY.
            # ----
            # Number of LitePCIe DMA channels. Defaults to 1 (DMA0 = RFIC I/Q stream, unchanged).
            # Downstream subclasses may request extra channels to stream side-band results of
            # custom RFIC-plane processing (see add_rfic_datapath()); DMA0 keeps its role.
            assert pcie_dmas >= 1
            self.pcie_phy = S7PCIEPHY(platform, platform.request(f"pcie_x{pcie_lanes}_{variant}"),
                data_width                = {1: 64, 2: 64, 4: 128}[pcie_lanes],
                bar0_size                 = 0x10_0000,
                with_ptm                  = with_pcie_ptm,
                cd                        = "sys",
                pclk_mux_direct_from_mmcm = (pcie_lanes == 1),
            )
            self.comb += ClockSignal("refclk_pcie").eq(self.pcie_phy.pcie_refclk)
            if variant == "baseboard":
                self.pcie_phy.add_gt_loc_constraints([M2_PCIE_GT_LOCS[3]], by_pipe_lane=False) # PERp3.
            if variant == "m2" and pcie_lanes > 1:
                # The PCIe IP's default lane-1 LOC silently wins in x2 builds, putting lane 1 on
                # M.2 lane 2 (B10/B6): the link can then only train x1.
                self.pcie_phy.add_gt_loc_constraints(M2_PCIE_GT_LOCS[:pcie_lanes])
            self.pcie_phy.update_config({
                "PCIe_Blk_Locn"            : "X0Y0",
                "Base_Class_Menu"          : "Wireless_controller",
                "Sub_Class_Interface_Menu" : "RF_controller",
                "Class_Code_Base"          : "0D",
                "Class_Code_Sub"           : "10",
                "Bar0_Scale"               : "Megabytes",
                "Bar0_Size"                : 1,
                "Link_Speed"               : {1: "2.5_GT/s", 2: "5.0_GT/s"}[pcie_gen],
                "Trgt_Link_Speed"          : {1: "4'h1",     2: "4'h2"}[pcie_gen],
                }
            )

            # Optional workaround for hosts requiring repeated link training attempts.
            if with_pcie_reset_workaround:
                self.pcie_link_reset_workaround = PCIeLinkResetWorkaround(
                    link_up     = self.pcie_phy._link_status.fields.status,
                    sys_clk_freq= sys_clk_freq,
                )
                self.comb += self.pcie_phy.pcie_rst_n.eq(self.pcie_link_reset_workaround.rst_n)

            # MSIs
            # ----
            pcie_msis = {}
            if with_sata:
                pcie_msis.update({
                    "SATA_SECTOR2MEM"  : Signal(),
                    "SATA_MEM2SECTOR"  : Signal(),
                    "SATA_STREAM2SECT" : Signal(),
                    "SATA_SECT2STREAM" : Signal(),
                })

            # Core.
            # -----
            self.add_pcie(phy=self.pcie_phy, address_width=64, ndmas=pcie_dmas,
                data_width=128 if with_rfic_oversampling else 64,
                with_dma_buffering    = True, dma_buffering_depth=8192,
                with_dma_loopback     = True,
                with_dma_synchronizer = True,
                with_msi              = True, msis = pcie_msis,
                with_ptm              = with_pcie_ptm,
                # Completions of all the tags in one Block RAM instead of one FIFO per tag, and
                # DMA descriptor tables in Block RAM instead of distributed RAM.
                cmp_bufs_shared       = True,
                dma_table_buffered    = True,
            )
            self.pcie_phy.use_external_qpll(qpll_channel=self.qpll.get_channel("pcie"))
            # The DMA synchronizer (when not bypassed by software) waits for
            # this PPS pulse before declaring synced; PCIe streaming liveness
            # therefore depends on the time generator staying enabled. Each
            # DMA channel has its own synchronizer and needs the pulse.
            for n in range(pcie_dmas):
                pcie_dma = getattr(self, f"pcie_dma{n}")
                self.comb += pcie_dma.synchronizer.pps.eq(self.pps_gen.pps_pulse)

            # Host <-> SoC DMA Bus.
            # ---------------------
            if with_sata:
                self.dma_bus = SoCBusHandler(
                    name          = "SoCDMABusHandler",
                    standard      = "wishbone",
                    data_width    = 32,
                    address_width = 32,
                    bursting      = False,
                )
                self.pcie_slave = LitePCIeWishboneBurstReadSlave(self.pcie_endpoint,
                    address_width = 32,
                    data_width    = 32,
                    # SATA DMA engines emit Wishbone word addresses after
                    # shifting byte bases by bus word size. Reconstruct byte
                    # addresses for PCIe TLPs at the Wishbone slave boundary.
                    addressing    = "word",
                )

            # PTM.
            # ----
            if with_pcie_ptm:
                # TODO: Test phc2sys Host <-> Board regulation.
                # Checks.
                if pcie_lanes != 1:
                    raise NotImplementedError("PCIe PTM only supported in PCIe Gen2 X1 for now.")

                # Add PCIe PTM support.
                from litepcie.frontend.ptm import PTMCapabilities, PTMRequester
                self.pcie_ptm_sniffer = self.pcie_phy.create_ptm_sniffer()
                self.ptm_capabilities = PTMCapabilities(self.pcie_endpoint)
                self.ptm_requester = PTMRequester(
                    pcie_endpoint    = self.pcie_endpoint,
                    pcie_ptm_sniffer = self.pcie_ptm_sniffer,
                    sys_clk_freq    = self.sys_clk_freq,
                )

                # Connect Time Gen's Time to PCIe PTM.
                self.comb += [
                    self.ptm_requester.time_clk.eq(ClockSignal("sys")),
                    self.ptm_requester.time_rst.eq(ResetSignal("sys")),
                    self.ptm_requester.time.eq(self.time_gen.time)
                ]

        # Ethernet ---------------------------------------------------------------------------------

        if with_eth:
            # PHY.
            # ----
            if eth_phy == "5000baser":
                # IEEE-style 5GBASE-R (64b/66b @ 5.15625Gbaud) through LiteEth's native BASE-R
                # PCS/PMA stack. Imported here so builds with an older LiteEth keep working for
                # the other PHYs (requires LiteEth master with the serial BASE-R tree).
                from liteeth.phy.serial.baser.wrappers.a7_gtp import A7_GTP_5G_BASER
                self.eth_phy = A7_GTP_5G_BASER(
                    qpll_channel = self.qpll.get_channel("eth"),
                    data_pads    = self.platform.request("sfp", eth_sfp),
                    sys_clk_freq = sys_clk_freq,
                    refclk_freq  = eth_refclk_freq,
                    rx_polarity  = 1, # Inverted on M2SDR.
                    tx_polarity  = 0, # Inverted on M2SDR and Acorn Baseboard Mini.
                )
                # Standard BASE-R diagnostics CSRs (reset, loopback, block lock/BER status, PRBS).
                self.eth_phy.add_csr()
            else:
                eth_phy_cls = {
                    "1000basex" : A7_1000BASEX,
                    "2500basex" : A7_2500BASEX,
                }[eth_phy]
                self.eth_phy = eth_phy_cls(
                    qpll_channel = self.qpll.get_channel("eth"),
                    data_pads    = self.platform.request("sfp", eth_sfp),
                    sys_clk_freq = sys_clk_freq,
                    rx_polarity  = 1, # Inverted on M2SDR.
                    tx_polarity  = 0, # Inverted on M2SDR and Acorn Baseboard Mini.
                    **get_eth_phy_kwargs(eth_phy),
                )
                self.eth_phy.pcs.add_csr()

            # Core + MMAP (Etherbone).
            # ------------------------
            eth_etherbone_kwargs = dict(
                phy          = self.eth_phy,
                ip_address   = eth_local_ip,
                data_width   = 32,
                arp_entries  = 4,
                buffer_depth = ETH_ETHERBONE_BUFFER_DEPTH,
            )
            ptp_igmp_groups = None
            if with_eth_ptp and eth_ptp_igmp:
                ptp_igmp_groups = [0xE0000181, 0xE0000182]  # 224.0.1.129, 224.0.1.130.
                if eth_ptp_p2p:
                    ptp_igmp_groups.append(0xE000006B)     # 224.0.0.107.
                eth_etherbone_kwargs.update(
                    with_igmp     = True,
                    igmp_groups   = ptp_igmp_groups,
                    igmp_interval = eth_ptp_igmp_interval,
                )
            self.add_shared_etherbone(**eth_etherbone_kwargs)

            if with_eth_ptp:
                nominal_time_inc = int(round((1e9/100e6) * (1 << 24)))
                eth_ptp_clock_id = Cat(Constant(eth_sfp + 1, 16), self.dna._id.status)

                self.eth_ptp_event_port   = self.ethcore_etherbone.udp.crossbar.get_port(319, dw=8, cd="sys")
                self.eth_ptp_general_port = self.ethcore_etherbone.udp.crossbar.get_port(320, dw=8, cd="sys")
                self.eth_ptp = LiteEthPTP(
                    self.eth_ptp_event_port,
                    self.eth_ptp_general_port,
                    sys_clk_freq,
                )
                self.ptp_discipline = PTPTimeDiscipline(
                    sys_clk_freq      = sys_clk_freq,
                    nominal_time_inc  = nominal_time_inc,
                )
                self.ptp_discipline_cdc = TimeDisciplineCDC(self.time_gen)
                self.ptp_identity = PTPIdentityTracker()
                self.comb += [
                    self.eth_ptp.clock_id.eq(eth_ptp_clock_id),
                    self.eth_ptp.p2p_mode.eq(1 if eth_ptp_p2p else 0),
                    self.ptp_discipline.local_time.eq(self.time_gen.time),
                    self.ptp_discipline.ptp_seconds.eq(self.eth_ptp.tsu.seconds),
                    self.ptp_discipline.ptp_nanoseconds.eq(self.eth_ptp.tsu.nanoseconds),
                    self.ptp_discipline.ptp_locked.eq(self.eth_ptp.locked),
                    self.ptp_discipline_cdc.enable.eq(self.ptp_discipline.discipline_enable),
                    self.ptp_discipline_cdc.time_inc.eq(self.ptp_discipline.discipline_time_inc),
                    self.ptp_discipline_cdc.write.eq(self.ptp_discipline.discipline_write),
                    self.ptp_discipline_cdc.write_time.eq(self.ptp_discipline.discipline_write_time),
                    self.ptp_discipline_cdc.adjust.eq(self.ptp_discipline.discipline_adjust),
                    self.ptp_discipline_cdc.adjust_sign.eq(self.ptp_discipline.discipline_adjust_sign),
                    self.ptp_discipline_cdc.adjustment.eq(self.ptp_discipline.discipline_adjustment),
                    self.ptp_identity.clear.eq(self.ptp_discipline.clear_counters),
                    self.ptp_identity.local_port_id.eq(eth_ptp_clock_id),
                    self.ptp_identity.master_ip.eq(self.eth_ptp.master_ip),
                    self.ptp_identity.event_valid.eq(self.eth_ptp.rx_event.present),
                    self.ptp_identity.event_msg_type.eq(self.eth_ptp.rx_event.msg_type),
                    self.ptp_identity.event_ip.eq(self.eth_ptp_event_port.source.ip_address),
                    self.ptp_identity.event_source_port_id.eq(self.eth_ptp.rx_event.depacketizer.source.source_port_id),
                    self.ptp_identity.general_valid.eq(self.eth_ptp.rx_general.present),
                    self.ptp_identity.general_msg_type.eq(self.eth_ptp.rx_general.msg_type),
                    self.ptp_identity.general_ip.eq(self.eth_ptp_general_port.source.ip_address),
                    self.ptp_identity.general_source_port_id.eq(self.eth_ptp.rx_general.depacketizer.source.source_port_id),
                ]

                if with_eth_ptp_rfic_clock:
                    self.ptp_clk10_discipline = PTPClock10Discipline(
                        sys_clk_freq    = sys_clk_freq,
                        clk10           = ClockSignal("clk10"),
                        reference_pulse = self.pps_gen.pps_pulse,
                        reference_valid = self.ptp_discipline.locked,
                    )
                    self.comb += [
                        self.clk10_discipline.override.eq(self.ptp_clk10_discipline.mmcm_override),
                        self.clk10_discipline.override_enable.eq(self.ptp_clk10_discipline.mmcm_enable),
                        self.clk10_discipline.override_rate.eq(self.ptp_clk10_discipline.mmcm_rate),
                        self.clk10_discipline.override_update_cycles.eq(self.ptp_clk10_discipline.mmcm_update_cycles),
                    ]

            # UDP Streamer.
            # -------------
            eth_streamer_port = self.ethcore_etherbone.udp.crossbar.get_port(eth_udp_port, dw=64, cd="sys")
            eth_rx_streamer_fifo_depth = 1024//8
            # Host TX data is sent as 1 KiB UDP datagrams. Keep several public
            # sync buffers worth of samples in front of the RFIC stream so
            # packet bursts and host scheduling jitter do not immediately
            # underrun the AD9361 TX path.
            eth_tx_streamer_fifo_depth = (256*1024)//8

            # RFIC -> UDP TX.
            # ---------------
            self.eth_rx_streamer = LiteEthStream2UDPTX(
                udp_port   = eth_udp_port,
                fifo_depth = eth_rx_streamer_fifo_depth,
                data_width = 64,
                with_csr   = True,
            )
            self.comb += self.eth_rx_streamer.source.connect(eth_streamer_port.sink)

            # UDP RX -> RFIC.
            # ---------------
            self.eth_tx_streamer = LiteEthUDP2StreamRX(
                udp_port   = eth_udp_port,
                fifo_depth = eth_tx_streamer_fifo_depth,
                data_width = 64,
                with_csr   = True,
            )
            # A full TX FIFO would stall the UDP port, and with it the receive path of the whole
            # core, Etherbone included: the board would not answer any more, for as long as the
            # timed-TX gate holds a frame. A datagram that does not fit is dropped whole.
            self.eth_tx_dropper = UDPPacketDropper(eth_streamer_port.source.description)
            self.comb += [
                eth_streamer_port.source.connect(self.eth_tx_dropper.sink),
                self.eth_tx_dropper.source.connect(self.eth_tx_streamer.sink),
                self.eth_tx_dropper.room.eq(
                    self.eth_tx_streamer.fifo.level < (eth_tx_streamer_fifo_depth - 256)),
            ]
            # Level of the TX FIFO for the host: it sends at the rate at which the board
            # transmits, and nothing is dropped.
            self.eth_tx_status = UDPTXStatus(fifo_depth=eth_tx_streamer_fifo_depth)
            self.comb += [
                self.eth_tx_status.fifo_level.eq(self.eth_tx_streamer.fifo.level),
                self.eth_tx_status.drops.eq(self.eth_tx_dropper.drops),
            ]
            # Frames damaged on the link, discarded by the MAC before the UDP port (LiteEthMAC does
            # not expose the counters of its core).
            eth_mac_rx = self.ethcore_etherbone.mac.core.rx_datapath
            if hasattr(eth_mac_rx, "crc_errors"):
                self.comb += [
                    self.eth_tx_status.mac_crc_errors.eq(eth_mac_rx.crc_errors.status),
                    self.eth_tx_status.mac_preamble_errors.eq(eth_mac_rx.preamble_errors.status),
                ]

            self.eth_tx_streamer_started = Signal()
            eth_tx_streamer_primed = Signal()
            self.comb += eth_tx_streamer_primed.eq(
                self.eth_tx_streamer.fifo.level[14] | self.eth_tx_streamer.fifo.level[15])
            # TX header enabled: no priming, a timed frame waits in the timed-TX gate and must
            # then leave without a delay that depends on the FIFO level (as the USB3 TX streamer).
            self.eth_tx_streamer_no_priming = Signal()
            self.sync += [
                If(~self.eth_tx_streamer.enable,
                    self.eth_tx_streamer_started.eq(0)
                ).Elif(eth_tx_streamer_primed | self.eth_tx_streamer_no_priming,
                    self.eth_tx_streamer_started.eq(1)
                ).Elif(self.eth_tx_streamer.fifo.level == 0,
                    self.eth_tx_streamer_started.eq(0)
                )
            ]

            if with_eth_vrt:
                self.eth_rx_mode = CSRStorage(fields=[
                    CSRField("sel", size=2, offset=0, reset=1, values=[
                        ("``0b00``", "Disable/flush Ethernet RX output."),
                        ("``0b01``", "Route Ethernet RX to raw UDP streamer."),
                        ("``0b10``", "Route Ethernet RX to VRT UDP streamer."),
                    ])
                ])

                self.eth_rx_demux = stream.Demultiplexer(layout=dma_layout(64), n=3, with_csr=False)
                self.comb += self.eth_rx_demux.sel.eq(self.eth_rx_mode.fields.sel)
                self.comb += self.eth_rx_demux.source0.ready.eq(1)  # Flush path.

                self.vrt_rx_conv = stream.Converter(64, 32)
                self.vrt_rx_packetizer = RFICDataPacketizer(data_width=32, data_words=256)
                self.vrt_streamer = VRTSignalPacketStreamer(
                    udp_crossbar = self.ethcore_etherbone.udp.crossbar,
                    ip_address   = vrt_dst_ip,
                    udp_port     = vrt_dst_port,
                    data_width   = 32,
                    with_csr     = True,
                )
                self.comb += [
                    self.eth_rx_demux.source2.connect(self.vrt_rx_conv.sink, omit={"error"}),
                    self.vrt_rx_conv.source.connect(self.vrt_rx_packetizer.sink),
                    self.vrt_rx_packetizer.source.connect(self.vrt_streamer.sink),
                    self.vrt_streamer.sink.stream_id.eq(0xdeadbeef),
                    self.vrt_streamer.sink.timestamp_int.eq(self.time_s_vrt),
                    self.vrt_streamer.sink.timestamp_fra.eq(self.time_ps_vrt),
                ]

        # USB3 -------------------------------------------------------------------------------------

        if with_usb3:
            self.add_usb3(
                platform     = platform,
                sys_clk_freq = sys_clk_freq,
                sfp          = usb3_sfp,
                vid          = usb3_vid,
                pid          = usb3_pid,
                with_debug   = with_usb3_debug,
            )

        # SATA -------------------------------------------------------------------------------------

        if with_sata:
            self.add_sata(
                platform     = platform,
                sys_clk_freq = sys_clk_freq,
                sata_gen     = sata_gen,
                with_pcie    = with_pcie,
                pcie_msis    = pcie_msis if with_pcie else None,
            )

        # AD9361 RFIC ------------------------------------------------------------------------------

        with_rfic_stream_fifos = (with_eth or with_usb3) and not with_pcie
        self.ad9361 = AD9361RFIC(
            rfic_pads      = platform.request("ad9361_rfic"),
            spi_pads       = platform.request("ad9361_spi"),
            sys_clk_freq   = sys_clk_freq,
            with_tx_fifo   = with_rfic_stream_fifos,
            tx_fifo_depth  = 8192,
            with_rx_fifo   = with_rfic_stream_fifos,
            rx_fifo_depth  = 8192,
            # Full-duplex 2T2R @ 122.88 MSPS: selects the oversampling PHY (OSERDESE2 TX +
            # per-lane RX deskew, see gateware/ad9361/phy_oversampling.py) and the 128-bit
            # datapath; the default build keeps the standard PHY and 64-bit datapath unchanged.
            oversampling   = with_rfic_oversampling,
        )
        self.ad9361.add_prbs()
        self.ad9361.add_agc()
        self.ad9361.add_active_settings()
        self.ad9361.add_stream_counters()

        # TX/RX Header Extracter/Inserter ----------------------------------------------------------

        self.header = TXRXHeader(data_width=128 if with_rfic_oversampling else 64)
        # Timed-TX gate: feed the FPGA time so the TX header extractor holds each frame until
        # its air-time (header timestamp) and drops too-late frames (see gateware/header.py).
        self.comb += self.header.tx.time.eq(self.time_gen.time)
        # TX gating of the RFIC (TDD): TXNRX on from the lead of a timed burst to the end of its
        # samples (see AD9361TXNRXAuto). Off at reset.
        self.ad9361.add_txnrx_auto(lead=self.header.tx.lead)
        self.comb += [
            self.header.rx.header.eq(0x5aa5_5aa5_5aa5_5aa5), # Unused for now, arbitrary.
            self.header.rx.timestamp.eq(self.time_gen.time),
        ]

        # TX/RX Datapath ---------------------------------------------------------------------------


        # AD9361 <-> [User Processing] <-> Loopback <-> Header.
        # ------------------------------------------------------
        self.txrx_loopback = TXRXLoopback(data_width=128 if with_rfic_oversampling else 64, with_csr=True)

        # Header TX -> Loopback.
        self.comb += self.header.tx.source.connect(self.txrx_loopback.tx_sink)

        # Loopback -> Header RX.
        self.comb += self.txrx_loopback.rx_source.connect(self.header.rx.sink)

        # Loopback <-> RFIC, through the user extension hook (transparent by default, see
        # add_rfic_datapath()): downstream subclasses insert on-FPGA processing here, at the raw
        # RFIC sample plane.
        self.add_rfic_datapath(
            rfic_sink   = self.ad9361.sink,              # Processed TX samples -> RFIC.
            rfic_source = self.ad9361.source,            # RFIC RX samples -> processing.
            tx_source   = self.txrx_loopback.tx_source,  # Host TX samples (post Header/Gate/Loopback).
            rx_sink     = self.txrx_loopback.rx_sink,    # -> Host RX (pre Loopback/Header timestamping).
        )

        # Crossbar.
        # ---------
        # Port indices match the host-side TXSRC_*/RXDST_* enums in
        # litex_m2sdr/software/user/libm2sdr/m2sdr_sata_lowlevel.h: 0=PCIe, 1=Eth, 2=SATA, 3=USB3.
        crossbar_sata_port = 2
        crossbar_usb3_port = 3
        self.crossbar = stream.Crossbar(layout=dma_layout(128 if with_rfic_oversampling else 64), n=4, with_csr=True)

        # TX: Comms -> Crossbar -> Header.
        # --------------------------------
        if with_pcie:
            # The DMA synchronizer syncs on the PPS pulse derived from the
            # time generator (enabled by default): disabling the time
            # generator therefore holds the headers in reset and silently
            # freezes PCIe streaming.
            self.comb += [
                self.pcie_dma0.source.connect(self.crossbar.mux.sink0),
                If(self.crossbar.mux.sel == 0,
                    # The synchronizer is shared between directions and stays synced while the
                    # other direction runs; gating the FSM reset on the Reader enable re-aligns it
                    # with the stream on every Reader start, including in Full-Duplex.
                    self.header.tx.reset.eq(~self.pcie_dma0.synchronizer.synced | ~self.pcie_dma0.reader.enable)
                )
            ]
        if with_eth:
            # The host sends each buffer as UDP datagrams: mark the first word of a buffer that
            # starts with the TX header (see TXHeaderPacketMarker), for the TX header extractor.
            self.eth_tx_marker = eth_tx_marker = TXHeaderPacketMarker(data_width=64)
            self.comb += [
                eth_tx_marker.reset.eq(~self.eth_tx_streamer.enable),
                self.eth_tx_streamer_no_priming.eq(self.header.tx.header_enable),
                eth_tx_marker.sink.data.eq(self.eth_tx_streamer.source.data),
                eth_tx_marker.sink.last.eq(self.eth_tx_streamer.source.last),
                eth_tx_marker.sink.valid.eq(
                    self.eth_tx_streamer.source.valid & self.eth_tx_streamer_started & self.eth_tx_streamer.enable),
                self.eth_tx_streamer.source.ready.eq(
                    (eth_tx_marker.sink.ready & self.eth_tx_streamer_started) |
                    ~self.eth_tx_streamer.enable),
                eth_tx_marker.source.connect(self.crossbar.mux.sink1, omit={"last"}),
                If(self.crossbar.mux.sel == 1,
                    # Host writes whole buffers from the TX enable: align the TX Header FSM on it.
                    self.header.tx.reset.eq(~self.eth_tx_streamer.enable),
                    # TX header enabled: frames wait in the timed-TX gate, no FIFO priming after it.
                    self.ad9361.tx_fifo_no_priming.eq(self.header.tx.header_enable),
                ),
            ]
        if with_sata:
            self.comb += self.sata_tx_streamer.source.connect(self.crossbar.mux.sink2, omit={"error"})
        if with_usb3:
            self.comb += [
                self.usb3.source.connect(self.crossbar.mux.sink3),
                If(self.crossbar.mux.sel == crossbar_usb3_port,
                    # Host writes whole frames from the TX enable: align the TX Header FSM on it.
                    self.header.tx.reset.eq(~self.usb3._control.fields.tx_enable)
                ),
                # TX header enabled: frames wait in the timed-TX gate, no FIFO priming after it.
                self.usb3.tx_framed.eq(self.header.tx.header_enable),
                self.ad9361.tx_fifo_no_priming.eq(self.header.tx.header_enable &
                    (self.crossbar.mux.sel == crossbar_usb3_port)),
            ]
        self.comb += self.crossbar.mux.source.connect(self.header.tx.sink)

        # RX: Header -> Crossbar -> Comms.
        # --------------------------------
        if with_sata:
            # Keep the normal host RX path active while optionally duplicating
            # each accepted word into the SATA recorder.  The small mux also
            # preserves the original exclusive RX->SATA routing mode.
            self.sata_rx_tap = SATAStreamTap(dma_layout(64))
            self.sata_rx_mux = stream.Multiplexer(dma_layout(64), n=2)
            sata_tap_active = Signal()
            self.comb += [
                sata_tap_active.eq(
                    self.sata_rx_streamer.tap.storage &
                    (self.crossbar.demux.sel != crossbar_sata_port)
                ),
                self.header.rx.source.connect(self.sata_rx_tap.sink),
                self.sata_rx_tap.source.connect(self.crossbar.demux.sink),
                self.crossbar.demux.source2.connect(self.sata_rx_mux.sink0),
                self.sata_rx_tap.tap.connect(self.sata_rx_mux.sink1),
                self.sata_rx_mux.sel.eq(sata_tap_active),
                self.sata_rx_mux.source.connect(self.sata_rx_streamer.sink, omit={"error"}),
                self.sata_rx_tap.enable.eq(sata_tap_active),
            ]
        else:
            self.comb += self.header.rx.source.connect(self.crossbar.demux.sink)
        if with_pcie:
            self.comb += [
                self.crossbar.demux.source0.connect(self.pcie_dma0.sink),
                If(self.crossbar.demux.sel == 0,
                    # Same as the TX Header FSM above: gating on the Writer enable aligns the
                    # inserted headers with the first DMA buffer on every Writer start (frames are
                    # exactly one buffer long, so a phase slip at start would persist for the
                    # whole run).
                    self.header.rx.reset.eq(~self.pcie_dma0.synchronizer.synced | ~self.pcie_dma0.writer.enable),
                    # Same for the BFP8 blocks: the first DMA buffer starts with a block header.
                    self.ad9361.rx_bitmode.reset.eq(~self.pcie_dma0.synchronizer.synced | ~self.pcie_dma0.writer.enable),
                )
            ]
        if with_eth:
            if with_eth_vrt:
                self.comb += [
                    self.crossbar.demux.source1.connect(self.eth_rx_demux.sink, omit={"error"}),
                    self.eth_rx_demux.source1.connect(self.eth_rx_streamer.sink),
                ]
            else:
                self.comb += self.crossbar.demux.source1.connect(self.eth_rx_streamer.sink)
            # Raw UDP stream disabled: the RX Header in reset drains the stream, with the old
            # samples of the RFIC RX FIFO, and the first frame sent to the host starts with a
            # header.
            eth_rx_raw = (self.eth_rx_mode.fields.sel == 1) if with_eth_vrt else 1
            self.comb += If((self.crossbar.demux.sel == 1) & eth_rx_raw,
                self.header.rx.reset.eq(~self.eth_rx_streamer.enable)
            )
        if with_usb3:
            self.comb += [
                self.crossbar.demux.source3.connect(self.usb3.sink),
                If(self.crossbar.demux.sel == crossbar_usb3_port,
                    # First frame sent to the host starts with a header: align the RX Header FSM
                    # on the RX enable.
                    self.header.rx.reset.eq(~self.usb3.rx_streamer.enable)
                )
            ]
        # Leds -------------------------------------------------------------------------------------

        led_pad = platform.request("user_led")
        self.leds = StatusLed(sys_clk_freq=sys_clk_freq)

        led_tx_activity = Signal()
        led_rx_activity = Signal()
        self.comb += [
            led_tx_activity.eq((self.pcie_dma0.source.valid & self.pcie_dma0.source.ready if with_pcie else 0) |
                               (self.eth_tx_streamer.source.valid & self.eth_tx_streamer.source.ready if with_eth else 0) |
                               (self.sata_tx_streamer.source.valid & self.sata_tx_streamer.source.ready if with_sata else 0) |
                               (self.usb3.source.valid & self.usb3.source.ready if with_usb3 else 0)),
            led_rx_activity.eq((self.pcie_dma0.sink.valid & self.pcie_dma0.sink.ready if with_pcie else 0) |
                               (self.eth_rx_streamer.sink.valid & self.eth_rx_streamer.sink.ready if with_eth else 0) |
                               (self.sata_rx_streamer.sink.valid & self.sata_rx_streamer.sink.ready if with_sata else 0) |
                               (self.usb3.sink.valid & self.usb3.sink.ready & self.usb3.rx_streamer.enable if with_usb3 else 0)),
        ]

        self.comb += [
            self.leds.time_running.eq( self.time_gen.enable),
            self.leds.time_valid.eq(   self.time_gen.time != 0),
            self.leds.pcie_present.eq( int(with_pcie)),
            self.leds.pcie_link_up.eq( self.pcie_phy._link_status.fields.status if with_pcie else 0),
            self.leds.dma_synced.eq(   self.pcie_dma0.synchronizer.synced if with_pcie else 0),
            self.leds.eth_present.eq(  int(with_eth)),
            self.leds.eth_link_up.eq(  self.eth_phy.link_up if with_eth else 0),
            self.leds.tx_activity.eq(  led_tx_activity),
            self.leds.rx_activity.eq(  led_rx_activity),
            self.leds.pps_pulse.eq(    self.pps_gen.pps_pulse),
            led_pad.eq(                self.leds.output),
        ]

        # GPIO -------------------------------------------------------------------------------------

        if with_gpio:
            self.gpio = GPIO(
                rx_packer   = self.ad9361.gpio_rx_packer,
                tx_unpacker = self.ad9361.gpio_tx_unpacker,
            )
            self.gpio.connect_to_pads(pads=platform.request("gpios")) # TP1-2.

        # White Rabbit -----------------------------------------------------------------------------

        if with_white_rabbit:
            if wr_firmware is None:
                raise ValueError("White Rabbit enabled but no WR firmware provided. Use --wr-firmware or --wr-nic-dir.")
            wr_firmware = os.path.abspath(wr_firmware)

            # Ensure local/sibling litex_wr_nic checkout is importable in CI and local runs.
            if wr_nic_dir is not None:
                wr_import_paths = [os.path.abspath(wr_nic_dir), os.path.abspath(os.path.dirname(wr_nic_dir))]
                for path in wr_import_paths:
                    if path not in sys.path:
                        sys.path.insert(0, path)

            from litex_wr_nic.gateware.uart import (
                UARTPads, UARTShared, WR_UART_CROSSOVER_MODE, WR_UART_MANUAL_MODE,
            )
            from litex_wr_nic.gateware.wr_core   import add_white_rabbit
            from litex_wr_nic.gateware.wr_clock  import WRMMCMBackend
            from litex_wr_nic.gateware.wr_memory import add_wr_cpu_memory

            if wr_cpu_memory not in ("private", "integrated"):
                raise ValueError("M2SDR WR CPU memory must be private or integrated.")
            if wr_cpu_boot not in ("embedded", "host"):
                raise ValueError("M2SDR WR CPU boot must be embedded or host.")

            # IOs.
            # ----

            _sfp_i2c_io = [
                ("sfp_i2c", 0,
                    Subsignal("sda",  Pins("M2:SMB_DAT")),
                    Subsignal("scl",  Pins("M2:SMB_CLK")),
                    IOStandard("LVCMOS33"),
                ),
            ]
            platform.add_extension(_sfp_i2c_io)

            # UART.
            # -----

            # M2SDR exposes the WR console over CSRs. Keep the unused physical
            # RX idle and use the shared console's buffered crossover path.
            wr_uart_pads = UARTPads()
            self.comb += wr_uart_pads.rx.eq(1)
            self.uart = UARTShared(wr_uart_pads, sys_clk_freq,
                default_sel  = WR_UART_CROSSOVER_MODE,
                default_mode = WR_UART_MANUAL_MODE,
            )

            # CPU Memory / Boot.
            # ------------------
            wr_memory = add_wr_cpu_memory(self,
                cpu_type = wr_cpu_type,
                memory   = wr_cpu_memory,
                boot     = wr_cpu_boot,
                firmware = os.path.splitext(wr_firmware)[0] + ".bin",
            )

            # Core Instance.
            # --------------
            sfp_i2c_pads = platform.request("sfp_i2c")
            wr = add_white_rabbit(self,
                # CPU.
                cpu_firmware    = wr_firmware,
                cpu_type        = wr_cpu_type,
                cpu_variant     = wr_cpu_variant,
                **wr_memory,

                # Board name.
                board_name      = "SAWR",

                # Main/DMTD PLL.
                dac_bits        = wr_dac_bits,

                # SFP.
                sfp_pads        = platform.request("sfp", wr_sfp),
                sfp_i2c_pads    = sfp_i2c_pads,
                sfp_tx_polarity = 0, # Inverted on M2SDR and Acorn Baseboard Mini.
                sfp_rx_polarity = 1, # Inverted on M2SDR.

                # QPLL.
                qpll            = self.qpll,
                with_ext_clk    = False,

                # Serial.
                serial_pads     = self.uart.shared_pads,

                # Wishbone Slave.
                wb_slave_region = SoCRegion(origin=0x0004_0000, size=0x0004_0000, cached=False),
            )

            # Clk10M Generator.
            # -----------------
            self.syncout_pll = syncout_pll = S7MMCM(speedgrade=-2)
            self.comb += syncout_pll.reset.eq(ResetSignal("wr"))
            syncout_pll.register_clkin(ClockSignal("wr"), 62.5e6)
            syncout_pll.create_clkout(self.crg.cd_clk10, 10e6, margin=0, phase=0)

            # RefClk MMCM Phase Shift.
            # ------------------------
            self.refclk_mmcm_ps_gen = WRMMCMBackend(
                cd_psclk   = "clk200",
                cd_command = "wr_sys",
                width      = wr_dac_bits,
            )
            self.comb += [
                self.refclk_mmcm_ps_gen.command.data.eq(wr.dac_refclk_data),
                self.refclk_mmcm_ps_gen.command.load.eq(wr.dac_refclk_load),
                self.crg.refclk_mmcm.psen.eq(     self.refclk_mmcm_ps_gen.psen),
                self.crg.refclk_mmcm.psincdec.eq( self.refclk_mmcm_ps_gen.psincdec),
                self.refclk_mmcm_ps_gen.psdone.eq(self.crg.refclk_mmcm.psdone),
            ]

            # DMTD MMCM Phase Shift.
            # ----------------------
            self.dmtd_mmcm_ps_gen = WRMMCMBackend(
                cd_psclk   = "clk200",
                cd_command = "wr_sys",
                width      = wr_dac_bits,
            )
            self.comb += [
                self.dmtd_mmcm_ps_gen.command.data.eq(wr.dac_dmtd_data),
                self.dmtd_mmcm_ps_gen.command.load.eq(wr.dac_dmtd_load),
                self.crg.dmtd_mmcm.psen.eq(     self.dmtd_mmcm_ps_gen.psen),
                self.crg.dmtd_mmcm.psincdec.eq( self.dmtd_mmcm_ps_gen.psincdec),
                self.dmtd_mmcm_ps_gen.psdone.eq(self.crg.dmtd_mmcm.psdone),
            ]

            # Timings Constraints.
            # --------------------
            # Tuning commands cross an asynchronous FIFO into PSCLK. The
            # disciplined WR clock has no fixed phase relative to PSCLK.
            platform.add_false_path_constraints(self.crg.cd_clk200.clk, wr.cd_wr_sys.clk)
            platform.add_platform_command("set_property SEVERITY {{Warning}} [get_drc_checks REQP-123]")
            if wr_ext_clk10_port is not None:
                platform.add_platform_command(
                    f"create_clock -name {wr_ext_clk10_name} -period {wr_ext_clk10_period:.3f} [get_ports {wr_ext_clk10_port}]"
                )
            platform.add_platform_command("create_clock -name wr_txoutclk -period 16.000 [get_pins -hierarchical *gtpe2_i/TXOUTCLK]")
            platform.add_platform_command("create_clock -name wr_rxoutclk -period 16.000 [get_pins -hierarchical *gtpe2_i/RXOUTCLK]")
            platform.add_false_path_constraints(
                "wr_rxoutclk",
                "wr_txoutclk",
                # Resolve clocks from their nets rather than generated MMCM
                # names, which differ for single- and multi-output instances.
                self.crg.cd_clk_125m_gtp.clk,
                self.crg.cd_clk_62m5_dmtd.clk,
            )

        # Timing Constraints -----------------------------------------------------------------------
        # Explicit root/board clock constraints are handled in Platform.do_finalize().

        def add_guarded_async_clock_groups(clk0, clk1):
            clk0 = "{{" + clk0 + "}}"
            clk1 = "{{" + clk1 + "}}"
            platform.toolchain.pre_placement_commands += [
                f"set _clk0 [get_clocks -quiet {clk0}]",
                f"set _clk1 [get_clocks -quiet {clk1}]",
                "if {{[llength $_clk0] && [llength $_clk1]}} {{",
                "    set_clock_groups -asynchronous -group $_clk0 -group $_clk1",
                "}}",
            ]

        def add_guarded_false_path(clk0, clk1):
            clk0 = "{{" + clk0 + "}}"
            clk1 = "{{" + clk1 + "}}"
            platform.toolchain.pre_placement_commands += [
                f"set _clk0 [get_clocks -quiet {clk0}]",
                f"set _clk1 [get_clocks -quiet {clk1}]",
                "if {{[llength $_clk0] && [llength $_clk1]}} {{",
                "    set_false_path -from $_clk0 -to $_clk1",
                "}}",
            ]

        # JTAG TCK and Async Crossing to sys.
        if with_jtagbone:
            platform.add_period_constraint(self.jtagbone.phy.cd_jtag.clk, 1e9/20e6)
            add_guarded_async_clock_groups("*crg*clkout0*", "jtag_clk")

        # Async Crossings to External RF/PPS Clocks (CDC-only paths).
        for ext_clk in ["clk100", "si5351_clk0", "si5351_clk1", "sync_clk_in", "rfic_clk", "ad9361_rfic_rx_clk_p"]:
            add_guarded_async_clock_groups("*crg*clkout0*", ext_clk)

        # External Async Inputs (CDC/UART/reset/status paths only).
        platform.add_platform_command(
            "set_false_path -from [get_ports -quiet {{"
            "ad9361_rfic_stat* pcie_x1_baseboard_rst_n pcie_x1_m2_rst_n sync_clk_in"
            "}}]"
        )

        # Low-Speed Peripheral Return Inputs (SPI MISO/status, board timing intentionally not modeled).
        platform.add_platform_command(
            "set_false_path -from [get_ports -quiet {{"
            "ad9361_spi_miso flash_miso"
            "}}]"
        )

        # SI5351 10MHz clock select only feeds the external ssen_clkin DDR output, so a
        # non-dedicated BUFG cascade route is acceptable here.
        platform.add_platform_command(
            "set_property CLOCK_DEDICATED_ROUTE FALSE "
            "[get_nets -hierarchical -quiet {{*crg_s7mmcm_clkout_buf*}}]"
        )
        platform.add_platform_command(
            "set_property CLOCK_DEDICATED_ROUTE FALSE "
            "[get_nets -hierarchical -quiet {{clk10_clk}}]"
        )

        # Low-Speed Peripheral Control Outputs (registered/static outputs, no external timing budget modeled).
        platform.add_platform_command(
            "set_false_path -to [get_ports -quiet {{"
            "ad9361_rfic_ctrl* ad9361_rfic_en_agc ad9361_rfic_enable ad9361_rfic_rst_n ad9361_rfic_txnrx "
            "ad9361_spi_clk ad9361_spi_cs_n ad9361_spi_mosi "
            "flash_cs_n flash_mosi "
            "si5351_scl si5351_sda si5351_pwm"
            "}}]"
        )

        # ICAP / DNA utility domains (generated from sys_clk).
        self.icap.add_timing_constraints(platform, sys_clk_freq, self.crg.cd_sys.clk)
        self.dna.add_timing_constraints(platform, sys_clk_freq, self.crg.cd_sys.clk)

        # Internal clk200/clk10 utility domains only cross sys through explicit
        # CDC blocks: MMCM DPS handshakes, IDELAY helpers and the optional
        # PTP-to-clk10 monitor. Keep those crossings out of synchronous timing.
        if not with_white_rabbit:
            for cdc_clk in ["*crg*clkout1*", "*crg*s7mmcm*clkout*"]:
                add_guarded_false_path("*crg*clkout0*", cdc_clk)
                add_guarded_false_path(cdc_clk, "*crg*clkout0*")

        if with_pcie:
            add_s7_pcie_timing_constraints(platform, pcie_lanes=pcie_lanes)

        # Ethernet transceiver clocks.
        if with_eth:
            if eth_phy == "5000baser":
                # The BASE-R wrapper owns its transceiver clock constraints.
                self.eth_phy.add_timing_constraints(platform)
                platform.add_false_path_constraints(self.eth_phy.txoutclk, self.eth_phy.rxoutclk, self.crg.cd_sys.clk)
            # 1000BASE-X/2500BASE-X: constrained at the transceiver's output clocks by
            # add_ethernet_timing_constraints() (see add_shared_etherbone), so eth_tx/eth_rx and the
            # gearbox's half-rate clocks stay generated clocks of the PHY's PLLs/MMCMs.
            if eth_phy == "2500basex":
                # The two halves of the RX gearbox exchange state/data on each
                # 312.5MHz cycle. The named half-rate fabric net is optimized
                # away, so recover its generated clock from RXUSRCLK2 and bound
                # both directions to one full-rate period.
                rx_period = 1e9/self.eth_phy.rx_clk_freq
                platform.toolchain.pre_placement_commands += [
                    "set _eth_rx_half_clk [get_clocks -quiet -of_objects [get_pins -quiet -hier -filter {{REF_PIN_NAME == RXUSRCLK2}}]]",
                    "set _eth_rx_clk [get_clocks -quiet -of_objects [get_nets -quiet {{eth_rx_clk}}]]",
                    "if {{[llength $_eth_rx_half_clk] && [llength $_eth_rx_clk]}} {{",
                    f"    set_max_delay {rx_period} -datapath_only -from $_eth_rx_half_clk -to $_eth_rx_clk",
                    f"    set_max_delay {rx_period} -datapath_only -from $_eth_rx_clk -to $_eth_rx_half_clk",
                    "}}",
                ]

        # RFIC clock domain.
        platform.add_period_constraint(self.ad9361.cd_rfic.clk, 1e9/platform.rfic_clk_freq)

        # Oversampling (491.52 MHz rfic_clk) timing exceptions, owned by the RFIC core/PHY;
        # a no-op on the standard build.
        self.ad9361.add_timing_constraints(platform)

        # Clk Measurements -------------------------------------------------------------------------

        self.clk_measurement = MultiClkMeasurement(clks={
            "clk0" : ClockSignal("sys"),
            "clk1" : 0 if not with_pcie else ClockSignal("pcie"),
            "clk2" : si5351_clk0,
            "clk3" : self.ad9361.rfic_meas_clk,
            "clk4" : si5351_clk1,
            "clk5" : ClockSignal("clk10"),
        })

        # openXC7 ----------------------------------------------------------------------------------

        # Keep this call last in __init__ and the openXC7 code in its own method: Migen names
        # modules from the bytecode following their creation and falls back to the class name when
        # the attribute's index in this function's name table exceeds 255, so referencing new names
        # earlier in __init__ renames unrelated signals of the Vivado builds (ex: eth_tx_marker).
        if toolchain != "vivado":
            self.add_openxc7_support(sys_clk_freq,
                with_pcie       = with_pcie,
                pcie_ip_sources = pcie_ip_sources,
                with_usb3       = with_usb3)

    # openXC7 Support ------------------------------------------------------------------------------

    def add_openxc7_support(self, sys_clk_freq, with_pcie=False, pcie_ip_sources=None, with_usb3=False):
        platform = self.platform
        if with_pcie:
            # The pcie_s7 wrapper is a Vivado-generated IP (pcie_7x): without Vivado it cannot be
            # generated during the build, so reuse the plain Verilog sources a previous Vivado
            # build of the same PCIe configuration left in its .gen directory.
            if pcie_ip_sources is None:
                raise ValueError("PCIe with the openXC7 toolchain requires pcie_ip_sources (--pcie-ip-sources).")
            # The IP instantiates macros from Vivado's XPM/UNIMACRO libraries: use local replacements.
            platform.add_source_dir(os.path.join(os.path.dirname(os.path.abspath(__file__)),
                "litex_m2sdr", "gateware", "openxc7"))
            pcie_ip_files = [os.path.join(pcie_ip_sources, "synth", "pcie_s7.v")]
            pcie_ip_files += sorted(glob.glob(os.path.join(pcie_ip_sources, "source", "*.v")))
            for filename in pcie_ip_files:
                if not os.path.isfile(filename):
                    raise ValueError(f"PCIe IP source {filename} not found.")
                platform.add_source(filename)
            self.pcie_phy.external_hard_ip = True

    # RFIC Datapath Hook -----------------------------------------------------------------------------

    def add_rfic_datapath(self, rfic_sink, rfic_source, tx_source, rx_sink):
        """User extension hook for on-FPGA processing at the RFIC sample plane.

        Called once during ``__init__`` with the four stream Endpoints (``dma_layout`` at the
        build datapath width: 64-bit, or 128-bit with --with-rfic-oversampling,
        sys clock domain) surrounding the RFIC: the stream here carries raw I/Q sample words,
        with no DMA headers (RX timestamping/header insertion happens downstream in
        ``header.rx``, so processed samples are timestamped normally). Override in a subclass to
        insert custom processing without forking this file:

        - RX processing or lossless taps (channelizers, GNSS correlation, DSP offload):
          route ``rfic_source`` through the processing and connect its output to ``rx_sink``.
        - TX injection or full RX -> TX repeating: connect the processing output to
          ``rfic_sink`` instead of (or mixed with) ``tx_source``.
        - Side-band results to the host: the hook runs after the comms sections, so extra DMA
          channels (``pcie_dmas > 1`` / ``--pcie-dmas``) are available here as
          ``self.pcie_dma1``, ...

        Generic DSP building blocks (DDS/NCO, mixers, CIC, FIR, ...) for use here are being
        gathered in LiteDSP: https://github.com/enjoy-digital/litedsp.

        The default implementation is a transparent passthrough, so the stock design is
        unchanged. The host digital loopback (``txrx_loopback``) sits on the host side of this
        hook and keeps working on the unprocessed path. It loops the extra DMA channels back to
        the host: an unused channel would leave its buffering FIFO unwritten, which Vivado cannot
        synthesize.
        """
        self.comb += [
            tx_source.connect(rfic_sink),
            rfic_source.connect(rx_sink),
        ]
        n = 1
        while hasattr(self, f"pcie_dma{n}"):
            pcie_dma = getattr(self, f"pcie_dma{n}")
            self.comb += pcie_dma.source.connect(pcie_dma.sink)
            n += 1

    # SATA -----------------------------------------------------------------------------------------

    def _sata_dma_wishbone_bus(self, mode):
        return wishbone.Interface(
            data_width = self.bus.data_width,
            adr_width  = self.bus.get_address_width(standard="wishbone"),
            addressing = "word",
            mode       = mode,
        )

    def add_shared_etherbone(self, phy, ip_address, data_width=32,
        arp_entries=4, buffer_depth=16, with_igmp=False,
        igmp_groups=None, igmp_interval=10):
        """Add Etherbone with replies routed to each UDP client's source port.

        Mirrors LiteXSoC.add_etherbone with the frontend swapped for
        SharedLiteEthEtherbone; re-diff against upstream on LiteX bumps.
        """
        if data_width != 32:
            raise ValueError("Shared Etherbone currently requires a 32-bit datapath.")

        ethcore = LiteEthUDPIPCore(
            phy                  = phy,
            mac_address          = 0x10e2d5000000,
            ip_address           = ip_address,
            clk_freq             = self.clk_freq,
            arp_entries          = arp_entries,
            dw                   = data_width,
            with_ip_broadcast    = True,
            with_sys_datapath    = True,
            with_igmp            = with_igmp,
            igmp_groups          = igmp_groups,
            igmp_interval        = igmp_interval,
            interface            = "crossbar",
            endianness           = "big",
        )
        self.add_module(name="ethcore_etherbone", module=ethcore)

        etherbone = SharedLiteEthEtherbone(
            ethcore.udp,
            udp_port    = 1234,
            buffer_depth= buffer_depth,
            cd          = "sys",
        )
        self.add_module(name="etherbone", module=etherbone)
        self.bus.add_master(name="etherbone", master=etherbone.wishbone.bus)

        self.add_ethernet_timing_constraints(phy)

    def add_usb3(self, platform, sys_clk_freq, sfp=0, vid=USB3_VID, pid=USB3_PID, with_debug=False):
        """USB3 host interface on a baseboard SFP cage (USB3-PIPE, SFP-to-USB3 adapter): EP0
        Wishbone bridge (CSRs, litex_server --usb), Bulk IN/OUT RFIC sample streams (Crossbar
        port 3)."""
        self.usb3 = USB3(platform,
            sfp_pads     = platform.request("sfp", sfp),
            qpll_channel = self.qpll.get_channel("usb3"),
            refclk_freq  = 125e6,
            sys_clk      = self.crg.cd_sys.clk,
            sys_clk_freq = sys_clk_freq,
            pipe_clk     = getattr(getattr(self.crg, "cd_usb3", None), "clk", None),
            data_width   = 64,
            vid          = vid,
            pid          = pid,
            with_debug   = with_debug,
        )
        self.bus.add_master(name="usb3", master=self.usb3.bus)

    def add_sata(self, platform, sys_clk_freq, sata_gen=2, with_pcie=False, pcie_msis=None):
        if with_pcie and pcie_msis is None:
            raise ValueError("PCIe MSI map is required when SATA and PCIe are enabled.")

        # PHY.
        # ----
        self.sata_phy = LiteSATAPHY(platform.device,
            refclk     = ClockSignal("refclk_sata"),
            pads       = platform.request("sata"),
            gen        = {1: "gen1", 2: "gen2", 3: "gen3"}[sata_gen],
            clk_freq   = sys_clk_freq,
            data_width = 16,
            qpll       = self.qpll.get_channel("sata"),
        )

        # Core.
        # -----
        sata_clk_freqs = {
            1 :  75e6,
            2 : 150e6,
            3 : 300e6,
        }
        required_sys_clk = sata_clk_freqs[sata_gen] * 16 / self.bus.data_width
        if self.clk_freq < required_sys_clk:
            raise ValueError(
                "SATA Gen{} requires sys_clk_freq ({:.1f}MHz) >= {:.1f}MHz on a {}-bit bus.".format(
                    sata_gen, self.clk_freq/1e6, required_sys_clk/1e6, self.bus.data_width
                )
            )

        self.sata_core     = LiteSATACore(self.sata_phy)
        self.sata_crossbar = LiteSATACrossbar(self.sata_core)

        # Identify.
        # ---------
        self.sata_identify = LiteSATAIdentifyCSR(LiteSATAIdentify(self.sata_crossbar.get_port()))

        # DMA.
        # ----
        # With PCIe the SATA DMA masters reach host memory through the LitePCIe dma_bus;
        # otherwise they target the SoC bus (local staging buffer only).
        sata_dma_bus = self.dma_bus if with_pcie else self.bus

        sata_sector2mem_bus = self._sata_dma_wishbone_bus(mode="w")
        self.sata_sector2mem = M2SDRLiteSATASector2MemDMA(
            port       = self.sata_crossbar.get_port(),
            bus        = sata_sector2mem_bus,
            endianness = self.cpu.endianness,
        )
        sata_dma_bus.add_master(name="sata_sector2mem", master=sata_sector2mem_bus)

        sata_mem2sector_bus = self._sata_dma_wishbone_bus(mode="r")
        self.sata_mem2sector = M2SDRLiteSATAMem2SectorDMA(
            bus        = sata_mem2sector_bus,
            port       = self.sata_crossbar.get_port(),
            endianness = self.cpu.endianness,
        )
        sata_dma_bus.add_master(name="sata_mem2sector", master=sata_mem2sector_bus)
        # Write-ordering fence read-back (see M2SDRLiteSATASector2MemDMA).
        sata_dma_bus.add_master(name="sata_sector2mem_fence", master=self.sata_sector2mem.fence_bus)

        if with_pcie:
            self.comb += [
                pcie_msis["SATA_SECTOR2MEM"].eq(self.sata_sector2mem.irq),
                pcie_msis["SATA_MEM2SECTOR"].eq(self.sata_mem2sector.irq),
            ]

        # Host-accessible SATA DMA staging buffer.
        # ----------------------------------------
        self.sata_host_buffer = SATAHostBuffer(
            size          = SATA_HOST_BUFFER_SIZE,
            with_dma_port = with_pcie,
        )
        self.bus.add_slave(name="sata_host_buffer",
            slave  = self.sata_host_buffer.host_bus,
            region = SoCRegion(origin=SATA_HOST_BUFFER_BASE, size=SATA_HOST_BUFFER_SIZE, cached=False)
        )
        if with_pcie:
            self.sata_dma_mem = SATADMAMemoryRouter(
                local_bus    = self.sata_host_buffer.dma_bus,
                remote_bus   = self.pcie_slave.bus,
                local_origin = SATA_HOST_BUFFER_BASE,
                local_size   = SATA_HOST_BUFFER_SIZE,
            )
            self.dma_bus.add_slave(name="sata_dma_mem",
                slave  = self.sata_dma_mem.bus,
                region = SoCRegion(origin=0x00000000, size=2**32)
            )

        # Streamers.
        # ----------
        self.sata_rx_streamer = ResetInserter()(M2SDRLiteSATAStream2Sectors(port=self.sata_crossbar.get_port()))
        self.sata_tx_streamer = ResetInserter()(M2SDRLiteSATASectors2Stream(
            port         = self.sata_crossbar.get_port(),
            sys_clk_freq = sys_clk_freq,
        ))
        self.sata_streamer_control = CSRStorage(fields=[
            CSRField("rx_reset", size=1, offset=0, pulse=True,
                description="Pulse reset on the SATA Stream2Sectors streamer."),
            CSRField("tx_reset", size=1, offset=1, pulse=True,
                description="Pulse reset on the SATA Sectors2Stream streamer."),
        ], description="SATA streamer control.")
        self.comb += [
            self.sata_rx_streamer.reset.eq(self.sata_streamer_control.fields.rx_reset),
            self.sata_tx_streamer.reset.eq(self.sata_streamer_control.fields.tx_reset),
        ]

        # IRQs.
        # -----
        if with_pcie:
            self.comb += [
                pcie_msis["SATA_STREAM2SECT"].eq(self.sata_rx_streamer.irq),
                pcie_msis["SATA_SECT2STREAM"].eq(self.sata_tx_streamer.irq),
            ]

        # Timing constraints.
        # -------------------
        # Constrain the SATA TX/RX clocks (period in ns = 1e9/freq) and treat their crossings
        # with sys_clk as asynchronous (handled by CDC), so P&R does not try to meet them.
        self.platform.add_period_constraint(self.sata_phy.crg.cd_sata_tx.clk, 1e9/sata_clk_freqs[sata_gen])
        self.platform.add_period_constraint(self.sata_phy.crg.cd_sata_rx.clk, 1e9/sata_clk_freqs[sata_gen])
        self.platform.add_false_path_constraints(
            self.crg.cd_sys.clk,
            self.sata_phy.crg.cd_sata_tx.clk,
            self.sata_phy.crg.cd_sata_rx.clk,
        )

    # LiteScope Probes (Debug) ---------------------------------------------------------------------

    # PCIe.
    def add_pcie_probe(self, depth=4096):
        self.pcie_phy.add_ltssm_tracer()
        self.pcie_clk_count = Signal(16)
        self.sync.pclk += self.pcie_clk_count.eq(self.pcie_clk_count + 1)
        analyzer_signals = [
            # Rst.
            self.pcie_phy.pcie_rst_n,

            # Clk.
            self.pcie_phy.pcie_refclk,
            self.pcie_clk_count,

            # Link Status.
            self.pcie_phy._link_status.fields.rate,
            self.pcie_phy._link_status.fields.width,
            self.pcie_phy._link_status.fields.ltssm
        ]
        self.analyzer = LiteScopeAnalyzer(analyzer_signals,
            depth        = depth,
            clock_domain = "sys",
            register     = True,
            csr_csv      = "test/analyzer.csv"
        )

    def add_pcie_slave_probe(self, depth=4096):
        assert hasattr(self, "pcie_slave")
        analyzer_signals = [
            self.pcie_slave.bus,
        ]
        self.analyzer = LiteScopeAnalyzer(analyzer_signals,
            depth        = depth,
            clock_domain = "sys",
            register     = True,
            csr_csv      = "test/analyzer.csv"
        )

    def add_pcie_dma_probe(self, depth=1024):
        assert hasattr(self, "pcie_dma0")
        analyzer_signals = [
            self.pps_gen.pps,      # PPS.
            self.pcie_dma0.sink,   # RX.
            self.pcie_dma0.source, # TX.
            self.pcie_dma0.synchronizer.synced,
            self.header.rx.reset,
            self.header.tx.reset,
        ]
        self.analyzer = LiteScopeAnalyzer(analyzer_signals,
            depth        = depth,
            clock_domain = "sys",
            register     = True,
            csr_csv      = "test/analyzer.csv"
        )

    # Clocking.
    def add_si5351_i2c_probe(self, depth=4096):
        analyzer_signals = [
            # I2C SCL.
            self.si5351.i2c.phy.clkgen.scl_o,
            self.si5351.i2c.phy.clkgen.scl_oe,

            # I2C SDA.
            self.si5351.i2c.phy.sda_o,
            self.si5351.i2c.phy.sda_oe,
            self.si5351.i2c.phy.sda_i,

            # I2C Master.
            self.si5351.i2c.master.source,
            self.si5351.i2c.master.sink,

            # I2C Sequencer.
            self.si5351.sequencer.fsm,
            self.si5351.sequencer.done,
            self.si5351.sequencer.bus,
        ]
        self.analyzer = LiteScopeAnalyzer(analyzer_signals,
            depth        = depth,
            clock_domain = "sys",
            register     = True,
            csr_csv      = "test/analyzer.csv"
        )

    # Ethernet.
    def add_eth_phy_rx_probe(self, depth=4096):
        assert hasattr(self, "eth_phy")
        self.eth_phy_rx_symbol0 = Signal(10)
        self.eth_phy_rx_symbol1 = Signal(10)
        self.comb += [
            self.eth_phy_rx_symbol0.eq(self.eth_phy.gearbox.rx_data_half[0:10]),
            self.eth_phy_rx_symbol1.eq(self.eth_phy.gearbox.rx_data_half[10:20]),
        ]
        self.analyzer = LiteScopeAnalyzer([
            self.eth_phy_rx_symbol0,
            self.eth_phy_rx_symbol1,
        ],
            depth        = depth,
            clock_domain = "eth_rx_half",
            register     = True,
            csr_csv      = "test/analyzer.csv"
        )

    def add_eth_tx_probe(self, depth=1024):
        assert hasattr(self, "eth_tx_streamer")
        analyzer_signals = [
            self.eth_tx_streamer.sink,
        ]
        self.analyzer = LiteScopeAnalyzer(analyzer_signals,
            depth        = depth,
            clock_domain = "sys",
            register     = True,
            csr_csv      = "test/analyzer.csv"
        )

    def add_eth_tx_gate_probe(self, depth=8192):
        # Timed TX over Ethernet, from the TX FIFO to the RFIC: trigger on rfic_tx_underflow, with a
        # subsampling to span several frames (32: 2.6 ms at 100 MHz). The counters (low bits) keep
        # the events that a subsampled capture would miss.
        assert hasattr(self, "eth_tx_streamer")
        header = self.header.tx

        # Air-time of the frame at the gate minus the time of the gate (ns, 32-bit; an untimed
        # frame, timestamp 0, reads as minus the time).
        gate_slack = Signal((32, True))
        self.comb += gate_slack.eq(header.timestamp[:32] - header.gate_now[:32])

        # Counters.
        eth_datagrams     = Signal(8) # Datagrams into the TX FIFO.
        gate_frames       = Signal(8) # Frames through the gate.
        gate_late         = Signal(4) # Frames dropped late by the gate.
        gate_resyncs      = Signal(4) # Resyncs of the gate.
        eth_drops         = Signal(4) # Datagrams dropped, TX FIFO full.
        rfic_tx_events    = Signal(4) # TX underflows of the RFIC.
        rfic_tx_underflow = Signal()  # A TX underflow of the RFIC (pulse, trigger).
        tx_events         = self.ad9361.stream_counters.tx_underflow_events
        tx_events_d       = Signal(32)
        self.sync += [
            If(self.eth_tx_streamer.sink.valid & self.eth_tx_streamer.sink.ready & self.eth_tx_streamer.sink.last,
                eth_datagrams.eq(eth_datagrams + 1)
            ),
            If(header.fsm.ongoing("GATE"),
                gate_frames.eq(gate_frames + 1)
            ),
            tx_events_d.eq(tx_events),
        ]
        self.comb += [
            gate_late.eq(header.underflow),
            gate_resyncs.eq(header.resyncs),
            eth_drops.eq(self.eth_tx_dropper.drops),
            rfic_tx_events.eq(tx_events),
            rfic_tx_underflow.eq(tx_events != tx_events_d),
        ]

        # Levels of the FIFOs: TX FIFO of the Ethernet streamer, and FIFO of the RFIC (rfic domain,
        # resynchronized without a handshake: a level can tear, for debug only).
        eth_fifo_level  = Signal(16)
        rfic_fifo_level = Signal(16)
        self.comb += eth_fifo_level.eq(self.eth_tx_streamer.fifo.level)
        if hasattr(self.ad9361.tx_rfic_fifo, "level"):
            rfic_fifo_level_rfic = Signal(16)
            self.sync.rfic += rfic_fifo_level_rfic.eq(self.ad9361.tx_rfic_fifo.level)
            self.specials += MultiReg(rfic_fifo_level_rfic, rfic_fifo_level)

        analyzer_signals = [
            rfic_tx_underflow,
            rfic_tx_events,
            header.fsm,
            gate_slack,
            gate_frames,
            eth_datagrams,
            gate_late,
            gate_resyncs,
            eth_drops,
            eth_fifo_level,
            rfic_fifo_level,
            header.sink.valid,
            header.sink.ready,
            header.sink.first,
            header.source.valid,
            header.source.ready,
        ]
        self.analyzer = LiteScopeAnalyzer(analyzer_signals,
            depth        = depth,
            clock_domain = "sys",
            register     = True,
            csr_csv      = "test/analyzer.csv"
        )

    # RFIC.
    def add_ad9361_spi_probe(self, depth=4096):
        analyzer_signals = [self.platform.lookup_request("ad9361_spi")]
        self.analyzer = LiteScopeAnalyzer(analyzer_signals,
            depth        = depth,
            clock_domain = "sys",
            register     = True,
            csr_csv      = "test/analyzer.csv"
        )

    def add_ad9361_data_probe(self, depth=4096):
        analyzer_signals = [
            self.ad9361.phy.sink,   # TX.
            self.ad9361.phy.source, # RX.
            self.ad9361.prbs_rx.fields.synced,
        ]
        self.analyzer = LiteScopeAnalyzer(analyzer_signals,
            depth        = depth,
            clock_domain = "rfic",
            register     = True,
            csr_csv      = "test/analyzer.csv"
        )

# Build --------------------------------------------------------------------------------------------

def main():
    parser = argparse.ArgumentParser(description="LiteX SoC on LiteX-M2SDR.", formatter_class=argparse.ArgumentDefaultsHelpFormatter)
    # Build/Load/Utilities.
    parser.add_argument("--variant",          default="m2",              help="Design variant.", choices=["m2", "baseboard", "rpi5hat"])
    parser.add_argument("--toolchain",        default="vivado",          help="FPGA toolchain (openxc7: experimental, build-only).", choices=["vivado", "openxc7"])
    parser.add_argument("--nextpnr-seed",     default=1, type=int,       help="nextpnr seed (--toolchain=openxc7).")
    parser.add_argument("--sys-clk-freq",     default=None, type=float,  help="System clock frequency in Hz (default: 100MHz with Ethernet, 125MHz otherwise).")
    parser.add_argument("--reset",            action="store_true",       help="Reset the device.")
    parser.add_argument("--build",            action="store_true",       help="Build bitstream.")
    parser.add_argument("--load",             action="store_true",       help="Load bitstream.")
    parser.add_argument("--flash",            action="store_true",       help="Flash bitstream.")
    parser.add_argument("--flash-multiboot",  action="store_true",       help="Flash multiboot bitstreams.")
    parser.add_argument("--rescan",           action="store_true",       help="Execute PCIe Rescan while Loading/Flashing.")
    parser.add_argument("--driver",           action="store_true",       help="Generate PCIe driver from LitePCIe (override local version).")
    parser.add_argument("--without-jtagbone", action="store_true",       help="Disable JTAGBone support.")

    # RFIC parameters.
    parser.add_argument("--with-rfic-oversampling", action="store_true", help="Double the RFIC clock to enable the oversampling mode.")

    # PCIe parameters.
    parser.add_argument("--with-pcie",       action="store_true", help="Enable PCIe Communication.")
    parser.add_argument("--with-pcie-ptm",   action="store_true", help="Enable PCIe PTM.")
    parser.add_argument("--with-pcie-reset-workaround", action="store_true", help="Toggle PCIe reset periodically until link-up.")
    parser.add_argument("--pcie-gen",        default=2, type=int, help="PCIe Generation.", choices=[1, 2])
    parser.add_argument("--pcie-lanes",      default=1, type=int, help="PCIe Lanes.", choices=[1, 2, 4])
    parser.add_argument("--pcie-dmas",       default=1, type=int, help="Number of PCIe DMA channels (subclasses may use >1 for side-band streams).")
    parser.add_argument("--pcie-ip-sources", default=None,        help="Vivado-generated pcie_s7 IP directory (with synth/ and source/), required for PCIe with --toolchain=openxc7.")

    # Ethernet parameters.
    parser.add_argument("--with-eth",        action="store_true",     help="Enable Ethernet Communication.")
    parser.add_argument("--eth-sfp",         default=0, type=int,     help="Ethernet SFP.", choices=[0, 1])
    parser.add_argument("--eth-phy",         default="1000basex",     help="Ethernet PHY.", choices=["1000basex", "2500basex", "5000baser"])
    parser.add_argument("--eth-local-ip",    default="192.168.1.50",  help="Ethernet/Etherbone IP address.")
    parser.add_argument("--eth-udp-port",    default=2345, type=int,  help="Ethernet Remote port.")
    parser.add_argument("--with-eth-ptp",    action="store_true",     help="Enable LiteEth PTP and discipline the board time generator from it.")
    parser.add_argument("--eth-ptp-p2p",     action="store_true",     help="Use PTP peer-to-peer delay mode instead of end-to-end.")
    parser.add_argument("--eth-ptp-no-igmp", action="store_true",     help="Disable PTP multicast IGMP reports.")
    parser.add_argument("--eth-ptp-igmp-interval", default=2.0, type=float, help="PTP multicast IGMP report interval in seconds.")
    parser.add_argument("--with-eth-ptp-rfic-clock", action="store_true", help="Add optional PTP discipline for the FPGA 10MHz clock feeding SI5351C/AD9361 reference mode.")
    parser.add_argument("--with-eth-vrt",    action="store_true",     help="Enable Ethernet RX VRT UDP streamer path.")
    parser.add_argument("--vrt-dst-ip",      default="239.168.1.100", help="VRT destination IP address (when --with-eth-vrt).")
    parser.add_argument("--vrt-dst-port",    default=4991, type=int,  help="VRT destination UDP port (when --with-eth-vrt).")

    # SATA parameters.
    parser.add_argument("--with-sata",       action="store_true", help="Enable SATA Storage.")
    parser.add_argument("--sata-gen",        default=2, type=int, help="SATA Generation (Gen3 requires --sys-clk-freq >= 150e6).", choices=[1, 2, 3])

    # USB3 parameters.
    parser.add_argument("--with-usb3",       action="store_true",                 help="Enable USB3 Communication (SFP-to-USB3 adapter, baseboard).")
    parser.add_argument("--usb3-sfp",        default=0, type=int,                 help="USB3 SFP.", choices=[0, 1])
    parser.add_argument("--usb3-vid",        default=USB3_VID, type=lambda x: int(x, 0), help="USB3 Vendor ID.")
    parser.add_argument("--usb3-pid",        default=USB3_PID, type=lambda x: int(x, 0), help="USB3 Product ID.")
    parser.add_argument("--with-usb3-debug", action="store_true",                 help="Enable USB3 PHY debug CSRs (LTSSM, SerDes counters).")

    # GPIO parameters.
    parser.add_argument("--with-gpio",       action="store_true",     help="Enable GPIO support.")
    parser.add_argument("--pps-input", default="m2", choices=["m2", "tp1", "tp2"],
        help="PPS input pin (M.2 PPS_IN, TP1, or TP2).")

    # White Rabbit parameters.
    parser.add_argument("--with-white-rabbit",   action="store_true",                        help="Enable White-Rabbit Support.")
    parser.add_argument("--wr-sfp",              default=None, type=int,                     help="White Rabbit SFP (default: auto-select first available).", choices=[0, 1])
    parser.add_argument("--wr-dac-bits",         default=16, type=int,                       help="White Rabbit MMCM phase-shift control word width (in bits).")
    parser.add_argument("--wr-nic-dir",          default=os.environ.get("LITEX_WR_NIC_DIR"), help="Path to litex_wr_nic checkout (or set LITEX_WR_NIC_DIR).")
    parser.add_argument("--wr-firmware",         default=None,                               help="Path to WR firmware BRAM image (e.g. .../firmware/spec_a7_wrc.bram).")
    parser.add_argument("--wr-firmware-target",  default="acorn",                            help="WR firmware build target passed to build.py (when --build).")
    parser.add_argument("--wr-cpu-type",         default="urv",                              help="WR CPU implementation.", choices=["urv", "vexriscv"])
    parser.add_argument("--wr-cpu-variant",      default=None,                               help="LiteX WR CPU variant (VexRiscv only).", choices=["lite"])
    parser.add_argument("--wr-cpu-memory",       default="private",                          help="WR CPU memory.", choices=["private", "integrated"])
    parser.add_argument("--wr-cpu-boot",         default="embedded",                         help="WR firmware source (host requires integrated RAM).", choices=["embedded", "host"])
    parser.add_argument("--wr-status",           action="store_true",                        help="Print resolved WR environment status.")
    parser.add_argument("--wr-ext-clk10-port",   default=None,                               help="Vivado port for external 10MHz clock constraint (e.g. clk10m_in).")
    parser.add_argument("--wr-ext-clk10-period", default=100.0, type=float,                  help="External 10MHz clock period in ns for constraint.")
    parser.add_argument("--wr-ext-clk10-name",   default="wr_ext_clk10",                     help="External 10MHz clock name for constraint.")

    # Litescope Analyzer Probes.
    probeopts = parser.add_mutually_exclusive_group()
    probeopts.add_argument("--with-pcie-probe",        action="store_true", help="Enable PCIe Probe.")
    probeopts.add_argument("--with-pcie-dma-probe",    action="store_true", help="Enable PCIe DMA Probe.")
    probeopts.add_argument("--with-si5351-i2c-probe",  action="store_true", help="Enable SI5351 I2C Probe.")
    probeopts.add_argument("--with-eth-phy-rx-probe",  action="store_true", help="Enable raw Ethernet PHY RX Probe.")
    probeopts.add_argument("--with-eth-tx-probe",      action="store_true", help="Enable Ethernet Tx Probe.")
    probeopts.add_argument("--with-eth-tx-gate-probe", action="store_true", help="Enable Ethernet TX timed-gate Probe (FIFOs, gate, RFIC underflows).")
    probeopts.add_argument("--with-ad9361-spi-probe",  action="store_true", help="Enable AD9361 SPI Probe.")
    probeopts.add_argument("--with-ad9361-data-probe", action="store_true", help="Enable AD9361 Data Probe.")

    args = parser.parse_args()

    # The openXC7 flow is experimental and build-only: it produces no .bin/multiboot images and its
    # timing analysis is not a sign-off, so its bitstreams must not be written to the SPI Flash.
    if (args.toolchain != "vivado") and (args.flash or args.flash_multiboot):
        parser.error(f"--flash/--flash-multiboot are not supported with --toolchain={args.toolchain}.")

    this_dir = os.path.dirname(os.path.abspath(__file__))

    wr_env = {
        "wr_nic_dir"     : args.wr_nic_dir,
        "wr_firmware"    : args.wr_firmware,
        "wr_sfp"         : args.wr_sfp,
        "available_sfps" : [],
        "wr_cores_state" : None,
    }
    if args.with_white_rabbit or args.wr_status:
        prepare_wr_environment = _load_prepare_wr_environment(this_dir, args.wr_nic_dir)
        wr_env = prepare_wr_environment(
            root_dir           = this_dir,
            variant            = args.variant,
            baseboard_io       = _io_baseboard,
            with_white_rabbit  = args.with_white_rabbit,
            wr_sfp             = args.wr_sfp,
            wr_nic_dir         = args.wr_nic_dir,
            wr_firmware        = args.wr_firmware,
            wr_firmware_target = args.wr_firmware_target,
            wr_cpu_type        = args.wr_cpu_type,
            wr_cpu_variant     = args.wr_cpu_variant,
            wr_cpu_memory      = args.wr_cpu_memory,
            build              = args.build,
            status             = args.wr_status,
        )
    wr_firmware = wr_env["wr_firmware"]
    wr_sfp      = wr_env["wr_sfp"]

    if args.wr_status and not args.with_white_rabbit:
        return

    default_sys_clk_freq = 125e6 if (args.with_eth and args.eth_phy == "2500basex") else (100e6 if args.with_eth else 125e6)
    if args.sys_clk_freq is None:
        args.sys_clk_freq = default_sys_clk_freq

    # Build SoC.
    soc = BaseSoC(
        # Generic.
        variant       = args.variant,
        toolchain     = args.toolchain,
        sys_clk_freq  = int(args.sys_clk_freq),

        # RFIC.
        with_rfic_oversampling = args.with_rfic_oversampling,

        # PCIe.
        with_pcie     = args.with_pcie,
        with_pcie_ptm = args.with_pcie_ptm,
        with_pcie_reset_workaround = args.with_pcie_reset_workaround,
        pcie_gen      = args.pcie_gen,
        pcie_lanes    = args.pcie_lanes,
        pcie_dmas     = args.pcie_dmas,
        pcie_ip_sources = args.pcie_ip_sources,

        # Ethernet.
        with_eth      = args.with_eth,
        eth_sfp       = args.eth_sfp,
        eth_phy       = args.eth_phy,
        eth_local_ip  = args.eth_local_ip,
        eth_udp_port  = args.eth_udp_port,
        with_eth_ptp  = args.with_eth_ptp,
        eth_ptp_p2p   = args.eth_ptp_p2p,
        eth_ptp_igmp  = not args.eth_ptp_no_igmp,
        eth_ptp_igmp_interval = args.eth_ptp_igmp_interval,
        with_eth_ptp_rfic_clock = args.with_eth_ptp_rfic_clock,
        with_eth_vrt  = args.with_eth_vrt,
        vrt_dst_ip    = args.vrt_dst_ip,
        vrt_dst_port  = args.vrt_dst_port,

        # SATA.
        with_sata     = args.with_sata,
        sata_gen      = args.sata_gen,

        # USB3.
        with_usb3       = args.with_usb3,
        usb3_sfp        = args.usb3_sfp,
        usb3_vid        = args.usb3_vid,
        usb3_pid        = args.usb3_pid,
        with_usb3_debug = args.with_usb3_debug,

        # GPIOs.
        with_gpio     = args.with_gpio,
        pps_input     = args.pps_input,
        with_jtagbone = not args.without_jtagbone,

        # White Rabbit.
        with_white_rabbit  = args.with_white_rabbit,
        wr_sfp             = wr_sfp,
        wr_dac_bits        = args.wr_dac_bits,
        wr_firmware        = wr_firmware,
        wr_nic_dir         = wr_env["wr_nic_dir"],
        wr_cpu_type        = args.wr_cpu_type,
        wr_cpu_variant     = args.wr_cpu_variant,
        wr_cpu_memory      = args.wr_cpu_memory,
        wr_cpu_boot        = args.wr_cpu_boot,
        wr_ext_clk10_port   = args.wr_ext_clk10_port,
        wr_ext_clk10_period = args.wr_ext_clk10_period,
        wr_ext_clk10_name   = args.wr_ext_clk10_name,
    )

    # LiteScope Analyzer Probes.
    if args.with_pcie_probe:
        soc.add_pcie_probe()
    if args.with_pcie_dma_probe:
        soc.add_pcie_dma_probe()
    if args.with_si5351_i2c_probe:
        soc.add_si5351_i2c_probe()
    if args.with_eth_phy_rx_probe:
        soc.add_eth_phy_rx_probe()
    if args.with_eth_tx_probe:
        soc.add_eth_tx_probe()
    if args.with_eth_tx_gate_probe:
        soc.add_eth_tx_gate_probe()
    if args.with_ad9361_spi_probe:
        soc.add_ad9361_spi_probe()
    if args.with_ad9361_data_probe:
        soc.add_ad9361_data_probe()

    # Builder.
    def get_build_name():
        r = f"litex_m2sdr_{args.variant}"
        if int(args.sys_clk_freq) != int(default_sys_clk_freq):
            r += f"_sysclk_{int(args.sys_clk_freq)}"
        if args.with_pcie:
            r += f"_pcie_x{args.pcie_lanes}"
        if args.with_eth:
            r += f"_eth"
            if args.eth_phy != "1000basex":
                r += f"_{args.eth_phy}"
            if args.with_eth_ptp:
                r += "_ptp"
                if args.with_eth_ptp_rfic_clock:
                    r += "_rfic_clock"
                if args.eth_ptp_p2p:
                    r += "_p2p"
                if args.eth_ptp_no_igmp:
                    r += "_no_igmp"
            if args.with_eth_vrt:
                r += "_vrt"
        if args.with_sata:
            r += f"_sata"
        if args.with_usb3:
            r += f"_usb3"
        if args.with_white_rabbit:
            r += f"_white_rabbit"
            if args.wr_cpu_type != "urv":
                r += f"_{args.wr_cpu_type}"
            if args.wr_cpu_variant is not None:
                r += f"_{args.wr_cpu_variant}"
            if args.wr_cpu_memory != "private":
                r += f"_{args.wr_cpu_memory}"
            if args.wr_cpu_boot != "embedded":
                r += f"_{args.wr_cpu_boot}"
        if args.with_rfic_oversampling:
            r += "_rfic_oversampling"
        if args.without_jtagbone:
            r += "_no_jtagbone"
        if args.toolchain != "vivado":
            r += f"_{args.toolchain}"
        return r

    builder = Builder(soc, output_dir=os.path.join("build", get_build_name()), csr_csv="scripts/csr.csv")
    # Timing-closure directives. The 125 MHz sys clock is this design's critical domain: direct
    # place and route for timing and run the post-place and post-route physical-optimization
    # passes so the PCIe variants meet timing at the stock clock. Implementation-stage directives
    # only -- steering synthesis/logic optimization degrades this design's sys-clock result. A
    # bitstream that misses timing must never be flashed: a marginal image mis-clocks the AD9361
    # and presents as a dead RFIC.
    build_kwargs = {}
    toolchain = getattr(getattr(soc, "platform", None), "toolchain", None)
    if toolchain is not None and "vivado_place_directive" in inspect.signature(toolchain.build).parameters:
        build_kwargs.update(
            vivado_place_directive               = "ExtraTimingOpt",
            vivado_post_place_phys_opt_directive = "AggressiveExplore",
            vivado_route_directive               = "AggressiveExplore",
            vivado_post_route_phys_opt_directive = "AggressiveExplore",
        )
    if args.toolchain == "openxc7":
        build_kwargs.update(seed=args.nextpnr_seed)
    builder.build(build_name=get_build_name(), run=args.build, **build_kwargs)

    # Generate LitePCIe Driver.
    generate_litepcie_software(soc, "litex_m2sdr/software", use_litepcie_software=args.driver)

    # Reset Device.
    if args.reset:
        prog = soc.platform.create_programmer()
        prog.reset()
    
    # Load Bitstream.
    if args.load:
        prog = soc.platform.create_programmer()
        prog.load_bitstream(os.path.join(builder.gateware_dir, soc.build_name + ".bit"))

    # Flash Bitstream.
    if args.flash:
        prog = soc.platform.create_programmer()
        prog.flash(0, os.path.join(builder.gateware_dir, soc.build_name + ".bin"))

    # Flash Multiboot Bitstreams.
    if args.flash_multiboot:
        prog = soc.platform.create_programmer()
        prog.flash(            0x0000_0000,  builder.get_bitstream_filename(mode="flash").replace(".bin", "_fallback.bin"),    verify=True)
        prog.flash(soc.platform.image_size,  builder.get_bitstream_filename(mode="flash").replace(".bin", "_operational.bin"), verify=True)

    # Rescan PCIe Bus.
    if args.rescan:
        subprocess.run("sudo sh -c 'cd litex_m2sdr/software && ./rescan.py'", shell=True)

if __name__ == "__main__":
    main()
