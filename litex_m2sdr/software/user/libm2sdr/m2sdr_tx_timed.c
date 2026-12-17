/* SPDX-License-Identifier: BSD-2-Clause
 *
 * LiteX-M2SDR library
 *
 * This file is part of LiteX-M2SDR.
 *
 * Copyright (c) 2024-2026 Enjoy-Digital <enjoy-digital.fr>
 *
 */

/* Timed TX stream: continuous timed TX through the hardware timed-TX gate (see m2sdr.h).
 *
 * The rules below come from the SoapySDR driver, where they were worked out on cabled 2x2 links
 * with srsRAN (base station) and srsUE (terminal). The measurements quoted are from there. */

#include <stdlib.h>
#include <string.h>

#include "config.h"
#include "csr.h"
#include "m2sdr_internal.h"

/* TX FIFO of the gateware between the DMA reader and the RFIC (bytes). */
#define M2SDR_TX_TIMED_FIFO_BYTES 65536

/* Writes between two checks. */
#define M2SDR_TX_TIMED_CHECK_PERIOD 16

/* Late: drop as soon as it is past the error of the estimate (RX clock jitter, one buffer of
 * reader count). Early: stamp again only well beyond it, since a stamp that is actually late would
 * make the gate drop the buffer. */
#define M2SDR_TX_TIMED_LATE_TOLERANCE_NS   500000
#define M2SDR_TX_TIMED_EARLY_TOLERANCE_NS  500000
/* Once late, catch up past on time, to slightly early: the next buffer is then stamped and the
 * gate holds it to its exact time. Stopping as soon as the drift is within the tolerance would
 * leave the stream up to the late tolerance late for the rest of the burst, its stamped buffers
 * dropped by the gate: far beyond what a receiver can work with. */
#define M2SDR_TX_TIMED_CATCHUP_EARLY_NS    300000
/* Strict timing: a drift beyond this over STRICT_CHECKS consecutive checks is corrected too.
 * Measured: after srsUE wrote a few milliseconds late (CPU load), the catch-up ended on a reading
 * of the estimate that was early by its noise, and the uplink stayed 4 buffers (180 us) late, the
 * estimate reading it (median -190 us) but within the tolerance: the base station no longer
 * decoded it. The noise of the estimate is isolated readings, below 80 us late when on time. */
#define M2SDR_TX_TIMED_STRICT_TOLERANCE_NS 100000
#define M2SDR_TX_TIMED_STRICT_CHECKS       4
/* Strict timing: an early stamp is made when the estimate reads this early (calibration). */
#define M2SDR_TX_TIMED_CALIB_EARLY_NS      300000
/* Without strict timing, the bias of an on-time stream is between minus this and 0. */
#define M2SDR_TX_TIMED_PLAUSIBLE_BIAS_NS   2000000

#define M2SDR_TX_TIMED_REF_SAMPLES \
    ((int)(sizeof(((struct m2sdr_tx_timed *)0)->ref_samples) / sizeof(((struct m2sdr_tx_timed *)0)->ref_samples[0])))

/* Device ring ops */
/*-----------------*/

static int tx_timed_dev_get_buffer(struct m2sdr_dev *dev, void **buffer, unsigned *words, unsigned timeout_ms)
{
    if (timeout_ms == M2SDR_TIMEOUT_NOWAIT)
        return m2sdr_try_get_buffer(dev, M2SDR_TX, buffer, words);
    return m2sdr_get_buffer(dev, M2SDR_TX, buffer, words, timeout_ms);
}

static int tx_timed_dev_submit_buffer(struct m2sdr_dev *dev, void *buffer, unsigned words,
                                      struct m2sdr_metadata *meta)
{
    return m2sdr_submit_buffer(dev, M2SDR_TX, buffer, words, meta);
}

/* Buffers submitted and not read yet. The reader count of the stream statistics is the one of the
 * last reader interrupt: up to dma_buffer_per_irq - 1 buffers behind. With one interrupt every 4
 * buffers (178 us at 23.04 MSPS 2T2R) the queue read that much too long, the check read the stream
 * up to that much late, and strict timing caught up streams that were on time: measured on a
 * cabled 2x2 link at 20 MHz, about 8 catch-ups a second, each dropping about 0.4 ms of uplink (TCP
 * uplink 12 instead of 47 Mbit/s). The live position (one register read per check) has no such
 * error. A position a little behind the count, or a failed read, keeps the count. */
static int tx_timed_dev_pending_buffers(struct m2sdr_dev *dev, int64_t *pending)
{
    struct m2sdr_stream_stats st;
    int rc = m2sdr_get_stream_stats(dev, M2SDR_TX, &st);
    if (rc != M2SDR_ERR_OK)
        return rc;
    int64_t reader = st.hw_count;
#ifdef CSR_PCIE_DMA0_READER_TABLE_LOOP_STATUS_ADDR
    const int64_t count = (int64_t)st.buffer_count;
    uint32_t loop_status = 0;
    if (dev->transport == M2SDR_TRANSPORT_LITEPCIE && count > 0 && reader > 0 &&
        m2sdr_reg_read(dev, CSR_PCIE_DMA0_READER_TABLE_LOOP_STATUS_ADDR, &loop_status) == 0) {
        const int64_t live_index = (int64_t)(loop_status & 0xffff) % count;
        const int64_t delta      = (live_index - reader % count + count) % count;
        if (delta <= count / 2)
            reader += delta;
    }
#endif
    *pending = st.sw_count - reader;
    if (*pending < 0)
        *pending = 0;
    return M2SDR_ERR_OK;
}

static int tx_timed_dev_board_time(struct m2sdr_dev *dev, int64_t *time_ns)
{
    uint64_t t = 0;
    int rc = m2sdr_get_time(dev, &t);
    if (rc != M2SDR_ERR_OK)
        return rc;
    *time_ns = (int64_t)t;
    return M2SDR_ERR_OK;
}

static int tx_timed_dev_gate_drops(struct m2sdr_dev *dev, uint32_t *count)
{
    return m2sdr_get_tx_underflow(dev, count);
}

static int tx_timed_dev_slot_at_risk(struct m2sdr_dev *dev)
{
    int64_t pending = 0;
    return tx_timed_dev_pending_buffers(dev, &pending) != M2SDR_ERR_OK || pending < 2;
}

static const struct m2sdr_tx_timed_ops tx_timed_dev_ops = {
    .get_buffer      = tx_timed_dev_get_buffer,
    .submit_buffer   = tx_timed_dev_submit_buffer,
    .pending_buffers = tx_timed_dev_pending_buffers,
    .board_time      = tx_timed_dev_board_time,
    .gate_drops      = tx_timed_dev_gate_drops,
    .slot_at_risk    = tx_timed_dev_slot_at_risk,
};

/* Helpers */
/*---------*/

static int64_t tx_ns(const struct m2sdr_tx_timed *t, int64_t samples)
{
    return m2sdr_samples_to_ns(samples, t->rate);
}

static void tx_next_set(struct m2sdr_tx_timed *t, int64_t time_ns)
{
    t->next_base_ns = time_ns;
    t->next_samples = 0;
    t->next_ns      = time_ns;
}

/* The time of the next sample is counted in samples from the last time given by the application.
 * Adding the duration of each write, rounded to the nanosecond, drifts: a write of 2044 samples at
 * 11.52 MSPS lasts 177430.556 ns, counted as 177431, which is +2.5 ppm. An application that stamps
 * only the first write of a burst (UHD) then had this time ahead by several microseconds per
 * second; after a few minutes the check found the stream "early" and stamped it again with that
 * time: the stream jumped by the error accumulated (more than half a millisecond). */
static void tx_next_advance(struct m2sdr_tx_timed *t, int64_t samples)
{
    t->next_samples += samples;
    t->next_ns = t->next_base_ns + tx_ns(t, t->next_samples);
}

static void tx_time_error(struct m2sdr_tx_timed *t, int64_t time_ns, unsigned samples)
{
    t->stats.time_errors++;
    t->stats.dropped_samples   += samples;
    t->stats.last_time_error_ns = time_ns;
}

/* Board time for the checks: the end of the last RX samples when an RX stream runs (no register
 * access, which costs on every check), the board time otherwise. 0: unknown. */
static int64_t tx_check_now(struct m2sdr_dev *dev)
{
    struct m2sdr_tx_timed *t = &dev->tx_timed;
    int64_t rx_end = __atomic_load_n(&t->rx_end_ns, __ATOMIC_RELAXED);
    if (rx_end != 0)
        return rx_end;
    int64_t now = 0;
    if (t->ops->board_time(dev, &now) != M2SDR_ERR_OK)
        return 0;
    return now;
}

/* Age a burst must have before the check looks at it, in samples.
 *
 * 50 ms by default: the estimate of the check needs a queue that drains at the sample rate.
 *
 * Strict timing (a terminal) cannot wait that long in two cases, where each check starts a new
 * burst and so a new wait:
 * - No on-time reference yet, after an activation. It takes two to four checks to get one, and the
 *   stream can be milliseconds off meanwhile. srsUE starts its TX stream about 100 ms before its
 *   first PRACH preamble: with 50 ms per check the first two preambles went out mistimed. 10 ms.
 * - A catch-up is due, after a write that came too late (the application stalled). The stream is
 *   late until the catch-up is done. 2.5 ms: the gate has released the first buffer by then (an
 *   application writes 1.5 to 3 ms ahead). */
static int64_t tx_check_min_burst_samples(const struct m2sdr_tx_timed *t)
{
    int64_t fraction = 20;
    if (t->strict) {
        if (t->catchup)
            fraction = 400;
        else if (!t->ref_valid)
            fraction = 100;
    }
    return t->rate / fraction;
}

/* Partial buffer */
/*----------------*/

static int tx_buf_ensure(struct m2sdr_dev *dev, unsigned timeout_ms)
{
    struct m2sdr_tx_timed *t = &dev->tx_timed;
    void *buffer = NULL;
    unsigned words = 0;

    if (t->buf)
        return M2SDR_ERR_OK;
    int rc = t->ops->get_buffer(dev, &buffer, &words, timeout_ms);
    if (rc == M2SDR_ERR_UNDERFLOW && !t->burst_valid) {
        /* Between two bursts (discontinuous TX, e.g. TDD), the ring runs dry: nothing to send, the
         * DMA reader airs the cleared buffers. The fill resumed ahead of the reader, and the burst
         * that starts is stamped, the gate holds it until its time: not an underflow. */
        rc = t->ops->get_buffer(dev, &buffer, &words, timeout_ms);
    }
    if (rc == M2SDR_ERR_UNDERFLOW) {
        /* The next write is stamped again (with the stream's own time when it has none). */
        t->stats.underflows++;
        t->burst_valid = 0;
        return rc;
    }
    if (rc != M2SDR_ERR_OK)
        return rc;
    t->buf          = (uint8_t *)buffer;
    t->buf_free     = words / t->channels;
    t->buf_off      = 0;
    t->buf_has_time = 0;
    t->buf_time_ns  = 0;
    if (t->buf_free > t->mtu)
        t->buf_free = t->mtu;
    return M2SDR_ERR_OK;
}

/* Submit the partial buffer: when full, or with force (burst boundaries; zero tail). */
static int tx_buf_submit(struct m2sdr_dev *dev, int force)
{
    struct m2sdr_tx_timed *t = &dev->tx_timed;
    struct m2sdr_metadata meta;

    if (!t->buf || t->buf_off == 0)
        return M2SDR_ERR_OK;
    if (!force && t->buf_free != 0)
        return M2SDR_ERR_OK;

    /* The DMA ring is fixed-size: a partial buffer still airs whole, zeros in the tail. */
    if (t->buf_free)
        memset(t->buf + (size_t)t->buf_off * t->sample_bytes, 0, (size_t)t->buf_free * t->sample_bytes);

    memset(&meta, 0, sizeof(meta));
    if (t->buf_has_time) {
        /* The times of the application are on the RX sample grid; the gate compares with the
         * board time. */
        const int64_t stamp = t->buf_time_ns + __atomic_load_n(&t->rx_offset_ns, __ATOMIC_RELAXED);
        meta.flags     = M2SDR_META_FLAG_HAS_TIME;
        meta.timestamp = stamp > 0 ? (uint64_t)stamp : 0;
        t->stamp_doubt = !t->strict && t->ops->slot_at_risk(dev);
    }
    int rc = t->ops->submit_buffer(dev, t->buf, (t->buf_off + t->buf_free) * t->channels, &meta);
    t->buf      = NULL;
    t->buf_free = 0;
    t->buf_off  = 0;
    t->buf_has_time = 0;
    if (rc != M2SDR_ERR_OK)
        t->burst_valid = 0;
    return rc;
}

/* Stamp of the buffer holding the first sample of a burst. */
static void tx_buf_mark_time(struct m2sdr_tx_timed *t, int64_t time_ns)
{
    if (!t->buf || t->buf_has_time)
        return;
    t->buf_has_time = 1;
    t->buf_time_ns  = time_ns - tx_ns(t, t->buf_off);
}

static int tx_buf_zeros(struct m2sdr_dev *dev, unsigned n, unsigned timeout_ms)
{
    struct m2sdr_tx_timed *t = &dev->tx_timed;
    while (n > 0) {
        int rc = tx_buf_ensure(dev, timeout_ms);
        if (rc != M2SDR_ERR_OK)
            return rc;
        unsigned k = n < t->buf_free ? n : t->buf_free;
        memset(t->buf + (size_t)t->buf_off * t->sample_bytes, 0, (size_t)k * t->sample_bytes);
        t->buf_free -= k;
        t->buf_off  += k;
        n -= k;
        rc = tx_buf_submit(dev, 0);
        if (rc != M2SDR_ERR_OK)
            return rc;
    }
    return M2SDR_ERR_OK;
}

/* Append n samples from sample 'offset' of the call. hold_last: keep the last buffer (the caller
 * submits it). Returns the samples appended, or an error when none was. */
static int tx_buf_samples(struct m2sdr_dev *dev, m2sdr_tx_fill_fn fill, void *ctx,
                          unsigned offset, unsigned n, int hold_last, unsigned timeout_ms)
{
    struct m2sdr_tx_timed *t = &dev->tx_timed;
    unsigned done = 0;
    while (n > 0) {
        int rc = tx_buf_ensure(dev, timeout_ms);
        if (rc != M2SDR_ERR_OK)
            return done ? (int)done : rc;
        unsigned k = n < t->buf_free ? n : t->buf_free;
        fill(ctx, t->buf + (size_t)t->buf_off * t->sample_bytes, offset + done, k);
        t->buf_free -= k;
        t->buf_off  += k;
        done += k;
        n    -= k;
        if (!(hold_last && n == 0)) {
            rc = tx_buf_submit(dev, 0);
            if (rc != M2SDR_ERR_OK)
                return done ? (int)done : rc;
        }
    }
    return (int)done;
}

/* Check */
/*-------*/

/* A continuing burst goes out at the pace of the DMA reader, whatever its time: check that its
 * next sample still airs at its time. It airs after what is queued: the buffers of the ring not
 * read yet and the TX FIFO of the gateware. Late (e.g. the stream fell behind while the application
 * waited for its first RX samples): drop samples until it is back on time. Early: stamp the next
 * buffer again, the gate then holds it.
 *
 * Returns 1 when the n samples of the write are to be dropped. */
static int tx_check(struct m2sdr_dev *dev, unsigned n)
{
    struct m2sdr_tx_timed *t = &dev->tx_timed;
    int64_t pending = 0;
    const int64_t now_ns = tx_check_now(dev);

    if (now_ns == 0 || t->ops->pending_buffers(dev, &pending) != M2SDR_ERR_OK)
        return 0;
    t->stats.checks++;

    const int64_t fifo_samples = M2SDR_TX_TIMED_FIFO_BYTES / t->sample_bytes;
    const int64_t queued       = pending * t->mtu + (pending > 0 ? fifo_samples : 0) + t->buf_off;
    const int64_t queued_ns    = tx_ns(t, queued);
    const int64_t air_next_ns  = now_ns + queued_ns;
    const int64_t intended_ns  = t->next_ns - t->gate_error_ns;
    const int64_t estimate_ns  = intended_ns - air_next_ns;

    /* Did the gate hold the stamp of this burst? When the stamped buffer reaches the gate after its
     * time (the host was late between the write and the DMA), the gate airs zeros in its place and
     * the samples behind it, not stamped, all air late by the same amount, for good. Only the first
     * buffer of a burst is stamped, so a drop counted since the last look says exactly that. The
     * estimate does not: within its tolerance nothing corrected it, and a reference taken on such a
     * burst made its lateness the "on time". Measured on a 5G base station: the downlink 355 us late
     * for a whole session; the terminals follow it, and their preambles are then not detected. */
    int missed = 0;
    if (!t->strict && t->stamp_unchecked) {
        uint32_t drops = 0;
        if (t->burst_samples - queued < 2 * (int64_t)t->mtu)
            return 0; /* The stamped buffer has not been through the gate yet. */
        if (t->ops->gate_drops(dev, &drops) == M2SDR_ERR_OK) {
            missed        = drops != t->gate_drops;
            t->gate_drops = drops;
        }
        if (missed) {
            t->stamp_unchecked = 0;
            t->stats.missed_stamps++;
        } else if (pending > 0 && !t->catchup) {
            /* Not dropped: this reading is the bias of an on-time stream, the reference. It is
             * negative (the estimate counts the queue as airing at once) and moves by up to a buffer
             * from one stamp to the next (phase between the TX and RX buffers). Anything else is a
             * stamp that never reached the gate: written in a slot of the ring that the reader had
             * just passed, the ring being nearly empty. The gate sees no stamp, drops nothing, and
             * the stream airs early (measured: 743 us). Stamp again, the gate tells; the same
             * reading twice is the bias. (With an empty ring the reading means nothing: wait.)
             * A stamp written that close to the reader is not trusted on one plausible reading:
             * measured, 203 us early taken as the reference, for seconds. */
            const int64_t buffer_ns = tx_ns(t, t->mtu);
            const int plausible = t->ref_valid ? llabs(estimate_ns - t->ref_ns) <= buffer_ns :
                                  !t->stamp_doubt && estimate_ns <= 0 &&
                                  estimate_ns > -M2SDR_TX_TIMED_PLAUSIBLE_BIAS_NS;
            const int repeated  = t->held_valid && llabs(estimate_ns - t->held_ns) <= buffer_ns;
            t->stamp_unchecked = 0;
            t->held_valid      = 1;
            t->held_ns         = estimate_ns;
            if (!plausible && !repeated) {
                t->burst_valid     = 0;
                t->restamp_on_time = 1;
                t->stats.restamps++;
                return 0;
            }
            t->ref_valid = 1;
            t->ref_ns    = estimate_ns;
        }
    }

    /* The on-time reference is the bias of the estimate. With strict timing it is measured only
     * when the stream is known to be exactly on time: after a stamp that the gate held, i.e. an
     * early one. A stream that started late (its first stamped buffer reached the gate after its
     * time and was dropped, the samples behind it airing late) would otherwise make its lateness
     * the reference for good. So, after an activation: drop samples until the stream is clearly
     * early, stamp the next buffer (held by the gate to its exact time), and take the reference at
     * the next checks. */
    if (t->strict && !t->ref_valid) {
        if (t->ref_pending) {
            /* The bias is negative (the estimate counts the queue as airing at once) and small;
             * anything else means the stamp was not held as expected: calibrate again. The
             * reference is the median of several readings: one reading has the noise of the
             * estimate (the end of the last RX buffer read stands for the board time, and the RX
             * buffers are delivered in batches of dma_buffer_per_irq), and a reference taken on an
             * outlier left a stream that was on time reading over 100 us late for the whole
             * activation: measured with an interrupt every 4 buffers, about 30 catch-ups a second,
             * each dropping uplink. The stream stays on time meanwhile (the gate held the stamp). */
            if (estimate_ns <= 0 && estimate_ns > -2000000) {
                t->ref_samples[t->ref_nsamples++] = estimate_ns;
                if (t->ref_nsamples >= M2SDR_TX_TIMED_REF_SAMPLES) {
                    int64_t s[M2SDR_TX_TIMED_REF_SAMPLES];
                    const int m = M2SDR_TX_TIMED_REF_SAMPLES;
                    memcpy(s, t->ref_samples, sizeof(s));
                    for (int i = 1; i < m; i++)
                        for (int j = i; j > 0 && s[j - 1] > s[j]; j--) {
                            int64_t x = s[j]; s[j] = s[j - 1]; s[j - 1] = x;
                        }
                    t->ref_pending  = 0;
                    t->ref_nsamples = 0;
                    t->ref_valid    = 1;
                    t->ref_ns       = (s[m / 2 - 1] + s[m / 2]) / 2;
                }
            } else {
                t->ref_pending  = 0;
                t->ref_nsamples = 0;
            }
        } else if (estimate_ns < M2SDR_TX_TIMED_CALIB_EARLY_NS) {
            /* Not clearly early yet: drop (the dropped samples belong to the burst, the next write
             * still continues it: no new stamp, no wait for a new burst to age before the next
             * check). */
            t->check_count = M2SDR_TX_TIMED_CHECK_PERIOD - 1; /* check again at the next write */
            t->stats.last_drift_ns = estimate_ns;
            return 1;
        } else {
            t->ref_pending     = 1;
            t->ref_nsamples    = 0;
            t->burst_valid     = 0;
            t->restamp_on_time = 1;
            t->stats.restamps++;
        }
    }

    /* Without a reference yet (far off, e.g. at start-up), the estimate itself. */
    const int64_t drift_ns = estimate_ns - (t->ref_valid ? t->ref_ns : 0);
    t->stats.last_drift_ns = drift_ns;
    int late  = missed || drift_ns < -M2SDR_TX_TIMED_LATE_TOLERANCE_NS;
    int early = drift_ns >  M2SDR_TX_TIMED_EARLY_TOLERANCE_NS;
    if (t->strict && !t->catchup && t->ref_valid) {
        t->late_checks  = (drift_ns < -M2SDR_TX_TIMED_STRICT_TOLERANCE_NS) ? t->late_checks + 1 : 0;
        t->early_checks = (drift_ns >  M2SDR_TX_TIMED_STRICT_TOLERANCE_NS) ? t->early_checks + 1 : 0;
        late  = late  || t->late_checks  >= M2SDR_TX_TIMED_STRICT_CHECKS;
        early = early || t->early_checks >= M2SDR_TX_TIMED_STRICT_CHECKS;
    }
    /* Without a reference, the estimate reads an on-time stream late: 0 is early enough, and going
     * further would drain the ring. */
    const int64_t caught_up_ns = (t->strict || t->ref_valid) ? M2SDR_TX_TIMED_CATCHUP_EARLY_NS : 0;
    if (late || (t->catchup && drift_ns < caught_up_ns)) {
        /* The dropped samples belong to the burst: the next write still continues it, so the
         * catch-up goes on at every write (a new stamp would restart the 50 ms ageing of the burst
         * before each check, and a 15 ms catch-up would take about a second). */
        if (!t->catchup)
            t->stats.catchups++;
        t->late_checks  = 0;
        t->early_checks = 0;
        t->catchup      = 1;
        t->check_count  = M2SDR_TX_TIMED_CHECK_PERIOD - 1; /* check again at the next write */
        return 1;
    }
    if (t->catchup) {
        /* Caught up (slightly early): stamp the next buffer. */
        t->catchup         = 0;
        t->burst_valid     = 0;
        t->restamp_on_time = 1;
        t->stats.restamps++;
    }
    /* With an empty ring the estimate leaves the TX FIFO out and reads early by its size, whatever
     * the stream does: a base station then stamped its stream again at every check, for as long as
     * the ring stayed empty. No correction on that reading. */
    if (early && (pending > 0 || t->strict)) {
        t->early_checks    = 0;
        t->burst_valid     = 0;
        t->restamp_on_time = 1; /* early: the gate holds the stamp */
        t->stats.restamps++;
    }
    (void)n;
    return 0;
}

/* Write */
/*-------*/

/* One write of at most one buffer of samples. */
static int tx_write_one(struct m2sdr_dev *dev, m2sdr_tx_fill_fn fill, void *ctx, unsigned offset,
                        unsigned n, int has_time, int64_t time_ns, int end_burst, unsigned timeout_ms)
{
    struct m2sdr_tx_timed *t = &dev->tx_timed;
    unsigned skip = 0; /* First samples of a write that overlaps the previous one, not sent. */

    /* After the first timed write, the stream keeps its own time. When the continuity is broken
     * (TX underflow, or a write that does not follow the previous one), the next buffer is stamped
     * again with that time; if that time is already too close to be met, the samples are dropped
     * here, as a radio drops late packets, until the stream is back on time. Without this, after
     * an underflow the samples went out late by the duration of the gap, for the rest of the
     * stream. */
    if (n > 0) {
        /* Untimed writes only: checking the timed ones too (the first write of each subframe of
         * srsUE) lost the uplink of a 5G FDD terminal in 3 of 4 sessions instead of 1 of 4. */
        if (has_time) {
            t->next_valid = 1;
        } else if (t->next_valid && t->burst_valid &&
                   t->burst_samples > tx_check_min_burst_samples(t) &&
                   (++t->check_count % M2SDR_TX_TIMED_CHECK_PERIOD) == 0) {
            /* Only for a burst that has been streaming for a while: in a short burst (a terminal)
             * the gate holds the first buffer and the queue does not drain at the sample rate, so
             * the estimate would not hold. */
            if (tx_check(dev, n)) {
                tx_time_error(t, t->next_ns, n);
                tx_next_advance(t, n);
                t->burst_samples += n;
                return (int)n;
            }
        }
        if (!has_time && t->next_valid && !t->burst_valid) {
            has_time = 1;
            time_ns  = t->next_ns;
        }
        if (has_time) {
            int continues = 0;
            if (t->burst_valid) {
                const int64_t expected_ns = t->burst_time_ns + tx_ns(t, t->burst_samples);
                const int64_t tol_ns      = tx_ns(t, 2);
                continues = time_ns >= expected_ns - tol_ns && time_ns <= expected_ns + tol_ns;
            }
            if (!continues) {
                const int64_t now_ns = tx_check_now(dev);
                /* now_ns is the end of the last RX buffer the host read; an application pipelines
                 * its TX behind it (srsUE: rx time + 3 ms, written by the worker of a slot read
                 * ~2.5 slots earlier, so ~0.5 ms ahead of it). A new burst starts on an empty
                 * ring: two buffers of lead let the gate get it. */
                const int64_t min_lead_ns = tx_ns(t, 2 * (int64_t)t->mtu);
                int too_late = now_ns != 0 && time_ns < now_ns + min_lead_ns;
                /* A base station (no strict timing) has nothing that corrects a burst that starts a
                 * fraction of a buffer late, and the gate turns a late start into exactly that: it
                 * airs zeros in place of the stamped buffer from the moment it arrives, so all the
                 * samples behind it are late by the same amount, for good. Its terminals follow the
                 * downlink, and their uplink then misses its receive windows. now_ns lags the board
                 * time by the delivery of the RX buffers (0.6 to 1 ms measured at 11.52 MSPS): a
                 * lead of two buffers against it can already be late. When the call is close, read
                 * the board time: one register access, at a burst start only. */
                const int64_t rx_end = __atomic_load_n(&t->rx_end_ns, __ATOMIC_RELAXED);
                if (!too_late && !t->strict && rx_end != 0 && time_ns < now_ns + 3 * min_lead_ns) {
                    int64_t board_ns = 0;
                    if (t->ops->board_time(dev, &board_ns) == M2SDR_ERR_OK)
                        too_late = time_ns < board_ns - __atomic_load_n(&t->rx_offset_ns, __ATOMIC_RELAXED) + min_lead_ns;
                }
                if (too_late) {
                    t->burst_valid = 0;
                    tx_next_set(t, time_ns);
                    tx_next_advance(t, n);
                    tx_time_error(t, time_ns, n);
                    return (int)n;
                }
            }
        }
    }

    if (n == 0) {
        if (end_burst) {
            /* The next timed write starts a burst. */
            t->burst_valid = 0;
            return tx_buf_submit(dev, 1);
        }
        return 0;
    }

    if (has_time) {
        /* The gate drops a buffer that reaches it after its time, without any tolerance. In a
         * continuous stream (srsRAN: one timed write per subframe) a buffer reaches the gate when
         * the previous one ends, a few clock cycles after its own time: stamped, it would be
         * dropped. Only the first buffer of a burst is stamped; a timed write that starts where
         * the previous one ended continues the burst, and its samples follow without a stamp. */
        int continues = 0;
        int64_t gap_ns = 0;
        if (t->burst_valid) {
            const int64_t expected_ns = t->burst_time_ns + tx_ns(t, t->burst_samples);
            const int64_t tol_ns      = tx_ns(t, 2);
            gap_ns    = time_ns - expected_ns;
            continues = gap_ns >= -tol_ns && gap_ns <= tol_ns;
        }
        /* A timed write that starts before the end of the previous one, by up to one buffer, in
         * the same burst: srsUE moves its next subframe earlier by each change of its timing
         * advance (a few to a few tens of samples). Stamped, the partial buffer would carry a time
         * a few samples in the past: the gate drops it as late, and the burst loses a buffer and
         * its timing (measured on a cabled link: the uplink then aired 4 buffers late, beyond what
         * the base station tracks, and the terminal lost its connection). The new samples
         * overwrite the end of the previous write instead, as on a radio that keeps its time: the
         * current buffer is rewound by the overlap and, for an overlap longer than what it holds,
         * the first samples of the write are skipped (their air time is in buffers already
         * submitted). */
        if (!continues && t->burst_valid && gap_ns < 0) {
            const int64_t overlap = m2sdr_ns_to_samples(-gap_ns, t->rate);
            if (overlap <= (int64_t)t->mtu) {
                unsigned rewind = 0;
                if (t->buf) {
                    rewind = (unsigned)overlap < t->buf_off ? (unsigned)overlap : t->buf_off;
                    t->buf_off  -= rewind;
                    t->buf_free += rewind;
                }
                t->burst_samples -= rewind;
                skip = (unsigned)overlap - rewind;
                if (skip > n)
                    skip = n;
                continues = 1;
            }
        }
        /* A timed write after a gap, in the same burst (srsUE: timed writes without END_BURST):
         * the samples of the partial buffer already went with the previous write, and that buffer
         * already has its stamp. Appended, the new samples would go out early by the gap. A gap
         * that ends within the current buffer is filled with zeros, the burst goes on; a longer one
         * ends the buffer (zero tail) and the new samples start a new stamped buffer. */
        if (!continues && t->burst_valid && gap_ns > 0 && t->buf && t->buf_off > 0) {
            const int64_t gap = (int64_t)(((__int128)gap_ns * t->rate + 999999999) / 1000000000); /* ceil */
            if (gap < (int64_t)t->buf_free) {
                int rc = tx_buf_zeros(dev, (unsigned)gap, timeout_ms);
                if (rc != M2SDR_ERR_OK)
                    return rc;
                t->burst_samples += gap;
                continues = 1;
            } else {
                int rc = tx_buf_submit(dev, 1);
                if (rc != M2SDR_ERR_OK)
                    return rc;
            }
        }
        int rc = tx_buf_ensure(dev, timeout_ms);
        if (rc != M2SDR_ERR_OK)
            return rc;
        if (!continues) {
            /* A new burst within a running activation (after an underflow, a write dropped as too
             * late, an end of burst) can start late by less than the drift tolerance: then nothing
             * would correct it, and a terminal that transmits even a fraction of a millisecond late
             * is not decoded at all. Catch up to slightly early once and stamp again, whatever the
             * estimate (a few hundred microseconds of samples at most). Not for the re-stamps of
             * the check itself, which are on time or early. */
            if (t->strict && t->ref_valid && !t->restamp_on_time) {
                if (!t->catchup)
                    t->stats.catchups++;
                t->catchup = 1;
            }
            t->restamp_on_time = 0;
            t->stamp_unchecked = 1;
            tx_buf_mark_time(t, time_ns);
            /* Keep the on-time reference: a burst that starts late (e.g. the application ends and
             * restarts its burst while the ring still holds earlier samples) is caught up by
             * dropping samples, and a reference measured during that catch-up (accepted up to 2 ms
             * off) would make the remaining lateness the new "on time". */
            t->burst_valid   = 1;
            t->burst_time_ns = time_ns;
            t->burst_samples = 0;
        }
    }

    int ret = tx_buf_samples(dev, fill, ctx, offset + skip, n - skip, end_burst, timeout_ms);
    if (ret < 0)
        return ret;

    /* The skipped samples of an overlapping write are consumed too. */
    const unsigned accepted = (unsigned)ret + skip;
    if (t->burst_valid)
        t->burst_samples += ret;
    if (t->next_valid) {
        /* A time given by the application is a new origin; the stream's own time (a buffer
         * stamped here) is not: the count goes on from the last one. */
        if (has_time && time_ns != t->next_ns)
            tx_next_set(t, time_ns);
        tx_next_advance(t, accepted);
    }
    /* End of burst: submit the tail now (zeros in the rest of the buffer); the next timed write
     * starts a burst. */
    if (end_burst && accepted == n) {
        t->burst_valid = 0;
        int rc = tx_buf_submit(dev, 1);
        if (rc != M2SDR_ERR_OK && accepted == 0)
            return rc;
    }
    return (int)accepted;
}

/* API */
/*-----*/

void m2sdr_tx_timed_params_init(struct m2sdr_tx_timed_params *params)
{
    if (!params)
        return;
    memset(params, 0, sizeof(*params));
    params->channels = 1;
}

void m2sdr_tx_timed_reset(struct m2sdr_dev *dev)
{
    struct m2sdr_tx_timed *t = &dev->tx_timed;
    t->buf = NULL;
    t->buf_free = t->buf_off = 0;
    t->buf_has_time = 0;
    t->next_valid = 0;
    t->burst_valid = 0;
    t->check_count = 0;
    /* The on-time reference holds for a whole activation; measured again after a new one. */
    t->ref_valid = 0;
    t->ref_ns = 0;
    t->catchup = 0;
    t->late_checks = t->early_checks = 0;
    t->restamp_on_time = 0;
    t->stamp_unchecked = 0;
    t->held_valid = 0;
    t->stamp_doubt = 0;
    t->ref_pending = 0;
    t->ref_nsamples = 0;
    t->started = 0;
}

int m2sdr_tx_timed_start_ops(struct m2sdr_dev *dev, const struct m2sdr_tx_timed_params *params,
                             const struct m2sdr_tx_timed_ops *ops, unsigned word_bytes, unsigned mtu_words)
{
    struct m2sdr_tx_timed *t;

    if (!dev || !params || !ops)
        return M2SDR_ERR_INVAL;
    if (params->sample_rate <= 0 || params->sample_rate > 1000000000 ||
        params->channels < 1 || params->channels > 2 || word_bytes == 0 ||
        mtu_words < params->channels)
        return M2SDR_ERR_RANGE;
    t = &dev->tx_timed;
    m2sdr_tx_timed_reset(dev);
    memset(&t->stats, 0, sizeof(t->stats));
    t->ops           = ops;
    t->rate          = params->sample_rate;
    t->channels      = params->channels;
    t->strict        = params->strict ? 1 : 0;
    t->gate_error_ns = params->gate_offset_error_ns;
    t->word_bytes    = word_bytes;
    t->sample_bytes  = word_bytes * params->channels;
    t->mtu           = mtu_words / params->channels;
    t->gate_drops    = 0;
    (void)t->ops->gate_drops(dev, &t->gate_drops);
    t->started       = 1;
    return M2SDR_ERR_OK;
}

int m2sdr_tx_timed_start(struct m2sdr_dev *dev, const struct m2sdr_tx_timed_params *params)
{
    if (!dev || !params)
        return M2SDR_ERR_INVAL;
    if (!dev->tx_configured)
        return M2SDR_ERR_STATE;
    if (dev->transport == M2SDR_TRANSPORT_LITEETH || !dev->tx_header_enable ||
        (dev->transport == M2SDR_TRANSPORT_LITEPCIE && !dev->zero_copy))
        return M2SDR_ERR_UNSUPPORTED;
    const size_t word_bytes = m2sdr_format_size(dev->tx_format);
    struct m2sdr_stream_info info;
    int rc = m2sdr_stream_get_info(dev, M2SDR_TX, &info);
    if (rc != M2SDR_ERR_OK)
        return rc;
    if (word_bytes == 0 || info.buffer_bytes == 0)
        return M2SDR_ERR_UNSUPPORTED;
    /* A restart within an activation sends the partial buffer (its ring slot is taken). */
    if (dev->tx_timed.started && dev->tx_timed.buf)
        (void)tx_buf_submit(dev, 1);
    return m2sdr_tx_timed_start_ops(dev, params, &tx_timed_dev_ops, (unsigned)word_bytes,
                                    (unsigned)(info.buffer_bytes / word_bytes));
}

int m2sdr_tx_timed_write_fn(struct m2sdr_dev *dev, m2sdr_tx_fill_fn fill, void *ctx,
                            unsigned num_samples, const struct m2sdr_metadata *meta,
                            unsigned timeout_ms)
{
    if (!dev || (!fill && num_samples))
        return M2SDR_ERR_INVAL;
    struct m2sdr_tx_timed *t = &dev->tx_timed;
    if (!t->started)
        return M2SDR_ERR_STATE;

    const int has_time  = meta && (meta->flags & M2SDR_META_FLAG_HAS_TIME);
    const int end_burst = meta && (meta->flags & M2SDR_META_FLAG_END_BURST);
    const int64_t time_ns = has_time ? (int64_t)meta->timestamp : 0;
    unsigned done = 0;

    t->stats.writes++;
    if (num_samples == 0)
        return tx_write_one(dev, fill, ctx, 0, 0, 0, 0, end_burst, timeout_ms);

    /* One buffer of samples at a time, the time with the first one only (the next ones continue
     * it, as the writes of an application that stamps the first write of each block). */
    while (done < num_samples) {
        unsigned n = num_samples - done;
        if (n > t->mtu)
            n = t->mtu;
        const int last = (done + n == num_samples);
        int rc = tx_write_one(dev, fill, ctx, done, n, has_time && done == 0, has_time ? time_ns : 0,
                              last && end_burst, timeout_ms);
        if (rc < 0)
            return done ? (int)done : rc;
        done += (unsigned)rc;
        if ((unsigned)rc < n)
            break;
    }
    return (int)done;
}

struct tx_timed_copy_ctx {
    const uint8_t *src;
    unsigned sample_bytes;
};

static void tx_timed_copy(void *ctx, void *dst, unsigned offset, unsigned count)
{
    const struct tx_timed_copy_ctx *c = (const struct tx_timed_copy_ctx *)ctx;
    memcpy(dst, c->src + (size_t)offset * c->sample_bytes, (size_t)count * c->sample_bytes);
}

int m2sdr_tx_timed_write(struct m2sdr_dev *dev, const void *samples, unsigned num_samples,
                         const struct m2sdr_metadata *meta, unsigned timeout_ms)
{
    if (!dev || (!samples && num_samples))
        return M2SDR_ERR_INVAL;
    struct tx_timed_copy_ctx c = { (const uint8_t *)samples, dev->tx_timed.sample_bytes };
    return m2sdr_tx_timed_write_fn(dev, tx_timed_copy, &c, num_samples, meta, timeout_ms);
}

void m2sdr_tx_timed_set_rx_time(struct m2sdr_dev *dev, int64_t rx_end_ns, int64_t grid_offset_ns)
{
    if (!dev)
        return;
    __atomic_store_n(&dev->tx_timed.rx_offset_ns, grid_offset_ns, __ATOMIC_RELAXED);
    __atomic_store_n(&dev->tx_timed.rx_end_ns, rx_end_ns, __ATOMIC_RELAXED);
}

int m2sdr_tx_timed_get_stats(struct m2sdr_dev *dev, struct m2sdr_tx_timed_stats *stats)
{
    if (!dev || !stats)
        return M2SDR_ERR_INVAL;
    *stats = dev->tx_timed.stats;
    stats->ref_valid = dev->tx_timed.ref_valid;
    stats->ref_ns    = dev->tx_timed.ref_ns;
    return M2SDR_ERR_OK;
}
