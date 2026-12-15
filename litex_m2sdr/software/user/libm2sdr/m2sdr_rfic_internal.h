/* SPDX-License-Identifier: BSD-2-Clause
 *
 * LiteX-M2SDR RFIC backend dispatch (internal).
 *
 * Copyright (c) 2026 Enjoy-Digital <enjoy-digital.fr>
 */

#ifndef M2SDR_LIB_RFIC_INTERNAL_H
#define M2SDR_LIB_RFIC_INTERNAL_H

#include "m2sdr_rfic.h"

/* RFIC backend of the device, selected on the first call from the capability board register:
 * NULL for the AD9361 code of m2sdr_rf.c (also on the gateware without the board register), the
 * registered backend of the RFIC type, or a backend without operations when no backend is
 * registered for it (the RF calls then return M2SDR_ERR_UNSUPPORTED). */
const struct m2sdr_rfic_ops *m2sdr_rfic_ops_get(struct m2sdr_dev *dev);
/* Release the backend state (m2sdr_close()). */
void m2sdr_rfic_close(struct m2sdr_dev *dev);

/* Raw values of the system monitor to C and V, with the scaling of the board of the device. */
void m2sdr_board_scale_sensors(struct m2sdr_dev *dev, uint32_t temperature, uint32_t vccint,
                               uint32_t vccaux, uint32_t vccbram, struct m2sdr_fpga_sensors *sensors);

/* Dispatch of a public RF call to the backend of the device: returns from the caller when the
 * device has a backend (M2SDR_ERR_UNSUPPORTED when the backend does not implement the call). */
#define M2SDR_RFIC_DISPATCH(dev, op, ...)                                      \
    do {                                                                       \
        const struct m2sdr_rfic_ops *rfic_ops_ = m2sdr_rfic_ops_get(dev);      \
        if (rfic_ops_)                                                         \
            return rfic_ops_->op ? rfic_ops_->op(__VA_ARGS__) :                \
                                   M2SDR_ERR_UNSUPPORTED;                      \
    } while (0)

#endif /* M2SDR_LIB_RFIC_INTERNAL_H */
