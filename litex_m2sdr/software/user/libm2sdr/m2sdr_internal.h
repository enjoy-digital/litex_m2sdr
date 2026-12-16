/* SPDX-License-Identifier: BSD-2-Clause
 *
 * LiteX-M2SDR library
 *
 * This file is part of LiteX-M2SDR.
 *
 * Copyright (c) 2024-2026 Enjoy-Digital <enjoy-digital.fr>
 *
 */

#ifndef M2SDR_INTERNAL_H
#define M2SDR_INTERNAL_H

/* Includes */
/*----------*/

#include <stdint.h>
#include <pthread.h>

#include "m2sdr.h"
#include "liblitepcie.h"
#include "etherbone.h"
#include "liteeth_udp.h"
#ifdef USE_LITEETH_RDMA
#include "liteeth_rdma.h"
#endif
#ifdef USE_LITEUSB
#include "liteusb.h"
#endif
#include "m2sdr_si5351_i2c.h"
#include "m2sdr_eth_flow.h"

struct ad9361_rf_phy;

/* Internal timeout value of the stream wait helpers: do not wait. */
#define M2SDR_TIMEOUT_NOWAIT ((unsigned)-1)

enum m2sdr_transport {
    M2SDR_TRANSPORT_LITEPCIE = 0,
    M2SDR_TRANSPORT_LITEETH  = 1,
    M2SDR_TRANSPORT_LITEUSB  = 2,
};

struct m2sdr_backend_ops {
    int (*readl)(struct m2sdr_dev *dev, uint32_t addr, uint32_t *val);
    int (*writel)(struct m2sdr_dev *dev, uint32_t addr, uint32_t val);
    int (*readl_bulk)(struct m2sdr_dev *dev, uint32_t addr, uint32_t *vals, size_t count);
    int (*writel_bulk)(struct m2sdr_dev *dev, uint32_t addr, const uint32_t *vals, size_t count);
    int (*batch)(struct m2sdr_dev *dev, struct m2sdr_reg_op *ops, size_t count); /* Optional. */
};

/* Timed TX stream (m2sdr_tx_timed.c). The ops are the DMA ring of the device; the unit tests
 * replace them with a simulated ring. */
struct m2sdr_tx_timed_ops {
    int (*get_buffer)(struct m2sdr_dev *dev, void **buffer, unsigned *words, unsigned timeout_ms);
    int (*submit_buffer)(struct m2sdr_dev *dev, void *buffer, unsigned words, struct m2sdr_metadata *meta);
    /* Buffers submitted and not read yet by the DMA reader (live position). */
    int (*pending_buffers)(struct m2sdr_dev *dev, int64_t *pending);
    int (*board_time)(struct m2sdr_dev *dev, int64_t *time_ns);
    /* Stamped buffers the gate dropped as late (free-running). */
    int (*gate_drops)(struct m2sdr_dev *dev, uint32_t *count);
    /* The next buffer submitted may be in a slot the DMA reader is at: it might not air. */
    int (*slot_at_risk)(struct m2sdr_dev *dev);
};

struct m2sdr_tx_timed {
    const struct m2sdr_tx_timed_ops *ops;
    int      started;
    int64_t  rate;
    unsigned channels;
    int      strict;
    int64_t  gate_error_ns;
    unsigned word_bytes;          /* bytes per stream word */
    unsigned sample_bytes;        /* bytes per sample time */
    unsigned mtu;                 /* sample times per DMA buffer */
    /* Partial DMA buffer being filled. */
    uint8_t *buf;
    unsigned buf_free;            /* sample times left in it */
    unsigned buf_off;             /* sample times written */
    int      buf_has_time;
    int64_t  buf_time_ns;         /* time of its first sample */
    /* Time of the next sample of the stream: base + duration of the samples since the base. */
    int      next_valid;
    int64_t  next_ns, next_base_ns, next_samples;
    /* Burst being written: start time and samples. */
    int      burst_valid;
    int64_t  burst_time_ns, burst_samples;
    /* Check. */
    unsigned check_count;
    int      ref_valid;
    int64_t  ref_ns;
    int      catchup;
    int      late_checks, early_checks;
    int      restamp_on_time;
    int      stamp_unchecked;     /* the stamp of the burst: not known yet whether the gate held it */
    int      stamp_doubt;         /* it was written in a slot at risk */
    uint32_t gate_drops;          /* gate counter at the last look */
    int      held_valid;          /* held_ns: estimate after the last stamp the gate did not drop */
    int64_t  held_ns;
    int      ref_pending;
    int64_t  ref_samples[8];
    int      ref_nsamples;
    /* RX time (end of the last RX samples, grid offset): written by the RX path, atomics. */
    int64_t  rx_end_ns;
    int64_t  rx_offset_ns;
    struct m2sdr_tx_timed_stats stats;
};

/* Internal device object shared by the transport, stream, and RF layers. */
struct m2sdr_dev {
    enum m2sdr_transport transport;
    const struct m2sdr_backend_ops *ops;

    int fd;
    char device_path[M2SDR_DEVICE_STR_MAX];
    struct litepcie_dma_ctrl rx_dma;
    struct litepcie_dma_ctrl tx_dma;

    struct eb_connection *eb;
    char eth_ip[64];
    uint16_t eth_port;
    int udp_inited;
    struct liteeth_udp_ctrl udp;
    struct m2sdr_liteeth_rx_stream_config liteeth_rx_config;
    int liteeth_rx_config_valid;
    int liteeth_rx_timeout_recovery_armed;
    int liteeth_rx_timeout_recovery_disabled;
    /* RDMA (RoCEv2) streams, in place of the UDP ones (M2SDR_FEATURE_ETH_RDMA). */
    int rdma_requested;              /* m2sdr_liteeth_set_rdma(): 1 on, -1 off, 0 M2SDR_ETH_RDMA. */
    int rdma_inited;
    int rdma_tx_started;             /* The FPGA has the queue pair of the TX stream. */
    uint64_t rdma_rx_short;          /* Messages that are not a whole buffer: dropped. */
#ifdef USE_LITEETH_RDMA
    struct liteeth_rdma_ctrl rdma;
#endif

#ifdef USE_LITEUSB
    struct liteusb_connection *usb;
    struct liteusb_stream *usb_rx;
    struct liteusb_stream *usb_tx;
#endif

    int rx_configured;
    int tx_configured;
    int rx_header_enable;
    int rx_strip_header;
    int tx_header_enable;
    /* Ethernet TX flow control on the level of the TX FIFO of the FPGA
     * (M2SDR_FEATURE_ETH_TX_STATUS). */
    struct m2sdr_eth_flow eth_tx_flow;
    int      eth_tx_flow_disabled;   /* Asked off by the application. */
    uint32_t eth_tx_drops_base;      /* Dropped datagrams counter of the FPGA at the stream start. */
    enum m2sdr_format rx_format;
    enum m2sdr_format tx_format;
    uint8_t zero_copy;
    unsigned rx_buffer_size;
    unsigned tx_buffer_size;
    unsigned rx_timeout_ms;
    unsigned tx_timeout_ms;
    int64_t rx_user_count;
    int64_t rx_release_count;
    /* RX sample grid (m2sdr_set_rx_sample_grid()): 0 = off, else the sample rate (Hz). */
    int64_t rx_grid_rate;
    unsigned rx_grid_channels;       /* Channels interleaved in the RX stream (1 or 2). */
    int     rx_grid_valid;           /* rx_grid_next holds a position (else taken from the next stamp). */
    int64_t rx_grid_next;            /* Sample index of the first sample of the next RX buffer. */
    double  rx_grid_err;             /* Filtered hardware time minus grid time (ns). */
    uint64_t rx_grid_steps;          /* Grid moves since the last (re)start: drift steps and re-anchors. */
    struct m2sdr_tx_timed tx_timed;
    int64_t tx_user_count;
    /* Zero-copy PCIe TX: the buffers [tx_clean_count, tx_user_count) were written and are not
     * cleared yet. See m2sdr_tx_ring_clean(). */
    int64_t tx_clean_count;
    int64_t tx_submit_count;
    /* Zero-copy TX fill lead ahead of the LIVE reader cursor, in buffers. 0 = legacy
     * full-ring fill (max throughput/latency); small values (e.g. 2-3) hold the host a tight
     * lead ahead of the free-running reader for low-latency timed TX. See m2sdr_set_tx_lead_buffers. */
    int tx_lead_buffers;
    /* Low-latency zero-copy RX wait via MONITORX/MWAITX. Lazy-init at first RX wait from CPUID
     * support + the M2SDR_RX_WAIT=poll env (rx_wait_initialized guards the calloc-zeroed state). */
    int rx_wait_initialized;
    int rx_wait_mwaitx;                  /* 0 = poll(), 1 = mwaitx (valid once initialized) */
    uint32_t rx_mwaitx_timeout_cycles;   /* MWAITX safety-net timeout in TSC cycles */
    uint64_t pcie_rx_overflow_events;
    uint64_t pcie_rx_overflow_buffers;
    uint64_t pcie_tx_underflow_events;
    /* RFIC stream loss counters (gateware, free-running): values at the stream activation, and
     * TX value kept at the deactivation (the end of a stream is one interruption). */
    int      loss_supported;      /* 0: not read yet, 1: counters present, 2: absent. */
    int      loss_rx_based, loss_tx_based, loss_tx_frozen;
    uint32_t loss_rx_events_base, loss_rx_words_base;
    uint32_t loss_tx_events_base, loss_tx_events_final;
    uint64_t pcie_tx_underflow_buffers;
    /* RFIC backend (m2sdr_rfic.h): NULL for the AD9361 code of m2sdr_rf.c. Selected on the
     * first RF call from the capability board register. */
    int rfic_selected;
    const struct m2sdr_rfic_ops *rfic_ops;
    unsigned rfic_index;       /* RFIC of the device (chain of its PCIe DMA channel). */
    unsigned rfic_count;
    unsigned rfic_stream;      /* Stream of the device on its RFIC.                  */
    uint32_t board_reg;        /* Capability board register (0 on older gateware).   */
    void *rfic_priv;           /* Backend state.                                     */
    struct ad9361_rf_phy *ad9361_phy;
    bool ad9361_phy_bound; /* owned by the m2sdr_rf_bind() caller */
    /* Per-device snapshot of the AD9361_InitParam used at RF bring-up.
     * The header-defined default_init_param template is per translation
     * unit, so it can neither be shared across files nor across devices;
     * layout switches re-init from this stored copy instead. */
    void *rf_init_param;
    struct m2sdr_config rf_last_config;
    int rf_last_config_valid;
    /* PLLB feedback block last written to the SI5351, so retrims only touch
     * the registers that changed. */
    struct m2sdr_si5351_pllb_state si5351_pllb;
    enum m2sdr_channel_layout rf_channel_layout;
    int rf_channel_layout_valid;
    int rf_oversample_enabled;
    /* Last verified-good AD9361 RX clock delay (REG 0x006 high nibble) chosen by the
     * 2R2T RX-lane deskew; 0 = none yet. The per-lane pair-mismatch metric is blind
     * to some whole-UI capture shifts, so a clock delay can look clean per lane and
     * still fail the sequence-level PRBS verify -- the bring-up rotates through the
     * candidates across verify retries and records the one that verified, so later
     * re-deskews (e.g. after the TX-framing check) reuse it instead of re-rolling. */
    uint8_t rf_deskew_clk;
    /* Last verified-good RX frame-slot rotation (PHY_CONTROL rx_frame_offset);
     * the bring-up's probe order starts here. */
    uint8_t rf_rx_frame_offset;

    /* Serializes register transactions on the shared Etherbone connection;
     * PCIe register access is a single atomic syscall and bypasses it. */
    pthread_mutex_t reg_lock;
};

extern const struct m2sdr_backend_ops m2sdr_litepcie_backend_ops;
extern const struct m2sdr_backend_ops m2sdr_liteeth_backend_ops;
#ifdef USE_LITEUSB
extern const struct m2sdr_backend_ops m2sdr_liteusb_backend_ops;
#endif

void m2sdr_stream_cleanup(struct m2sdr_dev *dev);
/* The link carries the TX header (first-word marker of each buffer): PCIe, USB3 with
 * M2SDR_FEATURE_USB3_TX_HEADER, Ethernet with M2SDR_FEATURE_ETH_TX_HEADER. */
bool m2sdr_tx_header_supported(struct m2sdr_dev *dev);

/* MONITORX/MWAITX helpers (m2sdr_mwaitx.c) for the low-latency RX wait. */
int m2sdr_mwaitx_supported(void);
void m2sdr_monitorx(const void *addr);
void m2sdr_mwaitx(unsigned int extensions, unsigned int hints, unsigned int clocks);
uint64_t m2sdr_tsc_hz(void);

int m2sdr_log_is_enabled(void);
void m2sdr_log_printf(const char *fmt, ...);

int m2sdr_test_parse_identifier(const char *id, uint16_t *port_out);

/* RX sample grid (m2sdr_stream.c): time on the sample grid of a buffer of 'words' stream words
 * (words / channels sample times) whose header holds hw_ns. Internal, exposed for the unit tests. */
uint64_t m2sdr_rx_grid_stamp(struct m2sdr_dev *dev, uint64_t hw_ns, unsigned words);

/* Timed TX stream (m2sdr_tx_timed.c): reset its state at each TX stream activation/deactivation
 * (the partial buffer is dropped), and its start with the ring ops given (unit tests). */
void m2sdr_tx_timed_reset(struct m2sdr_dev *dev);
int m2sdr_tx_timed_start_ops(struct m2sdr_dev *dev, const struct m2sdr_tx_timed_params *params,
                             const struct m2sdr_tx_timed_ops *ops, unsigned word_bytes, unsigned mtu_words);

#endif /* M2SDR_INTERNAL_H */
