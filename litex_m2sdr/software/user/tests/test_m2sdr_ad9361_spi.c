/* SPDX-License-Identifier: BSD-2-Clause
 *
 * Unit tests for the AD9361 SPI helpers, run with the real m2sdr_ad9361_spi.c
 * against an in-memory fake of the SPI bridge and the chip's register file.
 * The fake can lose the reply to a read, as a dropped Etherbone packet does.
 */

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#include "csr.h"
#include "etherbone.h"
#include "litepcie_helpers.h"
#include "m2sdr_ad9361_spi.h"

#define NO_ADDR 0xffffffff
#define AD9361_REGS 0x400

/* SPI bridge fake ---------------------------------------------------------- */

struct eb_connection {
    uint32_t mosi;
    uint32_t miso;
    unsigned busy;       /* STATUS reads before DONE shows */
    unsigned starts;
    uint8_t  regs[AD9361_REGS];

    uint32_t lose_reads_of; /* CSR whose reads get no reply, or NO_ADDR */
    int      last_error;
};

static void fake_init(struct eb_connection *f)
{
    *f = (struct eb_connection){ .lose_reads_of = NO_ADDR };
}

void eb_write32(struct eb_connection *f, uint32_t val, uint32_t addr)
{
    f->last_error = EB_ERR_OK;
    if (addr == CSR_AD9361_SPI_MOSI_ADDR) {
        f->mosi = val;
    } else if (addr == CSR_AD9361_SPI_CONTROL_ADDR && (val & SPI_CONTROL_START)) {
        uint16_t reg = (f->mosi >> 8) & (AD9361_REGS - 1);

        if (f->mosi & (1 << 23))
            f->regs[reg] = f->mosi & 0xff;
        else
            f->miso = f->regs[reg];
        f->busy = 3;
        f->starts++;
    }
}

uint32_t eb_read32(struct eb_connection *f, uint32_t addr)
{
    if (addr == f->lose_reads_of) {
        f->last_error = EB_ERR_TIMEOUT;
        return 0xffffffff;
    }
    f->last_error = EB_ERR_OK;
    if (addr == CSR_AD9361_SPI_STATUS_ADDR) {
        if (f->busy) {
            f->busy--;
            return 0;
        }
        return SPI_STATUS_DONE;
    }
    if (addr == CSR_AD9361_SPI_MISO_ADDR)
        return f->miso;
    return 0;
}

int eb_get_last_error(struct eb_connection *f)
{
    return f->last_error;
}

/* The handle is never a PCIe file descriptor here. */
uint32_t litepcie_readl(int fd, uint32_t addr)
{
    (void)fd;
    (void)addr;
    abort();
}

void litepcie_writel(int fd, uint32_t addr, uint32_t val)
{
    (void)fd;
    (void)addr;
    (void)val;
    abort();
}

/* Tests -------------------------------------------------------------------- */

static int test_round_trip(void)
{
    struct eb_connection f;
    uint8_t dat = 0;

    fake_init(&f);
    if (!m2sdr_ad9361_spi_write_checked(&f, 0x123, 0x5a))
        return 1;
    if (!m2sdr_ad9361_spi_read_checked(&f, 0x123, &dat) || dat != 0x5a)
        return 1;
    return f.starts == 2 ? 0 : 1;
}

/* A read that fails returns all ones, in which the done bit is set. */
static int test_lost_status_read(void)
{
    struct eb_connection f;
    uint8_t dat = 0x77;

    fake_init(&f);
    f.lose_reads_of = CSR_AD9361_SPI_STATUS_ADDR;
    if (m2sdr_ad9361_spi_write_checked(&f, 0x123, 0x5a))
        return 1;
    if (m2sdr_ad9361_spi_read_checked(&f, 0x123, &dat) || dat != 0x77)
        return 1;
    return 0;
}

static int test_lost_miso_read(void)
{
    struct eb_connection f;
    uint8_t dat = 0x77;

    fake_init(&f);
    f.regs[0x037] = 0x0a;
    f.lose_reads_of = CSR_AD9361_SPI_MISO_ADDR;
    if (m2sdr_ad9361_spi_read_checked(&f, 0x037, &dat) || dat != 0x77)
        return 1;
    return 0;
}

int main(void)
{
    if (test_round_trip() != 0) {
        fprintf(stderr, "test_round_trip failed\n");
        return 1;
    }
    if (test_lost_status_read() != 0) {
        fprintf(stderr, "test_lost_status_read failed\n");
        return 1;
    }
    if (test_lost_miso_read() != 0) {
        fprintf(stderr, "test_lost_miso_read failed\n");
        return 1;
    }

    printf("test_m2sdr_ad9361_spi: ok\n");
    return 0;
}
