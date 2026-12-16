/* SPDX-License-Identifier: BSD-2-Clause
 *
 * LiteX-M2SDR library
 *
 * This file is part of LiteX-M2SDR.
 *
 * Copyright (c) 2024-2026 Enjoy-Digital <enjoy-digital.fr>
 *
 */

/* Includes */
/*----------*/

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <time.h>

#include "config.h"
#include "csr.h"
#include "m2sdr_internal.h"

#include "litepcie_helpers.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#define M2SDR_DMA_HEADER_SYNC_WORD 0x5aa55aa55aa55aa5ULL
#define M2SDR_LITEETH_DEFAULT_SOCKET_BUFFER_BYTES (8 * 1024 * 1024)
#define M2SDR_LITEETH_RX_RECOVERY_TIMEOUT_MS 50
#define M2SDR_LITEETH_TX_DRAIN_DELAY_US 1000
/* Time for the RFIC RX FIFO (8192 words) to drain at the RFIC clock, as M2SDR_LITEUSB_RX_START_DRAIN_US. */
#define M2SDR_LITEETH_RX_START_DRAIN_US 10000

/* Ethernet RX mode register (VRT builds). The SoC declares it at its top level
 * and the CSR generator prefixes such registers with the name of the top-level
 * bank ("main"); the name without prefix is accepted too, as for the SATA
 * streamer control register. */
#if defined(CSR_MAIN_ETH_RX_MODE_ADDR)
#define M2SDR_CSR_ETH_RX_MODE_ADDR CSR_MAIN_ETH_RX_MODE_ADDR
#elif defined(CSR_ETH_RX_MODE_ADDR)
#define M2SDR_CSR_ETH_RX_MODE_ADDR CSR_ETH_RX_MODE_ADDR
#endif

/* LiteUSB rings (usbfs memory, Linux default limit: 16MB): RX 4MB in 64KB transfers (one 8KB
 * buffer resubmitted per 8 read), TX 2MB in 32KB transfers (partial transfers flushed at the end
 * of each sync TX call). */
#define M2SDR_LITEUSB_RX_BUFFER_COUNT    512
#define M2SDR_LITEUSB_RX_BUFS_PER_XFER   8
#define M2SDR_LITEUSB_TX_BUFFER_COUNT    256
#define M2SDR_LITEUSB_TX_BUFS_PER_XFER   4
#define M2SDR_LITEUSB_TX_DRAIN_TIMEOUT_MS 1000
/* Time for the RFIC RX FIFO (8192 words) to drain at the RFIC clock, at least twice the sample
 * rate: 7.5ms at the lowest sample rate (0.55MSPS). */
#define M2SDR_LITEUSB_RX_START_DRAIN_US  10000
/* RX stop: the packets in flight are received before the transfers are cancelled. */
#define M2SDR_LITEUSB_RX_STOP_US         2000
/* RX samples the gateware still holds once the host has stopped reading (FIFOs behind the Bulk IN
 * endpoint, and the USB chip of some boards): 48KB measured, with a margin (see m2sdr_sync_rx_flush()). */
#define M2SDR_LITEUSB_RX_BACKLOG_BYTES   (128*1024)

/* Crossbar ports (litex_m2sdr.py: 0=PCIe, 1=Eth, 2=SATA, 3=USB3). */
#define TXRX_PORT_LITEUSB 3

/* Helpers */
/*---------*/

static unsigned m2sdr_sample_size(enum m2sdr_format format)
{
    switch (format) {
    case M2SDR_FORMAT_SC16_Q11:
        return 4;
    case M2SDR_FORMAT_SC8_Q7:
        return 2;
    case M2SDR_FORMAT_BFP8_Q11:
        return M2SDR_BFP8_BLOCK_BYTES;
    default:
        return 0;
    }
}

static int m2sdr_parse_dma_header(const uint8_t *buf, uint64_t *timestamp)
{
    uint64_t sync_word = 0;
    uint64_t ts = 0;

    memcpy(&sync_word, buf, sizeof(sync_word));
    if (sync_word != M2SDR_DMA_HEADER_SYNC_WORD)
        return 0;

    memcpy(&ts, buf + 8, sizeof(ts));
    *timestamp = ts;
    return 1;
}

static void m2sdr_write_dma_header(uint8_t *buf, uint64_t timestamp)
{
    const uint64_t sync_word = M2SDR_DMA_HEADER_SYNC_WORD;

    /* Quantize the TX air-time to the FPGA time grid (M2SDR_TX_TIME_GRID_NS): hardware
     * releases the frame on a grid tick, so round to the nearest grid point for a
     * deterministic on-air time (round-to-nearest, ties up). See m2sdr.h. */
    if (timestamp != 0) {
        timestamp = ((timestamp + M2SDR_TX_TIME_GRID_NS / 2) / M2SDR_TX_TIME_GRID_NS)
                  * M2SDR_TX_TIME_GRID_NS;
        /* timestamp 0 is the reserved "untimed / transmit immediately" sentinel, so a
         * real (timed) air-time must never quantize down to 0: floor it to one grid tick. */
        if (timestamp == 0)
            timestamp = M2SDR_TX_TIME_GRID_NS;
    }

    memcpy(buf, &sync_word, sizeof(sync_word));
    memcpy(buf + 8, &timestamp, sizeof(timestamp));
}

static int m2sdr_check_buffer_size(enum m2sdr_format format, unsigned samples_per_buffer, unsigned bytes_per_buffer)
{
    unsigned sz = m2sdr_sample_size(format);
    unsigned expected_samples;

    if (!sz)
        return M2SDR_ERR_UNSUPPORTED;
    if (samples_per_buffer == 0)
        return M2SDR_ERR_INVAL;
    expected_samples = bytes_per_buffer / sz;
    if ((size_t)samples_per_buffer * sz != bytes_per_buffer) {
        m2sdr_log_printf(
            "m2sdr_sync_config: buffer_size is a fixed DMA descriptor size; "
            "expected %u samples for format %d and %u payload bytes. "
            "Use larger m2sdr_sync_rx()/m2sdr_sync_tx() requests to amortize syscalls.\n",
            expected_samples, (int)format, bytes_per_buffer);
        return M2SDR_ERR_RANGE;
    }
    return M2SDR_ERR_OK;
}

/* Size of one DMA buffer of the ring backing this direction.
 *
 * litepcie_dma_init() reads it from the kernel (LITEPCIE_IOCTL_MMAP_DMA_INFO),
 * so a kernel module running a non-default buffer size is handled without
 * rebuilding userspace. Falls back to the compile-time macro when no runtime
 * geometry is available (LiteEth transport, or before the DMA is set up). */
static unsigned m2sdr_dma_buffer_bytes(struct m2sdr_dev *dev,
                                       enum m2sdr_direction direction)
{
    uint64_t size = (direction == M2SDR_RX) ? dev->rx_dma.rd_buf_size
                                            : dev->tx_dma.wr_buf_size;

    return size ? (unsigned)size : DMA_BUFFER_SIZE;
}

static unsigned m2sdr_stream_payload_bytes(struct m2sdr_dev *dev,
                                           enum m2sdr_direction direction,
                                           enum m2sdr_format format)
{
    unsigned bytes_per_buffer = m2sdr_dma_buffer_bytes(dev, direction);

    (void)format;

    /* The public sync API exposes payload samples. Header bytes are accounted
     * for here so the caller does not need backend-specific math. */
    if (direction == M2SDR_RX && dev->rx_header_enable && dev->rx_strip_header)
        bytes_per_buffer -= M2SDR_DMA_HEADER_SIZE;
    if (direction == M2SDR_TX && dev->tx_header_enable)
        bytes_per_buffer -= M2SDR_DMA_HEADER_SIZE;

    return bytes_per_buffer;
}

static void m2sdr_store_stream_config(struct m2sdr_dev *dev,
                                      enum m2sdr_direction direction,
                                      enum m2sdr_format format,
                                      unsigned buffer_size,
                                      unsigned timeout_ms)
{
    /* Keep the active stream description in the device object so the blocking
     * sync helpers and zero-copy helpers use one shared source of truth. */
    if (direction == M2SDR_RX) {
        dev->rx_configured  = 1;
        dev->rx_format      = format;
        dev->rx_buffer_size = buffer_size;
        dev->rx_timeout_ms  = timeout_ms;
    } else {
        dev->tx_configured  = 1;
        dev->tx_format      = format;
        dev->tx_buffer_size = buffer_size;
        dev->tx_timeout_ms  = timeout_ms;
    }
}

/* PCIe zero-copy DMA uses one kernel-owned ring per direction. libm2sdr keeps
 * separate userspace counters so callers can acquire buffers first and retire
 * them later:
 * - hw_count: hardware-visible buffer count reported by the kernel driver.
 * - user_count: buffers handed to the public caller.
 * - release/submit_count: buffers returned to the kernel driver.
 */
static void m2sdr_pcie_dma_update_rx_release(struct m2sdr_dev *dev)
{
    struct litepcie_ioctl_mmap_dma_update update;

    update.sw_count = dev->rx_release_count;
    checked_ioctl(dev->rx_dma.fds.fd, LITEPCIE_IOCTL_MMAP_DMA_WRITER_UPDATE, &update);
}

static void m2sdr_pcie_dma_update_tx_submit(struct m2sdr_dev *dev)
{
    struct litepcie_ioctl_mmap_dma_update update;

    update.sw_count = dev->tx_submit_count;
    checked_ioctl(dev->tx_dma.fds.fd, LITEPCIE_IOCTL_MMAP_DMA_READER_UPDATE, &update);
}

static int m2sdr_liteeth_get_local_ip_for_route(const char *remote_ip, uint16_t remote_port, uint32_t *local_ip)
{
    struct sockaddr_in remote_addr;
    struct sockaddr_in local_addr;
    socklen_t local_addr_len = sizeof(local_addr);
    int sock = -1;
    int ret = M2SDR_ERR_IO;

    if (!remote_ip || !local_ip)
        return M2SDR_ERR_INVAL;

    memset(&remote_addr, 0, sizeof(remote_addr));
    remote_addr.sin_family = AF_INET;
    remote_addr.sin_port = htons(remote_port);
    if (inet_pton(AF_INET, remote_ip, &remote_addr.sin_addr) != 1)
        return M2SDR_ERR_INVAL;

    sock = socket(AF_INET, SOCK_DGRAM, 0);
    if (sock < 0)
        return M2SDR_ERR_IO;

    /* UDP connect performs the kernel route lookup without sending traffic. */
    if (connect(sock, (struct sockaddr *)&remote_addr, sizeof(remote_addr)) < 0)
        goto out;

    memset(&local_addr, 0, sizeof(local_addr));
    if (getsockname(sock, (struct sockaddr *)&local_addr, &local_addr_len) < 0)
        goto out;
    if (local_addr.sin_family != AF_INET)
        goto out;

    *local_ip = ntohl(local_addr.sin_addr.s_addr);
    ret = M2SDR_ERR_OK;

out:
    close(sock);
    return ret;
}

/* RFIC stream loss counters */
/*---------------------------*/

/* The gateware counts, at the RFIC, the RX words that the stream did not take and the times the
 * TX stream ran dry (free-running counters, M2SDR_FEATURE_STREAM_COUNTERS). The links whose
 * buffering is in the FPGA (Ethernet, USB3) report them in their stream statistics, as
 * differences from the activation of the stream. */
static bool m2sdr_loss_counters_supported(struct m2sdr_dev *dev)
{
#ifdef CSR_AD9361_RX_OVERFLOW_EVENTS_ADDR
    if (dev->loss_supported == 0) {
        struct m2sdr_capabilities caps;

        dev->loss_supported = (m2sdr_get_capabilities(dev, &caps) == M2SDR_ERR_OK &&
                               (caps.features & M2SDR_FEATURE_STREAM_COUNTERS)) ? 1 : 2;
    }
    return dev->loss_supported == 1;
#else
    (void)dev;
    return false;
#endif
}

#ifdef CSR_AD9361_RX_OVERFLOW_EVENTS_ADDR
static void m2sdr_loss_counters_base(struct m2sdr_dev *dev, enum m2sdr_direction direction)
{
    if (!m2sdr_loss_counters_supported(dev))
        return;
    if (direction == M2SDR_RX) {
        dev->loss_rx_based =
            m2sdr_reg_read(dev, CSR_AD9361_RX_OVERFLOW_EVENTS_ADDR, &dev->loss_rx_events_base) == 0 &&
            m2sdr_reg_read(dev, CSR_AD9361_RX_OVERFLOW_WORDS_ADDR,  &dev->loss_rx_words_base)  == 0;
    } else {
        dev->loss_tx_frozen = 0;
        dev->loss_tx_based  =
            m2sdr_reg_read(dev, CSR_AD9361_TX_UNDERFLOW_EVENTS_ADDR, &dev->loss_tx_events_base) == 0;
    }
}

/* Before a TX stream is stopped: the RFIC then runs out of samples, which is not an underflow. */
static void m2sdr_loss_counters_freeze_tx(struct m2sdr_dev *dev)
{
    if (!dev->loss_tx_based || dev->loss_tx_frozen)
        return;
    if (m2sdr_reg_read(dev, CSR_AD9361_TX_UNDERFLOW_EVENTS_ADDR, &dev->loss_tx_events_final) == 0)
        dev->loss_tx_frozen = 1;
}

static void m2sdr_loss_counters_stats(struct m2sdr_dev *dev,
                                      enum m2sdr_direction direction,
                                      struct m2sdr_stream_stats *stats)
{
    if (direction == M2SDR_RX && dev->loss_rx_based) {
        uint32_t events = 0, words = 0;

        if (m2sdr_reg_read(dev, CSR_AD9361_RX_OVERFLOW_EVENTS_ADDR, &events) != 0 ||
            m2sdr_reg_read(dev, CSR_AD9361_RX_OVERFLOW_WORDS_ADDR,  &words)  != 0)
            return;
        events -= dev->loss_rx_events_base;
        words  -= dev->loss_rx_words_base;
        stats->overflow_events  += events;
        /* 64-bit words to buffers, rounded up: a loss is never reported as 0 buffer. */
        if (stats->buffer_size)
            stats->overflow_buffers += ((uint64_t)words*8 + stats->buffer_size - 1)/stats->buffer_size;
        if (events && !words)
            stats->overflow_buffers += 1; /* Words are counted by 16. */
    }
    if (direction == M2SDR_TX && dev->loss_tx_based && !dev->tx_header_enable) {
        uint32_t events = dev->loss_tx_events_final;

        if (!dev->loss_tx_frozen &&
            m2sdr_reg_read(dev, CSR_AD9361_TX_UNDERFLOW_EVENTS_ADDR, &events) != 0)
            return;
        stats->underflow_events += (uint32_t)(events - dev->loss_tx_events_base);
    }
}
#else
static void m2sdr_loss_counters_base(struct m2sdr_dev *dev, enum m2sdr_direction direction) { (void)dev; (void)direction; }
static void m2sdr_loss_counters_freeze_tx(struct m2sdr_dev *dev) { (void)dev; }
static void m2sdr_loss_counters_stats(struct m2sdr_dev *dev, enum m2sdr_direction direction,
                                      struct m2sdr_stream_stats *stats) { (void)dev; (void)direction; (void)stats; }
#endif

void m2sdr_liteeth_rx_stream_config_init(struct m2sdr_liteeth_rx_stream_config *config)
{
    if (!config)
        return;

    memset(config, 0, sizeof(*config));
    config->mode = M2SDR_LITEETH_RX_MODE_UDP;
    config->udp_port = 2345;
}

int m2sdr_liteeth_get_local_ip(struct m2sdr_dev *dev, uint32_t *local_ip)
{
    if (!dev || !local_ip)
        return M2SDR_ERR_INVAL;

    if (dev->transport != M2SDR_TRANSPORT_LITEETH)
        return M2SDR_ERR_UNSUPPORTED;

    return m2sdr_liteeth_get_local_ip_for_route(dev->eth_ip, dev->eth_port, local_ip);
}


/* RDMA (RoCEv2) streams */

/* The board has no connection manager: its queue pair numbers and first packet sequence numbers
 * are these, the ones of the host are given to it through registers. */
#define M2SDR_LITEETH_RDMA_BOARD_QPN     0x000100
#define M2SDR_LITEETH_RDMA_BUFFER_COUNT  256
#define M2SDR_LITEETH_RDMA_DRAIN_MS      1000

#if defined(USE_LITEETH_RDMA) && defined(CSR_ETH_RDMA_CONTROL_ADDR)
#define M2SDR_LITEETH_RDMA 1
#endif

int m2sdr_liteeth_set_rdma(struct m2sdr_dev *dev, bool enable)
{
    if (!dev)
        return M2SDR_ERR_INVAL;
    if (dev->transport != M2SDR_TRANSPORT_LITEETH)
        return M2SDR_ERR_UNSUPPORTED;
#ifdef M2SDR_LITEETH_RDMA
    if (dev->rx_configured || dev->tx_configured)
        return M2SDR_ERR_STATE;
    dev->rdma_requested = enable ? 1 : -1;
    return M2SDR_ERR_OK;
#else
    dev->rdma_requested = -1;
    return enable ? M2SDR_ERR_UNSUPPORTED : M2SDR_ERR_OK;
#endif
}

#ifdef M2SDR_LITEETH_RDMA

static int64_t m2sdr_liteeth_rdma_now_ms(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static int m2sdr_liteeth_rdma_wanted(const struct m2sdr_dev *dev)
{
    const char *env;

    if (dev->rdma_requested)
        return dev->rdma_requested > 0;
    env = getenv("M2SDR_ETH_RDMA");
    return env && atoi(env) > 0;
}

static int m2sdr_liteeth_rdma_control(struct m2sdr_dev *dev, unsigned offset, int enable)
{
    uint32_t control = 0;

    if (m2sdr_reg_read(dev, CSR_ETH_RDMA_CONTROL_ADDR, &control) != 0)
        return M2SDR_ERR_IO;
    if (enable)
        control |= 1u << offset;
    else
        control &= ~(1u << offset);
    if (m2sdr_reg_write(dev, CSR_ETH_RDMA_CONTROL_ADDR, control) != 0)
        return M2SDR_ERR_IO;
    return M2SDR_ERR_OK;
}

static int m2sdr_liteeth_rdma_tx_reliable(const struct m2sdr_dev *dev)
{
    return dev->rdma_inited && dev->rdma.cfg.tx_reliable;
}

/* Queue pairs of both streams, like the UDP socket: the first stream configured opens them. */
static int m2sdr_liteeth_rdma_open(struct m2sdr_dev *dev, size_t buffer_bytes, unsigned num_buffers)
{
    struct m2sdr_capabilities  caps;
    struct liteeth_rdma_config cfg;
    uint32_t pmtu = 0;

    if (dev->rdma_inited)
        return liteeth_rdma_buffer_size(&dev->rdma) == buffer_bytes ? M2SDR_ERR_OK : M2SDR_ERR_INVAL;

    if (m2sdr_get_capabilities(dev, &caps) != M2SDR_ERR_OK)
        return M2SDR_ERR_IO;
    if (!(caps.features & M2SDR_FEATURE_ETH_RDMA)) {
        fprintf(stderr, "m2sdr: RDMA streams asked, but the gateware has none (--with-eth-rdma).\n");
        return M2SDR_ERR_UNSUPPORTED;
    }
    /* The board sends one message per frame of the stream: a buffer is one frame. */
    if (buffer_bytes != DMA_BUFFER_SIZE) {
        fprintf(stderr, "m2sdr: RDMA streams need buffers of %d bytes, header included (%zu asked).\n",
            DMA_BUFFER_SIZE, buffer_bytes);
        return M2SDR_ERR_INVAL;
    }
#ifdef CSR_ETH_RDMA_PMTU_ADDR
    if (m2sdr_reg_read(dev, CSR_ETH_RDMA_PMTU_ADDR, &pmtu) != 0)
        return M2SDR_ERR_IO;
#endif
    if (pmtu == 0)
        pmtu = 1024;

    memset(&cfg, 0, sizeof(cfg));
    cfg.remote_ip    = dev->eth_ip;
    cfg.rx_enable    = 1;
    cfg.tx_enable    = 1;
    cfg.tx_reliable  = (caps.features & M2SDR_FEATURE_ETH_RDMA_TX_RC) != 0;
    cfg.path_mtu     = pmtu;
    cfg.buffer_size  = buffer_bytes;
    cfg.buffer_count = num_buffers ? num_buffers : M2SDR_LITEETH_RDMA_BUFFER_COUNT;
    cfg.remote_qpn   = M2SDR_LITEETH_RDMA_BOARD_QPN;
    if (m2sdr_reg_write(dev, CSR_ETH_RDMA_CONTROL_ADDR, 0) != 0)
        return M2SDR_ERR_IO;
    if (liteeth_rdma_init(&dev->rdma, &cfg) < 0)
        return M2SDR_ERR_IO;
    dev->rdma_inited     = 1;
    dev->rdma_tx_started = 0;
    dev->rdma_rx_short   = 0;
    return M2SDR_ERR_OK;
}

/* RX stream: the board sends to the RX queue pair of the host, from its first sequence number
 * (loaded while the stream is disabled). */
static int m2sdr_liteeth_rdma_rx_start(struct m2sdr_dev *dev)
{
    if (m2sdr_reg_write(dev, CSR_ETH_RDMA_IP_ADDRESS_ADDR, liteeth_rdma_local_ip(&dev->rdma)) != 0 ||
        m2sdr_reg_write(dev, CSR_ETH_RDMA_TX_DEST_QP_ADDR, liteeth_rdma_rx_qpn(&dev->rdma)) != 0 ||
        m2sdr_reg_write(dev, CSR_ETH_RDMA_TX_PSN_ADDR, 0) != 0)
        return M2SDR_ERR_IO;
    return m2sdr_liteeth_rdma_control(dev, CSR_ETH_RDMA_CONTROL_TX_ENABLE_OFFSET, 1);
}

static int m2sdr_liteeth_rdma_rx_stop(struct m2sdr_dev *dev)
{
    return m2sdr_liteeth_rdma_control(dev, CSR_ETH_RDMA_CONTROL_TX_ENABLE_OFFSET, 0);
}

/* TX stream: the queue pair of the board is started once and stays so until the streams are
 * released, to keep its sequence numbers in step with the ones of the host through a
 * deactivation. */
static int m2sdr_liteeth_rdma_tx_start(struct m2sdr_dev *dev)
{
    int rc;

    if (dev->rdma_tx_started)
        return M2SDR_ERR_OK;
    if (m2sdr_reg_write(dev, CSR_ETH_RDMA_IP_ADDRESS_ADDR, liteeth_rdma_local_ip(&dev->rdma)) != 0 ||
        m2sdr_reg_write(dev, CSR_ETH_RDMA_RX_QP_ADDR, M2SDR_LITEETH_RDMA_BOARD_QPN) != 0 ||
        m2sdr_reg_write(dev, CSR_ETH_RDMA_RX_DEST_QP_ADDR, liteeth_rdma_tx_qpn(&dev->rdma)) != 0 ||
        m2sdr_reg_write(dev, CSR_ETH_RDMA_RX_PSN_ADDR, 0) != 0)
        return M2SDR_ERR_IO;
    rc = m2sdr_liteeth_rdma_control(dev, CSR_ETH_RDMA_CONTROL_RX_ENABLE_OFFSET, 1);
    if (rc == M2SDR_ERR_OK)
        dev->rdma_tx_started = 1;
    return rc;
}

/* Waits for the buffers given to the adapter to be sent (Reliable Connection: acknowledged). */
static void m2sdr_liteeth_rdma_tx_drain(struct m2sdr_dev *dev)
{
    int64_t deadline;

    if (!dev->rdma_inited)
        return;
    deadline = m2sdr_liteeth_rdma_now_ms() + M2SDR_LITEETH_RDMA_DRAIN_MS;
    while (!dev->rdma.tx_failed && liteeth_rdma_write_outstanding(&dev->rdma) &&
           m2sdr_liteeth_rdma_now_ms() < deadline)
        liteeth_rdma_process(&dev->rdma, 1);
}

static void m2sdr_liteeth_rdma_close(struct m2sdr_dev *dev)
{
    if (!dev->rdma_inited)
        return;
    (void)m2sdr_reg_write(dev, CSR_ETH_RDMA_CONTROL_ADDR, 0);
    liteeth_rdma_cleanup(&dev->rdma);
    dev->rdma_inited     = 0;
    dev->rdma_tx_started = 0;
}

static int m2sdr_liteeth_rdma_wait_rx_buffer(struct m2sdr_dev *dev, unsigned timeout_ms, uint8_t **buf)
{
    int64_t deadline = m2sdr_liteeth_rdma_now_ms() + timeout_ms;

    liteeth_rdma_process(&dev->rdma, 0);
    for (;;) {
        int64_t left;

        *buf = liteeth_rdma_next_read_buffer(&dev->rdma);
        if (*buf) {
            if (liteeth_rdma_read_length(&dev->rdma) == liteeth_rdma_buffer_size(&dev->rdma))
                return M2SDR_ERR_OK;
            dev->rdma_rx_short++; /* Not a whole frame (stream stopped inside one). */
            continue;
        }
        /* The wait also ends on the completions of the TX stream: until the deadline. */
        left = deadline - m2sdr_liteeth_rdma_now_ms();
        if (left <= 0)
            return M2SDR_ERR_TIMEOUT;
        liteeth_rdma_process(&dev->rdma, (int)left);
    }
}

static void m2sdr_liteeth_rdma_flush_rx(struct m2sdr_dev *dev)
{
    do {
        liteeth_rdma_process(&dev->rdma, 0);
    } while (liteeth_rdma_next_read_buffer(&dev->rdma));
}

static uint8_t *m2sdr_liteeth_rdma_next_write_buffer(struct m2sdr_dev *dev)
{
    int64_t  deadline = m2sdr_liteeth_rdma_now_ms() + (dev->tx_timeout_ms ? dev->tx_timeout_ms : 1000);
    uint8_t *buf;

    /* All the buffers are with the adapter: it waits for the board (Reliable Connection). */
    while (!(buf = liteeth_rdma_next_write_buffer(&dev->rdma)) && !dev->rdma.tx_failed) {
        int64_t left = deadline - m2sdr_liteeth_rdma_now_ms();

        if (left <= 0)
            break;
        liteeth_rdma_process(&dev->rdma, (int)left);
    }
    return buf;
}

static int m2sdr_liteeth_rdma_stream_stats(struct m2sdr_dev *dev,
                                           enum m2sdr_direction direction,
                                           struct m2sdr_stream_stats *stats)
{
    stats->transport      = M2SDR_TRANSPORT_KIND_LITEETH;
    stats->direction      = direction;
    stats->buffer_size    = liteeth_rdma_buffer_size(&dev->rdma);
    stats->buffer_count   = liteeth_rdma_buffer_count(&dev->rdma);
    stats->rx_buffers     = dev->rdma.rx_buffers;
    stats->tx_buffers     = dev->rdma.tx_buffers;
    stats->rx_recv_errors = dev->rdma.rx_errors + dev->rdma_rx_short;
    stats->tx_send_errors = dev->rdma.tx_errors;
    m2sdr_loss_counters_stats(dev, direction, stats);
    return M2SDR_ERR_OK;
}

#else /* M2SDR_LITEETH_RDMA */

static int m2sdr_liteeth_rdma_wanted(const struct m2sdr_dev *dev)
{
    const char *env = getenv("M2SDR_ETH_RDMA");

    return dev->rdma_requested == 0 && env && atoi(env) > 0;
}

static int m2sdr_liteeth_rdma_open(struct m2sdr_dev *dev, size_t buffer_bytes, unsigned num_buffers)
{
    (void)dev; (void)buffer_bytes; (void)num_buffers;
    fprintf(stderr, "m2sdr: RDMA streams asked, but the library is built without them (libibverbs).\n");
    return M2SDR_ERR_UNSUPPORTED;
}

static void     m2sdr_liteeth_rdma_tx_drain(struct m2sdr_dev *dev) { (void)dev; }
static void     m2sdr_liteeth_rdma_close(struct m2sdr_dev *dev) { (void)dev; }
static void     m2sdr_liteeth_rdma_flush_rx(struct m2sdr_dev *dev) { (void)dev; }
static uint8_t *m2sdr_liteeth_rdma_next_write_buffer(struct m2sdr_dev *dev) { (void)dev; return NULL; }

static int m2sdr_liteeth_rdma_wait_rx_buffer(struct m2sdr_dev *dev, unsigned timeout_ms, uint8_t **buf)
{
    (void)dev; (void)timeout_ms; (void)buf;
    return M2SDR_ERR_UNSUPPORTED;
}

static int m2sdr_liteeth_rdma_stream_stats(struct m2sdr_dev *dev,
                                           enum m2sdr_direction direction,
                                           struct m2sdr_stream_stats *stats)
{
    (void)dev; (void)direction; (void)stats;
    return M2SDR_ERR_UNSUPPORTED;
}

#endif /* M2SDR_LITEETH_RDMA */

/* Stream buffers of the Ethernet link: UDP socket, or RDMA queue pairs. */

static void m2sdr_liteeth_flush_rx(struct m2sdr_dev *dev)
{
    if (dev->rdma_inited)
        m2sdr_liteeth_rdma_flush_rx(dev);
    else if (dev->udp_inited)
        liteeth_udp_flush_rx(&dev->udp);
}

static uint8_t *m2sdr_liteeth_next_write_buffer(struct m2sdr_dev *dev)
{
    if (dev->rdma_inited)
        return m2sdr_liteeth_rdma_next_write_buffer(dev);
    return liteeth_udp_next_write_buffer(&dev->udp);
}

int m2sdr_liteeth_rx_stream_prepare(struct m2sdr_dev *dev,
                                    const struct m2sdr_liteeth_rx_stream_config *config)
{
    uint32_t local_ip = 0;
    int rc;

    if (!dev || !config)
        return M2SDR_ERR_INVAL;
    if (dev->transport != M2SDR_TRANSPORT_LITEETH)
        return M2SDR_ERR_UNSUPPORTED;

    local_ip = config->local_ip;
    if (local_ip == 0) {
        rc = m2sdr_liteeth_get_local_ip(dev, &local_ip);
        if (rc != M2SDR_ERR_OK)
            return rc;
    }

    switch (config->mode) {
    case M2SDR_LITEETH_RX_MODE_UDP:
#if defined(CSR_ETH_RX_STREAMER_IP_ADDRESS_ADDR) && \
    defined(CSR_ETH_RX_STREAMER_UDP_PORT_ADDR)
    if (m2sdr_reg_write(dev, CSR_ETH_RX_STREAMER_IP_ADDRESS_ADDR, local_ip) != 0)
        return M2SDR_ERR_IO;
    if (m2sdr_reg_write(dev, CSR_ETH_RX_STREAMER_UDP_PORT_ADDR, config->udp_port) != 0)
        return M2SDR_ERR_IO;
    return M2SDR_ERR_OK;
#else
    return M2SDR_ERR_UNSUPPORTED;
#endif

    case M2SDR_LITEETH_RX_MODE_VRT:
#if defined(CSR_VRT_STREAMER_VRT_STREAMER_ENABLE_ADDR) && \
    defined(CSR_VRT_STREAMER_VRT_STREAMER_IP_ADDRESS_ADDR) && \
    defined(CSR_VRT_STREAMER_VRT_STREAMER_UDP_PORT_ADDR)
    if (m2sdr_reg_write(dev, CSR_VRT_STREAMER_VRT_STREAMER_ENABLE_ADDR, 0) != 0)
        return M2SDR_ERR_IO;
    if (m2sdr_reg_write(dev, CSR_VRT_STREAMER_VRT_STREAMER_IP_ADDRESS_ADDR, local_ip) != 0)
        return M2SDR_ERR_IO;
    if (m2sdr_reg_write(dev, CSR_VRT_STREAMER_VRT_STREAMER_UDP_PORT_ADDR, config->udp_port) != 0)
        return M2SDR_ERR_IO;
    return M2SDR_ERR_OK;
#else
    return M2SDR_ERR_UNSUPPORTED;
#endif

    case M2SDR_LITEETH_RX_MODE_DISABLED:
        return M2SDR_ERR_OK;

    default:
        return M2SDR_ERR_INVAL;
    }
}

int m2sdr_liteeth_rx_stream_activate(struct m2sdr_dev *dev,
                                     const struct m2sdr_liteeth_rx_stream_config *config)
{
    int rc;

    if (!dev || !config)
        return M2SDR_ERR_INVAL;

    rc = m2sdr_liteeth_rx_stream_prepare(dev, config);
    if (rc != M2SDR_ERR_OK)
        return rc;

    switch (config->mode) {
    case M2SDR_LITEETH_RX_MODE_UDP:
#ifdef CSR_ETH_RX_STREAMER_ENABLE_ADDR
        /* While nothing read it, the RFIC RX FIFO filled with old samples. With the crossbar on
         * Ethernet and the streamer still disabled, the gateware drains them: wait for it, or
         * they would open the stream, stamped with the time they leave the FIFO. A gateware
         * without this drain keeps them, and the wait changes nothing. */
        if (m2sdr_reg_write(dev, CSR_ETH_RX_STREAMER_ENABLE_ADDR, 0) != 0)
            return M2SDR_ERR_IO;
#ifdef M2SDR_LITEETH_RDMA
        if (dev->rdma_inited && m2sdr_liteeth_rdma_rx_stop(dev) != M2SDR_ERR_OK)
            return M2SDR_ERR_IO;
#endif
#ifdef M2SDR_CSR_ETH_RX_MODE_ADDR
        if (m2sdr_reg_write(dev, M2SDR_CSR_ETH_RX_MODE_ADDR, 1) != 0)
            return M2SDR_ERR_IO;
#endif
        if (m2sdr_reg_write(dev, CSR_CROSSBAR_DEMUX_SEL_ADDR, 1) != 0)
            return M2SDR_ERR_IO;
        usleep(M2SDR_LITEETH_RX_START_DRAIN_US);
#ifdef M2SDR_LITEETH_RDMA
        if (dev->rdma_inited) {
            /* RDMA in place of the UDP streamer, on the same stream. */
            rc = m2sdr_liteeth_rdma_rx_start(dev);
            if (rc != M2SDR_ERR_OK)
                return rc;
        } else
#endif
        if (m2sdr_reg_write(dev, CSR_ETH_RX_STREAMER_ENABLE_ADDR, 1) != 0)
            return M2SDR_ERR_IO;
#else
        return M2SDR_ERR_UNSUPPORTED;
#endif
        break;

    case M2SDR_LITEETH_RX_MODE_VRT:
#ifdef M2SDR_CSR_ETH_RX_MODE_ADDR
        if (m2sdr_reg_write(dev, M2SDR_CSR_ETH_RX_MODE_ADDR, 2) != 0)
            return M2SDR_ERR_IO;
#else
        return M2SDR_ERR_UNSUPPORTED;
#endif
#ifdef CSR_VRT_STREAMER_VRT_STREAMER_ENABLE_ADDR
        if (m2sdr_reg_write(dev, CSR_VRT_STREAMER_VRT_STREAMER_ENABLE_ADDR, 1) != 0)
            return M2SDR_ERR_IO;
#else
        return M2SDR_ERR_UNSUPPORTED;
#endif
        break;

    case M2SDR_LITEETH_RX_MODE_DISABLED:
        return m2sdr_liteeth_rx_stream_deactivate(dev);

    default:
        return M2SDR_ERR_INVAL;
    }

    if (m2sdr_reg_write(dev, CSR_CROSSBAR_DEMUX_SEL_ADDR, 1) != 0)
        return M2SDR_ERR_IO;
    m2sdr_loss_counters_base(dev, M2SDR_RX);

    return M2SDR_ERR_OK;
}

int m2sdr_liteeth_rx_stream_deactivate(struct m2sdr_dev *dev)
{
    if (!dev)
        return M2SDR_ERR_INVAL;
    if (dev->transport != M2SDR_TRANSPORT_LITEETH)
        return M2SDR_ERR_UNSUPPORTED;

#ifdef M2SDR_CSR_ETH_RX_MODE_ADDR
    /* Raw streamer enable is not a safe stop on all bitstreams. Use the
     * Ethernet RX mode flush branch when present, then route RX away. */
    (void)m2sdr_reg_write(dev, M2SDR_CSR_ETH_RX_MODE_ADDR, 0);
#endif
#ifdef CSR_ETH_RX_STREAMER_ENABLE_ADDR
    (void)m2sdr_reg_write(dev, CSR_ETH_RX_STREAMER_ENABLE_ADDR, 0);
#endif
#ifdef M2SDR_LITEETH_RDMA
    if (dev->rdma_inited)
        (void)m2sdr_liteeth_rdma_rx_stop(dev);
#endif
#ifdef CSR_VRT_STREAMER_VRT_STREAMER_ENABLE_ADDR
    (void)m2sdr_reg_write(dev, CSR_VRT_STREAMER_VRT_STREAMER_ENABLE_ADDR, 0);
#endif
    (void)m2sdr_reg_write(dev, CSR_CROSSBAR_DEMUX_SEL_ADDR, 0);
    return M2SDR_ERR_OK;
}

/* Ethernet TX flow control */

#ifdef CSR_ETH_TX_STATUS_FIFO_LEVEL_ADDR
/* A register of the flow control. A read fails now and then on a link busy with the streams,
 * at the start of one above all: it is asked again. */
static int m2sdr_liteeth_tx_flow_read(struct m2sdr_dev *dev, uint32_t addr, uint32_t *value)
{
    int attempt;

    for (attempt = 0; attempt < 3; attempt++) {
        if (m2sdr_reg_read(dev, addr, value) == 0)
            return 0;
    }
    return -1;
}

/* The counter of dropped datagrams. It is rare, but a read can come back with the answer to
 * an earlier one that was given up: the counter is taken when two reads agree. */
static int m2sdr_liteeth_tx_flow_drops(struct m2sdr_dev *dev, uint32_t *drops)
{
    uint32_t last = 0, value = 0;
    int attempt;

    for (attempt = 0; attempt < 4; attempt++) {
        if (m2sdr_liteeth_tx_flow_read(dev, CSR_ETH_TX_STATUS_DROPS_ADDR, &value) != 0)
            return -1;
        if (attempt > 0 && value == last) {
            *drops = value;
            return 0;
        }
        last = value;
    }
    return -1;
}

static int m2sdr_liteeth_tx_flow_level(void *ctx, uint32_t *bytes)
{
    struct m2sdr_dev *dev = ctx;
    uint32_t words = 0;

    if (m2sdr_liteeth_tx_flow_read(dev, CSR_ETH_TX_STATUS_FIFO_LEVEL_ADDR, &words) != 0)
        return -1;
    /* Not a level of this FIFO: the answer to another read. */
    if (words > dev->eth_tx_flow.fifo_bytes / 8u)
        return -1;
    *bytes = words * 8u;
    return 0;
}

static double m2sdr_liteeth_tx_flow_now(void *ctx)
{
    struct timespec ts;

    (void)ctx;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + 1e-9 * (double)ts.tv_nsec;
}

static void m2sdr_liteeth_tx_flow_sleep(void *ctx, double seconds)
{
    (void)ctx;
    usleep((useconds_t)(seconds * 1e6));
}
#endif

/* Start of a TX stream: is the level of the TX FIFO readable, and how deep is the FIFO? */
static void m2sdr_liteeth_tx_flow_start(struct m2sdr_dev *dev)
{
    m2sdr_eth_flow_start(&dev->eth_tx_flow, NULL, 0);
#ifdef CSR_ETH_TX_STATUS_FIFO_LEVEL_ADDR
    {
        const struct m2sdr_eth_flow_ops ops = {
            .level = m2sdr_liteeth_tx_flow_level,
            .now   = m2sdr_liteeth_tx_flow_now,
            .sleep = m2sdr_liteeth_tx_flow_sleep,
            .ctx   = dev,
        };
        struct m2sdr_capabilities caps;
        uint32_t depth = 0, drops = 0;

        if (dev->eth_tx_flow_disabled)
            return;
        if (m2sdr_get_capabilities(dev, &caps) != M2SDR_ERR_OK || !(caps.features & M2SDR_FEATURE_ETH_TX_STATUS))
            return;
        if (m2sdr_liteeth_tx_flow_read(dev, CSR_ETH_TX_STATUS_FIFO_DEPTH_ADDR, &depth) != 0 || depth == 0)
            return;
        if (m2sdr_liteeth_tx_flow_drops(dev, &drops) != 0)
            return;
        dev->eth_tx_drops_base = drops;
        m2sdr_eth_flow_start(&dev->eth_tx_flow, &ops, depth * 8u);
    }
#endif
}

int m2sdr_liteeth_set_tx_flow_control(struct m2sdr_dev *dev, bool enable)
{
    if (!dev)
        return M2SDR_ERR_INVAL;
    if (dev->transport != M2SDR_TRANSPORT_LITEETH)
        return M2SDR_ERR_UNSUPPORTED;
    dev->eth_tx_flow_disabled = enable ? 0 : 1;
    if (!enable)
        m2sdr_eth_flow_stop(&dev->eth_tx_flow);
    return M2SDR_ERR_OK;
}

int m2sdr_liteeth_tx_stream_activate(struct m2sdr_dev *dev)
{
    if (!dev)
        return M2SDR_ERR_INVAL;
    if (dev->transport != M2SDR_TRANSPORT_LITEETH)
        return M2SDR_ERR_UNSUPPORTED;

#if defined(CSR_ETH_TX_STREAMER_ENABLE_ADDR) && defined(CSR_CROSSBAR_MUX_SEL_ADDR)
    /* Crossbar first, with the streamer still disabled: the gateware holds the TX header
     * extractor in reset while the selected streamer is disabled, so the first buffer of the
     * stream is taken as a frame start. With the streamer enabled first, the extractor of a
     * freshly loaded bitstream passes the first buffer as plain samples, header included. */
    if (m2sdr_reg_write(dev, CSR_ETH_TX_STREAMER_ENABLE_ADDR, 0) != 0)
        return M2SDR_ERR_IO;
    if (m2sdr_reg_write(dev, CSR_CROSSBAR_MUX_SEL_ADDR, 1) != 0)
        return M2SDR_ERR_IO;
    /* RDMA: the messages of the host feed the TX FIFO in place of the UDP datagrams. */
#ifdef M2SDR_LITEETH_RDMA
    if (dev->rdma_inited && m2sdr_liteeth_rdma_tx_start(dev) != M2SDR_ERR_OK)
        return M2SDR_ERR_IO;
#endif
    if (m2sdr_reg_write(dev, CSR_ETH_TX_STREAMER_ENABLE_ADDR, 1) != 0)
        return M2SDR_ERR_IO;
    m2sdr_loss_counters_base(dev, M2SDR_TX);
#ifdef M2SDR_LITEETH_RDMA
    if (m2sdr_liteeth_rdma_tx_reliable(dev))
        m2sdr_eth_flow_start(&dev->eth_tx_flow, NULL, 0); /* Paced by the board. */
    else
#endif
        m2sdr_liteeth_tx_flow_start(dev);
    return M2SDR_ERR_OK;
#else
    return M2SDR_ERR_UNSUPPORTED;
#endif
}

int m2sdr_liteeth_tx_stream_deactivate(struct m2sdr_dev *dev)
{
    if (!dev)
        return M2SDR_ERR_INVAL;
    if (dev->transport != M2SDR_TRANSPORT_LITEETH)
        return M2SDR_ERR_UNSUPPORTED;

    m2sdr_liteeth_rdma_tx_drain(dev);
    m2sdr_loss_counters_freeze_tx(dev);
#ifdef CSR_CROSSBAR_MUX_SEL_ADDR
    (void)m2sdr_reg_write(dev, CSR_CROSSBAR_MUX_SEL_ADDR, 0);
#endif
#ifdef CSR_ETH_TX_STREAMER_ENABLE_ADDR
    (void)m2sdr_reg_write(dev, CSR_ETH_TX_STREAMER_ENABLE_ADDR, 0);
#endif
    /* Gateware drains the TX streamer FIFO while disabled; this delay covers a
     * full 256 KiB FIFO at the Ethernet-only 100 MHz sys_clk with margin. */
    usleep(M2SDR_LITEETH_TX_DRAIN_DELAY_US);
    return M2SDR_ERR_OK;
}

int m2sdr_liteeth_set_rx_timeout_recovery(struct m2sdr_dev *dev, bool enable)
{
    if (!dev)
        return M2SDR_ERR_INVAL;
    if (dev->transport != M2SDR_TRANSPORT_LITEETH)
        return M2SDR_ERR_UNSUPPORTED;

    dev->liteeth_rx_timeout_recovery_disabled = enable ? 0 : 1;
    if (!enable)
        dev->liteeth_rx_timeout_recovery_armed = 0;
    else if (dev->liteeth_rx_config_valid)
        dev->liteeth_rx_timeout_recovery_armed = 1;

    return M2SDR_ERR_OK;
}

int m2sdr_liteeth_get_udp_stats(struct m2sdr_dev *dev,
                                struct m2sdr_liteeth_udp_stats *stats)
{
    if (!dev || !stats)
        return M2SDR_ERR_INVAL;
    if (dev->transport != M2SDR_TRANSPORT_LITEETH)
        return M2SDR_ERR_UNSUPPORTED;
#ifdef M2SDR_LITEETH_RDMA
    if (dev->rdma_inited) {
        /* RDMA streams: the counters that have a meaning for them. */
        memset(stats, 0, sizeof(*stats));
        stats->buffer_size    = liteeth_rdma_buffer_size(&dev->rdma);
        stats->buffer_count   = liteeth_rdma_buffer_count(&dev->rdma);
        stats->rx_buffers     = dev->rdma.rx_buffers;
        stats->rx_recv_errors = dev->rdma.rx_errors + dev->rdma_rx_short;
        stats->tx_buffers     = dev->rdma.tx_buffers;
        stats->tx_bytes       = dev->rdma.tx_bytes;
        stats->tx_send_errors = dev->rdma.tx_errors;
        return M2SDR_ERR_OK;
    }
#endif
    if (!dev->udp_inited)
        return M2SDR_ERR_STATE;

    memset(stats, 0, sizeof(*stats));
    stats->buffer_size           = dev->udp.buf_size;
    stats->buffer_count          = dev->udp.buf_count;
    stats->rx_buffers            = dev->udp.rx_buffers;
    stats->rx_ring_full_events   = dev->udp.rx_ring_full_events;
    stats->rx_flushes            = dev->udp.rx_flushes;
    stats->rx_flush_bytes        = dev->udp.rx_flush_bytes;
    stats->rx_kernel_drops       = dev->udp.rx_kernel_drops;
    stats->rx_source_drops       = dev->udp.rx_source_drops;
    stats->rx_timeout_recoveries = dev->udp.rx_timeout_recoveries;
    stats->rx_recv_errors        = dev->udp.rx_recv_errors;
    stats->tx_buffers            = dev->udp.tx_buffers;
    stats->tx_bytes              = dev->udp.tx_bytes;
    stats->tx_send_errors        = dev->udp.tx_send_errors;
    stats->so_rcvbuf_requested   = dev->udp.so_rcvbuf_bytes;
    stats->so_rcvbuf_actual      = dev->udp.so_rcvbuf_actual_bytes;
    stats->so_sndbuf_requested   = dev->udp.so_sndbuf_bytes;
    stats->so_sndbuf_actual      = dev->udp.so_sndbuf_actual_bytes;
    stats->rx_frame_sync_drops   = dev->udp.rx_frame_sync_drops;
    stats->rx_frame_resyncs      = dev->udp.rx_frame_resyncs;
    stats->tx_flow_control       = dev->eth_tx_flow.active;
#ifdef CSR_ETH_TX_STATUS_FIFO_LEVEL_ADDR
    if (dev->eth_tx_flow.active) {
        uint32_t words = 0, drops = 0;

        stats->tx_fifo_bytes = dev->eth_tx_flow.fifo_bytes;
        stats->tx_flow_rate  = (uint64_t)dev->eth_tx_flow.rate;
        stats->tx_flow_waits = dev->eth_tx_flow.waits;
        if (m2sdr_liteeth_tx_flow_read(dev, CSR_ETH_TX_STATUS_FIFO_LEVEL_ADDR, &words) == 0)
            stats->tx_fifo_level = (uint64_t)words * 8u;
        if (m2sdr_liteeth_tx_flow_drops(dev, &drops) == 0)
            stats->tx_fpga_drops = (uint32_t)(drops - dev->eth_tx_drops_base);
    }
#endif
    return M2SDR_ERR_OK;
}

#ifdef USE_LITEUSB
/* LiteUSB streams */
/*-----------------*/

/* Gateware USB3 control (rx_enable/tx_enable): read-modify-write of one bit. */
static int m2sdr_liteusb_set_enable(struct m2sdr_dev *dev, unsigned offset, int enable)
{
    uint32_t control = 0;

    if (m2sdr_reg_read(dev, CSR_USB3_CONTROL_ADDR, &control) != 0)
        return M2SDR_ERR_IO;
    control &= ~(1u << offset);
    control |= (enable ? 1u : 0u) << offset;
    if (m2sdr_reg_write(dev, CSR_USB3_CONTROL_ADDR, control) != 0)
        return M2SDR_ERR_IO;
    return M2SDR_ERR_OK;
}

static int m2sdr_liteusb_stream_open(struct m2sdr_dev *dev, enum m2sdr_direction direction)
{
    if (direction == M2SDR_RX && !dev->usb_rx)
        dev->usb_rx = liteusb_stream_open(dev->usb, LITEUSB_RX_EP, DMA_BUFFER_SIZE,
                                          M2SDR_LITEUSB_RX_BUFFER_COUNT, M2SDR_LITEUSB_RX_BUFS_PER_XFER);
    if (direction == M2SDR_TX && !dev->usb_tx)
        dev->usb_tx = liteusb_stream_open(dev->usb, LITEUSB_TX_EP, DMA_BUFFER_SIZE,
                                          M2SDR_LITEUSB_TX_BUFFER_COUNT, M2SDR_LITEUSB_TX_BUFS_PER_XFER);
    if ((direction == M2SDR_RX && !dev->usb_rx) || (direction == M2SDR_TX && !dev->usb_tx)) {
        /* RX/TX interface already claimed (stream used by another process). */
        if (liteusb_last_error(dev->usb) == LITEUSB_ERROR_BUSY)
            return M2SDR_ERR_STATE;
        return M2SDR_ERR_NO_MEM;
    }
    return M2SDR_ERR_OK;
}

static int m2sdr_liteusb_rx_stream_deactivate(struct m2sdr_dev *dev)
{
    int status = M2SDR_ERR_OK;

    /* Gateware stopped first: no transfer is cancelled while the board is sending. */
    if (m2sdr_liteusb_set_enable(dev, CSR_USB3_CONTROL_RX_ENABLE_OFFSET, 0) != M2SDR_ERR_OK)
        status = M2SDR_ERR_IO;
    if (dev->usb_rx) {
        usleep(M2SDR_LITEUSB_RX_STOP_US);
        if (liteusb_stream_stop(dev->usb_rx) != 0)
            status = M2SDR_ERR_IO;
    }
    if (m2sdr_reg_write(dev, CSR_CROSSBAR_DEMUX_SEL_ADDR, 0) != 0)
        status = M2SDR_ERR_IO;
    return status;
}

/* RX (re)start: the gateware RX enable flushes the device buffered packets and aligns the RX
 * header on the stream start, the endpoint halt clear (liteusb_stream_start) drops the packets
 * sent before and resets the Sequence Numbers: the first received buffer starts a frame. */
static int m2sdr_liteusb_rx_stream_activate(struct m2sdr_dev *dev)
{
    int rc;

    rc = m2sdr_liteusb_rx_stream_deactivate(dev);
    if (rc != M2SDR_ERR_OK)
        return rc;
    if (m2sdr_reg_write(dev, CSR_CROSSBAR_DEMUX_SEL_ADDR, TXRX_PORT_LITEUSB) != 0)
        return M2SDR_ERR_IO;
    /* While the crossbar pointed elsewhere, the RFIC RX FIFO filled with old samples. The
     * disabled RX streamer drains them: wait for it, or they would open the stream, stamped
     * with the time they leave the FIFO. */
    usleep(M2SDR_LITEUSB_RX_START_DRAIN_US);
    if (liteusb_stream_prepare(dev->usb_rx) != 0)
        return M2SDR_ERR_IO;
    rc = m2sdr_liteusb_set_enable(dev, CSR_USB3_CONTROL_RX_ENABLE_OFFSET, 1);
    if (rc != M2SDR_ERR_OK)
        return rc;
    if (liteusb_stream_start(dev->usb_rx) != 0)
        return M2SDR_ERR_IO;
    m2sdr_loss_counters_base(dev, M2SDR_RX);
    return M2SDR_ERR_OK;
}

/* TX stop: submitted buffers sent, then played out (gateware FIFO empty) before disabling. */
static int m2sdr_liteusb_tx_stream_deactivate(struct m2sdr_dev *dev)
{
    int status = M2SDR_ERR_OK;

    m2sdr_loss_counters_freeze_tx(dev);
    if (dev->usb_tx) {
        (void)liteusb_stream_drain(dev->usb_tx, M2SDR_LITEUSB_TX_DRAIN_TIMEOUT_MS);
        for (int i = 0; i < M2SDR_LITEUSB_TX_DRAIN_TIMEOUT_MS; i++) {
            uint32_t status_reg = 0;
            if (m2sdr_reg_read(dev, CSR_USB3_STATUS_ADDR, &status_reg) != 0 ||
                !(status_reg & (1u << CSR_USB3_STATUS_TX_STARTED_OFFSET)))
                break;
            usleep(1000);
        }
        if (liteusb_stream_stop(dev->usb_tx) != 0)
            status = M2SDR_ERR_IO;
    }
    if (m2sdr_reg_write(dev, CSR_CROSSBAR_MUX_SEL_ADDR, 0) != 0)
        status = M2SDR_ERR_IO;
    if (m2sdr_liteusb_set_enable(dev, CSR_USB3_CONTROL_TX_ENABLE_OFFSET, 0) != M2SDR_ERR_OK)
        status = M2SDR_ERR_IO;
    return status;
}

static int m2sdr_liteusb_tx_stream_activate(struct m2sdr_dev *dev)
{
    int rc;

    if (dev->usb_tx)
        (void)liteusb_stream_stop(dev->usb_tx);
    rc = m2sdr_liteusb_set_enable(dev, CSR_USB3_CONTROL_TX_ENABLE_OFFSET, 0);
    if (rc != M2SDR_ERR_OK)
        return rc;
    if (liteusb_stream_prepare(dev->usb_tx) != 0 || liteusb_stream_start(dev->usb_tx) != 0)
        return M2SDR_ERR_IO;
    if (m2sdr_reg_write(dev, CSR_CROSSBAR_MUX_SEL_ADDR, TXRX_PORT_LITEUSB) != 0)
        return M2SDR_ERR_IO;
    rc = m2sdr_liteusb_set_enable(dev, CSR_USB3_CONTROL_TX_ENABLE_OFFSET, 1);
    if (rc == M2SDR_ERR_OK)
        m2sdr_loss_counters_base(dev, M2SDR_TX);
    return rc;
}

static void m2sdr_liteusb_stream_close(struct m2sdr_dev *dev, enum m2sdr_direction direction)
{
    if (direction == M2SDR_RX && dev->usb_rx) {
        liteusb_stream_close(dev->usb_rx);
        dev->usb_rx = NULL;
    }
    if (direction == M2SDR_TX && dev->usb_tx) {
        liteusb_stream_close(dev->usb_tx);
        dev->usb_tx = NULL;
    }
}

static int m2sdr_liteusb_stream_stats(struct m2sdr_dev *dev,
                                      enum m2sdr_direction direction,
                                      struct m2sdr_stream_stats *stats)
{
    struct liteusb_stream *s = direction == M2SDR_RX ? dev->usb_rx : dev->usb_tx;
    struct liteusb_stream_stats usb;

    if (!s)
        return M2SDR_ERR_STATE;
    liteusb_stream_get_stats(s, &usb);

    stats->transport    = M2SDR_TRANSPORT_KIND_LITEUSB;
    stats->direction    = direction;
    stats->buffer_size  = liteusb_stream_buffer_size(s);
    stats->buffer_count = liteusb_stream_buffer_count(s);
    if (direction == M2SDR_RX) {
        stats->rx_buffers     = usb.buffers;
        stats->rx_recv_errors = usb.errors;
    } else {
        stats->tx_buffers     = usb.buffers;
        stats->tx_send_errors = usb.errors;
    }
    m2sdr_loss_counters_stats(dev, direction, stats);
    return M2SDR_ERR_OK;
}
#endif

/* Public API */
/*------------*/

/* Sends the buffer of m2sdr_liteeth_next_write_buffer(). */
static int m2sdr_liteeth_write_submit(struct m2sdr_dev *dev)
{
#ifdef M2SDR_LITEETH_RDMA
    if (dev->rdma_inited) {
        if (liteeth_rdma_write_submit(&dev->rdma) < 0)
            return M2SDR_ERR_IO;
        liteeth_rdma_process(&dev->rdma, 0);
        /* Reliable Connection: paced by the board. */
        if (!dev->rdma.cfg.tx_reliable)
            m2sdr_eth_flow_wait(&dev->eth_tx_flow, liteeth_rdma_buffer_size(&dev->rdma));
        return M2SDR_ERR_OK;
    }
#endif
    if (liteeth_udp_write_submit(&dev->udp) < 0)
        return M2SDR_ERR_IO;
    m2sdr_eth_flow_wait(&dev->eth_tx_flow, dev->udp.buf_size);
    return M2SDR_ERR_OK;
}

int m2sdr_sync_config(struct m2sdr_dev *dev,
                      enum m2sdr_direction direction,
                      enum m2sdr_format format,
                      unsigned num_buffers,
                      unsigned buffer_size,
                      unsigned num_transfers,
                      unsigned timeout_ms)
{
    if (dev)
        dev->rx_grid_valid = 0; /* The RX sample grid restarts from the next stamp. */
    (void)num_transfers;
    if (!dev)
        return M2SDR_ERR_INVAL;
    if (direction != M2SDR_RX && direction != M2SDR_TX)
        return M2SDR_ERR_INVAL;

    /* The current backends stream fixed-size DMA payloads. The public API
     * keeps buffer sizes in samples to stay format-centric. Cheap argument
     * validation runs first; the exact sample-count check against the DMA
     * payload needs the ring geometry, which on LitePCIe is only known once
     * litepcie_dma_init() has read it from the kernel, so there it runs
     * after the init. The other transports use the compile-time size. */
    if (!m2sdr_sample_size(format))
        return M2SDR_ERR_UNSUPPORTED;
    if (buffer_size == 0)
        return M2SDR_ERR_INVAL;

    int rc;
    if (dev->transport != M2SDR_TRANSPORT_LITEPCIE) {
        rc = m2sdr_check_buffer_size(format, buffer_size,
                                     m2sdr_stream_payload_bytes(dev, direction, format));
        if (rc != M2SDR_ERR_OK)
            return rc;
    }

    if (dev->transport == M2SDR_TRANSPORT_LITEPCIE) {
        struct litepcie_dma_ctrl *dma = (direction == M2SDR_RX) ? &dev->rx_dma : &dev->tx_dma;
        memset(dma, 0, sizeof(*dma));

        if (direction == M2SDR_RX)
            dma->use_writer = 1;
        else
            dma->use_reader = 1;

        if (litepcie_dma_init(dma, dev->device_path, dev->zero_copy ? 1 : 0) < 0)
            return M2SDR_ERR_IO;

        rc = m2sdr_check_buffer_size(format, buffer_size,
                                     m2sdr_stream_payload_bytes(dev, direction, format));
        if (rc != M2SDR_ERR_OK) {
            litepcie_dma_cleanup(dma);
            memset(dma, 0, sizeof(*dma));
            return rc;
        }

        if (direction == M2SDR_RX) {
            dma->writer_enable = 1;
            if (dev->zero_copy) {
                litepcie_dma_writer(dma->fds.fd, 0,
                                    &dma->writer_hw_count, &dma->writer_sw_count);
                dev->rx_user_count = dma->writer_sw_count;
                dev->rx_release_count = dma->writer_sw_count;
            }
        } else {
            dma->reader_enable = 1;
            if (dev->zero_copy) {
                litepcie_dma_reader(dma->fds.fd, 0,
                                    &dma->reader_hw_count, &dma->reader_sw_count);
                dev->tx_user_count = dma->reader_sw_count;
                dev->tx_submit_count = dma->reader_sw_count;
                /* Start from an empty ring: what a previous stream left would be sent again. */
                if (dma->buf_wr)
                    memset(dma->buf_wr, 0, (size_t)dma->mmap_dma_info.dma_tx_buf_count *
                                           dma->mmap_dma_info.dma_tx_buf_size);
                dev->tx_clean_count = dma->reader_sw_count;
            }
        }

        if (direction == M2SDR_RX) {
            m2sdr_store_stream_config(dev, direction, format, buffer_size, timeout_ms);

            if (!dev->rx_header_enable) {
                if (m2sdr_reg_write(dev, CSR_HEADER_RX_CONTROL_ADDR,
                    (1 << CSR_HEADER_RX_CONTROL_ENABLE_OFFSET) |
                    (0 << CSR_HEADER_RX_CONTROL_HEADER_ENABLE_OFFSET)) != 0)
                    return M2SDR_ERR_IO;
            }
            if (m2sdr_reg_write(dev, CSR_CROSSBAR_DEMUX_SEL_ADDR, 0) != 0)
                return M2SDR_ERR_IO;
        } else {
            m2sdr_store_stream_config(dev, direction, format, buffer_size, timeout_ms);
        }
    } else if (dev->transport == M2SDR_TRANSPORT_LITEETH) {
        const uint16_t listen_port = 2345;
        struct m2sdr_liteeth_rx_stream_config eth_rx_config;
        int eth_rx_needs_activate = 0;

        m2sdr_liteeth_rx_stream_config_init(&eth_rx_config);

        if (direction == M2SDR_RX) {
            m2sdr_store_stream_config(dev, direction, format, buffer_size, timeout_ms);

            if (!dev->rx_header_enable) {
                if (m2sdr_reg_write(dev, CSR_HEADER_RX_CONTROL_ADDR,
                    (1 << CSR_HEADER_RX_CONTROL_ENABLE_OFFSET) |
                    (0 << CSR_HEADER_RX_CONTROL_HEADER_ENABLE_OFFSET)) != 0)
                    return M2SDR_ERR_IO;
            }

            eth_rx_config.mode = M2SDR_LITEETH_RX_MODE_UDP;
            eth_rx_needs_activate = 1;
        }

        /* One UDP buffer per FPGA frame: the payload, plus the header when it is enabled. Both
         * directions share the buffers, so they must agree on the size. */
        size_t udp_buffer_bytes = (size_t)buffer_size * m2sdr_sample_size(format);
        if (direction == M2SDR_RX ? dev->rx_header_enable : dev->tx_header_enable)
            udp_buffer_bytes += M2SDR_DMA_HEADER_SIZE;
        if (dev->udp_inited && liteeth_udp_buffer_size(&dev->udp) != udp_buffer_bytes)
            return M2SDR_ERR_INVAL;

        if (dev->rdma_inited || (!dev->udp_inited && m2sdr_liteeth_rdma_wanted(dev))) {
            /* RDMA queue pairs in place of the UDP socket. A buffer is a frame of the board:
             * the samples of the caller, plus the header when they do not include it. */
            size_t rdma_buffer_bytes = (size_t)buffer_size * m2sdr_sample_size(format);
            if (direction == M2SDR_RX ? (dev->rx_header_enable && dev->rx_strip_header) : dev->tx_header_enable)
                rdma_buffer_bytes += M2SDR_DMA_HEADER_SIZE;
#ifdef M2SDR_LITEETH_RDMA
            rc = m2sdr_liteeth_rdma_open(dev, rdma_buffer_bytes, num_buffers);
            if (rc != M2SDR_ERR_OK)
                return rc;
#else
            return m2sdr_liteeth_rdma_open(dev, rdma_buffer_bytes, num_buffers); /* Not built in. */
#endif
        } else if (!dev->udp_inited) {
            if (liteeth_udp_init(&dev->udp,
                                 NULL, listen_port,
                                 dev->eth_ip, listen_port,
                                 1, 1,
                                 udp_buffer_bytes,
                                 num_buffers ? num_buffers : 0,
                                 0) < 0) {
                return M2SDR_ERR_IO;
            }
            (void)liteeth_udp_set_so_rcvbuf(&dev->udp, M2SDR_LITEETH_DEFAULT_SOCKET_BUFFER_BYTES);
            (void)liteeth_udp_set_so_sndbuf(&dev->udp, M2SDR_LITEETH_DEFAULT_SOCKET_BUFFER_BYTES);
            (void)liteeth_udp_set_rx_source_filter(&dev->udp, dev->eth_ip, 0);
            dev->udp_inited = 1;
        }

        if (eth_rx_needs_activate) {
            /* The board sends to the port the socket got: the default one, or a free one
             * when another board or another program already receives on it. */
            if (dev->udp_inited)
                eth_rx_config.udp_port = liteeth_udp_listen_port(&dev->udp);
            rc = m2sdr_liteeth_rx_stream_prepare(dev, &eth_rx_config);
            if (rc != M2SDR_ERR_OK)
                return rc;

            /* With the RX header, the frames start with its sync word: buffers aligned on it,
             * whatever the datagram the reception starts on and through lost datagrams. */
            if (dev->udp_inited)
                liteeth_udp_set_rx_frame_sync(&dev->udp, dev->rx_header_enable,
                                              M2SDR_DMA_HEADER_SYNC_WORD);
            m2sdr_liteeth_flush_rx(dev);
            rc = m2sdr_liteeth_rx_stream_activate(dev, &eth_rx_config);
            if (rc != M2SDR_ERR_OK)
                return rc;
            dev->liteeth_rx_config = eth_rx_config;
            dev->liteeth_rx_config_valid = 1;
            dev->liteeth_rx_timeout_recovery_armed = 1;
        }

        if (direction == M2SDR_TX) {
            (void)m2sdr_liteeth_tx_stream_deactivate(dev);

            rc = m2sdr_liteeth_tx_stream_activate(dev);
            if (rc != M2SDR_ERR_OK)
                return rc;
            m2sdr_store_stream_config(dev, direction, format, buffer_size, timeout_ms);
        }
#ifdef USE_LITEUSB
    } else if (dev->transport == M2SDR_TRANSPORT_LITEUSB) {
        rc = m2sdr_liteusb_stream_open(dev, direction);
        if (rc != M2SDR_ERR_OK)
            return rc;
        m2sdr_store_stream_config(dev, direction, format, buffer_size, timeout_ms);
        if (direction == M2SDR_RX) {
            if (!dev->rx_header_enable) {
                if (m2sdr_reg_write(dev, CSR_HEADER_RX_CONTROL_ADDR,
                    (1 << CSR_HEADER_RX_CONTROL_ENABLE_OFFSET) |
                    (0 << CSR_HEADER_RX_CONTROL_HEADER_ENABLE_OFFSET)) != 0)
                    return M2SDR_ERR_IO;
            }
            rc = m2sdr_liteusb_rx_stream_activate(dev);
        } else {
            rc = m2sdr_liteusb_tx_stream_activate(dev);
        }
        if (rc != M2SDR_ERR_OK)
            return rc;
#endif
    } else {
        return M2SDR_ERR_UNSUPPORTED;
    }

    return M2SDR_ERR_OK;
}

void m2sdr_sync_params_init(struct m2sdr_sync_params *params)
{
    if (!params)
        return;
    memset(params, 0, sizeof(*params));
    params->timeout_ms = 1000;
    params->format = M2SDR_FORMAT_SC16_Q11;
}

void m2sdr_stream_config_init(m2sdr_stream_config_t *config)
{
    m2sdr_sync_params_init(config);
}

int m2sdr_sync_config_ex(struct m2sdr_dev *dev, const struct m2sdr_sync_params *params)
{
    if (!dev || !params)
        return M2SDR_ERR_INVAL;
    if (params->direction != M2SDR_RX && params->direction != M2SDR_TX)
        return M2SDR_ERR_INVAL;

    dev->zero_copy = params->zero_copy ? 1 : 0;
    if (params->direction == M2SDR_RX) {
        int rc = m2sdr_set_rx_header(dev, params->rx_header_enable, params->rx_strip_header);
        if (rc != M2SDR_ERR_OK)
            return rc;
    } else {
        int rc = m2sdr_set_tx_header(dev, params->tx_header_enable);
        if (rc != M2SDR_ERR_OK)
            return rc;
    }

    return m2sdr_sync_config(dev,
                             params->direction,
                             params->format,
                             params->num_buffers,
                             params->buffer_size,
                             params->num_transfers,
                             params->timeout_ms);
}

int m2sdr_stream_configure(struct m2sdr_dev *dev, const m2sdr_stream_config_t *config)
{
    return m2sdr_sync_config_ex(dev, config);
}

int m2sdr_stream_get_info(struct m2sdr_dev *dev,
                          enum m2sdr_direction direction,
                          struct m2sdr_stream_info *info)
{
    enum m2sdr_format format;
    unsigned sample_sz;
    unsigned payload_bytes;

    if (!dev || !info)
        return M2SDR_ERR_INVAL;
    if (direction != M2SDR_RX && direction != M2SDR_TX)
        return M2SDR_ERR_INVAL;
    if (direction == M2SDR_RX && !dev->rx_configured)
        return M2SDR_ERR_STATE;
    if (direction == M2SDR_TX && !dev->tx_configured)
        return M2SDR_ERR_STATE;

    memset(info, 0, sizeof(*info));

    format = direction == M2SDR_RX ? dev->rx_format : dev->tx_format;
    sample_sz = m2sdr_sample_size(format);
    if (!sample_sz)
        return M2SDR_ERR_UNSUPPORTED;
    payload_bytes = m2sdr_stream_payload_bytes(dev, direction, format);

    if (dev->transport == M2SDR_TRANSPORT_LITEPCIE) {
        struct litepcie_dma_ctrl *dma = direction == M2SDR_RX ? &dev->rx_dma : &dev->tx_dma;
        info->buffer_bytes = payload_bytes;
        if (direction == M2SDR_RX) {
            info->buffer_count = dma->mmap_dma_info.dma_rx_buf_count;
            info->buffer_stride = dma->mmap_dma_info.dma_rx_buf_size;
            info->buffer_base = dma->buf_rd;
        } else {
            info->buffer_count = dma->mmap_dma_info.dma_tx_buf_count;
            info->buffer_stride = dma->mmap_dma_info.dma_tx_buf_size;
            info->buffer_base = dma->buf_wr;
        }
        if (!info->buffer_count)
            info->buffer_count = DMA_BUFFER_COUNT;
        if (!info->buffer_stride)
            info->buffer_stride = DMA_BUFFER_SIZE;
        return M2SDR_ERR_OK;
    }

    if (dev->transport == M2SDR_TRANSPORT_LITEETH) {
        info->buffer_bytes = (direction == M2SDR_RX ? dev->rx_buffer_size : dev->tx_buffer_size) * sample_sz;
        if (dev->udp_inited) {
            info->buffer_count = dev->udp.buf_count;
            info->buffer_stride = dev->udp.buf_size;
            info->buffer_base = direction == M2SDR_RX ? (void *)dev->udp.buf_rd : (void *)dev->udp.buf_wr;
        }
#ifdef M2SDR_LITEETH_RDMA
        if (dev->rdma_inited) {
            info->buffer_count  = liteeth_rdma_buffer_count(&dev->rdma);
            info->buffer_stride = liteeth_rdma_buffer_size(&dev->rdma);
            info->buffer_base   = direction == M2SDR_RX ? (void *)dev->rdma.buf_rd : (void *)dev->rdma.buf_wr;
        }
#endif
        return M2SDR_ERR_OK;
    }

#ifdef USE_LITEUSB
    if (dev->transport == M2SDR_TRANSPORT_LITEUSB) {
        struct liteusb_stream *s = direction == M2SDR_RX ? dev->usb_rx : dev->usb_tx;
        info->buffer_bytes  = payload_bytes;
        info->buffer_count  = liteusb_stream_buffer_count(s);
        info->buffer_stride = liteusb_stream_buffer_size(s);
        info->buffer_base   = liteusb_stream_buffer_base(s);
        return M2SDR_ERR_OK;
    }
#endif

    return M2SDR_ERR_UNSUPPORTED;
}

static int m2sdr_pcie_stats_fd(struct m2sdr_dev *dev,
                               enum m2sdr_direction direction)
{
    if (direction == M2SDR_RX && dev->rx_configured && dev->rx_dma.fds.fd >= 0)
        return dev->rx_dma.fds.fd;
    if (direction == M2SDR_TX && dev->tx_configured && dev->tx_dma.fds.fd >= 0)
        return dev->tx_dma.fds.fd;
    if (dev->fd >= 0)
        return dev->fd;
    return -1;
}

static int m2sdr_pcie_stream_stats(struct m2sdr_dev *dev,
                                   enum m2sdr_direction direction,
                                   bool clear,
                                   struct m2sdr_stream_stats *stats)
{
    struct litepcie_ioctl_dma_stats kstats;
    int fd = m2sdr_pcie_stats_fd(dev, direction);

    if (fd < 0)
        return M2SDR_ERR_STATE;

    memset(&kstats, 0, sizeof(kstats));
    kstats.direction = (direction == M2SDR_RX) ?
        LITEPCIE_DMA_STATS_WRITER : LITEPCIE_DMA_STATS_READER;
    kstats.clear = clear ? 1 : 0;

    if (ioctl(fd, LITEPCIE_IOCTL_DMA_STATS, &kstats) < 0) {
        if (errno == ENOTTY || errno == ENODEV || errno == ENOSYS)
            return M2SDR_ERR_UNSUPPORTED;
        if (errno == EINVAL || errno == EFAULT)
            return M2SDR_ERR_INVAL;
        return M2SDR_ERR_IO;
    }

    if (!stats)
        return M2SDR_ERR_OK;

    stats->transport       = M2SDR_TRANSPORT_KIND_LITEPCIE;
    stats->direction       = direction;
    stats->buffer_size     = (size_t)kstats.buffer_size;
    stats->buffer_count    = (size_t)kstats.buffer_count;
    stats->hw_count        = kstats.hw_count;
    stats->sw_count        = kstats.sw_count;
    stats->ring_level      = kstats.ring_level;
    stats->ring_high_water = kstats.ring_high_water;
    stats->overflow_events = kstats.overflow_events;
    stats->overflow_buffers = kstats.overflow_buffers;
    stats->underflow_events = kstats.underflow_events;
    stats->underflow_buffers = kstats.underflow_buffers;

    if (direction == M2SDR_RX) {
        stats->overflow_events += dev->pcie_rx_overflow_events;
        stats->overflow_buffers += dev->pcie_rx_overflow_buffers;
        stats->rx_buffers = kstats.hw_count >= 0 ? (uint64_t)kstats.hw_count : 0;
    } else {
        stats->underflow_events += dev->pcie_tx_underflow_events;
        stats->underflow_buffers += dev->pcie_tx_underflow_buffers;
        stats->tx_buffers = kstats.sw_count >= 0 ? (uint64_t)kstats.sw_count : 0;
    }

    return M2SDR_ERR_OK;
}

static int m2sdr_liteeth_stream_stats(struct m2sdr_dev *dev,
                                      enum m2sdr_direction direction,
                                      struct m2sdr_stream_stats *stats)
{
    struct m2sdr_liteeth_udp_stats udp;

    if (dev->rdma_inited)
        return m2sdr_liteeth_rdma_stream_stats(dev, direction, stats);
    if (!dev->udp_inited)
        return M2SDR_ERR_STATE;

    if (m2sdr_liteeth_get_udp_stats(dev, &udp) != M2SDR_ERR_OK)
        return M2SDR_ERR_IO;

    stats->transport       = M2SDR_TRANSPORT_KIND_LITEETH;
    stats->direction       = direction;
    stats->buffer_size     = udp.buffer_size;
    stats->buffer_count    = udp.buffer_count;
    stats->rx_buffers      = udp.rx_buffers;
    stats->tx_buffers      = udp.tx_buffers;
    stats->rx_kernel_drops = udp.rx_kernel_drops;
    stats->rx_source_drops = udp.rx_source_drops;
    stats->rx_ring_full_events = udp.rx_ring_full_events;
    stats->rx_timeout_recoveries = udp.rx_timeout_recoveries;
    stats->rx_recv_errors  = udp.rx_recv_errors;
    stats->tx_send_errors  = udp.tx_send_errors;

    if (direction == M2SDR_RX) {
        stats->overflow_events =
            udp.rx_kernel_drops + udp.rx_ring_full_events + udp.rx_frame_resyncs;
        stats->overflow_buffers =
            udp.rx_kernel_drops + udp.rx_ring_full_events + udp.rx_frame_resyncs;
    }
    m2sdr_loss_counters_stats(dev, direction, stats);

    return M2SDR_ERR_OK;
}

int m2sdr_get_stream_stats(struct m2sdr_dev *dev,
                           enum m2sdr_direction direction,
                           struct m2sdr_stream_stats *stats)
{
    if (!dev || !stats)
        return M2SDR_ERR_INVAL;
    if (direction != M2SDR_RX && direction != M2SDR_TX)
        return M2SDR_ERR_INVAL;

    memset(stats, 0, sizeof(*stats));

    if (dev->transport == M2SDR_TRANSPORT_LITEPCIE)
        return m2sdr_pcie_stream_stats(dev, direction, false, stats);
    if (dev->transport == M2SDR_TRANSPORT_LITEETH)
        return m2sdr_liteeth_stream_stats(dev, direction, stats);
#ifdef USE_LITEUSB
    if (dev->transport == M2SDR_TRANSPORT_LITEUSB)
        return m2sdr_liteusb_stream_stats(dev, direction, stats);
#endif

    return M2SDR_ERR_UNSUPPORTED;
}

int m2sdr_clear_stream_stats(struct m2sdr_dev *dev,
                             enum m2sdr_direction direction)
{
    if (!dev)
        return M2SDR_ERR_INVAL;
    if (direction != M2SDR_RX && direction != M2SDR_TX)
        return M2SDR_ERR_INVAL;

    if (dev->transport == M2SDR_TRANSPORT_LITEPCIE) {
        int rc = m2sdr_pcie_stream_stats(dev, direction, true, NULL);

        if (rc != M2SDR_ERR_OK)
            return rc;
        if (direction == M2SDR_RX) {
            dev->pcie_rx_overflow_events = 0;
            dev->pcie_rx_overflow_buffers = 0;
        } else {
            dev->pcie_tx_underflow_events = 0;
            dev->pcie_tx_underflow_buffers = 0;
        }
        return M2SDR_ERR_OK;
    }

    if (dev->transport == M2SDR_TRANSPORT_LITEETH)
        return M2SDR_ERR_UNSUPPORTED;

    return M2SDR_ERR_UNSUPPORTED;
}

int m2sdr_stream_deactivate(struct m2sdr_dev *dev, enum m2sdr_direction direction)
{
    if (!dev)
        return M2SDR_ERR_INVAL;
    if (direction != M2SDR_RX && direction != M2SDR_TX)
        return M2SDR_ERR_INVAL;
    if (direction == M2SDR_TX)
        m2sdr_tx_timed_reset(dev);
    else
        m2sdr_tx_timed_set_rx_time(dev, 0, 0);

    if (dev->transport == M2SDR_TRANSPORT_LITEPCIE) {
        /* Also clear the local enable flags: the wait helpers pass them to
         * the kernel on every poll and would silently re-enable the DMA. */
        if (direction == M2SDR_RX && dev->rx_configured) {
            dev->rx_dma.writer_enable = 0;
            litepcie_dma_writer(dev->rx_dma.fds.fd, 0,
                                &dev->rx_dma.writer_hw_count,
                                &dev->rx_dma.writer_sw_count);
        } else if (direction == M2SDR_TX && dev->tx_configured) {
            dev->tx_dma.reader_enable = 0;
            litepcie_dma_reader(dev->tx_dma.fds.fd, 0,
                                &dev->tx_dma.reader_hw_count,
                                &dev->tx_dma.reader_sw_count);
        }
        return M2SDR_ERR_OK;
    }

    if (dev->transport == M2SDR_TRANSPORT_LITEETH) {
        if (direction == M2SDR_RX)
            return m2sdr_liteeth_rx_stream_deactivate(dev);
        return m2sdr_liteeth_tx_stream_deactivate(dev);
    }

#ifdef USE_LITEUSB
    if (dev->transport == M2SDR_TRANSPORT_LITEUSB) {
        if (direction == M2SDR_RX)
            return dev->rx_configured ? m2sdr_liteusb_rx_stream_deactivate(dev) : M2SDR_ERR_OK;
        return dev->tx_configured ? m2sdr_liteusb_tx_stream_deactivate(dev) : M2SDR_ERR_OK;
    }
#endif

    return M2SDR_ERR_UNSUPPORTED;
}

int m2sdr_stream_activate(struct m2sdr_dev *dev, enum m2sdr_direction direction)
{
    if (!dev)
        return M2SDR_ERR_INVAL;
    dev->rx_grid_valid = 0; /* The RX sample grid restarts from the next stamp. */
    if (direction != M2SDR_RX && direction != M2SDR_TX)
        return M2SDR_ERR_INVAL;
    /* The timed TX stream restarts (m2sdr_tx_timed_start()); a new RX stream has no RX time yet. */
    if (direction == M2SDR_TX)
        m2sdr_tx_timed_reset(dev);
    else
        m2sdr_tx_timed_set_rx_time(dev, 0, 0);

    if (dev->transport == M2SDR_TRANSPORT_LITEPCIE) {
        /* The kernel clears its ring counters across a stop/start cycle, so
         * the userspace counters must be resynced or the ring arithmetic in
         * the wait helpers never matches again (RX then times out forever). */
        if (direction == M2SDR_RX && dev->rx_configured) {
            struct litepcie_dma_ctrl *dma = &dev->rx_dma;
            dma->writer_enable = 1;
            if (dev->zero_copy) {
                litepcie_dma_writer(dma->fds.fd, 1,
                                    &dma->writer_hw_count,
                                    &dma->writer_sw_count);
                dev->rx_user_count = dma->writer_hw_count;
                dev->rx_release_count = dma->writer_hw_count;
            }
        } else if (direction == M2SDR_TX && dev->tx_configured) {
            struct litepcie_dma_ctrl *dma = &dev->tx_dma;
            dma->reader_enable = 1;
            if (dev->zero_copy) {
                litepcie_dma_reader(dma->fds.fd, 1,
                                    &dma->reader_hw_count,
                                    &dma->reader_sw_count);
                dev->tx_user_count = dma->reader_hw_count;
                dev->tx_submit_count = dma->reader_hw_count;
                /* Start from an empty ring: what a previous stream left would be sent again. */
                if (dma->buf_wr)
                    memset(dma->buf_wr, 0, (size_t)dma->mmap_dma_info.dma_tx_buf_count *
                                           dma->mmap_dma_info.dma_tx_buf_size);
                dev->tx_clean_count = dma->reader_hw_count;
            }
        } else {
            return M2SDR_ERR_STATE;
        }
        return M2SDR_ERR_OK;
    }

    if (dev->transport == M2SDR_TRANSPORT_LITEETH) {
        if (direction == M2SDR_RX) {
            if (!dev->liteeth_rx_config_valid)
                return M2SDR_ERR_STATE;
            return m2sdr_liteeth_rx_stream_activate(dev, &dev->liteeth_rx_config);
        }
        return m2sdr_liteeth_tx_stream_activate(dev);
    }

#ifdef USE_LITEUSB
    if (dev->transport == M2SDR_TRANSPORT_LITEUSB) {
        if (direction == M2SDR_RX)
            return dev->rx_configured ? m2sdr_liteusb_rx_stream_activate(dev) : M2SDR_ERR_STATE;
        return dev->tx_configured ? m2sdr_liteusb_tx_stream_activate(dev) : M2SDR_ERR_STATE;
    }
#endif

    return M2SDR_ERR_UNSUPPORTED;
}

int m2sdr_stream_release(struct m2sdr_dev *dev, enum m2sdr_direction direction)
{
    if (!dev)
        return M2SDR_ERR_INVAL;
    if (direction != M2SDR_RX && direction != M2SDR_TX)
        return M2SDR_ERR_INVAL;

    if (dev->transport == M2SDR_TRANSPORT_LITEPCIE) {
        if (direction == M2SDR_RX && dev->rx_configured) {
            (void)m2sdr_stream_deactivate(dev, direction);
            litepcie_dma_cleanup(&dev->rx_dma);
            dev->rx_configured = 0;
        } else if (direction == M2SDR_TX && dev->tx_configured) {
            (void)m2sdr_stream_deactivate(dev, direction);
            litepcie_dma_cleanup(&dev->tx_dma);
            dev->tx_configured = 0;
        }
        return M2SDR_ERR_OK;
    }

    if (dev->transport == M2SDR_TRANSPORT_LITEETH) {
        if (direction == M2SDR_RX && dev->rx_configured) {
            (void)m2sdr_liteeth_rx_stream_deactivate(dev);
            dev->rx_configured = 0;
        } else if (direction == M2SDR_TX && dev->tx_configured) {
            (void)m2sdr_liteeth_tx_stream_deactivate(dev);
            dev->tx_configured = 0;
        }
        if (!dev->rx_configured && !dev->tx_configured && dev->udp_inited) {
            liteeth_udp_cleanup(&dev->udp);
            dev->udp_inited = 0;
        }
        if (!dev->rx_configured && !dev->tx_configured)
            m2sdr_liteeth_rdma_close(dev);
        return M2SDR_ERR_OK;
    }

#ifdef USE_LITEUSB
    if (dev->transport == M2SDR_TRANSPORT_LITEUSB) {
        if (direction == M2SDR_RX && dev->rx_configured) {
            (void)m2sdr_liteusb_rx_stream_deactivate(dev);
            dev->rx_configured = 0;
        } else if (direction == M2SDR_TX && dev->tx_configured) {
            (void)m2sdr_liteusb_tx_stream_deactivate(dev);
            dev->tx_configured = 0;
        }
        m2sdr_liteusb_stream_close(dev, direction);
        return M2SDR_ERR_OK;
    }
#endif

    return M2SDR_ERR_UNSUPPORTED;
}

void m2sdr_stream_cleanup(struct m2sdr_dev *dev)
{
    if (!dev)
        return;

    if (dev->transport == M2SDR_TRANSPORT_LITEPCIE) {
        if (dev->rx_configured)
            litepcie_dma_cleanup(&dev->rx_dma);
        if (dev->tx_configured)
            litepcie_dma_cleanup(&dev->tx_dma);
    } else if (dev->transport == M2SDR_TRANSPORT_LITEETH) {
        if (dev->rx_configured)
            (void)m2sdr_liteeth_rx_stream_deactivate(dev);
        if (dev->tx_configured)
            (void)m2sdr_liteeth_tx_stream_deactivate(dev);
        m2sdr_liteeth_rdma_close(dev);
        dev->liteeth_rx_config_valid = 0;
        dev->liteeth_rx_timeout_recovery_armed = 0;
    }
#ifdef USE_LITEUSB
    else if (dev->transport == M2SDR_TRANSPORT_LITEUSB) {
        if (dev->rx_configured)
            (void)m2sdr_liteusb_rx_stream_deactivate(dev);
        if (dev->tx_configured)
            (void)m2sdr_liteusb_tx_stream_deactivate(dev);
        m2sdr_liteusb_stream_close(dev, M2SDR_RX);
        m2sdr_liteusb_stream_close(dev, M2SDR_TX);
    }
#endif

    dev->rx_configured = 0;
    dev->tx_configured = 0;
}

static int64_t pcie_live_cursor(struct m2sdr_dev *dev, uint32_t loop_status_addr,
                                int64_t stale, int64_t buf_count);

/* The RFIC DMA writes each buffer's header at buffer START, before the completion cursor
 * increments, so slot (rx_user_count)%count already holds the in-flight header when the host is
 * caught up -- monitoring it would wait a full ring. Slot (rx_user_count + OFFSET)%count instead
 * changes exactly when the wanted buffer completes (the device starts the next one): offset 1.
 * It was 2 while the completion count was one buffer behind (the DMA status is the position of
 * the last buffer written, read as a number of buffers): the buffer delivered was then the one
 * before the last complete one. */
static const int m2sdr_rx_slot_offset = 1;

/* Low-latency zero-copy RX wait. With M2SDR_RX_WAIT=mwaitx on an MWAITX-capable CPU, sleep on
 * the next RX ring slot's DMA-header cache line and wake the instant the device DMA-writes that
 * buffer -- a coherent DMA write wakes MWAITX ~sub-us later with no spin and no CSR/PCIe traffic;
 * the default everywhere is poll(). OPT-IN because the slot offset above is empirically tuned
 * and so far validated on one bench. The window between MONITORX and MWAITX MUST stay
 * syscall-free (a syscall disarms the monitor), so the freshness re-check is a PURE load of the
 * header timestamp. rx_user_count indexes the slot get_buffer() delivers next, i.e. exactly the
 * one about to be written, so the monitored line is always correct. Decision is lazy-initialized
 * once. */
static void m2sdr_rx_wait_next(struct m2sdr_dev *dev, struct litepcie_dma_ctrl *dma,
                               int64_t buffer_count, int wait_ms)
{
    if (!dev->rx_wait_initialized) {
        const char *mode = getenv("M2SDR_RX_WAIT");
        int want_mwaitx = mode && !strcmp(mode, "mwaitx");
        if (!want_mwaitx || !m2sdr_mwaitx_supported()) {
            dev->rx_wait_mwaitx = 0;
        } else {
            uint64_t hz = m2sdr_tsc_hz();
            /* Safety-net timeout for a missed monitor wake (rare; the monitor normally fires ~one
             * buffer period after arming). This is a fixed coarse bound, not derived from the ring,
             * so on a very small ring at a very high sample rate it can exceed the count/2 overflow
             * budget; the low-latency path therefore relies on the monitor firing (measured ~100%),
             * with the timeout only bounding how long a rare miss goes unnoticed. */
            const double to_us = 100.0;
            dev->rx_mwaitx_timeout_cycles = hz ? (uint32_t)((double)hz * to_us * 1e-6) : 1000000u;
            dev->rx_wait_mwaitx = 1;
        }
        dev->rx_wait_initialized = 1;
    }

    /* buffer_count must exceed the slot offset, else (rx_user_count + offset) % buffer_count aliases
     * the slot get_buffer() delivers next (the in-flight one), so MONITORX would arm the buffer being
     * written now and never wake on the wanted completion -- fall back to poll() on such tiny rings. */
    if (dev->rx_wait_mwaitx && buffer_count > m2sdr_rx_slot_offset) {
        int64_t mon_idx = (dev->rx_user_count + m2sdr_rx_slot_offset) % buffer_count;
        const char *slot = dma->buf_rd + mon_idx * (int64_t)dma->mmap_dma_info.dma_rx_buf_size;
        const volatile uint64_t *ts = (const volatile uint64_t *)(const void *)(slot + 8);
        uint64_t ref = *ts;              /* current header ts of the slot to be written next */
        m2sdr_monitorx(slot);
        if (*ts == ref)                  /* nothing raced in after arming -> wait for the write */
            m2sdr_mwaitx(2, 0, dev->rx_mwaitx_timeout_cycles);
    } else {
        (void)poll(&dma->fds, 1, wait_ms);
    }
}

/* PCIe sync helpers wait for the next DMA ring entry and enforce the public
 * timeout semantics in milliseconds. */
static int m2sdr_wait_rx_buffer(struct m2sdr_dev *dev, char **buf, unsigned timeout_ms)
{
    int64_t start = get_time_ms();

    if (dev->zero_copy) {
        struct litepcie_dma_ctrl *dma = &dev->rx_dma;

        for (;;) {
            litepcie_dma_writer(dma->fds.fd, dma->writer_enable,
                                &dma->writer_hw_count, &dma->writer_sw_count);
            int64_t buffer_count = dma->mmap_dma_info.dma_rx_buf_count;
            if (buffer_count <= 0)
                return M2SDR_ERR_STATE;

            int64_t writer = dma->writer_hw_count;
            if ((writer - dev->rx_user_count) <= 0) {
                /* Nothing pending per the IRQ-updated count: consult the LIVE writer cursor
                 * once before blocking, so a buffer the hardware has already written is
                 * delivered up to dma_buffer_per_irq buffers sooner (no wait for the next DMA
                 * interrupt). Kept OFF the hot path on purpose: when the stale count already
                 * shows work, the CSR read (an ioctl + non-posted PCIe read) would otherwise
                 * cost every delivered buffer. */
                writer = pcie_live_cursor(dev, CSR_PCIE_DMA0_WRITER_TABLE_LOOP_STATUS_ADDR,
                                          writer, buffer_count);
            }

            if ((writer - dev->rx_release_count) > (buffer_count / 2)) {
                dev->pcie_rx_overflow_events++;
                dev->pcie_rx_overflow_buffers +=
                    (uint64_t)(writer - dev->rx_release_count);
                dev->rx_user_count = writer;
                dev->rx_release_count = writer;
                m2sdr_pcie_dma_update_rx_release(dev);
                return M2SDR_ERR_OVERFLOW;
            }

            if ((writer - dev->rx_user_count) > 0) {
                int buf_offset = dev->rx_user_count % buffer_count;
                *buf = dma->buf_rd + buf_offset * dma->mmap_dma_info.dma_rx_buf_size;
                dev->rx_user_count++;
                return M2SDR_ERR_OK;
            }
            if (timeout_ms == M2SDR_TIMEOUT_NOWAIT)
                return M2SDR_ERR_TIMEOUT;
            if (timeout_ms > 0 && (get_time_ms() - start) > (int64_t)timeout_ms)
                return M2SDR_ERR_TIMEOUT;
            int wait_ms = timeout_ms ? (int)timeout_ms : 100;
            m2sdr_rx_wait_next(dev, dma, buffer_count, wait_ms);
        }
    }

    for (;;) {
        /* Drain any buffers already staged in userspace before polling the DMA
         * helper again. Re-running litepcie_dma_process() too early refreshes
         * the batch counters and drops the unread remainder. */
        char *b = litepcie_dma_next_read_buffer(&dev->rx_dma);
        if (b) {
            *buf = b;
            return M2SDR_ERR_OK;
        }
        if (timeout_ms == M2SDR_TIMEOUT_NOWAIT)
            return M2SDR_ERR_TIMEOUT;
        litepcie_dma_process(&dev->rx_dma);
        b = litepcie_dma_next_read_buffer(&dev->rx_dma);
        if (b) {
            *buf = b;
            return M2SDR_ERR_OK;
        }
        if (timeout_ms > 0 && (get_time_ms() - start) > (int64_t)timeout_ms)
            return M2SDR_ERR_TIMEOUT;
    }
}

/* Buffers kept behind the reader count before a buffer is cleared: the last ones may still be
 * on their way to the board. */
#define M2SDR_TX_CLEAN_MARGIN_BUFFERS 2

/* Clear the buffers that were written and that the reader has read (see m2sdr.h). */
static void m2sdr_tx_ring_clean(struct m2sdr_dev *dev, int64_t reader)
{
    struct litepcie_dma_ctrl *dma = &dev->tx_dma;
    int64_t buffer_count = dma->mmap_dma_info.dma_tx_buf_count;
    size_t  buf_size     = dma->mmap_dma_info.dma_tx_buf_size;
    int64_t end          = reader - M2SDR_TX_CLEAN_MARGIN_BUFFERS;

    if (buffer_count <= 0 || !dma->buf_wr)
        return;
    if (end > dev->tx_user_count)
        end = dev->tx_user_count;
    /* A buffer older than one turn of the ring behind the fill position shares its slot with a
     * newer buffer already written: clearing it would zero those samples. This happens whenever
     * the application keeps the ring full (tx_ring_buffers unset), since the reader count used
     * here is the one of the last interrupt. Only the buffers of the last turn are cleared. */
    if (dev->tx_clean_count < dev->tx_user_count - buffer_count)
        dev->tx_clean_count = dev->tx_user_count - buffer_count;
    while (dev->tx_clean_count < end) {
        memset(dma->buf_wr + (size_t)(dev->tx_clean_count % buffer_count) * buf_size, 0, buf_size);
        dev->tx_clean_count++;
    }
}

int m2sdr_tx_ring_housekeeping(struct m2sdr_dev *dev)
{
    if (!dev)
        return M2SDR_ERR_INVAL;
    if (dev->transport != M2SDR_TRANSPORT_LITEPCIE || !dev->zero_copy || !dev->tx_configured)
        return M2SDR_ERR_OK;

    struct litepcie_dma_ctrl *dma = &dev->tx_dma;
    if (dev->tx_clean_count >= dev->tx_user_count)
        return M2SDR_ERR_OK;
    litepcie_dma_reader(dma->fds.fd, dma->reader_enable,
                        &dma->reader_hw_count, &dma->reader_sw_count);
    m2sdr_tx_ring_clean(dev, dma->reader_hw_count);
    return M2SDR_ERR_OK;
}

/* Buffers skipped (sent as zeros) when the TX fill position resumes after an underflow. */
#define M2SDR_TX_UNDERFLOW_SKIP_BUFFERS 3

static int m2sdr_wait_tx_buffer(struct m2sdr_dev *dev, char **buf, unsigned timeout_ms)
{
    int64_t start = get_time_ms();

    if (dev->zero_copy) {
        struct litepcie_dma_ctrl *dma = &dev->tx_dma;

        for (;;) {
            litepcie_dma_reader(dma->fds.fd, dma->reader_enable,
                                &dma->reader_hw_count, &dma->reader_sw_count);
            int64_t buffer_count = dma->mmap_dma_info.dma_tx_buf_count;
            if (buffer_count <= 0)
                return M2SDR_ERR_STATE;

            /* Pace the fill against the IRQ-updated reader_hw_count. It MUST be the stale count,
             * NOT a live cursor: the TX reader free-runs (LOOP mode), so a live cursor is ahead
             * of tx_user_count before the host has primed the ring -> a false "reader passed us"
             * underflow the host can never escape (it keeps re-anchoring to a moving target). The
             * stale count's IRQ granularity gives the host the batch window it needs to fill ahead.
             * tx_lead_buffers caps how far ahead to fill: 0 = legacy full ring (max throughput/
             * latency); a small value trims the timed-TX pipeline latency (fill ~lead buffers ahead
             * of the stale reader, i.e. ~lead-staleness ahead of the live reader) -- keep it above
             * the ~2-buffer staleness so the reader can't overtake. */
            int64_t reader = dma->reader_hw_count;
            int64_t lead = dev->tx_lead_buffers > 0 ? (int64_t)dev->tx_lead_buffers : buffer_count;
            if (lead > buffer_count)
                lead = buffer_count;

            m2sdr_tx_ring_clean(dev, reader);

            int64_t buffers_pending = dev->tx_user_count - reader;
            if (buffers_pending < 0) {
                /* The reader has passed the fill position. Its count is the one of the last
                 * interrupt: the reader itself is a little further, so a buffer written at
                 * this count is in a slot already read. It would go out one turn of the ring
                 * later, and the caller, which resumes just after it, would never get ahead
                 * of the reader. Resume a few buffers further instead, and clear the buffers
                 * in between (a cleared header has no timestamp: they go out as zeros). */
                int64_t skip = M2SDR_TX_UNDERFLOW_SKIP_BUFFERS;
                size_t  buf_size = dma->mmap_dma_info.dma_tx_buf_size;

                if (skip > buffer_count / 2)
                    skip = buffer_count / 2;
                dev->pcie_tx_underflow_events++;
                dev->pcie_tx_underflow_buffers += (uint64_t)(-buffers_pending);
                for (int64_t k = 0; k < skip; k++)
                    memset(dma->buf_wr + (size_t)((reader + k) % buffer_count) * buf_size, 0, buf_size);
                /* All the buffers written before were read: clear the ones not cleared yet. */
                m2sdr_tx_ring_clean(dev, dev->tx_user_count + M2SDR_TX_CLEAN_MARGIN_BUFFERS);
                dev->tx_user_count = reader + skip;
                dev->tx_submit_count = reader + skip;
                dev->tx_clean_count = reader + skip;
                m2sdr_pcie_dma_update_tx_submit(dev);
                return M2SDR_ERR_UNDERFLOW;
            }
            if (buffers_pending < lead) {
                int buf_offset = dev->tx_user_count % buffer_count;
                *buf = dma->buf_wr + buf_offset * dma->mmap_dma_info.dma_tx_buf_size;
                dev->tx_user_count++;
                return M2SDR_ERR_OK;
            }
            if (timeout_ms == M2SDR_TIMEOUT_NOWAIT)
                return M2SDR_ERR_TIMEOUT;
            if (timeout_ms > 0 && (get_time_ms() - start) > (int64_t)timeout_ms)
                return M2SDR_ERR_TIMEOUT;
            int wait_ms = timeout_ms ? (int)timeout_ms : 100;
            (void)poll(&dma->fds, 1, wait_ms);
        }
    }

    for (;;) {
        /* Mirror the RX-side batching behavior for TX so partially-consumed
         * userspace batches are not overwritten by a fresh DMA poll. */
        char *b = litepcie_dma_next_write_buffer(&dev->tx_dma);
        if (b) {
            *buf = b;
            return M2SDR_ERR_OK;
        }
        if (timeout_ms == M2SDR_TIMEOUT_NOWAIT)
            return M2SDR_ERR_TIMEOUT;
        litepcie_dma_process(&dev->tx_dma);
        b = litepcie_dma_next_write_buffer(&dev->tx_dma);
        if (b) {
            *buf = b;
            return M2SDR_ERR_OK;
        }
        if (timeout_ms > 0 && (get_time_ms() - start) > (int64_t)timeout_ms)
            return M2SDR_ERR_TIMEOUT;
    }
}

int m2sdr_set_tx_lead_buffers(struct m2sdr_dev *dev, unsigned lead_buffers)
{
    if (!dev)
        return M2SDR_ERR_INVAL;
    if (dev->transport != M2SDR_TRANSPORT_LITEPCIE)
        return M2SDR_ERR_UNSUPPORTED;
    /* A nonzero lead must stay above the DMA IRQ-coalescing depth (dma_buffer_per_irq): the fill
     * paces against the IRQ-updated reader cursor, which the free-running LOOP-mode reader can run
     * up to that many buffers ahead of -- so a lead at or below it lets the reader overtake a
     * just-filled slot and air stale samples with no error. The kernel's runtime dma_buffer_per_irq
     * is not exposed to user space, so floor a nonzero lead to 3 (the safe minimum for the
     * low-latency insmod dma_buffer_per_irq=2); callers using a larger coalescing depth must keep
     * the lead above it -- see the m2sdr_set_tx_lead_buffers() doc in m2sdr.h. */
    if (lead_buffers > 0 && lead_buffers < 3)
        lead_buffers = 3;
    /* Clamp to the ring depth; the TX wait path also re-clamps defensively. */
    int64_t buffer_count = dev->tx_dma.mmap_dma_info.dma_tx_buf_count;
    if (buffer_count > 0 && (int64_t)lead_buffers > buffer_count)
        lead_buffers = (unsigned)buffer_count;
    dev->tx_lead_buffers = (int)lead_buffers;
    return M2SDR_ERR_OK;
}

static int m2sdr_liteeth_wait_rx_buffer(struct m2sdr_dev *dev,
                                        unsigned timeout_ms,
                                        uint8_t **buf)
{
    if (!dev || !buf)
        return M2SDR_ERR_INVAL;
    if (dev->rdma_inited)
        return m2sdr_liteeth_rdma_wait_rx_buffer(dev, timeout_ms, buf);

    liteeth_udp_process(&dev->udp, timeout_ms);
    *buf = liteeth_udp_next_read_buffer(&dev->udp);
    if (*buf) {
        dev->liteeth_rx_timeout_recovery_armed = 1;
        return M2SDR_ERR_OK;
    }

    if (!dev->liteeth_rx_config_valid ||
        dev->liteeth_rx_timeout_recovery_disabled ||
        !dev->liteeth_rx_timeout_recovery_armed ||
        timeout_ms == 0) {
        return M2SDR_ERR_TIMEOUT;
    }

    dev->liteeth_rx_timeout_recovery_armed = 0;
    dev->udp.rx_timeout_recoveries++;

    (void)m2sdr_liteeth_rx_stream_deactivate(dev);
    liteeth_udp_flush_rx(&dev->udp);

    int rc = m2sdr_liteeth_rx_stream_activate(dev, &dev->liteeth_rx_config);
    if (rc != M2SDR_ERR_OK)
        return rc;

    unsigned retry_ms = timeout_ms;
    if (retry_ms > M2SDR_LITEETH_RX_RECOVERY_TIMEOUT_MS)
        retry_ms = M2SDR_LITEETH_RX_RECOVERY_TIMEOUT_MS;

    liteeth_udp_process(&dev->udp, retry_ms);
    *buf = liteeth_udp_next_read_buffer(&dev->udp);
    if (*buf) {
        dev->liteeth_rx_timeout_recovery_armed = 1;
        return M2SDR_ERR_OK;
    }

    return M2SDR_ERR_TIMEOUT;
}

/* Sample grid helpers (see m2sdr_set_rx_sample_grid() in m2sdr.h). */
static int64_t m2sdr_div_round_i128(__int128 num, __int128 den)
{
    if (num >= 0)
        return (int64_t)((num + den / 2) / den);
    return -(int64_t)((-num + den / 2) / den);
}

int64_t m2sdr_samples_to_ns(int64_t samples, int64_t sample_rate)
{
    if (sample_rate <= 0)
        return 0;
    return m2sdr_div_round_i128((__int128)samples * 1000000000, sample_rate);
}

int64_t m2sdr_ns_to_samples(int64_t time_ns, int64_t sample_rate)
{
    if (sample_rate <= 0)
        return 0;
    return m2sdr_div_round_i128((__int128)time_ns * sample_rate, 1000000000);
}

/* Time of an RX buffer of 'words' stream words whose header holds 'hw_ns', on the sample grid
 * (a word is one channel's I/Q pair: words / channels sample times).
 *
 * The stamps jitter by up to about half a sample against the sample clock (they are taken in the
 * board clock domain), and the board time can drift by a few ppb against the sample clock (with
 * refclk_ppm_mode=rfic, the AD9361 baseband PLL and the board time increment both round the
 * trim). So the grid follows a filtered difference: a drift moves it by one sample when the
 * average reaches 3/4 of a sample (hysteresis: the jitter alone never moves it, nor back). A jump of more than 2 samples (lost
 * buffers) re-anchors it at once. */
uint64_t m2sdr_rx_grid_stamp(struct m2sdr_dev *dev, uint64_t hw_ns, unsigned words)
{
    const int64_t rate = dev->rx_grid_rate;
    if (rate <= 0)
        return hw_ns;
    const unsigned samples = words / (dev->rx_grid_channels ? dev->rx_grid_channels : 1);
    const double period_ns = 1e9 / (double)rate;
    if (dev->rx_grid_valid) {
        const double diff = (double)((int64_t)hw_ns - m2sdr_samples_to_ns(dev->rx_grid_next, rate));
        if (fabs(diff) > 2.0 * period_ns) {
            dev->rx_grid_valid = 0;
        } else {
            dev->rx_grid_err += (diff - dev->rx_grid_err) / 32.0;
            /* 3/4 of a sample: after a step the error sits at -1/4, well away from stepping back. */
            if (fabs(dev->rx_grid_err) > 0.75 * period_ns) {
                const int64_t step = llround(dev->rx_grid_err / period_ns);
                dev->rx_grid_next += step;
                dev->rx_grid_err  -= (double)step * period_ns;
                dev->rx_grid_steps++;
            }
        }
    }
    if (!dev->rx_grid_valid) {
        if (dev->rx_grid_next || dev->rx_grid_steps)
            dev->rx_grid_steps++;
        dev->rx_grid_next  = m2sdr_ns_to_samples((int64_t)hw_ns, rate);
        dev->rx_grid_err   = (double)((int64_t)hw_ns - m2sdr_samples_to_ns(dev->rx_grid_next, rate));
        dev->rx_grid_valid = 1;
    }
    uint64_t time_ns = (uint64_t)m2sdr_samples_to_ns(dev->rx_grid_next, rate);
    dev->rx_grid_next += samples;
    /* RX time of the timed TX stream (m2sdr_tx_timed.c): end of this buffer, grid offset. */
    m2sdr_tx_timed_set_rx_time(dev, m2sdr_samples_to_ns(dev->rx_grid_next, rate), llround(dev->rx_grid_err));
    return time_ns;
}

int m2sdr_set_rx_sample_grid(struct m2sdr_dev *dev, int64_t sample_rate, unsigned channels)
{
    if (!dev)
        return M2SDR_ERR_INVAL;
    if (sample_rate < 0 || sample_rate > 1000000000 || channels < 1 || channels > 2)
        return M2SDR_ERR_RANGE;
    dev->rx_grid_rate     = sample_rate;
    dev->rx_grid_channels = channels;
    dev->rx_grid_valid = 0;
    dev->rx_grid_next  = 0;
    dev->rx_grid_steps = 0;
    return M2SDR_ERR_OK;
}

int m2sdr_sync_rx(struct m2sdr_dev *dev,
                  void *samples,
                  unsigned num_samples,
                  struct m2sdr_metadata *meta,
                  unsigned timeout_ms)
{
    if (!dev || !samples)
        return M2SDR_ERR_INVAL;
    if (!dev->rx_configured)
        return M2SDR_ERR_STATE;
    /* Clear metadata once up-front so timestamps survive a successful read. */
    if (meta)
        memset(meta, 0, sizeof(*meta));

    unsigned sample_sz = m2sdr_sample_size(dev->rx_format);
    unsigned total_bytes = num_samples * sample_sz;
    unsigned copied = 0;

    while (copied < total_bytes) {
        if (dev->transport == M2SDR_TRANSPORT_LITEPCIE) {
            char *buf = NULL;
            int rc = m2sdr_wait_rx_buffer(dev, &buf, timeout_ms ? timeout_ms : dev->rx_timeout_ms);
            if (rc != M2SDR_ERR_OK)
                return rc;
            unsigned to_copy = m2sdr_stream_payload_bytes(dev, M2SDR_RX, dev->rx_format);
            unsigned payload_off = 0;
            if (dev->rx_header_enable && dev->rx_strip_header)
                payload_off = M2SDR_DMA_HEADER_SIZE;
            if (to_copy > total_bytes - copied)
                to_copy = total_bytes - copied;
            if (dev->rx_header_enable) {
                uint64_t ts = 0;
                if (m2sdr_parse_dma_header((const uint8_t *)buf, &ts)) {
                    /* Every buffer advances the sample grid (the whole buffer is consumed). */
                    ts = m2sdr_rx_grid_stamp(dev, ts, (m2sdr_dma_buffer_bytes(dev, M2SDR_RX) - M2SDR_DMA_HEADER_SIZE) / sample_sz);
                    /* Keep the first buffer's timestamp: it corresponds to the
                     * first sample of the block returned to the caller. */
                    if (meta && !(meta->flags & M2SDR_META_FLAG_HAS_TIME)) {
                        meta->timestamp = ts;
                        meta->flags |= M2SDR_META_FLAG_HAS_TIME;
                    }
                }
            }
            memcpy((uint8_t *)samples + copied, buf + payload_off, to_copy);
            copied += to_copy;
            if (dev->zero_copy) {
                dev->rx_release_count++;
                m2sdr_pcie_dma_update_rx_release(dev);
            }
        } else if (dev->transport == M2SDR_TRANSPORT_LITEETH) {
            uint8_t *buf = NULL;
            int rc = m2sdr_liteeth_wait_rx_buffer(dev,
                                                  (timeout_ms ? timeout_ms : dev->rx_timeout_ms),
                                                  &buf);
            if (rc != M2SDR_ERR_OK)
                return rc;
            unsigned to_copy = dev->rx_buffer_size * sample_sz;
            unsigned payload_off = 0;
            if (dev->rx_header_enable && dev->rx_strip_header) {
                payload_off = M2SDR_DMA_HEADER_SIZE;
                to_copy = DMA_BUFFER_SIZE - M2SDR_DMA_HEADER_SIZE;
            }
            if (to_copy > total_bytes - copied)
                to_copy = total_bytes - copied;
            if (dev->rx_header_enable) {
                uint64_t ts = 0;
                if (m2sdr_parse_dma_header(buf, &ts)) {
                    /* Every buffer advances the sample grid (the whole buffer is consumed). */
                    ts = m2sdr_rx_grid_stamp(dev, ts, (DMA_BUFFER_SIZE - M2SDR_DMA_HEADER_SIZE) / sample_sz);
                    /* Keep the first buffer's timestamp: it corresponds to the
                     * first sample of the block returned to the caller. */
                    if (meta && !(meta->flags & M2SDR_META_FLAG_HAS_TIME)) {
                        meta->timestamp = ts;
                        meta->flags |= M2SDR_META_FLAG_HAS_TIME;
                    }
                }
            }
            memcpy((uint8_t *)samples + copied, buf + payload_off, to_copy);
            copied += to_copy;
#ifdef USE_LITEUSB
        } else if (dev->transport == M2SDR_TRANSPORT_LITEUSB) {
            unsigned wait_ms = timeout_ms ? timeout_ms : dev->rx_timeout_ms;
            const uint8_t *buf = liteusb_stream_next_read_buffer(dev->usb_rx, (int)wait_ms);
            if (!buf)
                return M2SDR_ERR_TIMEOUT;
            unsigned to_copy = m2sdr_stream_payload_bytes(dev, M2SDR_RX, dev->rx_format);
            unsigned payload_off = 0;
            if (dev->rx_header_enable && dev->rx_strip_header)
                payload_off = M2SDR_DMA_HEADER_SIZE;
            if (to_copy > total_bytes - copied)
                to_copy = total_bytes - copied;
            if (dev->rx_header_enable) {
                uint64_t ts = 0;
                if (m2sdr_parse_dma_header(buf, &ts)) {
                    ts = m2sdr_rx_grid_stamp(dev, ts, (m2sdr_dma_buffer_bytes(dev, M2SDR_RX) - M2SDR_DMA_HEADER_SIZE) / sample_sz);
                    if (meta && !(meta->flags & M2SDR_META_FLAG_HAS_TIME)) {
                        meta->timestamp = ts;
                        meta->flags |= M2SDR_META_FLAG_HAS_TIME;
                    }
                }
            }
            memcpy((uint8_t *)samples + copied, buf + payload_off, to_copy);
            copied += to_copy;
#endif
        } else {
            return M2SDR_ERR_UNSUPPORTED;
        }
    }

    return M2SDR_ERR_OK;
}

int m2sdr_sync_rx_flush(struct m2sdr_dev *dev)
{
    if (!dev)
        return M2SDR_ERR_INVAL;
    dev->rx_grid_valid = 0; /* The RX sample grid restarts from the next stamp. */
    if (!dev->rx_configured)
        return M2SDR_ERR_STATE;

    if (dev->transport == M2SDR_TRANSPORT_LITEPCIE) {
        /* The DMA writes the ring without back-pressure: dropping the buffers received is
         * enough. */
        char *buf;
        while (m2sdr_wait_rx_buffer(dev, &buf, M2SDR_TIMEOUT_NOWAIT) == M2SDR_ERR_OK)
            ;
        return M2SDR_ERR_OK;
#ifdef USE_LITEETH
    } else if (dev->transport == M2SDR_TRANSPORT_LITEETH) {
        m2sdr_liteeth_flush_rx(dev);
        return M2SDR_ERR_OK;
#endif
#ifdef USE_LITEUSB
    } else if (dev->transport == M2SDR_TRANSPORT_LITEUSB) {
        int was_full = 0;
        size_t backlog;

        liteusb_stream_discard(dev->usb_rx, &was_full);
        if (!was_full)
            return M2SDR_ERR_OK;
        /* The host had stopped reading: the gateware FIFOs filled behind the ring and their
         * samples come first in the resubmitted transfers. Drop them too (they arrive at the
         * link rate, faster than the RFIC produces). */
        for (backlog = 0; backlog < M2SDR_LITEUSB_RX_BACKLOG_BYTES;
             backlog += liteusb_stream_buffer_size(dev->usb_rx)) {
            if (!liteusb_stream_next_read_buffer(dev->usb_rx, (int)dev->rx_timeout_ms))
                return M2SDR_ERR_TIMEOUT;
        }
        return M2SDR_ERR_OK;
#endif
    }
    return M2SDR_ERR_UNSUPPORTED;
}

int m2sdr_sync_tx(struct m2sdr_dev *dev,
                  const void *samples,
                  unsigned num_samples,
                  struct m2sdr_metadata *meta,
                  unsigned timeout_ms)
{
    if (!dev || !samples)
        return M2SDR_ERR_INVAL;
    if (!dev->tx_configured)
        return M2SDR_ERR_STATE;

    unsigned sample_sz = m2sdr_sample_size(dev->tx_format);
    unsigned total_bytes = num_samples * sample_sz;
    unsigned copied = 0;

    /* A timed burst carries its air-time on the FIRST DMA buffer only; the hardware gate
     * holds that buffer to the air-time and the rest of the burst streams contiguously
     * behind it (untimed -> immediate). Stamping every buffer with the same air-time X
     * would drop all but the first: once buffer 1 has aired, X is already in the past for
     * buffers 2.., so the gate would treat them as too-late and air zeros instead. */
    int timed_first = (meta && (meta->flags & M2SDR_META_FLAG_HAS_TIME)) ? 1 : 0;

    /* Timed TX needs the per-buffer DMA header enabled so the air-time reaches the hardware gate.
     * libm2sdr has no software timeline, so a HAS_TIME request with the header disabled would
     * silently transmit immediately; fail loudly instead. Enable it first via m2sdr_set_tx_header()
     * or m2sdr_sync_config_ex() with params.tx_header_enable = true. */
    if (timed_first && !dev->tx_header_enable)
        return M2SDR_ERR_STATE;

    while (copied < total_bytes) {
        if (dev->transport == M2SDR_TRANSPORT_LITEPCIE) {
            char *buf = NULL;
            int rc = m2sdr_wait_tx_buffer(dev, &buf, timeout_ms ? timeout_ms : dev->tx_timeout_ms);
            if (rc != M2SDR_ERR_OK)
                return rc;
            /* When enabled, the header is synthesized by libm2sdr from the
             * public metadata structure before the payload is copied in. */
            unsigned to_copy = m2sdr_stream_payload_bytes(dev, M2SDR_TX, dev->tx_format);
            unsigned payload_off = 0;
            if (dev->tx_header_enable) {
                payload_off = M2SDR_DMA_HEADER_SIZE;
                uint64_t ts = 0;
                if (timed_first) {
                    ts = meta->timestamp;
                    timed_first = 0;
                }
                m2sdr_write_dma_header((uint8_t *)buf, ts);
            }
            if (to_copy > total_bytes - copied)
                to_copy = total_bytes - copied;
            memcpy(buf + payload_off, (const uint8_t *)samples + copied, to_copy);
            copied += to_copy;
            if (dev->zero_copy) {
                dev->tx_submit_count++;
                m2sdr_pcie_dma_update_tx_submit(dev);
            }
        } else if (dev->transport == M2SDR_TRANSPORT_LITEETH) {
            uint8_t *buf = m2sdr_liteeth_next_write_buffer(dev);
            if (!buf)
                return M2SDR_ERR_TIMEOUT;
            unsigned to_copy = dev->tx_buffer_size * sample_sz;
            unsigned payload_off = 0;
            if (dev->tx_header_enable) {
                payload_off = M2SDR_DMA_HEADER_SIZE;
                to_copy = DMA_BUFFER_SIZE - M2SDR_DMA_HEADER_SIZE;
                uint64_t ts = 0;
                if (timed_first) {
                    ts = meta->timestamp;
                    timed_first = 0;
                }
                m2sdr_write_dma_header(buf, ts);
            }
            if (to_copy > total_bytes - copied)
                to_copy = total_bytes - copied;
            memcpy(buf + payload_off, (const uint8_t *)samples + copied, to_copy);
            copied += to_copy;
            if (m2sdr_liteeth_write_submit(dev) != M2SDR_ERR_OK)
                return M2SDR_ERR_IO;
#ifdef USE_LITEUSB
        } else if (dev->transport == M2SDR_TRANSPORT_LITEUSB) {
            unsigned wait_ms = timeout_ms ? timeout_ms : dev->tx_timeout_ms;
            uint8_t *buf = liteusb_stream_next_write_buffer(dev->usb_tx, (int)wait_ms);
            if (!buf)
                return M2SDR_ERR_TIMEOUT;
            unsigned to_copy = m2sdr_stream_payload_bytes(dev, M2SDR_TX, dev->tx_format);
            unsigned payload_off = 0;
            if (dev->tx_header_enable) {
                payload_off = M2SDR_DMA_HEADER_SIZE;
                uint64_t ts = 0;
                if (timed_first) {
                    ts = meta->timestamp;
                    timed_first = 0;
                }
                m2sdr_write_dma_header(buf, ts);
            }
            if (to_copy > total_bytes - copied) {
                /* Whole buffers are sent: zero the tail of a partial last buffer. */
                memset(buf + payload_off + (total_bytes - copied), 0, to_copy - (total_bytes - copied));
                to_copy = total_bytes - copied;
            }
            memcpy(buf + payload_off, (const uint8_t *)samples + copied, to_copy);
            copied += to_copy;
            if (liteusb_stream_write_submit(dev->usb_tx) != 0)
                return M2SDR_ERR_IO;
#endif
        } else {
            return M2SDR_ERR_UNSUPPORTED;
        }
    }

#ifdef USE_LITEUSB
    /* Send the partially filled transfer: no samples left waiting for the next call. */
    if (dev->transport == M2SDR_TRANSPORT_LITEUSB && liteusb_stream_flush(dev->usb_tx) != 0)
        return M2SDR_ERR_IO;
#endif

    return M2SDR_ERR_OK;
}

/* Set the timed-TX pipeline offset (ns), CSR_HEADER_TX_OFFSET. The hardware timed-TX
 * gate releases each timed frame the cycle (FPGA time + tx_offset) reaches the frame's
 * air-time, so tx_offset compensates the fixed TX-pipeline latency (packer/CDC/serializer/
 * DAC/analog) between the gate and the antenna: with it calibrated, "transmit at X" puts
 * the signal on the air at X. Loopback-calibrated (see scripts). Links with the TX header; may be set
 * before or during streaming. Untimed frames (header timestamp 0) are unaffected -- they
 * always transmit immediately. */
int m2sdr_set_tx_offset(struct m2sdr_dev *dev, uint64_t offset_ns)
{
    if (!dev)
        return M2SDR_ERR_INVAL;
    if (!m2sdr_tx_header_supported(dev))
        return M2SDR_ERR_UNSUPPORTED;
    /* 64-bit CSR: high word at +0, low word at +4 (matches m2sdr_set_time). */
    if (m2sdr_reg_write(dev, CSR_HEADER_TX_OFFSET_ADDR + 0, (uint32_t)(offset_ns >> 32)) != 0)
        return M2SDR_ERR_IO;
    if (m2sdr_reg_write(dev, CSR_HEADER_TX_OFFSET_ADDR + 4, (uint32_t)(offset_ns & 0xffffffffu)) != 0)
        return M2SDR_ERR_IO;
    return M2SDR_ERR_OK;
}

/* Read the running hardware TX underflow count, CSR_HEADER_TX_UNDERFLOW: timed frames that
 * missed their air-time. A timed frame whose air-time had already passed when it reached
 * the gate is dropped whole (the RFIC airs zeros for it) and counted here. A steadily
 * rising value means the host is submitting timed frames later than their air-times
 * (submit earlier or check tx_offset). This is the on-air TX underflow measured at the
 * gate; m2sdr_get_stats() underflow_events/buffers count the separate DMA-ring underflow
 * (reader starved of any buffer). Links with the TX header. */
int m2sdr_get_tx_underflow(struct m2sdr_dev *dev, uint32_t *underflow)
{
    if (!dev || !underflow)
        return M2SDR_ERR_INVAL;
    if (!m2sdr_tx_header_supported(dev))
        return M2SDR_ERR_UNSUPPORTED;
    if (m2sdr_reg_read(dev, CSR_HEADER_TX_UNDERFLOW_ADDR, underflow) != 0)
        return M2SDR_ERR_IO;
    return M2SDR_ERR_OK;
}

/* Set the RX timestamp offset (ns), CSR_HEADER_RX_OFFSET: the mirror of tx_offset. The RX
 * header inserter stamps each buffer when it starts forming (DMA plane); rx_offset is
 * subtracted so the stamp refers to when the first sample was at the ANTENNA. With both
 * offsets calibrated, TX and RX timestamps share one reference plane. 0 (the default)
 * keeps the historical DMA-plane stamping. Every host link. */
int m2sdr_set_rx_offset(struct m2sdr_dev *dev, uint64_t offset_ns)
{
    if (!dev)
        return M2SDR_ERR_INVAL;
    if (dev->transport != M2SDR_TRANSPORT_LITEPCIE && dev->transport != M2SDR_TRANSPORT_LITEUSB &&
        dev->transport != M2SDR_TRANSPORT_LITEETH)
        return M2SDR_ERR_UNSUPPORTED;
    /* 64-bit CSR: high word at +0, low word at +4 (matches m2sdr_set_time). */
    if (m2sdr_reg_write(dev, CSR_HEADER_RX_OFFSET_ADDR + 0, (uint32_t)(offset_ns >> 32)) != 0)
        return M2SDR_ERR_IO;
    if (m2sdr_reg_write(dev, CSR_HEADER_RX_OFFSET_ADDR + 4, (uint32_t)(offset_ns & 0xffffffffu)) != 0)
        return M2SDR_ERR_IO;
    return M2SDR_ERR_OK;
}

static int m2sdr_get_buffer_common(struct m2sdr_dev *dev,
                                   enum m2sdr_direction direction,
                                   void **buffer,
                                   unsigned *num_samples,
                                   unsigned timeout_ms,
                                   int nowait)
{
    if (!dev || !buffer || !num_samples)
        return M2SDR_ERR_INVAL;
    if (direction != M2SDR_RX && direction != M2SDR_TX)
        return M2SDR_ERR_INVAL;

    unsigned sample_sz = 0;
    unsigned bytes_per_buffer;
    unsigned payload_off = 0;

    if (direction == M2SDR_RX) {
        if (!dev->rx_configured)
            return M2SDR_ERR_STATE;
        sample_sz = m2sdr_sample_size(dev->rx_format);
        bytes_per_buffer = m2sdr_stream_payload_bytes(dev, M2SDR_RX, dev->rx_format);
        if (dev->rx_header_enable && dev->rx_strip_header)
            payload_off = M2SDR_DMA_HEADER_SIZE;
    } else {
        if (!dev->tx_configured)
            return M2SDR_ERR_STATE;
        sample_sz = m2sdr_sample_size(dev->tx_format);
        bytes_per_buffer = m2sdr_stream_payload_bytes(dev, M2SDR_TX, dev->tx_format);
        if (dev->tx_header_enable)
            payload_off = M2SDR_DMA_HEADER_SIZE;
    }

    if (!sample_sz)
        return M2SDR_ERR_UNSUPPORTED;

    if (dev->transport == M2SDR_TRANSPORT_LITEPCIE) {
        if (direction == M2SDR_RX) {
            char *buf = NULL;
            unsigned wait_ms = nowait ? M2SDR_TIMEOUT_NOWAIT : (timeout_ms ? timeout_ms : dev->rx_timeout_ms);
            int rc = m2sdr_wait_rx_buffer(dev, &buf, wait_ms);
            if (rc != M2SDR_ERR_OK)
                return rc;
            *buffer = buf + payload_off;
        } else {
            char *buf = NULL;
            unsigned wait_ms = nowait ? M2SDR_TIMEOUT_NOWAIT : (timeout_ms ? timeout_ms : dev->tx_timeout_ms);
            int rc = m2sdr_wait_tx_buffer(dev, &buf, wait_ms);
            if (rc != M2SDR_ERR_OK)
                return rc;
            *buffer = buf + payload_off;
        }
    } else if (dev->transport == M2SDR_TRANSPORT_LITEETH) {
        if (direction == M2SDR_RX) {
            uint8_t *buf = NULL;
            int rc = m2sdr_liteeth_wait_rx_buffer(dev,
                                                  nowait ? 0 : (timeout_ms ? timeout_ms : dev->rx_timeout_ms),
                                                  &buf);
            if (rc != M2SDR_ERR_OK)
                return rc;
            *buffer = buf + payload_off;
        } else {
            uint8_t *buf = m2sdr_liteeth_next_write_buffer(dev);
            if (!buf)
                return M2SDR_ERR_TIMEOUT;
            *buffer = buf + payload_off;
        }
#ifdef USE_LITEUSB
    } else if (dev->transport == M2SDR_TRANSPORT_LITEUSB) {
        uint8_t *buf;
        if (direction == M2SDR_RX) {
            int wait_ms = nowait ? 0 : (int)(timeout_ms ? timeout_ms : dev->rx_timeout_ms);
            buf = liteusb_stream_next_read_buffer(dev->usb_rx, wait_ms);
        } else {
            int wait_ms = nowait ? 0 : (int)(timeout_ms ? timeout_ms : dev->tx_timeout_ms);
            buf = liteusb_stream_next_write_buffer(dev->usb_tx, wait_ms);
        }
        if (!buf)
            return M2SDR_ERR_TIMEOUT;
        *buffer = buf + payload_off;
#endif
    } else {
        return M2SDR_ERR_UNSUPPORTED;
    }

    *num_samples = bytes_per_buffer / sample_sz;
    return M2SDR_ERR_OK;
}

int m2sdr_get_buffer(struct m2sdr_dev *dev,
                     enum m2sdr_direction direction,
                     void **buffer,
                     unsigned *num_samples,
                     unsigned timeout_ms)
{
    return m2sdr_get_buffer_common(dev, direction, buffer, num_samples, timeout_ms, 0);
}

int m2sdr_try_get_buffer(struct m2sdr_dev *dev,
                         enum m2sdr_direction direction,
                         void **buffer,
                         unsigned *num_samples)
{
    return m2sdr_get_buffer_common(dev, direction, buffer, num_samples, 0, 1);
}

int m2sdr_submit_buffer(struct m2sdr_dev *dev,
                        enum m2sdr_direction direction,
                        void *buffer,
                        unsigned num_samples,
                        struct m2sdr_metadata *meta)
{
    if (!dev || !buffer)
        return M2SDR_ERR_INVAL;

    if (direction != M2SDR_TX)
        return M2SDR_ERR_INVAL;

    unsigned sample_sz = m2sdr_sample_size(dev->tx_format);
    if (!sample_sz)
        return M2SDR_ERR_UNSUPPORTED;

    if (dev->tx_header_enable) {
        uint8_t *base = (uint8_t *)buffer - M2SDR_DMA_HEADER_SIZE;
        uint64_t ts = 0;
        if (meta && (meta->flags & M2SDR_META_FLAG_HAS_TIME))
            ts = meta->timestamp;
        m2sdr_write_dma_header(base, ts);
    }

    /* Both backends emit fixed-size units (mmap DMA ring buffers framed by a
     * fixed frame_cycles, full UDP packets): a short submit still puts the
     * whole buffer on the air, so callers must zero-fill the tail and account
     * for its duration themselves. */
    (void)num_samples;

    if (dev->transport == M2SDR_TRANSPORT_LITEPCIE) {
        if (dev->zero_copy) {
            dev->tx_submit_count++;
            m2sdr_pcie_dma_update_tx_submit(dev);
        }
        return M2SDR_ERR_OK;
    }
    if (dev->transport == M2SDR_TRANSPORT_LITEETH) {
        return m2sdr_liteeth_write_submit(dev);
    }
#ifdef USE_LITEUSB
    if (dev->transport == M2SDR_TRANSPORT_LITEUSB) {
        if (liteusb_stream_write_submit(dev->usb_tx) != 0 || liteusb_stream_flush(dev->usb_tx) != 0)
            return M2SDR_ERR_IO;
        return M2SDR_ERR_OK;
    }
#endif
    return M2SDR_ERR_UNSUPPORTED;
}

int m2sdr_release_buffer(struct m2sdr_dev *dev,
                         enum m2sdr_direction direction,
                         void *buffer)
{
    if (!dev || !buffer)
        return M2SDR_ERR_INVAL;
    if (direction != M2SDR_RX)
        return M2SDR_ERR_INVAL;
    if (dev->transport == M2SDR_TRANSPORT_LITEPCIE && dev->zero_copy) {
        dev->rx_release_count++;
        m2sdr_pcie_dma_update_rx_release(dev);
    }
    /* DMA/UDP ring advances on read in non-zero-copy and LiteEth modes. */
    return M2SDR_ERR_OK;
}

int m2sdr_get_buffer_metadata(struct m2sdr_dev *dev,
                              enum m2sdr_direction direction,
                              const void *buffer,
                              struct m2sdr_metadata *meta)
{
    if (!dev || !buffer || !meta)
        return M2SDR_ERR_INVAL;
    if (direction != M2SDR_RX)
        return M2SDR_ERR_INVAL;

    memset(meta, 0, sizeof(*meta));

    if (!dev->rx_header_enable)
        return M2SDR_ERR_OK;

    /* m2sdr_get_buffer() returns the payload pointer: with stripping enabled
     * the header sits right before it, otherwise it leads the buffer. */
    const uint8_t *header = (const uint8_t *)buffer;
    if (dev->rx_strip_header)
        header -= M2SDR_DMA_HEADER_SIZE;

    uint64_t ts = 0;
    if (m2sdr_parse_dma_header(header, &ts)) {
        meta->timestamp = ts;
        meta->flags |= M2SDR_META_FLAG_HAS_TIME;
    }
    return M2SDR_ERR_OK;
}

/* Live DMA cursor as a MONOTONIC absolute buffer count (LitePCIe).
 *
 * The DMA TABLE_LOOP_STATUS CSR packs [31:16]=loop_count, [15:0]=ring index, so a naive
 * decode (loop_count*ring_depth + index) wraps every 65536 loops. Instead of trusting the
 * 16-bit loop_count, anchor to the kernel's IRQ-updated hw_count -- which IS monotonic across
 * the full int64 range -- and add only the in-ring distance from its index to the live index.
 * Position staleness is bounded by the IRQ-coalescing depth (< ring depth), so that in-ring
 * delta is always unambiguous and the loop_count wrap never matters. On a CSR read error the
 * stale count is returned unchanged (never runs ahead of the hardware). */
static int64_t pcie_live_cursor(struct m2sdr_dev *dev, uint32_t loop_status_addr,
                                int64_t stale, int64_t buf_count)
{
    uint32_t loop_status = 0;
    if (buf_count <= 0 || m2sdr_reg_read(dev, loop_status_addr, &loop_status) != 0)
        return stale;
    /* The live index is the position of the last buffer written, so the buffers written are one
     * more (as in the kernel interrupt handler). Before the first interrupt the position reads 0
     * with no buffer or with one buffer written: keep the count then. */
    if (stale <= 0)
        return stale;
    int64_t live_index  = ((int64_t)(loop_status & 0xffff) + 1) % buf_count;
    int64_t stale_index = stale % buf_count;
    int64_t delta       = (live_index - stale_index + buf_count) % buf_count;
    /* The live index can read a little behind the IRQ-updated count. Taken modulo the ring,
     * that small negative delta became almost a whole ring ahead: a false RX overflow, a ring
     * of samples skipped and the RX timeline shifted (seen with srsUE: SFN/slot sync lost
     * after attach). A delta beyond half the ring is that case: keep the count. */
    if (delta > buf_count / 2)
        return stale;
    return stale + delta;
}
