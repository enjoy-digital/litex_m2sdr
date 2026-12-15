/* SPDX-License-Identifier: BSD-2-Clause
 *
 * A failed AD9361 SPI transfer must end the libm2sdr call it happens in, run with the real
 * m2sdr_rf.c against a stand-in for the AD9361 driver. The stand-in's functions only issue
 * transfers through spi_write_then_read() and count the failed ones that come back to them:
 * the real driver goes on computing with what such a transfer left behind. The link is cut
 * ahead of every transfer of every call in turn, and the clock is put past the RF init deadline
 * of LiteEth ahead of the transfers of a bring-up.
 *
 * This file is part of LiteX-M2SDR.
 */

#include <fcntl.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "ad9361.h"
#include "ad9361_api.h"
#include "csr.h"
#include "etherbone.h"
#include "m2sdr.h"
#include "m2sdr_internal.h"
#include "m2sdr_rfic_internal.h"
#include "m2sdr_si5351_i2c.h"
#include "platform.h"

#define NO_CUT (-1)

/* Transfers of the stand-in's ad9361_init(): those the RF init deadline covers. */
#define INIT_XFERS 16

static long xfers;          /* AD9361 transfers that went through */
static long cut_after;      /* transfers that still go through, or NO_CUT */
static bool link_down;
static long back_in_driver; /* failed transfers that returned into the driver */
static long late_after;     /* transfers after which the clock is past the deadline, or NO_CUT */
static uint32_t prbs_tx;    /* FPGA control that puts its PRBS in place of the TX stream */
static uint32_t board_reg;  /* Capability board register (0: LiteX-M2SDR, AD9361) */
static long si5351_configs; /* SI5351 configurations written */

/* Link ---------------------------------------------------------------------- */

static bool xfer(void)
{
    if (xfers == cut_after)
        link_down = true;
    if (link_down)
        return false;
    xfers++;
    return true;
}

void m2sdr_ad9361_spi_init(void *conn, uint8_t reset)
{
    (void)conn;
    (void)reset;
}

bool m2sdr_ad9361_spi_read_checked(void *conn, uint16_t reg, uint8_t *dat)
{
    (void)conn;
    (void)reg;
    if (!xfer())
        return false;
    *dat = 0;
    return true;
}

bool m2sdr_ad9361_spi_write_checked(void *conn, uint16_t reg, uint8_t dat)
{
    (void)conn;
    (void)reg;
    (void)dat;
    return xfer();
}

int eb_get_last_error(struct eb_connection *conn)
{
    (void)conn;
    return link_down ? EB_ERR_TIMEOUT : EB_ERR_OK;
}

/* The clock libm2sdr reads for its RF init deadline. */
int clock_gettime(clockid_t clock, struct timespec *ts)
{
    (void)clock;
    ts->tv_sec  = (late_after != NO_CUT && xfers >= late_after) ? 3600 : 1;
    ts->tv_nsec = 0;
    return 0;
}

/* The settling delays of a bring-up, skipped. */
void udelay(unsigned long usecs)
{
    (void)usecs;
}

void mdelay(unsigned long msecs)
{
    (void)msecs;
}

unsigned long msleep_interruptible(unsigned int msecs)
{
    (void)msecs;
    return 0;
}

/* AD9361 driver stand-in ----------------------------------------------------- */

static struct ad9361_phy_platform_data pdata = { .rx2tx2 = true };
static struct ad9361_rf_phy phy = { .pdata = &pdata };

static void driver_spi(unsigned count)
{
    const unsigned char tx[3] = { 0x80, 0x37, 0x00 };
    unsigned char rx;

    for (unsigned i = 0; i < count; i++) {
        int rc = (i & 1) ? spi_write_then_read(NULL, tx, 3, NULL, 0) :
                           spi_write_then_read(NULL, tx, 2, &rx, 1);

        if (rc != 0)
            back_in_driver++;
    }
}

int32_t ad9361_init(struct ad9361_rf_phy **ad9361_phy, AD9361_InitParam *init_param, int do_init)
{
    (void)init_param;
    (void)do_init;
    driver_spi(INIT_XFERS);
    *ad9361_phy = &phy;
    return 0;
}

int32_t ad9361_spi_read(struct spi_device *spi, uint32_t reg)
{
    (void)spi;
    (void)reg;
    driver_spi(1);
    return 0;
}

int32_t ad9361_spi_write(struct spi_device *spi, uint32_t reg, uint32_t val)
{
    (void)spi;
    (void)reg;
    (void)val;
    driver_spi(1);
    return 0;
}

int32_t ad9361_get_rx_sampling_freq(struct ad9361_rf_phy *p, uint32_t *sampling_freq_hz)
{
    (void)p;
    driver_spi(2);
    *sampling_freq_hz = 30720000;
    return 0;
}

int32_t ad9361_get_rx_gain_control_mode(struct ad9361_rf_phy *p, uint8_t ch, uint8_t *gc_mode)
{
    (void)p;
    (void)ch;
    driver_spi(2);
    *gc_mode = 0;
    return 0;
}

void ad9361_get_bist_loopback(struct ad9361_rf_phy *p, int32_t *mode)
{
    (void)p;
    driver_spi(1);
    *mode = 0;
}

void ad9361_get_bist_prbs(struct ad9361_rf_phy *p, enum ad9361_bist_mode *mode)
{
    (void)p;
    driver_spi(1);
    *mode = BIST_DISABLE;
}

void ad9361_enable_oversampling(struct ad9361_rf_phy *p)
{
    (void)p;
    driver_spi(4);
}

void ad9361_ensm_force_state(struct ad9361_rf_phy *p, uint8_t ensm_state)
{
    (void)p;
    (void)ensm_state;
    driver_spi(2);
}

bool ad9361_wide_bbf_tune(struct ad9361_rf_phy *p, uint32_t bbbw)
{
    (void)p;
    (void)bbbw;
    driver_spi(4);
    return true;
}

/* The setters differ in their arguments only. */
#define DRIVER_SETTER(name, ...)   \
    int32_t name(__VA_ARGS__)      \
    {                              \
        driver_spi(8);             \
        return 0;                  \
    }

DRIVER_SETTER(ad9361_bist_loopback, struct ad9361_rf_phy *p, int32_t mode)
DRIVER_SETTER(ad9361_bist_prbs, struct ad9361_rf_phy *p, enum ad9361_bist_mode mode)
DRIVER_SETTER(ad9361_bist_tone, struct ad9361_rf_phy *p, enum ad9361_bist_mode mode,
              uint32_t freq_Hz, uint32_t level_dB, uint32_t mask)
DRIVER_SETTER(ad9361_set_rx_fir_config, struct ad9361_rf_phy *p, AD9361_RXFIRConfig fir_cfg)
DRIVER_SETTER(ad9361_set_tx_fir_config, struct ad9361_rf_phy *p, AD9361_TXFIRConfig fir_cfg)
DRIVER_SETTER(ad9361_set_rx_gain_control_mode, struct ad9361_rf_phy *p, uint8_t ch, uint8_t gc_mode)
DRIVER_SETTER(ad9361_set_rx_lo_freq, struct ad9361_rf_phy *p, uint64_t lo_freq_hz)
DRIVER_SETTER(ad9361_set_tx_lo_freq, struct ad9361_rf_phy *p, uint64_t lo_freq_hz)
DRIVER_SETTER(ad9361_set_rx_rf_bandwidth, struct ad9361_rf_phy *p, uint32_t bandwidth_hz)
DRIVER_SETTER(ad9361_set_tx_rf_bandwidth, struct ad9361_rf_phy *p, uint32_t bandwidth_hz)
DRIVER_SETTER(ad9361_set_rx_rf_gain, struct ad9361_rf_phy *p, uint8_t ch, int32_t gain_db)
DRIVER_SETTER(ad9361_set_rx_sampling_freq, struct ad9361_rf_phy *p, uint32_t sampling_freq_hz)
DRIVER_SETTER(ad9361_set_tx_sampling_freq, struct ad9361_rf_phy *p, uint32_t sampling_freq_hz)
DRIVER_SETTER(ad9361_set_tx_atten, struct ad9361_rf_phy *p, uint32_t atten_mdb, bool tx1, bool tx2,
              bool immed)

/* Rest of libm2sdr under m2sdr_rf.c ------------------------------------------ */

void *m2sdr_get_handle(struct m2sdr_dev *dev)
{
    return dev->eb;
}

int m2sdr_get_capabilities(struct m2sdr_dev *dev, struct m2sdr_capabilities *caps)
{
    (void)dev;
    memset(caps, 0, sizeof(*caps));
    return M2SDR_ERR_OK;
}

/* The RX PRBS checker reads as synced, so that an interface delay scan finds its window. */
int m2sdr_reg_read(struct m2sdr_dev *dev, uint32_t addr, uint32_t *val)
{
    (void)dev;
    if (addr == CSR_AD9361_PRBS_TX_ADDR)
        *val = prbs_tx;
    else if (addr == CSR_CAPABILITY_BOARD_ADDR)
        *val = board_reg;
    else
        *val = (addr == CSR_AD9361_PRBS_RX_ADDR) ? 1 : 0;
    return 0;
}

int m2sdr_reg_write(struct m2sdr_dev *dev, uint32_t addr, uint32_t val)
{
    (void)dev;
    if (addr == CSR_AD9361_PRBS_TX_ADDR)
        prbs_tx = val;
    return 0;
}

int m2sdr_set_agc_pin(struct m2sdr_dev *dev, bool enable)
{
    (void)dev;
    (void)enable;
    return M2SDR_ERR_OK;
}

int m2sdr_set_sample_format(struct m2sdr_dev *dev, enum m2sdr_format format)
{
    (void)dev;
    (void)format;
    return M2SDR_ERR_OK;
}

bool m2sdr_si5351_i2c_check_litei2c(void *conn)
{
    (void)conn;
    return true;
}

bool m2sdr_si5351_i2c_config_checked(void *conn, uint8_t i2c_addr, const uint8_t i2c_config[][2],
                                     size_t i2c_length)
{
    (void)conn;
    (void)i2c_addr;
    (void)i2c_config;
    (void)i2c_length;
    si5351_configs++;
    return true;
}

bool m2sdr_si5351_i2c_clkin_present(void *conn, uint8_t i2c_addr)
{
    (void)conn;
    (void)i2c_addr;
    return true;
}

bool m2sdr_si5351_i2c_read(void *conn, uint8_t slave_addr, uint8_t addr, uint8_t *data, uint32_t len,
                           bool send_stop)
{
    (void)conn;
    (void)slave_addr;
    (void)addr;
    (void)send_stop;
    memset(data, 0, len);
    return true;
}

bool m2sdr_si5351_pllb_state_from_config(struct m2sdr_si5351_pllb_state *state,
                                         const uint8_t i2c_config[][2], size_t i2c_length)
{
    (void)state;
    (void)i2c_config;
    (void)i2c_length;
    return false;
}

bool m2sdr_si5351_pllb_trim_window(const uint8_t i2c_config[][2], size_t i2c_length,
                                   double *ppm_min, double *ppm_max)
{
    (void)i2c_config;
    (void)i2c_length;
    (void)ppm_min;
    (void)ppm_max;
    return false;
}

bool m2sdr_si5351_i2c_trim_pllb_ppm(void *conn, uint8_t i2c_addr, const uint8_t i2c_config[][2],
                                    size_t i2c_length, double ppm,
                                    struct m2sdr_si5351_pllb_state *state,
                                    struct m2sdr_si5351_pllb_trim_report *report)
{
    (void)conn;
    (void)i2c_addr;
    (void)i2c_config;
    (void)i2c_length;
    (void)ppm;
    (void)state;
    (void)report;
    return true;
}

/* Calls under test ----------------------------------------------------------- */

static int bring_up(struct m2sdr_dev *dev)
{
    struct m2sdr_config cfg;

    m2sdr_config_init(&cfg);
    return m2sdr_apply_config(dev, &cfg);
}

static int bring_up_if_needed(struct m2sdr_dev *dev)
{
    struct m2sdr_config cfg;

    m2sdr_config_init(&cfg);
    return m2sdr_apply_config_if_needed(dev, &cfg);
}

static int set_rx_frequency(struct m2sdr_dev *dev)
{
    return m2sdr_set_frequency(dev, M2SDR_RX, 1575420000);
}

static int set_tx_frequency(struct m2sdr_dev *dev)
{
    return m2sdr_set_frequency(dev, M2SDR_TX, 1575420000);
}

static int set_sample_rate(struct m2sdr_dev *dev)
{
    return m2sdr_set_sample_rate(dev, 20000000);
}

static int get_sample_rate(struct m2sdr_dev *dev)
{
    int64_t rate;

    return m2sdr_get_sample_rate(dev, &rate);
}

static int set_bandwidth(struct m2sdr_dev *dev)
{
    return m2sdr_set_bandwidth(dev, 20000000);
}

static int set_channel_mode(struct m2sdr_dev *dev)
{
    return m2sdr_set_channel_mode(dev, 1, 0, 0);
}

static int set_rx_gain(struct m2sdr_dev *dev)
{
    return m2sdr_set_gain(dev, M2SDR_RX, 30);
}

static int set_tx_att(struct m2sdr_dev *dev)
{
    return m2sdr_set_gain(dev, M2SDR_TX, 20);
}

static int set_rx_gain_chan(struct m2sdr_dev *dev)
{
    return m2sdr_set_rx_gain_chan(dev, 1, 30);
}

static int set_rx_gain_mode(struct m2sdr_dev *dev)
{
    return m2sdr_set_rx_gain_mode(dev, 0, M2SDR_RX_GAIN_MODE_SLOW_ATTACK_AGC);
}

static int get_rx_gain_mode(struct m2sdr_dev *dev)
{
    enum m2sdr_rx_gain_mode mode;

    return m2sdr_get_rx_gain_mode(dev, 0, &mode);
}

static int set_rfic_loopback(struct m2sdr_dev *dev)
{
    return m2sdr_set_rfic_loopback(dev, 1);
}

static const struct call {
    const char *name;
    int (*run)(struct m2sdr_dev *dev);
    bool brings_up;
} calls[] = {
    { "m2sdr_apply_config",                 bring_up,                           true  },
    { "m2sdr_apply_config_if_needed",       bring_up_if_needed,                 true  },
    { "m2sdr_set_frequency (RX)",           set_rx_frequency,                   false },
    { "m2sdr_set_frequency (TX)",           set_tx_frequency,                   false },
    { "m2sdr_set_sample_rate",              set_sample_rate,                    false },
    { "m2sdr_get_sample_rate",              get_sample_rate,                    false },
    { "m2sdr_set_bandwidth",                set_bandwidth,                      false },
    { "m2sdr_set_channel_mode",             set_channel_mode,                   false },
    { "m2sdr_set_gain (RX)",                set_rx_gain,                        false },
    { "m2sdr_set_gain (TX)",                set_tx_att,                         false },
    { "m2sdr_set_rx_gain_chan",             set_rx_gain_chan,                   false },
    { "m2sdr_set_rx_gain_mode",             set_rx_gain_mode,                   false },
    { "m2sdr_get_rx_gain_mode",             get_rx_gain_mode,                   false },
    { "m2sdr_set_rfic_loopback",            set_rfic_loopback,                  false },
    { "m2sdr_rf_calibrate_interface_delay", m2sdr_rf_calibrate_interface_delay, false },
};

/* Tests -------------------------------------------------------------------- */

static struct m2sdr_dev dev;

/* A device on a working link, brought up unless the call under test does that itself. */
static int fresh_dev(const struct call *call)
{
    static char eb;

    free(dev.rf_init_param);
    memset(&dev, 0, sizeof(dev));
    dev.transport = M2SDR_TRANSPORT_LITEETH;
    dev.eb        = (struct eb_connection *)&eb;

    xfers          = 0;
    cut_after      = NO_CUT;
    link_down      = false;
    back_in_driver = 0;
    late_after     = NO_CUT;
    prbs_tx        = 0;
    board_reg      = 0;
    si5351_configs = 0;
    return call->brings_up ? M2SDR_ERR_OK : bring_up(&dev);
}

/* What an ended call leaves: no failed transfer back in the driver, no driver state of the
 * handle's own, and the TX stream, not the PRBS of an interface scan, on the way to the RFIC. */
static bool ended_clean(void)
{
    return back_in_driver == 0 && m2sdr_rf_phy(&dev) == NULL && prbs_tx == 0;
}

/* The handle knows it has to be brought up again, with the configuration it had too. */
static bool brought_up_again(void)
{
    long before = xfers;

    return bring_up_if_needed(&dev) == M2SDR_ERR_OK && xfers != before && m2sdr_rf_phy(&dev) != NULL;
}

static int test_call(const struct call *call)
{
    long first, count;

    if (fresh_dev(call) != M2SDR_ERR_OK)
        return 1;
    first = xfers;
    if (call->run(&dev) != M2SDR_ERR_OK || xfers == first) {
        fprintf(stderr, "%s: no clean run\n", call->name);
        return 1;
    }
    count = xfers - first;

    for (long cut = 0; cut < count; cut++) {
        int rc;

        if (fresh_dev(call) != M2SDR_ERR_OK)
            return 1;
        cut_after = first + cut;
        rc = call->run(&dev);
        if (rc != M2SDR_ERR_TIMEOUT || !ended_clean()) {
            fprintf(stderr, "%s, link cut after %ld of %ld transfers: rc %d, %ld failed transfers "
                    "returned into the driver, driver state %s, FPGA PRBS %s\n", call->name, cut,
                    count, rc, back_in_driver, m2sdr_rf_phy(&dev) ? "kept" : "dropped",
                    prbs_tx ? "left on" : "off");
            return 1;
        }

        /* The handle is usable again once the link is. */
        cut_after = NO_CUT;
        link_down = false;
        if (!brought_up_again()) {
            fprintf(stderr, "%s, link cut after %ld transfers: no bring-up afterwards\n",
                    call->name, cut);
            return 1;
        }
    }
    return 0;
}

/* The RF init deadline of LiteEth ends a bring-up the same way, and is over with it. */
static int test_init_deadline(void)
{
    static const struct call no_bring_up = { .brings_up = true };

    for (long late = 1; late < INIT_XFERS; late++) {
        int rc;

        if (fresh_dev(&no_bring_up) != M2SDR_ERR_OK)
            return 1;
        late_after = late;
        rc = bring_up(&dev);
        if (rc != M2SDR_ERR_TIMEOUT || xfers != late || !ended_clean()) {
            fprintf(stderr, "deadline passed after %ld transfers: rc %d after %ld transfers, %ld "
                    "failed transfers returned into the driver, driver state %s\n", late, rc, xfers,
                    back_in_driver, m2sdr_rf_phy(&dev) ? "kept" : "dropped");
            return 1;
        }

        /* The clock stays past that deadline. */
        if (!brought_up_again() || set_rx_frequency(&dev) != M2SDR_ERR_OK) {
            fprintf(stderr, "deadline passed after %ld transfers: still in force afterwards\n", late);
            return 1;
        }
    }
    return 0;
}

/* Driver state bound by its owner is not libm2sdr's to drop. */
static int test_bound_state_is_kept(void)
{
    static const struct call no_bring_up = { .brings_up = true };

    if (fresh_dev(&no_bring_up) != M2SDR_ERR_OK || m2sdr_rf_bind(&dev, &phy) != M2SDR_ERR_OK)
        return 1;
    cut_after = 0;
    if (set_rx_frequency(&dev) != M2SDR_ERR_TIMEOUT || back_in_driver != 0)
        return 1;
    return m2sdr_rf_phy(&dev) == &phy ? 0 : 1;
}

/* An interface scan the link cuts does not leave the FPGA's PRBS on, whoever owns the state. */
static int test_bound_scan_leaves_no_prbs(void)
{
    static const struct call no_bring_up = { .brings_up = true };
    long count;

    if (fresh_dev(&no_bring_up) != M2SDR_ERR_OK || m2sdr_rf_bind(&dev, &phy) != M2SDR_ERR_OK ||
        m2sdr_rf_calibrate_interface_delay(&dev) != M2SDR_ERR_OK)
        return 1;
    count = xfers;

    for (long cut = 0; cut < count; cut++) {
        if (fresh_dev(&no_bring_up) != M2SDR_ERR_OK || m2sdr_rf_bind(&dev, &phy) != M2SDR_ERR_OK)
            return 1;
        cut_after = cut;
        if (m2sdr_rf_calibrate_interface_delay(&dev) != M2SDR_ERR_TIMEOUT || back_in_driver != 0 ||
            m2sdr_rf_phy(&dev) != &phy || prbs_tx != 0) {
            fprintf(stderr, "bound scan, link cut after %ld of %ld transfers: FPGA PRBS %s\n", cut,
                    count, prbs_tx ? "left on" : "off");
            return 1;
        }
    }
    return 0;
}

/* RFIC Backends ------------------------------------------------------------ */

static unsigned backend_calls;
static unsigned backend_closes;

static int fake_apply_config(struct m2sdr_dev *d, const struct m2sdr_config *cfg)
{
    (void)d;
    (void)cfg;
    backend_calls++;
    return M2SDR_ERR_OK;
}

static int fake_set_frequency(struct m2sdr_dev *d, enum m2sdr_direction direction, uint64_t freq)
{
    (void)d;
    (void)direction;
    (void)freq;
    backend_calls++;
    return M2SDR_ERR_OK;
}

static int fake_get_info(struct m2sdr_dev *d, struct m2sdr_rfic_info *info)
{
    (void)d;
    info->rx_channels = 4;
    info->sample_bits = 16;
    return M2SDR_ERR_OK;
}

static void fake_close(struct m2sdr_dev *d)
{
    (void)d;
    backend_closes++;
}

static const char *fake_antenna = "AUTO";

static const char *const *fake_list_antennas(struct m2sdr_dev *d, enum m2sdr_direction direction)
{
    static const char *const names[] = {"AUTO", "HIGH", NULL};

    (void)d;
    return direction == M2SDR_RX ? names : NULL;
}

static int fake_set_antenna(struct m2sdr_dev *d, enum m2sdr_direction direction, unsigned channel,
                            const char *name)
{
    (void)d;
    (void)channel;
    if (direction != M2SDR_RX || strcmp(name, "HIGH") != 0)
        return M2SDR_ERR_INVAL;
    fake_antenna = "HIGH";
    return M2SDR_ERR_OK;
}

static int fake_get_antenna(struct m2sdr_dev *d, enum m2sdr_direction direction, unsigned channel,
                            const char **name)
{
    (void)d;
    (void)direction;
    (void)channel;
    *name = fake_antenna;
    return M2SDR_ERR_OK;
}

static const struct m2sdr_rfic_ops fake_ops = {
    .name          = "Fake",
    .apply_config  = fake_apply_config,
    .close         = fake_close,
    .get_info      = fake_get_info,
    .set_frequency = fake_set_frequency,
    .list_antennas = fake_list_antennas,
    .set_antenna   = fake_set_antenna,
    .get_antenna   = fake_get_antenna,
};

static uint32_t board_value(unsigned board_id, unsigned rfic_type)
{
    return (board_id  << CSR_CAPABILITY_BOARD_BOARD_ID_OFFSET)  |
           (rfic_type << CSR_CAPABILITY_BOARD_RFIC_TYPE_OFFSET) |
           (1u        << CSR_CAPABILITY_BOARD_RFIC_COUNT_OFFSET);
}

/* The RF calls of an external RFIC go to its registered backend, none to the AD9361 code; an
 * external RFIC without backend is unsupported; the AD9361 types are not registrable. */
static int test_rfic_backends(void)
{
    static const struct call no_bring_up = { .brings_up = true };
    const char *antenna = NULL;
    struct m2sdr_rfic_info info;

    if (m2sdr_rfic_register(M2SDR_RFIC_AD9361, &fake_ops) != M2SDR_ERR_INVAL ||
        m2sdr_rfic_register(0x10, &fake_ops) != M2SDR_ERR_INVAL ||
        m2sdr_rfic_register(M2SDR_RFIC_EXTERNAL, &fake_ops) != M2SDR_ERR_OK)
        return 1;

    /* Registered backend. */
    if (fresh_dev(&no_bring_up) != M2SDR_ERR_OK)
        return 1;
    board_reg = board_value(0x80, M2SDR_RFIC_EXTERNAL);
    if (bring_up(&dev) != M2SDR_ERR_OK || set_rx_frequency(&dev) != M2SDR_ERR_OK ||
        backend_calls != 2 || xfers != 0)
        return 1;
    if (set_sample_rate(&dev) != M2SDR_ERR_UNSUPPORTED || xfers != 0)
        return 1;
    if (strcmp(m2sdr_list_antennas(&dev, M2SDR_RX)[1], "HIGH") != 0 ||
        m2sdr_list_antennas(&dev, M2SDR_TX) != NULL ||
        m2sdr_set_antenna(&dev, M2SDR_RX, 0, NULL) != M2SDR_ERR_INVAL ||
        m2sdr_set_antenna(&dev, M2SDR_RX, 0, "LOW") != M2SDR_ERR_INVAL ||
        m2sdr_set_antenna(&dev, M2SDR_RX, 0, "HIGH") != M2SDR_ERR_OK ||
        m2sdr_get_antenna(&dev, M2SDR_RX, 0, &antenna) != M2SDR_ERR_OK || strcmp(antenna, "HIGH") != 0)
        return 1;
    if (m2sdr_get_rfic_info(&dev, &info) != M2SDR_ERR_OK || info.type != M2SDR_RFIC_EXTERNAL ||
        strcmp(info.name, "Fake") != 0 || info.board_id != 0x80 || info.rx_channels != 4 ||
        info.sample_bits != 16)
        return 1;
    m2sdr_rfic_close(&dev);
    if (backend_closes != 1)
        return 1;

    /* External RFIC without backend. */
    if (fresh_dev(&no_bring_up) != M2SDR_ERR_OK)
        return 1;
    board_reg = board_value(0x81, M2SDR_RFIC_EXTERNAL + 1);
    if (bring_up(&dev) != M2SDR_ERR_UNSUPPORTED || set_rx_frequency(&dev) != M2SDR_ERR_UNSUPPORTED ||
        xfers != 0 || m2sdr_get_rfic_info(&dev, &info) != M2SDR_ERR_UNSUPPORTED)
        return 1;

    /* LiteX-M2SDR: AD9361 code. */
    if (fresh_dev(&no_bring_up) != M2SDR_ERR_OK || bring_up(&dev) != M2SDR_ERR_OK || xfers == 0 ||
        m2sdr_get_rfic_info(&dev, &info) != M2SDR_ERR_OK || info.type != M2SDR_RFIC_AD9361 ||
        info.sample_bits != 12 || !info.rx_agc || info.sample_rate_count != 0 ||
        m2sdr_list_antennas(&dev, M2SDR_RX) != NULL ||
        m2sdr_set_antenna(&dev, M2SDR_RX, 0, "A") != M2SDR_ERR_UNSUPPORTED)
        return 1;
    return m2sdr_rfic_register(M2SDR_RFIC_EXTERNAL, NULL);
}

static bool same_name(const char *name, const char *expected)
{
    return name && strcmp(name, expected) == 0;
}

/* Board names: LiteX-M2SDR built in, registered names for 0x80-0xff only, in m2sdr_get_rfic_info(). */
static int test_board_names(void)
{
    static const struct call no_bring_up = { .brings_up = true };
    struct m2sdr_rfic_info info;

    if (!same_name(m2sdr_board_name(0x00), "LiteX-M2SDR") || m2sdr_board_name(0x80) != NULL ||
        m2sdr_board_name(0x7f) != NULL)
        return 1;
    if (m2sdr_board_register_name(0x00, "Other") != M2SDR_ERR_INVAL ||
        m2sdr_board_register_name(0x7f, "Other") != M2SDR_ERR_INVAL ||
        m2sdr_board_register_name(0x100, "Other") != M2SDR_ERR_INVAL ||
        m2sdr_board_register_name(0x80, "Example") != M2SDR_ERR_OK ||
        m2sdr_rfic_register(M2SDR_RFIC_EXTERNAL, &fake_ops) != M2SDR_ERR_OK)
        return 1;
    if (!same_name(m2sdr_board_name(0x80), "Example") || m2sdr_board_name(0x81) != NULL)
        return 1;

    /* Registered board, unregistered board, LiteX-M2SDR. */
    if (fresh_dev(&no_bring_up) != M2SDR_ERR_OK)
        return 1;
    board_reg = board_value(0x80, M2SDR_RFIC_EXTERNAL);
    if (m2sdr_get_rfic_info(&dev, &info) != M2SDR_ERR_OK || !same_name(info.board_name, "Example"))
        return 1;
    m2sdr_rfic_close(&dev);
    if (fresh_dev(&no_bring_up) != M2SDR_ERR_OK)
        return 1;
    board_reg = board_value(0x81, M2SDR_RFIC_EXTERNAL);
    if (m2sdr_get_rfic_info(&dev, &info) != M2SDR_ERR_OK || !same_name(info.board_name, "Unknown"))
        return 1;
    m2sdr_rfic_close(&dev);
    if (fresh_dev(&no_bring_up) != M2SDR_ERR_OK || m2sdr_get_rfic_info(&dev, &info) != M2SDR_ERR_OK ||
        !same_name(info.board_name, "LiteX-M2SDR"))
        return 1;

    if (m2sdr_board_register_name(0x80, NULL) != M2SDR_ERR_OK || m2sdr_board_name(0x80) != NULL)
        return 1;
    return m2sdr_rfic_register(M2SDR_RFIC_EXTERNAL, NULL);
}

static bool near(double value, double expected)
{
    return value > expected - 0.01 && value < expected + 0.01;
}

/* FPGA sensors: 7-Series XADC, or the scaling registered for the board (0x80-0xff only). */
static int test_board_sensors(void)
{
    static const struct call no_bring_up = { .brings_up = true };
    static const struct m2sdr_fpga_sensors_scale scale = {1024.0, 500.0, 280.0, 6.0}, zero;
    struct m2sdr_fpga_sensors s;

    if (m2sdr_board_register_sensors(0x00, &scale)  != M2SDR_ERR_INVAL ||
        m2sdr_board_register_sensors(0x100, &scale) != M2SDR_ERR_INVAL ||
        m2sdr_board_register_sensors(0x80, &zero)   != M2SDR_ERR_INVAL ||
        m2sdr_board_register_sensors(0x80, &scale)  != M2SDR_ERR_OK)
        return 1;

    /* LiteX-M2SDR, registered board, unregistered board. */
    if (fresh_dev(&no_bring_up) != M2SDR_ERR_OK)
        return 1;
    m2sdr_board_scale_sensors(&dev, 2457, 1365, 2458, 1365, &s);
    if (!near(s.temperature_c, 29.16) || !near(s.vccint_v, 1.0) || !near(s.vccaux_v, 1.8) || !near(s.vccbram_v, 1.0))
        return 1;
    if (fresh_dev(&no_bring_up) != M2SDR_ERR_OK)
        return 1;
    board_reg = board_value(0x80, M2SDR_RFIC_AD9361);
    m2sdr_board_scale_sensors(&dev, 640, 128, 256, 512, &s);
    if (!near(s.temperature_c, 32.5) || !near(s.vccint_v, 0.75) || !near(s.vccaux_v, 1.5) || !near(s.vccbram_v, 3.0))
        return 1;
    if (fresh_dev(&no_bring_up) != M2SDR_ERR_OK)
        return 1;
    board_reg = board_value(0x81, M2SDR_RFIC_AD9361);
    m2sdr_board_scale_sensors(&dev, 2457, 1365, 2458, 1365, &s);
    if (!near(s.temperature_c, 29.16))
        return 1;
    return m2sdr_board_register_sensors(0x80, NULL);
}

/* The SI5351 of the LiteX-M2SDR (also on gateware without the board register) is configured, a
 * board without one (external board with an AD9361) gets the AD9361 code only, from its internal
 * reference. */
static int test_si5351_only_when_present(void)
{
    static const struct call no_bring_up = { .brings_up = true };
    struct m2sdr_config cfg;

    if (fresh_dev(&no_bring_up) != M2SDR_ERR_OK || !m2sdr_board_has_si5351(&dev) ||
        bring_up(&dev) != M2SDR_ERR_OK || si5351_configs == 0)
        return 1;

    if (fresh_dev(&no_bring_up) != M2SDR_ERR_OK)
        return 1;
    board_reg = board_value(0x80, M2SDR_RFIC_AD9361);
    if (m2sdr_board_has_si5351(&dev) || bring_up(&dev) != M2SDR_ERR_OK || si5351_configs != 0 ||
        xfers == 0 || m2sdr_set_refclk_ppm(&dev, 1.0) != M2SDR_ERR_UNSUPPORTED)
        return 1;

    if (fresh_dev(&no_bring_up) != M2SDR_ERR_OK)
        return 1;
    board_reg = board_value(0x80, M2SDR_RFIC_AD9361);
    m2sdr_config_init(&cfg);
    cfg.clock_source = M2SDR_CLOCK_SOURCE_EXTERNAL;
    return m2sdr_apply_config(&dev, &cfg) == M2SDR_ERR_UNSUPPORTED && si5351_configs == 0 ? 0 : 1;
}

int main(void)
{
    int out, null;

    /* The interface delay scan prints its tables whatever the log setting. */
    m2sdr_set_log_enabled(false);
    fflush(stdout);
    out  = dup(STDOUT_FILENO);
    null = open("/dev/null", O_WRONLY);
    if (out < 0 || null < 0 || dup2(null, STDOUT_FILENO) < 0)
        return 1;
    close(null);

    for (size_t i = 0; i < sizeof(calls) / sizeof(calls[0]); i++) {
        if (test_call(&calls[i]) != 0)
            return 1;
    }
    if (test_init_deadline() != 0)
        return 1;
    if (test_bound_state_is_kept() != 0) {
        fprintf(stderr, "test_bound_state_is_kept failed\n");
        return 1;
    }
    if (test_bound_scan_leaves_no_prbs() != 0)
        return 1;
    if (test_si5351_only_when_present() != 0) {
        fprintf(stderr, "test_si5351_only_when_present failed\n");
        return 1;
    }
    if (test_rfic_backends() != 0) {
        fprintf(stderr, "test_rfic_backends failed\n");
        return 1;
    }
    if (test_board_names() != 0) {
        fprintf(stderr, "test_board_names failed\n");
        return 1;
    }
    if (test_board_sensors() != 0) {
        fprintf(stderr, "test_board_sensors failed\n");
        return 1;
    }
    free(dev.rf_init_param);

    fflush(stdout);
    dup2(out, STDOUT_FILENO);
    close(out);

    printf("test_m2sdr_rf_abort: ok\n");
    return 0;
}
