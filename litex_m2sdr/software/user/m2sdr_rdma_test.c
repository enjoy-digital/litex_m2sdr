/* SPDX-License-Identifier: BSD-2-Clause
 *
 * M2SDR RDMA (RoCEv2) stream test.
 *
 * Bring-up and benchmark of the RDMA sample streams of an Ethernet board (gateware built with
 * --with-eth-rdma), from a host with an RDMA adapter (or Soft-RoCE) on the link to the board:
 *
 *   loopback : the host sends a counter through the TX stream; the stream loopback of the gateware
 *              returns it on the RX stream, where every word is checked. The RFIC is not used:
 *              the rate is the one of the link.
 *   rx       : receives the RX stream of the RFIC (configured before, with m2sdr_rf) and checks
 *              the frames of the RX header when it is enabled.
 *
 * This file is part of LiteX-M2SDR.
 *
 * Copyright (c) 2026 Enjoy-Digital <enjoy-digital.fr>
 */

#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <inttypes.h>
#include <unistd.h>
#include <getopt.h>
#include <signal.h>
#include <time.h>
#include <sys/resource.h>

#include "m2sdr.h"
#include "csr.h"
#include "liteeth_rdma.h"

/* Parameters */
/*------------*/

#define BOARD_QPN        0x000100
#define RX_PSN           0x000000
#define TX_PSN           0x000000
#define RX_BUFFER_SIZE   8192     /* A message of the board: one RX frame. */
#define TX_PRIMING_BYTES (128*1024) /* The TX FIFO of the board starts half full. */
#define HEADER_SYNC_WORD 0x5aa55aa55aa55aa5ULL

#if !defined(CSR_ETH_RDMA_CONTROL_ADDR)
#error "csr.h has no RDMA registers: regenerate it with scripts/gen_csr_superset.py --write."
#endif

static volatile sig_atomic_t g_stop;

static void on_signal(int sig)
{
    (void)sig;
    g_stop = 1;
}

static double now_s(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec*1e-9;
}

static double cpu_s(void)
{
    struct rusage ru;

    getrusage(RUSAGE_SELF, &ru);
    return ru.ru_utime.tv_sec + ru.ru_utime.tv_usec*1e-6 +
           ru.ru_stime.tv_sec + ru.ru_stime.tv_usec*1e-6;
}

/* Board */
/*-------*/

static uint32_t reg_read(struct m2sdr_dev *dev, uint32_t addr)
{
    uint32_t value = 0;

    if (m2sdr_reg_read(dev, addr, &value) != 0) {
        fprintf(stderr, "Register read failed (0x%" PRIx32 ").\n", addr);
        exit(1);
    }
    return value;
}

static void reg_write(struct m2sdr_dev *dev, uint32_t addr, uint32_t value)
{
    if (m2sdr_reg_write(dev, addr, value) != 0) {
        fprintf(stderr, "Register write failed (0x%" PRIx32 ").\n", addr);
        exit(1);
    }
}

struct board_counters {
    uint32_t tx_packets;    /* Packets sent by the board (RX stream). */
    uint32_t rx_packets;    /* Packets taken by the board (TX stream). */
    uint32_t rx_psn_errors;
    uint32_t rx_no_room;
    uint32_t mac_crc_errors;
};

static void board_counters_read(struct m2sdr_dev *dev, struct board_counters *c)
{
    c->tx_packets     = reg_read(dev, CSR_ETH_RDMA_TX_PACKETS_ADDR);
    c->rx_packets     = reg_read(dev, CSR_ETH_RDMA_RX_PACKETS_ADDR);
    c->rx_psn_errors  = reg_read(dev, CSR_ETH_RDMA_RX_PSN_ERRORS_ADDR);
    c->rx_no_room     = reg_read(dev, CSR_ETH_RDMA_RX_NO_ROOM_ADDR);
#ifdef CSR_ETH_TX_STATUS_MAC_CRC_ERRORS_ADDR
    c->mac_crc_errors = reg_read(dev, CSR_ETH_TX_STATUS_MAC_CRC_ERRORS_ADDR);
#else
    c->mac_crc_errors = 0;
#endif
}

static void board_stop(struct m2sdr_dev *dev)
{
    reg_write(dev, CSR_ETH_RDMA_CONTROL_ADDR, 0);
    reg_write(dev, CSR_ETH_TX_STREAMER_ENABLE_ADDR, 0);
    reg_write(dev, CSR_ETH_RX_STREAMER_ENABLE_ADDR, 0);
}

/* Gives the queue pairs of the host to the board and starts the streams. */
static void board_start(struct m2sdr_dev *dev, struct liteeth_rdma_ctrl *rx, struct liteeth_rdma_ctrl *tx)
{
    uint32_t control = 0;

    reg_write(dev, CSR_ETH_RDMA_IP_ADDRESS_ADDR, liteeth_rdma_local_ip(rx ? rx : tx));
    if (rx) {
        reg_write(dev, CSR_ETH_RDMA_TX_DEST_QP_ADDR, liteeth_rdma_rx_qpn(rx));
        reg_write(dev, CSR_ETH_RDMA_TX_PSN_ADDR,     RX_PSN);
        control |= 1 << CSR_ETH_RDMA_CONTROL_TX_ENABLE_OFFSET;
    }
    if (tx) {
        reg_write(dev, CSR_ETH_RDMA_RX_QP_ADDR,      BOARD_QPN);
        reg_write(dev, CSR_ETH_RDMA_RX_DEST_QP_ADDR, liteeth_rdma_tx_qpn(tx));
        reg_write(dev, CSR_ETH_RDMA_RX_PSN_ADDR,     TX_PSN);
        control |= 1 << CSR_ETH_RDMA_CONTROL_RX_ENABLE_OFFSET;
        /* The TX samples go through the TX FIFO of the UDP streamer. */
        reg_write(dev, CSR_ETH_TX_STREAMER_ENABLE_ADDR, 1);
    }
    reg_write(dev, CSR_ETH_RDMA_CONTROL_ADDR, control);
}

/* Report */
/*--------*/

static void report(const char *name, double seconds, double cpu, struct liteeth_rdma_ctrl *rdma,
                   const struct board_counters *c0, const struct board_counters *c1,
                   uint64_t checked_bytes, uint64_t errors, uint64_t gaps)
{
    printf("%s: %.2f s, host CPU %.0f %%\n", name, seconds, 100.0*cpu/seconds);
    printf("  TX: %" PRIu64 " buffers, %.2f MB/s, %" PRIu64 " errors\n",
        rdma->tx_buffers, rdma->tx_bytes/seconds/1e6, rdma->tx_errors);
    printf("  RX: %" PRIu64 " buffers, %.2f MB/s, %" PRIu64 " short, %" PRIu64 " errors\n",
        rdma->rx_buffers, rdma->rx_bytes/seconds/1e6, rdma->rx_short, rdma->rx_errors);
    printf("  Check: %" PRIu64 " bytes, %" PRIu64 " errors, %" PRIu64 " gaps\n",
        checked_bytes, errors, gaps);
    printf("  Board: %" PRIu32 " packets sent, %" PRIu32 " taken, %" PRIu32 " out of sequence, "
           "%" PRIu32 " no room, %" PRIu32 " MAC CRC errors\n",
        c1->tx_packets - c0->tx_packets, c1->rx_packets - c0->rx_packets,
        c1->rx_psn_errors - c0->rx_psn_errors, c1->rx_no_room - c0->rx_no_room,
        c1->mac_crc_errors - c0->mac_crc_errors);
}

/* Loopback */
/*----------*/

static int run_loopback(struct m2sdr_dev *dev, const char *ip, int reliable, unsigned mtu,
                        size_t tx_size, double seconds, double rate_mbps)
{
    struct liteeth_rdma_config cfg = {
        .remote_ip    = ip,
        .rx_enable    = 1,
        .tx_enable    = 1,
        .tx_reliable  = reliable,
        .path_mtu     = mtu,
        .buffer_size  = RX_BUFFER_SIZE,
        .buffer_count = 1024,
        .remote_qpn   = BOARD_QPN,
        .rx_psn       = RX_PSN,
        .tx_psn       = TX_PSN,
    };
    struct liteeth_rdma_ctrl rx, tx;
    struct board_counters    c0, c1;
    /* The upper bits of the counter are the ones of this run: what the FIFOs of the board still
     * hold of a previous run (below the priming level of the TX FIFO) comes first, and is
     * skipped. */
    const uint64_t tx_base = ((uint64_t)time(NULL) & 0xffffff) << 40;
    uint64_t tx_word = tx_base, rx_word = 0;
    uint64_t checked = 0, errors = 0, gaps = 0, stale = 0;
    int      rx_synced = 0;
    double   t0, t1, t_end, cpu0;
    int      ret;

    /* One context per direction: the buffers do not have the same size. */
    cfg.tx_enable = 0;
    ret = liteeth_rdma_init(&rx, &cfg);
    if (ret)
        return 1;
    cfg.rx_enable    = 0;
    cfg.tx_enable    = 1;
    cfg.buffer_size  = tx_size;
    cfg.buffer_count = 64;
    ret = liteeth_rdma_init(&tx, &cfg);
    if (ret) {
        liteeth_rdma_cleanup(&rx);
        return 1;
    }
    printf("RDMA device %s port %d, RX queue pair 0x%06" PRIx32 ", TX queue pair 0x%06" PRIx32 " (%s)\n",
        rx.device_name, rx.port_num, liteeth_rdma_rx_qpn(&rx), liteeth_rdma_tx_qpn(&tx),
        reliable ? "Reliable Connection" : "Unreliable Connection");

    /* Board: streams stopped, Ethernet on both sides of the crossbar, no header, loopback. */
    board_stop(dev);
    reg_write(dev, CSR_HEADER_TX_CONTROL_ADDR, 1 << CSR_HEADER_TX_CONTROL_ENABLE_OFFSET);
    reg_write(dev, CSR_HEADER_RX_CONTROL_ADDR, 1 << CSR_HEADER_RX_CONTROL_ENABLE_OFFSET);
    reg_write(dev, CSR_CROSSBAR_MUX_SEL_ADDR,   1);
    reg_write(dev, CSR_CROSSBAR_DEMUX_SEL_ADDR, 1);
    reg_write(dev, CSR_TXRX_LOOPBACK_CONTROL_ADDR, 1 << CSR_TXRX_LOOPBACK_CONTROL_ENABLE_OFFSET);
    usleep(20000);
    board_counters_read(dev, &c0);
    board_start(dev, &rx, &tx);

    t0    = now_s();
    cpu0  = cpu_s();
    t_end = t0 + seconds;
    while (!g_stop) {
        double   t = now_s();
        uint8_t *buf;
        int      sending = t < t_end;

        /* TX: a counter in each 64-bit word. */
        while (sending) {
            if (rate_mbps > 0 && tx.tx_bytes > (t - t0)*rate_mbps*1e6)
                break;
            buf = liteeth_rdma_next_write_buffer(&tx);
            if (!buf)
                break;
            for (size_t i = 0; i < tx_size/8; i++)
                ((uint64_t *)buf)[i] = tx_word++;
            if (liteeth_rdma_write_submit(&tx) != 0)
                break;
        }
        liteeth_rdma_process(&tx, 0);
        if (tx.tx_failed)
            break;

        /* RX: the counter comes back, in order. */
        liteeth_rdma_process(&rx, 0);
        while ((buf = liteeth_rdma_next_read_buffer(&rx)) != NULL) {
            uint32_t        words = liteeth_rdma_read_length(&rx)/8;
            const uint64_t *data  = (const uint64_t *)buf;

            if (words && rx_synced && data[0] != rx_word) {
                gaps++;
                rx_word = data[0];
            }
            for (uint32_t i = 0; i < words; i++) {
                if (!rx_synced) {
                    if ((data[i] >> 40) != (tx_base >> 40)) {
                        stale++;
                        continue;
                    }
                    rx_synced = 1;
                    rx_word   = data[i];
                }
                checked += 8;
                if (data[i] != rx_word) {
                    /* The first ones, to tell a jump of the counter from damaged data. */
                    if (errors < 4)
                        fprintf(stderr, "  Error in buffer %" PRIu64 ", word %" PRIu32 ": 0x%016" PRIx64
                            ", expected 0x%016" PRIx64 "\n", rx.rx_buffers, i, data[i], rx_word);
                    errors++;
                }
                rx_word = data[i] + 1;
            }
        }

        /* End: everything sent came back, but what stays under the priming level of the FIFO. */
        if (!sending) {
            if (liteeth_rdma_write_outstanding(&tx) == 0 &&
                rx.rx_bytes + TX_PRIMING_BYTES + RX_BUFFER_SIZE >= tx.tx_bytes)
                break;
            if (t > t_end + 2.0)
                break;
        }
    }
    t1 = now_s();
    board_counters_read(dev, &c1);
    board_stop(dev);
    reg_write(dev, CSR_TXRX_LOOPBACK_CONTROL_ADDR, 0);

    rx.tx_buffers = tx.tx_buffers;
    rx.tx_bytes   = tx.tx_bytes;
    rx.tx_errors  = tx.tx_errors;
    report("Loopback", t1 - t0, cpu_s() - cpu0, &rx, &c0, &c1, checked, errors, gaps);
    if (stale)
        printf("  Skipped: %" PRIu64 " bytes left in the board by a previous run\n", 8*stale);
    ret = (errors == 0 && gaps == 0 && checked > 0 && !tx.tx_failed &&
           rx.rx_bytes + TX_PRIMING_BYTES + RX_BUFFER_SIZE >= tx.tx_bytes) ? 0 : 1;
    printf("%s\n", ret ? "FAIL" : "PASS");

    liteeth_rdma_cleanup(&tx);
    liteeth_rdma_cleanup(&rx);
    return ret;
}

/* RX */
/*----*/

static int run_rx(struct m2sdr_dev *dev, const char *ip, unsigned mtu, double seconds)
{
    struct liteeth_rdma_config cfg = {
        .remote_ip    = ip,
        .rx_enable    = 1,
        .path_mtu     = mtu,
        .buffer_size  = RX_BUFFER_SIZE,
        .buffer_count = 1024,
        .remote_qpn   = BOARD_QPN,
        .rx_psn       = RX_PSN,
    };
    struct liteeth_rdma_ctrl rx;
    struct board_counters    c0, c1;
    uint64_t frames = 0, bad_sync = 0, gaps = 0, last_ts = 0, ts_step = 0;
    int      header;
    double   t0, t1, cpu0;

    if (liteeth_rdma_init(&rx, &cfg))
        return 1;
    printf("RDMA device %s port %d, RX queue pair 0x%06" PRIx32 "\n",
        rx.device_name, rx.port_num, liteeth_rdma_rx_qpn(&rx));

    header = (reg_read(dev, CSR_HEADER_RX_CONTROL_ADDR) >> CSR_HEADER_RX_CONTROL_HEADER_ENABLE_OFFSET) & 1;
    board_stop(dev);
    reg_write(dev, CSR_TXRX_LOOPBACK_CONTROL_ADDR, 0);
    reg_write(dev, CSR_CROSSBAR_DEMUX_SEL_ADDR, 1);
    usleep(20000);
    board_counters_read(dev, &c0);
    board_start(dev, &rx, NULL);

    t0   = now_s();
    cpu0 = cpu_s();
    while (!g_stop && now_s() < t0 + seconds) {
        uint8_t *buf;

        liteeth_rdma_process(&rx, 10);
        while ((buf = liteeth_rdma_next_read_buffer(&rx)) != NULL) {
            const uint64_t *data = (const uint64_t *)buf;

            frames++;
            if (!header)
                continue;
            if (data[0] != HEADER_SYNC_WORD) {
                bad_sync++;
                continue;
            }
            /* Timestamps of consecutive frames: a constant step, a larger one is a lost frame. */
            if (last_ts) {
                uint64_t step = data[1] - last_ts;

                if (!ts_step || step < ts_step)
                    ts_step = step;
                else if (step > ts_step + ts_step/2)
                    gaps++;
            }
            last_ts = data[1];
        }
    }
    t1 = now_s();
    board_counters_read(dev, &c1);
    board_stop(dev);

    report("RX", t1 - t0, cpu_s() - cpu0, &rx, &c0, &c1, rx.rx_bytes, bad_sync, gaps);
    if (header)
        printf("  Frames: %" PRIu64 ", %" PRIu64 " without sync word, %" PRIu64 " lost, period %" PRIu64 " ns\n",
            frames, bad_sync, gaps, ts_step);
    else
        printf("  Frames: %" PRIu64 " (RX header disabled: not checked)\n", frames);
    liteeth_rdma_cleanup(&rx);
    return (frames > 0 && bad_sync == 0 && gaps == 0) ? 0 : 1;
}

/* Main */
/*------*/

static void help(void)
{
    printf("M2SDR RDMA (RoCEv2) stream test\n"
           "usage: m2sdr_rdma_test [options] cmd\n"
           "\n"
           "options:\n"
           "  -h, --help            Show this help.\n"
           "  -i, --ip ADDR         IP address of the board (default: 192.168.1.50).\n"
           "  -p, --port PORT       Etherbone port of the board (default: 1234).\n"
           "  -t, --time SECONDS    Duration (default: 5).\n"
           "  -m, --mtu BYTES       RDMA path MTU of the gateware (default: 1024).\n"
           "  -s, --size BYTES      TX message size, loopback (default: 8192).\n"
           "  -r, --rate MBPS       TX rate in MB/s, loopback (default: 0, not paced: needs a\n"
           "                        Reliable Connection TX stream).\n"
           "  -u, --unreliable      TX on an Unreliable Connection queue pair (default: from the\n"
           "                        capabilities of the gateware).\n"
           "\n"
           "commands:\n"
           "  loopback              Counter through the TX stream, the stream loopback of the\n"
           "                        gateware and the RX stream.\n"
           "  rx                    RX stream of the RFIC (configure it before with m2sdr_rf).\n");
    exit(1);
}

int main(int argc, char **argv)
{
    static const struct option options[] = {
        { "help",       no_argument,       NULL, 'h' },
        { "ip",         required_argument, NULL, 'i' },
        { "port",       required_argument, NULL, 'p' },
        { "time",       required_argument, NULL, 't' },
        { "mtu",        required_argument, NULL, 'm' },
        { "size",       required_argument, NULL, 's' },
        { "rate",       required_argument, NULL, 'r' },
        { "unreliable", no_argument,       NULL, 'u' },
        { NULL, 0, NULL, 0 }
    };
    const char *ip        = "192.168.1.50";
    int         port      = 1234;
    double      seconds   = 5.0;
    unsigned    mtu       = 1024;
    size_t      tx_size   = 8192;
    double      rate      = 0.0;
    int         reliable  = -1;
    struct m2sdr_dev *dev = NULL;
    char        device[128];
    uint32_t    features;
    int         c, ret;

    while ((c = getopt_long(argc, argv, "hi:p:t:m:s:r:u", options, NULL)) != -1) {
        switch (c) {
        case 'i': ip       = optarg;                 break;
        case 'p': port     = atoi(optarg);           break;
        case 't': seconds  = atof(optarg);           break;
        case 'm': mtu      = (unsigned)atoi(optarg); break;
        case 's': tx_size  = (size_t)atol(optarg);   break;
        case 'r': rate     = atof(optarg);           break;
        case 'u': reliable = 0;                      break;
        default:  help();
        }
    }
    if (optind >= argc)
        help();
    if (tx_size < 8 || (tx_size % 8) != 0) {
        fprintf(stderr, "The TX message size must be a multiple of 8 bytes.\n");
        return 1;
    }

    snprintf(device, sizeof(device), "eth:%s:%d", ip, port);
    if (m2sdr_open(&dev, device) != 0) {
        fprintf(stderr, "Could not open %s.\n", device);
        return 1;
    }
    features = reg_read(dev, CSR_CAPABILITY_FEATURES_ADDR);
    if (!((features >> CSR_CAPABILITY_FEATURES_ETH_RDMA_OFFSET) & 1)) {
        fprintf(stderr, "The gateware has no RDMA streams (build it with --with-eth-rdma).\n");
        m2sdr_close(dev);
        return 1;
    }
    if (reliable < 0)
        reliable = (features >> CSR_CAPABILITY_FEATURES_ETH_RDMA_TX_RC_OFFSET) & 1;
    else if (reliable != (int)((features >> CSR_CAPABILITY_FEATURES_ETH_RDMA_TX_RC_OFFSET) & 1))
        fprintf(stderr, "Warning: the TX stream of the gateware is on the other queue pair type.\n");

    signal(SIGINT,  on_signal);
    signal(SIGTERM, on_signal);

    if (!strcmp(argv[optind], "loopback")) {
        if (!reliable && rate <= 0) {
            fprintf(stderr, "An Unreliable Connection TX stream is not paced by the board: "
                            "give a rate with -r.\n");
            ret = 1;
        } else {
            ret = run_loopback(dev, ip, reliable, mtu, tx_size, seconds, rate);
        }
    } else if (!strcmp(argv[optind], "rx")) {
        ret = run_rx(dev, ip, mtu, seconds);
    } else {
        help();
        ret = 1;
    }

    m2sdr_close(dev);
    return ret;
}
