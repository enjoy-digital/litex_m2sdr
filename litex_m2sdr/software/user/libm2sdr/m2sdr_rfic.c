/* SPDX-License-Identifier: BSD-2-Clause
 *
 * LiteX-M2SDR RFIC backend selection and description.
 *
 * Copyright (c) 2026 Enjoy-Digital <enjoy-digital.fr>
 */

#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>

#include "csr.h"
#include "m2sdr_internal.h"
#include "m2sdr_rfic_internal.h"

/* Capability Registers ---------------------------------------------------------------------------*/

static unsigned m2sdr_field(uint32_t reg, unsigned offset, unsigned size)
{
    return (reg >> offset) & ((1u << size) - 1u);
}

#ifdef CSR_CAPABILITY_BOARD_ADDR
#define BOARD_FIELD(reg, name) \
    m2sdr_field(reg, CSR_CAPABILITY_BOARD_##name##_OFFSET, CSR_CAPABILITY_BOARD_##name##_SIZE)
#else
#define BOARD_FIELD(reg, name) 0
#endif

/* Registry ---------------------------------------------------------------------------------------*/

#define M2SDR_RFIC_TYPES 16

static const struct m2sdr_rfic_ops *m2sdr_rfic_backends[M2SDR_RFIC_TYPES];

/* Names of the board IDs outside this repository (0x80-0xff). */
#define M2SDR_BOARD_ID_EXTERNAL 0x80
#define M2SDR_BOARD_IDS         0x100

static const char *m2sdr_board_names[M2SDR_BOARD_IDS - M2SDR_BOARD_ID_EXTERNAL];
static const struct m2sdr_fpga_sensors_scale *m2sdr_board_sensors[M2SDR_BOARD_IDS - M2SDR_BOARD_ID_EXTERNAL];

/* RFIC type without a registered backend: the RF calls return M2SDR_ERR_UNSUPPORTED. */
static const struct m2sdr_rfic_ops m2sdr_rfic_unsupported_ops = {
    .name = "Unknown",
};

int m2sdr_rfic_register(unsigned rfic_type, const struct m2sdr_rfic_ops *ops)
{
    if (rfic_type < M2SDR_RFIC_EXTERNAL || rfic_type >= M2SDR_RFIC_TYPES)
        return M2SDR_ERR_INVAL;
    m2sdr_rfic_backends[rfic_type] = ops;
    return M2SDR_ERR_OK;
}

/* Device Accessors -------------------------------------------------------------------------------*/

unsigned m2sdr_rfic_index(struct m2sdr_dev *dev)
{
    return dev ? dev->rfic_index : 0;
}

unsigned m2sdr_rfic_stream(struct m2sdr_dev *dev)
{
    return dev ? dev->rfic_stream : 0;
}

void *m2sdr_rfic_priv(struct m2sdr_dev *dev)
{
    return dev ? dev->rfic_priv : NULL;
}

void m2sdr_rfic_set_priv(struct m2sdr_dev *dev, void *priv)
{
    if (dev)
        dev->rfic_priv = priv;
}

/* Selection --------------------------------------------------------------------------------------*/

/* Chain of the device: PCIe DMA channel of the device node (one channel per chain), else 0. */
static unsigned m2sdr_rfic_device_chain(struct m2sdr_dev *dev)
{
#ifdef LITEPCIE_IOCTL_CHAN_INFO
    if (dev->transport == M2SDR_TRANSPORT_LITEPCIE && dev->fd >= 0) {
        struct litepcie_ioctl_chan_info info;

        memset(&info, 0, sizeof(info));
        if (ioctl(dev->fd, LITEPCIE_IOCTL_CHAN_INFO, &info) == 0)
            return info.index;
    }
#endif
    return 0;
}

const struct m2sdr_rfic_ops *m2sdr_rfic_ops_get(struct m2sdr_dev *dev)
{
    uint32_t reg     = 0;
    unsigned streams = 1;
    unsigned chain;
    unsigned type;

    if (!dev)
        return NULL;
    if (dev->rfic_selected)
        return dev->rfic_ops;

    dev->rfic_selected = 1;
    dev->rfic_ops      = NULL;
    dev->rfic_index    = 0;
    dev->rfic_count    = 1;
    dev->rfic_stream   = 0;
#ifdef CSR_CAPABILITY_BOARD_ADDR
    /* Gateware without the board register: reads 0 (AD9361). */
    if (m2sdr_reg_read(dev, CSR_CAPABILITY_BOARD_ADDR, &reg) != 0 || reg == 0xffffffffu)
        reg = 0;
#endif
    dev->board_reg = reg;
    if (BOARD_FIELD(reg, RFIC_COUNT) > 0)
        dev->rfic_count = BOARD_FIELD(reg, RFIC_COUNT);

    type = BOARD_FIELD(reg, RFIC_TYPE);
    if (type == M2SDR_RFIC_AD9361)
        return NULL;
    dev->rfic_ops = m2sdr_rfic_backends[type] ? m2sdr_rfic_backends[type] : &m2sdr_rfic_unsupported_ops;

    /* RFIC and stream of the device (capability chains register): chain = PCIe DMA channel,
     * RFIC = chain / streams, stream = chain % streams. */
#ifdef CSR_CAPABILITY_CHAINS_ADDR
    {
        uint32_t chains = 0;
        if (m2sdr_reg_read(dev, CSR_CAPABILITY_CHAINS_ADDR, &chains) == 0 && chains != 0xffffffffu)
            streams = m2sdr_field(chains, CSR_CAPABILITY_CHAINS_RFIC_STREAMS_OFFSET,
                                  CSR_CAPABILITY_CHAINS_RFIC_STREAMS_SIZE);
    }
#endif
    if (streams == 0)
        streams = 1;
    chain            = m2sdr_rfic_device_chain(dev);
    dev->rfic_index  = chain / streams;
    dev->rfic_stream = chain % streams;
    if (dev->rfic_index >= dev->rfic_count) {
        dev->rfic_index  = 0;
        dev->rfic_stream = 0;
    }
    return dev->rfic_ops;
}

int m2sdr_board_register_name(unsigned board_id, const char *name)
{
    if (board_id < M2SDR_BOARD_ID_EXTERNAL || board_id >= M2SDR_BOARD_IDS)
        return M2SDR_ERR_INVAL;
    m2sdr_board_names[board_id - M2SDR_BOARD_ID_EXTERNAL] = name;
    return M2SDR_ERR_OK;
}

const char *m2sdr_board_name(unsigned board_id)
{
    if (board_id == 0x00)
        return "LiteX-M2SDR";
    if (board_id < M2SDR_BOARD_ID_EXTERNAL || board_id >= M2SDR_BOARD_IDS)
        return NULL;
    return m2sdr_board_names[board_id - M2SDR_BOARD_ID_EXTERNAL];
}

int m2sdr_board_register_sensors(unsigned board_id, const struct m2sdr_fpga_sensors_scale *scale)
{
    if (board_id < M2SDR_BOARD_ID_EXTERNAL || board_id >= M2SDR_BOARD_IDS || (scale && scale->full_scale == 0))
        return M2SDR_ERR_INVAL;
    m2sdr_board_sensors[board_id - M2SDR_BOARD_ID_EXTERNAL] = scale;
    return M2SDR_ERR_OK;
}

void m2sdr_board_scale_sensors(struct m2sdr_dev *dev, uint32_t temperature, uint32_t vccint,
                               uint32_t vccaux, uint32_t vccbram, struct m2sdr_fpga_sensors *sensors)
{
    /* 7-Series XADC. */
    static const struct m2sdr_fpga_sensors_scale xadc = {
        .full_scale         = 4096.0,
        .temperature_scale  = 503.975,
        .temperature_offset = 273.15,
        .voltage_scale      = 3.0,
    };
    const struct m2sdr_fpga_sensors_scale *scale = NULL;
    unsigned board_id;

    m2sdr_rfic_ops_get(dev); /* Reads the board register on the first call. */
    board_id = BOARD_FIELD(dev->board_reg, BOARD_ID);
    if (board_id >= M2SDR_BOARD_ID_EXTERNAL && board_id < M2SDR_BOARD_IDS)
        scale = m2sdr_board_sensors[board_id - M2SDR_BOARD_ID_EXTERNAL];
    if (!scale)
        scale = &xadc;

    sensors->temperature_c = temperature * scale->temperature_scale / scale->full_scale - scale->temperature_offset;
    sensors->vccint_v      = vccint  / scale->full_scale * scale->voltage_scale;
    sensors->vccaux_v      = vccaux  / scale->full_scale * scale->voltage_scale;
    sensors->vccbram_v     = vccbram / scale->full_scale * scale->voltage_scale;
}

int m2sdr_board_has_si5351(struct m2sdr_dev *dev)
{
    if (!dev)
        return 0;
    m2sdr_rfic_ops_get(dev); /* Reads the board register on the first call. */
    return BOARD_FIELD(dev->board_reg, BOARD_ID) == 0; /* LiteX-M2SDR. */
}

void m2sdr_rfic_close(struct m2sdr_dev *dev)
{
    if (!dev)
        return;
    if (dev->rfic_ops && dev->rfic_ops->close)
        dev->rfic_ops->close(dev);
    dev->rfic_ops      = NULL;
    dev->rfic_selected = 0;
    dev->rfic_priv     = NULL;
}

/* Description ------------------------------------------------------------------------------------*/

static void m2sdr_rfic_ad9361_info(struct m2sdr_rfic_info *info)
{
    info->type            = M2SDR_RFIC_AD9361;
    info->name            = "AD9361";
    info->rx_channels     = 2;
    info->tx_channels     = 2;
    info->sample_bits     = 12;
    info->rx_freq_min     = 70000000LL;
    info->rx_freq_max     = 6000000000LL;
    info->tx_freq_min     = 47000000LL;
    info->tx_freq_max     = 6000000000LL;
    info->sample_rate_min = 550000LL;
    info->sample_rate_max = 122880000LL;
    info->bandwidth_min   = 200000LL;
    info->bandwidth_max   = 56000000LL;
    info->rx_gain_min     = 0;
    info->rx_gain_max     = 73;
    info->tx_att_min      = 0;
    info->tx_att_max      = 89;
    info->rx_agc          = true;
}

int m2sdr_get_rfic_info(struct m2sdr_dev *dev, struct m2sdr_rfic_info *info)
{
    const struct m2sdr_rfic_ops *ops;
    int rc = M2SDR_ERR_OK;

    if (!dev || !info)
        return M2SDR_ERR_INVAL;

    memset(info, 0, sizeof(*info));
    ops = m2sdr_rfic_ops_get(dev);
    if (!ops) {
        m2sdr_rfic_ad9361_info(info);
    } else {
        info->type = (enum m2sdr_rfic_type)BOARD_FIELD(dev->board_reg, RFIC_TYPE);
        info->name = ops->name;
        if (ops->get_info)
            rc = ops->get_info(dev, info);
        else if (ops == &m2sdr_rfic_unsupported_ops)
            rc = M2SDR_ERR_UNSUPPORTED;
    }

    info->board_id       = BOARD_FIELD(dev->board_reg, BOARD_ID);
    info->board_revision = BOARD_FIELD(dev->board_reg, REVISION);
    info->board_name     = m2sdr_board_name(info->board_id) ? m2sdr_board_name(info->board_id) : "Unknown";
    info->index          = dev->rfic_index;
    info->stream         = dev->rfic_stream;
    info->count          = dev->rfic_count;
    if (BOARD_FIELD(dev->board_reg, SAMPLE_BITS) != 0)
        info->sample_bits = BOARD_FIELD(dev->board_reg, SAMPLE_BITS);
    return rc;
}

/* Antennas ---------------------------------------------------------------------------------------*/

const char *const *m2sdr_list_antennas(struct m2sdr_dev *dev, enum m2sdr_direction direction)
{
    const struct m2sdr_rfic_ops *ops = dev ? m2sdr_rfic_ops_get(dev) : NULL;

    return ops && ops->list_antennas ? ops->list_antennas(dev, direction) : NULL;
}

int m2sdr_set_antenna(struct m2sdr_dev *dev, enum m2sdr_direction direction, unsigned channel, const char *name)
{
    if (!dev || !name)
        return M2SDR_ERR_INVAL;
    M2SDR_RFIC_DISPATCH(dev, set_antenna, dev, direction, channel, name);
    return M2SDR_ERR_UNSUPPORTED;
}

int m2sdr_get_antenna(struct m2sdr_dev *dev, enum m2sdr_direction direction, unsigned channel, const char **name)
{
    if (!dev || !name)
        return M2SDR_ERR_INVAL;
    M2SDR_RFIC_DISPATCH(dev, get_antenna, dev, direction, channel, name);
    return M2SDR_ERR_UNSUPPORTED;
}
