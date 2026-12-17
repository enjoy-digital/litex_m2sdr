/*
 * This file is part of LiteX-M2SDR.
 *
 * OCUDU radio plugin for the LiteX-M2SDR (libocudu_radio_m2sdr.so).
 *
 * OCUDU loads out-of-tree radios by name: with "device_driver: m2sdr" it opens
 * libocudu_radio_m2sdr.so (found through LD_LIBRARY_PATH) and calls
 * ocudu::create_dynamic_radio_factory(). This plugin implements that radio on top of the public
 * libm2sdr API only:
 *  - RF setup through m2sdr_apply_config() (sample rate, bandwidth, LOs, gains, channel layout,
 *    reference clock trim, as m2sdr_rf does);
 *  - RX through m2sdr_sync_rx() with the DMA header, timestamps on the sample grid
 *    (m2sdr_set_rx_sample_grid()): sample-exact OCUDU timestamps on the board's ns time base;
 *  - TX through the timed TX stream of libm2sdr (m2sdr_tx_timed_write_fn()): one stamp per burst,
 *    held by the hardware timed-TX gate (m2sdr_set_tx_offset() compensates the gate to antenna
 *    latency), late writes dropped, and the stream kept on time by the library's check, as through
 *    the SoapySDR driver.
 *
 * It uses only OCUDU's headers (the radio and baseband gateway interfaces are virtual, events go
 * through the notifier OCUDU passes in), so the plugin links against libm2sdr and nothing of
 * OCUDU, but it must be built with the headers of the OCUDU version that loads it.
 *
 * Device arguments (ru_sdr: device_args, comma separated key=value):
 *   dev=pcie:/dev/m2sdr0        libm2sdr device identifier.
 *   refclk_ppm=<ppm>|stored     Reference clock error to compensate (stored: calibration record).
 *   refclk_ppm_mode=si5351|rfic Where it is compensated (default: rfic when a trim is given).
 *   rf_bandwidth_scale=<x>      Analog bandwidth = sample rate x scale (default 1.0, 0.2..56 MHz).
 *   tx_freq_offset=<Hz>         Added to the TX LO (test setups moving a band elsewhere).
 *   rx_freq_offset=<Hz>         Added to the RX LO.
 *   tx_offset=<ns>|auto         Timed-TX gate offset (default auto: pipeline cycles / rate).
 *   tx_ring_buffers=<n>         TX ring fill ahead of the DMA reader (default 48, 0 = whole ring).
 *   rx_sample_grid=0|1          Sample-grid RX timestamps (default 1).
 *   tx_strict_timing=0|1        Terminal timing of the timed TX stream (default 0: a base station).
 *   tx_late_margin_us=<us>      Drop TX blocks ending less than this ahead of the board time (default 100).
 *   rx_agc_mode=mgc|slow|fast|hybrid  RX gain mode (default mgc: rx_gain applies).
 *   rx_shift=<0..4>, tx_shift=<0..4>  Scale RX samples up / TX samples down by 2^shift (default 0:
 *                               12-bit values both ways, as the SoapySDR driver; use tx_gain_backoff).
 *   debug=0|1                   Per-second RX/TX timing report on stderr (default 0).
 *
 * Gains: tx_gain is a gain in dB (attenuation = 89 - tx_gain, so tx_gain 79 = 10 dB attenuation),
 * rx_gain the AD9361 RX gain in dB.
 *
 * Copyright (c) 2026 Enjoy-Digital <enjoy-digital.fr>
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "ocudu/gateways/baseband/baseband_gateway.h"
#include "ocudu/gateways/baseband/baseband_gateway_receiver.h"
#include "ocudu/gateways/baseband/baseband_gateway_transmitter.h"
#include "ocudu/gateways/baseband/baseband_gateway_transmitter_metadata.h"
#include "ocudu/gateways/baseband/buffer/baseband_gateway_buffer_reader.h"
#include "ocudu/gateways/baseband/buffer/baseband_gateway_buffer_writer.h"
#include "ocudu/radio/radio_capabilities_registry.h"
#include "ocudu/radio/radio_factory.h"
#include "ocudu/radio/radio_session.h"

#include "m2sdr.h"
#include "m2sdr_cal.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <memory>
#include <string>
#include <vector>
#include <chrono>
#include <cstdarg>
#include <thread>

using namespace ocudu;

namespace {

/* Timed-TX gate + DMA pipeline latency in sample-clock cycles (as the SoapySDR driver):
 * offset_ns = cycles x 1e9 / rate. */
constexpr double tx_pipeline_cycles_1t1r = 43.0;
constexpr double tx_pipeline_cycles_2t2r = 38.0;
/* AD9361 TX attenuation range (dB). */
constexpr double tx_att_max_dB = 89.0;
/* M2SDR samples are 12-bit (Q11) in 16-bit words, RX ones not sign-extended. They are passed to OCUDU
 * as sign-extended 12-bit values, as the SoapySDR driver (and so the UHD path) does: OCUDU's PRACH
 * detection degrades with samples near the full 16-bit scale (measured: detection metric 1.1 instead
 * of 12.5 with a x16 scaling), and the configurations of the UHD path (tx_gain_backoff) work as they
 * are. rx_shift / tx_shift (0..4) scale them up / down if needed. */
constexpr int default_sample_shift = 0;
/* Blocking timeout of an RX DMA buffer wait (ms): short, so that stop() is seen. */
constexpr unsigned dma_timeout_ms = 100;
/* TX buffer wait (ms): at the start the PHY transmits ~100 ms ahead (its start time) and the gate
 * holds the first buffer that long, so a TX submit may legitimately block for that time. */
constexpr unsigned tx_dma_timeout_ms = 1000;

/* Largest step of the RX sample grid absorbed as a step (samples); a larger one is a loss. */
constexpr unsigned max_grid_step = 4;

using kwargs = std::map<std::string, std::string>;

kwargs parse_args(const std::string& text)
{
  kwargs      args;
  std::size_t pos = 0;
  while (pos <= text.size()) {
    std::size_t end   = text.find(',', pos);
    std::string token = text.substr(pos, end == std::string::npos ? std::string::npos : end - pos);
    std::size_t eq    = token.find('=');
    auto        trim  = [](std::string s) {
      s.erase(0, s.find_first_not_of(" \t"));
      s.erase(s.find_last_not_of(" \t") + 1);
      return s;
    };
    if (!trim(token).empty()) {
      if (eq == std::string::npos) {
        args[trim(token)] = "";
      } else {
        args[trim(token.substr(0, eq))] = trim(token.substr(eq + 1));
      }
    }
    if (end == std::string::npos) {
      break;
    }
    pos = end + 1;
  }
  return args;
}

std::string arg_or(const kwargs& args, const char* key, const std::string& fallback)
{
  auto it = args.find(key);
  return it == args.end() ? fallback : it->second;
}

int16_t from_m2sdr(int16_t raw, int shift)
{
  /* Sign-extend the 12-bit sample, then scale. */
  const int v = static_cast<int16_t>(static_cast<uint16_t>(raw) << 4) >> 4;
  return static_cast<int16_t>(v * (1 << shift));
}

int16_t to_m2sdr(int16_t v, int shift)
{
  /* Round to the 12-bit grid, saturate at +-2047. */
  int x = shift ? (static_cast<int>(v) + (1 << (shift - 1))) >> shift : static_cast<int>(v);
  return static_cast<int16_t>(std::clamp(x, -2047, 2047));
}

/* Prints the debug reports of the real-time threads from a thread of its own: a write from such a thread to
 * stderr, redirected to a file, can wait 2 to 3 ms for the journal of the file system (seen in a kernel
 * trace), and the PHY writes its blocks less than 1 ms ahead. */
class debug_reporter
{
public:
  enum slot { RX = 0, TX = 1 };

  ~debug_reporter()
  {
    if (worker.joinable()) {
      stop = true;
      worker.join();
    }
  }

  void start()
  {
    worker = std::thread([this]() {
      while (!stop) {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        for (line& l : lines) {
          if (l.full.load(std::memory_order_acquire)) {
            std::fputs(l.text, stderr);
            l.full.store(false, std::memory_order_release);
          }
        }
      }
    });
  }

  /* From one real-time thread per slot. Never waits: the report is lost if the previous one is still there. */
  __attribute__((format(printf, 3, 4))) void post(slot s, const char* fmt, ...)
  {
    line& l = lines[s];
    if (l.full.load(std::memory_order_acquire)) {
      return;
    }
    va_list args;
    va_start(args, fmt);
    std::vsnprintf(l.text, sizeof(l.text), fmt, args);
    va_end(args);
    l.full.store(true, std::memory_order_release);
  }

private:
  struct line {
    char              text[320] = {};
    std::atomic<bool> full      = {false};
  };
  line              lines[2];
  std::atomic<bool> stop = {false};
  std::thread       worker;
};

/* Shared device state. */
struct m2sdr_device_ctx {
  m2sdr_dev*             dev      = nullptr;
  int64_t                rate     = 0;
  unsigned               nof_ch   = 1;
  unsigned               words    = 0; /* SC16 words per DMA buffer payload (all channels). */
  unsigned               samples  = 0; /* Sample times per DMA buffer: words / nof_ch. */
  std::atomic<bool>      stopping = {false};
  radio_event_notifier*  notifier = nullptr;
  bool                   debug    = false; /* debug=1: per-second timing report on stderr. */
  debug_reporter         reporter;
  int                    rx_shift = default_sample_shift;
  int                    tx_shift = default_sample_shift;
  /* First sample delivered to OCUDU (start(init_time)): the samples before it are dropped, as a
   * timed stream start (UHD) does. */
  std::atomic<uint64_t>  start_ts = {0};
  /* Blocks ending less than this ahead of the board time are dropped (samples). */
  int64_t                tx_late_margin = 0;
  /* Timed TX stream of libm2sdr, started at each start(). */
  m2sdr_tx_timed_params  tx_timed = {};

  /* Board time now, in samples. */
  int64_t now_samples() const
  {
    uint64_t ns = 0;
    m2sdr_get_time(dev, &ns);
    return m2sdr_ns_to_samples(static_cast<int64_t>(ns), rate);
  }

  void notify(radio_event_source source, radio_event_type type) const
  {
    radio_event_notifier::event_description event;
    event.stream_id  = 0;
    event.channel_id = 0;
    event.source     = source;
    event.type       = type;
    notifier->on_radio_rt_event(event);
  }
};

class m2sdr_rx_stream : public baseband_gateway_receiver
{
public:
  explicit m2sdr_rx_stream(m2sdr_device_ctx& ctx_) : ctx(ctx_), buf(2 * (ctx_.words + max_grid_step * ctx_.nof_ch)) {}

  metadata receive(baseband_gateway_buffer_writer& data) override
  {
    metadata       md     = {};
    const unsigned nof    = data.get_nof_samples();
    const unsigned nof_ch = std::min(data.get_nof_channels(), ctx.nof_ch);
    unsigned       offset = 0;
    bool           first  = true;

    while (offset < nof) {
      if (avail == 0) {
        if (ctx.stopping.load(std::memory_order_relaxed)) {
          return md;
        }
        m2sdr_metadata meta = {};
        int            rc   = m2sdr_sync_rx(ctx.dev, samples_at(0), ctx.words, &meta, dma_timeout_ms);
        if (rc == M2SDR_ERR_TIMEOUT) {
          continue;
        }
        if (rc != M2SDR_ERR_OK || !(meta.flags & M2SDR_META_FLAG_HAS_TIME)) {
          ctx.notify(radio_event_source::RECEIVE, radio_event_type::OVERFLOW);
          continue;
        }
        buf_ts = static_cast<uint64_t>(m2sdr_ns_to_samples(static_cast<int64_t>(meta.timestamp), ctx.rate));
        if (ctx.debug) {
          const int64_t age = ctx.now_samples() - static_cast<int64_t>(buf_ts);
          dbg_age_max       = std::max(dbg_age_max, age);
          dbg_age_min       = std::min(dbg_age_min, age);
          if (++dbg_bufs >= static_cast<uint64_t>(ctx.rate / ctx.samples)) {
            ctx.reporter.post(debug_reporter::RX,
                              "[M2SDR] RX: buffer age at delivery %.0f..%.0f us, sample grid steps %llu\n",
                              dbg_age_min * 1e6 / ctx.rate, dbg_age_max * 1e6 / ctx.rate,
                              static_cast<unsigned long long>(dbg_steps));
            dbg_bufs = 0; dbg_age_max = INT64_MIN; dbg_age_min = INT64_MAX;
          }
        }
        /* The sample grid follows the board time, which can drift by a few ppb against the sample clock
         * (refclk_ppm_mode=rfic): every few seconds it steps by one sample although nothing was lost.
         * Absorb such a step here (first sample repeated, or first samples skipped), so that the
         * blocks stay contiguous for the PHY. Anything larger is a loss: report it as an overflow. */
        int step = 0;
        if (next_ts != 0 && buf_ts != next_ts) {
          const int64_t diff = static_cast<int64_t>(buf_ts - next_ts);
          if (std::abs(diff) <= static_cast<int64_t>(max_grid_step)) {
            step = static_cast<int>(diff);
            for (int i = -step; i < 0; ++i) {
              std::copy_n(samples_at(0), 2 * ctx.nof_ch, samples_at(i));
            }
            ++dbg_steps;
          } else {
            ctx.notify(radio_event_source::RECEIVE, radio_event_type::OVERFLOW);
          }
        }
        next_ts = buf_ts + ctx.samples;
        pos     = -step;
        avail   = ctx.samples + step;
        /* Drop what was received before the start time. */
        const uint64_t start = ctx.start_ts.load(std::memory_order_relaxed);
        if (buf_ts + ctx.samples <= start) {
          avail = 0;
          continue;
        }
        if (buf_ts < start) {
          pos   = std::max(pos, static_cast<int>(start - buf_ts));
          avail = ctx.samples - pos;
        }
      }

      if (first) {
        md.ts = buf_ts + pos;
        first = false;
      } else if (buf_ts + pos != md.ts + offset) {
        /* The block is no longer contiguous: restart it at the new time. */
        md.ts  = buf_ts + pos;
        offset = 0;
      }

      unsigned n = std::min(avail, nof - offset);
      for (unsigned ch = 0; ch != nof_ch; ++ch) {
        span<ci16_t>   out = data.get_channel_buffer(ch);
        const int16_t* in  = samples_at(pos) + 2 * ch;
        for (unsigned i = 0; i != n; ++i, in += 2 * ctx.nof_ch) {
          out[offset + i] = ci16_t(from_m2sdr(in[0], ctx.rx_shift), from_m2sdr(in[1], ctx.rx_shift));
        }
      }
      for (unsigned ch = nof_ch; ch < data.get_nof_channels(); ++ch) {
        span<ci16_t> out = data.get_channel_buffer(ch);
        std::fill(out.begin() + offset, out.begin() + offset + n, ci16_t(0, 0));
      }
      offset += n;
      pos += n;
      avail -= n;
    }
    return md;
  }

private:
  /* Sample time 'i' of the buffer; -max_grid_step..-1 is the room for a step of the sample grid. */
  int16_t* samples_at(int i) { return buf.data() + 2 * ctx.nof_ch * (static_cast<int>(max_grid_step) + i); }

  m2sdr_device_ctx&    ctx;
  std::vector<int16_t> buf;
  uint64_t             buf_ts  = 0;
  uint64_t             next_ts = 0;
  uint64_t             dbg_bufs    = 0;
  int64_t              dbg_age_max = INT64_MIN;
  int64_t              dbg_age_min = INT64_MAX;
  uint64_t             dbg_steps   = 0;
  int                  pos     = 0;
  unsigned             avail   = 0;
};

class m2sdr_tx_stream : public baseband_gateway_transmitter
{
public:
  explicit m2sdr_tx_stream(m2sdr_device_ctx& ctx_) : ctx(ctx_) {}

  /* Through the timed TX stream of libm2sdr (m2sdr_tx_timed_write_fn()): it packs the writes into DMA
   * buffers, stamps the first buffer of each burst (the gate holds it to its air-time), drops what
   * comes too late to be met, and checks now and then that the stream still airs on time, catching
   * it up and stamping it again when it does not. The samples are converted straight into the DMA
   * buffers by fill(). */
  void transmit(const baseband_gateway_buffer_reader& data, const baseband_gateway_transmitter_metadata& md) override
  {
    if (ctx.stopping.load(std::memory_order_relaxed)) {
      return;
    }
    fill_ctx f       = {this, &data, md.is_empty, std::min(data.get_nof_channels(), ctx.nof_ch), 0};
    const unsigned n = data.get_nof_samples();

    /* The TX timeline of the PHY only advances by the samples it transmits: after a stall (the start,
     * when the gate holds the first buffer until the start time and the ring fills, or a host hiccup)
     * it is behind the board time, and the library would send its blocks late, continuing the burst,
     * for good (measured: the downlink stayed 0.5 s late and no preamble was detected). A block that
     * ends before the board time plus the margin is dropped here at once, so that the PHY catches up. */
    if (static_cast<int64_t>(md.ts + n) < ctx.now_samples() + ctx.tx_late_margin) {
      if (!late_run) {
        ctx.notify(radio_event_source::TRANSMIT, radio_event_type::LATE);
      }
      late_run = true;
      return;
    }
    auto           t0 = std::chrono::steady_clock::now();

    while (f.base < n) {
      m2sdr_metadata meta = {};
      meta.flags          = M2SDR_META_FLAG_HAS_TIME;
      meta.timestamp = static_cast<uint64_t>(m2sdr_samples_to_ns(static_cast<int64_t>(md.ts + f.base), ctx.rate));
      int rc = m2sdr_tx_timed_write_fn(ctx.dev, &m2sdr_tx_stream::fill, &f, n - f.base, &meta, tx_dma_timeout_ms);
      if (rc == M2SDR_ERR_UNDERFLOW) {
        /* The DMA reader passed the host: the stream is stamped again at the next write. */
        if (!ctx.stopping.load(std::memory_order_relaxed)) {
          ctx.notify(radio_event_source::TRANSMIT, radio_event_type::UNDERFLOW);
        }
        continue;
      }
      if (rc < 0) {
        if (!ctx.stopping.load(std::memory_order_relaxed)) {
          std::fprintf(stderr, "[M2SDR] TX write failed: %s\n", m2sdr_strerror(rc));
        }
        return;
      }
      f.base += static_cast<unsigned>(rc);
    }

    /* Writes dropped as late (too late to be met, or to catch the stream up): one event per run of
     * late writes (a start or a stall of the host drops hundreds of them in a row). */
    m2sdr_tx_timed_stats st = {};
    if (m2sdr_tx_timed_get_stats(ctx.dev, &st) == M2SDR_ERR_OK) {
      const bool late = st.time_errors != last_time_errors;
      if (late && !late_run) {
        ctx.notify(radio_event_source::TRANSMIT, radio_event_type::LATE);
      }
      late_run         = late;
      last_time_errors = st.time_errors;
    }
    /* Gate underflows (stamped buffers that reached the gate after their air-time). */
    if (++calls % 256 == 0) {
      uint32_t underflows = 0;
      if (m2sdr_get_tx_underflow(ctx.dev, &underflows) == M2SDR_ERR_OK) {
        if (have_underflows && underflows != last_underflows) {
          ctx.notify(radio_event_source::TRANSMIT, radio_event_type::UNDERFLOW);
        }
        last_underflows = underflows;
        have_underflows = true;
      }
    }
    if (ctx.debug) {
      const double us = std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - t0).count();
      dbg_block_max   = std::max(dbg_block_max, us);
      dbg_samples += n;
      if (dbg_samples >= static_cast<uint64_t>(ctx.rate)) {
        uint32_t uf = 0;
        m2sdr_get_tx_underflow(ctx.dev, &uf);
        ctx.reporter.post(debug_reporter::TX,
                          "[M2SDR] TX: longest write %.0f us, late writes %llu, missed stamps %llu, catch-ups %llu, new stamps %llu, "
                          "underflows %llu, drift %+.1f us (ref %s), gate underflows %u\n",
                          dbg_block_max, static_cast<unsigned long long>(st.time_errors),
                          static_cast<unsigned long long>(st.missed_stamps),
                          static_cast<unsigned long long>(st.catchups), static_cast<unsigned long long>(st.restamps),
                          static_cast<unsigned long long>(st.underflows), st.last_drift_ns / 1e3, st.ref_valid ? "set" : "none",
                          uf);
        dbg_samples = 0; dbg_block_max = 0;
      }
    }
  }

private:
  struct fill_ctx {
    m2sdr_tx_stream*                      self;
    const baseband_gateway_buffer_reader* data;
    bool                                  empty;
    unsigned                              nof_ch;
    unsigned                              base; /* Samples of the transmit() call already taken. */
  };

  /* Convert 'count' sample times, from sample 'offset' of the write (base + offset of the call), into
   * the DMA buffer: SC16 words, channels interleaved. */
  static void fill(void* arg, void* dst, unsigned offset, unsigned count)
  {
    auto*                   f   = static_cast<fill_ctx*>(arg);
    const m2sdr_device_ctx& ctx = f->self->ctx;
    const unsigned          pos = f->base + offset;
    for (unsigned ch = 0; ch != ctx.nof_ch; ++ch) {
      int16_t* out = static_cast<int16_t*>(dst) + 2 * ch;
      if (f->empty || ch >= f->nof_ch) {
        for (unsigned i = 0; i != count; ++i, out += 2 * ctx.nof_ch) {
          out[0] = 0;
          out[1] = 0;
        }
        continue;
      }
      span<const ci16_t> in = f->data->get_channel_buffer(ch);
      for (unsigned i = 0; i != count; ++i, out += 2 * ctx.nof_ch) {
        out[0] = to_m2sdr(in[pos + i].real(), ctx.tx_shift);
        out[1] = to_m2sdr(in[pos + i].imag(), ctx.tx_shift);
      }
    }
  }

  m2sdr_device_ctx& ctx;
  uint64_t          calls            = 0;
  uint64_t          last_time_errors = 0;
  bool              late_run         = false;
  uint32_t          last_underflows  = 0;
  bool              have_underflows  = false;
  uint64_t          dbg_samples      = 0;
  double            dbg_block_max    = 0;
};

class m2sdr_gateway : public baseband_gateway
{
public:
  m2sdr_gateway(m2sdr_device_ctx& ctx_, m2sdr_tx_stream& tx_, m2sdr_rx_stream& rx_) : ctx(ctx_), tx(tx_), rx(rx_) {}

  unsigned                      get_transmitter_optimal_buffer_size() const override { return ctx.samples; }
  unsigned                      get_receiver_optimal_buffer_size() const override { return ctx.samples; }
  baseband_gateway_transmitter& get_transmitter() override { return tx; }
  baseband_gateway_receiver&    get_receiver() override { return rx; }

private:
  m2sdr_device_ctx& ctx;
  m2sdr_tx_stream&  tx;
  m2sdr_rx_stream&  rx;
};

class m2sdr_session : public radio_session, private radio_capabilities_registry
{
public:
  m2sdr_session(const radio_configuration::radio& config, radio_event_notifier& notifier)
  {
    ctx.notifier = &notifier;
    ctx.nof_ch   = static_cast<unsigned>(config.rx_streams[0].channels.size());
    ctx.rate     = std::llround(config.sampling_rate_Hz);
    const kwargs args = parse_args(config.args);
    ctx.debug         = arg_or(args, "debug", "0") != "0";
    if (ctx.debug) {
      ctx.reporter.start();
    }
    ctx.rx_shift      = std::clamp(std::atoi(arg_or(args, "rx_shift", "0").c_str()), 0, 4);
    ctx.tx_shift      = std::clamp(std::atoi(arg_or(args, "tx_shift", "0").c_str()), 0, 4);
    ctx.tx_late_margin =
        std::llround(std::atof(arg_or(args, "tx_late_margin_us", "100").c_str()) * 1e-6 * config.sampling_rate_Hz);

    const std::string id = arg_or(args, "dev", "pcie:/dev/m2sdr0");
    if (int rc = m2sdr_open(&ctx.dev, id.c_str()); rc != M2SDR_ERR_OK) {
      std::fprintf(stderr, "[M2SDR] cannot open %s: %s\n", id.c_str(), m2sdr_strerror(rc));
      ctx.dev = nullptr;
      return;
    }

    /* Reference clock trim. */
    double            ppm      = 0.0;
    const std::string ppm_text = arg_or(args, "refclk_ppm", "0");
    if (ppm_text == "stored") {
      m2sdr_cal_record rec = {};
      if (m2sdr_cal_load(ctx.dev, M2SDR_CAL_FLASH_OFFSET, &rec) == M2SDR_CAL_SOURCE_NONE) {
        std::fprintf(stderr, "[M2SDR] refclk_ppm=stored: no calibration record for this board\n");
        return;
      }
      ppm = rec.refclk_ppm;
    } else {
      ppm = std::atof(ppm_text.c_str());
    }
    const std::string ppm_mode = arg_or(args, "refclk_ppm_mode", ppm != 0.0 ? "rfic" : "si5351");

    const double bw_scale = std::atof(arg_or(args, "rf_bandwidth_scale", "1.0").c_str());
    const double tx_freq  = config.tx_streams[0].channels[0].freq.center_frequency_Hz +
                           std::atof(arg_or(args, "tx_freq_offset", "0").c_str());
    const double rx_freq = config.rx_streams[0].channels[0].freq.center_frequency_Hz +
                           std::atof(arg_or(args, "rx_freq_offset", "0").c_str());

    m2sdr_config cfg;
    m2sdr_config_init(&cfg);
    cfg.sample_rate     = ctx.rate;
    cfg.bandwidth       = std::llround(std::clamp(config.sampling_rate_Hz * bw_scale, 0.2e6, 56e6));
    cfg.refclk_ppm      = ppm;
    cfg.refclk_ppm_mode = (ppm_mode == "rfic") ? M2SDR_REFCLK_PPM_MODE_RFIC : M2SDR_REFCLK_PPM_MODE_SI5351;
    cfg.tx_freq         = std::llround(tx_freq);
    cfg.rx_freq         = std::llround(rx_freq);
    cfg.tx_att = std::llround(std::clamp(tx_att_max_dB - config.tx_streams[0].channels[0].gain_dB, 0.0, tx_att_max_dB));
    cfg.rx_gain1       = std::llround(config.rx_streams[0].channels[0].gain_dB);
    cfg.rx_gain2       = std::llround(config.rx_streams[0].channels[ctx.nof_ch - 1].gain_dB);
    cfg.channel_layout = (ctx.nof_ch == 2) ? M2SDR_CHANNEL_LAYOUT_2T2R : M2SDR_CHANNEL_LAYOUT_1T1R;
    /* RX gain mode: manual by default, so that rx_gain applies (the AD9361 init leaves an AGC, which
     * also moves the gain under the short UL bursts and PRACH preambles of the terminals). */
    const std::string agc = arg_or(args, "rx_agc_mode", "mgc");
    const m2sdr_rx_gain_mode gain_mode = agc == "slow"   ? M2SDR_RX_GAIN_MODE_SLOW_ATTACK_AGC :
                                         agc == "fast"   ? M2SDR_RX_GAIN_MODE_FAST_ATTACK_AGC :
                                         agc == "hybrid" ? M2SDR_RX_GAIN_MODE_HYBRID_AGC :
                                                           M2SDR_RX_GAIN_MODE_MANUAL;
    cfg.program_rx_gain_modes = true;
    cfg.rx_gain_mode1         = gain_mode;
    cfg.rx_gain_mode2         = gain_mode;
    cfg.sample_format  = M2SDR_FORMAT_SC16_Q11;
    if (int rc = m2sdr_apply_config(ctx.dev, &cfg); rc != M2SDR_ERR_OK) {
      std::fprintf(stderr, "[M2SDR] RF configuration failed: %s\n", m2sdr_strerror(rc));
      return;
    }

    /* Streams: one DMA buffer of SC16 words, with the 16-byte header. */
    ctx.words   = m2sdr_bytes_to_samples(M2SDR_FORMAT_SC16_Q11, M2SDR_BUFFER_BYTES - M2SDR_DMA_HEADER_SIZE);
    ctx.samples = ctx.words / ctx.nof_ch;

    m2sdr_sync_params rx_params;
    m2sdr_sync_params_init(&rx_params);
    rx_params.direction        = M2SDR_RX;
    rx_params.format           = M2SDR_FORMAT_SC16_Q11;
    rx_params.buffer_size      = ctx.words;
    rx_params.zero_copy        = true;
    rx_params.rx_header_enable = true;
    rx_params.rx_strip_header  = true;
    rx_params.timeout_ms       = dma_timeout_ms;
    if (int rc = m2sdr_sync_config_ex(ctx.dev, &rx_params); rc != M2SDR_ERR_OK) {
      std::fprintf(stderr, "[M2SDR] RX stream configuration failed: %s\n", m2sdr_strerror(rc));
      return;
    }
    if (arg_or(args, "rx_sample_grid", "1") != "0") {
      m2sdr_set_rx_sample_grid(ctx.dev, ctx.rate, ctx.nof_ch);
    }

    m2sdr_sync_params tx_params;
    m2sdr_sync_params_init(&tx_params);
    tx_params.direction        = M2SDR_TX;
    tx_params.format           = M2SDR_FORMAT_SC16_Q11;
    tx_params.buffer_size      = ctx.words;
    tx_params.zero_copy        = true;
    tx_params.tx_header_enable = true;
    tx_params.timeout_ms       = dma_timeout_ms;
    if (int rc = m2sdr_sync_config_ex(ctx.dev, &tx_params); rc != M2SDR_ERR_OK) {
      std::fprintf(stderr, "[M2SDR] TX stream configuration failed: %s\n", m2sdr_strerror(rc));
      return;
    }
    const unsigned lead = static_cast<unsigned>(std::atoi(arg_or(args, "tx_ring_buffers", "48").c_str()));
    if (lead != 0) {
      m2sdr_set_tx_lead_buffers(ctx.dev, lead);
    }

    /* Timed-TX gate offset. */
    const std::string tx_offset_text = arg_or(args, "tx_offset", "auto");
    long long         tx_offset_ns   = 0;
    if (tx_offset_text == "auto") {
      const double cycles = (ctx.nof_ch == 2) ? tx_pipeline_cycles_2t2r : tx_pipeline_cycles_1t1r;
      tx_offset_ns        = std::llround(cycles * 1e9 / config.sampling_rate_Hz);
    } else {
      tx_offset_ns = std::atoll(tx_offset_text.c_str());
    }
    m2sdr_set_tx_offset(ctx.dev, static_cast<uint64_t>(tx_offset_ns));

    /* Timed TX stream: an explicit offset differs from the pipeline latency the check expects. */
    const double pipeline_cycles = (ctx.nof_ch == 2) ? tx_pipeline_cycles_2t2r : tx_pipeline_cycles_1t1r;
    m2sdr_tx_timed_params_init(&ctx.tx_timed);
    ctx.tx_timed.sample_rate          = ctx.rate;
    ctx.tx_timed.channels             = ctx.nof_ch;
    ctx.tx_timed.strict               = arg_or(args, "tx_strict_timing", "0") != "0";
    ctx.tx_timed.gate_offset_error_ns = tx_offset_ns - std::llround(pipeline_cycles * 1e9 / config.sampling_rate_Hz);

    rx = std::make_unique<m2sdr_rx_stream>(ctx);
    tx = std::make_unique<m2sdr_tx_stream>(ctx);
    gw = std::make_unique<m2sdr_gateway>(ctx, *tx, *rx);

    std::fprintf(stderr,
                 "[M2SDR] %s: %s, %.3f MSPS, BW %.1f MHz, TX %.6f MHz att %lld dB, RX %.6f MHz gain %lld dB, "
                 "refclk %+.3f ppm (%s), %u samples/buffer, tx_offset %lld ns, TX timing %s, RX sample grid %s\n",
                 id.c_str(),
                 ctx.nof_ch == 2 ? "2T2R" : "1T1R",
                 config.sampling_rate_Hz / 1e6,
                 cfg.bandwidth / 1e6,
                 tx_freq / 1e6,
                 static_cast<long long>(cfg.tx_att),
                 rx_freq / 1e6,
                 static_cast<long long>(cfg.rx_gain1),
                 ppm,
                 ppm_mode.c_str(),
                 ctx.samples,
                 tx_offset_ns,
                 ctx.tx_timed.strict ? "strict" : "base station",
                 arg_or(args, "rx_sample_grid", "1") != "0" ? "on" : "off");
    ok = true;
  }

  ~m2sdr_session() override
  {
    if (ctx.dev) {
      m2sdr_close(ctx.dev);
    }
  }

  bool is_successful() const { return ok; }

  radio_capabilities_registry& get_capabilities_registry() override { return *this; }
  baseband_gateway&            get_baseband_gateway(unsigned /*stream_id*/) override { return *gw; }

  baseband_gateway_timestamp read_current_time() override
  {
    uint64_t ns = 0;
    m2sdr_get_time(ctx.dev, &ns);
    return static_cast<baseband_gateway_timestamp>(m2sdr_ns_to_samples(static_cast<int64_t>(ns), ctx.rate));
  }

  void start(baseband_gateway_timestamp init_time) override
  {
    if (started) {
      return;
    }
    started = true;
    ctx.start_ts.store(init_time);
    if (ctx.debug) {
      std::fprintf(stderr, "[M2SDR] start at sample %llu (%.1f ms from now)\n", static_cast<unsigned long long>(init_time),
                   (static_cast<double>(init_time) - static_cast<double>(ctx.now_samples())) * 1e3 / ctx.rate);
    }
    m2sdr_stream_activate(ctx.dev, M2SDR_RX);
    m2sdr_stream_activate(ctx.dev, M2SDR_TX);
    if (int rc = m2sdr_tx_timed_start(ctx.dev, &ctx.tx_timed); rc != M2SDR_ERR_OK) {
      std::fprintf(stderr, "[M2SDR] timed TX stream: %s\n", m2sdr_strerror(rc));
    }
  }

  void stop() override
  {
    if (ctx.stopping.exchange(true)) {
      return;
    }
    m2sdr_stream_deactivate(ctx.dev, M2SDR_TX);
    m2sdr_stream_deactivate(ctx.dev, M2SDR_RX);
  }

private:
  void* query(radio_capability_key /*key*/) override { return nullptr; }

  m2sdr_device_ctx                 ctx;
  std::unique_ptr<m2sdr_rx_stream> rx;
  std::unique_ptr<m2sdr_tx_stream> tx;
  std::unique_ptr<m2sdr_gateway>   gw;
  bool                             ok      = false;
  bool                             started = false;
};

class m2sdr_validator : public radio_configuration::validator
{
public:
  bool is_configuration_valid(const radio_configuration::radio& config) const override
  {
    if (config.rx_streams.size() != 1 || config.tx_streams.size() != 1) {
      std::fprintf(stderr, "[M2SDR] one TX and one RX stream are supported (one board)\n");
      return false;
    }
    const std::size_t nof_rx = config.rx_streams[0].channels.size();
    const std::size_t nof_tx = config.tx_streams[0].channels.size();
    if (nof_rx < 1 || nof_rx > 2 || nof_rx != nof_tx) {
      std::fprintf(stderr, "[M2SDR] 1 or 2 channels, the same number for TX and RX\n");
      return false;
    }
    if (config.sampling_rate_Hz < 0.52e6 || config.sampling_rate_Hz > 61.44e6) {
      std::fprintf(stderr, "[M2SDR] sample rate %.3f MSPS out of range\n", config.sampling_rate_Hz / 1e6);
      return false;
    }
    if (config.otw_format != radio_configuration::over_the_wire_format::DEFAULT &&
        config.otw_format != radio_configuration::over_the_wire_format::SC16) {
      std::fprintf(stderr, "[M2SDR] only the sc16 over-the-wire format is supported\n");
      return false;
    }
    return true;
  }
};

class m2sdr_factory : public radio_factory
{
public:
  const radio_configuration::validator& get_configuration_validator() const override { return validator; }

  std::unique_ptr<radio_session> create(const radio_configuration::radio& config,
                                        task_executor& /*async_task_executor*/,
                                        radio_event_notifier& notifier) override
  {
    auto session = std::make_unique<m2sdr_session>(config, notifier);
    if (!session->is_successful()) {
      return nullptr;
    }
    return session;
  }

private:
  m2sdr_validator validator;
};

} // namespace

std::unique_ptr<radio_factory> ocudu::create_dynamic_radio_factory()
{
  return std::make_unique<m2sdr_factory>();
}
