/* SPDX-License-Identifier: BSD-2-Clause */

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "m2sdr.h"
#include "m2sdr_internal.h"
#include "m2sdr_cli.h"
#include "m2sdr_tool.h"
#ifdef USE_LITEUSB
#include "liteusb.h"
#endif

static int test_parse_identifier_invalid_ports(void)
{
    uint16_t port = 0;

    if (m2sdr_test_parse_identifier("eth:192.168.1.10:abc", &port) == 0)
        return -1;
    if (m2sdr_test_parse_identifier("eth:192.168.1.10:70000", &port) == 0)
        return -1;
    if (m2sdr_test_parse_identifier("eth::1234", &port) == 0)
        return -1;
    if (m2sdr_test_parse_identifier("eth:192.168.1.10:", &port) == 0)
        return -1;

    if (m2sdr_test_parse_identifier("eth:192.168.1.10:1234", &port) != 0)
        return -1;
    if (port != 1234)
        return -1;

    return 0;
}

static int test_parse_identifier_forms(void)
{
    uint16_t port = 1234;
    struct m2sdr_device_addr addr;

    if (m2sdr_test_parse_identifier(NULL, &port) != 0 || port != 1234)
        return -1;
    if (m2sdr_test_parse_identifier("pcie:/dev/m2sdr3", &port) != 0)
        return -1;
    if (m2sdr_test_parse_identifier("/dev/m2sdr2", &port) != 0)
        return -1;
    if (m2sdr_test_parse_identifier("eth:192.168.1.10:2345", &port) != 0 || port != 2345)
        return -1;
    port = 1234;
    if (m2sdr_test_parse_identifier("192.168.1.10:3456", &port) != 0 || port != 3456)
        return -1;

    if (m2sdr_resolve_device_identifier("pcie:/dev/m2sdr3", &addr) != M2SDR_ERR_OK)
        return -1;
    if (addr.transport != M2SDR_TRANSPORT_KIND_LITEPCIE)
        return -1;
    if (strcmp(addr.identifier, "pcie:/dev/m2sdr3") != 0 || strcmp(addr.path, "/dev/m2sdr3") != 0)
        return -1;

    if (m2sdr_resolve_device_identifier("192.168.1.10:3456", &addr) != M2SDR_ERR_OK)
        return -1;
    if (addr.transport != M2SDR_TRANSPORT_KIND_LITEETH)
        return -1;
    if (strcmp(addr.identifier, "eth:192.168.1.10:3456") != 0 || strcmp(addr.ip, "192.168.1.10") != 0)
        return -1;
    if (addr.port != 3456)
        return -1;

    /* LiteUSB selectors: any, VID:PID, serial, bus/port path (parsed with or without libusb). */
    if (m2sdr_resolve_device_identifier("usb:", &addr) != M2SDR_ERR_OK)
        return -1;
    if (addr.transport != M2SDR_TRANSPORT_KIND_LITEUSB || strcmp(addr.identifier, "usb:") != 0)
        return -1;
    if (m2sdr_resolve_device_identifier("usb", &addr) != M2SDR_ERR_OK || addr.transport != M2SDR_TRANSPORT_KIND_LITEUSB)
        return -1;
    if (m2sdr_resolve_device_identifier("usb:1d50:605a", &addr) != M2SDR_ERR_OK)
        return -1;
    if (strcmp(addr.identifier, "usb:1d50:605a") != 0 || strcmp(addr.path, "1d50:605a") != 0)
        return -1;
    if (m2sdr_resolve_device_identifier("usb:serial=0001", &addr) != M2SDR_ERR_OK)
        return -1;
    if (m2sdr_resolve_device_identifier("usb:path=2-1.3", &addr) != M2SDR_ERR_OK)
        return -1;
    if (m2sdr_test_parse_identifier("usb:1d50", &port) == 0)
        return -1;
    if (m2sdr_test_parse_identifier("usb:1d50:zz", &port) == 0)
        return -1;
    if (m2sdr_test_parse_identifier("usb:serial=", &port) == 0)
        return -1;
    if (m2sdr_test_parse_identifier("usb:path=", &port) == 0)
        return -1;

    return 0;
}

static int test_cli_device_selection(void)
{
    struct m2sdr_cli_device dev;

    m2sdr_cli_device_init(&dev);
    if (!m2sdr_cli_finalize_device(&dev))
        return -1;
#ifdef M2SDR_DEFAULT_TRANSPORT_LITEETH
    if (strcmp(m2sdr_cli_device_id(&dev), "eth:192.168.1.50:1234") != 0)
        return -1;
#elif defined(M2SDR_DEFAULT_TRANSPORT_LITEUSB)
    if (strcmp(m2sdr_cli_device_id(&dev), "usb:") != 0)
        return -1;
#else
    if (strcmp(m2sdr_cli_device_id(&dev), "pcie:/dev/m2sdr0") != 0)
        return -1;
    if (strcmp(m2sdr_cli_pcie_path(&dev), "/dev/m2sdr0") != 0)
        return -1;
#endif

    m2sdr_cli_device_init(&dev);
    if (m2sdr_cli_handle_device_option(&dev, 'i', "192.168.1.10") != 0)
        return -1;
    if (m2sdr_cli_handle_device_option(&dev, 'p', "2345") != 0)
        return -1;
    if (!m2sdr_cli_finalize_device(&dev))
        return -1;
    if (strcmp(m2sdr_cli_device_id(&dev), "eth:192.168.1.10:2345") != 0)
        return -1;

    m2sdr_cli_device_init(&dev);
    if (m2sdr_cli_handle_device_option(&dev, 'c', "2") != 0)
        return -1;
    if (!m2sdr_cli_finalize_device(&dev))
        return -1;
    if (strcmp(m2sdr_cli_device_id(&dev), "pcie:/dev/m2sdr2") != 0)
        return -1;

    m2sdr_cli_device_init(&dev);
    if (m2sdr_cli_set_device_id(&dev, "usb:serial=0001") != 0)
        return -1;
    if (dev.transport != M2SDR_CLI_TRANSPORT_LITEUSB || !m2sdr_cli_finalize_device(&dev))
        return -1;
    if (strcmp(m2sdr_cli_device_id(&dev), "usb:serial=0001") != 0)
        return -1;

    m2sdr_cli_device_init(&dev);
    if (m2sdr_cli_set_device_id(&dev, "/dev/m2sdr3") != 0)
        return -1;
    if (!m2sdr_cli_finalize_device(&dev))
        return -1;
    if (strcmp(m2sdr_cli_device_id(&dev), "pcie:/dev/m2sdr3") != 0)
        return -1;
    if (strcmp(m2sdr_cli_pcie_path(&dev), "/dev/m2sdr3") != 0)
        return -1;

    return 0;
}

static int test_discovery_targets(void)
{
    struct m2sdr_discovery_config cfg;
    struct m2sdr_device_addr targets[4];
    size_t count = 0;

    m2sdr_discovery_config_init(&cfg);
    cfg.enable_pcie = false;
    cfg.liteeth_targets = "192.168.1.10; eth:192.168.1.11:2345, 192.168.1.10";
    cfg.liteeth_port = 1234;
    if (m2sdr_get_discovery_targets(&cfg, targets, 4, &count) != M2SDR_ERR_OK)
        return -1;
    if (count != 2)
        return -1;
    if (strcmp(targets[0].identifier, "eth:192.168.1.10:1234") != 0)
        return -1;
    if (strcmp(targets[1].identifier, "eth:192.168.1.11:2345") != 0)
        return -1;

    m2sdr_discovery_config_init(&cfg);
    cfg.enable_liteeth = false;
    cfg.pcie_first = 2;
    cfg.pcie_count = 2;
    if (m2sdr_get_discovery_targets(&cfg, targets, 4, &count) != M2SDR_ERR_OK)
        return -1;
    if (count != 2)
        return -1;
    if (strcmp(targets[0].identifier, "pcie:/dev/m2sdr2") != 0)
        return -1;
    if (strcmp(targets[1].identifier, "pcie:/dev/m2sdr3") != 0)
        return -1;

    if (m2sdr_get_discovery_targets(&cfg, targets, 1, &count) != M2SDR_ERR_RANGE)
        return -1;

    return 0;
}

static int test_cli_numeric_parser(void)
{
    int64_t value = 0;
    uint64_t uvalue = 0;
    uint32_t u32value = 0;
    unsigned unsigned_value = 0;
    int int_value = 0;
    double dvalue = 0.0;
    uint16_t u16value = 0;
    uint8_t u8value = 0;
    bool bvalue = false;

    if (m2sdr_cli_parse_int64("30720000", &value) != 0 || value != 30720000)
        return -1;
    if (m2sdr_cli_parse_int64("30.72e6", &value) != 0 || value != 30720000)
        return -1;
    if (m2sdr_cli_parse_int64("20M", &value) != 0 || value != 20000000)
        return -1;
    if (m2sdr_cli_parse_int64("2.4e9", &value) != 0 || value != 2400000000LL)
        return -1;
    if (m2sdr_cli_parse_int64(" 1.25M ", &value) != 0 || value != 1250000)
        return -1;
    if (m2sdr_cli_parse_int64("-2k", &value) != 0 || value != -2000)
        return -1;
    if (m2sdr_cli_parse_int64("10.5", &value) == 0)
        return -1;
    if (m2sdr_cli_parse_int64("10.01", &value) == 0)
        return -1;
    if (m2sdr_cli_parse_int64("30.72foo", &value) == 0)
        return -1;
    if (m2sdr_cli_parse_int64("nan", &value) == 0)
        return -1;
    if (m2sdr_cli_parse_int64(NULL, &value) == 0)
        return -1;
    if (m2sdr_cli_parse_int64("1", NULL) == 0)
        return -1;

    if (m2sdr_cli_parse_double("30.72e6", &dvalue) != 0 || dvalue != 30720000.0)
        return -1;
    if (m2sdr_cli_parse_double("2.4G", &dvalue) != 0 || dvalue != 2400000000.0)
        return -1;
    if (m2sdr_cli_parse_double(" 1.5k ", &dvalue) != 0 || dvalue != 1500.0)
        return -1;
    if (m2sdr_cli_parse_double("-1.25", &dvalue) != 0 || dvalue != -1.25)
        return -1;
    if (m2sdr_cli_parse_double("1.0foo", &dvalue) == 0)
        return -1;
    if (m2sdr_cli_parse_double("inf", &dvalue) == 0)
        return -1;
    if (m2sdr_cli_parse_double(NULL, &dvalue) == 0)
        return -1;
    if (m2sdr_cli_parse_double("1", NULL) == 0)
        return -1;

    if (m2sdr_cli_parse_u64("0x100", &uvalue) != 0 || uvalue != 0x100)
        return -1;
    if (m2sdr_cli_parse_u64(" 42 ", &uvalue) != 0 || uvalue != 42)
        return -1;
    if (m2sdr_cli_parse_u64("-1", &uvalue) == 0)
        return -1;
    if (m2sdr_cli_parse_u64("12bad", &uvalue) == 0)
        return -1;
    if (m2sdr_cli_parse_u64("1k", &uvalue) == 0)
        return -1;
    if (m2sdr_cli_parse_u64(NULL, &uvalue) == 0)
        return -1;
    if (m2sdr_cli_parse_u64("1", NULL) == 0)
        return -1;

    if (m2sdr_cli_parse_u32("4294967295", &u32value) != 0 || u32value != UINT32_MAX)
        return -1;
    if (m2sdr_cli_parse_u32("4294967296", &u32value) == 0)
        return -1;
    if (m2sdr_cli_parse_u32("-1", &u32value) == 0)
        return -1;
    if (m2sdr_cli_parse_u32("1", NULL) == 0)
        return -1;

    if (m2sdr_cli_parse_u16("65535", &u16value) != 0 || u16value != UINT16_MAX)
        return -1;
    if (m2sdr_cli_parse_u16("65536", &u16value) == 0)
        return -1;
    if (m2sdr_cli_parse_u16("-1", &u16value) == 0)
        return -1;
    if (m2sdr_cli_parse_u16("1", NULL) == 0)
        return -1;

    if (m2sdr_cli_parse_u8("255", &u8value) != 0 || u8value != UINT8_MAX)
        return -1;
    if (m2sdr_cli_parse_u8("256", &u8value) == 0)
        return -1;
    if (m2sdr_cli_parse_u8("-1", &u8value) == 0)
        return -1;
    if (m2sdr_cli_parse_u8("1", NULL) == 0)
        return -1;

    if (m2sdr_cli_parse_bool("enabled", &bvalue) != 0 || !bvalue)
        return -1;
    if (m2sdr_cli_parse_bool("OFF", &bvalue) != 0 || bvalue)
        return -1;
    if (m2sdr_cli_parse_bool("maybe", &bvalue) == 0)
        return -1;
    if (m2sdr_cli_parse_bool(NULL, &bvalue) == 0)
        return -1;
    if (m2sdr_cli_parse_bool("true", NULL) == 0)
        return -1;

    if (m2sdr_cli_parse_uint_range("3", 0, 3, &unsigned_value) != 0 || unsigned_value != 3)
        return -1;
    if (m2sdr_cli_parse_uint_range("4", 0, 3, &unsigned_value) == 0)
        return -1;
    if (m2sdr_cli_parse_uint_range("1", 3, 0, &unsigned_value) == 0)
        return -1;
    if (m2sdr_cli_parse_uint_range("1", 0, 3, NULL) == 0)
        return -1;
    if (m2sdr_cli_parse_int_range("-1", -2, 2, &int_value) != 0 || int_value != -1)
        return -1;
    if (m2sdr_cli_parse_int_range("3", -2, 2, &int_value) == 0)
        return -1;
    if (m2sdr_cli_parse_int_range("1", 2, -2, &int_value) == 0)
        return -1;
    if (m2sdr_cli_parse_int_range("1", -2, 2, NULL) == 0)
        return -1;
    if (m2sdr_cli_parse_double_range("0.5", 0.0, 1.0, &dvalue) != 0 || dvalue != 0.5)
        return -1;
    if (m2sdr_cli_parse_double_range("1.5", 0.0, 1.0, &dvalue) == 0)
        return -1;
    if (m2sdr_cli_parse_double_range("-1.5", -2.0, 0.0, &dvalue) != 0 || dvalue != -1.5)
        return -1;
    if (m2sdr_cli_parse_double_range("0.5", 1.0, 0.0, &dvalue) == 0)
        return -1;
    if (m2sdr_cli_parse_double_range("0.5", 0.0, 1.0, NULL) == 0)
        return -1;

    return 0;
}

static int test_cli_format_parser(void)
{
    enum m2sdr_format format = M2SDR_FORMAT_SC16_Q11;

    if (m2sdr_cli_parse_format("sc16", &format) != 0 || format != M2SDR_FORMAT_SC16_Q11)
        return -1;
    if (m2sdr_cli_parse_format("sc8", &format) != 0 || format != M2SDR_FORMAT_SC8_Q7)
        return -1;
    if (m2sdr_cli_parse_format("bfp8", &format) != 0 || format != M2SDR_FORMAT_BFP8_Q11)
        return -1;
    if (m2sdr_cli_parse_format("ci16", &format) == 0)
        return -1;
    if (m2sdr_cli_parse_format(NULL, &format) == 0)
        return -1;
    if (m2sdr_cli_parse_format("sc16", NULL) == 0)
        return -1;
    if (strcmp(m2sdr_cli_format_name(M2SDR_FORMAT_SC16_Q11), "sc16") != 0)
        return -1;
    if (strcmp(m2sdr_cli_format_name(M2SDR_FORMAT_SC8_Q7), "sc8") != 0)
        return -1;
    if (strcmp(m2sdr_cli_format_name(M2SDR_FORMAT_BFP8_Q11), "bfp8") != 0)
        return -1;

    return 0;
}

static int test_rx_gain_mode_helpers(void)
{
    enum m2sdr_rx_gain_mode mode = M2SDR_RX_GAIN_MODE_MANUAL;

    if (m2sdr_parse_rx_gain_mode("manual", &mode) != M2SDR_ERR_OK ||
        mode != M2SDR_RX_GAIN_MODE_MANUAL)
        return -1;
    if (m2sdr_parse_rx_gain_mode("slow", &mode) != M2SDR_ERR_OK ||
        mode != M2SDR_RX_GAIN_MODE_SLOW_ATTACK_AGC)
        return -1;
    if (m2sdr_parse_rx_gain_mode("fast-attack", &mode) != M2SDR_ERR_OK ||
        mode != M2SDR_RX_GAIN_MODE_FAST_ATTACK_AGC)
        return -1;
    if (m2sdr_parse_rx_gain_mode("hybrid", &mode) != M2SDR_ERR_OK ||
        mode != M2SDR_RX_GAIN_MODE_HYBRID_AGC)
        return -1;
    if (m2sdr_parse_rx_gain_mode("bad", &mode) != M2SDR_ERR_PARSE)
        return -1;
    if (m2sdr_parse_rx_gain_mode(NULL, &mode) != M2SDR_ERR_INVAL)
        return -1;
    if (m2sdr_parse_rx_gain_mode("slow", NULL) != M2SDR_ERR_INVAL)
        return -1;

    if (strcmp(m2sdr_rx_gain_mode_name(M2SDR_RX_GAIN_MODE_MANUAL), "manual") != 0)
        return -1;
    if (strcmp(m2sdr_rx_gain_mode_name(M2SDR_RX_GAIN_MODE_SLOW_ATTACK_AGC), "slow") != 0)
        return -1;
    if (strcmp(m2sdr_rx_gain_mode_name(M2SDR_RX_GAIN_MODE_FAST_ATTACK_AGC), "fast") != 0)
        return -1;
    if (strcmp(m2sdr_rx_gain_mode_name(M2SDR_RX_GAIN_MODE_HYBRID_AGC), "hybrid") != 0)
        return -1;

    return 0;
}

static int test_format_size_helpers(void)
{
    if (m2sdr_format_size(M2SDR_FORMAT_SC16_Q11) != 4)
        return -1;
    if (m2sdr_format_size(M2SDR_FORMAT_SC8_Q7) != 2)
        return -1;
    if (m2sdr_format_size(M2SDR_FORMAT_BFP8_Q11) != M2SDR_BFP8_BLOCK_BYTES)
        return -1;
    if (m2sdr_bytes_to_samples(M2SDR_FORMAT_BFP8_Q11, M2SDR_BUFFER_BYTES) !=
        M2SDR_BUFFER_BYTES / M2SDR_BFP8_BLOCK_BYTES)
        return -1;
    if (m2sdr_samples_to_bytes(M2SDR_FORMAT_BFP8_Q11, 2) != 2 * M2SDR_BFP8_BLOCK_BYTES)
        return -1;

    return 0;
}

/* Register backend of the sample format test: the capability features are
 * read back from a variable and the last bit mode write is recorded. */
static uint32_t format_test_features;
static uint32_t format_test_bitmode;
static int      format_test_bitmode_writes;

static int format_test_readl(struct m2sdr_dev *dev, uint32_t addr, uint32_t *val)
{
    (void)dev;
    *val = (addr == CSR_CAPABILITY_FEATURES_ADDR) ? format_test_features : 0;
    return 0;
}

static int format_test_writel(struct m2sdr_dev *dev, uint32_t addr, uint32_t val)
{
    (void)dev;
    if (addr == CSR_AD9361_BITMODE_ADDR) {
        format_test_bitmode = val;
        format_test_bitmode_writes++;
    }
    return 0;
}

static int test_sample_format_oversampling_validation(void)
{
    static const struct m2sdr_backend_ops ops = {
        .readl  = format_test_readl,
        .writel = format_test_writel,
    };
    struct m2sdr_dev dev;

    memset(&dev, 0, sizeof(dev));
    dev.fd  = -1;
    dev.ops = &ops;

    /* 64-bit datapath: the three formats are written to the bit mode register. */
    format_test_features       = 0;
    format_test_bitmode_writes = 0;
    if (m2sdr_set_sample_format(&dev, M2SDR_FORMAT_BFP8_Q11) != M2SDR_ERR_OK)
        return -1;
    if (format_test_bitmode_writes != 1 || format_test_bitmode != 2)
        return -1;

#ifdef CSR_CAPABILITY_FEATURES_RFIC_OVERSAMPLING_OFFSET
    /* 128-bit (oversampling) datapath: BFP8 is refused and nothing is written. */
    format_test_features       = M2SDR_FEATURE_RFIC_OVERSAMPLING;
    format_test_bitmode_writes = 0;
    if (m2sdr_set_sample_format(&dev, M2SDR_FORMAT_BFP8_Q11) != M2SDR_ERR_UNSUPPORTED)
        return -1;
    if (format_test_bitmode_writes != 0)
        return -1;
    if (m2sdr_set_sample_format(&dev, M2SDR_FORMAT_SC8_Q7) != M2SDR_ERR_OK)
        return -1;
    if (format_test_bitmode_writes != 1 || format_test_bitmode != 1)
        return -1;
    if (m2sdr_set_sample_format(&dev, M2SDR_FORMAT_SC16_Q11) != M2SDR_ERR_OK)
        return -1;
    if (format_test_bitmode_writes != 2 || format_test_bitmode != 0)
        return -1;
#endif

    return 0;
}

/* Register backend of the batch test: a status register that matches after some reads. */
static uint32_t batch_test_regs[4];
static int      batch_test_polls;
static int      batch_test_batches;

static int batch_test_readl(struct m2sdr_dev *dev, uint32_t addr, uint32_t *val)
{
    (void)dev;
    if (addr == 8)
        batch_test_regs[2] = ++batch_test_polls >= 3 ? 0x81 : 0x80;
    *val = batch_test_regs[addr/4];
    return 0;
}

static int batch_test_writel(struct m2sdr_dev *dev, uint32_t addr, uint32_t val)
{
    (void)dev;
    batch_test_regs[addr/4] = val;
    return 0;
}

static int batch_test_batch(struct m2sdr_dev *dev, struct m2sdr_reg_op *ops, size_t count)
{
    (void)dev;
    (void)ops;
    batch_test_batches += (int)count;
    return 0;
}

static int test_reg_batch(void)
{
    static const struct m2sdr_backend_ops ops = {
        .readl  = batch_test_readl,
        .writel = batch_test_writel,
    };
    static const struct m2sdr_backend_ops batch_ops = {
        .readl  = batch_test_readl,
        .writel = batch_test_writel,
        .batch  = batch_test_batch,
    };
    struct m2sdr_reg_op seq[] = {
        {.type = M2SDR_REG_WRITE, .addr = 0, .value = 0x1234},
        {.type = M2SDR_REG_POLL,  .addr = 8, .value = 1, .mask = 1, .timeout_us = 1000000},
        {.type = M2SDR_REG_READ,  .addr = 0},
    };
    struct m2sdr_reg_op late[] = {
        {.type = M2SDR_REG_POLL,  .addr = 8, .value = 2, .mask = 2, .timeout_us = 1000},
        {.type = M2SDR_REG_WRITE, .addr = 4, .value = 0x5678},
    };
    struct m2sdr_dev dev;

    memset(&dev, 0, sizeof(dev));
    dev.fd  = -1;
    dev.ops = &ops;
    if (m2sdr_reg_batch(&dev, seq, 3) != M2SDR_ERR_OK || batch_test_polls != 3 || seq[2].value != 0x1234)
        return -1;
    /* Timeout: the next accesses are not done. */
    if (m2sdr_reg_batch(&dev, late, 2) != M2SDR_ERR_TIMEOUT || batch_test_regs[1] != 0)
        return -1;
    if (m2sdr_reg_batch(&dev, NULL, 0) != M2SDR_ERR_OK || m2sdr_reg_batch(&dev, NULL, 1) != M2SDR_ERR_INVAL)
        return -1;
    /* Backend with its own batch. */
    dev.ops = &batch_ops;
    if (m2sdr_reg_batch(&dev, seq, 3) != M2SDR_ERR_OK || batch_test_batches != 3)
        return -1;
    return 0;
}

#ifdef USE_LITEUSB
static int test_liteusb_links(void)
{
    static const struct liteusb_link links[5] = {
        {.name = "link0", .vid = 0xffff, .pid = 0}, {.name = "link1", .vid = 0xffff, .pid = 1},
        {.name = "link2", .vid = 0xffff, .pid = 2}, {.name = "link3", .vid = 0xffff, .pid = 3},
        {.name = "link4", .vid = 0xffff, .pid = 4},
    };

    int n = 0;

    /* 4 links, a board package can have registered some: at least one free, never the fifth. */
    while (n < 5 && liteusb_register_link(&links[n]) == 0)
        n++;
    if (n == 0 || n == 5)
        return -1;
    /* A link already there is accepted. */
    return liteusb_register_link(&links[0]) == 0 ? 0 : -1;
}
#endif

static int test_dma_header_helper(void)
{
    uint8_t header[16];
    uint64_t timestamp = 0;

    memset(header, 0, sizeof(header));
    m2sdr_tool_write_dma_header(header, 123456789ULL);

    if (m2sdr_tool_parse_dma_header(header, &timestamp) != 1)
        return -1;
    if (timestamp != 123456789ULL)
        return -1;

    header[0] ^= 0xff;
    timestamp = 0;
    if (m2sdr_tool_parse_dma_header(header, &timestamp) != 0)
        return -1;

    return 0;
}

static int test_stream_direction_validation(void)
{
    struct m2sdr_dev dev;
    struct m2sdr_sync_params params;
    int16_t samples[8];

    memset(&dev, 0, sizeof(dev));
    m2sdr_sync_params_init(&params);
    params.direction = (enum m2sdr_direction)42;
    params.buffer_size = m2sdr_bytes_to_samples(M2SDR_FORMAT_SC16_Q11, M2SDR_BUFFER_BYTES);

    if (m2sdr_sync_config_ex(&dev, &params) != M2SDR_ERR_INVAL)
        return -1;
    if (m2sdr_get_buffer(&dev, (enum m2sdr_direction)42, (void **)&params, &params.buffer_size, 1) != M2SDR_ERR_INVAL)
        return -1;
    if (m2sdr_try_get_buffer(&dev, (enum m2sdr_direction)42, (void **)&params, &params.buffer_size) != M2SDR_ERR_INVAL)
        return -1;
    if (m2sdr_sync_rx(&dev, samples, 8, NULL, 1) != M2SDR_ERR_STATE)
        return -1;
    if (m2sdr_sync_tx(&dev, samples, 8, NULL, 1) != M2SDR_ERR_STATE)
        return -1;

    return 0;
}

static int test_stream_config_size_validation(void)
{
    struct m2sdr_dev dev;
    unsigned sc16_samples = m2sdr_bytes_to_samples(M2SDR_FORMAT_SC16_Q11, M2SDR_BUFFER_BYTES);
    int log_enabled = m2sdr_log_is_enabled();
    int ret = -1;

    memset(&dev, 0, sizeof(dev));
    dev.fd = -1;
    m2sdr_set_log_enabled(false);

    if (m2sdr_sync_config(NULL, M2SDR_RX, M2SDR_FORMAT_SC16_Q11,
                          0, sc16_samples, 0, 1000) != M2SDR_ERR_INVAL)
        goto out;
    if (m2sdr_sync_config(&dev, M2SDR_RX, M2SDR_FORMAT_SC16_Q11,
                          0, 0, 0, 1000) != M2SDR_ERR_INVAL)
        goto out;
    /* On LitePCIe the exact sample-count check runs against the ring geometry
     * the kernel reports, i.e. after the device opens; exercise the mismatch
     * path through the LiteEth transport, whose payload size is static. */
    dev.transport = M2SDR_TRANSPORT_LITEETH;
    if (m2sdr_sync_config(&dev, M2SDR_RX, M2SDR_FORMAT_SC16_Q11,
                          0, sc16_samples - 1, 0, 1000) != M2SDR_ERR_RANGE)
        goto out;
    dev.transport = M2SDR_TRANSPORT_LITEPCIE;
    if (m2sdr_sync_config(&dev, M2SDR_RX, (enum m2sdr_format)99,
                          0, sc16_samples, 0, 1000) != M2SDR_ERR_UNSUPPORTED)
        goto out;

    ret = 0;
out:
    m2sdr_set_log_enabled(log_enabled != 0);
    return ret;
}

static int test_stream_stats_validation(void)
{
    struct m2sdr_dev dev;
    struct m2sdr_stream_stats stats;

    memset(&dev, 0, sizeof(dev));
    dev.fd = -1;
    dev.transport = M2SDR_TRANSPORT_LITEPCIE;

    if (m2sdr_get_stream_stats(NULL, M2SDR_RX, &stats) != M2SDR_ERR_INVAL)
        return -1;
    if (m2sdr_get_stream_stats(&dev, (enum m2sdr_direction)42, &stats) != M2SDR_ERR_INVAL)
        return -1;
    if (m2sdr_get_stream_stats(&dev, M2SDR_RX, NULL) != M2SDR_ERR_INVAL)
        return -1;
    if (m2sdr_get_stream_stats(&dev, M2SDR_RX, &stats) != M2SDR_ERR_STATE)
        return -1;
    if (m2sdr_clear_stream_stats(NULL, M2SDR_RX) != M2SDR_ERR_INVAL)
        return -1;
    if (m2sdr_clear_stream_stats(&dev, (enum m2sdr_direction)42) != M2SDR_ERR_INVAL)
        return -1;
    if (m2sdr_clear_stream_stats(&dev, M2SDR_TX) != M2SDR_ERR_STATE)
        return -1;

    dev.transport = M2SDR_TRANSPORT_LITEETH;
    if (m2sdr_get_stream_stats(&dev, M2SDR_RX, &stats) != M2SDR_ERR_STATE)
        return -1;
    if (m2sdr_clear_stream_stats(&dev, M2SDR_RX) != M2SDR_ERR_UNSUPPORTED)
        return -1;

    return 0;
}

static int test_rf_range_validation(void)
{
    struct m2sdr_dev dev;
    struct m2sdr_config cfg;
    enum m2sdr_rx_gain_mode gain_mode = M2SDR_RX_GAIN_MODE_MANUAL;

    memset(&dev, 0, sizeof(dev));
    m2sdr_config_init(&cfg);

    cfg.sample_rate = -1;
    if (m2sdr_apply_config(&dev, &cfg) != M2SDR_ERR_RANGE)
        return -1;

    m2sdr_config_init(&cfg);
    cfg.tx_att = 100;
    if (m2sdr_apply_config(&dev, &cfg) != M2SDR_ERR_RANGE)
        return -1;

    m2sdr_config_init(&cfg);
    cfg.clock_source = (enum m2sdr_clock_source)99;
    if (m2sdr_apply_config(&dev, &cfg) != M2SDR_ERR_INVAL)
        return -1;

    if (m2sdr_set_sample_rate(&dev, -1) != M2SDR_ERR_RANGE)
        return -1;
    if (m2sdr_set_bandwidth(&dev, -1) != M2SDR_ERR_RANGE)
        return -1;

    if (m2sdr_set_channel_mode(NULL, 2, 0, 0) != M2SDR_ERR_INVAL)
        return -1;
    if (m2sdr_set_channel_mode(&dev, 3, 0, 0) != M2SDR_ERR_RANGE)
        return -1;
    if (m2sdr_set_channel_mode(&dev, 2, 2, 0) != M2SDR_ERR_RANGE)
        return -1;
    if (m2sdr_set_channel_mode(&dev, 2, 0, 0) != M2SDR_ERR_STATE)
        return -1;

    if (m2sdr_set_rx_gain_mode(NULL, 0, M2SDR_RX_GAIN_MODE_MANUAL) != M2SDR_ERR_INVAL)
        return -1;
    if (m2sdr_set_rx_gain_mode_all(NULL, M2SDR_RX_GAIN_MODE_MANUAL) != M2SDR_ERR_INVAL)
        return -1;
    if (m2sdr_set_rx_gain_mode(&dev, 2, M2SDR_RX_GAIN_MODE_MANUAL) != M2SDR_ERR_RANGE)
        return -1;
    if (m2sdr_set_rx_gain_mode(&dev, 0, (enum m2sdr_rx_gain_mode)99) != M2SDR_ERR_INVAL)
        return -1;
    if (m2sdr_set_rx_gain_mode(&dev, 0, M2SDR_RX_GAIN_MODE_MANUAL) != M2SDR_ERR_STATE)
        return -1;

    if (m2sdr_get_rx_gain_mode(NULL, 0, &gain_mode) != M2SDR_ERR_INVAL)
        return -1;
    if (m2sdr_get_rx_gain_mode(&dev, 0, NULL) != M2SDR_ERR_INVAL)
        return -1;
    if (m2sdr_get_rx_gain_mode(&dev, 2, &gain_mode) != M2SDR_ERR_RANGE)
        return -1;
    if (m2sdr_get_rx_gain_mode(&dev, 0, &gain_mode) != M2SDR_ERR_STATE)
        return -1;

    m2sdr_config_init(&cfg);
    if (!cfg.program_rx_gains || cfg.program_rx_gain_modes ||
        cfg.rx_gain_mode1 != M2SDR_RX_GAIN_MODE_MANUAL ||
        cfg.rx_gain_mode2 != M2SDR_RX_GAIN_MODE_MANUAL)
        return -1;
    cfg.program_rx_gain_modes = true;
    cfg.rx_gain_mode1 = (enum m2sdr_rx_gain_mode)99;
    if (m2sdr_apply_config(&dev, &cfg) != M2SDR_ERR_INVAL)
        return -1;

    if (m2sdr_set_agc_pin(NULL, true) != M2SDR_ERR_INVAL)
        return -1;
    if (m2sdr_get_agc_pin(NULL, NULL) != M2SDR_ERR_INVAL)
        return -1;
    if (m2sdr_configure_agc_counter(NULL, M2SDR_AGC_DETECTOR_RX1_LOW, NULL) != M2SDR_ERR_INVAL)
        return -1;
    if (m2sdr_clear_agc_counter(NULL, M2SDR_AGC_DETECTOR_RX1_LOW) != M2SDR_ERR_INVAL)
        return -1;
    if (m2sdr_get_agc_count(NULL, M2SDR_AGC_DETECTOR_RX1_LOW, NULL) != M2SDR_ERR_INVAL)
        return -1;

    return 0;
}

static int test_apply_config_if_needed_validation(void)
{
    struct m2sdr_dev dev;
    struct m2sdr_config cfg;
    struct m2sdr_config other;

    memset(&dev, 0, sizeof(dev));
    m2sdr_config_init(&cfg);

    if (m2sdr_apply_config_if_needed(NULL, &cfg) != M2SDR_ERR_INVAL)
        return -1;
    if (m2sdr_apply_config_if_needed(&dev, NULL) != M2SDR_ERR_INVAL)
        return -1;

    other = cfg;
    other.sample_rate = -1;
    if (m2sdr_apply_config_if_needed(&dev, &other) != M2SDR_ERR_RANGE)
        return -1;

    dev.ad9361_phy = (struct ad9361_rf_phy *)(uintptr_t)1;
    dev.rf_last_config = cfg;
    dev.rf_last_config_valid = 1;
    if (m2sdr_apply_config_if_needed(&dev, &cfg) != M2SDR_ERR_OK)
        return -1;

    other = cfg;
    other.rx_freq++;
    if (m2sdr_apply_config_if_needed(&dev, &other) != M2SDR_ERR_STATE)
        return -1;

    dev.rf_last_config_valid = 0;
    if (m2sdr_apply_config_if_needed(&dev, &cfg) != M2SDR_ERR_STATE)
        return -1;

    return 0;
}

static int test_transport_helpers(void)
{
    struct m2sdr_dev dev;
    enum m2sdr_transport_kind kind = M2SDR_TRANSPORT_KIND_UNKNOWN;

    memset(&dev, 0, sizeof(dev));
    dev.transport = M2SDR_TRANSPORT_LITEPCIE;
    dev.fd = 42;
    if (m2sdr_get_transport(&dev, &kind) != M2SDR_ERR_OK)
        return -1;
    if (kind != M2SDR_TRANSPORT_KIND_LITEPCIE)
        return -1;
    if (m2sdr_get_fd(&dev) != 42)
        return -1;
    if (m2sdr_get_eb_handle(&dev) != NULL)
        return -1;
    if ((intptr_t)m2sdr_get_handle(&dev) != 42)
        return -1;

    dev.transport = M2SDR_TRANSPORT_LITEETH;
    dev.eb = (struct eb_connection *)(uintptr_t)0x10000;
    if (m2sdr_get_transport(&dev, &kind) != M2SDR_ERR_OK)
        return -1;
    if (kind != M2SDR_TRANSPORT_KIND_LITEETH)
        return -1;
    if (m2sdr_get_fd(&dev) != -1)
        return -1;
    if (m2sdr_get_eb_handle(&dev) != dev.eb)
        return -1;
    if (m2sdr_get_handle(&dev) != dev.eb)
        return -1;

    if (m2sdr_get_transport(NULL, &kind) != M2SDR_ERR_INVAL)
        return -1;
    if (m2sdr_get_transport(&dev, NULL) != M2SDR_ERR_INVAL)
        return -1;

    return 0;
}

/* Register backend of the TX header test: the last write to the TX header
 * control register is recorded. */
static uint32_t tx_header_test_control;
static int      tx_header_test_control_writes;

static int tx_header_test_readl(struct m2sdr_dev *dev, uint32_t addr, uint32_t *val)
{
    (void)dev;
    (void)addr;
    *val = 0;
    return 0;
}

static int tx_header_test_writel(struct m2sdr_dev *dev, uint32_t addr, uint32_t val)
{
    (void)dev;
    if (addr == CSR_HEADER_TX_CONTROL_ADDR) {
        tx_header_test_control = val;
        tx_header_test_control_writes++;
    }
    return 0;
}

static int test_tx_header_transport_validation(void)
{
    static const struct m2sdr_backend_ops ops = {
        .readl  = tx_header_test_readl,
        .writel = tx_header_test_writel,
    };
    const uint32_t header_enable = 1u << CSR_HEADER_TX_CONTROL_HEADER_ENABLE_OFFSET;
    struct m2sdr_sync_params params;
    struct m2sdr_dev dev;

    memset(&dev, 0, sizeof(dev));
    dev.fd  = -1;
    dev.ops = &ops;

    /* PCIe: the TX header can be enabled and disabled. */
    dev.transport = M2SDR_TRANSPORT_LITEPCIE;
    tx_header_test_control_writes = 0;
    if (m2sdr_set_tx_header(&dev, true) != M2SDR_ERR_OK)
        return -1;
    if (tx_header_test_control_writes != 1 || !(tx_header_test_control & header_enable))
        return -1;
    if (dev.tx_header_enable != 1)
        return -1;
    if (m2sdr_set_tx_header(&dev, false) != M2SDR_ERR_OK)
        return -1;
    if (tx_header_test_control_writes != 2 || (tx_header_test_control & header_enable))
        return -1;
    if (dev.tx_header_enable != 0)
        return -1;

    /* Ethernet: enabling the TX header is refused and nothing is written;
     * disabling it is still allowed. */
    dev.transport = M2SDR_TRANSPORT_LITEETH;
    tx_header_test_control_writes = 0;
    if (m2sdr_set_tx_header(&dev, true) != M2SDR_ERR_UNSUPPORTED)
        return -1;
    if (tx_header_test_control_writes != 0 || dev.tx_header_enable != 0)
        return -1;
    m2sdr_sync_params_init(&params);
    params.direction        = M2SDR_TX;
    params.tx_header_enable = true;
    if (m2sdr_sync_config_ex(&dev, &params) != M2SDR_ERR_UNSUPPORTED)
        return -1;
    if (tx_header_test_control_writes != 0 || dev.tx_header_enable != 0)
        return -1;
    if (m2sdr_set_tx_header(&dev, false) != M2SDR_ERR_OK)
        return -1;
    if (tx_header_test_control_writes != 1 || (tx_header_test_control & header_enable))
        return -1;

    return 0;
}

/* M2SDR_REFCLK_PPM_MODE_RFIC: reference frequency given to the AD9361 and
 * increment of the board time. */
static int test_refclk_ppm_rfic_helpers(void)
{
    const uint32_t nominal = 10u << 24; /* 10 ns per tick, Q8.24. */
    struct m2sdr_config cfg;
    int64_t hz;
    uint32_t inc;
    double ppm_time, ppm_ref;

    /* No error: nominal frequency and nominal increment. */
    if (m2sdr_refclk_actual_hz(38400000, 0.0) != 38400000)
        return -1;
    if (m2sdr_time_inc_for_refclk(38400000, 38400000) != nominal)
        return -1;
    /* Invalid frequencies fall back to the nominal increment. */
    if (m2sdr_time_inc_for_refclk(0, 38400000) != nominal ||
        m2sdr_time_inc_for_refclk(38400000, 0) != nominal)
        return -1;

    /* A reference that runs fast: higher frequency, shorter tick. */
    hz = m2sdr_refclk_actual_hz(38400000, 4.912);
    if (hz != 38400189)
        return -1;
    inc = m2sdr_time_inc_for_refclk(38400000, hz);
    if (inc >= nominal)
        return -1;
    /* The time and the frequency given to the AD9361 agree to the resolution
     * of the increment (1 / 2^24 of 10 ns: 0.006 ppm). */
    ppm_time = ((double)nominal / (double)inc - 1.0) * 1e6;
    ppm_ref  = ((double)hz / 38400000.0 - 1.0) * 1e6;
    if (ppm_time - ppm_ref > 0.004 || ppm_ref - ppm_time > 0.004)
        return -1;

    /* A slow one, on the 40 MHz reference. */
    hz = m2sdr_refclk_actual_hz(40000000, -100.0);
    if (hz != 39996000)
        return -1;
    if (m2sdr_time_inc_for_refclk(40000000, hz) <= nominal)
        return -1;

    /* Other time clocks (ex 8 ns per tick at 125 MHz): the nominal of the board. */
    if (m2sdr_time_inc_for_refclk_nominal(8u << 24, 38400000, 38400000) != (8u << 24))
        return -1;
    if (m2sdr_time_inc_for_refclk_nominal(8u << 24, 0, 38400000) != (8u << 24))
        return -1;
    if (m2sdr_time_inc_for_refclk_nominal(8u << 24, 38400000, m2sdr_refclk_actual_hz(38400000, 4.912)) >= (8u << 24))
        return -1;
    /* No device: the M2SDR nominal. */
    if (m2sdr_get_time_inc_nominal(NULL) != nominal)
        return -1;

    /* The mode is checked with the rest of the config, and off by default. */
    m2sdr_config_init(&cfg);
    if (cfg.refclk_ppm_mode != M2SDR_REFCLK_PPM_MODE_SI5351)
        return -1;
    cfg.refclk_ppm_mode = (enum m2sdr_refclk_ppm_mode)7;
    if (m2sdr_apply_config(NULL, &cfg) != M2SDR_ERR_INVAL)
        return -1;

    return 0;
}

static int test_rx_sample_grid(void)
{
    static const int64_t rates[] = {1920000, 11520000, 23040000, 30720000, 61440000, 122880000};
    struct m2sdr_dev dev;
    unsigned i;

    /* Exact conversions, also far from 0 (10 days of samples). */
    for (i = 0; i < sizeof(rates) / sizeof(rates[0]); i++) {
        int64_t base = rates[i] * 864000;
        for (int64_t k = base; k < base + 5000; k++)
            if (m2sdr_ns_to_samples(m2sdr_samples_to_ns(k, rates[i]), rates[i]) != k)
                return 1;
    }
    if (m2sdr_samples_to_ns(1, 23040000) != 43 || m2sdr_ns_to_samples(1000000000, 30720000) != 30720000)
        return 1;
    if (m2sdr_samples_to_ns(5, 0) != 0 || m2sdr_ns_to_samples(5, -1) != 0)
        return 1;
    if (m2sdr_set_rx_sample_grid(NULL, 30720000, 1) != M2SDR_ERR_INVAL)
        return 1;

    memset(&dev, 0, sizeof(dev));
    if (m2sdr_set_rx_sample_grid(&dev, 30720000, 0) != M2SDR_ERR_RANGE ||
        m2sdr_set_rx_sample_grid(&dev, 30720000, 3) != M2SDR_ERR_RANGE)
        return 1;

    /* Stamps of 2044-word buffers at 30.72 MSPS (2044 sample times in 1T1R, 1022 in 2T2R), with
     * +-15 ns of jitter (as measured on the hardware), with and without a 4 ppb drift of the board
     * time, then a lost buffer. */
    for (int run = 0; run < 4; run++) {
        const int drift = run & 1;
        const unsigned channels = (run & 2) ? 2 : 1;
        const int64_t rate = 30720000;
        const unsigned words = 2044;
        const unsigned n = words / channels;
        uint32_t lfsr = 0xace1u;
        int64_t prev_tick = -1, back = 0, fwd = 0;
        memset(&dev, 0, sizeof(dev));
        if (m2sdr_set_rx_sample_grid(&dev, rate, channels) != M2SDR_ERR_OK)
            return 1;
        for (int64_t b = 0; b < 1800000 * (int64_t)channels; b++) {     /* 120 s */
            double ideal = 1e12 + (double)(b * n) * 1e9 / (double)rate;
            if (drift)
                ideal *= 1.0 + 4e-9;
            lfsr = (lfsr >> 1) ^ (-(lfsr & 1u) & 0xb400u);
            uint64_t hw = (uint64_t)(ideal + (double)(lfsr % 31) - 15.0);
            int64_t tick = m2sdr_ns_to_samples((int64_t)m2sdr_rx_grid_stamp(&dev, hw, words), rate);
            if (prev_tick >= 0) {
                if (tick < prev_tick)
                    back++;
                else if (tick > prev_tick)
                    fwd++;
            }
            prev_tick = tick + n;
        }
        /* No step back ever; with the drift, about one step per 32.55 ns (~14 in 120 s). */
        if (back != 0 || (!drift && fwd != 0) || (drift && (fwd < 12 || fwd > 17)))
            return 1;
        /* A lost buffer re-anchors the grid on the hardware time. */
        {
            uint64_t hw = (uint64_t)m2sdr_samples_to_ns(dev.rx_grid_next + n, rate);
            int64_t tick = m2sdr_ns_to_samples((int64_t)m2sdr_rx_grid_stamp(&dev, hw, words), rate);
            if (tick != prev_tick + (int64_t)n)
                return 1;
        }
    }

    /* Off (rate 0): the raw stamp is returned. */
    memset(&dev, 0, sizeof(dev));
    if (m2sdr_rx_grid_stamp(&dev, 123456789, 2044) != 123456789)
        return 1;
    return 0;
}

/* Timed TX stream on a simulated DMA ring.
 *
 * The samples of the submitted buffers air one after the other, at the end of the previous ones or
 * just after the submit (empty ring). The reader reads a buffer into the TX FIFO of the gateware
 * when there is room, SIM_FIFO_NS before it airs (a little less than the full FIFO the check
 * counts), or at once. The gate holds a stamped buffer until its time and drops it when it would
 * air after it, zeros in its place. A buffer asked for after the reader passed the last one written reports an
 * underflow, as the ring does. Each sample holds its index in the application's stream (+1, 0 =
 * zeros): the air time of every buffer is checked against the time the application wanted for its
 * samples. */
#define SIM_RATE    20440000                                /* a buffer lasts exactly 100 us */
#define SIM_WORDS   2044                                    /* words per DMA buffer */
#define SIM_BUF_NS  ((int64_t)SIM_WORDS * 1000000000LL / SIM_RATE)
#define SIM_FIFO_NS ((int64_t)(65536 / 4) * 1000000000LL / SIM_RATE - SIM_BUF_NS)
#define SIM_LAT_NS  20000                                   /* empty ring: submit to air */
#define SIM_BUFS    16384

struct sim_tx {
    int64_t now;                /* board time */
    int64_t air_end;            /* the samples submitted have aired at this time */
    int64_t shift_at, shift_ns; /* reader stall: at that time, the samples queued air shift_ns later */
    uint32_t ring[8][SIM_WORDS];
    unsigned ring_pos;
    int64_t t0;                 /* wanted time of sample 0 of the application */
    int64_t read_start[SIM_BUFS]; /* read times of the buffers submitted */
    unsigned nsubmit;
    unsigned stamps, drops;
    int64_t max_err;            /* air time error of the samples (ns), max over the check window */
    int64_t check_from;         /* errors counted for the buffers airing after this time */
};

static struct sim_tx sim;

/* The stamped buffer 'sim_delay_stamp' (1 = first) reaches the gate 'sim_delay_ns' later. */
static unsigned sim_delay_stamp;
static int64_t  sim_delay_ns;
/* The stamped buffer 'sim_lose_stamp' goes in a slot the reader has passed: it does not air. */
static unsigned sim_lose_stamp;

static int sim_get_buffer(struct m2sdr_dev *dev, void **buffer, unsigned *words, unsigned timeout_ms)
{
    (void)dev; (void)timeout_ms;
    if (sim.nsubmit && sim.read_start[sim.nsubmit - 1] + SIM_BUF_NS < sim.now) {
        sim.read_start[sim.nsubmit - 1] = sim.now; /* the fill resumes ahead of the reader */
        return M2SDR_ERR_UNDERFLOW;
    }
    *buffer = sim.ring[sim.ring_pos++ % 8];
    *words  = SIM_WORDS;
    return M2SDR_ERR_OK;
}

static int sim_submit_buffer(struct m2sdr_dev *dev, void *buffer, unsigned words, struct m2sdr_metadata *meta)
{
    const uint32_t *w = (const uint32_t *)buffer;
    (void)dev; (void)words;
    if (sim.shift_ns && sim.now >= sim.shift_at) {
        if (sim.air_end > sim.now)
            sim.air_end += sim.shift_ns;
        sim.shift_ns = 0;
    }
    const int timed = meta && (meta->flags & M2SDR_META_FLAG_HAS_TIME);
    if (timed && ++sim.stamps == sim_delay_stamp)
        sim.now += sim_delay_ns;
    if (timed && sim.stamps == sim_lose_stamp)
        return M2SDR_ERR_OK;
    int64_t air = sim.air_end > sim.now + SIM_LAT_NS ? sim.air_end : sim.now + SIM_LAT_NS;
    int dropped = 0;
    if (timed) {
        if ((int64_t)meta->timestamp < air) {
            sim.drops++;     /* late at the gate: dropped, zeros in its place */
            dropped = 1;
        } else {
            air = (int64_t)meta->timestamp;
        }
    }
    sim.air_end = air + SIM_BUF_NS;
    if (sim.nsubmit < SIM_BUFS)
        sim.read_start[sim.nsubmit++] = air - SIM_FIFO_NS > sim.now ? air - SIM_FIFO_NS : sim.now;
    for (unsigned i = 0; i < SIM_WORDS && !dropped; i++) {
        if (!w[i])
            continue;
        const int64_t want = sim.t0 + m2sdr_samples_to_ns((int64_t)w[i] - 1, SIM_RATE);
        const int64_t err  = air + m2sdr_samples_to_ns(i, SIM_RATE) - want;
        if (air >= sim.check_from && (err > sim.max_err || -err > sim.max_err))
            sim.max_err = err < 0 ? -err : err;
        break;
    }
    return M2SDR_ERR_OK;
}

static int sim_pending_buffers(struct m2sdr_dev *dev, int64_t *pending)
{
    (void)dev;
    *pending = 0;
    for (unsigned i = sim.nsubmit; i > 0 && sim.read_start[i - 1] > sim.now; i--)
        (*pending)++;
    return M2SDR_ERR_OK;
}

static int sim_board_time(struct m2sdr_dev *dev, int64_t *time_ns)
{
    (void)dev;
    *time_ns = sim.now;
    return M2SDR_ERR_OK;
}

static int sim_gate_drops(struct m2sdr_dev *dev, uint32_t *count)
{
    (void)dev;
    *count = sim.drops;
    return M2SDR_ERR_OK;
}

static int sim_slot_at_risk(struct m2sdr_dev *dev)
{
    (void)dev;
    return sim.stamps + 1 == sim_lose_stamp;
}

static const struct m2sdr_tx_timed_ops sim_ops = {
    sim_get_buffer, sim_submit_buffer, sim_pending_buffers, sim_board_time, sim_gate_drops,
    sim_slot_at_risk,
};

struct sim_app {
    uint32_t next;          /* index of the first sample of the write */
};

static void sim_fill(void *ctx, void *dst, unsigned offset, unsigned count)
{
    struct sim_app *a = (struct sim_app *)ctx;
    uint32_t *w = (uint32_t *)dst;
    for (unsigned i = 0; i < count; i++)
        w[i] = a->next + offset + i + 1;
}

static int sim_start(struct m2sdr_dev *dev, int strict)
{
    struct m2sdr_tx_timed_params p;
    memset(&sim, 0, sizeof(sim));
    sim.now = 1000000000;
    sim.t0  = sim.now + 10000000;
    m2sdr_tx_timed_params_init(&p);
    p.sample_rate = SIM_RATE;
    p.channels    = 1;
    p.strict      = strict;
    return m2sdr_tx_timed_start_ops(dev, &p, &sim_ops, 4, SIM_WORDS) != M2SDR_ERR_OK;
}

/* The application writes 1 ms blocks, each with its time, 'lead' ahead of it. Block 'stall_at' is
 * written 'stall_ns' later (a stall of the host), the next ones as soon as possible. At
 * 'shift_at_ms' the reader stalls 'shift_ns'. The errors are checked over the last 100 ms. */
static int sim_run(struct m2sdr_dev *dev, int strict, int blocks, int64_t lead, int stall_at, int64_t stall_ns,
                   int64_t shift_at_ms, int64_t shift_ns, struct m2sdr_tx_timed_stats *st)
{
    struct sim_app app = { 0 };
    const unsigned block = SIM_RATE / 1000;

    if (sim_start(dev, strict))
        return 1;
    sim.shift_at   = shift_at_ms ? sim.t0 + shift_at_ms * 1000000 : 0;
    sim.shift_ns   = shift_ns;
    sim.check_from = sim.t0 + (int64_t)(blocks - 100) * 1000000;
    for (int k = 0; k < blocks; k++) {
        const int64_t t_k = sim.t0 + m2sdr_samples_to_ns((int64_t)k * block, SIM_RATE);
        const int64_t at  = t_k - lead + (k == stall_at ? stall_ns : 0);
        unsigned done = 0;
        if (at > sim.now)
            sim.now = at;
        while (done < block) {
            struct m2sdr_metadata meta = { 0, M2SDR_META_FLAG_HAS_TIME };
            meta.timestamp = (uint64_t)(t_k + m2sdr_samples_to_ns(done, SIM_RATE));
            app.next = (uint32_t)(k * block + done);
            int rc = m2sdr_tx_timed_write_fn(dev, sim_fill, &app, block - done, &meta, 0);
            if (rc == M2SDR_ERR_UNDERFLOW)
                continue;
            if (rc <= 0)
                return 1;
            done += (unsigned)rc;
        }
    }
    return m2sdr_tx_timed_get_stats(dev, st) != M2SDR_ERR_OK;
}

static int test_tx_timed(void)
{
    struct m2sdr_dev dev;
    struct m2sdr_tx_timed_stats st;

    memset(&dev, 0, sizeof(dev));
    if (m2sdr_tx_timed_write(&dev, "", 0, NULL, 0) != M2SDR_ERR_STATE)
        return 1;

    /* On time, both modes: every sample at its time, no underflow. Without strict timing, one
     * stamp only (the first buffer). With it, calibrated on an early stamp held by the gate. */
    for (int strict = 0; strict < 2; strict++) {
        if (sim_run(&dev, strict, 1000, 3000000, -1, 0, 0, 0, &st))
            return 1;
        if (sim.max_err > 2 || sim.drops != 0 || st.underflows != 0 || st.checks == 0)
            return 1;
        if (!strict && (sim.stamps != 1 || st.catchups != 0 || st.time_errors != 0 || !st.ref_valid))
            return 1;
        if (strict && (!st.ref_valid || st.ref_ns > 0 || st.ref_ns < -SIM_BUF_NS))
            return 1;
    }

    /* The reader stalls 600 us (as when the continuation buffers reach the gate late): the samples
     * air late, the gate does not see it. The check catches up to slightly early and stamps the
     * stream again: back on time. */
    for (int strict = 0; strict < 2; strict++) {
        if (sim_run(&dev, strict, 1000, 3000000, -1, 0, 400, 600000, &st))
            return 1;
        if (sim.max_err > 2 || st.catchups < 1 || st.restamps < 1 || sim.drops != 0)
            return 1;
    }
    /* Strict timing also corrects a smaller lateness that persists (200 us); without it, that is
     * within the tolerance. */
    if (sim_run(&dev, 1, 1000, 3000000, -1, 0, 400, 200000, &st))
        return 1;
    if (sim.max_err > 2 || st.catchups < 1)
        return 1;
    if (sim_run(&dev, 0, 1000, 3000000, -1, 0, 400, 200000, &st))
        return 1;
    if (sim.max_err < 199998 || sim.max_err > 200002 || st.catchups != 0)
        return 1;

    /* The application stalls 4 ms: the ring runs dry (underflow), the writes past their time are
     * dropped, and the stream starts again on time with the first write ahead of its time. */
    if (sim_run(&dev, 0, 1000, 3000000, 300, 4000000, 0, 0, &st))
        return 1;
    if (st.underflows != 1 || st.time_errors == 0 || st.dropped_samples == 0 || sim.max_err > 2)
        return 1;

    /* The stamp of a burst reaches the gate late (the host preempted between the write and the DMA):
     * the gate drops it and the samples behind it air late, by less than the tolerance. Caught up,
     * and the reference is the one of an on-time stream: at the start (no reference yet), then
     * after an underflow. */
    for (int at_start = 0; at_start < 2; at_start++) {
        int64_t ref_ns;
        if (sim_run(&dev, 0, 1000, 3000000, -1, 0, 0, 0, &st) || !st.ref_valid)
            return 1;
        ref_ns = st.ref_ns;
        sim_delay_stamp = at_start ? 1 : 2;
        sim_delay_ns    = at_start ? 13200000 : 3200000;
        int rc = sim_run(&dev, 0, 1000, 3000000, at_start ? -1 : 300, 4000000, 0, 0, &st);
        sim_delay_stamp = 0;
        if (rc || sim.drops != 1 || st.missed_stamps != 1 || st.catchups != 1 || sim.max_err > 2)
            return 1;
        if (!st.ref_valid || st.ref_ns - ref_ns > SIM_BUF_NS || ref_ns - st.ref_ns > SIM_BUF_NS)
            return 1;
    }

    /* The new stamp of that catch-up is lost: no drop at the gate, the stream airs early. Stamped
     * again. */
    sim_delay_stamp = 2;
    sim_delay_ns    = 3200000;
    sim_lose_stamp  = 3;
    {
        int rc = sim_run(&dev, 0, 1000, 3000000, 300, 4000000, 0, 0, &st);
        sim_delay_stamp = sim_lose_stamp = 0;
        if (rc || sim.drops != 1 || st.missed_stamps != 1 || st.restamps != 2 || sim.max_err > 2)
            return 1;
    }

    /* Overlap (a terminal moving its timing advance 20 samples earlier) and gap (100 samples) in a
     * burst: still one stamp, the samples at their times. */
    {
        struct sim_app app = { 0 };
        struct m2sdr_metadata meta = { 0, M2SDR_META_FLAG_HAS_TIME };
        struct m2sdr_metadata end  = { 0, M2SDR_META_FLAG_END_BURST };
        static const int64_t starts[] = {0, 1000, 1980, 3080};   /* sample index of each write */
        if (sim_start(&dev, 0))
            return 1;
        for (int k = 0; k < 4; k++) {
            meta.timestamp = (uint64_t)(sim.t0 + m2sdr_samples_to_ns(starts[k], SIM_RATE));
            meta.flags = M2SDR_META_FLAG_HAS_TIME | (k == 3 ? M2SDR_META_FLAG_END_BURST : 0);
            app.next = (uint32_t)starts[k];
            if (m2sdr_tx_timed_write_fn(&dev, sim_fill, &app, 1000, &meta, 0) != 1000)
                return 1;
        }
        if (sim.stamps != 1 || sim.max_err > 2 || sim.nsubmit != 2)
            return 1;
        /* After the end of the burst, a timed write starts a new stamped burst; one too close to
         * its time (less than two buffers ahead) is dropped. */
        meta.flags = M2SDR_META_FLAG_HAS_TIME;
        meta.timestamp = (uint64_t)(sim.now + 100000);
        if (m2sdr_tx_timed_write_fn(&dev, sim_fill, &app, 100, &meta, 0) != 100 ||
            m2sdr_tx_timed_get_stats(&dev, &st) != M2SDR_ERR_OK || st.time_errors != 1)
            return 1;
        app.next = 20000;
        meta.timestamp = (uint64_t)(sim.t0 + m2sdr_samples_to_ns(20000, SIM_RATE));
        if (m2sdr_tx_timed_write_fn(&dev, sim_fill, &app, 100, &meta, 0) != 100 ||
            m2sdr_tx_timed_write_fn(&dev, NULL, NULL, 0, &end, 0) != 0)
            return 1;
        if (sim.stamps != 2 || sim.max_err > 2 || sim.nsubmit != 3)
            return 1;
    }

    /* m2sdr_tx_timed_write(): the samples are copied as they are. */
    {
        uint32_t samples[3000];
        struct m2sdr_metadata meta = { 0, M2SDR_META_FLAG_HAS_TIME | M2SDR_META_FLAG_END_BURST };
        if (sim_start(&dev, 0))
            return 1;
        for (unsigned i = 0; i < 3000; i++)
            samples[i] = i + 1;
        meta.timestamp = (uint64_t)sim.t0;
        if (m2sdr_tx_timed_write(&dev, samples, 3000, &meta, 0) != 3000 ||
            sim.nsubmit != 2 || sim.max_err > 2 || sim.ring[1][3000 - SIM_WORDS - 1] != 3000 ||
            sim.ring[1][3000 - SIM_WORDS] != 0)
            return 1;
    }
    return 0;
}

static int test_identifier_git_revision(void)
{
    char rev[64];
    char small[8];

    if (m2sdr_cli_identifier_git_revision(
            "LiteX-M2SDR SoC / m2 variant / git 0b20cce0123456789abcdef0123456789abcdef0-dirty / built on 2026-11-17 10:00:00",
            rev, sizeof(rev)) != 0 ||
        strcmp(rev, "0b20cce0123456789abcdef0123456789abcdef0-dirty") != 0)
        return -1;
    if (m2sdr_cli_identifier_git_revision("LiteX-M2SDR SoC / m2 variant / git unknown / built on 2026", rev, sizeof(rev)) != 0 ||
        strcmp(rev, "unknown") != 0)
        return -1;
    /* Bitstreams built before the revision was stored. */
    if (m2sdr_cli_identifier_git_revision("LiteX-M2SDR SoC / m2 variant / built on 2026-11-14 09:24:21", rev, sizeof(rev)) != -1)
        return -1;
    if (m2sdr_cli_identifier_git_revision("x / git  / built on", rev, sizeof(rev)) != -1)
        return -1;
    if (m2sdr_cli_identifier_git_revision("x / git 0123456789 / built on", small, sizeof(small)) != -1)
        return -1;
    if (m2sdr_cli_identifier_git_revision(NULL, rev, sizeof(rev)) != -1)
        return -1;
    return 0;
}

int main(void)
{
    if (test_identifier_git_revision() != 0) {
        fprintf(stderr, "test_identifier_git_revision failed\n");
        return 1;
    }
    if (test_tx_timed() != 0) {
        fprintf(stderr, "test_tx_timed failed\n");
        return 1;
    }
    if (test_reg_batch() != 0) {
        fprintf(stderr, "test_reg_batch failed\n");
        return 1;
    }
#ifdef USE_LITEUSB
    if (test_liteusb_links() != 0) {
        fprintf(stderr, "test_liteusb_links failed\n");
        return 1;
    }
#endif
    if (test_rx_sample_grid() != 0) {
        fprintf(stderr, "test_rx_sample_grid failed\n");
        return 1;
    }
    if (test_refclk_ppm_rfic_helpers() != 0) {
        fprintf(stderr, "test_refclk_ppm_rfic_helpers failed\n");
        return 1;
    }
    if (test_parse_identifier_invalid_ports() != 0) {
        fprintf(stderr, "test_parse_identifier_invalid_ports failed\n");
        return 1;
    }
    if (test_parse_identifier_forms() != 0) {
        fprintf(stderr, "test_parse_identifier_forms failed\n");
        return 1;
    }
    if (test_cli_device_selection() != 0) {
        fprintf(stderr, "test_cli_device_selection failed\n");
        return 1;
    }
    if (test_discovery_targets() != 0) {
        fprintf(stderr, "test_discovery_targets failed\n");
        return 1;
    }
    if (test_cli_numeric_parser() != 0) {
        fprintf(stderr, "test_cli_numeric_parser failed\n");
        return 1;
    }
    if (test_cli_format_parser() != 0) {
        fprintf(stderr, "test_cli_format_parser failed\n");
        return 1;
    }
    if (test_rx_gain_mode_helpers() != 0) {
        fprintf(stderr, "test_rx_gain_mode_helpers failed\n");
        return 1;
    }
    if (test_format_size_helpers() != 0) {
        fprintf(stderr, "test_format_size_helpers failed\n");
        return 1;
    }
    if (test_sample_format_oversampling_validation() != 0) {
        fprintf(stderr, "test_sample_format_oversampling_validation failed\n");
        return 1;
    }
    if (test_dma_header_helper() != 0) {
        fprintf(stderr, "test_dma_header_helper failed\n");
        return 1;
    }
    if (test_stream_direction_validation() != 0) {
        fprintf(stderr, "test_stream_direction_validation failed\n");
        return 1;
    }
    if (test_stream_config_size_validation() != 0) {
        fprintf(stderr, "test_stream_config_size_validation failed\n");
        return 1;
    }
    if (test_stream_stats_validation() != 0) {
        fprintf(stderr, "test_stream_stats_validation failed\n");
        return 1;
    }
    if (test_rf_range_validation() != 0) {
        fprintf(stderr, "test_rf_range_validation failed\n");
        return 1;
    }
    if (test_apply_config_if_needed_validation() != 0) {
        fprintf(stderr, "test_apply_config_if_needed_validation failed\n");
        return 1;
    }
    if (test_transport_helpers() != 0) {
        fprintf(stderr, "test_transport_helpers failed\n");
        return 1;
    }
    if (test_tx_header_transport_validation() != 0) {
        fprintf(stderr, "test_tx_header_transport_validation failed\n");
        return 1;
    }

    printf("test_libm2sdr: ok\n");
    return 0;
}
