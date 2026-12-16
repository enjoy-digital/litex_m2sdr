/* SPDX-License-Identifier: BSD-2-Clause
 *
 * LiteX-M2SDR RFIC backends.
 *
 * The RF API of libm2sdr (m2sdr_apply_config(), m2sdr_set_frequency(), ...) is implemented by
 * the AD9361 code of m2sdr_rf.c, and dispatched to an RFIC backend for the RFICs of other boards:
 * the backend of the RFIC type of the capability board register (0x8-0xf: RFICs supported outside
 * this repository), registered with m2sdr_rfic_register() before m2sdr_open().
 *
 * Copyright (c) 2026 Enjoy-Digital <enjoy-digital.fr>
 */

#ifndef M2SDR_LIB_RFIC_H
#define M2SDR_LIB_RFIC_H

#include <stdbool.h>
#include <stdint.h>

#include "m2sdr.h"

#ifdef __cplusplus
extern "C" {
#endif

struct m2sdr_dev;

/* RFIC backend operations. All the functions return 0 or a negative M2SDR_ERR_* code; a NULL
 * entry is reported as M2SDR_ERR_UNSUPPORTED by the dispatch. The device accessors below give the
 * RFIC and stream of the device (chain of its PCIe DMA channel) and the backend state; registers
 * are reached with m2sdr_reg_read()/m2sdr_reg_write(). */
struct m2sdr_rfic_ops {
    const char *name;

    /* Bring-up and full configuration (clock chip, RFIC, data link, ...). */
    int (*apply_config)(struct m2sdr_dev *dev, const struct m2sdr_config *cfg);
    /* Release the backend state (called by m2sdr_close()). */
    void (*close)(struct m2sdr_dev *dev);

    /* Description: ranges, channels, sample resolution (m2sdr_get_rfic_info() fills the board
     * fields: board ID/revision, RFIC index/count, stream). */
    int (*get_info)(struct m2sdr_dev *dev, struct m2sdr_rfic_info *info);

    /* Run-time settings. */
    int (*set_frequency)(struct m2sdr_dev *dev, enum m2sdr_direction direction, uint64_t freq);
    int (*set_sample_rate)(struct m2sdr_dev *dev, int64_t rate);
    int (*get_sample_rate)(struct m2sdr_dev *dev, int64_t *rate);
    int (*set_bandwidth)(struct m2sdr_dev *dev, int64_t bw);
    /* RX: gain in dB (all channels), TX: attenuation in dB (all channels, as m2sdr_set_gain()). */
    int (*set_gain)(struct m2sdr_dev *dev, enum m2sdr_direction direction, int64_t gain);
    int (*set_rx_gain_chan)(struct m2sdr_dev *dev, unsigned channel, int64_t gain);
    int (*set_rx_gain_mode)(struct m2sdr_dev *dev, unsigned channel, enum m2sdr_rx_gain_mode mode);
    int (*get_rx_gain_mode)(struct m2sdr_dev *dev, unsigned channel, enum m2sdr_rx_gain_mode *mode);
    int (*set_channel_mode)(struct m2sdr_dev *dev, unsigned channel_count,
                            unsigned rx_channel, unsigned tx_channel);
    /* RFIC loopback (backend specific modes, 0: off). */
    int (*set_rfic_loopback)(struct m2sdr_dev *dev, uint8_t mode);
    /* FPGA TX -> RX sample loopback in the RFIC core. */
    int (*set_data_loopback)(struct m2sdr_dev *dev, bool enable);
    int (*get_data_loopback)(struct m2sdr_dev *dev, bool *enabled);
    /* Sample format of the RFIC core. NULL: SC16 only. */
    int (*set_sample_format)(struct m2sdr_dev *dev, enum m2sdr_format format);

    /* Antennas (RF ports): NULL-terminated list of names, the first one is the default. A board can
     * have RF switches common to its channels: get_antenna gives the actual antenna of a channel.
     * NULL on a board with one RF port per channel. */
    const char *const *(*list_antennas)(struct m2sdr_dev *dev, enum m2sdr_direction direction);
    int (*set_antenna)(struct m2sdr_dev *dev, enum m2sdr_direction direction, unsigned channel,
                       const char *name);
    int (*get_antenna)(struct m2sdr_dev *dev, enum m2sdr_direction direction, unsigned channel,
                       const char **name);
};

/* The table has the antenna functions (backends that also build with the previous versions). */
#define M2SDR_RFIC_HAS_ANTENNAS 1
/* The table has set_sample_format. */
#define M2SDR_RFIC_HAS_SAMPLE_FORMAT 1

/* Register the backend of an RFIC type (M2SDR_RFIC_EXTERNAL to 0xf), NULL to remove it. Returns
 * M2SDR_ERR_INVAL for the other types (the AD9361 is the code of m2sdr_rf.c). */
int m2sdr_rfic_register(unsigned rfic_type, const struct m2sdr_rfic_ops *ops);

/* Register the name of a board ID (0x80 to 0xff), NULL to remove it: m2sdr_board_name(),
 * m2sdr_get_rfic_info() (board_name), m2sdr_util info and the SoapySDR hardware key. Returns
 * M2SDR_ERR_INVAL for the other IDs (0x00 is the LiteX-M2SDR). */
int m2sdr_board_register_name(unsigned board_id, const char *name);

/* Scaling of the system monitor of an FPGA (XADC, SYSMON):
 * - temperature (C) = raw/full_scale*temperature_scale - temperature_offset
 * - voltage (V)     = raw/full_scale*voltage_scale */
struct m2sdr_fpga_sensors_scale {
    double full_scale;
    double temperature_scale;
    double temperature_offset;
    double voltage_scale;
};

/* m2sdr_board_register_sensors() is there (board packages that also build with the previous versions). */
#define M2SDR_HAS_BOARD_SENSORS 1

/* Register the scaling of the FPGA sensors of a board ID (0x80 to 0xff), NULL to remove it, used by
 * m2sdr_get_fpga_sensors(). The structure is not copied. Without it: 7-Series XADC, 12 bits. Returns
 * M2SDR_ERR_INVAL for the other IDs or a full scale of 0. */
int m2sdr_board_register_sensors(unsigned board_id, const struct m2sdr_fpga_sensors_scale *scale);

/* Device accessors for the backends. */
unsigned m2sdr_rfic_index(struct m2sdr_dev *dev);  /* RFIC of the device.                    */
unsigned m2sdr_rfic_stream(struct m2sdr_dev *dev); /* Stream of the device on its RFIC.       */
void    *m2sdr_rfic_priv(struct m2sdr_dev *dev);   /* Backend state (NULL until set).        */
void     m2sdr_rfic_set_priv(struct m2sdr_dev *dev, void *priv);

#ifdef __cplusplus
}
#endif

#endif /* M2SDR_LIB_RFIC_H */
