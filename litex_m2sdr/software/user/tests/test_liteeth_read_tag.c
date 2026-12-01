/* SPDX-License-Identifier: BSD-2-Clause
 *
 * Etherbone single reads on a link with more latency than the read timeout, run with the real
 * etherbone.c against a fake board on the loopback interface. Every CSR reads back a value
 * derived from its address. The board can hold back the replies to the reads of one CSR and send
 * the last of them late, just ahead of the reply to the next read.
 *
 * This file is part of LiteX-M2SDR.
 */

#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "etherbone.h"

#define TIMEOUT_MS 20   /* of the read whose reply is held back */
#define ANSWER_MS  2000 /* of the reads the board answers at once */
#define CSR_A      0x100
#define CSR_B      0x104

/* Fake board --------------------------------------------------------------- */

struct fake_board {
    int             fd;
    uint16_t        port;
    pthread_t       thread;
    pthread_mutex_t lock;
    bool            stop;

    bool            hold;      /* Hold back the replies to reads of hold_addr. */
    uint32_t        hold_addr;
    bool            held_valid;
    uint8_t         held[20];
    struct sockaddr_in held_to;
};

static uint32_t csr_value(uint32_t addr)
{
    return 0xc5000000u | addr;
}

static uint32_t get_be32(const uint8_t *p)
{
    uint32_t v;

    memcpy(&v, p, sizeof(v));
    return ntohl(v);
}

static void put_be32(uint8_t *p, uint32_t v)
{
    v = htonl(v);
    memcpy(p, &v, sizeof(v));
}

/* Replies go to the source of the request, as from the gateware. */
static void fake_handle(struct fake_board *b, const uint8_t req[20], const struct sockaddr_in *from)
{
    uint8_t  reply[20];
    uint32_t addr;

    if (req[11] != 1)
        return;

    addr = get_be32(&req[16]);
    /* Header and return address carry over: the gateware echoes both. */
    memcpy(reply, req, 16);
    reply[10] = 1;
    reply[11] = 0;
    put_be32(&reply[16], csr_value(addr));

    if (b->hold && addr == b->hold_addr) {
        memcpy(b->held, reply, sizeof(reply));
        b->held_to    = *from;
        b->held_valid = true;
        return;
    }
    if (b->held_valid) {
        sendto(b->fd, b->held, sizeof(b->held), 0, (struct sockaddr *)&b->held_to, sizeof(b->held_to));
        b->held_valid = false;
    }
    sendto(b->fd, reply, sizeof(reply), 0, (const struct sockaddr *)from, sizeof(*from));
}

static void *fake_main(void *arg)
{
    struct fake_board *b = arg;
    struct pollfd pfd = { .fd = b->fd, .events = POLLIN };

    for (;;) {
        struct sockaddr_in from;
        socklen_t from_len = sizeof(from);
        uint8_t req[20];
        bool stop;

        if (poll(&pfd, 1, 10) == 1 &&
            recvfrom(b->fd, req, sizeof(req), 0, (struct sockaddr *)&from, &from_len) == sizeof(req)) {
            pthread_mutex_lock(&b->lock);
            fake_handle(b, req, &from);
            pthread_mutex_unlock(&b->lock);
        }
        pthread_mutex_lock(&b->lock);
        stop = b->stop;
        pthread_mutex_unlock(&b->lock);
        if (stop)
            return NULL;
    }
}

static int fake_start(struct fake_board *b)
{
    struct sockaddr_in me = { .sin_family = AF_INET };
    socklen_t len = sizeof(me);

    memset(b, 0, sizeof(*b));
    me.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    b->fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (b->fd < 0 ||
        bind(b->fd, (struct sockaddr *)&me, sizeof(me)) != 0 ||
        getsockname(b->fd, (struct sockaddr *)&me, &len) != 0) {
        perror("fake board socket");
        return -1;
    }
    b->port = ntohs(me.sin_port);
    pthread_mutex_init(&b->lock, NULL);
    if (pthread_create(&b->thread, NULL, fake_main, b) != 0) {
        perror("fake board thread");
        return -1;
    }
    return 0;
}

static void fake_stop(struct fake_board *b)
{
    pthread_mutex_lock(&b->lock);
    b->stop = true;
    pthread_mutex_unlock(&b->lock);
    pthread_join(b->thread, NULL);
    close(b->fd);
    pthread_mutex_destroy(&b->lock);
}

static void fake_hold(struct fake_board *b, bool on, uint32_t addr)
{
    pthread_mutex_lock(&b->lock);
    b->hold      = on;
    b->hold_addr = addr;
    pthread_mutex_unlock(&b->lock);
}

/* Tests -------------------------------------------------------------------- */

static int test_read(struct eb_connection *eb)
{
    uint32_t val = 0;

    if (eb_read32_checked(eb, CSR_A, &val) != EB_ERR_OK || val != csr_value(CSR_A))
        return 1;
    if (eb_read32_checked(eb, CSR_B, &val) != EB_ERR_OK || val != csr_value(CSR_B))
        return 1;
    return 0;
}

/* The reply to a read that timed out arrives while the next read waits for its own. */
static int test_late_reply(struct fake_board *b, struct eb_connection *eb)
{
    uint32_t val = 0;
    int err;

    fake_hold(b, true, CSR_A);
    eb_set_timeout(eb, TIMEOUT_MS);
    err = eb_read32_checked(eb, CSR_A, &val);
    eb_set_timeout(eb, ANSWER_MS);
    fake_hold(b, false, 0);
    if (err == EB_ERR_OK)
        return 1;

    if (eb_read32_checked(eb, CSR_B, &val) != EB_ERR_OK || val != csr_value(CSR_B))
        return 1;
    return 0;
}

int main(void)
{
    struct fake_board board;
    struct eb_connection *eb;
    char port[8];
    int rc = 1;

    if (fake_start(&board) != 0)
        return 1;
    snprintf(port, sizeof(port), "%u", board.port);
    eb = eb_connect("127.0.0.1", port, 1);
    if (!eb) {
        fake_stop(&board);
        return 1;
    }
    eb_set_timeout(eb, ANSWER_MS);

    if (test_read(eb) != 0)
        fprintf(stderr, "test_read failed\n");
    else if (test_late_reply(&board, eb) != 0)
        fprintf(stderr, "test_late_reply failed\n");
    else
        rc = 0;

    eb_disconnect(&eb);
    fake_stop(&board);
    if (rc == 0)
        printf("test_liteeth_read_tag: ok\n");
    return rc;
}
