/* SPDX-License-Identifier: BSD-2-Clause
 *
 * LiteEth RDMA (RoCEv2) stream helpers.
 *
 * Host side of the LiteEth RoCEv2 streamer (liteeth/frontend/rocev2.py): the FPGA has no
 * connection manager, its queue pairs are static. The host creates its queue pairs with the
 * verbs, connects them by hand to the queue pair number of the FPGA, and gives its own numbers
 * to the FPGA through registers (done by the caller: this file does not know the registers).
 *
 * - RX: the FPGA sends each message (a frame of the stream) with SENDs on an Unreliable
 *   Connection queue pair: the adapter writes it in a posted buffer. A message with a lost
 *   packet is dropped by the adapter.
 * - TX: each buffer is one SEND message to the FPGA, on a Reliable Connection queue pair (the
 *   adapter waits while the FPGA has no room, and sends again what is lost) or on an
 *   Unreliable Connection one.
 *
 * This file is part of LiteX-M2SDR.
 *
 * Copyright (c) 2026 Enjoy-Digital <enjoy-digital.fr>
 */

#ifndef LITEETH_RDMA_H
#define LITEETH_RDMA_H

#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

struct ibv_context;
struct ibv_pd;
struct ibv_cq;
struct ibv_qp;
struct ibv_mr;
struct ibv_comp_channel;

struct liteeth_rdma_config {
    const char *remote_ip;      /* IP address of the FPGA. */
    int         rx_enable;
    int         tx_enable;
    int         tx_reliable;    /* TX queue pair: 1 Reliable Connection, 0 Unreliable Connection. */
    unsigned    path_mtu;       /* Payload bytes per packet of the FPGA build: 256..4096. */
    size_t      buffer_size;    /* Bytes per buffer: one message. */
    size_t      buffer_count;   /* Buffers per direction. */
    uint32_t    remote_qpn;     /* Queue pair number of the FPGA (the one it accepts for TX). */
    uint32_t    rx_psn;         /* First packet sequence number of the FPGA (RX). */
    uint32_t    tx_psn;         /* First packet sequence number of the host (TX). */
};

struct liteeth_rdma_ctrl {
    struct liteeth_rdma_config cfg;

    /* Device. */
    struct ibv_context      *ctx;
    struct ibv_pd           *pd;
    struct ibv_comp_channel *channel;
    char                     device_name[64];
    uint8_t                  port_num;
    int                      gid_index;
    uint32_t                 local_ip;   /* Host order. */
    uint32_t                 remote_ip;  /* Host order. */

    /* RX. */
    struct ibv_cq *rx_cq;
    struct ibv_qp *rx_qp;
    struct ibv_mr *rx_mr;
    uint8_t       *buf_rd;
    uint32_t      *rx_ready;       /* Ring of the buffers received: index. */
    uint32_t      *rx_length;      /* Bytes received per buffer. */
    size_t         rx_ready_head;
    size_t         rx_ready_count;
    int            rx_user;        /* Buffer given to the user, posted again on the next read. */
    uint32_t       rx_user_length;

    /* TX. */
    struct ibv_cq *tx_cq;
    struct ibv_qp *tx_qp;
    struct ibv_mr *tx_mr;
    uint8_t       *buf_wr;
    size_t         tx_next;        /* Next buffer to give to the user. */
    size_t         tx_outstanding; /* Buffers posted, not completed. */

    /* Diagnostics. */
    uint64_t rx_buffers;
    uint64_t rx_bytes;
    uint64_t rx_short;             /* Messages shorter than a buffer. */
    uint64_t rx_errors;            /* Receive completions in error. */
    uint64_t tx_buffers;
    uint64_t tx_bytes;
    uint64_t tx_errors;            /* Send completions in error (the queue pair is then stopped). */
    int      tx_failed;
};

/* Opens the RDMA device with a RoCEv2 address on the route to the FPGA, creates and connects the
 * queue pairs. Returns 0, or a negative errno value with a message on stderr. */
int  liteeth_rdma_init(struct liteeth_rdma_ctrl *u, const struct liteeth_rdma_config *cfg);
void liteeth_rdma_cleanup(struct liteeth_rdma_ctrl *u);

/* Numbers to give to the FPGA. */
uint32_t liteeth_rdma_rx_qpn(const struct liteeth_rdma_ctrl *u);   /* Destination of the RX stream. */
uint32_t liteeth_rdma_tx_qpn(const struct liteeth_rdma_ctrl *u);   /* Destination of the ACKs (TX). */
uint32_t liteeth_rdma_local_ip(const struct liteeth_rdma_ctrl *u); /* Host order. */

/* Takes the completions; waits up to timeout_ms when nothing is ready (0: no wait). */
void liteeth_rdma_process(struct liteeth_rdma_ctrl *u, int timeout_ms);

/* Next buffer received, or NULL. The previous one is given back to the adapter. */
uint8_t *liteeth_rdma_next_read_buffer(struct liteeth_rdma_ctrl *u);
/* Bytes of the buffer returned by the last liteeth_rdma_next_read_buffer(). */
uint32_t liteeth_rdma_read_length(const struct liteeth_rdma_ctrl *u);

/* Next buffer to fill, or NULL while all the buffers are being sent. */
uint8_t *liteeth_rdma_next_write_buffer(struct liteeth_rdma_ctrl *u);
/* Sends the buffer returned by the last liteeth_rdma_next_write_buffer(). */
int      liteeth_rdma_write_submit(struct liteeth_rdma_ctrl *u);
/* Buffers posted and not sent (Reliable Connection: not acknowledged) yet. */
size_t   liteeth_rdma_write_outstanding(const struct liteeth_rdma_ctrl *u);

static inline size_t liteeth_rdma_buffer_size (const struct liteeth_rdma_ctrl *u){ return u->cfg.buffer_size; }
static inline size_t liteeth_rdma_buffer_count(const struct liteeth_rdma_ctrl *u){ return u->cfg.buffer_count; }

#ifdef __cplusplus
}
#endif
#endif /* LITEETH_RDMA_H */
