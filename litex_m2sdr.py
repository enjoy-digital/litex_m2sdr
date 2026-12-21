#!/usr/bin/env python3

#
# This file is part of LiteX-M2SDR.
#
# Copyright (c) 2024-2026 Enjoy-Digital <enjoy-digital.fr>
# SPDX-License-Identifier: BSD-2-Clause

"""LiteX-M2SDR build script: command line of the SoC of litex_m2sdr/soc.py."""

import os
import sys
import argparse
import subprocess

from litex.soc.integration.builder import *

from litex_m2sdr        import _io_baseboard
from litex_m2sdr.boards import BOARD_NAMES, get_board, load_board_module
from litex_m2sdr.soc    import *
from litex_m2sdr.soc    import BaseSoC, get_rfic_clk_freq, get_eth_phy_kwargs
from litex_m2sdr.gateware.dfx import DEFAULT_DFX_PBLOCK, validate_dfx_pblock, write_dfx_manifest

from litex_m2sdr.software import generate_litepcie_software

# Software directory of the package (generated headers, rescan), whatever the working directory.
import litex_m2sdr.software
SOFTWARE_DIR = os.path.dirname(os.path.abspath(litex_m2sdr.software.__file__))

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

# Build --------------------------------------------------------------------------------------------

def main():
    # Board modules: imported first, their boards are --board choices.
    board_parser = argparse.ArgumentParser(add_help=False, allow_abbrev=False)
    board_parser.add_argument("--board-module", action="append", default=[])
    for module in board_parser.parse_known_args()[0].board_module:
        load_board_module(module)

    parser = argparse.ArgumentParser(description="LiteX SoC on LiteX-M2SDR.", formatter_class=argparse.ArgumentDefaultsHelpFormatter)
    # Build/Load/Utilities.
    parser.add_argument("--board",            default="m2sdr",           help="Board.", choices=BOARD_NAMES)
    parser.add_argument("--board-module",     default=[], action="append", help="Python module (name or .py file) registering boards (register_board()), repeatable.")
    parser.add_argument("--variant",          default="m2",              help="Design variant (m2sdr board).", choices=["m2", "baseboard", "rpi5hat"])
    parser.add_argument("--revision",         default=None,              help="Board revision (registered boards).")
    parser.add_argument("--toolchain",        default=None,              help="FPGA toolchain (default: from the board, openxc7: experimental, build-only).", choices=["vivado", "openxc7", "trellis"])
    parser.add_argument("--nextpnr-seed",     default=1, type=int,       help="nextpnr seed (--toolchain=openxc7/trellis).")
    parser.add_argument("--sys-clk-freq",     default=None, type=float,  help="System clock frequency in Hz (default: 100MHz with Ethernet, 125MHz otherwise).")
    parser.add_argument("--reset",            action="store_true",       help="Reset the device.")
    parser.add_argument("--build",            action="store_true",       help="Build bitstream.")
    parser.add_argument("--load",             action="store_true",       help="Load bitstream.")
    parser.add_argument("--flash",            action="store_true",       help="Flash bitstream.")
    parser.add_argument("--flash-multiboot",  action="store_true",       help="Flash multiboot bitstreams.")
    parser.add_argument("--rescan",           action="store_true",       help="Execute PCIe Rescan while Loading/Flashing.")
    parser.add_argument("--driver",           action="store_true",       help="Generate PCIe driver from LitePCIe (override local version).")
    parser.add_argument("--output-dir",       default="build",           help="Base directory of the builds (one sub-directory per build).")
    parser.add_argument("--csr-csv",          default="scripts/csr.csv", help="CSR map (csv) of the build.")
    parser.add_argument("--software-dir",     default=SOFTWARE_DIR,      help="Software directory receiving the generated headers (kernel/csr.h, soc.h, mem.h).")
    parser.add_argument("--without-jtagbone", action="store_true",       help="Disable JTAGBone support.")

    # Dynamic Function eXchange parameters.
    parser.add_argument("--with-dfx", action="store_true",
        help="Build the RFIC-plane datapath (add_rfic_datapath) as a Vivado Dynamic Function eXchange partition.")
    parser.add_argument("--dfx-pblock", default=DEFAULT_DFX_PBLOCK, type=validate_dfx_pblock,
        help="SLICE range reserved for the RFIC datapath DFX partition (default: clock region X1Y1).")

    # RFIC parameters.
    parser.add_argument("--with-rfic-oversampling", action="store_true", help="Double the RFIC clock to enable the oversampling mode.")

    # PCIe parameters.
    parser.add_argument("--with-pcie",       action="store_true", help="Enable PCIe Communication.")
    parser.add_argument("--with-pcie-ptm",   action="store_true", help="Enable PCIe PTM.")
    parser.add_argument("--with-pcie-reset-workaround", action="store_true", help="Toggle PCIe reset periodically until link-up.")
    parser.add_argument("--pcie-gen",        default=None, type=int, help="PCIe Generation (default: from the board).", choices=[1, 2, 3, 4])
    parser.add_argument("--pcie-lanes",      default=None, type=int, help="PCIe Lanes (default: from the board).", choices=[1, 2, 4, 8])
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
    parser.add_argument("--with-eth-rdma",   action="store_true",     help="Enable Ethernet RDMA (RoCEv2) sample streams, next to the raw UDP ones.")
    parser.add_argument("--eth-rdma-mtu",    default=1024, type=int,  help="RDMA path MTU (payload bytes per packet).", choices=[256, 512, 1024])
    parser.add_argument("--eth-rdma-tx-mode", default="rc",           help="RDMA queue pair type of the TX stream of the host: rc (reliable, flow control) or uc.", choices=["rc", "uc"])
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

    # Board.
    board = get_board(args.board, variant=args.variant, revision=args.revision)
    if args.toolchain is None:
        args.toolchain = board.toolchains[0]
    if args.pcie_gen is None:
        args.pcie_gen = board.pcie_gens[0]
    if args.pcie_lanes is None:
        args.pcie_lanes = board.pcie_lanes[0]

    # The nextpnr flows are build-only (openXC7: experimental, without timing sign-off): they produce
    # no .bin/multiboot images, so their bitstreams must not be written to the SPI Flash.
    if (args.toolchain != "vivado") and (args.flash or args.flash_multiboot):
        parser.error(f"--flash/--flash-multiboot are not supported with --toolchain={args.toolchain}.")

    default_sys_clk_freq = 125e6 if (args.with_eth and args.eth_phy == "2500basex") else (100e6 if args.with_eth else 125e6)
    if board.sys_clk_freq is not None:
        default_sys_clk_freq = board.sys_clk_freq
    if args.sys_clk_freq is None:
        args.sys_clk_freq = default_sys_clk_freq

    # Build SoC.
    soc = BaseSoC(
        # Generic.
        board         = board,
        variant       = args.variant,
        toolchain     = args.toolchain,
        sys_clk_freq  = int(args.sys_clk_freq),

        # RFIC.
        with_rfic_oversampling = args.with_rfic_oversampling,
        with_dfx               = args.with_dfx,
        dfx_pblock             = args.dfx_pblock,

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
        with_eth_rdma    = args.with_eth_rdma,
        eth_rdma_mtu     = args.eth_rdma_mtu,
        eth_rdma_tx_mode = args.eth_rdma_tx_mode,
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
        r = board.build_name()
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
            if args.with_eth_rdma:
                r += "_rdma"
                if args.eth_rdma_tx_mode != "rc":
                    r += f"_{args.eth_rdma_tx_mode}"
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
        if args.with_dfx:
            r += "_dfx"
        if args.without_jtagbone:
            r += "_no_jtagbone"
        if args.toolchain != board.toolchains[0]:
            r += f"_{args.toolchain}"
        return r

    builder = Builder(soc, output_dir=os.path.join(args.output_dir, get_build_name()), csr_csv=args.csr_csv)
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
    if args.toolchain in ["openxc7", "trellis"]:
        build_kwargs.update(seed=args.nextpnr_seed)
    builder.build(build_name=get_build_name(), run=args.build, **build_kwargs)
    if args.with_dfx and args.build:
        write_dfx_manifest(builder.gateware_dir, get_build_name(), soc.dfx_ident, soc.platform.device, soc.dfx_data_width)

    # Generate LitePCIe Driver.
    generate_litepcie_software(soc, args.software_dir, use_litepcie_software=args.driver)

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
        subprocess.run(f"sudo sh -c 'cd {SOFTWARE_DIR} && ./rescan.py'", shell=True)

if __name__ == "__main__":
    main()
