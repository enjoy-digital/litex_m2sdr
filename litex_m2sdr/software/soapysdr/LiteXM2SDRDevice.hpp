/*
 * SoapySDR driver for the LiteX M2SDR.
 *
 * Copyright (c) 2021-2026 Enjoy Digital.
 * SPDX-License-Identifier: Apache-2.0
 * http://www.apache.org/licenses/LICENSE-2.0
 */

#pragma once

#include <mutex>
#include <cstring>
#include <cstdlib>
#include <stdexcept>
#include <iostream>
#include <memory>
#include <map>
#include <vector>
#include <string>
#include <cstdint>
#include <chrono>
#include <atomic>

#include "m2sdr.h"

#include <SoapySDR/Constants.h>
#include <SoapySDR/Device.hpp>
#include <SoapySDR/Logger.hpp>
#include <SoapySDR/Time.hpp>
#include <SoapySDR/Formats.hpp>
#include <SoapySDR/Types.hpp>

extern "C" {
#include "liteeth_udp.h"
#include "m2sdr_si5351_i2c.h"
}

enum class SoapyLiteXM2SDREthernetMode {
    UDP = 0,
    VRT = 1,
};

#define DEBUG

/* RX and TX DMA headers are both runtime-probed: RX headers carry the hardware receive
 * timestamps (rx_dma_header device arg), TX headers the per-buffer air-time consumed by
 * the hardware timed-TX gate (timed_tx stream/device arg). */

/* Thresholds relevant to 8-bit sample-packing policy. */
#define LITEPCIE_8BIT_THRESHOLD  61.44e6
#define LITEETH_8BIT_THRESHOLD   20.0e6
#define LITEUSB_8BIT_THRESHOLD   40.0e6 /* 2T2R 16-bit above ~50MSPS exceeds USB3 Bulk bandwidth. */

#define DLL_EXPORT __attribute__ ((visibility ("default")))

#define FD_INIT NULL
typedef void *litex_m2sdr_device_desc_t;

static inline uint32_t litex_m2sdr_readl(struct m2sdr_dev *dev, uint32_t addr)
{
    uint32_t val = 0;
    m2sdr_reg_read(dev, addr, &val);
    return val;
}

static inline void litex_m2sdr_writel(struct m2sdr_dev *dev, uint32_t addr, uint32_t val)
{
    m2sdr_reg_write(dev, addr, val);
}

class DLL_EXPORT SoapyLiteXM2SDR : public SoapySDR::Device {
 /**************************************************************************************************
 *                                        PUBLIC
 **************************************************************************************************/
  public:
    SoapyLiteXM2SDR(const SoapySDR::Kwargs &args);
    ~SoapyLiteXM2SDR(void);

    /***********************************************************************************************
    *                                 Channel configuration
    ***********************************************************************************************/
    void channel_configure(const int direction, const size_t channel);

    /***********************************************************************************************
    *                              Identification API
    ***********************************************************************************************/
    std::string getDriverKey(void) const override;
    std::string getHardwareKey(void) const override;

    /***********************************************************************************************
    *                                 Channels API
    ***********************************************************************************************/
    size_t getNumChannels(const int) const override;
    SoapySDR::Kwargs getChannelInfo(const int direction, const size_t channel) const override;
    bool getFullDuplex(const int, const size_t) const override;

    /***********************************************************************************************
    *                                  Stream API
    ***********************************************************************************************/
    std::string getNativeStreamFormat(
        const int /*direction*/,
        const size_t /*channel*/,
        double &fullScale) const override {
        fullScale = 1.0;
        return SOAPY_SDR_CF32;
    }

    SoapySDR::Stream *setupStream(
        const int direction,
        const std::string &format,
        const std::vector<size_t> &channels,
        const SoapySDR::Kwargs &args) override;

    void closeStream(SoapySDR::Stream *stream) override;

    int activateStream(
        SoapySDR::Stream *stream,
        const int flags,
        const long long timeNs,
        const size_t numElems) override;

    int deactivateStream(
        SoapySDR::Stream *stream,
        const int flags,
        const long long timeNs) override;

    size_t getStreamMTU(SoapySDR::Stream *stream) const override;

    size_t getNumDirectAccessBuffers(SoapySDR::Stream *stream) override;

    int getDirectAccessBufferAddrs(
        SoapySDR::Stream *stream,
        const size_t handle,
        void **buffs) override;

    int acquireReadBuffer(
        SoapySDR::Stream *stream,
        size_t &handle,
        const void **buffs,
        int &flags,
        long long &timeNs,
        const long timeoutUs) override;

    void releaseReadBuffer(
        SoapySDR::Stream *stream,
        size_t handle) override;

    int acquireWriteBuffer(
        SoapySDR::Stream *stream,
        size_t &handle,
        void **buffs,
        const long timeoutUs) override;

    void releaseWriteBuffer(
        SoapySDR::Stream *stream,
        size_t handle,
        const size_t numElems,
        int &flags,
        const long long timeNs = 0) override;

    std::vector<std::string> getStreamFormats(
        const int direction,
        const size_t channel) const override;

    int readStream(
        SoapySDR::Stream *stream,
        void * const *buffs,
        const size_t numElems,
        int &flags,
        long long &timeNs,
        const long timeoutUs = 100000) override;

    int writeStream(
        SoapySDR::Stream *stream,
        const void * const *buffs,
        const size_t numElems,
        int &flags,
        const long long timeNs = 0,
        const long timeoutUs = 100000) override;

    int readStreamStatus(
        SoapySDR::Stream *stream,
        size_t &chanMask,
        int &flags,
        long long &timeNs,
        const long timeoutUs) override;

    /***********************************************************************************************
    *                                    Antenna API
    ***********************************************************************************************/
    std::vector<std::string> listAntennas(
        const int direction,
        const size_t channel) const override;

    void setAntenna(
        const int direction,
        const size_t channel,
        const std::string &name) override;

    std::string getAntenna(
        const int direction,
        const size_t channel) const override;

    std::map<int, std::map<size_t, std::string>> _cachedAntValues;

    /***********************************************************************************************
    *                               Frontend corrections API
    ***********************************************************************************************/
    bool hasDCOffsetMode(
        const int direction,
        const size_t channel) const override;

    /***********************************************************************************************
    *                                      Gain API
    ***********************************************************************************************/
    std::vector<std::string> listGains(
        const int direction,
        const size_t channel) const override;

    bool hasGainMode(
        const int direction,
        const size_t channel) const override;

    void setGainMode(const int direction,
        const size_t channel,
        const bool automatic) override;

    bool getGainMode(const int direction,
        const size_t channel) const override;

    void setGain(
        int direction,
        size_t channel,
        const double value) override;

    void setGain(
        const int direction,
        const size_t channel,
        const std::string &name,
        const double value) override;

    double getGain(
        const int direction,
        const size_t channel) const override;

    double getGain(
        const int direction,
        const size_t channel,
        const std::string &name) const override;

    SoapySDR::Range getGainRange(
        const int direction,
        const size_t channel) const override;

    SoapySDR::Range getGainRange(
        const int direction,
        const size_t channel,
        const std::string &name) const override;

    std::map<int, std::map<size_t, std::map<std::string, double>>> _cachedGainValues;

    /***********************************************************************************************
    *                                      Frequency API
    ***********************************************************************************************/
    void setFrequency(
        int direction,
        size_t channel,
        double frequency,
        const SoapySDR::Kwargs &args) override;

    void setFrequency(
        const int direction,
        const size_t channel,
        const std::string &,
        const double frequency,
        const SoapySDR::Kwargs &args = SoapySDR::Kwargs()) override;

    double getFrequency(
        const int direction,
        const size_t channel,
        const std::string &name) const override;

    std::vector<std::string> listFrequencies(
        const int,
        const size_t) const override;

    SoapySDR::RangeList getFrequencyRange(
        const int,
        const size_t,
        const std::string &) const override;

    SoapySDR::ArgInfoList getFrequencyArgsInfo(
        const int direction,
        const size_t channel) const override;

    std::map<int, std::map<size_t, std::map<std::string, double>>> _cachedFreqValues;

    /***********************************************************************************************
    *                                    Sample Rate  API
    ***********************************************************************************************/
    void setSampleRate(
        const int direction,
        const size_t,
        const double rate) override;

    double getSampleRate(
        const int direction,
        const size_t) const override;

    std::vector<double> listSampleRates(
        const int direction,
        const size_t channel) const override;

    SoapySDR::RangeList getSampleRateRange(
        const int direction,
        const size_t) const override;

    std::map<int, double> _cachedSampleRates;

    /***********************************************************************************************
    *                                    Bandwidth API
    ***********************************************************************************************/
    void setBandwidth(
        const int direction,
        const size_t channel,
        const double bw) override;

    double getBandwidth(
        const int direction,
        const size_t channel) const override;

    SoapySDR::RangeList getBandwidthRange(
        const int direction,
        const size_t channel) const override;

    /***********************************************************************************************
    *                                    Clocking API
    ***********************************************************************************************/
    std::vector<std::string> listClockSources(void) const override;
    void setClockSource(const std::string &source) override;
    std::string getClockSource(void) const override;

    std::vector<std::string> listTimeSources(void) const override;
    void setTimeSource(const std::string &source) override;
    std::string getTimeSource(void) const override;

    /***********************************************************************************************
    *                                     Time API
    ***********************************************************************************************/
    bool hasHardwareTime(const std::string &) const override;
    long long getHardwareTime(const std::string &) const override;
    void setHardwareTime(const long long timeNs, const std::string &) override;

    /***********************************************************************************************
    *                                    Sensor API
    ***********************************************************************************************/
    std::vector<std::string> listSensors(void) const override;

    SoapySDR::ArgInfo getSensorInfo(const std::string &key) const override;

    std::string readSensor(const std::string &key) const override;

    std::vector<std::string> listSensors(
        const int direction,
        const size_t channel) const override;

    SoapySDR::ArgInfo getSensorInfo(
        const int direction,
        const size_t channel,
        const std::string &key) const override;

    std::string readSensor(
        const int direction,
        const size_t channel,
        const std::string &key) const override;

    /***********************************************************************************************
    *                                    Settings API
    ***********************************************************************************************/
    SoapySDR::ArgInfoList getSettingInfo(void) const override;

    void writeSetting(const std::string &key, const std::string &value) override;

    std::string readSetting(const std::string &key) const override;


 /**************************************************************************************************
 *                                        PRIVATE
 **************************************************************************************************/
  private:
    SoapySDR::Kwargs _deviceArgs;
    struct m2sdr_dev *_dev = nullptr;
    SoapySDR::Stream *const TX_STREAM = (SoapySDR::Stream *)0x1;
    SoapySDR::Stream *const RX_STREAM = (SoapySDR::Stream *)0x2;

    enum m2sdr_transport_kind _transport = M2SDR_TRANSPORT_KIND_UNKNOWN;
    int _pcie_fd = -1;

    /* Selected RFIC reference; canonical names: internal, external, fpga. */
    std::string _clock_source = "internal";
    int64_t _refclk_hz = 38400000;
    /* Measured reference clock error in ppm, compensated through the SI5351
     * PLL feedback multiplier (positive = clock runs fast). */
    double _refclk_ppm = 0.0;
    /* refclk_ppm_mode=rfic: the error is compensated in the AD9361 (LOs, sample clock) and in
     * the board time instead, and the SI5351 keeps its nominal table. */
    bool _refclk_ppm_rfic = false;
    /* rf_freq_offset / rx_freq_offset / tx_freq_offset: added to the RF frequencies set on the
     * RFIC, per direction (tests only, see the README). */
    double _rf_freq_offset_hz[2] = {0.0, 0.0}; /* [SOAPY_SDR_TX, SOAPY_SDR_RX] */
    /* tx_scale: digital gain applied to CF32 TX samples before the conversion (1.0 = none). */
    double _tx_cf32_scale = 1.0;
    /* rf_bandwidth_scale: automatic RF bandwidth = sample rate x this scale (1.0 = the sample rate). */
    double _auto_bw_scale = 1.0;
    /* tx_gating: TX of the RFIC on only around the samples to send (TDD), from the gateware
     * (M2SDR_FEATURE_TXNRX_AUTO), while the TX stream is active. Lead before a timed burst and
     * hold after the last non-zero sample, in ns. */
    bool _tx_gating = false;
    bool _tx_gating_supported = false;
    bool _tx_gating_on = false; /* Applied: repeated activations do not redo the SPI setup. */
    long long _tx_gating_lead_ns = 20000;
    long long _tx_gating_hold_ns = 10000;
    void setTxGating(bool enable);
    bool refreshTxPaceAnchor(void);
    /* PLLB feedback block last written to the SI5351, so runtime retrims
     * only touch the registers that changed. */
    struct m2sdr_si5351_pllb_state _si5351_pllb = {};

    size_t _rx_buf_size = 0;
    size_t _tx_buf_size = 0;
    size_t _rx_buf_count = 0;
    size_t _tx_buf_count = 0;
    size_t _rx_buf_stride = 0;
    size_t _tx_buf_stride = 0;

    /* RX DMA headers carry the per-buffer hardware timestamp; probed at
     * construction since older bitstreams lack the header module. */
    bool _rx_dma_header_supported = false;
    size_t _rx_dma_header_bytes = 0;

    /* TX DMA headers carry the per-buffer air-time consumed by the hardware timed-TX gate;
     * presence is read from the capability features CSR at construction, since older bitstreams lack the
     * header module. _tx_dma_header_bytes is resolved per-stream in setupStream() from the
     * timed_tx mode: non-zero only when the hardware gate is engaged. */
    bool _tx_dma_header_supported = false;
    /* The host link carries the TX header to the gate: PCIe, or USB3 with a gateware that
     * marks its TX frames (M2SDR_FEATURE_USB3_TX_HEADER). */
    bool _tx_gate_link_supported = false;
    /* Ethernet: the level of the TX FIFO of the gateware can be read (M2SDR_FEATURE_ETH_TX_STATUS),
     * for the timed-TX check (see txEthCheckEstimate()). */
    bool _tx_eth_fifo_level_supported = false;
    /* RFIC oversampling image (2T2R above 61.44 MSPS); a standard image runs these rates in
     * 1T1R only. */
    bool _rfic_oversampling = false;
    /* Rate above 61.44 MSPS requested while the RFIC was in 2T2R on a standard image: applied
     * by setupStream() once a single-channel stream has switched the RFIC to 1T1R. */
    double _deferredSampleRate = 0.0;
    size_t _tx_dma_header_bytes = 0;

    /* Timed-TX gate pipeline compensation (ns) written to CSR_HEADER_TX_OFFSET so a
     * calibrated "transmit at X" airs at X. -1 = auto (derived from the sample rate in
     * setSampleRate); >= 0 = an explicit value from the tx_offset device arg. Applied only
     * when the TX header module is present (_tx_dma_header_supported), so the gate CSR is
     * never poked on a bitstream without it. */
    long long _tx_offset_ns = -1;
    /* Gate offset applied, and the part of it that is the pipeline latency (auto value). */
    long long _tx_gate_offset_applied_ns = 0;
    long long _tx_gate_pipeline_ns = 0;

    /* Last observed hardware gate underflow count (timed frames dropped for missing their
     * air-time), polled in readStreamStatus() when the hardware gate is engaged. */
    uint32_t _tx_gate_underflow_last = 0;

    /* Samples lost in the FPGA on the Ethernet and USB3 links (RFIC stream loss counters of the
     * gateware, through the stream statistics): last values reported by readStreamStatus(),
     * polled at most every 100 ms. */
    uint64_t _rx_fpga_overflow_last  = 0;
    uint64_t _tx_fpga_underflow_last = 0;
    std::chrono::steady_clock::time_point _fpga_loss_poll_last[2];

    struct liteeth_udp_ctrl _udp = {};
    bool _udp_inited = false;
    /* RF (SI5351/AD9361) initialized at open: false with bypass_init=1, the RFIC is then left as found on close. */
    bool _rfInitDone = false;
    std::string _boardId; /* Identifier of the board, for the devices that share it. */
    SoapyLiteXM2SDREthernetMode _eth_mode = SoapyLiteXM2SDREthernetMode::UDP;
    std::string _eth_ip;
    uint16_t _liteeth_rx_port = 2345;
    struct m2sdr_liteeth_rx_stream_config makeLiteEthRxStreamConfig() const;
    void applyClockSource(const std::string &source);
    bool referenceLocked(void) const;

    struct Stream {
        Stream() :
            opened(false),
            buf(nullptr),
            user_count(0),
            remainderHandle(-1), remainderSamps(0),
            remainderOffset(0), remainderBuff(nullptr),
            format(),
            stop_requested(false) {}

        bool opened;
        void *buf;
        int64_t user_count;

        int32_t remainderHandle;
        size_t remainderSamps;
        size_t remainderOffset;
        int8_t* remainderBuff;
        std::string format;
        std::vector<size_t> channels;
        std::atomic<bool> stop_requested;
    };

    struct RXStream: Stream {
        double gain[2]{};
        bool   gainMode[2]{};
        double iqbalance[2]{};
        double samplerate = 0.0;
        double bandwidth  = 0.0;
        double frequency  = 0.0;
        std::string antenna[2];

        bool overflow  = false;
        bool burst_end = false;
        bool time_valid = false;
        /* Timed activation: samples before this time are dropped (0 = none). */
        long long start_time_ns = 0;
        /* End time of the last samples returned by readStream() (0: none yet). */
        std::atomic<long long> last_end_ns{0};
        /* USB3: board time against the host clock, from the RX samples (see rxTrackBoardOffset()):
         * the largest end time minus host time of the windows in progress and last, and the host
         * time of the last update (0: none). */
        long long board_off_cur  = 0;
        long long board_off_prev = 0;
        long long board_off_window_ns = 0;
        std::atomic<long long> board_off_ns{0};
        std::atomic<long long> board_off_host_ns{0};
        long long time0_ns = 0;
        int64_t time0_count = 0;
        long long remainderTimeNs = 0;
        long long last_time_ns = 0;
        bool time_warned = false;
        bool hw_time_warned = false;
        /* RX timestamps on the sample grid (see rxSampleGridTimeNs()): the position of the next
         * buffer, in samples. */
        bool grid_valid = false;
        long long grid_next = 0;
        /* Board time minus sample-grid time (ns): smoothed, and its rounded copy for the TX path. */
        double grid_offset_avg_ns = 0.0;
        std::atomic<long long> grid_offset_ns{0};
        bool vrt_sequence_valid = false;
        uint8_t vrt_sequence_last = 0;
        uint64_t vrt_packets = 0;
        uint64_t vrt_sequence_gaps = 0;
        uint64_t vrt_packets_lost = 0;
        bool rx_timeout_recovery_armed = false;
        uint64_t rx_timeout_recoveries = 0;
        std::map<size_t, void *> pendingReadBufs;
    };

    struct TXStream: Stream {
        double gain[2]{};
        double iqbalance[2]{};
        double samplerate = 0.0;
        double bandwidth  = 0.0;
        double frequency  = 0.0;
        std::string antenna[2];

        bool underflow = false;
        bool time_error = false;
        long long status_time_ns = 0;

        bool   burst_end   = false;
        int32_t burst_samps = 0;
        std::map<size_t, uint8_t*> pendingWriteBufs;
        bool rate_pacing = true;
        /* Pacing follows the board clock through periodically refreshed
         * (host, board) anchor pairs so long runs do not drift with the
         * host oscillator. */
        std::chrono::steady_clock::time_point pace_host_anchor;
        long long pace_board_start_ns = 0;
        long long pace_board_anchor_ns = 0;
        bool pace_board_valid = false;
        uint64_t paced_buffers = 0;
        /* Hardware timed TX over LiteEth: the buffers are paced on their transmit time. */
        bool pace_time_valid = false;
        long long pace_time_base_ns = 0;
        uint64_t pace_time_buffers = 0;

        bool timed_tx_enabled = true;
        /* Hardware timed-TX gate engaged: air-times travel in the per-buffer DMA header and
         * the FPGA gate holds/drops each buffer, so the software timeline above stays off
         * (timed_tx_enabled == false) and timed writes stamp the buffer directly. */
        bool timed_tx_hardware = false;
        size_t timed_tx_lead_buffers = 0;
        long long timed_tx_latency_ns = 0;
        long long timed_tx_late_margin_ns = 0;
        bool timed_tx_late_margin_configured = false;
        bool strict_timing = false;       /* tx_strict_timing: terminal timing (see writeStream) */
        bool tx_timeline_valid = false;
        long long tx_next_time_ns = 0;
        /* Hardware timed TX: start time and length of the burst being written. A timed write
         * that continues it is not stamped again (see writeStream()). */
        bool hw_burst_valid = false;
        /* Hardware timed TX: time of the next sample of the stream, from the last timed write
         * and the samples written since (SoapyUHD stamps only the first write of a burst). */
        bool hw_next_valid = false;
        unsigned hw_check_count = 0;
        /* Ethernet: time of the next check (each one reads a register over the link). */
        std::chrono::steady_clock::time_point hw_eth_check_next;
        /* USB3: host time of the last write, to find the TX ring run dry (see writeStream()). */
        std::chrono::steady_clock::time_point hw_last_write;
        /* Last read of the board clock for the TX checks (see txBoardTimeNs()): board time and
         * host time at the middle of the read (host 0: none). */
        long long board_read_ns = 0;
        std::chrono::steady_clock::time_point board_read_host;
        /* First estimate of a burst (just after its stamp, so on time): reference for the
         * next checks, which then only see the drift (the estimate has a fixed bias). */
        bool hw_check_ref_valid = false;
        bool hw_catchup = false;          /* dropping samples until slightly early */
        int  hw_late_checks = 0;          /* tx_strict_timing: consecutive checks found late */
        int  hw_early_checks = 0;         /* tx_strict_timing: consecutive checks found early */
        bool hw_restamp_on_time = false;  /* next stamp comes from the check (on time or early) */
        bool hw_ref_pending = false;      /* early stamp made: take the reference at the next checks */
        long long hw_check_ref_ns = 0;
        /* tx_strict_timing: the readings the reference is the median of (see the check). */
        long long hw_ref_samples[8] = {};
        int hw_ref_nsamples = 0;
        long long hw_next_ns = 0;
        /* hw_next_ns is always hw_next_base_ns + the duration of hw_next_samples: counting from a time
         * given by the application, never by adding the rounded duration of each write. */
        long long hw_next_base_ns = 0;
        long long hw_next_samples = 0;
        long long hw_burst_time_ns = 0;
        long long hw_burst_samples = 0;
        int remainderFlags = 0;
        long long remainderTimeNs = 0;
    };

    RXStream _rx_stream;
    TXStream _tx_stream;
    mutable std::recursive_mutex _rx_stream_mutex;
    mutable std::recursive_mutex _tx_stream_mutex;
    std::vector<std::string> _rx_antennas;
    std::vector<std::string> _tx_antennas;
    enum m2sdr_rx_gain_mode _rx_agc_mode[2] = {
        M2SDR_RX_GAIN_MODE_SLOW_ATTACK_AGC,
        M2SDR_RX_GAIN_MODE_SLOW_ATTACK_AGC,
    };
    std::string _ad9361_fir_profile = "legacy"; /* legacy | bypass | match | wide */
    bool _autoBandwidth = false;
    bool _sampleRateHwApplied = false;
    int64_t _sampleRateHw = 0;
    uint32_t _sampleRateHwBitMode = 0;
    std::string _sampleRateHwFirProfile;
    bool _bandwidthHwApplied = false;
    uint32_t _bandwidthHw = 0;
    bool _rxFrequencyHwApplied = false;
    bool _txFrequencyHwApplied = false;
    uint64_t _rxFrequencyHw = 0;
    uint64_t _txFrequencyHw = 0;
    bool _txAttHwApplied = false;
    int64_t _txAttHw = 0;
    bool _bitModeHwApplied = false;
    uint32_t _bitModeHw = 0;
    bool _channelModeHwApplied = false;
    uint32_t _channelModeHw = 0;
    uint32_t _rxChannelMaskHw = 0;
    uint32_t _txChannelMaskHw = 0;

    void invalidateRfHardwareCache();
    std::recursive_mutex &streamAccessMutex(SoapySDR::Stream *stream) const;
    void resetDatapathUnlocked();
    void stopRxStreamUnlocked();
    void stopTxStreamUnlocked();
    void cleanupLiteEthUdpIfIdleUnlocked();
    void resetTimedTxTimeline();
    void refreshTimedTxDefaults();
    void initTimedTxTimeline();
    int ensureTxRemainderBuffer(
        SoapySDR::Stream *stream,
        const long timeoutUs);
    int submitTxRemainder(
        SoapySDR::Stream *stream,
        const bool force);
    int appendTxZeros(
        SoapySDR::Stream *stream,
        size_t numElems,
        const long timeoutUs);
    int appendTxSamples(
        SoapySDR::Stream *stream,
        const void *const *buffs,
        size_t numElems,
        size_t userOffset,
        bool holdLast,
        const long timeoutUs);
    long long txCheckNowNs(bool *rx_lag = nullptr);
    long long txBoardTimeNs();
    void rxTrackBoardOffset(long long end_ns);
    long long txReaderLiveCount(long long irq_count);
    long long txCheckMinBurstSamples() const;
    bool txEthCheckEstimate(long long &estimate_ns, bool &exact);
    long long rxSampleGridTimeNs(long long hw_time_ns, size_t samples);
    void markTxRemainderTime(const long long payloadTimeNs);
    void setBandwidthUnlocked(
        const int direction,
        const double bw);
    /* RFIC of the device (m2sdr_get_rfic_info()): AD9361 (direct AD9361 code of this driver) or
     * an RFIC configured through a libm2sdr backend (m2sdr_rfic.h). */
    struct m2sdr_rfic_info _rfic{};
    bool usesRficBackend() const {
        return _rfic.type != M2SDR_RFIC_AD9361;
    }
    /* Sample rates of a backend RFIC (common TX/RX rate): its profile rates, else the bounds of
     * its range. */
    std::vector<double> rficBackendRates() const {
        std::vector<double> rates;
        for (unsigned i = 0; i < _rfic.sample_rate_count && i < M2SDR_RFIC_SAMPLE_RATES_MAX; i++)
            rates.push_back(static_cast<double>(_rfic.sample_rates[i]));
        if (rates.empty()) {
            rates.push_back(static_cast<double>(_rfic.sample_rate_min));
            if (_rfic.sample_rate_max != _rfic.sample_rate_min)
                rates.push_back(static_cast<double>(_rfic.sample_rate_max));
        }
        return rates;
    }
    void initRficBackend(bool do_init, double init_samplerate);
    /* Backend RFIC brought up by this device (else attached, bypass_init=1: the RF settings belong
     * to the device that brought the RFIC up, ex the other chain of a multi-stream RFIC). */
    bool _rficBackendOwner = false;
    bool isLitePCIe() const {
        return _transport == M2SDR_TRANSPORT_KIND_LITEPCIE;
    }
    bool isLiteEth() const {
        return _transport == M2SDR_TRANSPORT_KIND_LITEETH;
    }
    bool isLiteUSB() const {
        return _transport == M2SDR_TRANSPORT_KIND_LITEUSB;
    }
    /* Streams through the libm2sdr stream/buffer API (LitePCIe DMA rings, LiteUSB Bulk rings);
     * LiteEth streams through its own UDP helper. */
    bool usesLibm2sdrStream() const {
        return isLitePCIe() || isLiteUSB();
    }

    /* Links whose buffers can carry the RX/TX headers: the libm2sdr streams and the raw UDP
     * stream of Ethernet (the VRT packets have their own timestamps). */
    bool usesStreamHeaders() const {
        return usesLibm2sdrStream() ||
               (isLiteEth() && _eth_mode == SoapyLiteXM2SDREthernetMode::UDP);
    }

    /* Ethernet with a header in use on the gateware side: the UDP buffers are the frames of
     * the FPGA (M2SDR_BUFFER_BYTES), in both directions since they share the UDP helper. */
    bool liteEthFramed() const {
        return isLiteEth() && _eth_mode == SoapyLiteXM2SDREthernetMode::UDP &&
               (_rx_dma_header_bytes != 0 || (_tx_dma_header_supported && _tx_gate_link_supported));
    }

    void interleaveCF32(
        const void *src,
        void *dst,
        uint32_t len,
        size_t offset);

    void deinterleaveCF32(
        const void *src,
        void *dst,
        uint32_t len,
        size_t offset);

    void interleaveCS16(
        const void *src,
        void *dst,
        uint32_t len,
        size_t offset);

    void deinterleaveCS16(
        const void *src,
        void *dst,
        uint32_t len,
        size_t offset);

    void interleaveCS8(
        const void *src,
        void *dst,
        uint32_t len,
        size_t offset);

    void deinterleaveCS8(
        const void *src,
        void *dst,
        uint32_t len,
        size_t offset);

    void interleave(
        const void *src,
        void *dst,
        uint32_t len,
        const std::string &format,
        size_t offset);

    void deinterleave(
        const void *src,
        void *dst,
        uint32_t len,
        const std::string &format,
        size_t offset);

    void setSampleMode();

    const char *dir2Str(const int direction) const {
        return (direction == SOAPY_SDR_RX) ? "RX" : "TX";
    }

    litex_m2sdr_device_desc_t _fd;
    struct ad9361_rf_phy *ad9361_phy;
    uint8_t _spi_id = 0;

    uint32_t _bitMode           = 16;
    bool     _bitModeExplicit   = false;
    uint32_t _nChannels         = 2;
    uint32_t _samplesPerComplex = 2;
    uint32_t _bytesPerSample    = 2;
    uint32_t _bytesPerComplex   = 4;
    float    _samplesScaling    = 2047.0f;

    // register protection
    /* Serializes the RF control entry points (set/get rate, frequency,
     * gain, bandwidth, stream setup). The streaming hot path (readStream/
     * writeStream) intentionally does not take it and reads cached fields
     * like the stream samplerate unlocked; RF reconfiguration while
     * streaming is expected to happen between buffers, not within one.
     * Mutable so const getters can lock too. */
    mutable std::mutex _mutex;
};
