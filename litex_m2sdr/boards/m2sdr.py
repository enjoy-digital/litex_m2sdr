#
# This file is part of LiteX-M2SDR.
#
# Copyright (c) 2024-2026 Enjoy-Digital <enjoy-digital.fr>
# SPDX-License-Identifier: BSD-2-Clause

"""LiteX-M2SDR board (M.2 2280, xc7a200t + AD9361), alone (m2) or in a carrier (baseboard, rpi5hat)."""

from migen import *

from litex.gen import *

from litex.soc.cores.clock     import *
from litex.soc.cores.gpio      import GPIOOut
from litex.soc.cores.spi_flash import S7SPIFlash

from litex_m2sdr import Platform, _io_baseboard, M2_PCIE_GT_LOCS

from litex_m2sdr.boards.base                import SDRBoard, BOARD_ID_M2SDR
from litex_m2sdr.gateware.si5351            import SI5351
from litex_m2sdr.gateware.clock_discipline  import MMCMPhaseDiscipline
from litex_m2sdr.gateware.time              import TimeGenerator
from litex_m2sdr.gateware.pps               import PPSInput
from litex_m2sdr.gateware.constraints       import add_guarded_async_clock_groups, add_guarded_false_path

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

# M2SDR Board -------------------------------------------------------------------------------------

class M2SDRBoard(SDRBoard):
    name       = "m2sdr"
    board_id   = BOARD_ID_M2SDR
    features   = {"pcie", "pcie_ptm", "eth", "sata", "usb3", "wr", "gpio", "pps_input", "rfic_oversampling"}
    pcie_lanes = [1, 2, 4]

    def __init__(self, variant="m2"):
        assert variant in ["m2", "baseboard", "rpi5hat"]
        SDRBoard.__init__(self)
        self.variant = variant

    def create_usb3(self, soc, platform, sys_clk_freq, **kwargs):
        if self.variant != "baseboard":
            raise ValueError("USB3 is only supported with --variant=baseboard (requires baseboard SFP resources).")
        return SDRBoard.create_usb3(self, soc, platform, sys_clk_freq, **kwargs)

    def ident(self):
        return f"LiteX-M2SDR SoC / {self.variant} variant"

    def build_name(self):
        return f"litex_m2sdr_{self.variant}"

    # Platform -------------------------------------------------------------------------------------

    def create_platform(self, toolchain="vivado"):
        platform = Platform(build_multiboot=True, toolchain=toolchain)
        if self.variant in ["baseboard", "rpi5hat"]:
            platform.add_extension(_io_baseboard)
        return platform

    # Clocking -------------------------------------------------------------------------------------

    def create_crg(self, soc, sys_clk_freq, **kwargs):
        return CRG(soc.platform, sys_clk_freq, **kwargs)

    def create_si5351(self, soc):
        # SI5351 Control.
        si5351_pads     = soc.platform.request("si5351")
        si5351_i2c_base = soc.get_csr_address("si5351")
        return SI5351(pads=si5351_pads, i2c_base=si5351_i2c_base)

    def create_clk10_discipline(self, soc, sys_clk_freq, with_white_rabbit=False):
        # Clk10 Phase Discipline (the White Rabbit core owns clk10 otherwise).
        if with_white_rabbit:
            return None
        return MMCMPhaseDiscipline(sys_clk_freq=sys_clk_freq, psclk_domain="clk200")

    def connect_clocking(self, soc):
        platform = soc.platform

        # SI5351 Sequencer.
        soc.bus.add_master(name="si5351", master=soc.si5351.sequencer.bus)

        # SI5351 ClkIn Ext/uFL.
        soc.comb += soc.si5351.clkin_ufl.eq(platform.request("sync_clk_in"))

        # SI5351 ClkIn/Out.
        self.si5351_clk0 = platform.request("si5351_clk0")
        self.si5351_clk1 = platform.request("si5351_clk1")

        # Clk10 Phase Discipline.
        if soc.clk10_discipline is not None:
            soc.comb += [
                soc.crg.clk10_mmcm.psen.eq(soc.clk10_discipline.psen),
                soc.crg.clk10_mmcm.psincdec.eq(soc.clk10_discipline.psincdec),
                soc.clk10_discipline.psdone.eq(soc.crg.clk10_mmcm.psdone),
            ]

    def create_time_generator(self, soc, sys_clk_freq):
        # Time on the SI5351 100MHz clock (crossed to sys, see connect_time_generator).
        return TimeGenerator(
            clk      = self.si5351_clk1,
            clk_freq = 100e6,
            with_csr = True,
        )

    def connect_time_generator(self, soc):
        soc.time_gen.add_cdc()

    # PPS / Flash ----------------------------------------------------------------------------------

    def create_pps_input(self, soc, pps_input):
        platform = soc.platform
        pps_pad  = platform.request("pps_in" if pps_input == "m2" else f"pps_in_{pps_input}")
        return PPSInput(pps_pad)

    def create_flash_cs_n(self, soc):
        return GPIOOut(soc.platform.request("flash_cs_n"))

    def create_flash(self, soc, sys_clk_freq):
        return S7SPIFlash(soc.platform.request("flash"), sys_clk_freq, 25e6)

    # PCIe -----------------------------------------------------------------------------------------

    def request_pcie_pads(self, platform, pcie_lanes):
        return platform.request(f"pcie_x{pcie_lanes}_{self.variant}")

    def add_pcie_gt_constraints(self, soc, pcie_lanes):
        if self.variant == "baseboard":
            soc.pcie_phy.add_gt_loc_constraints([M2_PCIE_GT_LOCS[3]], by_pipe_lane=False) # PERp3.
        if self.variant == "m2" and pcie_lanes > 1:
            # The PCIe IP's default lane-1 LOC silently wins in x2 builds, putting lane 1 on
            # M.2 lane 2 (B10/B6): the link can then only train x1.
            soc.pcie_phy.add_gt_loc_constraints(M2_PCIE_GT_LOCS[:pcie_lanes])

    # Constraints / Measurements -------------------------------------------------------------------

    def add_timing_constraints(self, soc, with_white_rabbit=False):
        platform = soc.platform

        # Async Crossings to External Board Clocks (CDC-only paths).
        for ext_clk in ["clk100", "si5351_clk0", "si5351_clk1", "sync_clk_in"]:
            add_guarded_async_clock_groups(platform, "*crg*clkout0*", ext_clk)

        # External Async Inputs (CDC/UART/reset/status paths only).
        platform.add_platform_command(
            "set_false_path -from [get_ports -quiet {{"
            "ad9361_rfic_stat* pcie_x1_baseboard_rst_n pcie_x1_m2_rst_n sync_clk_in"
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

        # Internal clk200/clk10 utility domains only cross sys through explicit
        # CDC blocks: MMCM DPS handshakes, IDELAY helpers and the optional
        # PTP-to-clk10 monitor. Keep those crossings out of synchronous timing.
        if not with_white_rabbit:
            for cdc_clk in ["*crg*clkout1*", "*crg*s7mmcm*clkout*"]:
                add_guarded_false_path(platform, "*crg*clkout0*", cdc_clk)
                add_guarded_false_path(platform, cdc_clk, "*crg*clkout0*")

    def measurement_clocks(self, soc):
        return {
            "clk2" : self.si5351_clk0,
            "clk4" : self.si5351_clk1,
            "clk5" : ClockSignal("clk10"),
        }
