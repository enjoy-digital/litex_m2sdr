/*
 * SoapySDR driver for the LiteX M2SDR.
 *
 * Copyright (c) 2021-2026 Enjoy Digital.
 * Copyright (c) 2021 Julia Computing.
 * Copyright (c) 2015-2015 Fairwaves, Inc.
 * Copyright (c) 2015-2015 Rice University
 * SPDX-License-Identifier: Apache-2.0
 * http://www.apache.org/licenses/LICENSE-2.0
 */

#include <chrono>
#include <cassert>
#include <thread>
#include <cstring>
#include <sstream>
#include <algorithm>
#include <cstdlib>
#include <cmath>
#include <cctype>
#include <limits>

#include "ad9361/ad9361.h"
#include "ad9361/ad9361_api.h"

#include "LiteXM2SDRDevice.hpp"
#include "LiteXM2SDRSampleConv.hpp"

#if USE_LITEETH
#include "liteeth_udp.h"
#endif

/* Parse Soapy/gr-osmosdr channel arguments:
 * "0", "1", "0,1", "[0,1]", "{0}", "{0,1}", "0 1". */
static std::vector<size_t> parse_channel_list(const std::string &channels_str)
{
    std::string s = channels_str;
    for (char &c : s) {
        if (c == '[' || c == ']' || c == '{' || c == '}')
            c = ' ';
        if (c == ',')
            c = ' ';
    }

    std::stringstream ss(s);
    std::vector<size_t> chans;
    std::string tok;
    while (ss >> tok) {
        char *end = nullptr;
        long v = std::strtol(tok.c_str(), &end, 10);
        if (!end || *end != '\0')
            throw std::runtime_error("Invalid channel token: " + tok);
        if (v < 0 || v > 1)
            throw std::runtime_error("Invalid channel index: must be 0 or 1");
        if (std::find(chans.begin(), chans.end(), static_cast<size_t>(v)) == chans.end())
            chans.push_back(static_cast<size_t>(v));
    }

    if (chans.empty())
        throw std::runtime_error("No channels parsed from: " + channels_str);
    if (chans.size() > 2)
        throw std::runtime_error("Invalid channel count: must be 1 or 2 channels");
    if (chans.size() == 2) {
        std::sort(chans.begin(), chans.end());
        if (!(chans[0] == 0 && chans[1] == 1))
            throw std::runtime_error("Dual channels must be 0 and 1");
    }
    return chans;
}

static enum m2sdr_format soapy_stream_format_to_m2sdr(const std::string &format, uint32_t bit_mode);

static std::string get_kwargs_string(
    const SoapySDR::Kwargs &stream_args,
    const SoapySDR::Kwargs &device_args,
    const char *key,
    const char *fallback)
{
    auto it = stream_args.find(key);
    if (it != stream_args.end())
        return it->second;

    it = device_args.find(key);
    if (it != device_args.end())
        return it->second;

    return fallback;
}

static size_t get_kwargs_size(
    const SoapySDR::Kwargs &stream_args,
    const SoapySDR::Kwargs &device_args,
    const char *key,
    size_t fallback)
{
    const std::string fallback_value = std::to_string(fallback);
    const std::string value = get_kwargs_string(
        stream_args, device_args, key, fallback_value.c_str());

    return static_cast<size_t>(std::stoull(value));
}

static int get_kwargs_int(
    const SoapySDR::Kwargs &stream_args,
    const SoapySDR::Kwargs &device_args,
    const char *key,
    int fallback)
{
    const std::string fallback_value = std::to_string(fallback);
    const std::string value = get_kwargs_string(
        stream_args, device_args, key, fallback_value.c_str());

    return static_cast<int>(std::stol(value));
}

static long long get_kwargs_long_long(
    const SoapySDR::Kwargs &stream_args,
    const SoapySDR::Kwargs &device_args,
    const char *key,
    long long fallback)
{
    const std::string fallback_value = std::to_string(fallback);
    const std::string value = get_kwargs_string(
        stream_args, device_args, key, fallback_value.c_str());

    return std::stoll(value);
}

static bool has_kwargs_key(
    const SoapySDR::Kwargs &stream_args,
    const SoapySDR::Kwargs &device_args,
    const char *key)
{
    return stream_args.find(key) != stream_args.end() ||
           device_args.find(key) != device_args.end();
}

/* Timed-TX engagement mode. "hardware" routes each buffer's air-time through the per-buffer
 * DMA header to the FPGA timed-TX gate (deterministic on-air timing, 10 ns grid); "software"
 * keeps the host-side sample timeline; "auto" (default) picks hardware when the gateware has
 * the gate (advertised by the capability features CSR, read at open) and falls back to software otherwise. */
enum class TimedTxMode { Off, Software, Hardware, Auto };

static TimedTxMode get_kwargs_timed_tx_mode(
    const SoapySDR::Kwargs &stream_args,
    const SoapySDR::Kwargs &device_args)
{
    std::string value = get_kwargs_string(stream_args, device_args, "timed_tx", "auto");
    std::transform(value.begin(), value.end(), value.begin(),
        [](unsigned char c) { return static_cast<char>(std::tolower(c)); });

    if (value == "auto")
        return TimedTxMode::Auto;
    if (value == "hardware" || value == "hw")
        return TimedTxMode::Hardware;
    if (value == "software" || value == "sw" || value == "on" ||
        value == "true" || value == "1") {
        return TimedTxMode::Software;
    }
    if (value == "off" || value == "none" || value == "false" ||
        value == "0") {
        return TimedTxMode::Off;
    }

    throw std::runtime_error("Invalid timed_tx: " + value +
        " (supported: auto, hardware, software, off)");
}

#if USE_LITEETH
static constexpr uint64_t LITEETH_PACE_RESYNC_BUFFERS = 1024;
/* Ethernet TX FIFO of the gateware (eth_tx_streamer, 256 KiB): the pacing restarts its timeline
 * when it is behind by more than half of it, as catching up at the line rate would overflow it.
 * Hardware timed TX: longest lead of a buffer on its transmit time, and age at which the board
 * time is read again. */
static constexpr double LITEETH_TX_FIFO_BYTES = 256.0 * 1024.0;
static constexpr long long LITEETH_TX_LEAD_MAX_NS = 5000000;
static constexpr std::chrono::milliseconds LITEETH_PACE_ANCHOR_MAX_AGE(500);
/* Round trip above which a read of the board time is not used as a pacing anchor. */
static constexpr std::chrono::microseconds LITEETH_PACE_ANCHOR_MAX_RTT(500);
/* Timed-TX check (see writeStream()): period, and the level of the TX FIFO (in 64-bit words, two
 * datagrams) from which the FIFO of the RFIC behind it is full. */
static constexpr std::chrono::milliseconds LITEETH_TX_CHECK_PERIOD(20);
static constexpr uint32_t LITEETH_TX_CHECK_MIN_WORDS = 256;
static constexpr size_t VRT_SIGNAL_HEADER_BYTES = 20;
static constexpr size_t VRT_RX_DATA_WORDS_DEFAULT = 256;
static constexpr size_t VRT_RX_PAYLOAD_BYTES_DEFAULT = VRT_RX_DATA_WORDS_DEFAULT * sizeof(uint32_t);
static constexpr size_t VRT_RX_PACKET_BYTES_DEFAULT = VRT_SIGNAL_HEADER_BYTES + VRT_RX_PAYLOAD_BYTES_DEFAULT;

static inline uint32_t read_be32(const uint8_t *p)
{
    return (static_cast<uint32_t>(p[0]) << 24) |
           (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) <<  8) |
           (static_cast<uint32_t>(p[3]) <<  0);
}

static inline uint64_t read_be64(const uint8_t *p)
{
    return (static_cast<uint64_t>(read_be32(p + 0)) << 32) |
           (static_cast<uint64_t>(read_be32(p + 4)) <<  0);
}

static void log_liteeth_socket_buffer(const char *name, int requested, int actual)
{
    SoapySDR::logf(SOAPY_SDR_INFO,
        "LiteEth UDP %s: requested=%d actual=%d",
        name, requested, actual);
    if (requested > 0 && actual > 0 && actual < requested) {
        SoapySDR::logf(SOAPY_SDR_WARNING,
            "LiteEth UDP %s capped by Linux; increase net.core.%s_max for more headroom",
            name, std::strcmp(name, "SO_RCVBUF") == 0 ? "rmem" : "wmem");
    }
}

static uint16_t get_kwargs_port(
    const SoapySDR::Kwargs &stream_args,
    const SoapySDR::Kwargs &device_args,
    const char *key,
    uint16_t fallback)
{
    const std::string fallback_value = std::to_string(fallback);
    const std::string value = get_kwargs_string(
        stream_args, device_args, key, fallback_value.c_str());
    size_t end = 0;
    unsigned long port = std::stoul(value, &end, 10);

    if (end != value.size() || port == 0 || port > 65535)
        throw std::runtime_error("Invalid LiteEth UDP port: " + value);
    return static_cast<uint16_t>(port);
}

struct LiteEthUdpSettings {
    std::string log_name;
    std::string remote_ip;
    uint16_t port = 2345;
    bool rx_enable = true;
    bool tx_enable = true;
    size_t buffer_bytes = 0;
    size_t buffer_count = 0;
    int rcvbuf_bytes = 0;
    int sndbuf_bytes = 0;
};

static LiteEthUdpSettings make_liteeth_rx_udp_settings(
    const SoapySDR::Kwargs &stream_args,
    const SoapySDR::Kwargs &device_args,
    const std::string &eth_ip,
    bool is_vrt,
    bool framed,
    size_t bytes_per_complex,
    size_t channel_count)
{
    LiteEthUdpSettings settings;

    settings.log_name = is_vrt ? "LiteEth VRT/UDP" : "LiteEth UDP";
    settings.remote_ip = get_kwargs_string(stream_args, device_args, "udp_ip", eth_ip.c_str());
    settings.port = is_vrt
        ? get_kwargs_port(stream_args, device_args, "vrt_port", 4991)
        : get_kwargs_port(stream_args, device_args, "udp_port", 2345);
    settings.tx_enable = !is_vrt;
    settings.buffer_bytes = is_vrt
        ? VRT_RX_PACKET_BYTES_DEFAULT
        : framed
        ? static_cast<size_t>(M2SDR_BUFFER_BYTES)
        : get_kwargs_size(stream_args, device_args, "udp_buf_complex", 4096) *
            bytes_per_complex * channel_count;
    settings.buffer_count = get_kwargs_size(stream_args, device_args, "udp_buf_count", 64);
    settings.rcvbuf_bytes = get_kwargs_int(stream_args, device_args, "udp_rcvbuf", 8 * 1024 * 1024);
    return settings;
}

static LiteEthUdpSettings make_liteeth_tx_udp_settings(
    const SoapySDR::Kwargs &stream_args,
    const SoapySDR::Kwargs &device_args,
    const std::string &eth_ip,
    bool framed,
    size_t bytes_per_complex,
    size_t channel_count)
{
    LiteEthUdpSettings settings;

    settings.log_name = "LiteEth UDP";
    settings.remote_ip = get_kwargs_string(stream_args, device_args, "udp_ip", eth_ip.c_str());
    settings.port = get_kwargs_port(stream_args, device_args, "udp_port", 2345);
    settings.buffer_bytes = framed
        ? static_cast<size_t>(M2SDR_BUFFER_BYTES)
        : get_kwargs_size(stream_args, device_args, "udp_buf_complex", 4096) *
            bytes_per_complex * channel_count;
    settings.buffer_count = get_kwargs_size(stream_args, device_args, "udp_buf_count", 64);
    settings.sndbuf_bytes = get_kwargs_int(stream_args, device_args, "udp_sndbuf", 8 * 1024 * 1024);
    return settings;
}

static void init_liteeth_udp(
    struct liteeth_udp_ctrl *udp,
    const std::string &source_filter_ip,
    const LiteEthUdpSettings &settings)
{
    if (liteeth_udp_init(udp,
                         /*listen_ip*/  nullptr, /*listen_port*/  settings.port,
                         /*remote_ip*/  settings.remote_ip.c_str(), /*remote_port*/ settings.port,
                         /*rx_enable*/  settings.rx_enable ? 1 : 0,
                         /*tx_enable*/  settings.tx_enable ? 1 : 0,
                         /*buffer_size*/ settings.buffer_bytes,
                         /*buffer_count*/settings.buffer_count,
                         /*nonblock*/    0) < 0) {
        throw std::runtime_error("UDP init failed.");
    }
    if (liteeth_udp_set_rx_source_filter(udp, source_filter_ip.c_str(), 0) != 0) {
        throw std::runtime_error("LiteEth UDP RX source filter setup failed.");
    }
    if (settings.rcvbuf_bytes > 0 && liteeth_udp_set_so_rcvbuf(udp, settings.rcvbuf_bytes) != 0) {
        SoapySDR::logf(SOAPY_SDR_WARNING,
            "Failed to set LiteEth UDP SO_RCVBUF to %d bytes", settings.rcvbuf_bytes);
    }
    if (settings.sndbuf_bytes > 0 && liteeth_udp_set_so_sndbuf(udp, settings.sndbuf_bytes) != 0) {
        SoapySDR::logf(SOAPY_SDR_WARNING,
            "Failed to set LiteEth UDP SO_SNDBUF to %d bytes", settings.sndbuf_bytes);
    }

    int actual_rcvbuf_bytes = 0;
    if (settings.rcvbuf_bytes > 0 &&
        liteeth_udp_get_so_rcvbuf(udp, &actual_rcvbuf_bytes) == 0) {
        log_liteeth_socket_buffer("SO_RCVBUF", settings.rcvbuf_bytes, actual_rcvbuf_bytes);
    }
    int actual_sndbuf_bytes = 0;
    if (settings.sndbuf_bytes > 0 &&
        liteeth_udp_get_so_sndbuf(udp, &actual_sndbuf_bytes) == 0) {
        log_liteeth_socket_buffer("SO_SNDBUF", settings.sndbuf_bytes, actual_sndbuf_bytes);
    }

    SoapySDR::logf(SOAPY_SDR_INFO, "%s init: remote=%s:%u",
                   settings.log_name.c_str(),
                   settings.remote_ip.c_str(),
                   static_cast<unsigned>(settings.port));
}

struct m2sdr_liteeth_rx_stream_config SoapyLiteXM2SDR::makeLiteEthRxStreamConfig() const
{
    struct m2sdr_liteeth_rx_stream_config config;

    m2sdr_liteeth_rx_stream_config_init(&config);
    config.mode = (_eth_mode == SoapyLiteXM2SDREthernetMode::VRT)
        ? M2SDR_LITEETH_RX_MODE_VRT
        : M2SDR_LITEETH_RX_MODE_UDP;
    config.udp_port = _liteeth_rx_port;
    return config;
}
#endif

std::recursive_mutex &SoapyLiteXM2SDR::streamAccessMutex(SoapySDR::Stream *stream) const
{
    if (stream == RX_STREAM)
        return _rx_stream_mutex;
    return _tx_stream_mutex;
}

/* RX DMA headers are enabled at runtime when the gateware supports them
 * (see _rx_dma_header_bytes); they carry the hardware RX timestamps. */

/* TX DMA headers are enabled at runtime when the hardware timed-TX gate is engaged (see
 * _tx_dma_header_bytes); they carry the per-buffer air-time the gate holds each buffer to. */

/* Setup and configure a stream for RX or TX. */
SoapySDR::Stream *SoapyLiteXM2SDR::setupStream(
    const int direction,
    const std::string &format,
    const std::vector<size_t> &channels,
    const SoapySDR::Kwargs &args) {
    if (direction != SOAPY_SDR_RX && direction != SOAPY_SDR_TX)
        throw std::runtime_error("Invalid direction.");

    std::lock_guard<std::recursive_mutex> stream_lock(
        direction == SOAPY_SDR_RX ? _rx_stream_mutex : _tx_stream_mutex);
    std::unique_lock<std::mutex> lock(_mutex);

    SoapySDR::Kwargs searchArgs = args;
    if (searchArgs.empty())
        searchArgs = _deviceArgs;

    /* Variable to hold the selected channels */
    std::vector<size_t> selected_channels;

    if (direction == SOAPY_SDR_RX) {
        if (_rx_stream.opened) {
            throw std::runtime_error("RX stream already opened.");
        }

        /* Determine channels: prioritize searchArgs over the provided vector */
        auto it = searchArgs.find("channels");
        if (it != searchArgs.end()) {
            selected_channels = parse_channel_list(it->second);
        } else if (!channels.empty()) {
            /* Use the provided channels vector if no device argument overrides it */
            selected_channels = channels;
        } else {
            /* Default to channel 0 if nothing provided */
            selected_channels = {0};
        }

        /* Validate selected channels */
        if (selected_channels.size() > 2) {
            throw std::runtime_error("Invalid RX channel count: must be 1 or 2 channels");
        }
        for (size_t chan : selected_channels) {
            if (chan > 1) {
                throw std::runtime_error("Invalid RX channel index: must be 0 (RX1) or 1 (RX2)");
            }
        }
        if (selected_channels.size() == 2 && (selected_channels[0] != 0 || selected_channels[1] != 1)) {
            throw std::runtime_error("Dual RX channels must be {0, 1} for RX1+RX2");
        }
        if (_tx_stream.opened && selected_channels.size() != _tx_stream.channels.size()) {
            throw std::runtime_error("RX/TX channel count mismatch; close TX or use matching channels");
        }

        if (usesLibm2sdrStream()) {
            if (format == SOAPY_SDR_CS8) {
                _bitMode = 8;
                _bitModeExplicit = true;
                setSampleMode();
            }

            enum m2sdr_format m2fmt = soapy_stream_format_to_m2sdr(format, _bitMode);
            m2sdr_stream_config_t config;
            struct m2sdr_stream_info info;

            m2sdr_stream_config_init(&config);
            config.direction = M2SDR_RX;
            config.format = m2fmt;
            config.zero_copy = true;
            config.rx_header_enable = _rx_dma_header_bytes != 0;
            config.rx_strip_header = _rx_dma_header_bytes != 0;
            config.buffer_size = m2sdr_bytes_to_samples(m2fmt, M2SDR_BUFFER_BYTES - _rx_dma_header_bytes);
            int rc = m2sdr_stream_configure(_dev, &config);
            if (rc != M2SDR_ERR_OK)
                throw std::runtime_error("m2sdr_stream_configure(RX) failed: " + std::string(m2sdr_strerror(rc)));
            rc = m2sdr_stream_get_info(_dev, M2SDR_RX, &info);
            if (rc != M2SDR_ERR_OK)
                throw std::runtime_error("m2sdr_stream_get_info(RX) failed: " + std::string(m2sdr_strerror(rc)));
            if (!info.buffer_base || !info.buffer_count || !info.buffer_stride)
                throw std::runtime_error("m2sdr_stream_get_info(RX) returned incomplete DMA info");

            _rx_stream.buf = info.buffer_base;
            _rx_buf_size   = info.buffer_bytes;
            _rx_buf_count  = info.buffer_count;
            _rx_buf_stride = info.buffer_stride;
        } else if (isLiteEth()) {
            /* Lazy-init UDP helper (enable RX+TX to mirror DMA symmetry). */
            const bool is_vrt = (_eth_mode == SoapyLiteXM2SDREthernetMode::VRT);
            const LiteEthUdpSettings udp_settings = make_liteeth_rx_udp_settings(
                searchArgs, _deviceArgs, _eth_ip, is_vrt, liteEthFramed(),
                _bytesPerComplex, selected_channels.size());
            if (!_udp_inited) {
                init_liteeth_udp(&_udp, _eth_ip, udp_settings);
                _udp_inited = true;
            } else {
                if (_nChannels && selected_channels.size() != _nChannels) {
                    throw std::runtime_error("LiteEth UDP buffers already initialized with a different channel count");
                }
            }
            /* The board sends to the port the socket got: the one asked for, or a free one
             * when another board or another program already receives on it. */
            _liteeth_rx_port = liteeth_udp_listen_port(&_udp);
            {
                struct m2sdr_liteeth_rx_stream_config rx_config = makeLiteEthRxStreamConfig();
                int rc = m2sdr_liteeth_rx_stream_prepare(_dev, &rx_config);
                if (rc != M2SDR_ERR_OK) {
                    throw std::runtime_error(
                        "LiteEth RX stream prepare failed: " + std::string(m2sdr_strerror(rc)));
                }
            }

            /* RX header: each buffer is a frame of the FPGA, found with the sync word of its
             * header, which carries the time of its first sample. */
            if (_rx_dma_header_bytes != 0) {
                if (_udp.buf_size != M2SDR_BUFFER_BYTES)
                    throw std::runtime_error("LiteEth UDP buffers do not match the FPGA frames");
                liteeth_udp_set_rx_frame_sync(&_udp, 1, M2SDR_DMA_HEADER_SYNC_WORD);
                int rc = m2sdr_set_rx_header(_dev, true, true);
                if (rc != M2SDR_ERR_OK)
                    throw std::runtime_error(
                        "m2sdr_set_rx_header failed: " + std::string(m2sdr_strerror(rc)));
            }

            _rx_buf_size  = (_eth_mode == SoapyLiteXM2SDREthernetMode::VRT)
                            ? VRT_RX_PAYLOAD_BYTES_DEFAULT
                            : _udp.buf_size - _rx_dma_header_bytes;
            _rx_buf_count = _udp.buf_count;

            _rx_stream.buf = std::malloc(_rx_buf_size * _rx_buf_count);
            if (!_rx_stream.buf) {
                throw std::runtime_error("malloc() failed for RX staging buffer.");
            }
        } else {
            throw std::runtime_error("Unsupported RX transport");
        }

        _rx_stream.opened = true;
        _rx_stream.stop_requested.store(false);
        _rx_stream.format = format;
        if (format == SOAPY_SDR_CS8) {
            _bitMode = 8;
            _bitModeExplicit = true;
            setSampleMode();
        }
        _rx_stream.remainderHandle = -1;
        _rx_stream.remainderSamps  = 0;
        _rx_stream.remainderOffset = 0;

        /* Log the selected RX channels for debugging */
        if (selected_channels.size() == 1) {
            SoapySDR_logf(SOAPY_SDR_INFO, "RX setupStream: Selected channel %zu", selected_channels[0]);
        } else {
            SoapySDR_logf(SOAPY_SDR_INFO, "RX setupStream: Selected channels %zu, %zu",
                          selected_channels[0], selected_channels[1]);
        }

        _rx_stream.channels = selected_channels;
        /* Backend RFICs: the DMA always carries all the channels of the chain, the selected ones
         * are read out of it. */
        _nChannels = usesRficBackend() ? _rfic.rx_channels : _rx_stream.channels.size();
        SoapySDR_logf(SOAPY_SDR_DEBUG,
            "RX setupStream: buf_size=%zu channels=%u bytes_per_complex=%u mtu=%zu",
            _rx_buf_size, _nChannels, _bytesPerComplex, this->getStreamMTU(RX_STREAM));
    } else if (direction == SOAPY_SDR_TX) {
        if (_tx_stream.opened) {
            throw std::runtime_error("TX stream already opened.");
        }

        /* Determine channels: override provided vector if searchArgs contains "channels" */
        auto it = searchArgs.find("channels");
        if (it != searchArgs.end()) {
            selected_channels = parse_channel_list(it->second);
        } else if (!channels.empty()) {
            /* Use the provided channels vector if no override is present */
            selected_channels = channels;
        } else {
            /* Default to TX1 if nothing is specified */
            selected_channels = {0};
        }

        /* Validate selected channels */
        if (selected_channels.size() > 2) {
            throw std::runtime_error("Invalid TX channel count: must be 1 or 2 channels");
        }
        for (size_t chan : selected_channels) {
            if (chan > 1) {
                throw std::runtime_error("Invalid TX channel index: must be 0 (TX1) or 1 (TX2)");
            }
        }
        if (selected_channels.size() == 2 && (selected_channels[0] != 0 || selected_channels[1] != 1)) {
            throw std::runtime_error("Dual TX channels must be {0, 1} for TX1+TX2");
        }
        if (_rx_stream.opened && selected_channels.size() != _rx_stream.channels.size()) {
            throw std::runtime_error("RX/TX channel count mismatch; close RX or use matching channels");
        }

        /* Resolve the timed-TX mode before configuring the stream: hardware mode engages the
         * FPGA timed-TX gate, whose per-buffer DMA header changes the TX payload layout below.
         * In hardware mode air-times travel in the header and the gate holds/drops each buffer,
         * so the software timeline stays off and timed writes stamp the first buffer of each
         * burst directly (see writeStream()). "auto" falls back to the software timeline when
         * the gateware has no gate on this link (capability features CSR, read at open) or in
         * eth_mode=vrt; an explicit "hardware" there is a configuration error and fails loudly. */
        TimedTxMode timed_tx_mode = get_kwargs_timed_tx_mode(searchArgs, _deviceArgs);
        const bool tx_gate_usable = _tx_dma_header_supported && _tx_gate_link_supported;
        if (timed_tx_mode == TimedTxMode::Auto) {
            timed_tx_mode = tx_gate_usable ? TimedTxMode::Hardware : TimedTxMode::Software;
        } else if (timed_tx_mode == TimedTxMode::Hardware && !tx_gate_usable) {
            throw std::runtime_error(
                "timed_tx=hardware requested but the timed-TX gate is unavailable "
                "(not advertised for this link by the capability CSR of the gateware); "
                "use timed_tx=software or update the gateware");
        }
        _tx_stream.timed_tx_hardware = (timed_tx_mode == TimedTxMode::Hardware);
        _tx_stream.timed_tx_enabled  = (timed_tx_mode == TimedTxMode::Software);
        _tx_dma_header_bytes = _tx_stream.timed_tx_hardware ? M2SDR_DMA_HEADER_SIZE : 0;

        if (usesLibm2sdrStream()) {
            if (format == SOAPY_SDR_CS8) {
                _bitMode = 8;
                _bitModeExplicit = true;
                setSampleMode();
            }

            enum m2sdr_format m2fmt = soapy_stream_format_to_m2sdr(format, _bitMode);
            m2sdr_stream_config_t config;
            struct m2sdr_stream_info info;

            m2sdr_stream_config_init(&config);
            config.direction = M2SDR_TX;
            config.format = m2fmt;
            config.zero_copy = true;
            config.tx_header_enable = _tx_dma_header_bytes != 0;
            config.buffer_size = m2sdr_bytes_to_samples(m2fmt, M2SDR_BUFFER_BYTES - _tx_dma_header_bytes);
            int rc = m2sdr_stream_configure(_dev, &config);
            if (rc != M2SDR_ERR_OK)
                throw std::runtime_error("m2sdr_stream_configure(TX) failed: " + std::string(m2sdr_strerror(rc)));
            rc = m2sdr_stream_get_info(_dev, M2SDR_TX, &info);
            if (rc != M2SDR_ERR_OK)
                throw std::runtime_error("m2sdr_stream_get_info(TX) failed: " + std::string(m2sdr_strerror(rc)));
            if (!info.buffer_base || !info.buffer_count || !info.buffer_stride)
                throw std::runtime_error("m2sdr_stream_get_info(TX) returned incomplete DMA info");

            _tx_stream.buf = info.buffer_base;
            _tx_buf_size   = info.buffer_bytes;
            _tx_buf_count  = info.buffer_count;
            _tx_buf_stride = info.buffer_stride;

            /* tx_ring_buffers: how far ahead of the DMA reader the application may fill the TX
             * ring (0 = the whole ring). With hardware timed TX the gate holds a stamped buffer
             * until its time, so a full ring lets the application run that far (up to about
             * 45 ms at 11.52 MSPS) ahead of its RX timeline (srsRAN Project in TDD: PRACH
             * requests overflow, DL task queue full). */
            {
                const size_t ring_lead = get_kwargs_size(searchArgs, _deviceArgs, "tx_ring_buffers", 0);
                if (ring_lead > 0) {
                    rc = m2sdr_set_tx_lead_buffers(_dev, static_cast<unsigned>(ring_lead));
                    if (rc != M2SDR_ERR_OK)
                        throw std::runtime_error("tx_ring_buffers: " + std::string(m2sdr_strerror(rc)));
                    SoapySDR::logf(SOAPY_SDR_INFO, "TX ring filled at most %zu buffers ahead", ring_lead);
                }
            }
            /* Anchor the hardware gate underflow counter so readStreamStatus() only reports
             * drops that happen during this stream's lifetime. */
            if (_tx_stream.timed_tx_hardware)
                (void)m2sdr_get_tx_underflow(_dev, &_tx_gate_underflow_last);
        } else if (isLiteEth()) {
            if (_eth_mode == SoapyLiteXM2SDREthernetMode::VRT) {
                throw std::runtime_error("Soapy TX streaming is not supported in eth_mode=vrt");
            }
            {
                const std::string tx_pacing = get_kwargs_string(searchArgs, _deviceArgs, "tx_pacing", "rate");
                if (tx_pacing == "rate") {
                    _tx_stream.rate_pacing = true;
                } else if (tx_pacing == "none") {
                    _tx_stream.rate_pacing = false;
                } else {
                    throw std::runtime_error("Invalid tx_pacing: " + tx_pacing + " (supported: rate, none)");
                }
                SoapySDR::logf(SOAPY_SDR_INFO, "LiteEth TX pacing: %s", tx_pacing.c_str());
            }
            if (!_udp_inited) {
                const LiteEthUdpSettings udp_settings = make_liteeth_tx_udp_settings(
                    searchArgs, _deviceArgs, _eth_ip, liteEthFramed(),
                    _bytesPerComplex, selected_channels.size());
                init_liteeth_udp(&_udp, _eth_ip, udp_settings);
                _udp_inited = true;
            } else {
                if (_nChannels && selected_channels.size() != _nChannels) {
                    throw std::runtime_error("LiteEth UDP buffers already initialized with a different channel count");
                }
            }

            /* Hardware timed TX: each buffer is a frame of the FPGA and starts with the TX
             * header, found by the gateware at the start of a datagram. */
            if (_tx_stream.timed_tx_hardware && _udp.buf_size != M2SDR_BUFFER_BYTES)
                throw std::runtime_error("LiteEth UDP buffers do not match the FPGA frames");
            {
                int rc = m2sdr_set_tx_header(_dev, _tx_stream.timed_tx_hardware);
                if (rc != M2SDR_ERR_OK && _tx_stream.timed_tx_hardware)
                    throw std::runtime_error(
                        "m2sdr_set_tx_header failed: " + std::string(m2sdr_strerror(rc)));
            }
            if (_tx_stream.timed_tx_hardware)
                (void)m2sdr_get_tx_underflow(_dev, &_tx_gate_underflow_last);

            _tx_buf_size  = _udp.buf_size - _tx_dma_header_bytes;
            _tx_buf_count = _udp.buf_count;

            _tx_stream.buf = std::malloc(_tx_buf_size * _tx_buf_count);
            if (!_tx_stream.buf) {
                throw std::runtime_error("malloc() failed for TX staging buffer.");
            }
        } else {
            throw std::runtime_error("Unsupported TX transport");
        }

        _tx_stream.opened = true;
        _tx_stream.stop_requested.store(false);
        _tx_stream.format = format;
        if (format == SOAPY_SDR_CS8) {
            _bitMode = 8;
            _bitModeExplicit = true;
            setSampleMode();
        }
        _tx_stream.remainderHandle = -1;
        _tx_stream.remainderSamps  = 0;
        _tx_stream.remainderOffset = 0;
        _tx_stream.remainderFlags  = 0;
        _tx_stream.remainderTimeNs = 0;

        _tx_stream.channels = selected_channels;
        _nChannels = usesRficBackend() ? _rfic.tx_channels : _tx_stream.channels.size();

        /* The hardware emits samples as soon as DMA delivers them, so any lead
         * shifts the actual emission that far ahead of the requested timestamps.
         * Applications that schedule writes in advance (srsRAN: ~4 subframes)
         * provide their own queue slack; lead stays available for apps that
         * write with timestamps close to "now" and accept the offset. */
        _tx_stream.timed_tx_lead_buffers =
            get_kwargs_size(searchArgs, _deviceArgs, "tx_lead_buffers", 0);
        _tx_stream.timed_tx_latency_ns =
            get_kwargs_long_long(searchArgs, _deviceArgs, "tx_latency_ns", 0);
        _tx_stream.timed_tx_late_margin_configured =
            has_kwargs_key(searchArgs, _deviceArgs, "tx_late_margin_ns");
        /* tx_strict_timing=1 (a terminal, which must hit its UL slots within the cyclic prefix): the hardware
         * timed TX measures its on-time reference only after an early stamp held by the gate, and catches up to
         * slightly early after any burst restart. */
        _tx_stream.strict_timing =
            get_kwargs_long_long(searchArgs, _deviceArgs, "tx_strict_timing", 0) != 0;
        _tx_stream.timed_tx_late_margin_ns =
            get_kwargs_long_long(searchArgs, _deviceArgs, "tx_late_margin_ns", 0);
        if (_tx_stream.timed_tx_late_margin_ns < 0)
            throw std::runtime_error("tx_late_margin_ns must be non-negative");
        _tx_stream.tx_timeline_valid = false;
        _tx_stream.time_error = false;
        _tx_stream.status_time_ns = 0;
        refreshTimedTxDefaults();

        SoapySDR_logf(SOAPY_SDR_INFO,
            "TX timed mode: %s lead_buffers=%zu latency_ns=%lld late_margin_ns=%lld",
            _tx_stream.timed_tx_hardware ? "hardware" :
            (_tx_stream.timed_tx_enabled ? "software" : "off"),
            _tx_stream.timed_tx_lead_buffers,
            (long long)_tx_stream.timed_tx_latency_ns,
            (long long)_tx_stream.timed_tx_late_margin_ns);
    } else {
        throw std::runtime_error("Invalid direction.");
    }

    auto channelMask = [](const std::vector<size_t> &chans) {
        uint32_t mask = 0;
        for (size_t chan : chans)
            mask |= 1u << chan;
        return mask;
    };
    const uint32_t rx_channel_mask = _rx_stream.opened ? channelMask(_rx_stream.channels) : 0;
    const uint32_t tx_channel_mask = _tx_stream.opened ? channelMask(_tx_stream.channels) : 0;
    const unsigned rx_channel = (_rx_stream.opened && !_rx_stream.channels.empty()) ?
        static_cast<unsigned>(_rx_stream.channels[0]) : 0;
    const unsigned tx_channel = (_tx_stream.opened && !_tx_stream.channels.empty()) ?
        static_cast<unsigned>(_tx_stream.channels[0]) : 0;
    /* Taken before the settings are reapplied below (which clears it). */
    const double deferred_rate = _deferredSampleRate;
    /* Backend RFICs: fixed channel layout of the chain, no channel mode switch. */
    const bool channel_mode_changed = !usesRficBackend() && (!_channelModeHwApplied ||
        _channelModeHw != _nChannels ||
        _rxChannelMaskHw != rx_channel_mask ||
        _txChannelMaskHw != tx_channel_mask);
    try {
        /* RX can read some channels of the chain; TX would leave the others undriven. */
        if (usesRficBackend() && direction == SOAPY_SDR_TX && _tx_stream.channels.size() != _rfic.tx_channels)
            throw std::runtime_error(std::string(_rfic.name) + ": TX streams all the " +
                std::to_string(_rfic.tx_channels) + " channels of the chain");
        if (!usesRficBackend() && _nChannels >= 2 && !_rfic_oversampling &&
            (std::max(_rx_stream.samplerate, _tx_stream.samplerate) > 61.44e6 ||
             _deferredSampleRate > 0.0))
            throw std::runtime_error(
                "two channels above 61.44 MSPS need the RFIC oversampling gateware; "
                "use one channel or a lower sample rate");
        if (channel_mode_changed) {
            /* Re-runs the AD9361 bring-up, so active Soapy settings are
             * reapplied below; the phy handle changes across the re-init. */
            int rc = m2sdr_set_channel_mode(_dev, _nChannels, rx_channel, tx_channel);
            if (rc != M2SDR_ERR_OK)
                throw std::runtime_error("m2sdr_set_channel_mode failed: " + std::string(m2sdr_strerror(rc)));
            ad9361_phy = static_cast<struct ad9361_rf_phy *>(m2sdr_rf_phy(_dev));
            if (!ad9361_phy)
                throw std::runtime_error("m2sdr_set_channel_mode left no AD9361 phy bound");

            _channelModeHwApplied = true;
            _channelModeHw = _nChannels;
            _rxChannelMaskHw = rx_channel_mask;
            _txChannelMaskHw = tx_channel_mask;
            invalidateRfHardwareCache();
        }
    } catch (...) {
        /* setupStream() throwing means the caller gets no stream handle and
         * will not call closeStream(): roll back the stream opened by this
         * call so a retry is not rejected as "already opened". */
        Stream &fail_stream = (direction == SOAPY_SDR_RX)
            ? static_cast<Stream &>(_rx_stream)
            : static_cast<Stream &>(_tx_stream);
        if (usesLibm2sdrStream()) {
            (void)m2sdr_stream_release(_dev,
                direction == SOAPY_SDR_RX ? M2SDR_RX : M2SDR_TX);
        } else if (isLiteEth()) {
            std::free(fail_stream.buf);
        }
        fail_stream.buf = NULL;
        fail_stream.opened = false;
        const Stream &other_stream = (direction == SOAPY_SDR_RX)
            ? static_cast<const Stream &>(_tx_stream)
            : static_cast<const Stream &>(_rx_stream);
        if (other_stream.opened)
            _nChannels = usesRficBackend() ?
                (direction == SOAPY_SDR_TX ? _rfic.rx_channels : _rfic.tx_channels) :
                other_stream.channels.size();
        throw;
    }

    lock.unlock();

    if (channel_mode_changed) {
        if (_rx_stream.opened) {
            for (size_t chan : _rx_stream.channels)
                channel_configure(SOAPY_SDR_RX, chan);
        }
        if (_tx_stream.opened) {
            for (size_t chan : _tx_stream.channels)
                channel_configure(SOAPY_SDR_TX, chan);
        }
    }

    /* Rate above 61.44 MSPS deferred by setSampleRate(): the RFIC is now in 1T1R. */
    if (deferred_rate > 0.0 && _nChannels == 1)
        this->setSampleRate(direction, selected_channels[0], deferred_rate);

    return direction == SOAPY_SDR_RX ? RX_STREAM : TX_STREAM;
}

/* Close the specified stream and release associated resources. */
void SoapyLiteXM2SDR::closeStream(SoapySDR::Stream *stream) {
    if (stream != RX_STREAM && stream != TX_STREAM)
        return;

    if (stream == RX_STREAM)
        _rx_stream.stop_requested.store(true);
    else
        _tx_stream.stop_requested.store(true);

    std::lock_guard<std::recursive_mutex> stream_lock(streamAccessMutex(stream));
    std::lock_guard<std::mutex> lock(_mutex);

    if (stream == RX_STREAM) {
        stopRxStreamUnlocked();
        if (usesLibm2sdrStream()) {
            (void)m2sdr_stream_release(_dev, M2SDR_RX);
        } else if (isLiteEth()) {
            std::free(_rx_stream.buf);
            if (_rx_dma_header_bytes != 0) {
                (void)m2sdr_set_rx_header(_dev, false, false);
                if (_udp_inited)
                    liteeth_udp_set_rx_frame_sync(&_udp, 0, 0);
            }
        }
        _rx_stream.buf = NULL;
        _rx_stream.opened = false;
    } else if (stream == TX_STREAM) {
        stopTxStreamUnlocked();
        /* Gating stays on across deactivate/activate (SoapyUHD cycles them): off at close. */
        setTxGating(false);
        if (usesLibm2sdrStream()) {
            (void)m2sdr_stream_release(_dev, M2SDR_TX);
        } else if (isLiteEth()) {
            std::free(_tx_stream.buf);
            if (_tx_stream.timed_tx_hardware)
                (void)m2sdr_set_tx_header(_dev, false);
        }
        _tx_stream.buf = NULL;
        _tx_stream.opened = false;
    }

    cleanupLiteEthUdpIfIdleUnlocked();
}

/* Activate the specified stream (configure the DMA engines). */
int SoapyLiteXM2SDR::activateStream(
    SoapySDR::Stream *stream,
    const int flags,
    const long long timeNs,
    const size_t /*numElems*/) {
    if (stream != RX_STREAM && stream != TX_STREAM)
        return SOAPY_SDR_NOT_SUPPORTED;

    std::lock_guard<std::recursive_mutex> stream_lock(streamAccessMutex(stream));

    /* RX */
    if (stream == RX_STREAM) {
        _rx_stream.stop_requested.store(false);
        if (usesLibm2sdrStream()) {
            for (size_t i = 0; i < _rx_stream.channels.size(); i++)
                channel_configure(SOAPY_SDR_RX, _rx_stream.channels[i]);
            /* Crossbar Demux: Select PCIe streaming (LiteUSB: selected by the activation). */
            if (isLitePCIe())
                litex_m2sdr_writel(_dev, CSR_CROSSBAR_DEMUX_SEL_ADDR, 0);
            /* Re-enable the DMA and resync ring counters (the kernel clears
             * them across a deactivate/activate cycle); drop any buffer still
             * held from before the restart. */
            int rc = m2sdr_stream_activate(_dev, M2SDR_RX);
            if (rc != M2SDR_ERR_OK) {
                SoapySDR::logf(SOAPY_SDR_ERROR,
                    "%s RX stream activation failed: %s",
                    isLitePCIe() ? "PCIe" : "USB", m2sdr_strerror(rc));
                return SOAPY_SDR_STREAM_ERROR;
            }
            _rx_stream.remainderHandle = -1;
            _rx_stream.remainderSamps = 0;
            _rx_stream.remainderOffset = 0;
        } else if (isLiteEth()) {
            if (_udp_inited)
                liteeth_udp_flush_rx(&_udp);
            _rx_stream.remainderHandle = -1;
            _rx_stream.remainderSamps = 0;
            _rx_stream.remainderOffset = 0;
            _rx_stream.vrt_sequence_valid = false;
            _rx_stream.rx_timeout_recovery_armed = true;
            {
                struct m2sdr_liteeth_rx_stream_config rx_config = makeLiteEthRxStreamConfig();
                int rc = m2sdr_liteeth_rx_stream_activate(_dev, &rx_config);
                if (rc != M2SDR_ERR_OK) {
                    SoapySDR::logf(SOAPY_SDR_ERROR,
                        "LiteEth RX stream activation failed: %s", m2sdr_strerror(rc));
                    return SOAPY_SDR_STREAM_ERROR;
                }
            }
            /* UDP helper is ready; nothing to start explicitly. */
        }
        _rx_stream.user_count = 0;
        _rx_stream.pendingReadBufs.clear();
        _rx_stream.burst_end = false;
        _rx_stream.time0_ns = this->getHardwareTime("");
        _rx_stream.time0_count = _rx_stream.user_count;
        _rx_stream.time_valid = (_rx_stream.samplerate > 0.0);
        _rx_stream.board_off_host_ns.store(0, std::memory_order_relaxed);
        /* Capture starts while activation is still configuring the datapath,
         * so the first buffers can legitimately carry hardware timestamps
         * slightly older than the anchor read above: only seed the
         * monotonicity clamp when timestamps are synthesized from it. */
        _rx_stream.last_time_ns = (_rx_dma_header_bytes != 0)
            ? std::numeric_limits<long long>::min()
            : _rx_stream.time0_ns;
        _rx_stream.time_warned = false;
        _rx_stream.hw_time_warned = false;
        _rx_stream.grid_valid = false;
        /* Timed activation: the capture starts now and readStream() drops the samples before
         * the requested time, which needs the hardware RX timestamps. */
        _rx_stream.start_time_ns = 0;
        if (flags & SOAPY_SDR_HAS_TIME) {
            if (_rx_dma_header_bytes != 0 && _rx_stream.time_valid) {
                _rx_stream.start_time_ns = timeNs;
                SoapySDR::logf(SOAPY_SDR_DEBUG,
                    "RX timed activation for %lld ns: earlier samples are dropped", (long long)timeNs);
            } else {
                SoapySDR::logf(SOAPY_SDR_WARNING,
                    "RX timed activation requested for %lld ns; no RX timestamps, starting immediately",
                    (long long)timeNs);
            }
        }

    /* TX */
    } else if (stream == TX_STREAM) {
        _tx_stream.stop_requested.store(false);
        if (usesLibm2sdrStream()) {
            for (size_t i = 0; i < _tx_stream.channels.size(); i++)
                channel_configure(SOAPY_SDR_TX, _tx_stream.channels[i]);
            /* Crossbar Mux: Select PCIe streaming (LiteUSB: selected by the activation). */
            if (isLitePCIe())
                litex_m2sdr_writel(_dev, CSR_CROSSBAR_MUX_SEL_ADDR, 0);
            int rc = m2sdr_stream_activate(_dev, M2SDR_TX);
            if (rc != M2SDR_ERR_OK) {
                SoapySDR::logf(SOAPY_SDR_ERROR,
                    "%s TX stream activation failed: %s",
                    isLitePCIe() ? "PCIe" : "USB", m2sdr_strerror(rc));
                return SOAPY_SDR_STREAM_ERROR;
            }
            _tx_stream.user_count = 0;
            setTxGating(true);
        } else if (isLiteEth()) {
            int rc = m2sdr_liteeth_tx_stream_activate(_dev);
            if (rc != M2SDR_ERR_OK) {
                SoapySDR::logf(SOAPY_SDR_ERROR,
                    "LiteEth TX stream activation failed: %s", m2sdr_strerror(rc));
                return SOAPY_SDR_STREAM_ERROR;
            }
            _tx_stream.pace_host_anchor = std::chrono::steady_clock::now();
            _tx_stream.pace_board_valid = false;
            _tx_stream.pace_time_valid = false;
            if (refreshTxPaceAnchor()) {
                _tx_stream.pace_board_start_ns = _tx_stream.pace_board_anchor_ns;
                _tx_stream.pace_board_valid = true;
            } else {
                SoapySDR::logf(SOAPY_SDR_WARNING,
                    "LiteEth TX pacing falls back to the host clock: board time not readable");
            }
            _tx_stream.paced_buffers = 0;
            _tx_stream.user_count = 0;
        }
        _tx_stream.pendingWriteBufs.clear();
        _tx_stream.burst_end = false;
        _tx_stream.remainderHandle = -1;
        _tx_stream.remainderSamps = 0;
        _tx_stream.remainderOffset = 0;
        _tx_stream.remainderFlags = 0;
        _tx_stream.remainderTimeNs = 0;
        _tx_stream.time_error = false;
        _tx_stream.status_time_ns = 0;
        resetTimedTxTimeline();
        _tx_stream.hw_next_valid = false;
        /* The on-time reference of the drift check is the bias of its estimate: it holds for the
         * whole activation, it is measured again only after a new activation. */
        _tx_stream.hw_check_ref_valid = false;
        _tx_stream.hw_catchup = false;
        _tx_stream.hw_late_checks = 0;
        _tx_stream.hw_early_checks = 0;
        _tx_stream.hw_ref_pending = false;
        _tx_stream.hw_ref_nsamples = 0;
        _tx_stream.hw_restamp_on_time = false;
        _tx_stream.board_read_host = {};
        _tx_stream.hw_last_write = {};
        if (_tx_stream.timed_tx_enabled)
            initTimedTxTimeline();
        if (flags & SOAPY_SDR_HAS_TIME) {
            SoapySDR::logf(SOAPY_SDR_DEBUG,
                "TX timed activation requested for %lld ns; timing is enforced by software TX placement",
                (long long)timeNs);
        }
    }

    return 0;
}

/* Deactivate the specified stream (disable DMA engine). */
int SoapyLiteXM2SDR::deactivateStream(
    SoapySDR::Stream *stream,
    const int flags,
    const long long timeNs) {
    if (stream != RX_STREAM && stream != TX_STREAM)
        return SOAPY_SDR_NOT_SUPPORTED;

    if (stream == RX_STREAM)
        _rx_stream.stop_requested.store(true);
    else
        _tx_stream.stop_requested.store(true);

    std::lock_guard<std::recursive_mutex> stream_lock(streamAccessMutex(stream));

    if (stream == RX_STREAM) {
        stopRxStreamUnlocked();
        if (flags & SOAPY_SDR_HAS_TIME) {
            SoapySDR::logf(SOAPY_SDR_WARNING,
                "RX timed deactivation requested for %lld ns; timing not supported, stopping immediately",
                (long long)timeNs);
        }
    } else if (stream == TX_STREAM) {
        stopTxStreamUnlocked();
        if (flags & SOAPY_SDR_HAS_TIME) {
            SoapySDR::logf(SOAPY_SDR_WARNING,
                "TX timed deactivation requested for %lld ns; timing not supported, stopping immediately",
                (long long)timeNs);
        }
    }
    return 0;
}

void SoapyLiteXM2SDR::stopRxStreamUnlocked()
{
    if (usesLibm2sdrStream()) {
        /* Disable the DMA engine for RX. */
        int rc = m2sdr_stream_deactivate(_dev, M2SDR_RX);
        if (rc != M2SDR_ERR_OK) {
            SoapySDR::logf(SOAPY_SDR_WARNING,
                "PCIe RX stream deactivation failed: %s", m2sdr_strerror(rc));
        }
    } else if (isLiteEth()) {
        int rc = m2sdr_liteeth_rx_stream_deactivate(_dev);
        if (rc != M2SDR_ERR_OK) {
            SoapySDR::logf(SOAPY_SDR_WARNING,
                "LiteEth RX stream deactivation failed: %s", m2sdr_strerror(rc));
        }
    }
    _rx_stream.burst_end = true;
}

void SoapyLiteXM2SDR::stopTxStreamUnlocked()
{
    if (usesLibm2sdrStream()) {
        /* Disable the DMA engine for TX. */
        int rc = m2sdr_stream_deactivate(_dev, M2SDR_TX);
        if (rc != M2SDR_ERR_OK) {
            SoapySDR::logf(SOAPY_SDR_WARNING,
                "PCIe TX stream deactivation failed: %s", m2sdr_strerror(rc));
        }
    } else if (isLiteEth()) {
        int rc = m2sdr_liteeth_tx_stream_deactivate(_dev);
        if (rc != M2SDR_ERR_OK) {
            SoapySDR::logf(SOAPY_SDR_WARNING,
                "LiteEth TX stream deactivation failed: %s", m2sdr_strerror(rc));
        }
    }
    _tx_stream.tx_timeline_valid = false;
}

void SoapyLiteXM2SDR::cleanupLiteEthUdpIfIdleUnlocked()
{
    if (isLiteEth() && _udp_inited && !_rx_stream.opened && !_tx_stream.opened) {
        liteeth_udp_cleanup(&_udp);
        _udp_inited = false;
        _nChannels = 0;
    }
}

/*******************************************************************
 * Direct buffer API
 ******************************************************************/

/* Retrieve the maximum transmission unit (MTU) for a stream. */
size_t SoapyLiteXM2SDR::getStreamMTU(SoapySDR::Stream *stream) const {
    if (stream == RX_STREAM) {
        /* Each sample is 2 * Complex{Int16}. */
        return _rx_buf_size / (_nChannels * _bytesPerComplex);
    } else if (stream == TX_STREAM) {
        return _tx_buf_size / (_nChannels * _bytesPerComplex);
    } else {
        throw std::runtime_error("SoapySDR::getStreamMTU(): Invalid stream.");
    }
}

/* Retrieve the number of direct access buffers available for a stream. */
size_t SoapyLiteXM2SDR::getNumDirectAccessBuffers(SoapySDR::Stream *stream) {
    if (stream != RX_STREAM && stream != TX_STREAM)
        throw std::runtime_error("SoapySDR::getNumDirectAccessBuffers(): Invalid stream.");

    std::lock_guard<std::recursive_mutex> stream_lock(streamAccessMutex(stream));

    if (stream == RX_STREAM) {
        return _rx_buf_count;
    } else if (stream == TX_STREAM) {
        return _tx_buf_count;
    }
    return 0;
}

/* Retrieve buffer addresses for a direct access buffer. */
int SoapyLiteXM2SDR::getDirectAccessBufferAddrs(
    SoapySDR::Stream *stream,
    const size_t handle,
    void **buffs) {
    if (stream != RX_STREAM && stream != TX_STREAM) {
        throw std::runtime_error("SoapySDR::getDirectAccessBufferAddrs(): Invalid stream.");
    }

    std::lock_guard<std::recursive_mutex> stream_lock(streamAccessMutex(stream));

    if (stream == RX_STREAM) {
        if (usesLibm2sdrStream())
            buffs[0] = (char *)_rx_stream.buf + handle * _rx_buf_stride + _rx_dma_header_bytes;
        else
            buffs[0] = (char *)_rx_stream.buf + handle * _rx_buf_size;
    } else if (stream == TX_STREAM) {
        if (usesLibm2sdrStream())
            buffs[0] = (char *)_tx_stream.buf + handle * _tx_buf_stride + _tx_dma_header_bytes;
        else
            buffs[0] = (char *)_tx_stream.buf + handle * _tx_buf_size;
    }
    return 0;
}

/***************************************************************************************************
 * Buffer Management
 **************************************************************************************************/

static inline long long samples_to_ns(double sample_rate, long long samples)
{
    if (sample_rate <= 0.0) {
        return 0;
    }
    const double ns = (static_cast<double>(samples) * 1e9) / sample_rate;
    return static_cast<long long>(std::llround(ns));
}

static inline size_t ns_to_samples_ceil(double sample_rate, long long ns)
{
    if (sample_rate <= 0.0 || ns <= 0) {
        return 0;
    }
    const double samples = (static_cast<double>(ns) * sample_rate) / 1e9;
    if (samples >= static_cast<double>(std::numeric_limits<size_t>::max())) {
        return std::numeric_limits<size_t>::max();
    }
    return static_cast<size_t>(std::ceil(samples));
}

static inline int timeout_us_to_ms(long timeout_us)
{
    if (timeout_us <= 0)
        return 0;
    return static_cast<int>((timeout_us + 999) / 1000);
}

static enum m2sdr_format soapy_stream_format_to_m2sdr(const std::string &format, uint32_t bit_mode)
{
    return (format == SOAPY_SDR_CS8 || bit_mode == 8) ?
        M2SDR_FORMAT_SC8_Q7 : M2SDR_FORMAT_SC16_Q11;
}

void SoapyLiteXM2SDR::refreshTimedTxDefaults()
{
    if (!_tx_stream.timed_tx_late_margin_configured) {
        if (_tx_stream.samplerate <= 0.0 || _tx_buf_size == 0 || _nChannels == 0) {
            _tx_stream.timed_tx_late_margin_ns = 0;
            return;
        }
        _tx_stream.timed_tx_late_margin_ns =
            samples_to_ns(_tx_stream.samplerate,
                          static_cast<long long>(this->getStreamMTU(TX_STREAM)));
    }
}

/* Ethernet TX pacing: a (host, board) time pair. The board time is read over Etherbone, and
 * a read delayed on the link (by the TX stream, or by the host) would shift the pacing late:
 * the host time is taken on both sides of the read, the board time is placed at their middle,
 * and a slow read leaves the previous pair in use. */
bool SoapyLiteXM2SDR::refreshTxPaceAnchor(void)
{
    try {
        const auto t0 = std::chrono::steady_clock::now();
        const long long board_ns = this->getHardwareTime("");
        const auto t1 = std::chrono::steady_clock::now();
        if (_tx_stream.pace_board_valid && (t1 - t0) > LITEETH_PACE_ANCHOR_MAX_RTT)
            return false;
        _tx_stream.pace_board_anchor_ns = board_ns;
        _tx_stream.pace_host_anchor     = t0 + (t1 - t0) / 2;
        return true;
    } catch (const std::exception &) {
        return false;
    }
}

/* Software timed TX keeps a sample timeline anchored to board time. */
void SoapyLiteXM2SDR::resetTimedTxTimeline()
{
    _tx_stream.tx_timeline_valid = false;
    _tx_stream.tx_next_time_ns = 0;
    _tx_stream.hw_burst_valid = false;
}

void SoapyLiteXM2SDR::initTimedTxTimeline()
{
    if (_tx_stream.samplerate <= 0.0) {
        resetTimedTxTimeline();
        return;
    }

    refreshTimedTxDefaults();
    const long long mtu_time_ns =
        samples_to_ns(_tx_stream.samplerate,
                      static_cast<long long>(this->getStreamMTU(TX_STREAM)));
    const long long lead_ns =
        samples_to_ns(_tx_stream.samplerate,
                      static_cast<long long>(_tx_stream.timed_tx_lead_buffers) *
                      static_cast<long long>(this->getStreamMTU(TX_STREAM)));
    _tx_stream.tx_next_time_ns =
        this->getHardwareTime("") + lead_ns + _tx_stream.timed_tx_latency_ns;
    _tx_stream.tx_timeline_valid = true;

    SoapySDR::logf(SOAPY_SDR_DEBUG,
        "TX timed timeline initialized: next=%lld ns lead=%lld ns latency=%lld ns mtu_time=%lld ns",
        (long long)_tx_stream.tx_next_time_ns,
        (long long)lead_ns,
        (long long)_tx_stream.timed_tx_latency_ns,
        (long long)mtu_time_ns);
}

int SoapyLiteXM2SDR::ensureTxRemainderBuffer(
    SoapySDR::Stream *stream,
    const long timeoutUs)
{
    if (_tx_stream.remainderHandle >= 0)
        return 0;

    size_t handle;
    int ret = this->acquireWriteBuffer(
        stream,
        handle,
        (void **)&_tx_stream.remainderBuff,
        timeoutUs);
    if (ret < 0)
        return ret;

    _tx_stream.remainderHandle = static_cast<int32_t>(handle);
    _tx_stream.remainderSamps = static_cast<size_t>(ret);
    _tx_stream.remainderOffset = 0;
    _tx_stream.remainderFlags = 0;
    _tx_stream.remainderTimeNs = 0;
    return 0;
}

/* Submit the current partial/full TX buffer; force is used for burst boundaries. */
int SoapyLiteXM2SDR::submitTxRemainder(
    SoapySDR::Stream *stream,
    const bool force)
{
    if (_tx_stream.remainderHandle < 0)
        return 0;
    if (_tx_stream.remainderOffset == 0)
        return 0;
    if (!force && _tx_stream.remainderSamps != 0)
        return 0;

    /* The DMA ring and UDP packets are fixed-size: a partial submit still
     * emits a full buffer, with the tail zero-filled by releaseWriteBuffer().
     * That tail occupies air time, so the timeline must account for it. */
    if (_tx_stream.timed_tx_enabled && _tx_stream.tx_timeline_valid &&
        _tx_stream.remainderSamps != 0) {
        _tx_stream.tx_next_time_ns +=
            samples_to_ns(_tx_stream.samplerate,
                          static_cast<long long>(_tx_stream.remainderSamps));
    }

    int submit_flags = _tx_stream.remainderFlags;
    /* The times of the application are on the sample grid of the RX stream; the gate of the gateware
     * compares with the board time. */
    const long long submit_time_ns = _tx_stream.remainderTimeNs +
        ((_tx_stream.remainderFlags & SOAPY_SDR_HAS_TIME) ?
            _rx_stream.grid_offset_ns.load(std::memory_order_relaxed) : 0);
    this->releaseWriteBuffer(stream,
                             _tx_stream.remainderHandle,
                             _tx_stream.remainderOffset,
                             submit_flags,
                             submit_time_ns);
    _tx_stream.remainderHandle = -1;
    _tx_stream.remainderSamps = 0;
    _tx_stream.remainderOffset = 0;
    _tx_stream.remainderBuff = nullptr;
    _tx_stream.remainderFlags = 0;
    _tx_stream.remainderTimeNs = 0;
    return 0;
}

/* Preserve timestamp metadata on the buffer containing the first payload sample. */
void SoapyLiteXM2SDR::markTxRemainderTime(const long long payloadTimeNs)
{
    if (_tx_stream.remainderHandle < 0)
        return;
    if (_tx_stream.remainderFlags & SOAPY_SDR_HAS_TIME)
        return;

    _tx_stream.remainderFlags |= SOAPY_SDR_HAS_TIME;
    _tx_stream.remainderTimeNs =
        payloadTimeNs -
        samples_to_ns(_tx_stream.samplerate,
                      static_cast<long long>(_tx_stream.remainderOffset));
}

int SoapyLiteXM2SDR::appendTxZeros(
    SoapySDR::Stream *stream,
    size_t numElems,
    const long timeoutUs)
{
    while (numElems > 0) {
        int ret = ensureTxRemainderBuffer(stream, timeoutUs);
        if (ret < 0)
            return ret;

        const size_t n = std::min(numElems, _tx_stream.remainderSamps);
        const size_t offset_bytes =
            _tx_stream.remainderOffset * _nChannels * _bytesPerComplex;
        std::memset(_tx_stream.remainderBuff + offset_bytes,
                    0,
                    n * _nChannels * _bytesPerComplex);

        _tx_stream.remainderSamps -= n;
        _tx_stream.remainderOffset += n;
        numElems -= n;

        if (_tx_stream.timed_tx_enabled && _tx_stream.tx_timeline_valid) {
            _tx_stream.tx_next_time_ns +=
                samples_to_ns(_tx_stream.samplerate, static_cast<long long>(n));
        }

        ret = submitTxRemainder(stream, false);
        if (ret < 0)
            return ret;
    }
    return 0;
}

int SoapyLiteXM2SDR::appendTxSamples(
    SoapySDR::Stream *stream,
    const void *const *buffs,
    size_t numElems,
    size_t userOffset,
    bool holdLast,
    const long timeoutUs)
{
    size_t appended = 0;

    while (numElems > 0) {
        int ret = ensureTxRemainderBuffer(stream, timeoutUs);
        if (ret < 0)
            return appended ? static_cast<int>(appended) : ret;

        const size_t n = std::min(numElems, _tx_stream.remainderSamps);
        const size_t remainderOffset =
            _tx_stream.remainderOffset * _nChannels * _bytesPerComplex;

        for (size_t i = 0; i < _tx_stream.channels.size(); i++) {
            this->interleave(
                buffs[i],
                _tx_stream.remainderBuff + remainderOffset +
                    (_tx_stream.channels[i] * _bytesPerComplex),
                n,
                _tx_stream.format,
                userOffset + appended
            );
        }

        _tx_stream.remainderSamps -= n;
        _tx_stream.remainderOffset += n;
        appended += n;
        numElems -= n;

        if (_tx_stream.timed_tx_enabled && _tx_stream.tx_timeline_valid) {
            _tx_stream.tx_next_time_ns +=
                samples_to_ns(_tx_stream.samplerate, static_cast<long long>(n));
        }

        if (!(holdLast && numElems == 0)) {
            ret = submitTxRemainder(stream, false);
            if (ret < 0)
                return appended ? static_cast<int>(appended) : ret;
        }
    }

    return static_cast<int>(appended);
}

/* Acquire a buffer for reading. */
int SoapyLiteXM2SDR::acquireReadBuffer(
    SoapySDR::Stream *stream,
    size_t &handle,
    const void **buffs,
    int &flags,
    long long &timeNs,
    const long timeoutUs) {
    if (stream != RX_STREAM) {
        return SOAPY_SDR_STREAM_ERROR;
    }

    std::lock_guard<std::recursive_mutex> stream_lock(_rx_stream_mutex);

    if (!_rx_stream.opened || _rx_stream.stop_requested.load())
        return SOAPY_SDR_STREAM_ERROR;

    if (_rx_stream.burst_end)
        flags |= SOAPY_SDR_END_BURST;

    if (isLiteEth()) {
        /* Pump UDP helper once with caller timeout (ms). */
        liteeth_udp_process(&_udp, timeout_us_to_ms(timeoutUs));

        int avail = liteeth_udp_buffers_available_read(&_udp);
        if (avail <= 0 && timeoutUs != 0 && _rx_stream.rx_timeout_recovery_armed) {
            _rx_stream.rx_timeout_recovery_armed = false;
            _rx_stream.rx_timeout_recoveries++;
            _udp.rx_timeout_recoveries++;

            (void)m2sdr_liteeth_rx_stream_deactivate(_dev);
            liteeth_udp_flush_rx(&_udp);

            struct m2sdr_liteeth_rx_stream_config rx_config = makeLiteEthRxStreamConfig();
            int rc = m2sdr_liteeth_rx_stream_activate(_dev, &rx_config);
            if (rc == M2SDR_ERR_OK) {
                int retry_ms = timeout_us_to_ms(timeoutUs);
                if (retry_ms <= 0 || retry_ms > 50)
                    retry_ms = 50;
                liteeth_udp_process(&_udp, retry_ms);
                avail = liteeth_udp_buffers_available_read(&_udp);
            } else {
                SoapySDR::logf(SOAPY_SDR_WARNING,
                    "LiteEth RX timeout recovery activation failed: %s", m2sdr_strerror(rc));
            }
        }
        if (avail <= 0) {
            return SOAPY_SDR_TIMEOUT;
        }

        uint8_t *src = liteeth_udp_next_read_buffer(&_udp);
        if (!src) {
            return SOAPY_SDR_TIMEOUT;
        }
        _rx_stream.rx_timeout_recovery_armed = true;

        if (_eth_mode == SoapyLiteXM2SDREthernetMode::VRT) {
            if (_udp.buf_size < VRT_SIGNAL_HEADER_BYTES) {
                return SOAPY_SDR_STREAM_ERROR;
            }
            const uint32_t common = read_be32(src + 0);
            const uint32_t packet_type = (common >> 28) & 0xF;
            const uint32_t packet_count = (common >> 16) & 0xF;
            const uint32_t packet_words = (common & 0xFFFF);
            if (packet_type != 0x1 || packet_words < 5) {
                SoapySDR_logf(SOAPY_SDR_WARNING, "Invalid/unsupported VRT RX packet (type=%u words=%u)",
                              packet_type, packet_words);
                return SOAPY_SDR_STREAM_ERROR;
            }
            size_t payload_bytes = static_cast<size_t>(packet_words - 5) * sizeof(uint32_t);
            if (payload_bytes > (_udp.buf_size - VRT_SIGNAL_HEADER_BYTES))
                payload_bytes = _udp.buf_size - VRT_SIGNAL_HEADER_BYTES;
            if (payload_bytes > _rx_buf_size)
                payload_bytes = _rx_buf_size;

            const uint32_t tsi_type = (common >> 22) & 0x3;
            const uint32_t tsf_type = (common >> 20) & 0x3;
            if (tsi_type != 0 || tsf_type != 0) {
                const uint64_t tsi = read_be32(src + 8);
                const uint64_t tsf = read_be64(src + 12);
                timeNs = static_cast<long long>(tsi * 1000000000ULL + (tsf / 1000ULL));
                flags |= SOAPY_SDR_HAS_TIME;
            }

            if (_rx_stream.vrt_sequence_valid) {
                const uint8_t expected =
                    static_cast<uint8_t>((_rx_stream.vrt_sequence_last + 1) & 0xF);
                if (packet_count != expected) {
                    const uint8_t lost =
                        static_cast<uint8_t>((packet_count - expected) & 0xF);
                    if (_rx_stream.vrt_sequence_gaps < 8) {
                        SoapySDR_logf(SOAPY_SDR_WARNING,
                            "LiteEth VRT RX packet sequence gap: expected=%u got=%u lost_mod16=%u",
                            expected, packet_count, lost);
                    }
                    _rx_stream.vrt_sequence_gaps++;
                    _rx_stream.vrt_packets_lost += lost;
                }
            }
            _rx_stream.vrt_sequence_last = static_cast<uint8_t>(packet_count);
            _rx_stream.vrt_sequence_valid = true;
            _rx_stream.vrt_packets++;

            buffs[0] = src + VRT_SIGNAL_HEADER_BYTES;
            handle   = 0;
            return static_cast<int>(payload_bytes / (_nChannels * _bytesPerComplex));
        }

        buffs[0] = src + _rx_dma_header_bytes;
        handle   = 0; /* dummy for LiteEth path */
        /* With the RX header, each buffer carries the board time of its first sample, exact
         * through lost datagrams. Without it, the time is synthesized from the board time
         * anchored at activation, and lost packets shift it late. */
        _rx_stream.user_count++;
        if (_rx_stream.time_valid && !(flags & SOAPY_SDR_HAS_TIME)) {
            const size_t samples_per_buffer = getStreamMTU(stream);
            struct m2sdr_metadata meta;
            if (_rx_dma_header_bytes != 0 &&
                m2sdr_get_buffer_metadata(_dev, M2SDR_RX, buffs[0], &meta) == M2SDR_ERR_OK &&
                (meta.flags & M2SDR_META_FLAG_HAS_TIME)) {
                timeNs = static_cast<long long>(meta.timestamp);
            } else {
                timeNs = _rx_stream.time0_ns +
                         samples_to_ns(_rx_stream.samplerate,
                                       static_cast<long long>(_rx_stream.user_count - _rx_stream.time0_count) *
                                       static_cast<long long>(samples_per_buffer));
            }
            flags |= SOAPY_SDR_HAS_TIME;
            if (timeNs < _rx_stream.last_time_ns)
                timeNs = _rx_stream.last_time_ns;
            else
                _rx_stream.last_time_ns = timeNs;
        }
        return getStreamMTU(stream);
    } else if (usesLibm2sdrStream()) {
        void *buffer = nullptr;
        unsigned total_samples = 0;
        int rc;
        if (timeoutUs == 0)
            rc = m2sdr_try_get_buffer(_dev, M2SDR_RX, &buffer, &total_samples);
        else
            rc = m2sdr_get_buffer(_dev, M2SDR_RX, &buffer, &total_samples,
                                  timeout_us_to_ms(timeoutUs));
        if (rc == M2SDR_ERR_TIMEOUT)
            return SOAPY_SDR_TIMEOUT;
        if (rc == M2SDR_ERR_OVERFLOW) {
            _rx_stream.pendingReadBufs.clear();
            _rx_stream.overflow = true;
            flags |= SOAPY_SDR_END_ABRUPT;
            _rx_stream.time0_ns = this->getHardwareTime("");
            _rx_stream.time0_count = _rx_stream.user_count;
            _rx_stream.time_valid = (_rx_stream.samplerate > 0.0);
            /* Hardware timestamps stay monotonic across drops on their own;
             * only the synthesized fallback needs re-anchoring. */
            if (_rx_dma_header_bytes == 0)
                _rx_stream.last_time_ns = _rx_stream.time0_ns;
            _rx_stream.time_warned = false;
            return SOAPY_SDR_OVERFLOW;
        }
        if (rc != M2SDR_ERR_OK) {
            SoapySDR::logf(SOAPY_SDR_ERROR,
                "m2sdr_get_buffer(RX) failed: %s", m2sdr_strerror(rc));
            return SOAPY_SDR_STREAM_ERROR;
        }

        buffs[0] = buffer;
        handle = static_cast<size_t>(_rx_stream.user_count++);
        _rx_stream.pendingReadBufs[handle] = buffer;

        /* The TX ring is cleared behind the DMA reader when the application writes; when it
         * does not (end of a burst), do it from here, now and then. Never wait for a TX call
         * in progress: it clears the ring by itself. */
        if (_tx_stream.opened && (_rx_stream.user_count % 4) == 0) {
            std::unique_lock<std::recursive_mutex> tx_lock(_tx_stream_mutex, std::try_to_lock);
            if (tx_lock.owns_lock())
                (void)m2sdr_tx_ring_housekeeping(_dev);
        }

        const size_t samples_per_buffer = total_samples / _nChannels;
        if (_rx_stream.time_valid && !(flags & SOAPY_SDR_HAS_TIME)) {
            /* Prefer the hardware capture time from the DMA header; it stays
             * exact across drops and overflows. The anchor + buffer-count
             * scheme remains as fallback for header-less gateware. */
            struct m2sdr_metadata meta;
            bool have_hw_time = false;
            if (_rx_dma_header_bytes != 0 &&
                m2sdr_get_buffer_metadata(_dev, M2SDR_RX, buffer, &meta) == M2SDR_ERR_OK &&
                (meta.flags & M2SDR_META_FLAG_HAS_TIME)) {
                timeNs = rxSampleGridTimeNs(static_cast<long long>(meta.timestamp), samples_per_buffer);
                have_hw_time = true;
            } else {
                timeNs = _rx_stream.time0_ns +
                         samples_to_ns(_rx_stream.samplerate,
                                       static_cast<long long>(_rx_stream.user_count - _rx_stream.time0_count) *
                                       static_cast<long long>(samples_per_buffer));
            }
            flags |= SOAPY_SDR_HAS_TIME;
            if (timeNs < _rx_stream.last_time_ns) {
                if (have_hw_time && !_rx_stream.hw_time_warned) {
                    SoapySDR::logf(SOAPY_SDR_WARNING,
                        "RX hardware timestamp regressed: %lld < %lld",
                        (long long)timeNs, (long long)_rx_stream.last_time_ns);
                    _rx_stream.hw_time_warned = true;
                }
                timeNs = _rx_stream.last_time_ns;
            } else {
                _rx_stream.last_time_ns = timeNs;
            }
        }
        return static_cast<int>(samples_per_buffer);
    }
    return SOAPY_SDR_STREAM_ERROR;
}

/* Release a read buffer after use. */
void SoapyLiteXM2SDR::releaseReadBuffer(
    SoapySDR::Stream *stream,
    size_t handle) {
    if (stream != RX_STREAM)
        return;

    std::lock_guard<std::recursive_mutex> stream_lock(_rx_stream_mutex);

    assert(handle != (size_t)-1 && "Attempt to release an invalid buffer (e.g., from an overflow).");

    if (usesLibm2sdrStream()) {
        auto it = _rx_stream.pendingReadBufs.find(handle);
        if (it != _rx_stream.pendingReadBufs.end()) {
            int rc = m2sdr_release_buffer(_dev, M2SDR_RX, it->second);
            if (rc != M2SDR_ERR_OK) {
                SoapySDR::logf(SOAPY_SDR_ERROR,
                    "m2sdr_release_buffer(RX) failed: %s", m2sdr_strerror(rc));
            }
            _rx_stream.pendingReadBufs.erase(it);
        }
    } else {
        (void)handle; /* UDP slot was advanced by next_read_buffer(). */
    }
}

/* Acquire a buffer for writing. */
int SoapyLiteXM2SDR::acquireWriteBuffer(
    SoapySDR::Stream *stream,
    size_t &handle,
    void **buffs,
    const long timeoutUs) {
    if (stream != TX_STREAM) {
        return SOAPY_SDR_STREAM_ERROR;
    }

    std::lock_guard<std::recursive_mutex> stream_lock(_tx_stream_mutex);

    if (!_tx_stream.opened || _tx_stream.stop_requested.load())
        return SOAPY_SDR_STREAM_ERROR;

    if (usesLibm2sdrStream()) {
        void *buffer = nullptr;
        unsigned total_samples = 0;
        int rc;
        if (timeoutUs == 0)
            rc = m2sdr_try_get_buffer(_dev, M2SDR_TX, &buffer, &total_samples);
        else
            rc = m2sdr_get_buffer(_dev, M2SDR_TX, &buffer, &total_samples,
                                  timeout_us_to_ms(timeoutUs));
        if (rc == M2SDR_ERR_TIMEOUT)
            return SOAPY_SDR_TIMEOUT;
        if (rc == M2SDR_ERR_UNDERFLOW && _tx_stream.timed_tx_hardware && !_tx_stream.hw_burst_valid) {
            /* Between two bursts (discontinuous TX, e.g. TDD), the ring runs dry: nothing to
             * send, the DMA reader airs the cleared buffers. The library resumed the fill ahead
             * of the reader, and the burst that starts is stamped, the gate holds it until its
             * time: not an underflow. */
            if (timeoutUs == 0)
                rc = m2sdr_try_get_buffer(_dev, M2SDR_TX, &buffer, &total_samples);
            else
                rc = m2sdr_get_buffer(_dev, M2SDR_TX, &buffer, &total_samples,
                                      timeout_us_to_ms(timeoutUs));
            if (rc == M2SDR_ERR_TIMEOUT)
                return SOAPY_SDR_TIMEOUT;
        }
        if (rc == M2SDR_ERR_UNDERFLOW) {
            _tx_stream.underflow = true;
            resetTimedTxTimeline();
            return SOAPY_SDR_UNDERFLOW;
        }
        if (rc != M2SDR_ERR_OK) {
            SoapySDR::logf(SOAPY_SDR_ERROR,
                "m2sdr_get_buffer(TX) failed: %s", m2sdr_strerror(rc));
            return SOAPY_SDR_STREAM_ERROR;
        }

        buffs[0] = buffer;
        handle = static_cast<size_t>(_tx_stream.user_count++);
        _tx_stream.pendingWriteBufs[handle] = static_cast<uint8_t *>(buffer);
        return static_cast<int>(total_samples / _nChannels);
    } else if (isLiteEth()) {
        uint8_t *dst = liteeth_udp_next_write_buffer(&_udp);
        if (!dst) {
            return SOAPY_SDR_TIMEOUT;
        }
        /* The samples follow the TX header, written when the buffer is released. */
        dst += _tx_dma_header_bytes;
        buffs[0] = dst;
        handle   = _tx_stream.user_count++;
        _tx_stream.pendingWriteBufs[handle] = dst;
        (void)timeoutUs;
        return getStreamMTU(stream);
    }
    return SOAPY_SDR_STREAM_ERROR;
}

/* Release a write buffer after use. */
void SoapyLiteXM2SDR::releaseWriteBuffer(
    SoapySDR::Stream *stream,
    size_t handle,
    const size_t numElems,
    int &flags,
    const long long timeNs) {
    if (stream != TX_STREAM)
        return;

    std::lock_guard<std::recursive_mutex> stream_lock(_tx_stream_mutex);

    if (flags & SOAPY_SDR_END_BURST) {
        _tx_stream.burst_end = true;
    }

    const size_t mtu = this->getStreamMTU(stream);
    if (numElems < mtu) {
        uint8_t *buf = nullptr;
        if (usesLibm2sdrStream()) {
            auto it = _tx_stream.pendingWriteBufs.find(handle);
            if (it != _tx_stream.pendingWriteBufs.end())
                buf = it->second;
        } else if (isLiteEth()) {
            auto it = _tx_stream.pendingWriteBufs.find(handle);
            if (it != _tx_stream.pendingWriteBufs.end())
                buf = it->second;
            else
                buf = reinterpret_cast<uint8_t*>(_tx_stream.remainderBuff);
        } else {
            return;
        }
        if (buf) {
            const size_t offset_bytes = numElems * _nChannels * _bytesPerComplex;
            const size_t zero_bytes = (mtu - numElems) * _nChannels * _bytesPerComplex;
            std::memset(buf + offset_bytes, 0, zero_bytes);
        }
    }

    if (usesLibm2sdrStream()) {
        auto it = _tx_stream.pendingWriteBufs.find(handle);
        if (it != _tx_stream.pendingWriteBufs.end()) {
            struct m2sdr_metadata meta;
            struct m2sdr_metadata *meta_ptr = nullptr;

            if (flags & SOAPY_SDR_HAS_TIME) {
                std::memset(&meta, 0, sizeof(meta));
                meta.flags = M2SDR_META_FLAG_HAS_TIME;
                meta.timestamp = static_cast<uint64_t>(timeNs);
                meta_ptr = &meta;
            }

            int rc = m2sdr_submit_buffer(_dev, M2SDR_TX, it->second,
                                         static_cast<unsigned>(numElems * _nChannels),
                                         meta_ptr);
            if (rc != M2SDR_ERR_OK) {
                _tx_stream.underflow = true;
                resetTimedTxTimeline();
                SoapySDR::logf(SOAPY_SDR_ERROR,
                    "m2sdr_submit_buffer(TX) failed: %s", m2sdr_strerror(rc));
            }
            _tx_stream.pendingWriteBufs.erase(it);
        }
    } else if (isLiteEth()) {
        const bool timed = (flags & SOAPY_SDR_HAS_TIME) != 0;
        {
            auto it = _tx_stream.pendingWriteBufs.find(handle);
            if (it != _tx_stream.pendingWriteBufs.end()) {
                /* Hardware timed TX: the header carries the transmit time of the buffer, 0
                 * for a buffer that follows the previous one. */
                if (_tx_dma_header_bytes != 0)
                    m2sdr_write_tx_header(it->second - _tx_dma_header_bytes,
                                          timed ? static_cast<uint64_t>(timeNs) : 0);
                _tx_stream.pendingWriteBufs.erase(it);
            }
        }

        /* Hardware timed TX: the gate holds a buffer in the TX FIFO of the gateware until its
         * transmit time, and UDP has no flow control, so a buffer sent too early overflows the
         * FIFO. A buffer is sent a lead before its transmit time at the earliest, the lead being
         * half of the FIFO at the stream rate. The transmit time of a buffer without a time
         * follows from the last timed one. */
        bool time_paced = false;
        if (_tx_stream.timed_tx_hardware && _tx_stream.rate_pacing &&
            _tx_stream.samplerate > 0.0 && _tx_stream.pace_board_valid) {
            if (timed) {
                _tx_stream.pace_time_base_ns = timeNs;
                _tx_stream.pace_time_buffers = 0;
                _tx_stream.pace_time_valid   = true;
            }
            if (_tx_stream.pace_time_valid) {
                const auto now = std::chrono::steady_clock::now();
                if (now - _tx_stream.pace_host_anchor > LITEETH_PACE_ANCHOR_MAX_AGE)
                    refreshTxPaceAnchor(); /* Keeps the previous pair on a failed or slow read. */
                const double bytes_per_s =
                    _tx_stream.samplerate * _nChannels * _bytesPerComplex;
                const long long lead_ns = std::min<long long>(
                    LITEETH_TX_LEAD_MAX_NS,
                    static_cast<long long>(0.5e9 * LITEETH_TX_FIFO_BYTES / bytes_per_s));
                const long long buffer_time_ns = _tx_stream.pace_time_base_ns +
                    samples_to_ns(_tx_stream.samplerate,
                        static_cast<long long>(_tx_stream.pace_time_buffers) *
                        static_cast<long long>(mtu));
                const auto target = _tx_stream.pace_host_anchor + std::chrono::nanoseconds(
                    buffer_time_ns - lead_ns - _tx_stream.pace_board_anchor_ns);
                /* In slices: a stream being stopped does not wait for a far transmit time. */
                while (!_tx_stream.stop_requested.load()) {
                    const auto wait_now = std::chrono::steady_clock::now();
                    if (target <= wait_now)
                        break;
                    std::this_thread::sleep_until(
                        std::min(target, wait_now + std::chrono::milliseconds(10)));
                }
                _tx_stream.pace_time_buffers++;
                if (flags & SOAPY_SDR_END_BURST)
                    _tx_stream.pace_time_valid = false;
                time_paced = true;
            }
        }

        if (!time_paced && _tx_stream.rate_pacing && _tx_stream.samplerate > 0.0) {
            /* Refresh the (host, board) anchor pair at a coarse cadence; the
             * board-time query costs an Etherbone round trip, while host
             * oscillator drift between refreshes stays in the ppm range. */
            if (_tx_stream.pace_board_valid &&
                (_tx_stream.paced_buffers % LITEETH_PACE_RESYNC_BUFFERS) == 0) {
                refreshTxPaceAnchor(); /* Keeps the previous pair on a failed or slow read. */
            }
            auto pace_target = [&]() {
                const long long samples =
                    static_cast<long long>(_tx_stream.paced_buffers) *
                    static_cast<long long>(mtu);
                const long long elapsed_ns =
                    samples_to_ns(_tx_stream.samplerate, samples);
                const long long anchor_offset_ns = _tx_stream.pace_board_valid
                    ? (_tx_stream.pace_board_start_ns + elapsed_ns -
                       _tx_stream.pace_board_anchor_ns)
                    : elapsed_ns;
                return _tx_stream.pace_host_anchor +
                    std::chrono::nanoseconds(anchor_offset_ns);
            };
            auto target = pace_target();
            const auto now = std::chrono::steady_clock::now();
            /* The timeline starts at the activation: a first write long after it, a pause between
             * bursts or a stall of the writer leaves it behind, and catching up at the line rate
             * would overflow the FIFO. Behind by more than half of the FIFO, the timeline starts
             * again from this buffer. */
            const double bytes_per_s =
                _tx_stream.samplerate * _nChannels * _bytesPerComplex;
            const auto max_lag = std::chrono::nanoseconds(
                static_cast<long long>(0.5e9 * LITEETH_TX_FIFO_BYTES / bytes_per_s));
            if (now - target > max_lag) {
                _tx_stream.paced_buffers = 0;
                if (_tx_stream.pace_board_valid) {
                    /* Starts from the board time now, from a new pair or the previous one. */
                    refreshTxPaceAnchor();
                    _tx_stream.pace_board_start_ns = _tx_stream.pace_board_anchor_ns +
                        std::chrono::duration_cast<std::chrono::nanoseconds>(
                            std::chrono::steady_clock::now() -
                            _tx_stream.pace_host_anchor).count();
                } else {
                    _tx_stream.pace_host_anchor = now;
                }
                target = pace_target();
            }
            if (target > now)
                std::this_thread::sleep_until(target);
        }
        if (liteeth_udp_write_submit(&_udp) < 0) {
            _tx_stream.underflow = true;
            resetTimedTxTimeline();
            SoapySDR_logf(SOAPY_SDR_ERROR, "UDP write_submit failed.");
        } else {
            _tx_stream.paced_buffers++;
        }
    }
}

/* Interleave CF32 samples. `offset` is the position in the user buffer only: `dst` already
 * points to where the samples go in the DMA buffer (same rule for the CS16 and CS8 versions). */
void SoapyLiteXM2SDR::interleaveCF32(
    const void *src,
    void *dst,
    uint32_t len,
    size_t offset) {
    const float *samples_cf32 = reinterpret_cast<const float*>(src) + (offset * _samplesPerComplex);
    const float tx_scale = static_cast<float>(_tx_cf32_scale);

    if (_bytesPerSample == 2) {
        litex_m2sdr::cf32_to_sc12_block(samples_cf32, reinterpret_cast<int16_t*>(dst), len,
            _nChannels * _samplesPerComplex, tx_scale, _samplesScaling);
    } else if (_bytesPerSample == 1) {
        litex_m2sdr::cf32_to_sc8_block(samples_cf32, reinterpret_cast<int8_t*>(dst), len,
            _nChannels * _samplesPerComplex, tx_scale, _samplesScaling);
    } else {
        SoapySDR_logf(SOAPY_SDR_ERROR, "Unsupported _bytesPerSample value: %u.", _bytesPerSample);
    }
}

/* Deinterleave CF32 samples. */
void SoapyLiteXM2SDR::deinterleaveCF32(
    const void *src,
    void *dst,
    uint32_t len,
    size_t offset) {
    float *samples_cf32 = reinterpret_cast<float*>(dst) + (offset * _samplesPerComplex);

    if (_bytesPerSample == 2) {
        /* Scale to float (-1.0 to 1.0 range) */
        litex_m2sdr::sc12_to_cf32_block(reinterpret_cast<const int16_t*>(src), samples_cf32, len,
            _nChannels * _samplesPerComplex, _samplesScaling);
    } else if (_bytesPerSample == 1) {
        /* Scale to float (-1.0 to 1.0 range) */
        litex_m2sdr::sc8_to_cf32_block(reinterpret_cast<const int8_t*>(src), samples_cf32, len,
            _nChannels * _samplesPerComplex, _samplesScaling);
    } else {
        SoapySDR_logf(SOAPY_SDR_ERROR, "Unsupported _bytesPerSample value: %u.", _bytesPerSample);
    }
}

/* Interleave CS16 samples */
void SoapyLiteXM2SDR::interleaveCS16(
    const void *src,
    void *dst,
    uint32_t len,
    size_t offset) {
    const int16_t *samples_cs16 = reinterpret_cast<const int16_t*>(src) + (offset * _samplesPerComplex);

    if (_bytesPerSample == 2) {
        int16_t *dst_int16 = reinterpret_cast<int16_t*>(dst);

        for (uint32_t i = 0; i < len; i++) {
            dst_int16[0] = samples_cs16[0]; /* I. */
            dst_int16[1] = samples_cs16[1]; /* Q. */
            samples_cs16 += 2;
            dst_int16 += _nChannels * _samplesPerComplex;
        }
    } else if (_bytesPerSample == 1) {
        litex_m2sdr::sc16_q11_to_sc8_block(samples_cs16, reinterpret_cast<int8_t*>(dst), len,
            2, _nChannels * _samplesPerComplex);
    } else {
        SoapySDR_logf(SOAPY_SDR_ERROR, "Unsupported _bytesPerSample value: %u.", _bytesPerSample);
    }
}

/* Deinterleave CS16 samples */
void SoapyLiteXM2SDR::deinterleaveCS16(
    const void *src,
    void *dst,
    uint32_t len,
    size_t offset) {
    int16_t *samples_cs16 = reinterpret_cast<int16_t*>(dst) + (offset * _samplesPerComplex);

    if (_bytesPerSample == 2) {
        const int16_t *src_int16 = reinterpret_cast<const int16_t*>(src);

        /* Samples of sample_bits bits, sign-extended (AD9361: 12-bit). */
        const int shift = usesRficBackend() ? 16 - static_cast<int>(_rfic.sample_bits) : 4;
        for (uint32_t i = 0; i < len; i++) {
            samples_cs16[0] = static_cast<int16_t>(src_int16[0] << shift) >> shift;  /* I. */
            samples_cs16[1] = static_cast<int16_t>(src_int16[1] << shift) >> shift;  /* Q. */
            samples_cs16 += 2;
            src_int16 += _nChannels * _samplesPerComplex;
        }
    } else if (_bytesPerSample == 1) {
        const int8_t *src_int8 = reinterpret_cast<const int8_t*>(src);

        for (uint32_t i = 0; i < len; i++) {
            samples_cs16[0] = static_cast<int16_t>(src_int8[0]); /* I. */
            samples_cs16[1] = static_cast<int16_t>(src_int8[1]); /* Q. */
            samples_cs16 += 2;
            src_int8 += _nChannels * _samplesPerComplex;
        }
    } else {
        printf("Unsupported _bytesPerSample value: %u\n", _bytesPerSample);
    }
}

/* Interleave CS8 samples */
void SoapyLiteXM2SDR::interleaveCS8(
    const void *src,
    void *dst,
    uint32_t len,
    size_t offset) {
    const int8_t *samples_cs8 = reinterpret_cast<const int8_t*>(src) + (offset * _samplesPerComplex);

    if (_bytesPerSample == 1) {
        litex_m2sdr::sc8_copy_block(samples_cs8, reinterpret_cast<int8_t*>(dst), len,
            2, _nChannels * _samplesPerComplex);
    } else if (_bytesPerSample == 2) {
        int16_t *dst_int16 = reinterpret_cast<int16_t*>(dst);
        for (uint32_t i = 0; i < len; i++) {
            dst_int16[0] = static_cast<int16_t>(samples_cs8[0]) << 4; /* I. */
            dst_int16[1] = static_cast<int16_t>(samples_cs8[1]) << 4; /* Q. */
            samples_cs8 += 2;
            dst_int16 += _nChannels * _samplesPerComplex;
        }
    } else {
        SoapySDR_logf(SOAPY_SDR_ERROR, "Unsupported _bytesPerSample value: %u.", _bytesPerSample);
    }
}

/* Deinterleave CS8 samples */
void SoapyLiteXM2SDR::deinterleaveCS8(
    const void *src,
    void *dst,
    uint32_t len,
    size_t offset) {
    int8_t *samples_cs8 = reinterpret_cast<int8_t*>(dst) + (offset * _samplesPerComplex);

    if (_bytesPerSample == 1) {
        litex_m2sdr::sc8_copy_block(reinterpret_cast<const int8_t*>(src), samples_cs8, len,
            _nChannels * _samplesPerComplex, 2);
    } else if (_bytesPerSample == 2) {
        litex_m2sdr::sc16_q11_to_sc8_block(reinterpret_cast<const int16_t*>(src), samples_cs8, len,
            _nChannels * _samplesPerComplex, 2);
    } else {
        SoapySDR_logf(SOAPY_SDR_ERROR, "Unsupported _bytesPerSample value: %u.", _bytesPerSample);
    }
}

/* Interleave samples */
void SoapyLiteXM2SDR::interleave(
    const void *src,
    void *dst,
    uint32_t len,
    const std::string &format,
    size_t offset) {
    if (format == SOAPY_SDR_CF32) {
        interleaveCF32(src, dst, len, offset);
    } else if (format == SOAPY_SDR_CS16) {
        interleaveCS16(src, dst, len, offset);
    } else if (format == SOAPY_SDR_CS8) {
        interleaveCS8(src, dst, len, offset);
    } else {
        SoapySDR_logf(SOAPY_SDR_ERROR, "Unsupported format: %s.", format.c_str());
    }
}

/* Deinterleave samples */
void SoapyLiteXM2SDR::deinterleave(
    const void *src,
    void *dst,
    uint32_t len,
    const std::string &format,
    size_t offset) {
    if (format == SOAPY_SDR_CF32) {
        deinterleaveCF32(src, dst, len, offset);
    } else if (format == SOAPY_SDR_CS16) {
        deinterleaveCS16(src, dst, len, offset);
    } else if (format == SOAPY_SDR_CS8) {
        deinterleaveCS8(src, dst, len, offset);
    } else {
        SoapySDR_logf(SOAPY_SDR_ERROR, "Unsupported format: %s.", format.c_str());
    }
}

/* Read from the RX stream. */
int SoapyLiteXM2SDR::readStream(
    SoapySDR::Stream *stream,
    void *const *buffs,
    const size_t numElems,
    int &flags,
    long long &timeNs,
    const long timeoutUs) {
    if (stream != RX_STREAM) {
        return SOAPY_SDR_NOT_SUPPORTED;
    }

    std::lock_guard<std::recursive_mutex> stream_lock(_rx_stream_mutex);

    if (!_rx_stream.opened || _rx_stream.stop_requested.load())
        return SOAPY_SDR_STREAM_ERROR;

    /* flags is an output: an application that passes the same variable at each call (srsRAN
     * 4G) would otherwise see the END_ABRUPT of one overflow on every read after it. */
    flags = 0;

    /* Determine the number of samples to return, respecting the MTU. */
    size_t returnedElems = std::min(numElems, this->getStreamMTU(stream));

    size_t samp_avail = 0;

    /* If there's a remainder buffer from a previous read, process that first. */
    if (_rx_stream.remainderHandle >= 0) {
        const size_t n = std::min(_rx_stream.remainderSamps, returnedElems);
        const uint32_t remainderOffset = _rx_stream.remainderOffset *  _nChannels *_bytesPerComplex;

        if (n < returnedElems) {
            samp_avail = n;
        }

        if (_rx_stream.time_valid) {
            timeNs = _rx_stream.remainderTimeNs +
                     samples_to_ns(_rx_stream.samplerate, _rx_stream.remainderOffset);
            flags |= SOAPY_SDR_HAS_TIME;
            if (timeNs < _rx_stream.last_time_ns) {
                timeNs = _rx_stream.last_time_ns;
            } else {
                _rx_stream.last_time_ns = timeNs;
            }
        } else if (_rx_stream.samplerate <= 0.0 && !_rx_stream.time_warned) {
            SoapySDR::log(SOAPY_SDR_WARNING,
                "RX sample rate not set; not providing SOAPY_SDR_HAS_TIME");
            _rx_stream.time_warned = true;
        }

        /* Read out channels from the remainder buffer. */
        for (size_t i = 0; i < _rx_stream.channels.size(); i++) {
            const uint32_t chan = _rx_stream.channels[i];
            this->deinterleave(
                _rx_stream.remainderBuff + (remainderOffset + chan * _bytesPerComplex),
                buffs[i],
                n,
                _rx_stream.format,
                0
            );
        }
        _rx_stream.remainderSamps -= n;
        _rx_stream.remainderOffset += n;

        if (_rx_stream.remainderSamps == 0) {
            this->releaseReadBuffer(stream, _rx_stream.remainderHandle);
            _rx_stream.remainderHandle = -1;
            _rx_stream.remainderOffset = 0;
        }

        if (n == returnedElems) {
            return returnedElems;
        }
    }

    /* Acquire a new read buffer from the DMA engine / UDP helper.
     *
     * The buffer comes with its own time (hardware timestamp of its header). When this read
     * started in the rest of the previous buffer, flags already has HAS_TIME and timeNs is the
     * time of that rest: they must not be given to acquireReadBuffer(), which would then keep
     * them, and the new buffer would get the time of the rest. Its time, and the time of all
     * the samples after it, would be late by the samples already taken, at every read that
     * spans two buffers. */
    size_t handle;
    int buf_flags;
    long long buf_time_ns;
    int ret;
    /* A timed activation drops the buffers captured before the start time. The caller waits for
     * the first sample like on any other read, up to its timeout: a TIMEOUT per dropped buffer
     * (177 us at 11.52 MSPS) would use up the retries of an application in a few milliseconds
     * (srsRAN Project gNB: 10 of them, then the read is given up and the cell never transmits). */
    const auto start_deadline = std::chrono::steady_clock::now() +
        std::chrono::microseconds(timeoutUs > 0 ? timeoutUs : 0);
    for (;;) {
        buf_flags = flags & ~SOAPY_SDR_HAS_TIME;
        buf_time_ns = 0;
        ret = this->acquireReadBuffer(
            stream,
            handle,
            (const void **)&_rx_stream.remainderBuff,
            buf_flags,
            buf_time_ns,
            timeoutUs);
        flags |= (buf_flags & ~SOAPY_SDR_HAS_TIME);

        if (ret < 0) {
            if ((ret == SOAPY_SDR_TIMEOUT) && (samp_avail > 0)) {
                return samp_avail;
            }
            return ret;
        }

        _rx_stream.remainderHandle = handle;
        _rx_stream.remainderSamps = ret;
        _rx_stream.remainderTimeNs = buf_time_ns;

        /* Timed activation: drop what was captured before the requested start time. */
        if (_rx_stream.start_time_ns != 0 && samp_avail == 0 && (buf_flags & SOAPY_SDR_HAS_TIME)) {
            const long long buf_end_ns = buf_time_ns + samples_to_ns(_rx_stream.samplerate, ret);
            if (buf_end_ns <= _rx_stream.start_time_ns) {
                this->releaseReadBuffer(stream, _rx_stream.remainderHandle);
                _rx_stream.remainderHandle = -1;
                _rx_stream.remainderSamps = 0;
                _rx_stream.remainderOffset = 0;
                if (!_rx_stream.stop_requested.load() &&
                    std::chrono::steady_clock::now() < start_deadline)
                    continue;
                return SOAPY_SDR_TIMEOUT;
            }
            if (buf_time_ns < _rx_stream.start_time_ns) {
                size_t skip = ns_to_samples_ceil(_rx_stream.samplerate, _rx_stream.start_time_ns - buf_time_ns);
                if (skip > _rx_stream.remainderSamps)
                    skip = _rx_stream.remainderSamps;
                _rx_stream.remainderOffset += skip;
                _rx_stream.remainderSamps -= skip;
            }
            _rx_stream.start_time_ns = 0;
        }
        break;
    }

    const size_t n = std::min((returnedElems - samp_avail), _rx_stream.remainderSamps);

    if (samp_avail > 0) {
        /* The first sample returned is from the previous buffer: its time is already set. */
    } else if (_rx_stream.time_valid) {
        timeNs = _rx_stream.remainderTimeNs +
                 samples_to_ns(_rx_stream.samplerate, _rx_stream.remainderOffset);
        flags |= SOAPY_SDR_HAS_TIME;
        if (timeNs < _rx_stream.last_time_ns) {
            timeNs = _rx_stream.last_time_ns;
        } else {
            _rx_stream.last_time_ns = timeNs;
        }
    } else if (_rx_stream.samplerate <= 0.0 && !_rx_stream.time_warned) {
        SoapySDR::log(SOAPY_SDR_WARNING,
            "RX sample rate not set; not providing SOAPY_SDR_HAS_TIME");
        _rx_stream.time_warned = true;
    }

    /* Read out channels from the new buffer (from its start, or after the samples dropped by
     * a timed activation). */
    const size_t newOffset = _rx_stream.remainderOffset * _nChannels * _bytesPerComplex;
    for (size_t i = 0; i < _rx_stream.channels.size(); i++) {
        const uint32_t chan = _rx_stream.channels[i];
        this->deinterleave(
            _rx_stream.remainderBuff + newOffset + (chan * _bytesPerComplex),
            buffs[i],
            n,
            _rx_stream.format,
            samp_avail
        );
    }
    _rx_stream.remainderSamps -= n;
    _rx_stream.remainderOffset += n;

    if (_rx_stream.remainderSamps == 0) {
        this->releaseReadBuffer(stream, _rx_stream.remainderHandle);
        _rx_stream.remainderHandle = -1;
        _rx_stream.remainderOffset = 0;
    }

    if (flags & SOAPY_SDR_HAS_TIME) {
        const long long end_ns = timeNs + samples_to_ns(_rx_stream.samplerate,
            static_cast<long long>(samp_avail + n));
        _rx_stream.last_end_ns.store(end_ns, std::memory_order_relaxed);
        if (isLiteUSB())
            rxTrackBoardOffset(end_ns);
    }
    return static_cast<int>(samp_avail + n);
}

static long long steady_ns(const std::chrono::steady_clock::time_point t)
{
    return std::chrono::duration_cast<std::chrono::nanoseconds>(t.time_since_epoch()).count();
}

/* USB3: board time against the host clock, for the timed-TX checks.
 *
 * The end time of the last RX samples lags the board time by their delivery: USB3 delivers the RX
 * buffers by transfers of several, all at the end of the transfer. At 5 MSPS 2R the end of the
 * last samples read was 1.8 ms behind, and the estimate of the timed-TX check read that much early
 * (more at lower rates). The samples just read end at the board time at the latest: the end time
 * minus the host time at the read is the offset of the two clocks minus a delay, the smallest for
 * the last buffer of a transfer read as soon as it arrives. The largest over a window of 50 ms
 * (with the one before: a new window starts from the last) is the offset within a few tens of
 * microseconds. The two clocks drift apart by a few ppm: under a microsecond over the windows. */
void SoapyLiteXM2SDR::rxTrackBoardOffset(long long end_ns)
{
    static constexpr long long window_ns = 50000000;
    const long long host_ns = steady_ns(std::chrono::steady_clock::now());
    const long long off = end_ns - host_ns;
    if (_rx_stream.board_off_host_ns.load(std::memory_order_relaxed) == 0 ||
        host_ns - _rx_stream.board_off_host_ns.load(std::memory_order_relaxed) > window_ns) {
        /* First samples, or after a pause of the reader: start again. */
        _rx_stream.board_off_cur       = off;
        _rx_stream.board_off_prev      = off;
        _rx_stream.board_off_window_ns = host_ns;
    } else if (host_ns - _rx_stream.board_off_window_ns > window_ns) {
        _rx_stream.board_off_prev      = _rx_stream.board_off_cur;
        _rx_stream.board_off_cur       = off;
        _rx_stream.board_off_window_ns = host_ns;
    } else {
        _rx_stream.board_off_cur = std::max(_rx_stream.board_off_cur, off);
    }
    _rx_stream.board_off_ns.store(std::max(_rx_stream.board_off_cur, _rx_stream.board_off_prev),
        std::memory_order_relaxed);
    _rx_stream.board_off_host_ns.store(host_ns, std::memory_order_relaxed);
}

/* Time of an RX buffer on the sample grid.
 *
 * The header of a buffer holds the board time at its first sample: exact, but with a few nanoseconds of jitter
 * (the board clock and the sample clock are two domains), and at a phase against the sample period that
 * changes at each activation. An application that counts in samples rounds each timestamp to a sample: when
 * the phase sits near the rounding point, its timestamps then step by one sample more or less than the
 * samples it received, at random, thousands of times per second.
 *
 * So the timestamps returned are whole numbers of sample periods that advance with the samples delivered,
 * and nothing else: a clock made of the sample count. It is set from the hardware time at the first buffer,
 * and again when the hardware time is half a buffer away or more (lost buffers).
 *
 * Board clock and sample clock may not be locked together (refclk_ppm_mode=rfic: one sample of slip in tens
 * of seconds). Following the board time would then step the timestamps by one sample now and then, which
 * breaks the timing of a base station each time. Instead, the difference between the two clocks is tracked
 * (grid_offset_ns, smoothed) and added to the time of the timed TX buffers, which the gateware compares with
 * the board time. */
long long SoapyLiteXM2SDR::rxSampleGridTimeNs(long long hw_time_ns, size_t samples)
{
    const double rate = _rx_stream.samplerate;
    if (rate <= 0.0)
        return hw_time_ns;
    const double hw_pos = static_cast<double>(hw_time_ns) * rate / 1e9;
    bool anchor = !_rx_stream.grid_valid;
    if (!anchor && std::fabs(hw_pos - static_cast<double>(_rx_stream.grid_next)) > 0.5 * static_cast<double>(samples))
        anchor = true;
    if (anchor) {
        _rx_stream.grid_next  = std::llround(hw_pos);
        _rx_stream.grid_valid = true;
    }
    const long long time_ns = samples_to_ns(rate, _rx_stream.grid_next);
    const double offset_ns  = static_cast<double>(hw_time_ns - time_ns);
    if (anchor)
        _rx_stream.grid_offset_avg_ns = offset_ns;
    else
        _rx_stream.grid_offset_avg_ns += (offset_ns - _rx_stream.grid_offset_avg_ns) / 256.0;
    _rx_stream.grid_offset_ns.store(std::llround(_rx_stream.grid_offset_avg_ns), std::memory_order_relaxed);
    _rx_stream.grid_next += static_cast<long long>(samples);
    return time_ns;
}

/* TX DMA reader position for the timed-TX checks. The count of the stream statistics is the one of
 * the last reader interrupt: up to dma_buffer_per_irq - 1 buffers behind. With one interrupt every 4
 * buffers (178 us at 23.04 MSPS 2T2R) the queue read that much too long, the check read the stream
 * up to that much late, and tx_strict_timing caught up streams that were on time: measured on a
 * cabled 2x2 link at 20 MHz, about 8 catch-ups a second, each dropping about 0.4 ms of uplink (TCP
 * uplink 12 instead of 47 Mbit/s). The live position (one register read per check) has no such
 * error. Same arithmetic as the kernel's reader interrupt; a position a little behind the count, or
 * a failed read, keeps the count. */
long long SoapyLiteXM2SDR::txReaderLiveCount(long long irq_count)
{
#ifdef CSR_PCIE_DMA0_READER_TABLE_LOOP_STATUS_ADDR
    /* USB3: the count is the one of the transfers completed, collected at the call. */
    if (!isLitePCIe())
        return irq_count;
    const long long count = static_cast<long long>(_tx_buf_count);
    uint32_t loop_status = 0;
    if (count <= 0 || irq_count <= 0 ||
        m2sdr_reg_read(_dev, CSR_PCIE_DMA0_READER_TABLE_LOOP_STATUS_ADDR, &loop_status) != 0)
        return irq_count;
    const long long live_index  = static_cast<long long>(loop_status & 0xffff) % count;
    const long long delta       = (live_index - irq_count % count + count) % count;
    if (delta > count / 2)
        return irq_count;
    return irq_count + delta;
#else
    return irq_count;
#endif
}

/* Board time for the timed-TX checks: the end of the last RX samples when an RX stream runs
 * (no register access, which costs on every TX write; *rx_lag set: it lags the board time by
 * their delivery), USB3 with an RX stream: the board time from them (see rxTrackBoardOffset()),
 * the board clock otherwise. */
long long SoapyLiteXM2SDR::txCheckNowNs(bool *rx_lag)
{
    if (rx_lag)
        *rx_lag = false;
    if (_rx_stream.opened && isLiteUSB()) {
        const long long host_ns = steady_ns(std::chrono::steady_clock::now());
        const long long updated = _rx_stream.board_off_host_ns.load(std::memory_order_relaxed);
        if (updated != 0 && host_ns - updated < 100000000)
            return host_ns + _rx_stream.board_off_ns.load(std::memory_order_relaxed);
    }
    const long long rx_end = _rx_stream.last_end_ns.load(std::memory_order_relaxed);
    if (_rx_stream.opened && rx_end != 0) {
        if (rx_lag)
            *rx_lag = true;
        return rx_end;
    }
    return txBoardTimeNs();
}

/* Board clock for the timed-TX checks, 0 on a failed read. A read costs a round trip on the link:
 * about 1 us over PCIe, but 1.5 ms over USB3 while the TX stream runs (the control transfers wait
 * behind the bulk ones). Read at each write that starts a burst, it made a stream stop for good
 * after a stall of the writer: each write was then late and dropped, and each drop read the clock
 * again, so the writer, already behind, lost 1.5 ms per write against 0.4 ms of samples, and
 * never caught up (measured over USB3 at 5 MSPS with a 30 ms stall: the stream silent for its
 * last 3.5 s). So a read serves for 10 ms, the time elapsed since its middle added. */
long long SoapyLiteXM2SDR::txBoardTimeNs()
{
    static constexpr std::chrono::milliseconds max_age(10);
    const auto now = std::chrono::steady_clock::now();
    if (_tx_stream.board_read_host.time_since_epoch().count() != 0 &&
        now - _tx_stream.board_read_host < max_age) {
        return _tx_stream.board_read_ns + std::chrono::duration_cast<std::chrono::nanoseconds>(
            now - _tx_stream.board_read_host).count();
    }
    try {
        const auto t0 = std::chrono::steady_clock::now();
        const long long board_ns = this->getHardwareTime("");
        const auto t1 = std::chrono::steady_clock::now();
        _tx_stream.board_read_ns   = board_ns;
        _tx_stream.board_read_host = t0 + (t1 - t0) / 2;
        return board_ns + std::chrono::duration_cast<std::chrono::nanoseconds>(
            t1 - _tx_stream.board_read_host).count();
    } catch (const std::exception &) {
        return 0;
    }
}

/* Age a TX burst must have before the timed-TX check looks at it, in samples.
 *
 * 50 ms by default: the estimate of the check needs a queue that drains at the sample rate.
 *
 * tx_strict_timing=1 (a terminal) cannot wait that long in two cases, where each check starts a new burst
 * and so a new wait:
 * - No on-time reference yet, after an activation. It takes two to four checks to get one, and the stream
 *   can be milliseconds off meanwhile. srsUE starts its TX stream about 100 ms before its first PRACH
 *   preamble: with 50 ms per check the first two preambles went out mistimed. 10 ms.
 * - A catch-up is due, after a write that came too late (the application stalled). The stream is late
 *   until the catch-up is done. 2.5 ms: the gate has released the first buffer by then (an application
 *   writes 1.5 to 3 ms ahead). */
long long SoapyLiteXM2SDR::txCheckMinBurstSamples() const
{
    double fraction = 20.0;
    if (_tx_stream.strict_timing) {
        if (_tx_stream.hw_catchup)
            fraction = 400.0;
        else if (!_tx_stream.hw_check_ref_valid)
            fraction = 100.0;
    }
    return static_cast<long long>(_tx_stream.samplerate / fraction);
}

/* TX FIFO of the gateware between the DMA reader and the RFIC (bytes). */
#define M2SDR_TX_FIFO_BYTES 65536LL
/* USB3: TX FIFO of the Bulk OUT endpoint, before it (see gateware/usb3.py), and the packet slots
 * of the endpoint (16 of 1 KiB, before that one), in bytes. */
#define M2SDR_USB3_TX_FIFO_BYTES (262144LL + 16384LL)

/* Ethernet: estimate of the timed-TX check, the time the next sample should air at minus the time
 * it airs at (negative: late), as for PCIe. That sample airs after the TX FIFO of the Ethernet
 * streamer, the FIFO of the RFIC behind it (64 KiB of 16-bit samples, after the 8-bit expansion)
 * and the samples of the buffer not sent yet. The board time comes from the pacing anchor, at the
 * middle of the read of the level; a slow read is not used. The FIFO of the RFIC is full only
 * while the TX FIFO holds data: with less (exact = false), the estimate is a bound, early or on
 * time, never late. */
bool SoapyLiteXM2SDR::txEthCheckEstimate(long long &estimate_ns, bool &exact)
{
#if USE_LITEETH && defined(CSR_ETH_TX_STATUS_FIFO_LEVEL_ADDR)
    if (!_tx_eth_fifo_level_supported || !_tx_stream.pace_board_valid || _nChannels == 0)
        return false;
    uint32_t words = 0;
    const auto t0 = std::chrono::steady_clock::now();
    if (m2sdr_reg_read(_dev, CSR_ETH_TX_STATUS_FIFO_LEVEL_ADDR, &words) != 0)
        return false;
    const auto t1 = std::chrono::steady_clock::now();
    /* A level above the depth is the answer to another read. */
    if ((t1 - t0) > LITEETH_PACE_ANCHOR_MAX_RTT || words > LITEETH_TX_FIFO_BYTES / 8)
        return false;
    const long long board_ns = _tx_stream.pace_board_anchor_ns +
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            t0 + (t1 - t0) / 2 - _tx_stream.pace_host_anchor).count();
    const long long now_ns = board_ns - _rx_stream.grid_offset_ns.load(std::memory_order_relaxed);
    const long long nch = static_cast<long long>(_nChannels);
    const long long queued = static_cast<long long>(words) * 8 / (nch * _bytesPerComplex) +
        M2SDR_TX_FIFO_BYTES / (nch * 4) + static_cast<long long>(_tx_stream.remainderOffset);
    const long long air_next_ns = now_ns + samples_to_ns(_tx_stream.samplerate, queued);
    const long long intended_ns = _tx_stream.hw_next_ns -
        (_tx_gate_offset_applied_ns - _tx_gate_pipeline_ns);
    estimate_ns = intended_ns - air_next_ns;
    exact = words >= LITEETH_TX_CHECK_MIN_WORDS;
    return true;
#else
    (void)estimate_ns;
    (void)exact;
    return false;
#endif
}

/* Write to the TX stream. */
int SoapyLiteXM2SDR::writeStream(
    SoapySDR::Stream *stream,
    const void *const *buffs,
    const size_t numElems,
    int &flags,
    const long long timeNsIn,
    const long timeoutUs) {
    if (stream != TX_STREAM) {
        return SOAPY_SDR_NOT_SUPPORTED;
    }

    std::lock_guard<std::recursive_mutex> stream_lock(_tx_stream_mutex);
    long long timeNs = timeNsIn;
    bool has_time = (flags & SOAPY_SDR_HAS_TIME) != 0;

    if (!_tx_stream.opened || _tx_stream.stop_requested.load())
        return SOAPY_SDR_STREAM_ERROR;

    const size_t returnedElems = std::min(numElems, this->getStreamMTU(stream));
    const bool forceFlush = (flags & (SOAPY_SDR_END_BURST | SOAPY_SDR_ONE_PACKET)) != 0;
    /* First samples of a timed write that overlaps the previous one, not sent (see below). */
    size_t tx_skip = 0;

    /* Time of the next sample of the hardware timed stream. It is counted in samples from the last time given
     * by the application. Adding the duration of each write, rounded to the nanosecond, drifts: a write of 2044
     * samples at 11.52 MSPS lasts 177430.556 ns, counted as 177431, which is +2.5 ppm. An application that stamps
     * only the first write of a burst (UHD) then had this time ahead by several microseconds per second; after a
     * few minutes the drift check found the stream "early" by its tolerance and stamped it again with that
     * time: the stream jumped by the error accumulated (more than half a millisecond). */
    auto hwNextSet = [this](const long long time_ns) {
        _tx_stream.hw_next_base_ns = time_ns;
        _tx_stream.hw_next_samples = 0;
        _tx_stream.hw_next_ns      = time_ns;
    };
    auto hwNextAdvance = [this](const long long samples) {
        _tx_stream.hw_next_samples += samples;
        _tx_stream.hw_next_ns = _tx_stream.hw_next_base_ns +
            samples_to_ns(_tx_stream.samplerate, _tx_stream.hw_next_samples);
    };

    /* Initialize/rebuild the software timeline before interpreting timed writes. */
    if (_tx_stream.timed_tx_enabled && _tx_stream.samplerate > 0.0) {
        refreshTimedTxDefaults();
        if (!_tx_stream.tx_timeline_valid)
            initTimedTxTimeline();
    } else if ((_tx_stream.timed_tx_enabled || _tx_stream.timed_tx_hardware) &&
               _tx_stream.samplerate <= 0.0 && (flags & SOAPY_SDR_HAS_TIME)) {
        /* Hardware mode needs the rate too: the buffer stamp is rescaled by the write's
         * sample offset within the buffer (markTxRemainderTime). */
        SoapySDR::log(SOAPY_SDR_ERROR,
            "TX timed write requested before the TX sample rate was configured");
        return SOAPY_SDR_STREAM_ERROR;
    }

    /* Hardware timed TX: after the first timed write, the stream keeps its own time. When the
     * continuity is broken (TX underflow, or a write that does not follow the previous one),
     * the next buffer is stamped again with that time; if that time is already too close to
     * be met, the samples are dropped here, as a radio drops late packets, until the stream
     * is back on time. Without this, after an underflow the samples went out late by the
     * duration of the gap, for the rest of the stream. */
    if (_tx_stream.timed_tx_hardware && _tx_stream.samplerate > 0.0 && returnedElems > 0) {
        /* USB3: a writer that stalls longer than the TX queue (the ring and the FIFOs of the
         * gateware: 21 ms at 5 MSPS 2T) lets the ring run dry, and USB3, unlike PCIe, reports no
         * underflow: the samples written after the stall went out late by the gap, for the rest
         * of the burst (8.4 ms late after each 30 ms stall at 5 MSPS, a stream stamped at each
         * write as well as one stamped only at its start). Each write after a pause of the writer
         * looks at the ring; empty, the next buffer is stamped again with its time, as after an
         * underflow over PCIe. On time, what the FIFOs still hold ends at that time, and the gate
         * holds the buffer to it; late, the samples are dropped until the stream is back on time
         * (see below). */
        if (isLiteUSB()) {
            const auto write_now = std::chrono::steady_clock::now();
            const auto pause = std::max<std::chrono::nanoseconds>(std::chrono::milliseconds(1),
                std::chrono::nanoseconds(2 * samples_to_ns(_tx_stream.samplerate,
                    static_cast<long long>(this->getStreamMTU(stream)))));
            struct m2sdr_stream_stats st;
            if (_tx_stream.hw_burst_valid && _tx_stream.hw_last_write.time_since_epoch().count() != 0 &&
                write_now - _tx_stream.hw_last_write > pause &&
                m2sdr_get_stream_stats(_dev, M2SDR_TX, &st) == M2SDR_ERR_OK && st.ring_level == 0) {
                _tx_stream.hw_burst_valid     = false;
                _tx_stream.hw_restamp_on_time = true; /* held by the gate, or dropped as too late */
            }
            _tx_stream.hw_last_write = write_now;
        }
        /* Ethernet: the check also takes the timed writes that continue the burst. Only the first
         * buffer of a burst is stamped, the gate lets the others through as they come, and a host
         * stall longer than the pacing lead empties the TX FIFO: the RFIC airs zeros, and the
         * samples behind them air late by the stall, for the rest of the burst (measured under CPU
         * load at 5 MSPS: three stalls, the stream 1.15 ms late, nothing reported). At most one
         * check per LITEETH_TX_CHECK_PERIOD, each one a register read over the link. */
        bool eth_check = false;
#if USE_LITEETH
        if (isLiteEth() && _tx_stream.hw_next_valid && _tx_stream.hw_burst_valid &&
            _tx_stream.hw_burst_samples > txCheckMinBurstSamples()) {
            const long long tolerance_ns = samples_to_ns(_tx_stream.samplerate, 2);
            const bool continues = !has_time ||
                std::llabs(timeNs - _tx_stream.hw_next_ns) <= tolerance_ns;
            const auto check_now = std::chrono::steady_clock::now();
            if (continues && check_now >= _tx_stream.hw_eth_check_next) {
                eth_check = true;
                _tx_stream.hw_eth_check_next = check_now + LITEETH_TX_CHECK_PERIOD;
            }
        }
#endif
        if (has_time && !eth_check) {
            _tx_stream.hw_next_valid = true;
        } else if (eth_check ||
                   (!has_time && _tx_stream.hw_next_valid && _tx_stream.hw_burst_valid && usesLibm2sdrStream() &&
                    _tx_stream.hw_burst_samples > txCheckMinBurstSamples() &&
                    (++_tx_stream.hw_check_count % 16) == 0)) {
            /* Only for a burst that has been streaming for a while (see txCheckMinBurstSamples()): in
             * a short burst (a terminal) the gate holds the first buffer and the queue does not
             * drain at the sample rate, so the estimate below would not hold.
             * A continuing burst goes out at the pace of the DMA reader, whatever its time: check
             * now and then that the next sample still airs at its time. It airs after what is
             * queued: the buffers of the ring not read yet and the TX FIFO of the gateware. Late
             * (e.g. the stream fell behind while the application waited for its first RX
             * samples): drop samples here until it is back on time. Early: stamp the next buffer
             * again, the gate then holds it. */
            long long estimate_ns = 0;
            bool have_estimate = false;
            bool exact = true;       /* the estimate, not a bound of it */
            bool queue_known = true; /* the estimate counts the whole queue */
            if (eth_check) {
                have_estimate = txEthCheckEstimate(estimate_ns, exact);
            } else {
                struct m2sdr_stream_stats st;
                const long long now_ns = txCheckNowNs();
                if (now_ns != 0 && m2sdr_get_stream_stats(_dev, M2SDR_TX, &st) == M2SDR_ERR_OK) {
                    const long long mtu = static_cast<long long>(this->getStreamMTU(stream));
                    const long long pending = std::max<long long>(0, st.sw_count - txReaderLiveCount(st.hw_count));
                    /* The FIFOs of the gateware are full while the ring holds buffers. USB3: the
                     * one of the endpoint (host format) and the one of the RFIC (16-bit samples,
                     * after the 8-bit expansion), as over Ethernet. */
                    const long long nch = static_cast<long long>(_nChannels);
                    const long long fifo_samples = isLiteUSB() ?
                        M2SDR_USB3_TX_FIFO_BYTES / (nch * _bytesPerComplex) + M2SDR_TX_FIFO_BYTES / (nch * 4) :
                        M2SDR_TX_FIFO_BYTES / (nch * _bytesPerComplex);
                    const long long queued_ns = samples_to_ns(_tx_stream.samplerate,
                        pending * mtu + (pending > 0 ? fifo_samples : 0) +
                        static_cast<long long>(_tx_stream.remainderOffset));
                    const long long air_next_ns = now_ns + queued_ns;
                    const long long intended_ns = _tx_stream.hw_next_ns -
                        (_tx_gate_offset_applied_ns - _tx_gate_pipeline_ns);
                    estimate_ns = intended_ns - air_next_ns;
                    queue_known = pending > 0;
                    /* USB3: the FIFOs are full only once the ring has held their size for a while
                     * (after a stall, the ring fills again before them): with less, the estimate
                     * reads late by what they miss, and is not used for a catch-up. A ring run dry
                     * (a writer slower than the stream) is stamped again, as after a stall. */
                    if (isLiteUSB()) {
                        exact = pending * mtu >= fifo_samples;
                        if (pending == 0) {
                            _tx_stream.hw_burst_valid     = false;
                            _tx_stream.hw_restamp_on_time = true;
                        }
                    }
                    have_estimate = true;
                }
            }
            if (have_estimate) {
                /* Late: drop as soon as it is past the error of the estimate (RX clock jitter, one
                 * buffer of reader count). Early: stamp again only well beyond it, since a stamp
                 * that is actually late would make the gate drop the buffer. */
                const long long late_tolerance_ns  = 500000;
                const long long early_tolerance_ns = 500000;
                /* The Ethernet estimate reads the board and the TX FIFO directly: no bias to measure. */
                const bool with_ref = !eth_check;
                /* The on-time reference is the bias of the estimate. It is measured only when the stream is
                 * known to be exactly on time: after a stamp that the gate held, i.e. an early one. A stream that
                 * started late (its first stamped buffer reached the gate after its time and was dropped, the
                 * samples behind it airing late) would otherwise make its lateness the reference for good. So,
                 * after an activation: drop samples until the stream is clearly early, stamp the next buffer
                 * (held by the gate to its exact time), and take the reference at the next check. */
                if (with_ref && !_tx_stream.hw_check_ref_valid && !_tx_stream.strict_timing) {
                    /* Reference from the first check (the stream assumed on time). */
                    const long long plausible_bias_ns = 2000000;
                    if (estimate_ns > -plausible_bias_ns && estimate_ns < plausible_bias_ns) {
                        _tx_stream.hw_check_ref_valid = true;
                        _tx_stream.hw_check_ref_ns    = estimate_ns;
                    }
                } else if (with_ref && !_tx_stream.hw_check_ref_valid) {
                    const long long calib_early_ns = 300000;
                    /* USB3: the board time comes from the RX samples (see rxTrackBoardOffset()), which
                     * reach the host a little after the board produced them: the bias is positive
                     * there (+60 to +110 us measured from 2.5 to 20 MSPS 2T). A reading after a stamp
                     * the gate did not hold (late) is negative. */
                    const long long calib_max_ns = isLiteUSB() ? calib_early_ns : 0;
                    if (_tx_stream.hw_ref_pending) {
                        /* The bias is negative (the estimate counts the queue as airing at once) and small;
                         * anything else means the stamp was not held as expected: calibrate again.
                         * The reference is the median of several readings: one reading has the noise of the
                         * estimate (the end of the last RX buffer read stands for the board time, and the RX
                         * buffers are delivered in batches of dma_buffer_per_irq), and a reference taken on
                         * an outlier left a stream that was on time reading over 100 us late for the whole
                         * activation: measured with an interrupt every 4 buffers, about 30 catch-ups a
                         * second, each dropping uplink. The stream stays on time meanwhile (the gate held
                         * the stamp). */
                        if (estimate_ns <= calib_max_ns && estimate_ns > -2000000) {
                            const int n = static_cast<int>(sizeof(_tx_stream.hw_ref_samples) /
                                                           sizeof(_tx_stream.hw_ref_samples[0]));
                            _tx_stream.hw_ref_samples[_tx_stream.hw_ref_nsamples++] = estimate_ns;
                            if (_tx_stream.hw_ref_nsamples >= n) {
                                long long sorted[sizeof(_tx_stream.hw_ref_samples) /
                                                 sizeof(_tx_stream.hw_ref_samples[0])];
                                std::copy(_tx_stream.hw_ref_samples, _tx_stream.hw_ref_samples + n, sorted);
                                std::sort(sorted, sorted + n);
                                _tx_stream.hw_ref_pending     = false;
                                _tx_stream.hw_ref_nsamples    = 0;
                                _tx_stream.hw_check_ref_valid = true;
                                _tx_stream.hw_check_ref_ns    = (sorted[n / 2 - 1] + sorted[n / 2]) / 2;
                            }
                        } else {
                            _tx_stream.hw_ref_pending  = false;
                            _tx_stream.hw_ref_nsamples = 0;
                        }
                    } else if (estimate_ns < calib_early_ns) {
                        hwNextAdvance(static_cast<long long>(returnedElems));
                        /* The dropped samples belong to the burst: the next write still continues it (no new
                         * stamp, no wait for a new burst to age before the next check). */
                        _tx_stream.hw_burst_samples += static_cast<long long>(returnedElems);
                        _tx_stream.hw_check_count = 15; /* check again at the next write */
                        _tx_stream.time_error = true;
                        _tx_stream.status_time_ns = _tx_stream.hw_next_ns;
                        return static_cast<int>(returnedElems);
                    } else {
                        _tx_stream.hw_ref_pending     = true;
                        _tx_stream.hw_ref_nsamples    = 0;
                        _tx_stream.hw_burst_valid     = false;
                        _tx_stream.hw_restamp_on_time = true;
                    }
                }
                /* Without a reference yet (far off, e.g. at start-up), the estimate itself. */
                const long long drift_ns = estimate_ns -
                    (with_ref && _tx_stream.hw_check_ref_valid ? _tx_stream.hw_check_ref_ns : 0);
                /* Once late, catch up past on time, to slightly early: the next buffer is then
                 * stamped and the gate holds it to its exact time. Stopping as soon as the drift is
                 * within the tolerance would leave the stream up to late_tolerance_ns late for the
                 * rest of the burst, its stamped buffers dropped by the gate: far beyond what a
                 * receiver can work with (a terminal must hit its slot within the cyclic prefix). */
                const long long catchup_early_ns = 300000;
                /* tx_strict_timing: a terminal must air within the cyclic prefix, and the tolerances above
                 * left it off by up to half a millisecond for good. Measured on a cabled 2x2 link at 20 MHz:
                 * after srsUE wrote a few milliseconds late (CPU load), the catch-up ended on a reading of
                 * the estimate that was early by its noise, and the uplink stayed 4 buffers (180 us) late,
                 * the estimate reading it (median -190 us) but within the tolerance: the base station no
                 * longer decoded it. So a drift beyond strict_tolerance_ns that persists over a few checks
                 * (the noise of the estimate is isolated readings, below 80 us late when on time) is
                 * corrected too: late by a catch-up, early by a stamp (the gate holds it). */
                const long long strict_tolerance_ns = 100000;
                const int strict_checks = 4;
                /* A bound (Ethernet, little in the FIFO) never reads late. */
                bool late  = exact && drift_ns < -late_tolerance_ns;
                bool early = drift_ns > early_tolerance_ns;
                if (_tx_stream.strict_timing && !_tx_stream.hw_catchup &&
                    (!with_ref || _tx_stream.hw_check_ref_valid)) {
                    _tx_stream.hw_late_checks  = (exact && drift_ns < -strict_tolerance_ns) ? _tx_stream.hw_late_checks + 1 : 0;
                    _tx_stream.hw_early_checks = (drift_ns >  strict_tolerance_ns) ? _tx_stream.hw_early_checks + 1 : 0;
                    late  = late  || _tx_stream.hw_late_checks  >= strict_checks;
                    early = early || _tx_stream.hw_early_checks >= strict_checks;
                }
                if (late || (_tx_stream.hw_catchup && exact && drift_ns < catchup_early_ns)) {
                    _tx_stream.hw_late_checks = 0;
                    _tx_stream.hw_early_checks = 0;
                    _tx_stream.hw_catchup = true;
                    hwNextAdvance(static_cast<long long>(returnedElems));
                    /* The dropped samples belong to the burst: the next write still continues it, so the
                     * catch-up goes on at every write (a new stamp would restart the 50 ms ageing of the
                     * burst before each check, and a 15 ms catch-up would take about a second). */
                    _tx_stream.hw_burst_samples += static_cast<long long>(returnedElems);
                    _tx_stream.hw_check_count = 15; /* check again at the next write */
                    _tx_stream.hw_eth_check_next = {};
                    _tx_stream.time_error = true;
                    _tx_stream.status_time_ns = _tx_stream.hw_next_ns;
                    return static_cast<int>(returnedElems);
                }
                if (_tx_stream.hw_catchup) {
                    /* Caught up (slightly early): stamp the next buffer. */
                    _tx_stream.hw_catchup     = false;
                    _tx_stream.hw_burst_valid = false;
                    _tx_stream.hw_restamp_on_time = true;
                }
                /* With an empty ring the estimate leaves the TX FIFO out and reads early by its size,
                 * whatever the stream does: a base station then stamped its stream again at every
                 * check, for as long as the ring stayed empty. No correction on that reading. */
                if (early && (queue_known || _tx_stream.strict_timing)) {
                    _tx_stream.hw_early_checks = 0;
                    _tx_stream.hw_burst_valid = false;
                    _tx_stream.hw_restamp_on_time = true; /* early: the gate holds the stamp */
                }
            }
        }
        if (!has_time && _tx_stream.hw_next_valid && !_tx_stream.hw_burst_valid) {
            has_time = true;
            timeNs = _tx_stream.hw_next_ns;
        }
        if (has_time) {
            bool continues = false;
            if (_tx_stream.hw_burst_valid) {
                const long long expected_ns = _tx_stream.hw_burst_time_ns +
                    samples_to_ns(_tx_stream.samplerate, _tx_stream.hw_burst_samples);
                const long long tolerance_ns = samples_to_ns(_tx_stream.samplerate, 2);
                continues = (timeNs >= expected_ns - tolerance_ns) && (timeNs <= expected_ns + tolerance_ns);
            }
            if (!continues) {
                bool rx_lag = false;
                const long long now_ns = txCheckNowNs(&rx_lag);
                /* now_ns is the end of the last RX buffer the host read; an application pipelines its TX behind
                 * it (srsUE: rx time + 3 ms, written by the worker of a slot read ~2.5 slots earlier, so ~0.5 ms
                 * ahead of it). A new burst starts on an empty ring: two buffers of lead let the gate get it. */
                const long long min_lead_ns = samples_to_ns(_tx_stream.samplerate,
                    static_cast<long long>(2 * this->getStreamMTU(stream)));
                bool too_late = (now_ns != 0 && timeNs < now_ns + min_lead_ns);
                /* A base station (no tx_strict_timing) has nothing that corrects a burst that starts a
                 * fraction of a buffer late, and the gate turns a late start into exactly that: it airs
                 * zeros in place of the stamped buffer from the moment it arrives, so all the samples
                 * behind it are late by the same amount, for good. Its terminals follow the downlink,
                 * and their uplink then misses its receive windows.
                 * now_ns lags the board time by the delivery of the RX buffers (0.6 to 1 ms measured at
                 * 11.52 MSPS): a lead of two buffers against it can already be late. When the call is
                 * close, read the board clock (see txBoardTimeNs()). */
                if (!too_late && rx_lag && !_tx_stream.strict_timing && timeNs < now_ns + 3 * min_lead_ns) {
                    const long long board_ns = txBoardTimeNs();
                    if (board_ns != 0)
                        too_late = (timeNs < board_ns -
                            _rx_stream.grid_offset_ns.load(std::memory_order_relaxed) + min_lead_ns);
                }
                if (too_late) {
                    _tx_stream.hw_burst_valid = false;
                    hwNextSet(timeNs);
                    hwNextAdvance(static_cast<long long>(returnedElems));
                    _tx_stream.time_error = true;
                    _tx_stream.status_time_ns = timeNs;
                    return static_cast<int>(returnedElems);
                }
            }
        }
    }

    if (returnedElems == 0) {
        if (forceFlush) {
            if (flags & SOAPY_SDR_END_BURST) {
                _tx_stream.remainderFlags |= SOAPY_SDR_END_BURST;
                /* The next timed write starts a burst. */
                _tx_stream.hw_burst_valid = false;
            }
            int ret = submitTxRemainder(stream, true);
            if (ret < 0)
                return ret;
        }
        return 0;
    }

    /* For timed bursts, pad future gaps with zeros and reject bursts that are too late. */
    if (has_time) {
        if (_tx_stream.timed_tx_enabled) {
            if (!_tx_stream.tx_timeline_valid)
                initTimedTxTimeline();
            if (!_tx_stream.tx_timeline_valid) {
                SoapySDR::log(SOAPY_SDR_ERROR,
                    "TX timed timeline could not be initialized");
                return SOAPY_SDR_STREAM_ERROR;
            }

            /* A gap can also mean the DMA ring ran dry (burst gap, or a stale
             * anchor from activation). The timeline can never be behind the
             * board clock, so re-anchor before padding when it is; otherwise
             * the gap zeros would replay air time the hardware already spent
             * stalled. Steady-state contiguous writes keep the gap below the
             * margin and skip the board-time query. */
            if (timeNs > _tx_stream.tx_next_time_ns +
                         _tx_stream.timed_tx_late_margin_ns) {
                try {
                    const long long hw_floor_ns =
                        this->getHardwareTime("") + _tx_stream.timed_tx_latency_ns;
                    if (_tx_stream.tx_next_time_ns < hw_floor_ns)
                        _tx_stream.tx_next_time_ns = hw_floor_ns;
                } catch (const std::exception &e) {
                    SoapySDR::logf(SOAPY_SDR_WARNING,
                        "TX timed write could not read board time: %s", e.what());
                }
            }

            if (timeNs + _tx_stream.timed_tx_late_margin_ns <
                _tx_stream.tx_next_time_ns) {
                _tx_stream.time_error = true;
                _tx_stream.status_time_ns = timeNs;
                SoapySDR::logf(SOAPY_SDR_WARNING,
                    "TX timed write is late: target=%lld next=%lld margin=%lld",
                    (long long)timeNs,
                    (long long)_tx_stream.tx_next_time_ns,
                    (long long)_tx_stream.timed_tx_late_margin_ns);
                return SOAPY_SDR_TIME_ERROR;
            }

            if (timeNs > _tx_stream.tx_next_time_ns) {
                const long long gap_ns = timeNs - _tx_stream.tx_next_time_ns;
                const size_t gap_samps =
                    ns_to_samples_ceil(_tx_stream.samplerate, gap_ns);
                int ret = appendTxZeros(stream, gap_samps, timeoutUs);
                if (ret < 0)
                    return ret;
            }

            int ret = ensureTxRemainderBuffer(stream, timeoutUs);
            if (ret < 0)
                return ret;
            markTxRemainderTime(_tx_stream.tx_next_time_ns);
        } else if (_tx_stream.timed_tx_hardware) {
            /* The gate of the FPGA drops a buffer that reaches it after its time, without any
             * tolerance. In a continuous stream (srsRAN: one timed write per subframe) a buffer
             * reaches the gate when the previous one ends, a few clock cycles after its own
             * time: stamped, it would be dropped. Only the first buffer of a burst is stamped;
             * a timed write that starts where the previous one ended continues the burst, and
             * its samples follow without a stamp. */
            bool continues_burst = false;
            long long gap_ns = 0;
            if (_tx_stream.hw_burst_valid) {
                const long long expected_ns = _tx_stream.hw_burst_time_ns +
                    samples_to_ns(_tx_stream.samplerate, _tx_stream.hw_burst_samples);
                const long long tolerance_ns = samples_to_ns(_tx_stream.samplerate, 2);
                gap_ns = timeNs - expected_ns;
                continues_burst = (gap_ns >= -tolerance_ns) && (gap_ns <= tolerance_ns);
            }
            /* A timed write that starts before the end of the previous one, by up to one buffer, in
             * the same burst: srsUE moves its next subframe earlier by each change of its timing
             * advance (a few to a few tens of samples). Stamped, the partial buffer would carry a
             * time a few samples in the past: the gate drops it as late, and the burst loses a
             * buffer and its timing (measured on a cabled link: the uplink then aired 4 buffers
             * late, beyond what the base station tracks, and the terminal lost its connection).
             * The new samples overwrite the end of the previous write instead, as on a radio that
             * keeps its time: the current buffer is rewound by the overlap and, for an overlap
             * longer than what it holds, the first samples of the write are skipped (their air time
             * is in buffers already submitted). */
            if (!continues_burst && _tx_stream.hw_burst_valid && gap_ns < 0) {
                const long long overlap = std::llround(
                    static_cast<double>(-gap_ns) * _tx_stream.samplerate / 1e9);
                if (overlap <= static_cast<long long>(this->getStreamMTU(stream))) {
                    size_t rewind = 0;
                    if (_tx_stream.remainderHandle >= 0) {
                        rewind = std::min(static_cast<size_t>(overlap), _tx_stream.remainderOffset);
                        _tx_stream.remainderOffset -= rewind;
                        _tx_stream.remainderSamps  += rewind;
                    }
                    _tx_stream.hw_burst_samples -= static_cast<long long>(rewind);
                    tx_skip = std::min(static_cast<size_t>(overlap) - rewind, returnedElems);
                    continues_burst = true;
                }
            }
            /* A timed write after a gap, in the same burst (srsUE: timed writes without
             * END_BURST): the samples of the partial buffer already went with the previous
             * write, and that buffer already has its stamp. Appended, the new samples would go
             * out early by the gap. A gap that ends within the current buffer is filled with
             * zeros, the burst goes on; a longer one ends the buffer (zero tail) and the new
             * samples start a new stamped buffer. */
            if (!continues_burst && _tx_stream.hw_burst_valid && gap_ns > 0 &&
                _tx_stream.remainderHandle >= 0 && _tx_stream.remainderOffset > 0) {
                const size_t gap_samps = ns_to_samples_ceil(_tx_stream.samplerate, gap_ns);
                if (gap_samps < _tx_stream.remainderSamps) {
                    int zret = appendTxZeros(stream, gap_samps, timeoutUs);
                    if (zret < 0)
                        return zret;
                    _tx_stream.hw_burst_samples += static_cast<long long>(gap_samps);
                    continues_burst = true;
                } else {
                    int fret = submitTxRemainder(stream, true);
                    if (fret < 0)
                        return fret;
                }
            }
            int ret = ensureTxRemainderBuffer(stream, timeoutUs);
            if (ret < 0)
                return ret;
            if (!continues_burst) {
                /* A new burst within a running activation (after an underflow, a write dropped as too late, an end
                 * of burst) can start late by less than the drift tolerance: then nothing would correct it, and a
                 * terminal that transmits even a fraction of a millisecond late is not decoded at all. Catch up to
                 * slightly early once and stamp again, whatever the estimate (a few hundred microseconds of samples
                 * at most). Not for the re-stamps of the check itself, which are on time or early. */
                if (_tx_stream.strict_timing && _tx_stream.hw_check_ref_valid && !_tx_stream.hw_restamp_on_time)
                    _tx_stream.hw_catchup = true;
                _tx_stream.hw_restamp_on_time = false;
                markTxRemainderTime(timeNs);
                /* Keep the on-time reference: a burst that starts late (e.g. the application
                 * ends and restarts its burst while the ring still holds earlier samples) is
                 * caught up by dropping samples, and a reference measured during that catch-up
                 * (accepted up to 2 ms off) would make the remaining lateness the new "on time". */
                _tx_stream.hw_burst_valid   = true;
                _tx_stream.hw_burst_time_ns = timeNs;
                _tx_stream.hw_burst_samples = 0;
            }
        } else {
            int ret = ensureTxRemainderBuffer(stream, timeoutUs);
            if (ret < 0)
                return ret;
            markTxRemainderTime(timeNs);
        }
    }

    int ret = appendTxSamples(stream, buffs, returnedElems - tx_skip, tx_skip, forceFlush, timeoutUs);
    if (ret < 0)
        return ret;

    /* The skipped samples of an overlapping write are consumed too. */
    const int accepted = ret + static_cast<int>(tx_skip);
    if (_tx_stream.hw_burst_valid)
        _tx_stream.hw_burst_samples += ret;
    if (_tx_stream.timed_tx_hardware && _tx_stream.hw_next_valid) {
        /* A time given by the application is a new origin; the stream's own time (a buffer stamped by the
         * driver) is not: the count goes on from the last one. */
        if (has_time && timeNs != _tx_stream.hw_next_ns)
            hwNextSet(timeNs);
        hwNextAdvance(static_cast<long long>(accepted));
    }
    /* srsRAN can end a burst with less than one MTU; submit that tail now. */
    if (forceFlush && static_cast<size_t>(accepted) == returnedElems) {
        if (flags & SOAPY_SDR_END_BURST)
            _tx_stream.remainderFlags |= SOAPY_SDR_END_BURST;
        /* The rest of the buffer is sent as zeros: the next timed write starts a burst. */
        _tx_stream.hw_burst_valid = false;
        ret = submitTxRemainder(stream, true);
        if (ret < 0 && accepted == 0)
            return ret;
    }

    return accepted;
}

/* Check the status of the TX/RX streams. */
int SoapyLiteXM2SDR::readStreamStatus(
    SoapySDR::Stream *stream,
    size_t &chanMask,
    int &flags,
    long long &timeNs,
    const long timeoutUs){

    if (stream != RX_STREAM && stream != TX_STREAM)
        return SOAPY_SDR_NOT_SUPPORTED;

    /* Calculate the timeout duration and exit time. */
    const auto timeout = std::chrono::duration_cast<std::chrono::high_resolution_clock::duration>(std::chrono::microseconds(timeoutUs));
    const auto exitTime = std::chrono::high_resolution_clock::now() + timeout;

    /* Ethernet and USB3: the samples are lost in the FPGA, where the host does not see them.
     * The stream statistics report them when the gateware counts them (the counts restart at
     * each stream activation). */
    auto fpgaLoss = [this](const bool rx) -> bool {
        if (isLitePCIe())
            return false;
        const auto now = std::chrono::steady_clock::now();
        auto &last_poll = _fpga_loss_poll_last[rx ? 0 : 1];
        if (now - last_poll < std::chrono::milliseconds(100))
            return false;
        last_poll = now;
        struct m2sdr_stream_stats stats;
        if (m2sdr_get_stream_stats(_dev, rx ? M2SDR_RX : M2SDR_TX, &stats) != M2SDR_ERR_OK)
            return false;
        uint64_t &last = rx ? _rx_fpga_overflow_last : _tx_fpga_underflow_last;
        const uint64_t count = rx ? stats.overflow_events : stats.underflow_events;
        const bool lost = count > last;
        last = count;
        return lost;
    };

    /* Poll for status events until the timeout expires; events raised by the
     * streaming threads during the wait must be reported, not swallowed. */
    while (true) {
        if (stream == RX_STREAM) {
            if (_rx_stream.overflow) {
                _rx_stream.overflow = false;
                SoapySDR::log(SOAPY_SDR_SSI, "O");
                return SOAPY_SDR_OVERFLOW;
            }
            if (fpgaLoss(true)) {
                SoapySDR::log(SOAPY_SDR_SSI, "O");
                return SOAPY_SDR_OVERFLOW;
            }
        } else {
            chanMask = 0;
            for (size_t chan : _tx_stream.channels)
                chanMask |= (1u << chan);
            if (_tx_stream.time_error) {
                _tx_stream.time_error = false;
                flags |= SOAPY_SDR_HAS_TIME;
                timeNs = _tx_stream.status_time_ns;
                SoapySDR::log(SOAPY_SDR_SSI, "T");
                return SOAPY_SDR_TIME_ERROR;
            }
            if (_tx_stream.underflow) {
                _tx_stream.underflow = false;
                SoapySDR::log(SOAPY_SDR_SSI, "U");
                return SOAPY_SDR_UNDERFLOW;
            }
            /* Hardware timed-TX gate: report timed frames that missed their air-time (the
             * gate drops them whole and counts them in the underflow CSR). One register
             * read per status poll, off the streaming hot path. */
            if (_tx_stream.timed_tx_hardware) {
                uint32_t gate_underflow = 0;
                if (m2sdr_get_tx_underflow(_dev, &gate_underflow) == M2SDR_ERR_OK &&
                    gate_underflow != _tx_gate_underflow_last) {
                    _tx_gate_underflow_last = gate_underflow;
                    SoapySDR::log(SOAPY_SDR_SSI, "U");
                    return SOAPY_SDR_UNDERFLOW;
                }
            }
            if (fpgaLoss(false)) {
                SoapySDR::log(SOAPY_SDR_SSI, "U");
                return SOAPY_SDR_UNDERFLOW;
            }
        }

        /* Check if the timeout has expired. */
        const auto timeNow = std::chrono::high_resolution_clock::now();
        if (exitTime < timeNow) return SOAPY_SDR_TIMEOUT;

        /* Sleep for a fraction of the total timeout. */
        const auto sleepTimeUs = std::max<long>(1, std::min<long>(1000, timeoutUs/10));
        std::this_thread::sleep_for(std::chrono::microseconds(sleepTimeUs));
    }
}
