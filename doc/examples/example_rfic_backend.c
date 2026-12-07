/* SPDX-License-Identifier: BSD-2-Clause
 *
 * Example of a libm2sdr RFIC backend (doc/manual/18_adding_a_board.md), for the stand-in RFIC of
 * doc/examples/example_board.py: no RF, fixed rate, data loopback control.
 *
 * Copyright (c) 2026 Enjoy-Digital <enjoy-digital.fr>
 */

#include <stdbool.h>
#include <stdint.h>

#include "m2sdr.h"
#include "m2sdr_rfic.h"

/* Register of the example RFIC core (example_rfic at CSR location 50: 50 * 0x800). */
#define EXAMPLE_RFIC_CONTROL_ADDR 0x19000

static int example_get_info(struct m2sdr_dev *dev, struct m2sdr_rfic_info *info)
{
    (void)dev;
    info->rx_channels       = 2;
    info->tx_channels       = 2;
    info->sample_bits       = 16;
    info->sample_rate_min   = 61440000;
    info->sample_rate_max   = 61440000;
    info->sample_rate_count = 1;
    info->sample_rates[0]   = 61440000;
    return M2SDR_ERR_OK;
}

static int example_apply_config(struct m2sdr_dev *dev, const struct m2sdr_config *cfg)
{
    (void)dev;
    return cfg->sample_rate == 61440000 ? M2SDR_ERR_OK : M2SDR_ERR_RANGE;
}

static int example_set_data_loopback(struct m2sdr_dev *dev, bool enable)
{
    return m2sdr_reg_write(dev, EXAMPLE_RFIC_CONTROL_ADDR, enable ? 1 : 0) ? M2SDR_ERR_IO : M2SDR_ERR_OK;
}

static int example_get_data_loopback(struct m2sdr_dev *dev, bool *enabled)
{
    uint32_t control;

    if (m2sdr_reg_read(dev, EXAMPLE_RFIC_CONTROL_ADDR, &control))
        return M2SDR_ERR_IO;
    *enabled = control & 1;
    return M2SDR_ERR_OK;
}

static const struct m2sdr_rfic_ops example_rfic_ops = {
    .name              = "Example",
    .apply_config      = example_apply_config,
    .get_info          = example_get_info,
    .set_data_loopback = example_set_data_loopback,
    .get_data_loopback = example_get_data_loopback,
};

/* Called by the application before m2sdr_open(): backend of the RFIC type, name of the board ID. */
int example_rfic_register(void)
{
    int rc = m2sdr_rfic_register(M2SDR_RFIC_EXTERNAL, &example_rfic_ops);
    if (rc != M2SDR_ERR_OK)
        return rc;
    return m2sdr_board_register_name(0x80, "Example");
}
