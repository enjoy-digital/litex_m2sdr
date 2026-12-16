/*
 * SoapySDR driver for the LiteX M2SDR.
 *
 * Copyright (c) 2021-2026 Enjoy Digital.
 * SPDX-License-Identifier: Apache-2.0
 * http://www.apache.org/licenses/LICENSE-2.0
 */

#include <unistd.h>
#include <memory>
#include <stdint.h>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <stdexcept>
#include <map>
#include <unordered_map>
#include <algorithm>
#include <cctype>
#include <cmath>
#include <inttypes.h>
#include <time.h>

#include "ad9361/platform.h"
#include "ad9361/ad9361.h"
#include "ad9361/ad9361_api.h"
#include "ad9361/ad9361.h"

#include "libm2sdr/m2sdr_config.h"

extern "C" {
#include "m2sdr_ad9361_spi.h"
#include "m2sdr_si5351_i2c.h"
#include "m2sdr_cal.h"
}

#include "LiteXM2SDRDevice.hpp"

#include <SoapySDR/Registry.hpp>
#include <SoapySDR/Logger.hpp>
#include <SoapySDR/Types.hpp>

/***************************************************************************************************
 *                                    AD9361
 **************************************************************************************************/

/* Channel-layout switching is shared with m2sdr_rf through
 * m2sdr_set_channel_mode()/m2sdr_rf_store_init_param(); the remaining
 * duplication with m2sdr_apply_config() is the bring-up sequence below
 * (SI5351 setup, AD9361 init-parameter configuration, FIR tables). */

/* AD9361 SPI */

bool litexM2SDRDeviceIsIdentifier(const std::string &device);

namespace {
/* Several devices can be open on one board in a process: SigDigger (suscan) opens one to
 * list what the board can do, and another one to receive, at the same time. They are
 * opened and closed one after the other, the RFIC is initialised by the first and powered
 * down by the last, and their SPI transfers do not interleave. */
std::mutex board_mutex;
std::map<std::string, unsigned> board_users;
std::mutex spi_transfer_mutex;

std::mutex spi_map_mutex;
std::unordered_map<uint8_t, litex_m2sdr_device_desc_t> spi_fd_map;
uint8_t spi_next_id = 0;
litex_m2sdr_device_desc_t spi_last_fd = FD_INIT;
bool spi_warned_fallback = false;

static bool soapy_handle_is_fd(void *conn)
{
    intptr_t value = (intptr_t)conn;

    return value >= 0 && value < 1048576;
}

uint8_t spi_register_fd(litex_m2sdr_device_desc_t fd)
{
    std::lock_guard<std::mutex> lock(spi_map_mutex);
    uint8_t id = spi_next_id;
    for (uint16_t i = 0; i < 256; i++) {
        if (spi_fd_map.find(id) == spi_fd_map.end()) {
            spi_next_id = static_cast<uint8_t>(id + 1);
            spi_fd_map[id] = fd;
            spi_last_fd = fd;
            return id;
        }
        id = static_cast<uint8_t>(id + 1);
    }
    throw std::runtime_error("spi_register_fd(): no free SPI ids available");
}

void spi_unregister_fd(uint8_t id)
{
    std::lock_guard<std::mutex> lock(spi_map_mutex);
    spi_fd_map.erase(id);
    if (spi_fd_map.empty()) {
        spi_last_fd = FD_INIT;
    } else {
        spi_last_fd = spi_fd_map.begin()->second;
    }
}

litex_m2sdr_device_desc_t spi_get_fd(const struct spi_device *spi)
{
    std::lock_guard<std::mutex> lock(spi_map_mutex);
    auto it = spi_fd_map.find(spi->id_no);
    if (it == spi_fd_map.end()) {
        if (spi_last_fd) {
            if (!spi_warned_fallback) {
                spi_warned_fallback = true;
                fprintf(stderr,
                        "spi_write_then_read(): SPI id %u not found, using last registered fd\n",
                        (unsigned)spi->id_no);
            }
            return spi_last_fd;
        }
        return FD_INIT;
    }
    return it->second;
}

enum m2sdr_rx_gain_mode parse_agc_mode(const std::string &mode)
{
    if (mode == "slow" || mode == "slowattack")
        return M2SDR_RX_GAIN_MODE_SLOW_ATTACK_AGC;
    if (mode == "fast" || mode == "fastattack")
        return M2SDR_RX_GAIN_MODE_FAST_ATTACK_AGC;
    if (mode == "hybrid")
        return M2SDR_RX_GAIN_MODE_HYBRID_AGC;
    if (mode == "manual" || mode == "mgc")
        return M2SDR_RX_GAIN_MODE_MANUAL;
    throw std::runtime_error("Invalid rx_agc_mode: " + mode);
}

bool parse_bool_arg(const std::string &value)
{
    if (value == "1" || value == "true" || value == "yes" ||
        value == "on" || value == "enable" || value == "enabled")
        return true;
    if (value == "0" || value == "false" || value == "no" ||
        value == "off" || value == "disable" || value == "disabled")
        return false;
    throw std::runtime_error("Invalid boolean argument: " + value);
}

double auto_bandwidth_from_sample_rate(double sample_rate)
{
    return std::min(std::max(sample_rate, 0.2e6), 56.0e6);
}

bool antenna_allowed(const std::vector<std::string> &ants, const std::string &name)
{
    if (ants.empty())
        return true;
    return std::find(ants.begin(), ants.end(), name) != ants.end();
}

bool has_eth_ptp_support(struct m2sdr_dev *dev)
{
    struct m2sdr_capabilities caps;

    if (!dev)
        return false;
    if (m2sdr_get_capabilities(dev, &caps) != 0)
        return false;

    return (caps.features & M2SDR_FEATURE_ETH_PTP_MASK) != 0;
}

/* Normalize the accepted clock source names onto internal/external/fpga. */
static std::string canonical_clock_source(const std::string &source)
{
    if (source == "internal" || source == "external")
        return source;
    if (source == "fpga" || source == "si5351c-fpga" ||
        source == "si5351c_fpga" || source == "pll")
        return "fpga";
    throw std::runtime_error("Unsupported clock_source '" + source +
                             "' (supported: internal, external, fpga)");
}

std::string ptp_state_to_string(uint8_t state)
{
    switch (state) {
    case 0: return "manual";
    case 1: return "acquire";
    case 2: return "locked";
    case 3: return "holdover";
    default: return "unknown";
    }
}

std::string ptp_ipv4_to_string(uint32_t ip)
{
    char buf[32];

    std::snprintf(buf, sizeof(buf), "%u.%u.%u.%u",
                  (ip >> 24) & 0xffu,
                  (ip >> 16) & 0xffu,
                  (ip >>  8) & 0xffu,
                  (ip >>  0) & 0xffu);
    return std::string(buf);
}

struct PCIeCapability {
    bool known = false;
    unsigned gen = 0;
    unsigned lanes = 0;
};

unsigned decode_pcie_gen(uint32_t pcie_config)
{
#if defined(CSR_CAPABILITY_PCIE_CONFIG_SPEED_OFFSET) && defined(CSR_CAPABILITY_PCIE_CONFIG_SPEED_SIZE)
    const uint32_t speed =
        (pcie_config >> CSR_CAPABILITY_PCIE_CONFIG_SPEED_OFFSET) &
        ((1u << CSR_CAPABILITY_PCIE_CONFIG_SPEED_SIZE) - 1u);

    switch (speed) {
    case 0: return 1;
    case 1: return 2;
    case 2: return 3;
    case 3: return 4;
    default: return 0;
    }
#else
    (void)pcie_config;
    return 0;
#endif
}

unsigned decode_pcie_lanes(uint32_t pcie_config)
{
#if defined(CSR_CAPABILITY_PCIE_CONFIG_LANES_OFFSET) && defined(CSR_CAPABILITY_PCIE_CONFIG_LANES_SIZE)
    const uint32_t lanes =
        (pcie_config >> CSR_CAPABILITY_PCIE_CONFIG_LANES_OFFSET) &
        ((1u << CSR_CAPABILITY_PCIE_CONFIG_LANES_SIZE) - 1u);

    switch (lanes) {
    case 0: return 1;
    case 1: return 2;
    case 2: return 4;
    case 3: return 8;
    default: return 0;
    }
#else
    (void)pcie_config;
    return 0;
#endif
}

PCIeCapability get_pcie_capability(struct m2sdr_dev *dev)
{
    PCIeCapability capability;
    struct m2sdr_capabilities caps;

    if (!dev)
        return capability;
    if (m2sdr_get_capabilities(dev, &caps) != M2SDR_ERR_OK)
        return capability;
    if (M2SDR_FEATURE_PCIE && (caps.features & M2SDR_FEATURE_PCIE) == 0)
        return capability;

    capability.gen = decode_pcie_gen(caps.pcie_config);
    capability.lanes = decode_pcie_lanes(caps.pcie_config);
    capability.known = capability.gen != 0 && capability.lanes != 0;
    return capability;
}

std::string pcie_capability_to_string(const PCIeCapability &capability)
{
    if (!capability.known)
        return "unknown PCIe capability";
    return "PCIe Gen" + std::to_string(capability.gen) +
           " x" + std::to_string(capability.lanes);
}

std::string ptp_port_identity_to_string(const struct m2sdr_ptp_port_identity &port)
{
    char buf[64];

    if ((port.clock_id == 0) && (port.port_number == 0))
        return "n/a";

    std::snprintf(buf, sizeof(buf), "%016" PRIx64 ":%u",
                  port.clock_id,
                  static_cast<unsigned>(port.port_number));
    return std::string(buf);
}

void fir_set_64_taps(int16_t *dst, const int16_t *src)
{
    std::memset(dst, 0, 128 * sizeof(int16_t));
    std::memcpy(dst, src, 64 * sizeof(int16_t));
}

AD9361_RXFIRConfig make_rx_fir_from_64(const int16_t *taps)
{
    AD9361_RXFIRConfig cfg = rx_fir_config;
    cfg.rx      = 3;
    cfg.rx_gain = -6;
    cfg.rx_dec  = 1;
    fir_set_64_taps(cfg.rx_coef, taps);
    cfg.rx_coef_size = 64;
    return cfg;
}

AD9361_TXFIRConfig make_tx_fir_from_64(const int16_t *taps, int tx_gain_db = -6)
{
    AD9361_TXFIRConfig cfg = tx_fir_config;
    cfg.tx      = 3;
    cfg.tx_gain = tx_gain_db;
    cfg.tx_int  = 1;
    fir_set_64_taps(cfg.tx_coef, taps);
    cfg.tx_coef_size = 64;
    return cfg;
}

AD9361_RXFIRConfig make_rx_fir_bypass()
{
    AD9361_RXFIRConfig cfg = rx_fir_config;
    cfg.rx      = 3;
    cfg.rx_gain = -6;
    cfg.rx_dec  = 1;
    std::memset(cfg.rx_coef, 0, sizeof(cfg.rx_coef));
    cfg.rx_coef[0] = 32767;
    cfg.rx_coef_size = 64;
    return cfg;
}

AD9361_TXFIRConfig make_tx_fir_bypass()
{
    AD9361_TXFIRConfig cfg = tx_fir_config;
    cfg.tx      = 3;
    cfg.tx_gain = 0;
    cfg.tx_int  = 1;
    std::memset(cfg.tx_coef, 0, sizeof(cfg.tx_coef));
    cfg.tx_coef[0] = 32767;
    cfg.tx_coef_size = 64;
    return cfg;
}

/* Experimental 1x FIR candidates for the 122.88 MSPS oversampling mode.
 * These widen the FIR passband versus the legacy BladeRF-derived RX filter.
 * They are symmetric 64-tap LPFs and should be treated as A/B test profiles. */
static const int16_t fir_1x_wide_taps[64] = {
     -65,     15,    109,    -15,   -166,      9,    240,      4,
    -331,    -30,    442,     72,   -577,   -135,    739,    228,
    -934,   -359,   1173,    544,  -1473,   -811,   1867,   1208,
   -2425,  -1847,   3323,   3033,  -5141,  -6052,  11568,  32767,
   32767,  11568,  -6052,  -5141,   3033,   3323,  -1847,  -2425,
    1208,   1867,   -811,  -1473,    544,   1173,   -359,   -934,
     228,    739,   -135,   -577,     72,    442,    -30,   -331,
       4,    240,      9,   -166,    -15,    109,     15,    -65,
};

bool select_ad9361_fir_profile_1x(const std::string &name,
                                  AD9361_RXFIRConfig &rx_cfg,
                                  AD9361_TXFIRConfig &tx_cfg,
                                  std::string &canonical_name)
{
    if (name.empty() || name == "legacy") {
        rx_cfg = rx_fir_config;
        tx_cfg = tx_fir_config;
        canonical_name = "legacy";
        return true;
    }
    if (name == "bypass") {
        rx_cfg = make_rx_fir_bypass();
        tx_cfg = make_tx_fir_bypass();
        canonical_name = "bypass";
        return true;
    }
    if (name == "match") {
        rx_cfg = rx_fir_config;
        tx_cfg = make_tx_fir_from_64(rx_fir_config.rx_coef, -6);
        canonical_name = "match";
        return true;
    }
    if (name == "wide") {
        rx_cfg = make_rx_fir_from_64(fir_1x_wide_taps);
        tx_cfg = make_tx_fir_from_64(fir_1x_wide_taps, -6);
        canonical_name = "wide";
        return true;
    }
    return false;
}

constexpr unsigned SOAPY_LITEETH_RF_OP_TIMEOUT_MS = 5000;
thread_local uint64_t soapy_rf_op_deadline_us = 0;
thread_local bool soapy_rf_op_timed_out = false;
thread_local unsigned soapy_rf_op_depth = 0;

uint64_t monotonic_time_us()
{
    struct timespec ts;

    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0)
        return 0;

    return static_cast<uint64_t>(ts.tv_sec) * 1000000u +
           static_cast<uint64_t>(ts.tv_nsec) / 1000u;
}

class LiteEthRfOpTimeout {
public:
    explicit LiteEthRfOpTimeout(
        const char *operation,
        unsigned timeout_ms = SOAPY_LITEETH_RF_OP_TIMEOUT_MS) :
        _operation(operation),
        _timeout_ms(timeout_ms),
        _owner(soapy_rf_op_depth == 0)
    {
        soapy_rf_op_depth++;

        if (_owner) {
            uint64_t now = monotonic_time_us();

            soapy_rf_op_timed_out = false;
            soapy_rf_op_deadline_us = now ?
                now + static_cast<uint64_t>(_timeout_ms) * 1000u : 0;
        }
    }

    ~LiteEthRfOpTimeout()
    {
        if (soapy_rf_op_depth)
            soapy_rf_op_depth--;

        if (_owner)
            soapy_rf_op_deadline_us = 0;
    }

    void throw_if_timed_out() const
    {
        if (soapy_rf_op_timed_out) {
            throw std::runtime_error(std::string(_operation) + " timed out after " +
                std::to_string(_timeout_ms) + " ms");
        }
    }

private:
    const char *_operation;
    unsigned _timeout_ms;
    bool _owner;
};

bool soapy_rf_op_timeout_expired()
{
    uint64_t now;

    if (!soapy_rf_op_deadline_us)
        return false;

    now = monotonic_time_us();
    return now && now >= soapy_rf_op_deadline_us;
}

thread_local bool soapy_rf_spi_failure = false;

/* Ends the m2sdr_*() call the failed transfer was issued in, if any: the AD9361 driver would
 * otherwise compute on with what the transfer left behind. Only m2sdr_*() calls arm an abort
 * point: a failed transfer in a direct ad9361_*() call made here returns into the driver as
 * before. May longjmp(): call it with no C++ object alive in the calling frame. */
void soapy_rf_spi_failed()
{
    soapy_rf_spi_failure = true;
    m2sdr_rf_spi_failed();
}

bool isDecimalIndex(const std::string &value)
{
    if (value.empty())
        return false;
    for (char c : value) {
        if (!std::isdigit(static_cast<unsigned char>(c)))
            return false;
    }
    return true;
}

std::string makeEthernetDeviceIdentifier(const SoapySDR::Kwargs &args)
{
    std::string target = args.at("eth_ip");
    std::string port = "1234";

    if (args.count("eth_port") != 0)
        port = args.at("eth_port");
    else if (args.count("port") != 0)
        port = args.at("port");

    if (target.rfind("eth:", 0) == 0)
        return target;
    if (target.find(':') != std::string::npos)
        return "eth:" + target;
    return "eth:" + target + ":" + port;
}

std::string makeDeviceIdentifier(const SoapySDR::Kwargs &args,
                                 std::string &path,
                                 std::string &eth_ip)
{
    std::string candidate;
    struct m2sdr_device_addr addr;

    if (args.count("dev_id") != 0) {
        candidate = args.at("dev_id");
    } else if (args.count("device") != 0 && litexM2SDRDeviceIsIdentifier(args.at("device"))) {
        const std::string device = args.at("device");

        if (isDecimalIndex(device))
            candidate = "/dev/m2sdr" + device;
        else
            candidate = device;
    } else if (args.count("eth_ip") != 0) {
        candidate = makeEthernetDeviceIdentifier(args);
    } else if (args.count("usb") != 0) {
        candidate = "usb:" + args.at("usb");
    } else if (args.count("path") != 0) {
        candidate = "pcie:" + args.at("path");
    }

    int rc = m2sdr_resolve_device_identifier(
        candidate.empty() ? nullptr : candidate.c_str(), &addr);
    if (rc != M2SDR_ERR_OK)
        throw std::runtime_error("Invalid M2SDR device identifier: " + candidate);

    if (addr.transport == M2SDR_TRANSPORT_KIND_LITEPCIE || addr.transport == M2SDR_TRANSPORT_KIND_LITEUSB)
        path = addr.path;
    else if (addr.transport == M2SDR_TRANSPORT_KIND_LITEETH) {
        eth_ip = addr.ip;
        path = addr.ip;
    }

    return addr.identifier;
}
} // namespace

//#define AD9361_SPI_WRITE_DEBUG
//#define AD9361_SPI_READ_DEBUG

/* One AD9361 SPI transfer, under the transfer lock. Returns a negative errno on a failed
 * transfer: the caller reports it once the lock is released. */
static int spi_transfer_locked(struct spi_device *spi,
                               const unsigned char *txbuf, unsigned n_tx,
                               unsigned char *rxbuf, unsigned n_rx)
{
    std::lock_guard<std::mutex> transfer_lock(spi_transfer_mutex);
    litex_m2sdr_device_desc_t fd = spi_get_fd(spi);
    if (!fd) {
        fprintf(stderr, "spi_write_then_read(): invalid SPI device\n");
        return -ENODEV;
    }
    void *conn = fd;
    if (!soapy_handle_is_fd(conn) && soapy_rf_op_timeout_expired()) {
        if (!soapy_rf_op_timed_out) {
            SoapySDR::logf(SOAPY_SDR_ERROR,
                "AD9361 SPI transaction aborted after %u ms RF operation timeout",
                SOAPY_LITEETH_RF_OP_TIMEOUT_MS);
        }
        soapy_rf_op_timed_out = true;
        return -ETIMEDOUT;
    }

    /* Single Byte Read. */
    if (n_tx == 2 && n_rx == 1) {
        uint16_t reg = txbuf[0] << 8 | txbuf[1];

        if (!m2sdr_ad9361_spi_read_checked(conn, reg, &rxbuf[0])) {
            fprintf(stderr, "spi_write_then_read(): AD9361 SPI read failed @0x%03x\n", reg);
            return -EIO;
        }

    /* Single Byte Write. */
    } else if (n_tx == 3 && n_rx == 0) {
        uint16_t reg = txbuf[0] << 8 | txbuf[1];

        if (!m2sdr_ad9361_spi_write_checked(conn, reg, txbuf[2])) {
            fprintf(stderr, "spi_write_then_read(): AD9361 SPI write failed @0x%03x\n", reg);
            return -EIO;
        }

    /* Unsupported. */
    } else {
        fprintf(stderr, "Unsupported SPI transfer n_tx=%d n_rx=%d\n",
                n_tx, n_rx);
        exit(1);
    }

    return 0;
}

/* Called from the C AD9361 driver: neither throws nor unwinds with a C++ object alive. A
 * failed transfer may longjmp() back to the m2sdr_*() call it was issued in, so it is only
 * reported once the transfer lock (and any other destructor) is out of scope. */
int spi_write_then_read(struct spi_device *spi,
                        const unsigned char *txbuf, unsigned n_tx,
                        unsigned char *rxbuf, unsigned n_rx)
{
    int rc = spi_transfer_locked(spi, txbuf, n_tx, rxbuf, n_rx);

    if (rc < 0)
        soapy_rf_spi_failed();
    return rc;
}

/* AD9361 Delays */

void udelay(unsigned long usecs)
{
    usleep(usecs);
}

void mdelay(unsigned long msecs)
{
    usleep(msecs * 1000);
}

unsigned long msleep_interruptible(unsigned int msecs)
{
    usleep(msecs * 1000);
    return 0;
}

/* AD9361 GPIO */

#define AD9361_GPIO_RESET_PIN 0

bool gpio_is_valid(int number)
{
    switch(number) {
       case AD9361_GPIO_RESET_PIN:
           return true;
       default:
           return false;
    }
}

void gpio_set_value(unsigned /*gpio*/, int /*value*/){}

std::string getLiteXM2SDRSerial(struct m2sdr_dev *dev);
std::string getLiteXM2SDRIdentification(struct m2sdr_dev *dev);

void SoapyLiteXM2SDR::resetDatapathUnlocked()
{
    if (!_dev)
        return;

    int rc = m2sdr_reset_datapath(_dev);
    if (rc != M2SDR_ERR_OK) {
        SoapySDR::logf(SOAPY_SDR_WARNING,
            "m2sdr_reset_datapath failed: %s", m2sdr_strerror(rc));
    }
}

/***************************************************************************************************
 *                                     Constructor
 **************************************************************************************************/

/* RefClk trim asked for by refclk_ppm: a value in ppm, or 'stored' for the calibration record of
 * the board (written by m2sdr_cal --store; SPI flash first, then its file). */
static double resolve_refclk_ppm(struct m2sdr_dev *dev, const std::string &value)
{
    double ppm;

    if (value == "stored") {
        struct m2sdr_cal_record rec;
        const enum m2sdr_cal_source source = m2sdr_cal_load(dev, M2SDR_CAL_FLASH_OFFSET, &rec);

        if (source == M2SDR_CAL_SOURCE_NONE)
            throw std::runtime_error(
                "refclk_ppm=stored: no calibration record for this board (run m2sdr_cal measure --store)");
        ppm = rec.refclk_ppm;
        SoapySDR::logf(SOAPY_SDR_INFO, "RefClk trim %+.3f ppm, from the calibration record in %s",
            ppm, source == M2SDR_CAL_SOURCE_FLASH ? "the SPI flash" : "its file");
    } else {
        ppm = std::stod(value);
    }
    /* Written to also reject NaN. */
    if (!(ppm >= -M2SDR_REFCLK_PPM_MAX && ppm <= M2SDR_REFCLK_PPM_MAX))
        throw std::runtime_error("refclk_ppm out of range (max +-100 ppm)");
    return ppm;
}

SoapyLiteXM2SDR::SoapyLiteXM2SDR(const SoapySDR::Kwargs &args)
    : _deviceArgs(args), _rx_buf_size(0), _tx_buf_size(0), _rx_buf_count(0), _tx_buf_count(0),
      _udp_inited(false),
      _fd(FD_INIT), ad9361_phy(NULL) {
    std::string path;
    std::string eth_ip = "192.168.1.50";

    SoapySDR::logf(SOAPY_SDR_INFO, "SoapyLiteXM2SDR initializing...");
    setvbuf(stdout, NULL, _IOLBF, 0);

#ifdef DEBUG
    SoapySDR::logf(SOAPY_SDR_INFO, "Received arguments:");
    for (const auto &arg : args) {
        SoapySDR::logf(SOAPY_SDR_INFO, "  %s: %s", arg.first.c_str(), arg.second.c_str());
    }
#endif

    std::lock_guard<std::mutex> board_lock(board_mutex);
    std::string dev_id = makeDeviceIdentifier(args, path, eth_ip);
    int rc = m2sdr_open(&_dev, dev_id.c_str());
    if (rc != 0) {
        throw std::runtime_error(
            "SoapyLiteXM2SDR(): failed to open " + dev_id + " (" +
            std::string(m2sdr_strerror(rc)) + ")");
    }
    /* A board is known by its serial number: one board can be reached through two links
     * (PCIe and Ethernet image), under two identifiers. */
    std::string board_id = dev_id;
    {
        struct m2sdr_devinfo info = {};

        if (m2sdr_get_device_info(_dev, &info) == M2SDR_ERR_OK && info.serial[0] != '\0')
            board_id = std::string("serial:") + info.serial;
    }
    const bool board_shared = board_users.count(board_id) != 0;
    rc = m2sdr_get_transport(_dev, &_transport);
    if (rc != M2SDR_ERR_OK) {
        m2sdr_close(_dev);
        _dev = nullptr;
        throw std::runtime_error(
            "SoapyLiteXM2SDR(): could not determine transport (" +
            std::string(m2sdr_strerror(rc)) + ")");
    }

    _fd = m2sdr_get_handle(_dev);
    if (isLitePCIe()) {
        _pcie_fd = m2sdr_get_fd(_dev);
        if (_pcie_fd < 0) {
            m2sdr_close(_dev);
            _dev = nullptr;
            throw std::runtime_error("SoapyLiteXM2SDR(): LitePCIe fd unavailable");
        }
        _fd = (void *)(intptr_t)_pcie_fd;
        if (path.empty() && dev_id.rfind("pcie:", 0) == 0)
            path = dev_id.substr(5);
    } else if (isLiteEth()) {
        _eth_ip = eth_ip;
        if (_fd == nullptr) {
            m2sdr_close(_dev);
            _dev = nullptr;
            throw std::runtime_error("SoapyLiteXM2SDR(): LiteEth handle unavailable");
        }
        if (path.empty())
            path = eth_ip;
    } else if (isLiteUSB()) {
        if (_fd == nullptr) {
            m2sdr_close(_dev);
            _dev = nullptr;
            throw std::runtime_error("SoapyLiteXM2SDR(): LiteUSB handle unavailable");
        }
        if (path.empty())
            path = dev_id;
    } else {
        m2sdr_close(_dev);
        _dev = nullptr;
        throw std::runtime_error("SoapyLiteXM2SDR(): unsupported transport");
    }

    _spi_id = spi_register_fd(_fd);

    /* A throwing constructor skips the destructor: release what has been
     * acquired so far so a failed probe/open does not leak the device
     * handle and SPI registration. Disarmed once construction completes. */
    struct CtorGuard {
        SoapyLiteXM2SDR *self;
        bool armed = true;
        ~CtorGuard() {
            if (!armed)
                return;
            spi_unregister_fd(self->_spi_id);
            if (self->_udp_inited) {
                liteeth_udp_cleanup(&self->_udp);
                self->_udp_inited = false;
            }
            if (self->_dev) {
                m2sdr_rf_bind(self->_dev, nullptr);
                m2sdr_close(self->_dev);
                self->_dev = nullptr;
            }
        }
    } ctor_guard{this};

    SoapySDR::logf(SOAPY_SDR_INFO, "Opened %s via %s, serial %s",
                   path.empty() ? dev_id.c_str() : path.c_str(),
                   isLitePCIe() ? "LitePCIe" : isLiteUSB() ? "LiteUSB" : "LiteEth",
                   getLiteXM2SDRSerial(_dev).c_str());

    if (isLiteEth()) {
        std::string eth_mode = "udp";
        if (args.count("eth_mode") > 0)
            eth_mode = args.at("eth_mode");
        if (eth_mode == "udp")
            _eth_mode = SoapyLiteXM2SDREthernetMode::UDP;
        else if (eth_mode == "vrt")
            _eth_mode = SoapyLiteXM2SDREthernetMode::VRT;
        else
            throw std::runtime_error("Invalid eth_mode: " + eth_mode + " (supported: udp, vrt)");

        uint32_t local_ip = 0;
        rc = m2sdr_liteeth_get_local_ip(_dev, &local_ip);
        if (rc != M2SDR_ERR_OK) {
            throw std::runtime_error(
                "Could not determine local IP for LiteEth streaming (" +
                std::string(m2sdr_strerror(rc)) + ")");
        }
        SoapySDR::logf(SOAPY_SDR_INFO, "Using local IP: %s for streaming",
                       ptp_ipv4_to_string(local_ip).c_str());
        resetDatapathUnlocked();
    }

    _bitModeExplicit = args.count("bitmode") > 0;
    if (_bitModeExplicit) {
        _bitMode = std::stoi(args.at("bitmode"));
    } else {
        _bitMode = 16;
    }
    if (_bitMode != 8 && _bitMode != 16)
        throw std::runtime_error("Invalid bitmode: " + std::to_string(_bitMode) + " (supported: 8, 16)");

    /* Configure Mode based on _bitMode */
    SoapySDR::log(SOAPY_SDR_INFO, "Configuring bitmode");
    setSampleMode();


    /* Configure PCIe Synchronizer and DMA Headers. */
    if (usesLibm2sdrStream()) {
        SoapySDR::log(SOAPY_SDR_INFO, "Configuring DMA headers");
    /* Enable Synchronizer (PCIe). */
        if (isLitePCIe()) {
#ifdef CSR_PCIE_DMA0_SYNCHRONIZER_BYPASS_ADDR
            litex_m2sdr_writel(_dev, CSR_PCIE_DMA0_SYNCHRONIZER_BYPASS_ADDR, 0);
#else
            SoapySDR::log(SOAPY_SDR_WARNING, "PCIe DMA synchronizer CSR not present; skipping synchronizer setup");
#endif
        }

    /* DMA RX Header: carries the per-buffer hardware timestamp used for RX
     * time reporting. Probe gateware support (the control CSR reads back its
     * written value only when the header module is present in the bitstream),
     * then leave it disabled until setupStream() configures the stream. */
        bool rx_dma_header_requested = true;
        if (args.count("rx_dma_header") > 0)
            rx_dma_header_requested = args.at("rx_dma_header") != "0";
#ifdef CSR_HEADER_RX_CONTROL_ADDR
        if (rx_dma_header_requested) {
            const uint32_t probe =
                (1u << CSR_HEADER_RX_CONTROL_ENABLE_OFFSET) |
                (1u << CSR_HEADER_RX_CONTROL_HEADER_ENABLE_OFFSET);
            litex_m2sdr_writel(_dev, CSR_HEADER_RX_CONTROL_ADDR, probe);
            _rx_dma_header_supported =
                litex_m2sdr_readl(_dev, CSR_HEADER_RX_CONTROL_ADDR) == probe;
        }
#endif
        _rx_dma_header_bytes = _rx_dma_header_supported ? M2SDR_DMA_HEADER_SIZE : 0;
        if (rx_dma_header_requested && !_rx_dma_header_supported)
            SoapySDR::log(SOAPY_SDR_WARNING,
                "RX DMA headers unsupported by this gateware; "
                "RX timestamps fall back to software accounting");
        m2sdr_set_rx_header(_dev, false, false);

    /* DMA TX Header: carries the per-buffer air-time the hardware timed-TX gate holds each
     * buffer to. The gate's presence is advertised through the capability features CSR (the
     * header control register exists on every bitstream vintage, so probing it would
     * false-positive on pre-gate gateware), letting hardware timed TX engage on gateware
     * that has the gate and fall back to the software timeline otherwise (see timed_tx in
     * setupStream()). Left disabled until setupStream() configures the stream. */
        {
            struct m2sdr_capabilities caps;
            if (m2sdr_get_capabilities(_dev, &caps) == M2SDR_ERR_OK) {
                _tx_dma_header_supported =
                    (caps.features & M2SDR_FEATURE_TIMED_TX) != 0;
                _tx_gate_link_supported = isLitePCIe() ||
                    (isLiteUSB() && (caps.features & M2SDR_FEATURE_USB3_TX_HEADER) != 0);
                _rfic_oversampling = (caps.features & M2SDR_FEATURE_RFIC_OVERSAMPLING) != 0;
                _tx_gating_supported = (caps.features & M2SDR_FEATURE_TXNRX_AUTO) != 0;
            }
        }
        m2sdr_set_tx_header(_dev, false);

    /* Disable DMA Loopback (PCIe). */
        if (isLitePCIe())
            m2sdr_set_dma_loopback(_dev, false);
    }

    bool do_init = true;
    if (args.count("bypass_init") > 0)
        do_init = args.at("bypass_init")[0] == '0';
    if (board_shared && do_init) {
        SoapySDR::log(SOAPY_SDR_INFO,
            "Board already open in this process: its RFIC is used as it is");
        do_init = false;
    }
    bool rx_agc_pin_requested = false;
    bool rx_agc_pin = false;
    if (args.count("rx_agc_pin") > 0) {
        rx_agc_pin_requested = true;
        rx_agc_pin = parse_bool_arg(args.at("rx_agc_pin"));
    }
    if (args.count("auto_bandwidth") > 0)
        _autoBandwidth = parse_bool_arg(args.at("auto_bandwidth"));

    /* Timed-TX gate calibration (ns). Unset -> derived from the sample rate (see
     * setSampleRate); an explicit value overrides -- obtain the per-board figure from
     * scripts/timed_tx_selftest. */
    if (args.count("tx_offset") > 0)
        _tx_offset_ns = std::stoll(args.at("tx_offset"));

    /* RX timestamp plane calibration (ns), the mirror of tx_offset: subtracted in gateware
     * from the RX header stamps so they refer to the antenna instead of the DMA plane. No
     * auto default (a loopback only measures the tx+rx pipeline SUM; splitting it needs an
     * external reference such as PPS), so it is applied only when given explicitly. */
    if (args.count("rx_offset") > 0) {
        long long rx_offset_ns = std::stoll(args.at("rx_offset"));
        if (rx_offset_ns < 0)
            throw std::runtime_error("rx_offset must be non-negative");
        if (!_tx_dma_header_supported) {
            SoapySDR::log(SOAPY_SDR_WARNING,
                "rx_offset ignored: this gateware has no RX timestamp offset register");
        } else {
            int rc = m2sdr_set_rx_offset(_dev, (uint64_t)rx_offset_ns);
            if (rc != 0)
                SoapySDR::logf(SOAPY_SDR_WARNING, "m2sdr_set_rx_offset(%lld ns) failed: %s",
                    rx_offset_ns, m2sdr_strerror(rc));
            else
                SoapySDR::logf(SOAPY_SDR_INFO, "RX timestamp offset = %lld ns", rx_offset_ns);
        }
    }

    if (args.count("ad9361_fir_profile") > 0) {
        _ad9361_fir_profile = args.at("ad9361_fir_profile");
    } else if (args.count("fir_profile") > 0) {
        _ad9361_fir_profile = args.at("fir_profile");
    }

    AD9361_RXFIRConfig rx_fir_cfg_base;
    AD9361_TXFIRConfig tx_fir_cfg_base;
    std::string fir_profile_canonical;
    if (!select_ad9361_fir_profile_1x(_ad9361_fir_profile, rx_fir_cfg_base, tx_fir_cfg_base, fir_profile_canonical)) {
        throw std::runtime_error(
            "Invalid ad9361_fir_profile '" + _ad9361_fir_profile +
            "' (supported: legacy, bypass, match, wide)");
    }
    _ad9361_fir_profile = fir_profile_canonical;
    SoapySDR::logf(SOAPY_SDR_INFO, "AD9361 1x FIR profile: %s", _ad9361_fir_profile.c_str());

    /* Expose only the board-connected RF ports. The broader AD9361 antenna
     * enum remains available in the lower-level driver, but those names do not
     * map cleanly to user-facing M2SDR connectors here. */
    _rx_antennas = {"A_BALANCED"};
    _tx_antennas = {"A"};
    if (args.count("rx_antenna_list") > 0 || args.count("tx_antenna_list") > 0) {
        throw std::runtime_error(
            "Custom antenna lists are not supported; use RX=A_BALANCED and TX=A");
    }

    _rx_agc_mode[0] = M2SDR_RX_GAIN_MODE_SLOW_ATTACK_AGC;
    _rx_agc_mode[1] = M2SDR_RX_GAIN_MODE_SLOW_ATTACK_AGC;
    if (args.count("rx_agc_mode") > 0) {
        _rx_agc_mode[0] = parse_agc_mode(args.at("rx_agc_mode"));
        _rx_agc_mode[1] = _rx_agc_mode[0];
    }
    if (args.count("rx_agc_mode0") > 0)
        _rx_agc_mode[0] = parse_agc_mode(args.at("rx_agc_mode0"));
    if (args.count("rx_agc_mode1") > 0)
        _rx_agc_mode[1] = parse_agc_mode(args.at("rx_agc_mode1"));
    if (args.count("rx0_agc_mode") > 0)
        _rx_agc_mode[0] = parse_agc_mode(args.at("rx0_agc_mode"));
    if (args.count("rx1_agc_mode") > 0)
        _rx_agc_mode[1] = parse_agc_mode(args.at("rx1_agc_mode"));

    /* RefClk Selection */
    if (args.count("refclk_freq") > 0) {
        _refclk_hz = static_cast<int64_t>(std::stod(args.at("refclk_freq")));
    }
    if (args.count("tx_scale") > 0) {
        _tx_cf32_scale = std::stod(args.at("tx_scale"));
        if (!(_tx_cf32_scale > 0.0 && _tx_cf32_scale <= 16.0))
            throw std::runtime_error("tx_scale out of range (0, 16]");
        SoapySDR::logf(SOAPY_SDR_INFO, "CF32 TX samples scaled by %.3f (%.1f dB)",
            _tx_cf32_scale, 20.0 * std::log10(_tx_cf32_scale));
    }
    if (args.count("rf_bandwidth_scale") > 0) {
        _auto_bw_scale = std::stod(args.at("rf_bandwidth_scale"));
        if (!(_auto_bw_scale >= 0.5 && _auto_bw_scale <= 4.0))
            throw std::runtime_error("rf_bandwidth_scale out of range [0.5, 4]");
    }
    if (args.count("tx_gating") > 0)
        _tx_gating = (args.at("tx_gating") == "1" || args.at("tx_gating") == "true");
    if (args.count("tx_gating_lead_ns") > 0)
        _tx_gating_lead_ns = std::stoll(args.at("tx_gating_lead_ns"));
    if (args.count("tx_gating_hold_ns") > 0)
        _tx_gating_hold_ns = std::stoll(args.at("tx_gating_hold_ns"));
    if (_tx_gating_lead_ns < 0 || _tx_gating_lead_ns > 1000000 ||
        _tx_gating_hold_ns < 0 || _tx_gating_hold_ns > 1000000)
        throw std::runtime_error("tx_gating_lead_ns/tx_gating_hold_ns out of range [0, 1000000]");
    if (args.count("rf_freq_offset") > 0)
        _rf_freq_offset_hz[SOAPY_SDR_TX] = _rf_freq_offset_hz[SOAPY_SDR_RX] = std::stod(args.at("rf_freq_offset"));
    if (args.count("tx_freq_offset") > 0)
        _rf_freq_offset_hz[SOAPY_SDR_TX] = std::stod(args.at("tx_freq_offset"));
    if (args.count("rx_freq_offset") > 0)
        _rf_freq_offset_hz[SOAPY_SDR_RX] = std::stod(args.at("rx_freq_offset"));
    if (_rf_freq_offset_hz[SOAPY_SDR_TX] != 0.0 || _rf_freq_offset_hz[SOAPY_SDR_RX] != 0.0)
        SoapySDR::logf(SOAPY_SDR_WARNING,
            "RF frequency offsets TX %.0f Hz, RX %.0f Hz: the frequencies on the air differ from the ones requested",
            _rf_freq_offset_hz[SOAPY_SDR_TX], _rf_freq_offset_hz[SOAPY_SDR_RX]);
    if (args.count("refclk_ppm") > 0)
        _refclk_ppm = resolve_refclk_ppm(_dev, args.at("refclk_ppm"));
    if (args.count("refclk_ppm_mode") > 0) {
        const std::string &mode = args.at("refclk_ppm_mode");
        if (mode != "si5351" && mode != "rfic")
            throw std::runtime_error("refclk_ppm_mode must be si5351 or rfic");
        _refclk_ppm_rfic = (mode == "rfic");
    } else {
        /* A trim given at the open is applied in the AD9361: the SI5351 trim adds a slow phase wander to the
         * LOs, which costs 2 to 3 dB of SNR on OFDM signals. Without a trim at the open the two modes give the
         * same clocks, and si5351 keeps the run-time retrim (the setting refclk_ppm) available. */
        _refclk_ppm_rfic = (_refclk_ppm != 0.0);
    }
    /* Sample rate (and bandwidth) applied by the RF init, before the application sets its own. */
    double init_samplerate = 30.72e6;
    if (args.count("init_samplerate") > 0) {
        init_samplerate = std::stod(args.at("init_samplerate"));
        if (!(init_samplerate > 0.0))
            throw std::runtime_error("init_samplerate must be positive");
    }
    if (args.count("clock_source") > 0) {
        _clock_source = canonical_clock_source(args.at("clock_source"));
    }
    /* RFIC of the device: AD9361 (code below), or an RFIC configured through a libm2sdr backend. */
    {
        int rc = m2sdr_get_rfic_info(_dev, &_rfic);
        if (rc != M2SDR_ERR_OK && _rfic.type != M2SDR_RFIC_AD9361)
            throw std::runtime_error("RFIC type " + std::to_string(_rfic.type) + ": " + m2sdr_strerror(rc) +
                " (no libm2sdr backend registered for it)");
        if (rc != M2SDR_ERR_OK)
            _rfic.type = M2SDR_RFIC_AD9361;
    }
    if (usesRficBackend()) {
        initRficBackend(do_init, init_samplerate);
        board_users[_boardId]++;
        ctor_guard.armed = false;
        SoapySDR::logf(SOAPY_SDR_INFO, "SoapyLiteXM2SDR initialization complete (%s %u/%u)",
            _rfic.name, _rfic.index, _rfic.count);
        return;
    }
    if (!do_init && !(litex_m2sdr_readl(_dev, CSR_AD9361_CONFIG_ADDR) & 0b01))
        throw std::runtime_error("bypass_init=1: the AD9361 is held in reset (not initialized, e.g. by m2sdr_rf)");
    _rfInitDone = do_init || board_shared;
    if (do_init) {

        /* Initialize SI5351 Clocking */
#ifdef CSR_SI5351_BASE
        if (m2sdr_board_has_si5351(_dev)) {
            SoapySDR::log(SOAPY_SDR_INFO, "Initializing SI5351");
            applyClockSource(_clock_source);
        }
#endif

        /* Power-up AD9361 */
        SoapySDR::log(SOAPY_SDR_INFO, "Powering up AD9361");
        litex_m2sdr_writel(_dev, CSR_AD9361_CONFIG_ADDR, 0b11);

        /* Initialize AD9361 SPI. */
        SoapySDR::log(SOAPY_SDR_INFO, "Initializing AD9361 SPI");
        m2sdr_ad9361_spi_init((void *)(intptr_t)_fd, 1);
    }

    /* Initialize AD9361 RFIC. The header-defined default_init_param is only
     * a per-translation-unit template: configure a local copy and hand it to
     * libm2sdr so channel-layout switches re-init with the same parameters. */
    SoapySDR::log(SOAPY_SDR_INFO, "Initializing AD9361 RFIC");
    AD9361_InitParam init_param = default_init_param;
    init_param.reference_clk_rate = _refclk_hz;
    if (_refclk_ppm_rfic) {
        /* The SI5351 is not trimmed: the AD9361 gets the real frequency of its reference. */
        init_param.reference_clk_rate = m2sdr_refclk_actual_hz(_refclk_hz, _refclk_ppm);
        SoapySDR::logf(SOAPY_SDR_INFO, "RefClk error %.3f ppm compensated in the AD9361 (reference %u Hz) and the board time",
            _refclk_ppm, static_cast<unsigned>(init_param.reference_clk_rate));
    }
#ifdef CSR_TIME_GEN_TIME_INC_ADDR
    /* Board time: nominal periods of its clock, or the real ones with refclk_ppm_mode=rfic
     * (derived from the frequency given to the AD9361: time and sample clock stay in step). */
    if (do_init)
        litex_m2sdr_writel(_dev, CSR_TIME_GEN_TIME_INC_ADDR,
            m2sdr_time_inc_for_refclk_nominal(m2sdr_get_time_inc_nominal(_dev),
                _refclk_hz, init_param.reference_clk_rate));
#endif
    init_param.gpio_resetb        = AD9361_GPIO_RESET_PIN;
    init_param.gpio_sync          = -1;
    init_param.gpio_cal_sw1       = -1;
    init_param.gpio_cal_sw2       = -1;
    init_param.id_no = _spi_id;
#if USE_LITEETH
    LiteEthRfOpTimeout ad9361_init_timeout("ad9361_init");
#endif
    int ad9361_rc = ad9361_init(&ad9361_phy, &init_param, do_init);
#if USE_LITEETH
    ad9361_init_timeout.throw_if_timed_out();
#endif
    if (ad9361_rc != 0 || ad9361_phy == nullptr) {
        throw std::runtime_error("ad9361_init failed (rc=" + std::to_string(ad9361_rc) + ")");
    }
    m2sdr_rf_bind(_dev, ad9361_phy);
    {
        int rc = m2sdr_rf_store_init_param(_dev, &init_param, sizeof(init_param));
        if (rc != M2SDR_ERR_OK)
            SoapySDR::logf(SOAPY_SDR_WARNING,
                "Failed to store AD9361 init parameters: %s", m2sdr_strerror(rc));
    }
    if (rx_agc_pin_requested) {
        int rc = m2sdr_set_agc_pin(_dev, rx_agc_pin);
        if (rc != M2SDR_ERR_OK) {
            throw std::runtime_error("m2sdr_set_agc_pin failed: " + std::string(m2sdr_strerror(rc)));
        }
    }

    /* Default antennas (also with bypass_init=1, where the RF configuration is left untouched). */
    for (size_t i = 0; i < 2; i++) {
        _rx_stream.antenna[i] = _rx_antennas.empty() ? "A_BALANCED" : _rx_antennas[0];
        _tx_stream.antenna[i] = _tx_antennas.empty() ? "A" : _tx_antennas[0];
    }

    if (!do_init) {
        /* bypass_init=1: start from the rates and LOs the RFIC is already configured with. */
        uint32_t rx_rate = 0, tx_rate = 0;
        uint64_t rx_lo = 0, tx_lo = 0;
        ad9361_get_rx_sampling_freq(ad9361_phy, &rx_rate);
        ad9361_get_tx_sampling_freq(ad9361_phy, &tx_rate);
        ad9361_get_rx_lo_freq(ad9361_phy, &rx_lo);
        ad9361_get_tx_lo_freq(ad9361_phy, &tx_lo);
        _rx_stream.samplerate = rx_rate;
        _tx_stream.samplerate = tx_rate;
        _rx_stream.frequency  = (double)rx_lo;
        _tx_stream.frequency  = (double)tx_lo;
        SoapySDR::logf(SOAPY_SDR_INFO, "bypass_init: RX %.6f MSPS @ %.6f MHz, TX %.6f MSPS @ %.6f MHz",
            rx_rate/1e6, rx_lo/1e6, tx_rate/1e6, tx_lo/1e6);
    }

    if (do_init) {
        /* Configure AD9361 TX/RX FIRs. */
        SoapySDR::log(SOAPY_SDR_INFO, "Configuring AD9361 FIRs");
        ad9361_set_tx_fir_config(ad9361_phy, tx_fir_cfg_base);
        ad9361_set_rx_fir_config(ad9361_phy, rx_fir_cfg_base);

        /* Some defaults to avoid throwing. */
        SoapySDR::log(SOAPY_SDR_INFO, "Applying default RF settings");

        /* Common for TX1/TX2 and RX1/RX2 */
        _rx_stream.samplerate   = init_samplerate;
        _tx_stream.samplerate   = init_samplerate;
        _rx_stream.frequency    = 1e6;
        _tx_stream.frequency    = 1e6;
        _rx_stream.bandwidth    = init_samplerate;
        _tx_stream.bandwidth    = init_samplerate;

        /* TX1/RX1. */
        _rx_stream.gainMode[0]  = true;
        _rx_stream.gain[0]      = 0;
        _tx_stream.gain[0]      = 20;
        _rx_stream.iqbalance[0] = 1.0;
        _tx_stream.iqbalance[0] = 1.0;
        SoapySDR::log(SOAPY_SDR_INFO, "Configuring RX/TX channel 0");
        channel_configure(SOAPY_SDR_RX, 0);
        channel_configure(SOAPY_SDR_TX, 0);

        /* TX2/RX2. */
        _rx_stream.gainMode[1]  = true;
        _rx_stream.gain[1]      = 0;
        _tx_stream.gain[1]      = 20;
        _rx_stream.iqbalance[1] = 1.0;
        _tx_stream.iqbalance[1] = 1.0;
        SoapySDR::log(SOAPY_SDR_INFO, "Configuring RX/TX channel 1");
        channel_configure(SOAPY_SDR_RX, 1);
        channel_configure(SOAPY_SDR_TX, 1);
    }

    /* FPGA <-> AD9361 interface delay calibration (opt-in via
     * calibrate_delay=1): runs the PRBS clock/data delay scan, like
     * `m2sdr_rf --calibrate-delay`, for boards where the init-table defaults
     * sit at the edge of the timing eye (~5s at open). Runs here because the
     * RFIC is still in its bring-up 2T2R layout (gateware without a
     * 1R1T-aware PRBS checker cannot converge in 1T1R) and no stream is
     * active yet; libm2sdr persists the result in the stored AD9361 init
     * parameters, so later RFIC re-initializations (channel-mode changes)
     * program it again. */
    bool calibrate_delay = false;
    if (args.count("calibrate_delay") > 0)
        calibrate_delay = args.at("calibrate_delay") != "0";
    if (calibrate_delay && do_init) {
        soapy_rf_spi_failure = false;
        int rc = m2sdr_rf_calibrate_interface_delay(_dev);
        /* A scan that a failed transfer ended has not put the delays and the test modes back. */
        if (soapy_rf_spi_failure)
            throw std::runtime_error("Interface delay calibration ended by a failed AD9361 transfer: " +
                std::string(m2sdr_strerror(rc)));
        if (rc != M2SDR_ERR_OK)
            SoapySDR::logf(SOAPY_SDR_WARNING,
                "Interface delay calibration failed (%s); keeping default delays",
                m2sdr_strerror(rc));
    } else if (calibrate_delay) {
        SoapySDR::log(SOAPY_SDR_WARNING,
            "calibrate_delay=1 ignored with bypass_init=1 (the PRBS scan would disturb the external RF configuration)");
    }

    if (args.count("rx_antenna0") > 0)
        _rx_stream.antenna[0] = args.at("rx_antenna0");
    if (args.count("rx_antenna1") > 0)
        _rx_stream.antenna[1] = args.at("rx_antenna1");
    if (args.count("tx_antenna0") > 0)
        _tx_stream.antenna[0] = args.at("tx_antenna0");
    if (args.count("tx_antenna1") > 0)
        _tx_stream.antenna[1] = args.at("tx_antenna1");

    if (!antenna_allowed(_rx_antennas, _rx_stream.antenna[0]) ||
        !antenna_allowed(_rx_antennas, _rx_stream.antenna[1])) {
        throw std::runtime_error("Invalid RX antenna selection");
    }
    if (!antenna_allowed(_tx_antennas, _tx_stream.antenna[0]) ||
        !antenna_allowed(_tx_antennas, _tx_stream.antenna[1])) {
        throw std::runtime_error("Invalid TX antenna selection");
    }
    if (usesRficBackend() && _rficBackendOwner) {
        for (unsigned i = 0; i < 2; i++) {
            if ((_rx_stream.antenna[i] != _rx_antennas[0] &&
                 m2sdr_set_antenna(_dev, M2SDR_RX, i, _rx_stream.antenna[i].c_str()) != M2SDR_ERR_OK) ||
                (_tx_stream.antenna[i] != _tx_antennas[0] &&
                 m2sdr_set_antenna(_dev, M2SDR_TX, i, _tx_stream.antenna[i].c_str()) != M2SDR_ERR_OK))
                throw std::runtime_error("Antenna selection failed");
        }
    }

    _boardId = board_id;
    board_users[_boardId]++;
    ctor_guard.armed = false;
    SoapySDR::log(SOAPY_SDR_INFO, "SoapyLiteXM2SDR initialization complete");
}

/***************************************************************************************************
 *                                          Destructor
 **************************************************************************************************/

/* Antennas of the backend, "A" for an RFIC with one RF port per channel. */
std::vector<std::string> SoapyLiteXM2SDR::rficBackendAntennas(int direction) const
{
    std::vector<std::string> antennas;
    const char *const *names = m2sdr_list_antennas(_dev, direction == SOAPY_SDR_TX ? M2SDR_TX : M2SDR_RX);

    for (; names && *names; names++)
        antennas.push_back(*names);
    if (antennas.empty())
        antennas.push_back("A");
    return antennas;
}

/* Backend RFICs: the backend brings up the clocking, RFIC and data link in m2sdr_apply_config(),
 * with the requested rate (the lowest profile rate at or above it for an RFIC with profiles), an RF
 * bandwidth of 81% of the rate (100 MHz at 122.88 MSPS) and the lowest TX power. Samples with the
 * sample_bits of the RFIC. */
void SoapyLiteXM2SDR::initRficBackend(bool do_init, double init_samplerate)
{
    auto clip = [](double value, int64_t min, int64_t max) {
        return std::min(std::max(value, static_cast<double>(min)), static_cast<double>(max));
    };
    const std::vector<double> rates = rficBackendRates();
    double rate = rates.back();
    for (double r : rates) {
        if (r >= init_samplerate) {
            rate = r;
            break;
        }
    }
    if (_rfic.sample_rate_count == 0)
        rate = clip(init_samplerate, _rfic.sample_rate_min, _rfic.sample_rate_max);
    if (_rfic.rx_channels > 2 || _rfic.tx_channels > 2 || _rfic.sample_bits < 2 || _rfic.sample_bits > 16)
        throw std::runtime_error(std::string(_rfic.name) + ": unsupported chain (" +
            std::to_string(_rfic.rx_channels) + "R" + std::to_string(_rfic.tx_channels) + "T, " +
            std::to_string(_rfic.sample_bits) + "-bit samples)");

    _samplesScaling = static_cast<float>((1 << (_rfic.sample_bits - 1)) - 1);
    _rx_antennas = rficBackendAntennas(SOAPY_SDR_RX);
    _tx_antennas = rficBackendAntennas(SOAPY_SDR_TX);
    for (size_t i = 0; i < 2; i++) {
        _rx_stream.antenna[i] = _rx_antennas[0];
        _tx_stream.antenna[i] = _tx_antennas[0];
        _rx_stream.gain[i]    = clip(10.0, _rfic.rx_gain_min, _rfic.rx_gain_max);
        _tx_stream.gain[i]    = static_cast<double>(_rfic.tx_att_max); /* TX: attenuation, lowest power. */
    }
    _rx_stream.samplerate = rate;
    _tx_stream.samplerate = rate;
    _rx_stream.bandwidth  = clip(rate*100.0/122.88, _rfic.bandwidth_min, _rfic.bandwidth_max);
    _tx_stream.bandwidth  = _rx_stream.bandwidth;
    _rx_stream.frequency  = clip(2.4e9, _rfic.rx_freq_min, _rfic.rx_freq_max);
    _tx_stream.frequency  = clip(2.4e9, _rfic.tx_freq_min, _rfic.tx_freq_max);
    _rficBackendOwner     = do_init;
    if (!do_init) {
        SoapySDR::logf(SOAPY_SDR_INFO, "bypass_init=1: %s RF settings left to the device that "
            "brought it up", _rfic.name);
        return;
    }

    struct m2sdr_config cfg;
    m2sdr_config_init(&cfg);
    cfg.sample_rate = static_cast<int64_t>(rate);
    cfg.bandwidth   = static_cast<int64_t>(_rx_stream.bandwidth);
    cfg.rx_freq     = static_cast<int64_t>(_rx_stream.frequency);
    cfg.tx_freq     = static_cast<int64_t>(_tx_stream.frequency);
    cfg.rx_gain1    = static_cast<int64_t>(_rx_stream.gain[0]);
    cfg.rx_gain2    = static_cast<int64_t>(_rx_stream.gain[1]);
    cfg.tx_att      = static_cast<int64_t>(_tx_stream.gain[0]);
    SoapySDR::logf(SOAPY_SDR_INFO, "Initializing %s %u, chain %u (%.2f MSPS)", _rfic.name,
        _rfic.index, _rfic.stream, rate / 1e6);
    int rc = m2sdr_apply_config(_dev, &cfg);
    if (rc != M2SDR_ERR_OK)
        throw std::runtime_error(std::string(_rfic.name) + " init failed: " + m2sdr_strerror(rc));
}

SoapyLiteXM2SDR::~SoapyLiteXM2SDR(void) {
    _rx_stream.stop_requested.store(true);
    _tx_stream.stop_requested.store(true);

    /* The board is left as it is when another device of this process still uses it. */
    std::lock_guard<std::mutex> board_lock(board_mutex);
    bool board_last = true;
    auto users = board_users.find(_boardId);
    if (users != board_users.end()) {
        if (--users->second == 0)
            board_users.erase(users);
        else
            board_last = false;
    }
    SoapySDR::log(SOAPY_SDR_INFO, board_last ? "Power down and cleanup" :
        "Cleanup (board still open in this process)");

    std::lock_guard<std::recursive_mutex> rx_stream_lock(_rx_stream_mutex);
    std::lock_guard<std::recursive_mutex> tx_stream_lock(_tx_stream_mutex);
    std::lock_guard<std::mutex> lock(_mutex);

    spi_unregister_fd(_spi_id);
    if (_rx_stream.opened) {
        stopRxStreamUnlocked();
        if (usesLibm2sdrStream()) {
            (void)m2sdr_stream_release(_dev, M2SDR_RX);
        } else if (isLiteEth()) {
            std::free(_rx_stream.buf);
        }
        _rx_stream.buf = NULL;
        _rx_stream.opened = false;
    }

    if (_tx_stream.opened) {
        stopTxStreamUnlocked();
        if (usesLibm2sdrStream()) {
            (void)m2sdr_stream_release(_dev, M2SDR_TX);
        } else if (isLiteEth()) {
            std::free(_tx_stream.buf);
        }
        _tx_stream.buf = NULL;
        _tx_stream.opened = false;
    }
    cleanupLiteEthUdpIfIdleUnlocked();

    if (board_last && (isLiteEth() || isLiteUSB()))
        resetDatapathUnlocked();

    if (_dev && board_last) {
        /* Crossbar Mux/Demux : Select PCIe streaming */
        litex_m2sdr_writel(_dev, CSR_CROSSBAR_MUX_SEL_ADDR,   0);
        litex_m2sdr_writel(_dev, CSR_CROSSBAR_DEMUX_SEL_ADDR, 0);

        setTxGating(false);

        /* Power-Down AD9361 (left running when attached with bypass_init=1). */
        if (_rfInitDone)
            litex_m2sdr_writel(_dev, CSR_AD9361_CONFIG_ADDR, 0b00);
    }

    if (_udp_inited) {
        liteeth_udp_cleanup(&_udp);
        _udp_inited = false;
    }
    if (_dev) {
        m2sdr_rf_bind(_dev, nullptr);
        m2sdr_close(_dev);
        _dev = nullptr;
    }
    _fd = FD_INIT;
    _pcie_fd = -1;
    _transport = M2SDR_TRANSPORT_KIND_UNKNOWN;
}

/***************************************************************************************************
 *                                 Channel configuration
 **************************************************************************************************/

void SoapyLiteXM2SDR::channel_configure(const int direction, const size_t channel) {
    /* Attached backend RFIC: only check that it runs the stream rate. */
    if (usesRficBackend() && !_rficBackendOwner) {
        const double rate = (direction == SOAPY_SDR_TX) ? _tx_stream.samplerate : _rx_stream.samplerate;
        this->setSampleRate(direction, channel, rate);
        return;
    }
    if (direction == SOAPY_SDR_TX) {
        this->setSampleRate(SOAPY_SDR_TX, channel, _tx_stream.samplerate);
        this->setAntenna(SOAPY_SDR_TX,    channel, _tx_stream.antenna[channel]);
        this->setFrequency(SOAPY_SDR_TX,  channel, "RF", _tx_stream.frequency);
        this->setBandwidth(SOAPY_SDR_TX,  channel, _tx_stream.bandwidth);
        this->setGain(SOAPY_SDR_TX,       channel, _tx_stream.gain[channel]);
        this->setIQBalance(SOAPY_SDR_TX,  channel, _tx_stream.iqbalance[channel]);
    }
    if (direction == SOAPY_SDR_RX) {
        this->setSampleRate(SOAPY_SDR_RX, channel, _rx_stream.samplerate);
        this->setAntenna(SOAPY_SDR_RX,    channel, _rx_stream.antenna[channel]);
        this->setFrequency(SOAPY_SDR_RX,  channel, "RF", _rx_stream.frequency);
        this->setBandwidth(SOAPY_SDR_RX,  channel, _rx_stream.bandwidth);
        this->setGainMode(SOAPY_SDR_RX,   channel, _rx_stream.gainMode[channel]);
        /* rx_agc_mode=mgc makes the automatic mode manual too: reapply the gain then as well. */
        if (!_rx_stream.gainMode[channel] || _rx_agc_mode[channel] == M2SDR_RX_GAIN_MODE_MANUAL)
            this->setGain(SOAPY_SDR_RX, channel, _rx_stream.gain[channel]);
        this->setIQBalance(SOAPY_SDR_RX,  channel, _rx_stream.iqbalance[channel]);
    }

}

void SoapyLiteXM2SDR::invalidateRfHardwareCache() {
    _sampleRateHwApplied = false;
    _bandwidthHwApplied = false;
    _rxFrequencyHwApplied = false;
    _txFrequencyHwApplied = false;
    _txAttHwApplied = false;
    _bitModeHwApplied = false;
}

/***************************************************************************************************
 *                                  Identification API
 **************************************************************************************************/

std::string SoapyLiteXM2SDR::getDriverKey(void) const {
    return "LiteX-M2SDR";
}

std::string SoapyLiteXM2SDR::getHardwareKey(void) const {
    std::string key = "LiteX-M2SDR";

    /* Boards outside this repository: registered name (m2sdr_board_register_name()), else ID. */
    if (_rfic.board_id != 0x00) {
        const char *name = m2sdr_board_name(_rfic.board_id);
        char id[8];
        snprintf(id, sizeof(id), "0x%02x", _rfic.board_id);
        key = name ? std::string(name) : key + "-board-" + id;
    }
#ifdef CSR_CAPABILITY_BOARD_INFO_ADDR
    else {
        struct m2sdr_capabilities caps;
        uint32_t board_info = 0;
        if (m2sdr_get_capabilities(_dev, &caps) == 0)
            board_info = caps.board_info;
        const int variant = (board_info >> CSR_CAPABILITY_BOARD_INFO_VARIANT_OFFSET) &
                            ((1 << CSR_CAPABILITY_BOARD_INFO_VARIANT_SIZE) - 1);
        switch (variant) {
        case 0:
            key += "-m2";
            break;
        case 1:
            key += "-baseboard";
            break;
        default:
            key += "-unknown";
            break;
        }
    }
#endif

    if (isLitePCIe())
        key += "-pcie";
    else if (isLiteEth())
        key += "-eth";
    else if (isLiteUSB())
        key += "-usb";

    return key;
}

/***************************************************************************************************
*                                     Channel API
***************************************************************************************************/

size_t SoapyLiteXM2SDR::getNumChannels(const int direction) const {
    if (usesRficBackend())
        return (direction == SOAPY_SDR_TX) ? _rfic.tx_channels : _rfic.rx_channels;
    return 2;
}

SoapySDR::Kwargs SoapyLiteXM2SDR::getChannelInfo(
    const int direction,
    const size_t channel) const {
    SoapySDR::Kwargs info;

    /* Name channels after the board RF connectors so applications can
     * present a meaningful per-channel selection. */
    if (direction == SOAPY_SDR_RX)
        info["label"] = (channel == 0) ? "RX1" : "RX2";
    else
        info["label"] = (channel == 0) ? "TX1" : "TX2";

    return info;
}

bool SoapyLiteXM2SDR::getFullDuplex(const int, const size_t) const {
    return true;
}

/***************************************************************************************************
 *                                     Antenna API
 **************************************************************************************************/

std::vector<std::string> SoapyLiteXM2SDR::listAntennas(
    const int direction,
    const size_t) const {
    if (direction == SOAPY_SDR_RX) {
        if (!_rx_antennas.empty())
            return _rx_antennas;
        return {"A_BALANCED"};
    }
    if (direction == SOAPY_SDR_TX) {
        if (!_tx_antennas.empty())
            return _tx_antennas;
        return {"A"};
    }
    return {};
}

void SoapyLiteXM2SDR::setAntenna(
    const int direction,
    const size_t channel,
    const std::string &name) {
    std::lock_guard<std::mutex> lock(_mutex);

    if (usesRficBackend()) {
        const std::vector<std::string> &antennas = direction == SOAPY_SDR_RX ? _rx_antennas : _tx_antennas;
        if (!antenna_allowed(antennas, name))
            throw std::runtime_error("Unsupported antenna: " + name);
        /* A single antenna per channel: nothing to select. */
        if (antennas.size() > 1) {
            int rc = m2sdr_set_antenna(_dev, direction == SOAPY_SDR_TX ? M2SDR_TX : M2SDR_RX,
                static_cast<unsigned>(channel), name.c_str());
            if (rc != M2SDR_ERR_OK)
                throw std::runtime_error("setAntenna(" + name + "): " + m2sdr_strerror(rc));
        }
        (direction == SOAPY_SDR_RX ? _rx_stream.antenna : _tx_stream.antenna)[channel] = name;
        return;
    }

    /* Keep the Soapy-facing API aligned with the board RF connectors rather
     * than exposing the full AD9361 port enum. */
    if (direction == SOAPY_SDR_RX) {
        if (!antenna_allowed(_rx_antennas, name))
            throw std::runtime_error("Unsupported RX antenna: " + name + " (supported: A_BALANCED)");
        _rx_stream.antenna[channel] = name;
    }
    if (direction == SOAPY_SDR_TX) {
        if (!antenna_allowed(_tx_antennas, name))
            throw std::runtime_error("Unsupported TX antenna: " + name + " (supported: A)");
        _tx_stream.antenna[channel] = name;
    }
}

std::string SoapyLiteXM2SDR::getAntenna(
    const int direction,
    const size_t channel) const {
    /* Backend RFICs: the channels can share their RF switches. */
    const char *name = nullptr;
    if (usesRficBackend() &&
        m2sdr_get_antenna(_dev, direction == SOAPY_SDR_TX ? M2SDR_TX : M2SDR_RX,
            static_cast<unsigned>(channel), &name) == M2SDR_ERR_OK)
        return name;
    if (direction == SOAPY_SDR_RX)
        return _rx_stream.antenna[channel];
    return _tx_stream.antenna[channel];
}

/***************************************************************************************************
 *                                 Frontend corrections API
 **************************************************************************************************/

bool SoapyLiteXM2SDR::hasDCOffsetMode(
    const int /*direction*/,
    const size_t /*channel*/) const {
    return false;
}

/***************************************************************************************************
 *                                           Gain API
 **************************************************************************************************/

std::vector<std::string> SoapyLiteXM2SDR::listGains(
    const int direction,
    const size_t) const {
    std::vector<std::string> gains;

    /* TX */
    if (direction == SOAPY_SDR_TX) {
        gains.push_back("ATT");
    }

    /* RX */
    if (direction == SOAPY_SDR_RX) {
        gains.push_back("PGA");
    }
    return gains;
}

bool SoapyLiteXM2SDR::hasGainMode(
    const int direction,
    const size_t /*channel*/) const {

    /* TX */
    if (direction == SOAPY_SDR_TX)
        return false;

    /* RX: AD9361 AGC; backend RFICs: AGC when the backend has one. */
    if (direction == SOAPY_SDR_RX)
        return !usesRficBackend() || _rfic.rx_agc;

    /* Fallback */
    return false;
}

void SoapyLiteXM2SDR::setGainMode(const int direction, const size_t channel,
    const bool automatic)
{
    std::lock_guard<std::mutex> lock(_mutex);
    /* N/A. */
    if (direction == SOAPY_SDR_TX)
        return;
    if (channel >= 2) {
        SoapySDR::logf(SOAPY_SDR_ERROR, "Invalid RX channel index for setGainMode: %zu", channel);
        return;
    }
    if (usesRficBackend() && !_rfic.rx_agc) {
        if (automatic)
            SoapySDR::logf(SOAPY_SDR_WARNING, "%s: no RX AGC, manual gain only", _rfic.name);
        return;
    }

    _rx_stream.gainMode[channel] = automatic;
#if USE_LITEETH
    LiteEthRfOpTimeout timeout("setGainMode");
#endif
    int rc = m2sdr_set_rx_gain_mode(_dev, channel,
        automatic ? _rx_agc_mode[channel] : M2SDR_RX_GAIN_MODE_MANUAL);
    if (rc != M2SDR_ERR_OK)
        SoapySDR::logf(SOAPY_SDR_ERROR, "m2sdr_set_rx_gain_mode failed: %s", m2sdr_strerror(rc));
#if USE_LITEETH
    timeout.throw_if_timed_out();
#endif
}

bool SoapyLiteXM2SDR::getGainMode(const int direction, const size_t channel) const
{

    /* TX */
    if (direction == SOAPY_SDR_TX)
        return false;

    /* RX */
    if (direction == SOAPY_SDR_RX) {
        if (channel >= 2)
            return false;
        enum m2sdr_rx_gain_mode gc_mode = M2SDR_RX_GAIN_MODE_MANUAL;
#if USE_LITEETH
        LiteEthRfOpTimeout timeout("getGainMode");
#endif
        int rc = m2sdr_get_rx_gain_mode(_dev, channel, &gc_mode);
#if USE_LITEETH
        timeout.throw_if_timed_out();
#endif
        return (rc == M2SDR_ERR_OK && gc_mode != M2SDR_RX_GAIN_MODE_MANUAL);
    }

    /* Fallback */
    return false;
}

void SoapyLiteXM2SDR::setGain(
    int direction,
    size_t channel,
    const double requested) {
    std::lock_guard<std::mutex> lock(_mutex);
    double value = requested;

    /* TX */
    if (direction == SOAPY_SDR_TX) {
        if (value < 0.0) {
            SoapySDR::logf(SOAPY_SDR_ERROR,
                "TX ch%zu: attenuation must be positive; use ATT in dB", channel);
            return;
        }
        _tx_stream.gain[channel] = value;
        SoapySDR::logf(SOAPY_SDR_DEBUG, "TX ch%zu: %.3f dB Attenuation", channel, value);

        int64_t att = static_cast<int64_t>(value);
        if (!_txAttHwApplied || _txAttHw != att) {
#if USE_LITEETH
            LiteEthRfOpTimeout timeout("setGain(TX)");
#endif
            int rc = m2sdr_set_tx_att(_dev, att);
            if (rc != 0) {
                SoapySDR::logf(SOAPY_SDR_ERROR, "m2sdr_set_tx_att(TX) failed: %s", m2sdr_strerror(rc));
            } else {
                _txAttHwApplied = true;
                _txAttHw = att;
            }
#if USE_LITEETH
            timeout.throw_if_timed_out();
#endif
        }
    }

    /* RX */
    if (SOAPY_SDR_RX == direction) {
        enum m2sdr_rx_gain_mode gc_mode = M2SDR_RX_GAIN_MODE_MANUAL;
        if (usesRficBackend()) /* Clip to the range, as SoapySDR applications expect. */
            value = std::min(std::max(value, (double)_rfic.rx_gain_min), (double)_rfic.rx_gain_max);
        _rx_stream.gain[channel] = value;
#if USE_LITEETH
        LiteEthRfOpTimeout timeout("setGain(RX)");
#endif
        /* An explicit gain selects manual gain, also when the RFIC already is in manual mode
         * (rx_agc_mode=mgc): channel_configure() reapplies the gain after an RFIC re-init
         * (channel mode change in setupStream) only in manual mode. */
        _rx_stream.gainMode[channel] = false;
        int rc = m2sdr_get_rx_gain_mode(_dev, channel, &gc_mode);
        if (rc == M2SDR_ERR_OK && gc_mode != M2SDR_RX_GAIN_MODE_MANUAL) {
            rc = m2sdr_set_rx_gain_mode(_dev, channel, M2SDR_RX_GAIN_MODE_MANUAL);
            if (rc != M2SDR_ERR_OK)
                SoapySDR::logf(SOAPY_SDR_ERROR, "m2sdr_set_rx_gain_mode failed: %s", m2sdr_strerror(rc));
        }
        SoapySDR::logf(SOAPY_SDR_DEBUG, "RX ch%zu: %.3f dB Gain", channel, value);
        rc = m2sdr_set_rx_gain_chan(_dev, (unsigned)channel, value);
        if (rc != 0) {
            SoapySDR::logf(SOAPY_SDR_ERROR, "m2sdr_set_rx_gain_chan(RX, %.1f dB) failed: %s",
                value, m2sdr_strerror(rc));
        }
#if USE_LITEETH
        timeout.throw_if_timed_out();
#endif
    }
}

void SoapyLiteXM2SDR::setGain(
    const int direction,
    const size_t channel,
    const std::string &name,
    const double requested)
{
    /* Serialize with the other RF accessors; released before the fallback
     * below, which locks on its own. */
    std::unique_lock<std::mutex> lock(_mutex);
    double value = requested;

    /* TX */
    if (direction == SOAPY_SDR_TX) {
        if (name == "ATT") {
            _tx_stream.gain[channel] = value;
            SoapySDR::logf(SOAPY_SDR_DEBUG, "TX ch%zu: ATT %.3f dB Attenuation", channel, value);
            int64_t att = static_cast<int64_t>(value);
            if (!_txAttHwApplied || _txAttHw != att) {
#if USE_LITEETH
                LiteEthRfOpTimeout timeout("setGain(TX)");
#endif
                int rc = m2sdr_set_tx_att(_dev, att);
                if (rc != 0) {
                    SoapySDR::logf(SOAPY_SDR_ERROR, "m2sdr_set_tx_att(TX) failed: %s", m2sdr_strerror(rc));
                } else {
                    _txAttHwApplied = true;
                    _txAttHw = att;
                }
#if USE_LITEETH
                timeout.throw_if_timed_out();
#endif
            }
            return;
        }
    }

    /* RX */
    if (name == "PGA" || name == "RF" || name == "GAIN") {
        enum m2sdr_rx_gain_mode gc_mode = M2SDR_RX_GAIN_MODE_MANUAL;
        if (usesRficBackend()) /* Clip to the range, as SoapySDR applications expect. */
            value = std::min(std::max(value, (double)_rfic.rx_gain_min), (double)_rfic.rx_gain_max);
        _rx_stream.gain[channel] = value;
#if USE_LITEETH
        LiteEthRfOpTimeout timeout("setGain(RX)");
#endif
        /* An explicit gain selects manual gain, also when the RFIC already is in manual mode
         * (rx_agc_mode=mgc): channel_configure() reapplies the gain after an RFIC re-init
         * (channel mode change in setupStream) only in manual mode. */
        _rx_stream.gainMode[channel] = false;
        int rc = m2sdr_get_rx_gain_mode(_dev, channel, &gc_mode);
        if (rc == M2SDR_ERR_OK && gc_mode != M2SDR_RX_GAIN_MODE_MANUAL) {
            rc = m2sdr_set_rx_gain_mode(_dev, channel, M2SDR_RX_GAIN_MODE_MANUAL);
            if (rc != M2SDR_ERR_OK)
                SoapySDR::logf(SOAPY_SDR_ERROR, "m2sdr_set_rx_gain_mode failed: %s", m2sdr_strerror(rc));
        }
        SoapySDR::logf(SOAPY_SDR_DEBUG, "RX ch%zu: RF %.3f dB Gain", channel, value);
        rc = m2sdr_set_rx_gain_chan(_dev, (unsigned)channel, value);
        if (rc != 0) {
            SoapySDR::logf(SOAPY_SDR_ERROR, "m2sdr_set_rx_gain_chan(RX, %.1f dB) failed: %s",
                value, m2sdr_strerror(rc));
        }
#if USE_LITEETH
        timeout.throw_if_timed_out();
#endif
        return;
    }

    /* Fallback (locks internally). */
    lock.unlock();
    setGain(direction, channel, value);
}

double SoapyLiteXM2SDR::getGain(
    const int direction,
    const size_t channel) const
{
    int32_t gain = 0;

    if (usesRficBackend())
        return direction == SOAPY_SDR_TX ? _tx_stream.gain[channel % 2] : _rx_stream.gain[channel % 2];

    /* TX */
    if (direction == SOAPY_SDR_TX) {
        uint32_t atten_mdb = 0;
#if USE_LITEETH
        LiteEthRfOpTimeout timeout("getGain(TX)");
#endif
        ad9361_get_tx_attenuation(ad9361_phy, channel, &atten_mdb);
#if USE_LITEETH
        timeout.throw_if_timed_out();
#endif
        gain = (int32_t)(atten_mdb / 1000);
    }

    /* RX */
    if (direction == SOAPY_SDR_RX) {
#if USE_LITEETH
        LiteEthRfOpTimeout timeout("getGain(RX)");
#endif
        ad9361_get_rx_rf_gain(ad9361_phy, channel, &gain);
#if USE_LITEETH
        timeout.throw_if_timed_out();
#endif
    }

    return static_cast<double>(gain);
}

double SoapyLiteXM2SDR::getGain(
    const int direction,
    const size_t channel,
    const std::string &name) const
{
    if (usesRficBackend())
        return direction == SOAPY_SDR_TX ? _tx_stream.gain[channel % 2] : _rx_stream.gain[channel % 2];

    /* TX */
    if (direction == SOAPY_SDR_TX) {
        uint32_t atten_mdb = 0;
#if USE_LITEETH
        LiteEthRfOpTimeout timeout("getGain(TX)");
#endif
        ad9361_get_tx_attenuation(ad9361_phy, channel, &atten_mdb);
#if USE_LITEETH
        timeout.throw_if_timed_out();
#endif
        double atten_db = atten_mdb / 1000.0;
        if (name == "ATT")
            return atten_db;
    }

    /* RX */
    if (direction == SOAPY_SDR_RX) {
        if (name == "PGA" || name == "RF" || name == "GAIN")
            return getGain(direction, channel);
    }

    /* Fallback */
    return 0;
}

SoapySDR::Range SoapyLiteXM2SDR::getGainRange(
    const int direction,
    const size_t /*channel*/) const
{
    if (usesRficBackend())
        return direction == SOAPY_SDR_TX ?
            SoapySDR::Range(_rfic.tx_att_min, _rfic.tx_att_max) :
            SoapySDR::Range(_rfic.rx_gain_min, _rfic.rx_gain_max);

    /* TX */
    if (direction == SOAPY_SDR_TX)
        return(SoapySDR::Range(0, 89));

    /* RX */
    if (direction == SOAPY_SDR_RX)
        return(SoapySDR::Range(0, 73));

    /* Fallback */
    return(SoapySDR::Range(0,0));
}

SoapySDR::Range SoapyLiteXM2SDR::getGainRange(
    const int direction,
    const size_t channel,
    const std::string &name) const
{
    if (usesRficBackend())
        return getGainRange(direction, channel);

    /* TX */
    if (direction == SOAPY_SDR_TX) {
        if (name == "ATT")
            return(SoapySDR::Range(0, 89));
    }

    /* RX */
    if (direction == SOAPY_SDR_RX) {
        if (name == "PGA" || name == "RF" || name == "GAIN")
            return(SoapySDR::Range(0, 73));
    }

    /* Fallback */
    return(SoapySDR::Range(0,0));
}


/***************************************************************************************************
 *                                     Frequency API
 **************************************************************************************************/

void SoapyLiteXM2SDR::setFrequency(
    int direction,
    size_t channel,
    double frequency,
    const SoapySDR::Kwargs &args) {
    setFrequency(direction, channel, "RF", frequency, args);
}

void SoapyLiteXM2SDR::setFrequency(
    const int direction,
    const size_t channel,
    const std::string &name,
    const double frequency,
    const SoapySDR::Kwargs &/*args*/) {
    std::unique_lock<std::mutex> lock(_mutex);

    if (name != "RF" && name != "BB") {
        throw std::runtime_error("SoapyLiteXM2SDR::setFrequency(): unsupported name " + name);
    }

    SoapySDR::logf(SOAPY_SDR_DEBUG,
        "SoapyLiteXM2SDR::setFrequency(%s, ch%d, %s%s, %f MHz)",
        dir2Str(direction),
        channel,
        name.c_str(),
        (name == "BB") ? " (baseband)" : "",
        frequency / 1e6);
    _cachedFreqValues[direction][channel][name] = frequency;
    if (name == "BB") {
        return; /* No baseband NCO support; cache only. */
    }
    if (direction == SOAPY_SDR_TX)
        _tx_stream.frequency = frequency;
    if (direction == SOAPY_SDR_RX)
        _rx_stream.frequency = frequency;

    /* The application keeps its frequency (cache above); the RFIC is tuned with the offset. */
    const double offset = (direction == SOAPY_SDR_TX || direction == SOAPY_SDR_RX) ? _rf_freq_offset_hz[direction] : 0.0;
    uint64_t lo_freq = static_cast<uint64_t>(frequency + offset);

#if USE_LITEETH
    LiteEthRfOpTimeout timeout("setFrequency");
#endif
    if (direction == SOAPY_SDR_TX) {
        if (_txFrequencyHwApplied && _txFrequencyHw == lo_freq)
            return;
        int rc = m2sdr_set_frequency(_dev, M2SDR_TX, lo_freq);
        if (rc != 0) {
            SoapySDR::logf(SOAPY_SDR_ERROR, "m2sdr_set_frequency(TX) failed: %s", m2sdr_strerror(rc));
        } else {
            _txFrequencyHwApplied = true;
            _txFrequencyHw = lo_freq;
        }
    }
    if (direction == SOAPY_SDR_RX) {
        if (_rxFrequencyHwApplied && _rxFrequencyHw == lo_freq)
            return;
        int rc = m2sdr_set_frequency(_dev, M2SDR_RX, lo_freq);
        if (rc != 0) {
            SoapySDR::logf(SOAPY_SDR_ERROR, "m2sdr_set_frequency(RX) failed: %s", m2sdr_strerror(rc));
        } else {
            _rxFrequencyHwApplied = true;
            _rxFrequencyHw = lo_freq;
        }
    }
#if USE_LITEETH
    timeout.throw_if_timed_out();
#endif
}

double SoapyLiteXM2SDR::getFrequency(
    const int direction,
    const size_t channel,
    const std::string &name) const {

    if (name != "RF" && name != "BB") {
        throw std::runtime_error("SoapyLiteXM2SDR::getFrequency(): unsupported name " + name);
    }

    auto dirIt = _cachedFreqValues.find(direction);
    if (dirIt != _cachedFreqValues.end()) {
        auto chIt = dirIt->second.find(channel);
        if (chIt != dirIt->second.end()) {
            auto nameIt = chIt->second.find(name);
            if (nameIt != chIt->second.end()) {
                return nameIt->second;
            }
        }
    }

    if (name == "BB") {
        return 0.0;
    }

    if (usesRficBackend())
        return direction == SOAPY_SDR_TX ? _tx_stream.frequency : _rx_stream.frequency;

    uint64_t lo_freq = 0;

    if (direction == SOAPY_SDR_TX) {
#if USE_LITEETH
        LiteEthRfOpTimeout timeout("getFrequency(TX)");
#endif
        ad9361_get_tx_lo_freq(ad9361_phy, &lo_freq);
#if USE_LITEETH
        timeout.throw_if_timed_out();
#endif
    }

    if (direction == SOAPY_SDR_RX) {
#if USE_LITEETH
        LiteEthRfOpTimeout timeout("getFrequency(RX)");
#endif
        ad9361_get_rx_lo_freq(ad9361_phy, &lo_freq);
#if USE_LITEETH
        timeout.throw_if_timed_out();
#endif
    }

    return static_cast<double>(lo_freq);
}

std::vector<std::string> SoapyLiteXM2SDR::listFrequencies(
    const int /*direction*/,
    const size_t /*channel*/) const {
    std::vector<std::string> opts;
    opts.push_back("RF");
    return opts;
}

SoapySDR::RangeList SoapyLiteXM2SDR::getFrequencyRange(
    const int direction,
    const size_t /*channel*/,
    const std::string &name) const {

    if (name == "BB") {
        return(SoapySDR::RangeList(1, SoapySDR::Range(0, 0)));
    }

    if (usesRficBackend())
        return direction == SOAPY_SDR_TX ?
            SoapySDR::RangeList(1, SoapySDR::Range(_rfic.tx_freq_min, _rfic.tx_freq_max)) :
            SoapySDR::RangeList(1, SoapySDR::Range(_rfic.rx_freq_min, _rfic.rx_freq_max));

    if (direction == SOAPY_SDR_TX)
        return(SoapySDR::RangeList(1, SoapySDR::Range(47000000, 6000000000ull)));

    if (direction == SOAPY_SDR_RX)
        return(SoapySDR::RangeList(1, SoapySDR::Range(70000000, 6000000000ull)));

    return(SoapySDR::RangeList(1, SoapySDR::Range(0, 0)));
}

SoapySDR::ArgInfoList SoapyLiteXM2SDR::getFrequencyArgsInfo(
    const int /*direction*/,
    const size_t /*channel*/) const {
    /* No baseband NCO is exposed by the current FPGA path, so do not advertise
     * Soapy's OFFSET/BB compensation knobs. Applications should tune the RF LO
     * directly to the requested center frequency. */
    return {};
}

/***************************************************************************************************
 *                                        Sample Rate API
 **************************************************************************************************/

void SoapyLiteXM2SDR::setSampleMode() {
    uint32_t bit_mode = (_bitMode == 8) ? 8 : 16;

    /* 8-bit mode */
    if (_bitMode == 8) {
        _bytesPerSample  = 1;
        _bytesPerComplex = 2;
        _samplesScaling  = 127.0; /* Normalize 8-bit ADC values to [-1.0, 1.0]. */
    /* 16-bit mode */
    } else {
        _bytesPerSample  = 2;
        _bytesPerComplex = 4;
        /* 2047 (not 2048) so +full-scale maps exactly to +1.0; the single
         * -2048 code lands at -1.0005, which downstream consumers accept. Backend RFICs: the
         * sample_bits of the RFIC (16: Q15). */
        _samplesScaling  = usesRficBackend() ? static_cast<float>((1 << (_rfic.sample_bits - 1)) - 1) : 2047.0;
    }

    if (_bitModeHwApplied && _bitModeHw == bit_mode)
        return;

#if USE_LITEETH
    LiteEthRfOpTimeout timeout("setSampleMode");
#endif
    int rc = m2sdr_set_bitmode(_dev, bit_mode == 8);
    if (rc != 0) {
        SoapySDR::logf(SOAPY_SDR_ERROR, "m2sdr_set_bitmode failed: %s", m2sdr_strerror(rc));
    } else {
        _bitModeHwApplied = true;
        _bitModeHw = bit_mode;
    }
#if USE_LITEETH
    timeout.throw_if_timed_out();
#endif
}

/* Deterministic timed-TX gate+DMA pipeline latency, expressed in RFIC sample-clock cycles so the
 * default tx_offset tracks the sample rate (offset_ns = cycles x 1e9 / rate). The figure depends on
 * the channel layout (the 2T2R datapath packs two channels per cycle), measured over a cabled
 * TX->RX loopback:
 *     1T1R: 1358 ns @30.72, 694 ns @61.44, 373 ns @122.88  -> ~42-46 cycles
 *     2T2R: 1215 ns @30.72, 627 ns @61.44                  -> ~37-38 cycles
 * These are close enough across rates to use one constant per layout; the residual (tens of ns) is
 * board-specific, so calibrate with scripts/timed_tx_selftest and pass the tx_offset device arg
 * when exact absolute timing matters. */
static constexpr double M2SDR_TX_PIPELINE_CYCLES_1T1R = 43.0;
static constexpr double M2SDR_TX_PIPELINE_CYCLES_2T2R = 38.0;

/* TX gating (tx_gating=1): the samples reach the PHY through a delay of this many PHY words
 * (gateware: AD9361RFIC.add_txnrx_auto(delay_samples)), so that TX turns on before they air. A
 * PHY word is one sample period in 2T2R (a sample of each channel) and two in 1T1R (two samples of
 * the channel): 256 or 512 sample periods (measured). It adds to the TX latency while gating is
 * on. */
static constexpr double M2SDR_TXNRX_DELAY_WORDS = 256.0;

/* Gate offset for the sample rate, with the gating delay while gating is on. */
void SoapyLiteXM2SDR::applyTxGateOffset(double rate)
{
    if (!_tx_dma_header_supported || !_tx_gate_link_supported || rate <= 0.0)
        return;
    const double gating_cycles = _tx_gating_on ?
        M2SDR_TXNRX_DELAY_WORDS * ((_nChannels >= 2) ? 1.0 : 2.0) : 0.0;
    const double cycles = ((_nChannels >= 2) ? M2SDR_TX_PIPELINE_CYCLES_2T2R
                                             : M2SDR_TX_PIPELINE_CYCLES_1T1R) + gating_cycles;
    const long long pipeline_ns = (long long)(cycles * 1e9 / rate + 0.5);
    /* An explicit tx_offset is the whole offset, calibrated in the configuration in use: with
     * gating, it includes the gating delay. */
    const long long tx_offset_ns = (_tx_offset_ns < 0) ? pipeline_ns : _tx_offset_ns;
    int rc = m2sdr_set_tx_offset(_dev, (uint64_t)tx_offset_ns);
    if (rc != 0) {
        SoapySDR::logf(SOAPY_SDR_WARNING, "m2sdr_set_tx_offset(%lld ns) failed: %s",
            tx_offset_ns, m2sdr_strerror(rc));
        return;
    }
    _tx_gate_offset_applied_ns = tx_offset_ns;
    _tx_gate_pipeline_ns = pipeline_ns;
    SoapySDR::logf(SOAPY_SDR_INFO, "timed-TX gate offset = %lld ns (%s) at %.3f MSPS",
        tx_offset_ns, _tx_offset_ns < 0 ?
            (_tx_gating_on ? "auto, with the TX gating delay" : "auto") : "explicit", rate / 1e6);
}

void SoapyLiteXM2SDR::setSampleRate(
    const int direction,
    const size_t channel,
    const double rate) {
    std::lock_guard<std::mutex> lock(_mutex);

    if (usesRficBackend()) {
        /* Backend RFICs: profile rates (rficBackendRates()), common TX/RX rate, 16-bit samples. */
        int rc = m2sdr_set_sample_rate(_dev, static_cast<int64_t>(rate));
        if (rc != M2SDR_ERR_OK)
            throw std::runtime_error("setSampleRate(" + std::to_string(rate) + "): " + m2sdr_strerror(rc));
        _rx_stream.samplerate = rate;
        _tx_stream.samplerate = rate;
        if (_tx_stream.opened) {
            refreshTimedTxDefaults();
            resetTimedTxTimeline();
        }
        return;
    }

    /* Check if the requested sample rate is below 0.55 Msps and throw an exception if so */
    if (rate < 550000.0) {
        throw std::runtime_error("Sample rates below 0.55 Msps are not supported (limitation to be removed soon)");
    }

    SoapySDR::logf(SOAPY_SDR_DEBUG,
        "setSampleRate(%s, %ld, %g MHz)",
        dir2Str(direction),
        channel,
        rate / 1e6);

    uint32_t sample_rate = static_cast<uint32_t>(rate);

    if (isLiteEth()) {
        /* For Ethernet, if the sample rate is above 20 MSPS, switch to 8-bit mode. */
        if (rate > LITEETH_8BIT_THRESHOLD) {
            _bitMode = 8;
        } else {
            _bitMode = 16;
        }
    } else if (isLitePCIe() && rate > LITEPCIE_8BIT_THRESHOLD) {
        const PCIeCapability pcie_capability = get_pcie_capability(_dev);
        const bool pcie_x1_or_unknown =
            !pcie_capability.known || pcie_capability.lanes == 1;
        const bool streams_open = _rx_stream.opened || _tx_stream.opened;

        if (!_bitModeExplicit && pcie_x1_or_unknown && _bitMode != 8) {
            if (streams_open) {
                SoapySDR::logf(SOAPY_SDR_WARNING,
                    "PCIe sample rate %.2f MSPS on %s would use 8-bit sample packing, "
                    "but streams are already open; pass bitmode=8 or use a CS8 stream "
                    "before setupStream() to reduce DMA bandwidth",
                    rate / 1e6,
                    pcie_capability_to_string(pcie_capability).c_str());
            } else {
                _bitMode = 8;
                SoapySDR::logf(SOAPY_SDR_INFO,
                    "PCIe sample rate %.2f MSPS on %s defaults to 8-bit sample packing",
                    rate / 1e6,
                    pcie_capability_to_string(pcie_capability).c_str());
            }
        } else if (!_bitModeExplicit && pcie_capability.known && pcie_capability.lanes >= 2 && _bitMode != 16) {
            if (streams_open) {
                SoapySDR::logf(SOAPY_SDR_WARNING,
                    "PCIe sample rate %.2f MSPS on %s would keep 16-bit sample packing, "
                    "but streams are already open",
                    rate / 1e6,
                    pcie_capability_to_string(pcie_capability).c_str());
            } else {
                _bitMode = 16;
                SoapySDR::logf(SOAPY_SDR_INFO,
                    "PCIe sample rate %.2f MSPS on %s defaults to 16-bit sample packing",
                    rate / 1e6,
                    pcie_capability_to_string(pcie_capability).c_str());
            }
        } else if (_bitMode == 8) {
            SoapySDR::logf(SOAPY_SDR_INFO,
                "PCIe sample rate %.2f MSPS on %s is using 8-bit sample packing",
                rate / 1e6,
                pcie_capability_to_string(pcie_capability).c_str());
        } else if (pcie_capability.known && pcie_capability.lanes >= 2) {
            SoapySDR::logf(SOAPY_SDR_INFO,
                "PCIe sample rate %.2f MSPS on %s keeps 16-bit sample packing",
                rate / 1e6,
                pcie_capability_to_string(pcie_capability).c_str());
        } else {
            SoapySDR::logf(SOAPY_SDR_WARNING,
                "PCIe sample rate %.2f MSPS on %s keeps 16-bit sample packing; "
                "use bitmode=8 or a CS8 stream to reduce DMA bandwidth",
                rate / 1e6,
                pcie_capability_to_string(pcie_capability).c_str());
        }
    } else if (isLiteUSB() && !_bitModeExplicit) {
        const bool streams_open = _rx_stream.opened || _tx_stream.opened;
        /* The threshold is for two channels; one channel carries twice the rate. A standard
         * image runs the rates above 61.44 MSPS in 1T1R only. */
        const bool one_channel = (_channelModeHwApplied && _channelModeHw == 1) ||
                                 (rate > 61.44e6 && !_rfic_oversampling);
        const int bit_mode = (rate > LITEUSB_8BIT_THRESHOLD * (one_channel ? 2 : 1)) ? 8 : 16;

        /* A deferred rate chose the packing: the rate restored meanwhile must not change it. */
        if (_bitMode != bit_mode && _deferredSampleRate <= 0.0) {
            if (streams_open) {
                SoapySDR::logf(SOAPY_SDR_WARNING,
                    "USB sample rate %.2f MSPS would use %d-bit sample packing, but streams are "
                    "already open; pass bitmode=%d or use a matching stream format",
                    rate / 1e6, bit_mode, bit_mode);
            } else {
                _bitMode = bit_mode;
                SoapySDR::logf(SOAPY_SDR_INFO,
                    "USB sample rate %.2f MSPS defaults to %d-bit sample packing",
                    rate / 1e6, bit_mode);
            }
        }
    } else if (isLitePCIe() && !_bitModeExplicit && rate <= LITEPCIE_8BIT_THRESHOLD) {
        const bool streams_open = _rx_stream.opened || _tx_stream.opened;

        if (_bitMode != 16 && !streams_open)
            _bitMode = 16;
    }

    int64_t hw_sample_rate = static_cast<int64_t>(sample_rate);

    if (direction == SOAPY_SDR_TX) {
        _tx_stream.samplerate = rate;
        if (_tx_stream.opened) {
            /* Sample-to-time conversion changed; rebuild TX timeline on next write. */
            refreshTimedTxDefaults();
            resetTimedTxTimeline();
        }
    }
    if (direction == SOAPY_SDR_RX) {
        _rx_stream.samplerate = rate;
    }

    if (_sampleRateHwApplied &&
        _sampleRateHw == hw_sample_rate &&
        _sampleRateHwBitMode == _bitMode &&
        _sampleRateHwFirProfile == _ad9361_fir_profile) {
        setSampleMode();
        if (_autoBandwidth)
            setBandwidthUnlocked(direction, auto_bandwidth_from_sample_rate(rate * _auto_bw_scale));
        if (direction == SOAPY_SDR_RX && _rx_stream.opened) {
            _rx_stream.time0_ns = this->getHardwareTime("");
            _rx_stream.time0_count = _rx_stream.user_count;
            _rx_stream.time_valid = (_rx_stream.samplerate > 0.0);
            _rx_stream.last_time_ns = _rx_stream.time0_ns;
            _rx_stream.grid_valid = false;
            _rx_stream.time_warned = false;
        }
        return;
    }

#if USE_LITEETH
    LiteEthRfOpTimeout timeout("setSampleRate");
#endif
    /* Check and set FIR decimation/interpolation if actual rate is below 2.5 Msps */
    if (rate < 1250000.0) {
        SoapySDR::logf(SOAPY_SDR_DEBUG, "Setting FIR decimation/interpolation to 4 for rate %f < 1.25 Msps", rate);
        ad9361_phy->rx_fir_dec    = 4;
        ad9361_phy->tx_fir_int    = 4;
        ad9361_phy->bypass_rx_fir = 0;
        ad9361_phy->bypass_tx_fir = 0;
        AD9361_RXFIRConfig rx_fir_cfg = rx_fir_config_dec4;
        AD9361_TXFIRConfig tx_fir_cfg = tx_fir_config_int4;
        rx_fir_cfg.rx_dec = 4;
        tx_fir_cfg.tx_int = 4;
        ad9361_set_rx_fir_config(ad9361_phy, rx_fir_cfg);
        ad9361_set_tx_fir_config(ad9361_phy, tx_fir_cfg);
        ad9361_set_rx_fir_en_dis(ad9361_phy, 1);
        ad9361_set_tx_fir_en_dis(ad9361_phy, 1);
    }
    else if (rate < 2500000.0) {
        SoapySDR::logf(SOAPY_SDR_DEBUG, "Setting FIR decimation/interpolation to 2 for rate %f < 2.5 Msps", rate);
        ad9361_phy->rx_fir_dec    = 2;
        ad9361_phy->tx_fir_int    = 2;
        ad9361_phy->bypass_rx_fir = 0;
        ad9361_phy->bypass_tx_fir = 0;
        AD9361_RXFIRConfig rx_fir_cfg = rx_fir_config_dec2;
        AD9361_TXFIRConfig tx_fir_cfg = tx_fir_config_int2;
        rx_fir_cfg.rx_dec = 2;
        tx_fir_cfg.tx_int = 2;
        ad9361_set_rx_fir_config(ad9361_phy, rx_fir_cfg);
        ad9361_set_tx_fir_config(ad9361_phy, tx_fir_cfg);
        ad9361_set_rx_fir_en_dis(ad9361_phy, 1);
        ad9361_set_tx_fir_en_dis(ad9361_phy, 1);
    }
    else {
        /* Restore default FIR configs when above 2.5 Msps. */
        ad9361_phy->rx_fir_dec    = 1;
        ad9361_phy->tx_fir_int    = 1;
        ad9361_phy->bypass_rx_fir = 0;
        ad9361_phy->bypass_tx_fir = 0;
        AD9361_RXFIRConfig rx_fir_cfg;
        AD9361_TXFIRConfig tx_fir_cfg;
        std::string canonical;
        if (!select_ad9361_fir_profile_1x(_ad9361_fir_profile, rx_fir_cfg, tx_fir_cfg, canonical)) {
            throw std::runtime_error("Invalid cached ad9361_fir_profile: " + _ad9361_fir_profile);
        }
        ad9361_set_rx_fir_config(ad9361_phy, rx_fir_cfg);
        ad9361_set_tx_fir_config(ad9361_phy, tx_fir_cfg);
        ad9361_set_rx_fir_en_dis(ad9361_phy, 1);
        ad9361_set_tx_fir_en_dis(ad9361_phy, 1);
    }
#if USE_LITEETH
    timeout.throw_if_timed_out();
#endif

    bool sample_rate_applied = false;
    /* A standard image runs the rates above 61.44 MSPS in 1T1R only. While the RFIC is in 2T2R
     * and no stream is open, keep the rate for setupStream(): a single-channel stream switches
     * the RFIC to 1T1R and applies it. */
    const bool defer_to_1t1r = rate > 61.44e6 && !_rfic_oversampling &&
        !(_channelModeHwApplied && _channelModeHw == 1) &&
        !_rx_stream.opened && !_tx_stream.opened;
    if (defer_to_1t1r) {
        /* The streams keep the rate of the hardware until then: setupStream() restores it after
         * the 1T1R switch, then sets the deferred rate. */
        _deferredSampleRate = rate;
        if (_sampleRateHwApplied)
            _rx_stream.samplerate = _tx_stream.samplerate = static_cast<double>(_sampleRateHw);
        SoapySDR::logf(SOAPY_SDR_INFO,
            "Sample rate %.2f MSPS needs 1T1R on this gateware: applied when a single-channel "
            "stream is set up", rate / 1e6);
    } else {
        int rc = m2sdr_set_sample_rate(_dev, hw_sample_rate);
        if (rc != 0) {
            SoapySDR::logf(SOAPY_SDR_ERROR, "m2sdr_set_sample_rate failed: %s", m2sdr_strerror(rc));
        } else {
            _deferredSampleRate = 0.0;
            _sampleRateHwApplied = true;
            _sampleRateHw = hw_sample_rate;
            _sampleRateHwBitMode = _bitMode;
            _sampleRateHwFirProfile = _ad9361_fir_profile;
            sample_rate_applied = true;
        }
    }

    /* Program the timed-TX gate pipeline offset so a calibrated air-time X puts the signal on air
     * at X. Gated on the header module being present (probed at construction) so the gate CSR is
     * never written on a bitstream that lacks it. Auto (_tx_offset_ns < 0) derives the offset from
     * the deterministic gate+DMA pipeline latency (M2SDR_TX_PIPELINE_CYCLES) scaled to the active
     * rate; an explicit tx_offset device arg overrides. See applyTxGateOffset(). */
    if (sample_rate_applied)
        applyTxGateOffset(rate);
#if USE_LITEETH
    timeout.throw_if_timed_out();
#endif

    if (_autoBandwidth && sample_rate_applied)
        setBandwidthUnlocked(direction, auto_bandwidth_from_sample_rate(rate * _auto_bw_scale));

    /* Finally, update the sample mode (bit depth) based on the new configuration. */
    setSampleMode();

    if (direction == SOAPY_SDR_RX && _rx_stream.opened) {
        _rx_stream.time0_ns = this->getHardwareTime("");
        _rx_stream.time0_count = _rx_stream.user_count;
        _rx_stream.time_valid = (_rx_stream.samplerate > 0.0);
        _rx_stream.last_time_ns = _rx_stream.time0_ns;
        _rx_stream.grid_valid = false;
        _rx_stream.time_warned = false;
    }
}


double SoapyLiteXM2SDR::getSampleRate(
    const int direction,
    const size_t) const {

    std::lock_guard<std::mutex> lock(_mutex);

    /* RX/TX rates are always programmed together; m2sdr_get_sample_rate()
     * reports the stream rate. */
    int64_t sample_rate = 0;

    /* Requested, applied when a single-channel stream is set up (see setSampleRate()). */
    if (_deferredSampleRate > 0.0)
        return _deferredSampleRate;

#if USE_LITEETH
    LiteEthRfOpTimeout timeout("getSampleRate");
#endif
    int rc = m2sdr_get_sample_rate(_dev, &sample_rate);
#if USE_LITEETH
    timeout.throw_if_timed_out();
#endif
    if (rc != M2SDR_ERR_OK) {
        SoapySDR::logf(SOAPY_SDR_ERROR,
            "m2sdr_get_sample_rate failed: %s", m2sdr_strerror(rc));
        return 0.0;
    }

    /* refclk_ppm_mode=rfic: the AD9361 works from the real reference frequency, and its baseband PLL
     * reaches the requested rate only to a fraction of a Hz, which the integer readback shows as 1 Hz
     * less or more. Report the requested rate: applications compare it with what they asked for
     * (srsRAN 4G refuses a rate that is not an exact multiple of its base rate). */
    if (_refclk_ppm_rfic) {
        const double requested = (direction == SOAPY_SDR_TX) ? _tx_stream.samplerate : _rx_stream.samplerate;
        if (requested > 0.0 && std::fabs(static_cast<double>(sample_rate) - requested) <= 2.0)
            return requested;
    }

    return static_cast<double>(sample_rate);
}

std::vector<double> SoapyLiteXM2SDR::listSampleRates(
    const int /*direction*/,
    const size_t /*channel*/) const {
    std::vector<double> sampleRates;

    if (usesRficBackend())
        return rficBackendRates();

    /* Standard SampleRates */
    sampleRates.push_back(1.0e6);     /*      1 MSPS. */
    sampleRates.push_back(2.5e6);     /*    2.5 MSPS. */
    sampleRates.push_back(5.0e6);     /*      5 MSPS. */
    sampleRates.push_back(10.0e6);    /*     10 MSPS. */
    sampleRates.push_back(20.0e6);    /*     20 MSPS. */

    /* LTE / 5G NR SampleRates */
    sampleRates.push_back(1.92e6);    /*  1.92 MSPS (LTE 1.4 MHz BW). */
    sampleRates.push_back(3.84e6);    /*  3.84 MSPS (LTE 3 MHz BW).   */
    sampleRates.push_back(7.68e6);    /*  7.68 MSPS (LTE 5 MHz BW).   */
    sampleRates.push_back(15.36e6);   /* 15.36 MSPS (LTE 10 MHz BW).  */
    sampleRates.push_back(23.04e6);   /* 23.04 MSPS (LTE 15 MHz BW).  */
    sampleRates.push_back(30.72e6);   /* 30.72 MSPS (LTE 20 MHz BW).  */
    sampleRates.push_back(61.44e6);   /* 61.44 MSPS (LTE 40 MHz BW via 2x 20 MHz CA, 5G NR 50 MHz BW). */
    sampleRates.push_back(122.88e6);  /* 122.88 MSPS (LTE 80 MHz BW via 4x 20 MHz CA, 5G NR 100 MHz BW). */

    /* Return supported SampleRates */
    return sampleRates;
}

SoapySDR::RangeList SoapyLiteXM2SDR::getSampleRateRange(
    const int /*direction*/,
    const size_t  /*channel*/) const {
    SoapySDR::RangeList results;
    if (usesRficBackend()) {
        if (_rfic.sample_rate_count == 0) {
            results.push_back(SoapySDR::Range(static_cast<double>(_rfic.sample_rate_min),
                static_cast<double>(_rfic.sample_rate_max)));
            return results;
        }
        for (double r : rficBackendRates())
            results.push_back(SoapySDR::Range(r, r));
        return results;
    }
    results.push_back(SoapySDR::Range(0.55e6, 122.88e6));
    return results;
}

/***************************************************************************************************
*                                        Stream API
***************************************************************************************************/

std::vector<std::string> SoapyLiteXM2SDR::getStreamFormats(
    const int /*direction*/,
    const size_t /*channel*/) const {
    std::vector<std::string> formats;
    formats.push_back(SOAPY_SDR_CF32);
    formats.push_back(SOAPY_SDR_CS16);
    formats.push_back(SOAPY_SDR_CS8);
    return formats;
}

/***************************************************************************************************
 *                                      Bandwidth API
 **************************************************************************************************/

void SoapyLiteXM2SDR::setBandwidthUnlocked(
    const int direction,
    const double bw)
{
    if (bw == 0.0)
        return;

    uint32_t bwi = static_cast<uint32_t>(bw);

    if (direction == SOAPY_SDR_TX)
        _tx_stream.bandwidth = bw;
    if (direction == SOAPY_SDR_RX)
        _rx_stream.bandwidth = bw;

    if (_bandwidthHwApplied && _bandwidthHw == bwi)
        return;

#if USE_LITEETH
    LiteEthRfOpTimeout timeout("setBandwidth");
#endif
    int rc = m2sdr_set_bandwidth(_dev, bwi);
    if (rc != 0) {
        SoapySDR::logf(SOAPY_SDR_ERROR, "m2sdr_set_bandwidth failed: %s", m2sdr_strerror(rc));
    } else {
        _bandwidthHwApplied = true;
        _bandwidthHw = bwi;
    }
#if USE_LITEETH
    timeout.throw_if_timed_out();
#endif
}

void SoapyLiteXM2SDR::setBandwidth(
    const int direction,
    const size_t /*channel*/,
    const double bw)
{
    std::lock_guard<std::mutex> lock(_mutex);

    setBandwidthUnlocked(direction, bw);
}

double SoapyLiteXM2SDR::getBandwidth(
    const int direction,
    const size_t /*channel*/) const {

    uint32_t bw = 0;

    if (usesRficBackend())
        return direction == SOAPY_SDR_TX ? _tx_stream.bandwidth : _rx_stream.bandwidth;

    if (direction == SOAPY_SDR_TX) {
#if USE_LITEETH
        LiteEthRfOpTimeout timeout("getBandwidth(TX)");
#endif
        ad9361_get_tx_rf_bandwidth(ad9361_phy, &bw);
#if USE_LITEETH
        timeout.throw_if_timed_out();
#endif
    }
    if (direction == SOAPY_SDR_RX) {
#if USE_LITEETH
        LiteEthRfOpTimeout timeout("getBandwidth(RX)");
#endif
        ad9361_get_rx_rf_bandwidth(ad9361_phy, &bw);
#if USE_LITEETH
        timeout.throw_if_timed_out();
#endif
    }

    return static_cast<double>(bw);
}

SoapySDR::RangeList SoapyLiteXM2SDR::getBandwidthRange(
    const int /*direction*/,
    const size_t /*channel*/) const {
    SoapySDR::RangeList results;
    if (usesRficBackend()) {
        results.push_back(SoapySDR::Range(_rfic.bandwidth_min, _rfic.bandwidth_max));
        return results;
    }
        /* AD9361 supports a bandwidth range from 200 kHz to 56 MHz. */
        results.push_back(SoapySDR::Range(0.2e6, 56.0e6));
    return results;
}

/***************************************************************************************************
 *                                   Clocking API
 **************************************************************************************************/

#ifdef CSR_SI5351_BASE
/* Select the precomputed SI5351 register table for a reference topology. */
static void select_si5351_config(const std::string &source, int64_t refclk_hz,
                                 const uint8_t (**config)[2], size_t *length)
{
    if (source == "internal") {
        if (refclk_hz == 40000000) {
            *config = si5351_xo_40m_config;
            *length = sizeof(si5351_xo_40m_config)/sizeof(si5351_xo_40m_config[0]);
        } else {
            *config = si5351_xo_38p4m_config;
            *length = sizeof(si5351_xo_38p4m_config)/sizeof(si5351_xo_38p4m_config[0]);
        }
    } else {
        if (refclk_hz == 40000000) {
            *config = si5351_clkin_10m_40m_config;
            *length = sizeof(si5351_clkin_10m_40m_config)/sizeof(si5351_clkin_10m_40m_config[0]);
        } else {
            *config = si5351_clkin_10m_38p4m_config;
            *length = sizeof(si5351_clkin_10m_38p4m_config)/sizeof(si5351_clkin_10m_38p4m_config[0]);
        }
    }
}
#endif

/* Reconfigure the SI5351 for the selected canonical reference source. */
void SoapyLiteXM2SDR::applyClockSource(const std::string &source)
{
#ifdef CSR_SI5351_BASE
    if (!m2sdr_board_has_si5351(_dev)) {
        /* Fixed RFIC reference on the board. */
        if (source != "internal")
            throw std::runtime_error("clock source " + source + ": this board has no SI5351, only internal");
        return;
    }
    /* Reference input of the SI5351: its XO (SI5351B), or the CLKIN of the SI5351C, fed
     * by the uFL connector or by the FPGA. */
    auto select_input = [this](const std::string &input) {
        uint32_t control = SI5351B_VERSION * (1 << CSR_SI5351_CONTROL_VERSION_OFFSET);

        if (input == "external")
            control = SI5351C_VERSION               * (1 << CSR_SI5351_CONTROL_VERSION_OFFSET) |
                      SI5351C_10MHZ_CLK_IN_FROM_UFL * (1 << CSR_SI5351_CONTROL_CLKIN_SRC_OFFSET);
        else if (input == "fpga")
            control = SI5351C_VERSION               * (1 << CSR_SI5351_CONTROL_VERSION_OFFSET) |
                      SI5351C_10MHZ_CLK_IN_FROM_PLL * (1 << CSR_SI5351_CONTROL_CLKIN_SRC_OFFSET);
        litex_m2sdr_writel(_dev, CSR_SI5351_CONTROL_ADDR, control);
    };

    if (source != "internal" && source != "external" && source != "fpga")
        throw std::runtime_error("Unsupported clock_source '" + source + "' (supported: internal, external, fpga)");
    select_input(source);

    /* With no clock on its CLKIN, the SI5351C would leave the AD9361 without a reference,
     * and every operation on it would time out: checked before the SI5351 is programmed,
     * so that a refused source leaves the clocks as they were. */
    if (source != "internal" &&
        !m2sdr_si5351_i2c_clkin_present((void *)(intptr_t)_fd, SI5351_I2C_ADDR)) {
        select_input(_clock_source);
        throw std::runtime_error(source == "external" ?
            "clock source 'external': no 10 MHz reference on the uFL input" :
            "clock source 'fpga': no 10 MHz from the FPGA");
    }

    const uint8_t (*config)[2];
    size_t length;
    select_si5351_config(source, _refclk_hz, &config, &length);
    if (!m2sdr_si5351_i2c_config_checked((void *)(intptr_t)_fd, SI5351_I2C_ADDR,
        config, length))
        throw std::runtime_error("SI5351 " + source + " config failed");
    m2sdr_si5351_pllb_state_from_config(&_si5351_pllb, config, length);

    /* Compensate the measured reference error by trimming the PLL feedback
     * away from the nominal table, correcting the AD9361 reference and all
     * derived clocks together. */
    if (_refclk_ppm != 0.0 && !_refclk_ppm_rfic) {
        SoapySDR::logf(SOAPY_SDR_INFO, "Trimming SI5351 PLL by %.3f ppm", _refclk_ppm);
        if (!m2sdr_si5351_i2c_trim_pllb_ppm((void *)(intptr_t)_fd, SI5351_I2C_ADDR,
            config, length, _refclk_ppm, &_si5351_pllb, nullptr))
            throw std::runtime_error("SI5351 PLL ppm trim failed");
    }
#else
    (void)source;
#endif
}

std::vector<std::string> SoapyLiteXM2SDR::listClockSources(void) const
{
    if (!m2sdr_board_has_si5351(_dev))
        return {"internal"}; /* Fixed RFIC reference on the board. */
    return {"internal", "external", "fpga"};
}

void SoapyLiteXM2SDR::setClockSource(const std::string &source)
{
    std::string canonical = canonical_clock_source(source);

    std::lock_guard<std::mutex> lock(_mutex);
    if (canonical == _clock_source)
        return;
    /* Reconfiguring the SI5351 glitches the RFIC reference clock; only
     * allow it while no stream is open. */
    if (_rx_stream.opened || _tx_stream.opened)
        throw std::runtime_error(
            "setClockSource: close RX/TX streams before changing the clock source");
    /* Throws, with the clocks left as they were, when the source has no reference: an
     * application such as SigDigger asks for the external one on every device that lists
     * it, and carries on when it is refused. */
    applyClockSource(canonical);
    _clock_source = canonical;
}

std::string SoapyLiteXM2SDR::getClockSource(void) const
{
    return _clock_source;
}

std::vector<std::string> SoapyLiteXM2SDR::listTimeSources(void) const
{
    std::vector<std::string> sources = {"internal"};

    if (has_eth_ptp_support(_dev))
        sources.push_back("ptp");

    return sources;
}

void SoapyLiteXM2SDR::setTimeSource(const std::string &source)
{
    if (source == "internal") {
        if (!has_eth_ptp_support(_dev))
            return;
    } else if (source != "ptp") {
        throw std::runtime_error("Unsupported time source: " + source);
    }

    if (!has_eth_ptp_support(_dev))
        throw std::runtime_error("PTP time source is not available on this bitstream");

    struct m2sdr_ptp_discipline_config cfg;
    int rc = m2sdr_get_ptp_discipline_config(_dev, &cfg);
    if (rc != 0)
        throw std::runtime_error("m2sdr_get_ptp_discipline_config() failed: " + std::string(m2sdr_strerror(rc)));

    cfg.enable = (source == "ptp");

    rc = m2sdr_set_ptp_discipline_config(_dev, &cfg);
    if (rc != 0)
        throw std::runtime_error("m2sdr_set_ptp_discipline_config() failed: " + std::string(m2sdr_strerror(rc)));
}

std::string SoapyLiteXM2SDR::getTimeSource(void) const
{
    if (!has_eth_ptp_support(_dev))
        return "internal";

    struct m2sdr_ptp_status status;
    int rc = m2sdr_get_ptp_status(_dev, &status);
    if (rc != 0)
        throw std::runtime_error("m2sdr_get_ptp_status() failed: " + std::string(m2sdr_strerror(rc)));

    return status.enabled ? "ptp" : "internal";
}

/***************************************************************************************************
 *                                    Time API
 **************************************************************************************************/

bool SoapyLiteXM2SDR::hasHardwareTime(const std::string &) const {
    return true;
}

long long SoapyLiteXM2SDR::getHardwareTime(const std::string &) const
{
    uint64_t time_ns = 0;
    int rc = m2sdr_get_time(_dev, &time_ns);

    if (rc != 0)
        throw std::runtime_error("m2sdr_get_time() failed: " + std::string(m2sdr_strerror(rc)));

    SoapySDR::logf(SOAPY_SDR_DEBUG, "Hardware time (ns): %lld", static_cast<long long>(time_ns));
    return static_cast<long long>(time_ns);
}

void SoapyLiteXM2SDR::setHardwareTime(const long long timeNs, const std::string &)
{
    int rc = m2sdr_set_time(_dev, static_cast<uint64_t>(timeNs));

    if (rc != 0)
        throw std::runtime_error("m2sdr_set_time() failed: " + std::string(m2sdr_strerror(rc)));

    SoapySDR::logf(SOAPY_SDR_DEBUG, "Hardware time set to (ns): %lld", timeNs);
}

/***************************************************************************************************
 *                                    Sensors API
 **************************************************************************************************/

/* Report whether the selected RFIC reference is present and locked. */
bool SoapyLiteXM2SDR::referenceLocked(void) const
{
    /* The internal XO free-runs: report it locked like other AD936x SDRs. */
    if (_clock_source == "internal")
        return true;

#ifdef CSR_SI5351_BASE
    if (m2sdr_board_has_si5351(_dev)) {
        /* SI5351 status register 0: SYS_INIT (bit 7) reports the device
         * still initializing, LOS_CLKIN (bit 4) a missing 10 MHz CLKIN.
         * The PLL loss-of-lock bits are ignored: the unused PLL reports a
         * permanent loss-of-lock. */
        uint8_t status = 0;
        if (!m2sdr_si5351_i2c_read((void *)(intptr_t)_fd, SI5351_I2C_ADDR,
                                   0x00, &status, 1, true))
            return false;
        if (status & ((1 << 7) | (1 << 4)))
            return false;
    }
#endif

    /* Fold in the FPGA clk10 discipline state when the loop is active. */
    if (_clock_source == "fpga") {
        struct m2sdr_ptp_clock10_status st;
        if (m2sdr_get_ptp_clock10_status(_dev, &st) == M2SDR_ERR_OK && st.active)
            return st.reference_locked && st.clock_locked;
    }

    return true;
}

std::vector<std::string> SoapyLiteXM2SDR::listSensors(
    const int /*direction*/,
    const size_t /*channel*/) const {
    /* Registers of the AD9361: not on the boards with another RFIC. */
    if (usesRficBackend())
        return {};
    return {"lo_locked"};
}

SoapySDR::ArgInfo SoapyLiteXM2SDR::getSensorInfo(
    const int direction,
    const size_t /*channel*/,
    const std::string &key) const {
    if (key == "lo_locked") {
        SoapySDR::ArgInfo info;
        info.key         = "lo_locked";
        info.name        = (direction == SOAPY_SDR_RX) ? "RX LO lock" : "TX LO lock";
        info.value       = "false";
        info.description = "AD9361 RF synthesizer VCO lock detect";
        info.type        = SoapySDR::ArgInfo::BOOL;
        return info;
    }
    return getSensorInfo(key);
}

std::string SoapyLiteXM2SDR::readSensor(
    const int direction,
    const size_t /*channel*/,
    const std::string &key) const {
    if (key == "lo_locked" && !usesRficBackend()) {
        /* Both channels share the AD9361 RX/TX synthesizers. */
        uint16_t reg = (direction == SOAPY_SDR_RX) ?
            REG_RX_CP_OVERRANGE_VCO_LOCK : REG_TX_CP_OVERRANGE_VCO_LOCK;
        uint8_t val = 0;
        if (!m2sdr_ad9361_spi_read_checked((void *)(intptr_t)_fd, reg, &val))
            return "false";
        return (val & VCO_LOCK) ? "true" : "false";
    }
    /* Board-level sensors stay readable through the channel API. */
    return readSensor(key);
}

std::vector<std::string> SoapyLiteXM2SDR::listSensors(void) const {
    std::vector<std::string> sensors;
    struct m2sdr_fpga_sensors fpga;
    if (m2sdr_get_fpga_sensors(_dev, &fpga) == M2SDR_ERR_OK) { /* Not on all the boards. */
        sensors.push_back("fpga_temp");
        sensors.push_back("fpga_vccint");
        sensors.push_back("fpga_vccaux");
        sensors.push_back("fpga_vccbram");
    }
    if (!usesRficBackend())
        sensors.push_back("ad9361_temp");
    sensors.push_back("ref_locked");
    if (has_eth_ptp_support(_dev)) {
        sensors.push_back("ptp_locked");
        sensors.push_back("ptp_time_locked");
        sensors.push_back("ptp_holdover");
        sensors.push_back("ptp_state");
        sensors.push_back("ptp_master_ip");
        sensors.push_back("ptp_master_clock_id");
        sensors.push_back("ptp_master_port");
        sensors.push_back("ptp_master_port_id");
        sensors.push_back("ptp_last_error_ns");
    }
    if (isLiteEth()) {
        sensors.push_back("liteeth_rx_buffers");
        sensors.push_back("liteeth_rx_ring_full_events");
        sensors.push_back("liteeth_rx_flushes");
        sensors.push_back("liteeth_rx_flush_bytes");
        sensors.push_back("liteeth_rx_kernel_drops");
        sensors.push_back("liteeth_rx_source_drops");
        sensors.push_back("liteeth_rx_timeout_recoveries");
        sensors.push_back("liteeth_rx_recv_errors");
        sensors.push_back("liteeth_tx_buffers");
        sensors.push_back("liteeth_tx_bytes");
        sensors.push_back("liteeth_tx_send_errors");
        sensors.push_back("liteeth_udp_rcvbuf_requested");
        sensors.push_back("liteeth_udp_rcvbuf_actual");
        sensors.push_back("liteeth_udp_sndbuf_requested");
        sensors.push_back("liteeth_udp_sndbuf_actual");
        sensors.push_back("liteeth_vrt_packets");
        sensors.push_back("liteeth_vrt_sequence_gaps");
        sensors.push_back("liteeth_vrt_packets_lost");
    }
    return sensors;
}

SoapySDR::ArgInfo SoapyLiteXM2SDR::getSensorInfo(
    const std::string &key) const {
    SoapySDR::ArgInfo info;

    std::size_t dash = key.find("_");
    if (dash < std::string::npos) {
        std::string deviceStr = key.substr(0, dash);
        std::string sensorStr = key.substr(dash + 1);

        /* FPGA Sensors */
#ifdef CSR_XADC_BASE
        if (deviceStr == "fpga") {
            /* Temp. */
            if (sensorStr == "temp") {
                info.key         = "temp";
                info.value       = "0.0";
                info.units       = "°C";
                info.description = "FPGA temperature";
                info.type        = SoapySDR::ArgInfo::FLOAT;
            /* VCCINT. */
            } else if (sensorStr == "vccint") {
                info.key         = "vccint";
                info.value       = "0.0";
                info.units       = "V";
                info.description = "FPGA internal supply voltage";
                info.type        = SoapySDR::ArgInfo::FLOAT;
            /* VCCAUX. */
            } else if (sensorStr == "vccaux") {
                info.key         = "vccaux";
                info.value       = "0.0";
                info.units       = "V";
                info.description = "FPGA auxiliary supply voltage";
                info.type        = SoapySDR::ArgInfo::FLOAT;
            /* VCCBRAM. */
            } else if (sensorStr == "vccbram") {
                info.key         = "vccbram";
                info.value       = "0.0";
                info.units       = "V";
                info.description = "FPGA block RAM supply voltage";
                info.type        = SoapySDR::ArgInfo::FLOAT;
            } else {
                throw std::runtime_error("SoapyLiteXM2SDR::getSensorInfo(" + key + ") unknown sensor");
            }
            return info;
        }
#endif
        /* AD9361 Sensors */
        if (deviceStr == "ad9361") {
            /* Temp. */
            if (sensorStr == "temp") {
                info.key         = "temp";
                info.value       = "0.0";
                info.units       = "°C";
                info.description = "AD9361 temperature";
                info.type        = SoapySDR::ArgInfo::FLOAT;
            } else {
                throw std::runtime_error("SoapyLiteXM2SDR::getSensorInfo(" + key + ") unknown sensor");
            }
            return info;
        }

        /* Reference Sensors */
        if (deviceStr == "ref") {
            if (sensorStr == "locked") {
                info.key         = "locked";
                info.value       = "false";
                info.description = "RFIC reference clock locked";
                info.type        = SoapySDR::ArgInfo::BOOL;
            } else {
                throw std::runtime_error("SoapyLiteXM2SDR::getSensorInfo(" + key + ") unknown sensor");
            }
            return info;
        }

        if (deviceStr == "ptp") {
            if (sensorStr == "locked") {
                info.key         = "locked";
                info.value       = "false";
                info.description = "LiteEth PTP core locked to a master";
                info.type        = SoapySDR::ArgInfo::BOOL;
            } else if (sensorStr == "time_locked") {
                info.key         = "time_locked";
                info.value       = "false";
                info.description = "Board time within the PTP lock window";
                info.type        = SoapySDR::ArgInfo::BOOL;
            } else if (sensorStr == "holdover") {
                info.key         = "holdover";
                info.value       = "false";
                info.description = "PTP discipline running in holdover";
                info.type        = SoapySDR::ArgInfo::BOOL;
            } else if (sensorStr == "state") {
                info.key         = "state";
                info.value       = "manual";
                info.description = "PTP discipline state machine";
                info.type        = SoapySDR::ArgInfo::STRING;
            } else if (sensorStr == "master_ip") {
                info.key         = "master_ip";
                info.value       = "0.0.0.0";
                info.description = "Current PTP master IPv4 address";
                info.type        = SoapySDR::ArgInfo::STRING;
            } else if (sensorStr == "master_clock_id") {
                info.key         = "master_clock_id";
                info.value       = "0000000000000000";
                info.description = "Current PTP master clockIdentity";
                info.type        = SoapySDR::ArgInfo::STRING;
            } else if (sensorStr == "master_port") {
                info.key         = "master_port";
                info.value       = "0";
                info.description = "Current PTP master portNumber";
                info.type        = SoapySDR::ArgInfo::INT;
            } else if (sensorStr == "master_port_id") {
                info.key         = "master_port_id";
                info.value       = "0000000000000000:0";
                info.description = "Current PTP master sourcePortIdentity";
                info.type        = SoapySDR::ArgInfo::STRING;
            } else if (sensorStr == "last_error_ns") {
                info.key         = "last_error_ns";
                info.value       = "0";
                info.description = "Last signed PTP minus board-time error in nanoseconds";
                info.type        = SoapySDR::ArgInfo::INT;
            } else {
                throw std::runtime_error("SoapyLiteXM2SDR::getSensorInfo(" + key + ") unknown sensor");
            }
            return info;
        }

        if (deviceStr == "liteeth" && isLiteEth()) {
            info.key = sensorStr;
            info.value = "0";
            info.type = SoapySDR::ArgInfo::INT;
            if (sensorStr == "rx_buffers") {
                info.description = "Complete LiteEth UDP RX buffers assembled in userspace";
            } else if (sensorStr == "rx_ring_full_events") {
                info.description = "LiteEth UDP RX process calls that found the userspace ring full";
            } else if (sensorStr == "rx_flushes") {
                info.description = "LiteEth UDP RX stale-data flush events";
            } else if (sensorStr == "rx_flush_bytes") {
                info.description = "Bytes discarded by LiteEth UDP RX stale-data flushes";
            } else if (sensorStr == "rx_kernel_drops") {
                info.description = "Kernel-reported UDP RX queue drops from SO_RXQ_OVFL";
            } else if (sensorStr == "rx_source_drops") {
                info.description = "LiteEth UDP RX packets discarded by source-IP filtering";
            } else if (sensorStr == "rx_timeout_recoveries") {
                info.description = "LiteEth RX timeout recovery cycles";
            } else if (sensorStr == "rx_recv_errors") {
                info.description = "LiteEth UDP RX socket receive errors";
            } else if (sensorStr == "tx_buffers") {
                info.description = "Complete LiteEth UDP TX buffers submitted by userspace";
            } else if (sensorStr == "tx_bytes") {
                info.description = "LiteEth UDP TX payload bytes submitted by userspace";
            } else if (sensorStr == "tx_send_errors") {
                info.description = "LiteEth UDP TX socket send errors";
            } else if (sensorStr == "udp_rcvbuf_requested") {
                info.description = "Requested LiteEth UDP SO_RCVBUF size in bytes";
            } else if (sensorStr == "udp_rcvbuf_actual") {
                info.description = "Actual Linux LiteEth UDP SO_RCVBUF size in bytes";
            } else if (sensorStr == "udp_sndbuf_requested") {
                info.description = "Requested LiteEth UDP SO_SNDBUF size in bytes";
            } else if (sensorStr == "udp_sndbuf_actual") {
                info.description = "Actual Linux LiteEth UDP SO_SNDBUF size in bytes";
            } else if (sensorStr == "vrt_packets") {
                info.description = "LiteEth VRT RX packets accepted by the Soapy parser";
            } else if (sensorStr == "vrt_sequence_gaps") {
                info.description = "LiteEth VRT RX packet-count discontinuities";
            } else if (sensorStr == "vrt_packets_lost") {
                info.description = "Modulo-16 LiteEth VRT RX packets skipped across sequence gaps";
            } else {
                throw std::runtime_error("SoapyLiteXM2SDR::getSensorInfo(" + key + ") unknown sensor");
            }
            return info;
        }

        throw std::runtime_error("SoapyLiteXM2SDR::getSensorInfo(" + key + ") unknown device");
    }
    throw std::runtime_error("SoapyLiteXM2SDR::getSensorInfo(" + key + ") unknown key");
}

std::string SoapyLiteXM2SDR::readSensor(
    const std::string &key) const {
    std::string sensorValue;

    std::size_t dash = key.find("_");
    if (dash < std::string::npos) {
        std::string deviceStr = key.substr(0, dash);
        std::string sensorStr = key.substr(dash + 1);

         /* FPGA Sensors */
#ifdef CSR_XADC_BASE
        if (deviceStr == "fpga") {
            struct m2sdr_fpga_sensors sensors;
            if (m2sdr_get_fpga_sensors(_dev, &sensors) != 0) {
                throw std::runtime_error("SoapyLiteXM2SDR::readSensor(" + key + ") failed");
            }
            /* Temp. */
            if (sensorStr == "temp") {
                sensorValue = std::to_string(sensors.temperature_c);
            /* VCCINT. */
            } else if (sensorStr == "vccint") {
                sensorValue = std::to_string(sensors.vccint_v);
            /* VCCAUX. */
            } else if (sensorStr == "vccaux") {
                sensorValue = std::to_string(sensors.vccaux_v);
            /* VCCBRAM. */
            } else if (sensorStr == "vccbram") {
                sensorValue = std::to_string(sensors.vccbram_v);
            } else {
                throw std::runtime_error("SoapyLiteXM2SDR::getSensorInfo(" + key + ") unknown sensor");
            }
            return sensorValue;
        }
#endif
        /* AD9361 Sensors */
        if (deviceStr == "ad9361") {
            /* Temp. */
            if (sensorStr == "temp") {
                if (!ad9361_phy)
                    throw std::runtime_error("SoapyLiteXM2SDR::readSensor(" + key + "): no AD9361");
                sensorValue = std::to_string(ad9361_get_temp(ad9361_phy)/1000); /* FIXME/CHECKME*/
            } else {
                throw std::runtime_error("SoapyLiteXM2SDR::getSensorInfo(" + key + ") unknown sensor");
            }
            return sensorValue;
        }

        /* Reference Sensors */
        if (deviceStr == "ref") {
            if (sensorStr == "locked") {
                return referenceLocked() ? "true" : "false";
            }
            throw std::runtime_error("SoapyLiteXM2SDR::readSensor(" + key + ") unknown sensor");
        }

        if (deviceStr == "ptp") {
            struct m2sdr_ptp_status status;
            if (m2sdr_get_ptp_status(_dev, &status) != 0)
                throw std::runtime_error("SoapyLiteXM2SDR::readSensor(" + key + ") failed");

            if (sensorStr == "locked") {
                sensorValue = status.ptp_locked ? "true" : "false";
            } else if (sensorStr == "time_locked") {
                sensorValue = status.time_locked ? "true" : "false";
            } else if (sensorStr == "holdover") {
                sensorValue = status.holdover ? "true" : "false";
            } else if (sensorStr == "state") {
                sensorValue = ptp_state_to_string(status.state);
            } else if (sensorStr == "master_ip") {
                sensorValue = ptp_ipv4_to_string(status.master_ip);
            } else if (sensorStr == "master_clock_id") {
                char buf[32];
                std::snprintf(buf, sizeof(buf), "%016" PRIx64, status.master_port.clock_id);
                sensorValue = buf;
            } else if (sensorStr == "master_port") {
                sensorValue = std::to_string(status.master_port.port_number);
            } else if (sensorStr == "master_port_id") {
                sensorValue = ptp_port_identity_to_string(status.master_port);
            } else if (sensorStr == "last_error_ns") {
                sensorValue = std::to_string(status.last_error_ns);
            } else {
                throw std::runtime_error("SoapyLiteXM2SDR::getSensorInfo(" + key + ") unknown sensor");
            }
            return sensorValue;
        }

        if (deviceStr == "liteeth" && isLiteEth()) {
            if (sensorStr == "rx_buffers") {
                sensorValue = std::to_string(_udp.rx_buffers);
            } else if (sensorStr == "rx_ring_full_events") {
                sensorValue = std::to_string(_udp.rx_ring_full_events);
            } else if (sensorStr == "rx_flushes") {
                sensorValue = std::to_string(_udp.rx_flushes);
            } else if (sensorStr == "rx_flush_bytes") {
                sensorValue = std::to_string(_udp.rx_flush_bytes);
            } else if (sensorStr == "rx_kernel_drops") {
                sensorValue = std::to_string(_udp.rx_kernel_drops);
            } else if (sensorStr == "rx_source_drops") {
                sensorValue = std::to_string(_udp.rx_source_drops);
            } else if (sensorStr == "rx_timeout_recoveries") {
                sensorValue = std::to_string(_rx_stream.rx_timeout_recoveries);
            } else if (sensorStr == "rx_recv_errors") {
                sensorValue = std::to_string(_udp.rx_recv_errors);
            } else if (sensorStr == "tx_buffers") {
                sensorValue = std::to_string(_udp.tx_buffers);
            } else if (sensorStr == "tx_bytes") {
                sensorValue = std::to_string(_udp.tx_bytes);
            } else if (sensorStr == "tx_send_errors") {
                sensorValue = std::to_string(_udp.tx_send_errors);
            } else if (sensorStr == "udp_rcvbuf_requested") {
                sensorValue = std::to_string(_udp.so_rcvbuf_bytes);
            } else if (sensorStr == "udp_rcvbuf_actual") {
                int value = 0;
                (void)liteeth_udp_get_so_rcvbuf(const_cast<struct liteeth_udp_ctrl *>(&_udp), &value);
                sensorValue = std::to_string(value);
            } else if (sensorStr == "udp_sndbuf_requested") {
                sensorValue = std::to_string(_udp.so_sndbuf_bytes);
            } else if (sensorStr == "udp_sndbuf_actual") {
                int value = 0;
                (void)liteeth_udp_get_so_sndbuf(const_cast<struct liteeth_udp_ctrl *>(&_udp), &value);
                sensorValue = std::to_string(value);
            } else if (sensorStr == "vrt_packets") {
                sensorValue = std::to_string(_rx_stream.vrt_packets);
            } else if (sensorStr == "vrt_sequence_gaps") {
                sensorValue = std::to_string(_rx_stream.vrt_sequence_gaps);
            } else if (sensorStr == "vrt_packets_lost") {
                sensorValue = std::to_string(_rx_stream.vrt_packets_lost);
            } else {
                throw std::runtime_error("SoapyLiteXM2SDR::getSensorInfo(" + key + ") unknown sensor");
            }
            return sensorValue;
        }

        throw std::runtime_error("SoapyLiteXM2SDR::getSensorInfo(" + key + ") unknown device");
    }
    throw std::runtime_error("SoapyLiteXM2SDR::getSensorInfo(" + key + ") unknown key");
}

/***************************************************************************************************
 *                                    Settings API
 **************************************************************************************************/

SoapySDR::ArgInfoList SoapyLiteXM2SDR::getSettingInfo(void) const {
    SoapySDR::ArgInfoList infos;
#ifdef CSR_SI5351_BASE
    SoapySDR::ArgInfo info;
    info.key   = "refclk_ppm";
    info.value = std::to_string(_refclk_ppm);
    info.name  = "RefClk trim (ppm)";
    info.type  = SoapySDR::ArgInfo::FLOAT;
    info.units = "ppm";
    info.range = SoapySDR::Range(-M2SDR_REFCLK_PPM_MAX, M2SDR_REFCLK_PPM_MAX);

    /* The glitch-free window is table-dependent and asymmetric; report it
     * for the active clock topology so a tracking loop can plan around it. */
    const uint8_t (*config)[2];
    size_t length;
    double window_min = 0.0, window_max = 0.0;
    select_si5351_config(_clock_source, _refclk_hz, &config, &length);
    std::string window;
    if (m2sdr_si5351_pllb_trim_window(config, length, &window_min, &window_max)) {
        window_min = std::max(window_min, -M2SDR_REFCLK_PPM_MAX);
        window_max = std::min(window_max,  M2SDR_REFCLK_PPM_MAX);
        window = " Glitch-free within [" + std::to_string(window_min) + ", " +
                 std::to_string(window_max) + "] ppm of the nominal table; outside, the PLL "
                 "feedback is re-centred and that one update is not glitch-free.";
    }
    info.description =
        "Compensate a measured reference clock error (positive = reference runs fast), "
        "retrimming the SI5351 PLL at runtime without a PLL reset." + window;
    infos.push_back(info);
#endif
    return infos;
}

void SoapyLiteXM2SDR::writeSetting(const std::string &key, const std::string &value) {
#ifdef CSR_SI5351_BASE
    if (key == "refclk_ppm") {
        std::lock_guard<std::mutex> lock(_mutex);
        if (!m2sdr_board_has_si5351(_dev))
            throw std::runtime_error("refclk_ppm: this board has no SI5351");
        if (_refclk_ppm_rfic)
            throw std::runtime_error("refclk_ppm: no run-time retrim with refclk_ppm_mode=rfic "
                "(the default when refclk_ppm is given at the open): open with refclk_ppm_mode=si5351");
        const double ppm = resolve_refclk_ppm(_dev, value);
        const uint8_t (*config)[2];
        size_t length;
        struct m2sdr_si5351_pllb_trim_report report;
        select_si5351_config(_clock_source, _refclk_hz, &config, &length);
        if (!m2sdr_si5351_i2c_trim_pllb_ppm((void *)(intptr_t)_fd, SI5351_I2C_ADDR,
            config, length, ppm, &_si5351_pllb, &report))
            throw std::runtime_error("SI5351 PLL ppm trim failed");
        if (report.recentred)
            SoapySDR::logf(SOAPY_SDR_INFO,
                "SI5351 PLL trim to %.3f ppm re-centred the feedback (not glitch-free)", ppm);
        _refclk_ppm = ppm;
        return;
    }
#endif
    SoapySDR::Device::writeSetting(key, value);
}

std::string SoapyLiteXM2SDR::readSetting(const std::string &key) const {
    if (key == "refclk_ppm")
        return std::to_string(_refclk_ppm);
    return SoapySDR::Device::readSetting(key);
}

/* TX gating (TDD): the gateware drives the TXNRX pin (TX on from the lead of a timed burst to
 * hold_ns after its last non-zero sample) and the ENSM is set to FDD independent mode, where
 * TXNRX turns the TX path on and off and ENABLE (kept high) the RX path. Off: back to the FDD
 * ENSM state, TX always on. */
void SoapyLiteXM2SDR::setTxGating(bool enable)
{
#if defined(CSR_AD9361_TXNRX_CONTROL_ADDR) && defined(CSR_HEADER_TX_LEAD_ADDR)
    if (!_tx_gating || !_tx_gating_supported || !ad9361_phy || !_dev)
        return;
    if (enable == _tx_gating_on)
        return;
    _tx_gating_on = enable;
#ifdef CONFIG_CLOCK_FREQUENCY
    const long long sys_clk_mhz = CONFIG_CLOCK_FREQUENCY / 1000000;
#else
    const long long sys_clk_mhz = 125; /* sys clock of the gateware. */
#endif
    if (enable) {
        litex_m2sdr_writel(_dev, CSR_HEADER_TX_LEAD_ADDR, static_cast<uint32_t>(_tx_gating_lead_ns));
        litex_m2sdr_writel(_dev, CSR_AD9361_TXNRX_HOLD_ADDR,
            static_cast<uint32_t>(_tx_gating_hold_ns * sys_clk_mhz / 1000));
        litex_m2sdr_writel(_dev, CSR_AD9361_TXNRX_CONTROL_ADDR, 1);
        ad9361_set_en_state_machine_mode(ad9361_phy, ENSM_MODE_PINCTRL_FDD_INDEP);
        /* FDD independent mode, level (not pulse) pin control: ENABLE (RX) and TXNRX (TX) set
         * the two paths. The mode call above sets ENSM config 2 (0x84: FDD external control,
         * dual synth, the synthesizers stay on: with synth pin control, 0x88, the TX synthesizer
         * powers down with TXNRX and the start of each burst is lost) and leaves the ENSM pin
         * control off. */
        ad9361_spi_write(ad9361_phy->spi, REG_ENSM_CONFIG_2, 0x84);
        ad9361_spi_write(ad9361_phy->spi, REG_ENSM_CONFIG_1, 0x1B);
        SoapySDR::logf(SOAPY_SDR_INFO, "TX gating on (lead %lld ns, hold %lld ns)",
            _tx_gating_lead_ns, _tx_gating_hold_ns);
    } else {
        ad9361_set_en_state_machine_mode(ad9361_phy, ENSM_MODE_FDD);
        litex_m2sdr_writel(_dev, CSR_AD9361_TXNRX_CONTROL_ADDR, 0);
    }
    /* The gating delay adds to the TX latency while gating is on. */
    if (_sampleRateHwApplied)
        applyTxGateOffset(static_cast<double>(_sampleRateHw));
#else
    (void)enable;
#endif
}
