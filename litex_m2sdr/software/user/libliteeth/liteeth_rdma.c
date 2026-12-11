/* SPDX-License-Identifier: BSD-2-Clause
 *
 * LiteEth RDMA (RoCEv2) stream helpers.
 *
 * This file is part of LiteX-M2SDR.
 *
 * Copyright (c) 2026 Enjoy-Digital <enjoy-digital.fr>
 */

#include <errno.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>

#include <infiniband/verbs.h>

#include "liteeth_rdma.h"

#define RDMA_ERR(...) fprintf(stderr, "liteeth_rdma: " __VA_ARGS__)

/* Address ---------------------------------------------------------------------------------------*/

/* IP address the host uses to reach the FPGA (host order). */
static int rdma_local_ip(uint32_t remote_ip, uint32_t *local_ip)
{
    struct sockaddr_in addr;
    socklen_t          len = sizeof(addr);
    int                ret = -1;
    int                sock = socket(AF_INET, SOCK_DGRAM, 0);

    if (sock < 0)
        return -errno;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family      = AF_INET;
    addr.sin_port        = htons(4791);
    addr.sin_addr.s_addr = htonl(remote_ip);
    if (connect(sock, (struct sockaddr *)&addr, sizeof(addr)) == 0 &&
        getsockname(sock, (struct sockaddr *)&addr, &len) == 0) {
        *local_ip = ntohl(addr.sin_addr.s_addr);
        ret = 0;
    } else {
        ret = -errno;
    }
    close(sock);
    return ret;
}

/* RoCEv2 address of an IPv4 address: IPv4-mapped IPv6. */
static void rdma_ipv4_gid(uint32_t ip, union ibv_gid *gid)
{
    memset(gid, 0, sizeof(*gid));
    gid->raw[10] = 0xff;
    gid->raw[11] = 0xff;
    gid->raw[12] = ip >> 24;
    gid->raw[13] = ip >> 16;
    gid->raw[14] = ip >> 8;
    gid->raw[15] = ip;
}

/* Device, port and GID index with the RoCEv2 address of local_ip. */
static int rdma_open_device(struct liteeth_rdma_ctrl *u)
{
    struct ibv_device **devices;
    union ibv_gid       wanted;
    int                 count = 0;
    int                 found = 0;

    rdma_ipv4_gid(u->local_ip, &wanted);
    devices = ibv_get_device_list(&count);
    if (!devices || count == 0) {
        RDMA_ERR("no RDMA device (is the driver of the adapter loaded?).\n");
        if (devices)
            ibv_free_device_list(devices);
        return -ENODEV;
    }
    for (int d = 0; d < count && !found; d++) {
        struct ibv_context    *ctx = ibv_open_device(devices[d]);
        struct ibv_device_attr dev_attr;

        if (!ctx)
            continue;
        if (ibv_query_device(ctx, &dev_attr) != 0) {
            ibv_close_device(ctx);
            continue;
        }
        for (int port = 1; port <= dev_attr.phys_port_cnt && !found; port++) {
            struct ibv_port_attr port_attr;

            if (ibv_query_port(ctx, port, &port_attr) != 0)
                continue;
            if (port_attr.link_layer != IBV_LINK_LAYER_ETHERNET)
                continue;
            for (int i = 0; i < port_attr.gid_tbl_len; i++) {
                struct ibv_gid_entry entry;

                if (ibv_query_gid_ex(ctx, port, i, &entry, 0) != 0)
                    continue;
                if (entry.gid_type != IBV_GID_TYPE_ROCE_V2)
                    continue;
                if (memcmp(&entry.gid, &wanted, sizeof(wanted)) != 0)
                    continue;
                u->ctx       = ctx;
                u->port_num  = port;
                u->gid_index = i;
                snprintf(u->device_name, sizeof(u->device_name), "%s",
                    ibv_get_device_name(devices[d]));
                found = 1;
                break;
            }
        }
        if (!found)
            ibv_close_device(ctx);
    }
    ibv_free_device_list(devices);
    if (!found) {
        struct in_addr a = { .s_addr = htonl(u->local_ip) };
        RDMA_ERR("no RDMA device with a RoCEv2 address for %s (the interface to the FPGA "
                 "must be the one of an RDMA adapter, or have Soft-RoCE on it).\n", inet_ntoa(a));
        return -ENODEV;
    }
    return 0;
}

/* Queue pairs -----------------------------------------------------------------------------------*/

static enum ibv_mtu rdma_mtu(unsigned mtu)
{
    switch (mtu) {
    case 256:  return IBV_MTU_256;
    case 512:  return IBV_MTU_512;
    case 1024: return IBV_MTU_1024;
    case 2048: return IBV_MTU_2048;
    case 4096: return IBV_MTU_4096;
    default:   return 0;
    }
}

static struct ibv_qp *rdma_create_qp(struct liteeth_rdma_ctrl *u, struct ibv_cq *cq,
                                     enum ibv_qp_type type, int send_wr, int recv_wr)
{
    struct ibv_qp_init_attr attr;

    memset(&attr, 0, sizeof(attr));
    attr.send_cq          = cq;
    attr.recv_cq          = cq;
    attr.qp_type          = type;
    attr.sq_sig_all       = 1;
    attr.cap.max_send_wr  = send_wr;
    attr.cap.max_recv_wr  = recv_wr;
    attr.cap.max_send_sge = 1;
    attr.cap.max_recv_sge = 1;
    return ibv_create_qp(u->pd, &attr);
}

/* Connects a queue pair to the FPGA: Init, Ready To Receive and, to send, Ready To Send. */
static int rdma_connect_qp(struct liteeth_rdma_ctrl *u, struct ibv_qp *qp, int reliable,
                           uint32_t rq_psn, uint32_t sq_psn, int to_send)
{
    struct ibv_qp_attr attr;
    int                mask;
    int                ret;

    /* Init. */
    memset(&attr, 0, sizeof(attr));
    attr.qp_state        = IBV_QPS_INIT;
    attr.pkey_index      = 0;
    attr.port_num        = u->port_num;
    attr.qp_access_flags = 0;
    ret = ibv_modify_qp(qp, &attr,
        IBV_QP_STATE | IBV_QP_PKEY_INDEX | IBV_QP_PORT | IBV_QP_ACCESS_FLAGS);
    if (ret) {
        RDMA_ERR("queue pair to Init: %s.\n", strerror(ret));
        return -ret;
    }

    /* Ready To Receive. */
    memset(&attr, 0, sizeof(attr));
    attr.qp_state              = IBV_QPS_RTR;
    attr.path_mtu              = rdma_mtu(u->cfg.path_mtu);
    attr.dest_qp_num           = u->cfg.remote_qpn;
    attr.rq_psn                = rq_psn & 0xffffff;
    attr.ah_attr.is_global     = 1;
    attr.ah_attr.port_num      = u->port_num;
    attr.ah_attr.grh.sgid_index = u->gid_index;
    attr.ah_attr.grh.hop_limit = 64;
    rdma_ipv4_gid(u->remote_ip, &attr.ah_attr.grh.dgid);
    mask = IBV_QP_STATE | IBV_QP_AV | IBV_QP_PATH_MTU | IBV_QP_DEST_QPN | IBV_QP_RQ_PSN;
    if (reliable) {
        attr.max_dest_rd_atomic = 0;
        attr.min_rnr_timer      = 1;
        mask |= IBV_QP_MAX_DEST_RD_ATOMIC | IBV_QP_MIN_RNR_TIMER;
    }
    ret = ibv_modify_qp(qp, &attr, mask);
    if (ret) {
        RDMA_ERR("queue pair to Ready To Receive: %s (does the FPGA answer to ping?).\n",
            strerror(ret));
        return -ret;
    }
    if (!to_send)
        return 0;

    /* Ready To Send. */
    memset(&attr, 0, sizeof(attr));
    attr.qp_state = IBV_QPS_RTS;
    attr.sq_psn   = sq_psn & 0xffffff;
    mask = IBV_QP_STATE | IBV_QP_SQ_PSN;
    if (reliable) {
        attr.timeout       = 12; /* 4.096us * 2^12: 16.8ms before sending again without ACK. */
        attr.retry_cnt     = 7;
        attr.rnr_retry     = 7;  /* No limit: the FPGA paces the stream with RNR NAKs. */
        attr.max_rd_atomic = 0;
        mask |= IBV_QP_TIMEOUT | IBV_QP_RETRY_CNT | IBV_QP_RNR_RETRY | IBV_QP_MAX_QP_RD_ATOMIC;
    }
    ret = ibv_modify_qp(qp, &attr, mask);
    if (ret) {
        RDMA_ERR("queue pair to Ready To Send: %s.\n", strerror(ret));
        return -ret;
    }
    return 0;
}

static int rdma_post_recv(struct liteeth_rdma_ctrl *u, uint32_t index)
{
    struct ibv_sge      sge;
    struct ibv_recv_wr  wr;
    struct ibv_recv_wr *bad;

    sge.addr   = (uintptr_t)(u->buf_rd + (size_t)index * u->cfg.buffer_size);
    sge.length = u->cfg.buffer_size;
    sge.lkey   = u->rx_mr->lkey;
    memset(&wr, 0, sizeof(wr));
    wr.wr_id   = index;
    wr.sg_list = &sge;
    wr.num_sge = 1;
    return -ibv_post_recv(u->rx_qp, &wr, &bad);
}

/* Init / Cleanup --------------------------------------------------------------------------------*/

static void *rdma_alloc(size_t size)
{
    void  *p    = NULL;
    long   page = sysconf(_SC_PAGESIZE);

    if (posix_memalign(&p, page > 0 ? (size_t)page : 4096, size) != 0)
        return NULL;
    memset(p, 0, size);
    return p;
}

int liteeth_rdma_init(struct liteeth_rdma_ctrl *u, const struct liteeth_rdma_config *cfg)
{
    struct in_addr remote;
    size_t         bytes;
    int            ret;

    memset(u, 0, sizeof(*u));
    u->cfg     = *cfg;
    u->rx_user = -1;
    if (!cfg->remote_ip || inet_aton(cfg->remote_ip, &remote) == 0) {
        RDMA_ERR("invalid IP address.\n");
        return -EINVAL;
    }
    if (!rdma_mtu(cfg->path_mtu) || cfg->buffer_size == 0 || cfg->buffer_count < 2) {
        RDMA_ERR("invalid path MTU or buffers.\n");
        return -EINVAL;
    }
    u->remote_ip = ntohl(remote.s_addr);
    bytes        = cfg->buffer_size * cfg->buffer_count;

    ret = rdma_local_ip(u->remote_ip, &u->local_ip);
    if (ret) {
        RDMA_ERR("no route to %s.\n", cfg->remote_ip);
        return ret;
    }
    ret = rdma_open_device(u);
    if (ret)
        return ret;

    ret = -ENOMEM;
    u->pd      = ibv_alloc_pd(u->ctx);
    u->channel = ibv_create_comp_channel(u->ctx);
    if (!u->pd || !u->channel)
        goto error;

    if (cfg->rx_enable) {
        u->buf_rd    = rdma_alloc(bytes);
        u->rx_ready  = calloc(cfg->buffer_count, sizeof(*u->rx_ready));
        u->rx_length = calloc(cfg->buffer_count, sizeof(*u->rx_length));
        if (!u->buf_rd || !u->rx_ready || !u->rx_length)
            goto error;
        u->rx_mr = ibv_reg_mr(u->pd, u->buf_rd, bytes, IBV_ACCESS_LOCAL_WRITE);
        u->rx_cq = ibv_create_cq(u->ctx, cfg->buffer_count, NULL, u->channel, 0);
        if (!u->rx_mr || !u->rx_cq)
            goto error_verbs;
        u->rx_qp = rdma_create_qp(u, u->rx_cq, IBV_QPT_UC, 1, cfg->buffer_count);
        if (!u->rx_qp)
            goto error_verbs;
        ret = rdma_connect_qp(u, u->rx_qp, 0, cfg->rx_psn, 0, 0);
        if (ret)
            goto error;
        for (size_t i = 0; i < cfg->buffer_count; i++) {
            ret = rdma_post_recv(u, i);
            if (ret)
                goto error;
        }
    }

    if (cfg->tx_enable) {
        u->buf_wr = rdma_alloc(bytes);
        if (!u->buf_wr)
            goto error;
        u->tx_mr = ibv_reg_mr(u->pd, u->buf_wr, bytes, 0);
        u->tx_cq = ibv_create_cq(u->ctx, cfg->buffer_count, NULL, u->channel, 0);
        if (!u->tx_mr || !u->tx_cq)
            goto error_verbs;
        u->tx_qp = rdma_create_qp(u, u->tx_cq,
            cfg->tx_reliable ? IBV_QPT_RC : IBV_QPT_UC, cfg->buffer_count, 1);
        if (!u->tx_qp)
            goto error_verbs;
        ret = rdma_connect_qp(u, u->tx_qp, cfg->tx_reliable, 0, cfg->tx_psn, 1);
        if (ret)
            goto error;
    }
    return 0;

error_verbs:
    ret = errno ? -errno : -EIO;
    RDMA_ERR("verbs setup: %s.\n", strerror(-ret));
error:
    liteeth_rdma_cleanup(u);
    return ret;
}

void liteeth_rdma_cleanup(struct liteeth_rdma_ctrl *u)
{
    if (u->rx_qp)   ibv_destroy_qp(u->rx_qp);
    if (u->tx_qp)   ibv_destroy_qp(u->tx_qp);
    if (u->rx_cq)   ibv_destroy_cq(u->rx_cq);
    if (u->tx_cq)   ibv_destroy_cq(u->tx_cq);
    if (u->rx_mr)   ibv_dereg_mr(u->rx_mr);
    if (u->tx_mr)   ibv_dereg_mr(u->tx_mr);
    if (u->channel) ibv_destroy_comp_channel(u->channel);
    if (u->pd)      ibv_dealloc_pd(u->pd);
    if (u->ctx)     ibv_close_device(u->ctx);
    free(u->buf_rd);
    free(u->buf_wr);
    free(u->rx_ready);
    free(u->rx_length);
    memset(u, 0, sizeof(*u));
    u->rx_user = -1;
}

uint32_t liteeth_rdma_rx_qpn(const struct liteeth_rdma_ctrl *u)
{
    return u->rx_qp ? u->rx_qp->qp_num : 0;
}

uint32_t liteeth_rdma_tx_qpn(const struct liteeth_rdma_ctrl *u)
{
    return u->tx_qp ? u->tx_qp->qp_num : 0;
}

uint32_t liteeth_rdma_local_ip(const struct liteeth_rdma_ctrl *u)
{
    return u->local_ip;
}

/* Completions -----------------------------------------------------------------------------------*/

static int rdma_poll(struct liteeth_rdma_ctrl *u)
{
    struct ibv_wc wc[32];
    int           total = 0;
    int           n;

    if (u->rx_cq) {
        while (u->rx_ready_count < u->cfg.buffer_count &&
               (n = ibv_poll_cq(u->rx_cq, 32, wc)) > 0) {
            for (int i = 0; i < n; i++) {
                uint32_t index = (uint32_t)wc[i].wr_id;

                if (wc[i].status != IBV_WC_SUCCESS) {
                    /* The buffer is not used: give it back. */
                    u->rx_errors++;
                    (void)rdma_post_recv(u, index);
                    continue;
                }
                u->rx_length[index] = wc[i].byte_len;
                u->rx_ready[(u->rx_ready_head + u->rx_ready_count) % u->cfg.buffer_count] = index;
                u->rx_ready_count++;
                u->rx_buffers++;
                u->rx_bytes += wc[i].byte_len;
                if (wc[i].byte_len != u->cfg.buffer_size)
                    u->rx_short++;
            }
            total += n;
        }
    }
    if (u->tx_cq) {
        while ((n = ibv_poll_cq(u->tx_cq, 32, wc)) > 0) {
            for (int i = 0; i < n; i++) {
                if (wc[i].status != IBV_WC_SUCCESS) {
                    if (!u->tx_failed)
                        RDMA_ERR("send failed: %s.\n", ibv_wc_status_str(wc[i].status));
                    u->tx_errors++;
                    u->tx_failed = 1;
                }
                if (u->tx_outstanding)
                    u->tx_outstanding--;
            }
            total += n;
        }
    }
    return total;
}

void liteeth_rdma_process(struct liteeth_rdma_ctrl *u, int timeout_ms)
{
    struct pollfd  pfd;
    struct ibv_cq *cq;
    void          *cq_ctx;

    if (rdma_poll(u) > 0 || timeout_ms <= 0 || !u->channel)
        return;

    /* Nothing ready: wait for a completion. */
    if (u->rx_cq)
        ibv_req_notify_cq(u->rx_cq, 0);
    if (u->tx_cq)
        ibv_req_notify_cq(u->tx_cq, 0);
    if (rdma_poll(u) > 0)
        return;
    pfd.fd      = u->channel->fd;
    pfd.events  = POLLIN;
    pfd.revents = 0;
    if (poll(&pfd, 1, timeout_ms) > 0 && ibv_get_cq_event(u->channel, &cq, &cq_ctx) == 0)
        ibv_ack_cq_events(cq, 1);
    rdma_poll(u);
}

/* Buffers ---------------------------------------------------------------------------------------*/

uint8_t *liteeth_rdma_next_read_buffer(struct liteeth_rdma_ctrl *u)
{
    uint32_t index;

    if (!u->rx_qp || u->rx_ready_count == 0)
        return NULL;
    if (u->rx_user >= 0)
        (void)rdma_post_recv(u, (uint32_t)u->rx_user);
    index             = u->rx_ready[u->rx_ready_head];
    u->rx_ready_head  = (u->rx_ready_head + 1) % u->cfg.buffer_count;
    u->rx_ready_count--;
    u->rx_user        = (int)index;
    u->rx_user_length = u->rx_length[index];
    return u->buf_rd + (size_t)index * u->cfg.buffer_size;
}

uint32_t liteeth_rdma_read_length(const struct liteeth_rdma_ctrl *u)
{
    return u->rx_user_length;
}

uint8_t *liteeth_rdma_next_write_buffer(struct liteeth_rdma_ctrl *u)
{
    if (!u->tx_qp || u->tx_failed || u->tx_outstanding >= u->cfg.buffer_count)
        return NULL;
    return u->buf_wr + u->tx_next * u->cfg.buffer_size;
}

int liteeth_rdma_write_submit(struct liteeth_rdma_ctrl *u)
{
    struct ibv_sge      sge;
    struct ibv_send_wr  wr;
    struct ibv_send_wr *bad;
    int                 ret;

    if (!u->tx_qp || u->tx_failed)
        return -EIO;
    if (u->tx_outstanding >= u->cfg.buffer_count)
        return -EAGAIN;
    sge.addr   = (uintptr_t)(u->buf_wr + u->tx_next * u->cfg.buffer_size);
    sge.length = u->cfg.buffer_size;
    sge.lkey   = u->tx_mr->lkey;
    memset(&wr, 0, sizeof(wr));
    wr.wr_id      = u->tx_next;
    wr.sg_list    = &sge;
    wr.num_sge    = 1;
    wr.opcode     = IBV_WR_SEND;
    wr.send_flags = IBV_SEND_SIGNALED;
    ret = ibv_post_send(u->tx_qp, &wr, &bad);
    if (ret)
        return -ret;
    u->tx_next = (u->tx_next + 1) % u->cfg.buffer_count;
    u->tx_outstanding++;
    u->tx_buffers++;
    u->tx_bytes += u->cfg.buffer_size;
    return 0;
}

size_t liteeth_rdma_write_outstanding(const struct liteeth_rdma_ctrl *u)
{
    return u->tx_outstanding;
}
