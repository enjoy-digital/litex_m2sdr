/* SPDX-License-Identifier: BSD-2-Clause
 *
 * M2SDR Board Utility.
 *
 * This file is part of LiteX-M2SDR.
 *
 * Copyright (c) 2024-2026 Enjoy-Digital <enjoy-digital.fr>
 *
 */

#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <stdarg.h>
#include <inttypes.h>
#include <unistd.h>
#include <fcntl.h>
#include <signal.h>
#include <time.h>
#include <math.h>
#include <stdint.h>
#include <stdbool.h>
#include <errno.h>
#include <getopt.h>
#include <limits.h>

#include "ad9361/util.h"
#include "ad9361/ad9361.h"

#include "liblitepcie.h"
#include "libm2sdr.h"
#include "m2sdr.h"
#include "m2sdr_cli.h"

#include "m2sdr_config.h"

#if defined(__GNUC__) || defined(__clang__)
#define likely(x)   __builtin_expect(!!(x), 1)
#define unlikely(x) __builtin_expect(!!(x), 0)
#else
#define likely(x)   (x)
#define unlikely(x) (x)
#endif

/* Parameters */
/*------------*/

#define DMA_CHECK_DATA   /* Enable Data Check when defined */
#define DMA_RANDOM_DATA  /* Enable Random Data when defined */

#define FLASH_WRITE      /* Enable Flash Write when defined */

/* Variables */
/*-----------*/

static struct m2sdr_cli_device g_cli_dev;

sig_atomic_t keep_running = 1;
static bool g_force_flash_write = false;

void intHandler(int dummy) {
    keep_running = 0;
}

static bool confirm_flash_write(void)
{
    char buf[8];
    fprintf(stderr, "WARNING: flash_write can overwrite the FPGA image.\n");
    fprintf(stderr, "Type 'YES' to continue: ");
    if (!fgets(buf, sizeof(buf), stdin))
        return false;
    return (strncmp(buf, "YES", 3) == 0);
}

/* Connection Functions */
/*----------------------*/

static struct m2sdr_dev *g_dev = NULL;

static void m2sdr_print_open_error(const char *device_id, int rc)
{
    fprintf(stderr, "Could not init driver for %s: %s\n",
        device_id ? device_id : "(default)",
        m2sdr_strerror(rc));
}

static struct m2sdr_dev *m2sdr_open_dev(void) {
    int rc;

    if (g_dev)
        return g_dev;
    if (!m2sdr_cli_finalize_device(&g_cli_dev)) {
        exit(1);
    }
    rc = m2sdr_open(&g_dev, m2sdr_cli_device_id(&g_cli_dev));
    if (rc != 0) {
        m2sdr_print_open_error(m2sdr_cli_device_id(&g_cli_dev), rc);
        exit(1);
    }
    return g_dev;
}

static void m2sdr_close_dev(struct m2sdr_dev *dev) {
    (void)dev;
    if (g_dev) {
        m2sdr_close(g_dev);
        g_dev = NULL;
    }
}

static uint32_t m2sdr_read32(struct m2sdr_dev *dev, uint32_t addr)
{
    uint32_t val = 0;
    if (m2sdr_reg_read(dev, addr, &val) != 0) {
        fprintf(stderr, "CSR read failed @0x%08x\n", addr);
        exit(1);
    }
    return val;
}

static void m2sdr_write32(struct m2sdr_dev *dev, uint32_t addr, uint32_t val)
{
    if (m2sdr_reg_write(dev, addr, val) != 0) {
        fprintf(stderr, "CSR write failed @0x%08x\n", addr);
        exit(1);
    }
}

static const char *ptp_yes_no(bool value)
{
    return value ? "Yes" : "No";
}

static const char *ptp_state_name(uint8_t state)
{
    switch (state) {
    case 0: return "manual";
    case 1: return "acquire";
    case 2: return "locked";
    case 3: return "holdover";
    default: return "unknown";
    }
}

static void ptp_format_ipv4(char *buf, size_t len, uint32_t ip)
{
    snprintf(buf, len, "%" PRIu32 ".%" PRIu32 ".%" PRIu32 ".%" PRIu32,
        (ip >> 24) & 0xffu,
        (ip >> 16) & 0xffu,
        (ip >>  8) & 0xffu,
        (ip >>  0) & 0xffu);
}

static void ptp_format_port_identity(char *buf, size_t len, const struct m2sdr_ptp_port_identity *port)
{
    if (!port || ((port->clock_id == 0) && (port->port_number == 0))) {
        snprintf(buf, len, "n/a");
        return;
    }

    snprintf(buf, len, "%016" PRIx64 ":%u",
        port->clock_id,
        (unsigned)port->port_number);
}

static bool parse_u32_named_arg(const char *name, const char *arg, uint32_t *value)
{
    if (m2sdr_cli_parse_u32(arg, value) == 0)
        return true;
    fprintf(stderr, "Invalid %s '%s'\n", name, arg ? arg : "");
    return false;
}

static bool parse_u8_named_arg(const char *name, const char *arg, uint8_t *value)
{
    if (m2sdr_cli_parse_u8(arg, value) == 0)
        return true;
    fprintf(stderr, "Invalid %s '%s'\n", name, arg ? arg : "");
    return false;
}

static bool parse_u16_named_arg(const char *name, const char *arg, uint16_t *value)
{
    if (m2sdr_cli_parse_u16(arg, value) == 0)
        return true;
    fprintf(stderr, "Invalid %s '%s'\n", name, arg ? arg : "");
    return false;
}

static bool parse_int_range_named_arg(const char *name,
                                      const char *arg,
                                      int min,
                                      int max,
                                      int *value)
{
    if (m2sdr_cli_parse_int_range(arg, min, max, value) == 0)
        return true;
    fprintf(stderr, "Invalid %s '%s'\n", name, arg ? arg : "");
    return false;
}

static bool parse_uint_range_named_arg(const char *name,
                                       const char *arg,
                                       unsigned min,
                                       unsigned max,
                                       unsigned *value)
{
    if (m2sdr_cli_parse_uint_range(arg, min, max, value) == 0)
        return true;
    fprintf(stderr, "Invalid %s '%s'\n", name, arg ? arg : "");
    return false;
}

static bool have_args(int optind, int argc, int needed)
{
    return (needed >= 0) && (optind <= argc) && ((argc - optind) >= needed);
}

static bool parse_next_u32_arg(const char *name, char **argv, int *optind, uint32_t *value)
{
    return parse_u32_named_arg(name, argv[(*optind)++], value);
}

static bool parse_next_u8_arg(const char *name, char **argv, int *optind, uint8_t *value)
{
    return parse_u8_named_arg(name, argv[(*optind)++], value);
}

static bool parse_next_u16_arg(const char *name, char **argv, int *optind, uint16_t *value)
{
    return parse_u16_named_arg(name, argv[(*optind)++], value);
}

static bool ptp_field_is(const char *field, const char *name, const char *alias)
{
    return field && (
        (strcmp(field, name) == 0) ||
        (alias && (strcmp(field, alias) == 0)));
}

static void ptp_fail_and_close(struct m2sdr_dev *conn, const char *fmt, ...)
{
    va_list args;

    va_start(args, fmt);
    vfprintf(stderr, fmt, args);
    va_end(args);

    m2sdr_close_dev(conn);
    exit(1);
}

static double monotonic_seconds(void)
{
    struct timespec ts;

    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0)
        return 0.0;
    return (double)ts.tv_sec + ((double)ts.tv_nsec / 1e9);
}

static void format_capacity(char *buf, size_t len, uint64_t sectors, uint32_t sector_size)
{
    static const char *units[] = {"B", "KiB", "MiB", "GiB", "TiB", "PiB"};
    double bytes = (double)sectors * (double)sector_size;
    unsigned unit = 0;

    if (!buf || len == 0)
        return;

    while (bytes >= 1024.0 && unit + 1 < sizeof(units) / sizeof(units[0])) {
        bytes /= 1024.0;
        unit++;
    }

    snprintf(buf, len, "%.2f %s", bytes, units[unit]);
}

static void sleep_seconds(double seconds)
{
    struct timespec req;
    struct timespec rem;

    if (seconds <= 0.0)
        return;

    req.tv_sec  = (time_t)seconds;
    req.tv_nsec = (long)((seconds - (double)req.tv_sec) * 1e9);
    if (req.tv_nsec < 0)
        req.tv_nsec = 0;

    while ((nanosleep(&req, &rem) != 0) && (errno == EINTR) && keep_running)
        req = rem;
}

static void ptp_print_status_summary(const struct m2sdr_ptp_status *status)
{
    char master_ip[32];
    char master_port[48];

    ptp_format_ipv4(master_ip, sizeof(master_ip), status->master_ip);
    ptp_format_port_identity(master_port, sizeof(master_port), &status->master_port);

    printf("  PTP Locked     : %s\n", ptp_yes_no(status->ptp_locked));
    printf("  Time Locked    : %s\n", ptp_yes_no(status->time_locked));
    printf("  Time Owner     : %s\n", status->active ? "PTP" : "Host/Free-run");
    printf("  Holdover       : %s\n", ptp_yes_no(status->holdover));
    printf("  State          : %s\n", ptp_state_name(status->state));
    printf("  Master IP      : %s\n", master_ip);
    printf("  Master Port    : %s\n", master_port);
    printf("  Time Inc       : 0x%08" PRIx32 "\n", status->time_inc);
    printf("  Last Error     : %" PRId64 " ns\n", status->last_error_ns);
    printf("  Lock Losses    : PTP=%" PRIu32 " Time=%" PRIu32 "\n",
        status->ptp_lock_losses,
        status->time_lock_losses);
}

static void ptp_print_status_details(const struct m2sdr_ptp_status *status)
{
    char master_ip[32];
    char local_port[48];
    char master_port[48];

    ptp_format_ipv4(master_ip, sizeof(master_ip), status->master_ip);
    ptp_format_port_identity(local_port, sizeof(local_port), &status->local_port);
    ptp_format_port_identity(master_port, sizeof(master_port), &status->master_port);

    printf("Discipline Enable: %s\n", ptp_yes_no(status->enabled));
    printf("Time Owner       : %s\n", status->active ? "PTP" : "Host/Free-run");
    printf("PTP Locked       : %s\n", ptp_yes_no(status->ptp_locked));
    printf("Time Locked      : %s\n", ptp_yes_no(status->time_locked));
    printf("Holdover         : %s\n", ptp_yes_no(status->holdover));
    printf("State            : %s (%u)\n", ptp_state_name(status->state), status->state);
    printf("Master IP        : %s\n", master_ip);
    printf("Local Port       : %s\n", local_port);
    printf("Master Port      : %s\n", master_port);
    printf("Identity Updates : %" PRIu32 "\n", status->identity_updates);
    printf("Time Inc         : 0x%08" PRIx32 "\n", status->time_inc);
    printf("Last Error       : %" PRId64 " ns\n", status->last_error_ns);
    printf("Last PTP Time    : %" PRIu64 " ns\n", status->last_ptp_time_ns);
    printf("Last Local Time  : %" PRIu64 " ns\n", status->last_local_time_ns);
    printf("Coarse Steps     : %" PRIu32 "\n", status->coarse_steps);
    printf("Phase Steps      : %" PRIu32 "\n", status->phase_steps);
    printf("Rate Updates     : %" PRIu32 "\n", status->rate_updates);
    printf("PTP Lock Losses  : %" PRIu32 "\n", status->ptp_lock_losses);
    printf("Time Lock Misses : %" PRIu32 "\n", status->time_lock_misses);
    printf("Time Miss Count  : %" PRIu32 "\n", status->time_lock_miss_count);
    printf("Time Lock Losses : %" PRIu32 "\n", status->time_lock_losses);
}

static void ptp_print_status_json(const struct m2sdr_ptp_status *status, time_t refresh_time)
{
    char master_ip[32];
    char local_port[48];
    char master_port[48];

    ptp_format_ipv4(master_ip, sizeof(master_ip), status->master_ip);
    ptp_format_port_identity(local_port, sizeof(local_port), &status->local_port);
    ptp_format_port_identity(master_port, sizeof(master_port), &status->master_port);

    printf("{");
    printf("\"refresh_time_unix\":%" PRIdMAX, (intmax_t)refresh_time);
    printf(",\"enabled\":%s", status->enabled ? "true" : "false");
    printf(",\"active\":%s", status->active ? "true" : "false");
    printf(",\"ptp_locked\":%s", status->ptp_locked ? "true" : "false");
    printf(",\"time_locked\":%s", status->time_locked ? "true" : "false");
    printf(",\"holdover\":%s", status->holdover ? "true" : "false");
    printf(",\"state\":%u", status->state);
    printf(",\"state_name\":\"%s\"", ptp_state_name(status->state));
    printf(",\"master_ip\":\"%s\"", master_ip);
    printf(",\"local_port\":{\"clock_id\":\"%016" PRIx64 "\",\"port_number\":%u,\"identity\":\"%s\"}",
        status->local_port.clock_id,
        (unsigned)status->local_port.port_number,
        local_port);
    printf(",\"master_port\":{\"clock_id\":\"%016" PRIx64 "\",\"port_number\":%u,\"identity\":\"%s\"}",
        status->master_port.clock_id,
        (unsigned)status->master_port.port_number,
        master_port);
    printf(",\"identity_updates\":%" PRIu32, status->identity_updates);
    printf(",\"time_inc\":%" PRIu32, status->time_inc);
    printf(",\"last_error_ns\":%" PRId64, status->last_error_ns);
    printf(",\"last_ptp_time_ns\":%" PRIu64, status->last_ptp_time_ns);
    printf(",\"last_local_time_ns\":%" PRIu64, status->last_local_time_ns);
    printf(",\"coarse_steps\":%" PRIu32, status->coarse_steps);
    printf(",\"phase_steps\":%" PRIu32, status->phase_steps);
    printf(",\"rate_updates\":%" PRIu32, status->rate_updates);
    printf(",\"ptp_lock_losses\":%" PRIu32, status->ptp_lock_losses);
    printf(",\"time_lock_misses\":%" PRIu32, status->time_lock_misses);
    printf(",\"time_lock_miss_count\":%" PRIu32, status->time_lock_miss_count);
    printf(",\"time_lock_losses\":%" PRIu32, status->time_lock_losses);
    printf("}\n");
}

static void ptp_print_discipline_config(const struct m2sdr_ptp_discipline_config *cfg)
{
    printf("Enable           : %s\n", ptp_yes_no(cfg->enable));
    printf("Holdover         : %s\n", ptp_yes_no(cfg->holdover));
    printf("Update Cycles    : %" PRIu32 "\n", cfg->update_cycles);
    printf("Coarse Threshold : %" PRIu32 " ns\n", cfg->coarse_threshold_ns);
    printf("Phase Threshold  : %" PRIu32 " ns\n", cfg->phase_threshold_ns);
    printf("Lock Window      : %" PRIu32 " ns\n", cfg->lock_window_ns);
    printf("Unlock Misses    : %" PRIu32 "\n", cfg->unlock_misses);
    printf("Coarse Confirm   : %" PRIu32 "\n", cfg->coarse_confirm);
    printf("Phase Step Shift : %u\n", cfg->phase_step_shift);
    printf("Phase Step Max   : %" PRIu32 " ns\n", cfg->phase_step_max_ns);
    printf("Trim Limit       : %" PRIu32 "\n", cfg->trim_limit);
    printf("P Gain           : %u\n", cfg->p_gain);
}

static double q32_rate_to_steps_per_update(int32_t rate)
{
    /* Hardware reports MMCM steering as signed Q0.32 steps per update. */
    return (double)rate / 4294967296.0;
}

static void ptp_clock10_print_status_details(const struct m2sdr_ptp_clock10_status *status)
{
    printf("Discipline Enable: %s\n", ptp_yes_no(status->enabled));
    printf("MMCM Owner       : %s\n", status->active ? "PTP clk10 loop" : "Manual/Free-run");
    printf("Reference Locked : %s\n", ptp_yes_no(status->reference_locked));
    printf("Clock Locked     : %s\n", ptp_yes_no(status->clock_locked));
    printf("Holdover         : %s\n", ptp_yes_no(status->holdover));
    printf("Aligned          : %s\n", ptp_yes_no(status->aligned));
    printf("Waiting After Ref: %s\n", ptp_yes_no(status->waiting_after_ref));
    printf("Rate Limited     : %s\n", ptp_yes_no(status->rate_limited));
    printf("Phase Tick       : %" PRIu32 " ps\n", status->phase_tick_ps);
    printf("Last Error       : %" PRId64 " ns (%" PRId32 " ticks)\n",
        status->last_error_ns,
        status->last_error_ticks);
    printf("Last Rate        : 0x%08" PRIx32 " (%+.9f steps/update)\n",
        (uint32_t)status->last_rate,
        q32_rate_to_steps_per_update(status->last_rate));
    printf("Samples          : %" PRIu32 "\n", status->sample_count);
    printf("Reference Pulses : %" PRIu32 "\n", status->reference_count);
    printf("Clk10 Markers    : %" PRIu32 "\n", status->clk10_count);
    printf("Missing Windows  : %" PRIu32 "\n", status->missing_count);
    printf("Alignments       : %" PRIu32 "\n", status->align_count);
    printf("Lock Losses      : %" PRIu32 "\n", status->lock_loss_count);
    printf("Rate Updates     : %" PRIu32 "\n", status->rate_update_count);
    printf("Saturations      : %" PRIu32 "\n", status->saturation_count);
}

static void ptp_clock10_print_status_json(const struct m2sdr_ptp_clock10_status *status, time_t refresh_time)
{
    printf("{");
    printf("\"refresh_time_unix\":%" PRIdMAX, (intmax_t)refresh_time);
    printf(",\"enabled\":%s", status->enabled ? "true" : "false");
    printf(",\"active\":%s", status->active ? "true" : "false");
    printf(",\"reference_locked\":%s", status->reference_locked ? "true" : "false");
    printf(",\"clock_locked\":%s", status->clock_locked ? "true" : "false");
    printf(",\"holdover\":%s", status->holdover ? "true" : "false");
    printf(",\"aligned\":%s", status->aligned ? "true" : "false");
    printf(",\"waiting_after_ref\":%s", status->waiting_after_ref ? "true" : "false");
    printf(",\"rate_limited\":%s", status->rate_limited ? "true" : "false");
    printf(",\"phase_tick_ps\":%" PRIu32, status->phase_tick_ps);
    printf(",\"last_error_ticks\":%" PRId32, status->last_error_ticks);
    printf(",\"last_error_ns\":%" PRId64, status->last_error_ns);
    printf(",\"last_rate\":%" PRId32, status->last_rate);
    printf(",\"last_rate_steps_per_update\":%.12f", q32_rate_to_steps_per_update(status->last_rate));
    printf(",\"sample_count\":%" PRIu32, status->sample_count);
    printf(",\"reference_count\":%" PRIu32, status->reference_count);
    printf(",\"clk10_count\":%" PRIu32, status->clk10_count);
    printf(",\"missing_count\":%" PRIu32, status->missing_count);
    printf(",\"align_count\":%" PRIu32, status->align_count);
    printf(",\"lock_loss_count\":%" PRIu32, status->lock_loss_count);
    printf(",\"rate_update_count\":%" PRIu32, status->rate_update_count);
    printf(",\"saturation_count\":%" PRIu32, status->saturation_count);
    printf("}\n");
}

static void ptp_clock10_print_config(const struct m2sdr_ptp_clock10_config *cfg)
{
    printf("Enable           : %s\n", ptp_yes_no(cfg->enable));
    printf("Holdover         : %s\n", ptp_yes_no(cfg->holdover));
    printf("Invert           : %s\n", ptp_yes_no(cfg->invert));
    printf("Update Cycles    : %" PRIu32 "\n", cfg->update_cycles);
    printf("P Gain           : 0x%08" PRIx32 " (%.9f steps/update/tick)\n",
        cfg->p_gain,
        (double)cfg->p_gain / 4294967296.0);
    printf("I Gain           : 0x%08" PRIx32 " (%.9f steps/update/tick)\n",
        cfg->i_gain,
        (double)cfg->i_gain / 4294967296.0);
    printf("Rate Limit       : 0x%08" PRIx32 " (%.9f steps/update)\n",
        cfg->rate_limit,
        (double)cfg->rate_limit / 4294967296.0);
    printf("Lock Window      : %" PRIu32 " ticks\n", cfg->lock_window_ticks);
    printf("Half Period      : %" PRIu32 " ticks\n", cfg->half_period_ticks);
}

static void ptp_status(bool watch, double watch_interval, bool json)
{
    struct m2sdr_dev *conn = m2sdr_open_dev();

    keep_running = 1;
    signal(SIGINT, intHandler);

    do {
        struct m2sdr_ptp_status status;
        char refresh_time[64];
        time_t now;
        struct tm tm;
        int ret;

        ret = m2sdr_get_ptp_status(conn, &status);
        if (ret != 0) {
            fprintf(stderr, "Failed to read PTP status: %s\n", m2sdr_strerror(ret));
            m2sdr_close_dev(conn);
            exit(1);
        }

        now = time(NULL);
        localtime_r(&now, &tm);
        strftime(refresh_time, sizeof(refresh_time), "%Y-%m-%d %H:%M:%S", &tm);

        if (json) {
            ptp_print_status_json(&status, now);
            fflush(stdout);
        } else {
            if (watch && isatty(STDOUT_FILENO))
                printf("\033[H\033[J");

            printf("\e[1m[> PTP Status:\e[0m\n");
            printf("--------------\n");
            printf("Refresh Time     : %s\n", refresh_time);
            ptp_print_status_details(&status);
            printf("\n");
            fflush(stdout);
        }

        if (!watch)
            break;
        sleep_seconds(watch_interval);
    } while (keep_running);

    m2sdr_close_dev(conn);
}

static void ptp_clock10_status(bool watch, double watch_interval, bool json)
{
    struct m2sdr_dev *conn = m2sdr_open_dev();

    keep_running = 1;
    signal(SIGINT, intHandler);

    do {
        struct m2sdr_ptp_clock10_status status;
        char refresh_time[64];
        time_t now;
        struct tm tm;
        int ret;

        ret = m2sdr_get_ptp_clock10_status(conn, &status);
        if (ret != 0) {
            fprintf(stderr, "Failed to read PTP clk10 status: %s\n", m2sdr_strerror(ret));
            m2sdr_close_dev(conn);
            exit(1);
        }

        now = time(NULL);
        localtime_r(&now, &tm);
        strftime(refresh_time, sizeof(refresh_time), "%Y-%m-%d %H:%M:%S", &tm);

        if (json) {
            ptp_clock10_print_status_json(&status, now);
            fflush(stdout);
        } else {
            if (watch && isatty(STDOUT_FILENO))
                printf("\033[H\033[J");

            printf("\e[1m[> PTP Clk10 Status:\e[0m\n");
            printf("-------------------\n");
            printf("Refresh Time     : %s\n", refresh_time);
            ptp_clock10_print_status_details(&status);
            printf("\n");
            fflush(stdout);
        }

        if (!watch)
            break;
        sleep_seconds(watch_interval);
    } while (keep_running);

    m2sdr_close_dev(conn);
}

static void ptp_smoke(int duration, double interval, int64_t max_error_ns)
{
    struct m2sdr_dev *conn = m2sdr_open_dev();
    struct m2sdr_ptp_status first;
    struct m2sdr_ptp_status last;
    double start;
    double deadline;
    unsigned samples = 0;
    unsigned locked_samples = 0;
    uint64_t max_abs_error_ns = 0;
    bool failed = false;
    int ret;

    if (duration <= 0)
        duration = 10;
    if (interval <= 0.0)
        interval = 1.0;
    if (max_error_ns < 0)
        max_error_ns = 1000000;

    keep_running = 1;
    signal(SIGINT, intHandler);

    ret = m2sdr_get_ptp_status(conn, &first);
    if (ret != 0) {
        fprintf(stderr, "Failed to read initial PTP status: %s\n", m2sdr_strerror(ret));
        m2sdr_close_dev(conn);
        exit(1);
    }
    last = first;

    start    = monotonic_seconds();
    deadline = start + duration;

    while (keep_running) {
        int64_t abs_error_ns;

        ret = m2sdr_get_ptp_status(conn, &last);
        if (ret != 0) {
            fprintf(stderr, "Failed to read PTP status: %s\n", m2sdr_strerror(ret));
            failed = true;
            break;
        }

        samples++;
        if (last.last_error_ns < 0)
            abs_error_ns = -last.last_error_ns;
        else
            abs_error_ns = last.last_error_ns;
        if ((uint64_t)abs_error_ns > max_abs_error_ns)
            max_abs_error_ns = (uint64_t)abs_error_ns;

        if (last.enabled && last.active && last.ptp_locked && last.time_locked && !last.holdover) {
            locked_samples++;
            if (abs_error_ns > max_error_ns)
                failed = true;
        } else {
            failed = true;
        }

        if (monotonic_seconds() >= deadline)
            break;
        sleep_seconds(interval);
    }

    printf("\e[1m[> PTP Smoke:\e[0m\n");
    printf("------------\n");
    printf("Duration         : %d s\n", duration);
    printf("Samples          : %u\n", samples);
    printf("Locked Samples   : %u\n", locked_samples);
    printf("Max Abs Error    : %" PRIu64 " ns\n", max_abs_error_ns);
    printf("Max Error Limit  : %" PRId64 " ns\n", max_error_ns);
    printf("Result           : %s\n\n", failed ? "FAIL" : "PASS");

    m2sdr_close_dev(conn);

    if (failed)
        exit(1);
}

static void ptp_config(const char *field, const char *value)
{
    struct m2sdr_dev *conn = m2sdr_open_dev();
    struct m2sdr_ptp_discipline_config cfg;
    int ret;

    if (ptp_field_is(field, "clear-counters", "clear_counters")) {
        ret = m2sdr_clear_ptp_counters(conn);
        if (ret != 0)
            ptp_fail_and_close(conn, "Failed to clear PTP counters: %s\n", m2sdr_strerror(ret));
        printf("PTP counters cleared.\n");
        m2sdr_close_dev(conn);
        return;
    }

    ret = m2sdr_get_ptp_discipline_config(conn, &cfg);
    if (ret != 0)
        ptp_fail_and_close(conn, "Failed to read PTP discipline config: %s\n", m2sdr_strerror(ret));

    if (!field) {
        printf("\e[1m[> PTP Discipline Config:\e[0m\n");
        printf("------------------------\n");
        ptp_print_discipline_config(&cfg);
        printf("\n");
        m2sdr_close_dev(conn);
        return;
    }

    if (!value)
        ptp_fail_and_close(conn, "ptp-config requires a value for '%s'\n", field);

    if (ptp_field_is(field, "enable", NULL)) {
        if (m2sdr_cli_parse_bool(value, &cfg.enable) != 0)
            ptp_fail_and_close(conn, "Invalid boolean value '%s' for enable\n", value);
    } else if (ptp_field_is(field, "holdover", NULL)) {
        if (m2sdr_cli_parse_bool(value, &cfg.holdover) != 0)
            ptp_fail_and_close(conn, "Invalid boolean value '%s' for holdover\n", value);
    } else if (ptp_field_is(field, "update-cycles", "update_cycles")) {
        if (m2sdr_cli_parse_u32(value, &cfg.update_cycles) != 0)
            ptp_fail_and_close(conn, "Invalid value '%s' for update-cycles\n", value);
    } else if (ptp_field_is(field, "coarse-threshold", "coarse_threshold")) {
        if (m2sdr_cli_parse_u32(value, &cfg.coarse_threshold_ns) != 0)
            ptp_fail_and_close(conn, "Invalid value '%s' for coarse-threshold\n", value);
    } else if (ptp_field_is(field, "phase-threshold", "phase_threshold")) {
        if (m2sdr_cli_parse_u32(value, &cfg.phase_threshold_ns) != 0)
            ptp_fail_and_close(conn, "Invalid value '%s' for phase-threshold\n", value);
    } else if (ptp_field_is(field, "lock-window", "lock_window")) {
        if (m2sdr_cli_parse_u32(value, &cfg.lock_window_ns) != 0)
            ptp_fail_and_close(conn, "Invalid value '%s' for lock-window\n", value);
    } else if (ptp_field_is(field, "unlock-misses", "unlock_misses")) {
        if (m2sdr_cli_parse_u32(value, &cfg.unlock_misses) != 0)
            ptp_fail_and_close(conn, "Invalid value '%s' for unlock-misses\n", value);
    } else if (ptp_field_is(field, "coarse-confirm", "coarse_confirm")) {
        if (m2sdr_cli_parse_u32(value, &cfg.coarse_confirm) != 0)
            ptp_fail_and_close(conn, "Invalid value '%s' for coarse-confirm\n", value);
    } else if (ptp_field_is(field, "phase-step-shift", "phase_step_shift")) {
        uint32_t parsed = 0;
        if ((m2sdr_cli_parse_u32(value, &parsed) != 0) || (parsed > 63u))
            ptp_fail_and_close(conn, "Invalid value '%s' for phase-step-shift\n", value);
        cfg.phase_step_shift = (uint8_t)parsed;
    } else if (ptp_field_is(field, "phase-step-max", "phase_step_max")) {
        if (m2sdr_cli_parse_u32(value, &cfg.phase_step_max_ns) != 0)
            ptp_fail_and_close(conn, "Invalid value '%s' for phase-step-max\n", value);
    } else if (ptp_field_is(field, "trim-limit", "trim_limit")) {
        if (m2sdr_cli_parse_u32(value, &cfg.trim_limit) != 0)
            ptp_fail_and_close(conn, "Invalid value '%s' for trim-limit\n", value);
    } else if (ptp_field_is(field, "p-gain", "p_gain")) {
        uint32_t parsed = 0;
        if ((m2sdr_cli_parse_u32(value, &parsed) != 0) || (parsed > 0xffffu))
            ptp_fail_and_close(conn, "Invalid value '%s' for p-gain\n", value);
        cfg.p_gain = (uint16_t)parsed;
    } else {
        ptp_fail_and_close(conn, "Unknown ptp-config field '%s'\n", field);
    }

    ret = m2sdr_set_ptp_discipline_config(conn, &cfg);
    if (ret != 0)
        ptp_fail_and_close(conn, "Failed to update PTP discipline config: %s\n", m2sdr_strerror(ret));

    printf("\e[1m[> PTP Discipline Config:\e[0m\n");
    printf("------------------------\n");
    ptp_print_discipline_config(&cfg);
    printf("\n");

    m2sdr_close_dev(conn);
}

static void ptp_clock10_config(const char *field, const char *value)
{
    struct m2sdr_dev *conn = m2sdr_open_dev();
    struct m2sdr_ptp_clock10_config cfg;
    int ret;

    /*
     * These commands are one-shot control pulses. They intentionally bypass
     * the normal read/modify/write path for tunable clk10 loop coefficients.
     */
    if (ptp_field_is(field, "clear-counters", "clear_counters")) {
        ret = m2sdr_clear_ptp_clock10_counters(conn);
        if (ret != 0)
            ptp_fail_and_close(conn, "Failed to clear PTP clk10 counters: %s\n", m2sdr_strerror(ret));
        printf("PTP clk10 counters cleared.\n");
        m2sdr_close_dev(conn);
        return;
    }

    if (ptp_field_is(field, "align", NULL) ||
        ptp_field_is(field, "align-now", "align_now")) {
        ret = m2sdr_align_ptp_clock10(conn);
        if (ret != 0)
            ptp_fail_and_close(conn, "Failed to align PTP clk10 marker: %s\n", m2sdr_strerror(ret));
        printf("PTP clk10 marker alignment requested.\n");
        m2sdr_close_dev(conn);
        return;
    }

    ret = m2sdr_get_ptp_clock10_config(conn, &cfg);
    if (ret != 0)
        ptp_fail_and_close(conn, "Failed to read PTP clk10 config: %s\n", m2sdr_strerror(ret));

    if (!field) {
        printf("\e[1m[> PTP Clk10 Config:\e[0m\n");
        printf("------------------\n");
        ptp_clock10_print_config(&cfg);
        printf("\n");
        m2sdr_close_dev(conn);
        return;
    }

    if (!value)
        ptp_fail_and_close(conn, "ptp-clock10-config requires a value for '%s'\n", field);

    if (ptp_field_is(field, "enable", NULL)) {
        if (m2sdr_cli_parse_bool(value, &cfg.enable) != 0)
            ptp_fail_and_close(conn, "Invalid boolean value '%s' for enable\n", value);
    } else if (ptp_field_is(field, "holdover", NULL)) {
        if (m2sdr_cli_parse_bool(value, &cfg.holdover) != 0)
            ptp_fail_and_close(conn, "Invalid boolean value '%s' for holdover\n", value);
    } else if (ptp_field_is(field, "invert", NULL)) {
        if (m2sdr_cli_parse_bool(value, &cfg.invert) != 0)
            ptp_fail_and_close(conn, "Invalid boolean value '%s' for invert\n", value);
    } else if (ptp_field_is(field, "update-cycles", "update_cycles")) {
        if (m2sdr_cli_parse_u32(value, &cfg.update_cycles) != 0)
            ptp_fail_and_close(conn, "Invalid value '%s' for update-cycles\n", value);
    } else if (ptp_field_is(field, "p-gain", "p_gain")) {
        if (m2sdr_cli_parse_u32(value, &cfg.p_gain) != 0)
            ptp_fail_and_close(conn, "Invalid value '%s' for p-gain\n", value);
    } else if (ptp_field_is(field, "i-gain", "i_gain")) {
        if (m2sdr_cli_parse_u32(value, &cfg.i_gain) != 0)
            ptp_fail_and_close(conn, "Invalid value '%s' for i-gain\n", value);
    } else if (ptp_field_is(field, "rate-limit", "rate_limit")) {
        if ((m2sdr_cli_parse_u32(value, &cfg.rate_limit) != 0) || (cfg.rate_limit > 0x7fffffffu))
            ptp_fail_and_close(conn, "Invalid value '%s' for rate-limit\n", value);
    } else if (ptp_field_is(field, "lock-window-ticks", "lock_window_ticks")) {
        if (m2sdr_cli_parse_u32(value, &cfg.lock_window_ticks) != 0)
            ptp_fail_and_close(conn, "Invalid value '%s' for lock-window-ticks\n", value);
    } else if (ptp_field_is(field, "half-period-ticks", "half_period_ticks")) {
        if (m2sdr_cli_parse_u32(value, &cfg.half_period_ticks) != 0)
            ptp_fail_and_close(conn, "Invalid value '%s' for half-period-ticks\n", value);
    } else {
        ptp_fail_and_close(conn, "Unknown ptp-clock10-config field '%s'\n", field);
    }

    ret = m2sdr_set_ptp_clock10_config(conn, &cfg);
    if (ret != 0)
        ptp_fail_and_close(conn, "Failed to update PTP clk10 config: %s\n", m2sdr_strerror(ret));

    printf("\e[1m[> PTP Clk10 Config:\e[0m\n");
    printf("------------------\n");
    ptp_clock10_print_config(&cfg);
    printf("\n");

    m2sdr_close_dev(conn);
}

/* SI5351 */
/*--------*/

#ifdef CSR_SI5351_BASE

/* Device of the SI5351 commands: exits when the board has no SI5351. */
static struct m2sdr_dev *m2sdr_open_si5351_dev(void)
{
    struct m2sdr_dev *conn = m2sdr_open_dev();

    if (!m2sdr_board_has_si5351(conn)) {
        fprintf(stderr, "This board has no SI5351.\n");
        m2sdr_close_dev(conn);
        exit(1);
    }
    return conn;
}

static void test_si5351_init(void)
{
    struct m2sdr_dev *conn = m2sdr_open_si5351_dev();
    void *handle = m2sdr_get_handle(conn);

    printf("\e[1m[> SI5351 Init...\e[0m\n");
    m2sdr_si5351_i2c_config(handle, SI5351_I2C_ADDR, si5351_xo_38p4m_config, sizeof(si5351_xo_38p4m_config)/sizeof(si5351_xo_38p4m_config[0]));
    printf("Done.\n");

    m2sdr_close_dev(conn);
}

static void test_si5351_dump(void)
{
    uint8_t value;
    int i;

    struct m2sdr_dev *conn = m2sdr_open_si5351_dev();
    void *handle = m2sdr_get_handle(conn);

    printf("\e[1m[> SI5351 Registers Dump:\e[0m\n");
    printf("--------------------------\n");

    for (i = 0; i < 256; i++) {
        if (m2sdr_si5351_i2c_read(handle, SI5351_I2C_ADDR, i, &value, 1, true)) {
            printf("Reg 0x%02x: 0x%02x\n", i, value);
        } else {
            fprintf(stderr, "Failed to read reg 0x%02x\n", i);
        }
    }

    printf("\n");
    m2sdr_close_dev(conn);
}

static void test_si5351_write(uint8_t reg, uint8_t value)
{
    struct m2sdr_dev *conn = m2sdr_open_si5351_dev();
    void *handle = m2sdr_get_handle(conn);

    if (m2sdr_si5351_i2c_write(handle, SI5351_I2C_ADDR, reg, &value, 1)) {
        printf("Wrote 0x%02x to SI5351 reg 0x%02x\n", value, reg);
    } else {
        fprintf(stderr, "Failed to write to SI5351 reg 0x%02x\n", reg);
    }

    m2sdr_close_dev(conn);
}

static void test_si5351_read(uint8_t reg)
{
    uint8_t value;

    struct m2sdr_dev *conn = m2sdr_open_si5351_dev();
    void *handle = m2sdr_get_handle(conn);

    if (m2sdr_si5351_i2c_read(handle, SI5351_I2C_ADDR, reg, &value, 1, true)) {
        printf("SI5351 reg 0x%02x: 0x%02x\n", reg, value);
    } else {
        fprintf(stderr, "Failed to read SI5351 reg 0x%02x\n", reg);
    }

    m2sdr_close_dev(conn);
}

#endif

/* AD9361 Dump */
/*-------------*/

static void test_ad9361_dump(void)
{
    int i;

    struct m2sdr_dev *conn = m2sdr_open_dev();
    void *handle = m2sdr_get_handle(conn);

    /* AD9361 SPI Init */
    m2sdr_ad9361_spi_init(handle, 0);

    /* AD9361 SPI Dump of all the Registers */
    for (i=0; i<1024; i++)
        printf("Reg 0x%03x: 0x%04x\n", i, m2sdr_ad9361_spi_read(handle, i));

    printf("\n");

    m2sdr_close_dev(conn);
}

static void test_ad9361_write(uint16_t reg, uint16_t value)
{
    struct m2sdr_dev *conn = m2sdr_open_dev();
    void *handle = m2sdr_get_handle(conn);

    /* AD9361 SPI Init */
    m2sdr_ad9361_spi_init(handle, 0);

    m2sdr_ad9361_spi_write(handle, reg, value);
    printf("Wrote 0x%04x to AD9361 reg 0x%03x\n", value, reg);

    m2sdr_close_dev(conn);
}

static void test_ad9361_read(uint16_t reg)
{
    uint16_t value;

    struct m2sdr_dev *conn = m2sdr_open_dev();
    void *handle = m2sdr_get_handle(conn);

    /* AD9361 SPI Init */
    m2sdr_ad9361_spi_init(handle, 0);

    value = m2sdr_ad9361_spi_read(handle, reg);
    printf("AD9361 reg 0x%03x: 0x%04x\n", reg, value);

    m2sdr_close_dev(conn);
}

/* AD9361 Runtime Gain Utilities */
/*--------------------------------*/

/* These only touch the AD9361 gain registers over SPI, without re-initializing the RFIC, so they can be used while
 * another application (eg the SoapySDR driver) is streaming. That application keeps its own cached gain values. */

static bool parse_channel_mask(const char *text, unsigned *mask)
{
    if (!text) {
        *mask = 0x3;
        return true;
    }
    if (strcmp(text, "1") == 0) {
        *mask = 0x1;
        return true;
    }
    if (strcmp(text, "2") == 0) {
        *mask = 0x2;
        return true;
    }
    fprintf(stderr, "Invalid channel '%s' (expected 1 or 2)\n", text);
    return false;
}

static void ad9361_tx_att(bool set, double att_db, unsigned mask)
{
    static const uint16_t att_reg[2] = { REG_TX1_ATTEN_0, REG_TX2_ATTEN_0 };
    struct m2sdr_dev *conn = m2sdr_open_dev();
    void *handle = m2sdr_get_handle(conn);

    m2sdr_ad9361_spi_init(handle, 0);

    if (set) {
        /* 0.25 dB per LSB, 9 bits (TS AD9361 UG-570). */
        unsigned code = (unsigned)(att_db * 4.0 + 0.5);
        uint8_t  dig  = m2sdr_ad9361_spi_read(handle, REG_TX2_DIG_ATTEN);

        m2sdr_ad9361_spi_write(handle, REG_TX2_DIG_ATTEN, dig & ~IMMEDIATELY_UPDATE_TPC_ATTEN);
        for (unsigned ch = 0; ch < 2; ch++) {
            if (!(mask & (1u << ch)))
                continue;
            m2sdr_ad9361_spi_write(handle, att_reg[ch] + 1, (code >> 8) & 0x1);
            m2sdr_ad9361_spi_write(handle, att_reg[ch], code & 0xff);
        }
        m2sdr_ad9361_spi_write(handle, REG_TX2_DIG_ATTEN, dig | IMMEDIATELY_UPDATE_TPC_ATTEN);
    }

    for (unsigned ch = 0; ch < 2; ch++) {
        if (!(mask & (1u << ch)))
            continue;
        unsigned code = ((m2sdr_ad9361_spi_read(handle, att_reg[ch] + 1) & 0x1) << 8) |
                        m2sdr_ad9361_spi_read(handle, att_reg[ch]);
        printf("TX%u attenuation: %.2f dB\n", ch + 1, code / 4.0);
    }

    m2sdr_close_dev(conn);
}

/* Full gain table (the default), linear 1 dB per index above the first entries: gain_dB = index + offset. The offset
 * depends on the band the table was loaded for, see full_gain_table_abs_gain[] in ad9361.c. */
static int ad9361_rx_gain_offset(double lo_mhz)
{
    if (lo_mhz < 1300.0)
        return -3;
    if (lo_mhz < 4000.0)
        return -5;
    return -14;
}

/* First index of the linear part of the table (the entries below it repeat the minimum gain). */
static int ad9361_rx_gain_min_index(double lo_mhz)
{
    return lo_mhz < 4000.0 ? 2 : 4;
}

static void ad9361_rx_gain(bool set, double gain_db, unsigned mask, double lo_mhz)
{
    static const uint16_t idx_reg[2] = { REG_RX1_MANUAL_LMT_FULL_GAIN, REG_RX2_MANUAL_LMT_FULL_GAIN };
    static const uint8_t  ctl_shift[2] = { RX1_GAIN_CTRL_SHIFT, RX2_GAIN_CTRL_SHIFT };
    struct m2sdr_dev *conn = m2sdr_open_dev();
    void *handle = m2sdr_get_handle(conn);
    int offset = ad9361_rx_gain_offset(lo_mhz);

    m2sdr_ad9361_spi_init(handle, 0);

    uint8_t agc = m2sdr_ad9361_spi_read(handle, REG_AGC_CONFIG_1);
    for (unsigned ch = 0; ch < 2; ch++) {
        if (!(mask & (1u << ch)))
            continue;
        bool mgc = ((agc >> ctl_shift[ch]) & RX_GAIN_CTL_MASK) == RX_GAIN_CTL_MGC;
        if (set && !mgc) {
            printf("RX%u: not in manual gain mode, gain left unchanged\n", ch + 1);
            continue;
        }
        uint8_t reg = m2sdr_ad9361_spi_read(handle, idx_reg[ch]);
        if (set) {
            int index = (int)(gain_db + (gain_db < 0 ? -0.5 : 0.5)) - offset;
            int min_index = ad9361_rx_gain_min_index(lo_mhz);
            if (index < min_index || index > 76) {
                fprintf(stderr, "RX gain %.1f dB out of range [%d..%d] dB\n", gain_db, min_index + offset, 76 + offset);
                m2sdr_close_dev(conn);
                exit(1);
            }
            reg = (reg & ~RX_FULL_TBL_IDX_MASK) | (index & RX_FULL_TBL_IDX_MASK);
            m2sdr_ad9361_spi_write(handle, idx_reg[ch], reg);
            reg = m2sdr_ad9361_spi_read(handle, idx_reg[ch]);
        }
        unsigned index = reg & RX_FULL_TBL_IDX_MASK;
        int min_index = ad9361_rx_gain_min_index(lo_mhz);
        printf("RX%u gain: %d dB (%s, full table index %u, %s band)\n", ch + 1,
               (int)(index < (unsigned)min_index ? min_index : index) + offset, mgc ? "manual" : "AGC", index,
               lo_mhz < 1300.0 ? "< 1300 MHz" : (lo_mhz < 4000.0 ? "1300-4000 MHz" : "> 4000 MHz"));
    }

    m2sdr_close_dev(conn);
}

/* AD9361 Dump Utilities */
/*-----------------------*/

static void print_table_row(const char *c1, const char *c2, const char *c3, const char *c4, const char *c5, const char *c6)
{
    printf("|%-9s|%-6s|%-5s|%-35s|%-8s|%-35s|\n",
           c1 ? c1 : "", c2 ? c2 : "", c3 ? c3 : "", c4 ? c4 : "", c5 ? c5 : "", c6 ? c6 : "");
}

static void print_separator(void)
{
    printf("+---------+------+-----+-----------------------------------+--------+-----------------------------------+\n");
}

/* AD9361 Port Dump */
/*------------------*/
static void test_ad9361_port_dump(void)
{
    struct m2sdr_dev *conn = m2sdr_open_dev();
    void *handle = m2sdr_get_handle(conn);
    /* AD9361 SPI Init */
    m2sdr_ad9361_spi_init(handle, 0);
    uint8_t reg010 = m2sdr_ad9361_spi_read(handle, 0x010);
    uint8_t reg011 = m2sdr_ad9361_spi_read(handle, 0x011);
    uint8_t reg012 = m2sdr_ad9361_spi_read(handle, 0x012);
    printf("\e[1m[> AD9361 Parallel Port Configuration Dump:\e[0m\n");
    printf("-------------------------------------------\n");

    /* Separator */
    print_separator();

    /* Table Header */
    print_table_row("Register", "Hex", "Bits", "Field Name", "Value", "Decoding");

    /* Separator */
    print_separator();

    /* Register 0x010 */
    {
        char hex010[7];
        snprintf(hex010, sizeof(hex010), "0x%02X", reg010);
        print_table_row("0x010", hex010, "", "", "", "");
        print_table_row("", "", "D7", "PP Tx Swap IQ",       ((reg010 >> 7) & 0x01) ? "1" : "0", ((reg010 >> 7) & 0x01) ? "No Swap"          : "Swap Enabled (Spectral Inversion)");
        print_table_row("", "", "D6", "PP Rx Swap IQ",       ((reg010 >> 6) & 0x01) ? "1" : "0", ((reg010 >> 6) & 0x01) ? "No Swap"          : "Swap Enabled (Spectral Inversion)");
        print_table_row("", "", "D5", "Tx Channel Swap",     ((reg010 >> 5) & 0x01) ? "1" : "0", ((reg010 >> 5) & 0x01) ? "Swap Enabled"     : "No Swap");
        print_table_row("", "", "D4", "Rx Channel Swap",     ((reg010 >> 4) & 0x01) ? "1" : "0", ((reg010 >> 4) & 0x01) ? "Swap Enabled"     : "No Swap");
        print_table_row("", "", "D3", "Rx Frame Pulse Mode", ((reg010 >> 3) & 0x01) ? "1" : "0", ((reg010 >> 3) & 0x01) ? "Pulse (50% duty)" : "Level (stays high)");
        print_table_row("", "", "D2", "2R2T Timing",         ((reg010 >> 2) & 0x01) ? "1" : "0", ((reg010 >> 2) & 0x01) ? "Always 2R2T"      : "Auto (based on paths)");
        print_table_row("", "", "D1", "Invert Data Bus",     ((reg010 >> 1) & 0x01) ? "1" : "0", ((reg010 >> 1) & 0x01) ? "Enabled ([0:11])" : "Disabled ([11:0])");
        print_table_row("", "", "D0", "Invert DATA CLK",     (reg010 & 0x01)        ? "1" : "0", (reg010 & 0x01)        ? "Enabled"          : "Disabled");
    }

    /* Separator */
    print_separator();

    /* Register 0x011 */
    {
        char hex011[7];
        snprintf(hex011, sizeof(hex011), "0x%02X", reg011);
        print_table_row("0x011", hex011, "", "", "", "");
        print_table_row("", "", "D7", "FDD Alt Word Order", ((reg011 >> 7) & 0x01) ? "1" : "0", ((reg011 >> 7) & 0x01) ? "Enabled (6-bit split)" : "Disabled");
        {
            char mustbe_val[6];
            snprintf(mustbe_val, sizeof(mustbe_val), "0x%X", (reg011 >> 5) & 0x03);
            char mustbe_desc[50];
            snprintf(mustbe_desc, sizeof(mustbe_desc), "%s", ((reg011 >> 5) & 0x03) ? "Warning: Should be 0x0" : "Clear");
            print_table_row("", "", "D6:5", "Must be 0", mustbe_val, mustbe_desc);
        }
        print_table_row("", "", "D4", "Invert Tx1",      ((reg011 >> 4) & 0x01) ? "1" : "0", ((reg011 >> 4) & 0x01) ? "Enabled (Multiply by -1)" : "Normal");
        print_table_row("", "", "D3", "Invert Tx2",      ((reg011 >> 3) & 0x01) ? "1" : "0", ((reg011 >> 3) & 0x01) ? "Enabled (Multiply by -1)" : "Normal");
        print_table_row("", "", "D2", "Invert Rx Frame", ((reg011 >> 2) & 0x01) ? "1" : "0", ((reg011 >> 2) & 0x01) ? "Enabled"                  : "Disabled");
        {
            char delay_val[6];
            snprintf(delay_val, sizeof(delay_val), "0x%X", reg011 & 0x03);
            char delay_desc[64];
            snprintf(delay_desc, sizeof(delay_desc), "%u (1/4 clk cycles for DDR)", reg011 & 0x03);
            print_table_row("", "", "D1:0", "Delay Rx Data", delay_val, delay_desc);
        }
    }

    /* Separator */
    print_separator();

    /* Register 0x012 */
    {
        char hex012[7];
        snprintf(hex012, sizeof(hex012), "0x%02X", reg012);
        print_table_row("0x012", hex012, "", "", "", "");
        print_table_row("", "", "D7", "FDD Rx Rate = 2*Tx Rate", ((reg012 >> 7) & 0x01) ? "1" : "0", ((reg012 >> 7) & 0x01) ? "Enabled (Rx 2x Tx)"           : "Disabled (Rx = Tx)");
        print_table_row("", "", "D6", "Swap Ports",              ((reg012 >> 6) & 0x01) ? "1" : "0", ((reg012 >> 6) & 0x01) ? "Enabled (P0 <-> P1)"          : "Disabled");
        print_table_row("", "", "D5", "Single Data Rate",        ((reg012 >> 5) & 0x01) ? "1" : "0", ((reg012 >> 5) & 0x01) ? "SDR (one edge)"               : "DDR (both edges)");
        print_table_row("", "", "D4", "LVDS Mode",               ((reg012 >> 4) & 0x01) ? "1" : "0", ((reg012 >> 4) & 0x01) ? "Enabled (LVDS)"               : "Disabled (CMOS)");
        print_table_row("", "", "D3", "Half-Duplex Mode",        ((reg012 >> 3) & 0x01) ? "1" : "0", ((reg012 >> 3) & 0x01) ? "Enabled (TDD)"                : "Disabled (FDD)");
        print_table_row("", "", "D2", "Single Port Mode",        ((reg012 >> 2) & 0x01) ? "1" : "0", ((reg012 >> 2) & 0x01) ? "Enabled (1 port)"             : "Disabled (2 ports)");
        print_table_row("", "", "D1", "Full Port",               ((reg012 >> 1) & 0x01) ? "1" : "0", ((reg012 >> 1) & 0x01) ? "Enabled (Rx/Tx separated)"    : "Disabled (Mixed)");
        print_table_row("", "", "D0", "Full Duplex Swap Bit",    (reg012 & 0x01)        ? "1" : "0", (reg012 & 0x01)        ? "Enabled (Toggle Rx/Tx bits)"  : "Disabled");
    }

    /* Final Separator */
    print_separator();
    printf("\n");

    m2sdr_close_dev(conn);
}

/* AD9361 ENSM Dump */
/*-----------------*/

static const char* decode_cal_state(uint8_t state)
{
    switch (state) {
        case 0x0: return "Calibrations Done";
        case 0x1: return "Baseband DC Offset Cal";
        case 0x2: return "RF DC Offset Cal";
        case 0x3: return "Tx1 Quadrature Cal";
        case 0x4: return "Tx2 Quadrature Cal";
        case 0x5: return "Receiver Gain Step Cal";
        case 0x9: return "Baseband Cal Flush";
        case 0xA: return "RF Cal Flush";
        case 0xB: return "Tx Quad Cal Flush";
        case 0xC: return "Tx Power Detector Cal Flush";
        case 0xE: return "Rx Gain Step Cal Flush";
        case 0xF: return "Unknown";
        default: return "Reserved";
    }
}

static const char* decode_ensm_state(uint8_t state)
{
    switch (state) {
        case 0x0: return "Sleep (Clocks/BB PLL disabled)";
        case 0x1: return "Wait";
        case 0x5: return "Alert (Synthesizers enabled)";
        case 0x6: return "Tx (Tx signal chain enabled)";
        case 0x7: return "Tx Flush";
        case 0x8: return "Rx (Rx signal chain enabled)";
        case 0x9: return "Rx Flush";
        case 0xA: return "FDD (Tx and Rx enabled)";
        case 0xB: return "FDD Flush";
        default: return "Unknown";
    }
}



static void test_ad9361_ensm_dump(void)
{
    struct m2sdr_dev *conn = m2sdr_open_dev();
    void *handle = m2sdr_get_handle(conn);
    /* AD9361 SPI Init */
    m2sdr_ad9361_spi_init(handle, 0);
    uint8_t reg013 = m2sdr_ad9361_spi_read(handle, 0x013);
    uint8_t reg014 = m2sdr_ad9361_spi_read(handle, 0x014);
    uint8_t reg015 = m2sdr_ad9361_spi_read(handle, 0x015);
    uint8_t reg016 = m2sdr_ad9361_spi_read(handle, 0x016);
    uint8_t reg017 = m2sdr_ad9361_spi_read(handle, 0x017);
    printf("\e[1m[> AD9361 ENSM Dump:\e[0m\n");
    printf("--------------------\n");
    /* Separator */
    print_separator();
    /* Table Header */
    print_table_row("Register", "Hex", "Bits", "Field Name", "Value", "Decoding");
    /* Separator */
    print_separator();

    /* Register 0x013 */
    {
        char hex013[7];
        snprintf(hex013, sizeof(hex013), "0x%02X", reg013);
        print_table_row("0x013", hex013, "", "", "", "");
        print_table_row("", "", "D7", "Open",     ((reg013 >> 7) & 0x01) ? "1" : "0", "Reserved");
        print_table_row("", "", "D6", "Reserved", ((reg013 >> 6) & 0x01) ? "1" : "0", "Reserved");
        print_table_row("", "", "D5", "Reserved", ((reg013 >> 5) & 0x01) ? "1" : "0", "Reserved");
        print_table_row("", "", "D4", "Reserved", ((reg013 >> 4) & 0x01) ? "1" : "0", "Reserved");
        print_table_row("", "", "D3", "Reserved", ((reg013 >> 3) & 0x01) ? "1" : "0", "Reserved");
        print_table_row("", "", "D2", "Reserved", ((reg013 >> 2) & 0x01) ? "1" : "0", "Reserved");
        print_table_row("", "", "D1", "Reserved", ((reg013 >> 1) & 0x01) ? "1" : "0", "Reserved");
        print_table_row("", "", "D0", "FDD Mode", ((reg013 >> 0) & 0x01) ? "1" : "0", ((reg013 >> 0) & 0x01) ? "FDD" : "TDD");
    }
    /* Separator */
    print_separator();

    /* Register 0x014 */
    {
        char hex014[7];
        snprintf(hex014, sizeof(hex014), "0x%02X", reg014);
        print_table_row("0x014", hex014, "", "", "", "");
        print_table_row("", "", "D7", "Enable Rx Data Port for Cal", ((reg014 >> 7) & 0x01) ? "1" : "0", ((reg014 >> 7) & 0x01) ? "Enabled"             : "Disabled");
        print_table_row("", "", "D6", "Force Rx On",                 ((reg014 >> 6) & 0x01) ? "1" : "0", ((reg014 >> 6) & 0x01) ? "Force Rx State"      : "Normal");
        print_table_row("", "", "D5", "Force Tx On",                 ((reg014 >> 5) & 0x01) ? "1" : "0", ((reg014 >> 5) & 0x01) ? "Force Tx/FDD State"  : "Normal");
        print_table_row("", "", "D4", "ENSM Pin Control",            ((reg014 >> 4) & 0x01) ? "1" : "0", ((reg014 >> 4) & 0x01) ? "Pin Controlled"      : "SPI Controlled");
        print_table_row("", "", "D3", "Level Mode",                  ((reg014 >> 3) & 0x01) ? "1" : "0", ((reg014 >> 3) & 0x01) ? "Level"               : "Pulse");
        print_table_row("", "", "D2", "Force Alert State",           ((reg014 >> 2) & 0x01) ? "1" : "0", ((reg014 >> 2) & 0x01) ? "Force to Alert/Wait" : "Normal");
        print_table_row("", "", "D1", "Auto Gain Lock",              ((reg014 >> 1) & 0x01) ? "1" : "0", ((reg014 >> 1) & 0x01) ? "Enabled"             : "Disabled");
        print_table_row("", "", "D0", "To Alert",                    ((reg014 >> 0) & 0x01) ? "1" : "0", ((reg014 >> 0) & 0x01) ? "To Alert"            : "To Wait");
    }
    /* Separator */
    print_separator();

    /* Register 0x015 */
    {
        char hex015[7];
        snprintf(hex015, sizeof(hex015), "0x%02X", reg015);
        print_table_row("0x015", hex015, "", "", "", "");
        print_table_row("", "", "D7", "FDD External Control Enable", ((reg015 >> 7) & 0x01) ? "1" : "0", ((reg015 >> 7) & 0x01) ? "Enabled (Independent)" : "Disabled");
        print_table_row("", "", "D6", "Power Down Rx Synth",         ((reg015 >> 6) & 0x01) ? "1" : "0", ((reg015 >> 6) & 0x01) ? "Powered Down"          : "Normal");
        print_table_row("", "", "D5", "Power Down Tx Synth",         ((reg015 >> 5) & 0x01) ? "1" : "0", ((reg015 >> 5) & 0x01) ? "Powered Down"          : "Normal");
        print_table_row("", "", "D4", "TXNRX SPI Control",           ((reg015 >> 4) & 0x01) ? "1" : "0", ((reg015 >> 4) & 0x01) ? "TXNRX/ENRX Control"    : "ENRX/ENTX Control");
        print_table_row("", "", "D3", "Synth Pin Control Mode",      ((reg015 >> 3) & 0x01) ? "1" : "0", ((reg015 >> 3) & 0x01) ? "TXNRX Controls Synth"  : "Bit D4 Controls");
        print_table_row("", "", "D2", "Dual Synth Mode",             ((reg015 >> 2) & 0x01) ? "1" : "0", ((reg015 >> 2) & 0x01) ? "Both Synths Always On" : "Single Synth");
        print_table_row("", "", "D1", "Rx Synth Ready Mask",         ((reg015 >> 1) & 0x01) ? "1" : "0", ((reg015 >> 1) & 0x01) ? "Ignore VCO Cal"        : "Wait for Lock");
        print_table_row("", "", "D0", "Tx Synth Ready Mask",         ((reg015 >> 0) & 0x01) ? "1" : "0", ((reg015 >> 0) & 0x01) ? "Ignore VCO Cal"        : "Wait for Lock");
    }
    /* Separator */
    print_separator();

    /* Register 0x016 */
    {
        char hex016[7];
        snprintf(hex016, sizeof(hex016), "0x%02X", reg016);
        print_table_row("0x016", hex016, "", "", "", "");
        print_table_row("", "", "D7", "Rx BB Tune",       ((reg016 >> 7) & 0x01) ? "1" : "0", ((reg016 >> 7) & 0x01) ? "Start Rx BB Filter Cal" : "Idle");
        print_table_row("", "", "D6", "Tx BB Tune",       ((reg016 >> 6) & 0x01) ? "1" : "0", ((reg016 >> 6) & 0x01) ? "Start Tx BB Filter Cal" : "Idle");
        print_table_row("", "", "D5", "Must be 0",        ((reg016 >> 5) & 0x01) ? "1" : "0", ((reg016 >> 5) & 0x01) ? "Warning: Should be 0"   : "Clear");
        print_table_row("", "", "D4", "Tx Quad Cal",      ((reg016 >> 4) & 0x01) ? "1" : "0", ((reg016 >> 4) & 0x01) ? "Start Tx Quad Cal"      : "Idle");
        print_table_row("", "", "D3", "Rx Gain Step Cal", ((reg016 >> 3) & 0x01) ? "1" : "0", ((reg016 >> 3) & 0x01) ? "Start Rx Gain Step Cal" : "Idle");
        print_table_row("", "", "D2", "Must be 0",        ((reg016 >> 2) & 0x01) ? "1" : "0", ((reg016 >> 2) & 0x01) ? "Warning: Should be 0"   : "Clear");
        print_table_row("", "", "D1", "DC Cal RF Start",  ((reg016 >> 1) & 0x01) ? "1" : "0", ((reg016 >> 1) & 0x01) ? "Start RF DC Cal"        : "Idle");
        print_table_row("", "", "D0", "DC Cal BB Start",  ((reg016 >> 0) & 0x01) ? "1" : "0", ((reg016 >> 0) & 0x01) ? "Start BB DC Cal"        : "Idle");
    }
    /* Separator */
    print_separator();

    /* Register 0x017 */
    {
        char hex017[7];
        snprintf(hex017, sizeof(hex017), "0x%02X", reg017);
        print_table_row("0x017", hex017, "", "", "", "");
        char cal_val[6];
        snprintf(cal_val, sizeof(cal_val), "0x%X", (reg017 >> 4) & 0x0F);
        print_table_row("", "", "D7:4", "Cal Sequence State", cal_val, decode_cal_state((reg017 >> 4) & 0x0F));
        char ensm_val[6];
        snprintf(ensm_val, sizeof(ensm_val), "0x%X", reg017 & 0x0F);
        print_table_row("", "", "D3:0", "ENSM State", ensm_val, decode_ensm_state(reg017 & 0x0F));
    }

    /* Final Separator */
    print_separator();
    printf("\n");

    m2sdr_close_dev(conn);
}

/* Info */
/*------*/

/* Returns false on a board without ICAP (its registers read 0). */
static bool icap_read(void *conn, uint32_t reg, uint32_t *value)
{
    int timeout_ms = 100;

    m2sdr_write32(conn, CSR_ICAP_ADDR_ADDR, reg);
    m2sdr_write32(conn, CSR_ICAP_READ_ADDR, 1);
    while (m2sdr_read32(conn, CSR_ICAP_DONE_ADDR) == 0) {
        if (timeout_ms-- == 0)
            return false;
        usleep(1000);
    }
    m2sdr_write32(conn, CSR_ICAP_READ_ADDR, 0);
    *value = m2sdr_read32(conn, CSR_ICAP_DATA_ADDR);
    return true;
}

static void info(void)
{
    unsigned char soc_identifier[256];

    struct m2sdr_dev *conn = m2sdr_open_dev();
    void *handle = m2sdr_get_handle(conn);

    printf("\e[1m[> SoC Info:\e[0m\n");
    printf("------------\n");

    if (m2sdr_get_identifier(conn, (char *)soc_identifier, sizeof(soc_identifier)) != M2SDR_ERR_OK) {
        fprintf(stderr,
            "Failed to read SoC identifier. If this is PCIe after loading a "
            "new bitstream, rescan the PCIe bus/driver before using the board.\n");
        m2sdr_close_dev(conn);
        exit(1);
    }
    printf("SoC Identifier   : %s.\n", soc_identifier);

#ifdef CSR_CAPABILITY_BASE
    struct m2sdr_capabilities caps;
    if (m2sdr_get_capabilities(conn, &caps) != 0) {
        fprintf(stderr, "Failed to read capabilities\n");
        m2sdr_close_dev(conn);
        exit(1);
    }
    int major = caps.api_version >> 16;
    int minor = caps.api_version & 0xffff;
    printf("API Version      : %d.%d\n", major, minor);

    bool pcie_enabled = (caps.features >> CSR_CAPABILITY_FEATURES_PCIE_OFFSET) & ((1 << CSR_CAPABILITY_FEATURES_PCIE_SIZE) - 1);
    bool eth_enabled  = (caps.features >> CSR_CAPABILITY_FEATURES_ETH_OFFSET)  & ((1 << CSR_CAPABILITY_FEATURES_ETH_SIZE)  - 1);
    bool sata_enabled = (caps.features >> CSR_CAPABILITY_FEATURES_SATA_OFFSET) & ((1 << CSR_CAPABILITY_FEATURES_SATA_SIZE) - 1);
    bool gpio_enabled = (caps.features >> CSR_CAPABILITY_FEATURES_GPIO_OFFSET) & ((1 << CSR_CAPABILITY_FEATURES_GPIO_SIZE) - 1);
    bool wr_enabled   = (caps.features >> CSR_CAPABILITY_FEATURES_WR_OFFSET)   & ((1 << CSR_CAPABILITY_FEATURES_WR_SIZE)   - 1);
    bool jtagbone_enabled = (caps.features >> CSR_CAPABILITY_FEATURES_JTAGBONE_OFFSET) & ((1 << CSR_CAPABILITY_FEATURES_JTAGBONE_SIZE) - 1);
#ifdef CSR_CAPABILITY_FEATURES_ETH_PTP_OFFSET
    bool eth_ptp_enabled =
        ((caps.features >> CSR_CAPABILITY_FEATURES_ETH_PTP_OFFSET) &
         ((1 << CSR_CAPABILITY_FEATURES_ETH_PTP_SIZE) - 1)) != 0;
#else
    bool eth_ptp_enabled = false;
#endif
#ifdef CSR_CAPABILITY_FEATURES_ETH_PTP_RFIC_CLOCK_OFFSET
    bool eth_ptp_rfic_clock_enabled =
        ((caps.features >> CSR_CAPABILITY_FEATURES_ETH_PTP_RFIC_CLOCK_OFFSET) &
         ((1 << CSR_CAPABILITY_FEATURES_ETH_PTP_RFIC_CLOCK_SIZE) - 1)) != 0;
#else
    bool eth_ptp_rfic_clock_enabled = false;
#endif
#ifdef CSR_CAPABILITY_FEATURES_USB3_OFFSET
    bool usb3_enabled =
        ((caps.features >> CSR_CAPABILITY_FEATURES_USB3_OFFSET) &
         ((1 << CSR_CAPABILITY_FEATURES_USB3_SIZE) - 1)) != 0;
#else
    bool usb3_enabled = false;
#endif
#ifdef CSR_CAPABILITY_FEATURES_DFX_OFFSET
    bool dfx_enabled =
        ((caps.features >> CSR_CAPABILITY_FEATURES_DFX_OFFSET) &
         ((1 << CSR_CAPABILITY_FEATURES_DFX_SIZE) - 1)) != 0;
#else
    bool dfx_enabled = false;
#endif

    {
        int variant = (caps.board_info >> CSR_CAPABILITY_BOARD_INFO_VARIANT_OFFSET) & ((1 << CSR_CAPABILITY_BOARD_INFO_VARIANT_SIZE) - 1);
        const char *variant_str[] = {"M.2", "Baseboard", "RPI5Hat", "Other"};
        const char *variant_name  = (variant < 4) ? variant_str[variant] : "Unknown";
        printf("Board:\n");
#ifdef CSR_CAPABILITY_BOARD_ADDR
        /* Board register (reads 0 on gateware without it). */
        uint32_t board = m2sdr_read32(conn, CSR_CAPABILITY_BOARD_ADDR);
        if (board != 0 && board != 0xffffffffu) {
#define BOARD_FIELD(_f) ((board >> CSR_CAPABILITY_BOARD_##_f##_OFFSET) & ((1u << CSR_CAPABILITY_BOARD_##_f##_SIZE) - 1))
            unsigned board_id  = BOARD_FIELD(BOARD_ID);
            unsigned rfic_type = BOARD_FIELD(RFIC_TYPE);
            const char *board_name = m2sdr_board_name(board_id);
            if (board_name)
                printf("  Board          : %s (revision %u)\n", board_name, BOARD_FIELD(REVISION));
            else
                printf("  Board          : 0x%02x%s (revision %u)\n", board_id,
                    (board_id >= 0x80) ? ", outside this repository" : "", BOARD_FIELD(REVISION));
            if (rfic_type == 0x0)
                printf("  RFIC           : %u x AD9361, %u-bit samples\n",
                    BOARD_FIELD(RFIC_COUNT), BOARD_FIELD(SAMPLE_BITS));
            else {
                /* Name of the registered backend, else the type. */
                struct m2sdr_rfic_info rfic_info;
                if (m2sdr_get_rfic_info(conn, &rfic_info) == M2SDR_ERR_OK)
                    printf("  RFIC           : %u x %s, %u-bit samples\n", BOARD_FIELD(RFIC_COUNT),
                        rfic_info.name, BOARD_FIELD(SAMPLE_BITS));
                else
                    printf("  RFIC           : %u x type 0x%x%s, %u-bit samples\n", BOARD_FIELD(RFIC_COUNT),
                        rfic_type, (rfic_type >= 0x8) ? " (outside this repository)" : "", BOARD_FIELD(SAMPLE_BITS));
            }
            if (BOARD_FIELD(FPGA_INDEX) != 0)
                printf("  FPGA Index     : %u\n", BOARD_FIELD(FPGA_INDEX));
#undef BOARD_FIELD
#ifdef CSR_CAPABILITY_CHAINS_ADDR
            /* Chains register (reads 0 on gateware without it: one chain). */
            uint32_t chains = m2sdr_read32(conn, CSR_CAPABILITY_CHAINS_ADDR);
            unsigned chain_count = (chains >> CSR_CAPABILITY_CHAINS_COUNT_OFFSET) & ((1u << CSR_CAPABILITY_CHAINS_COUNT_SIZE) - 1);
            if (chains != 0xffffffffu && chain_count > 1)
                printf("  Chains         : %u (%u per RFIC)\n", chain_count,
                    (chains >> CSR_CAPABILITY_CHAINS_RFIC_STREAMS_OFFSET) & ((1u << CSR_CAPABILITY_CHAINS_RFIC_STREAMS_SIZE) - 1));
#endif
        }
#endif
        printf("  Variant        : %s\n", variant_name);
    }

    printf("Features:\n");
    printf("  PCIe           : %s\n", pcie_enabled ? "Yes" : "No");
    printf("  Ethernet       : %s\n", eth_enabled  ? "Yes" : "No");
    printf("  SATA           : %s\n", sata_enabled ? "Yes" : "No");
    printf("  USB3           : %s\n", usb3_enabled ? "Yes" : "No");
    printf("  GPIO           : %s\n", gpio_enabled ? "Yes" : "No");
    printf("  White Rabbit   : %s\n", wr_enabled   ? "Yes" : "No");
    printf("  JTAGBone       : %s\n", jtagbone_enabled ? "Yes" : "No");
    printf("  Ethernet PTP   : %s\n", eth_ptp_enabled ? "Yes" : "No");
    printf("  PTP RFIC Clock : %s\n", eth_ptp_rfic_clock_enabled ? "Yes" : "No");
#ifdef CSR_CAPABILITY_FEATURES_RFIC_OVERSAMPLING_OFFSET
    bool rfic_oversampling_enabled =
        (caps.features >> CSR_CAPABILITY_FEATURES_RFIC_OVERSAMPLING_OFFSET) &
        ((1 << CSR_CAPABILITY_FEATURES_RFIC_OVERSAMPLING_SIZE) - 1);
    printf("  Oversampling   : %s\n", rfic_oversampling_enabled ? "Yes (128-bit, 2T2R@122.88)" : "No");
#endif
    printf("  DFX Datapath   : %s\n", dfx_enabled ? "Yes" : "No");

    if (pcie_enabled) {
        int pcie_speed = (caps.pcie_config >> CSR_CAPABILITY_PCIE_CONFIG_SPEED_OFFSET) & ((1 << CSR_CAPABILITY_PCIE_CONFIG_SPEED_SIZE) - 1);
        int pcie_lanes = (caps.pcie_config >> CSR_CAPABILITY_PCIE_CONFIG_LANES_OFFSET) & ((1 << CSR_CAPABILITY_PCIE_CONFIG_LANES_SIZE) - 1);
        bool pcie_ptm  = (caps.pcie_config >> CSR_CAPABILITY_PCIE_CONFIG_PTM_OFFSET)   & ((1 << CSR_CAPABILITY_PCIE_CONFIG_PTM_SIZE) - 1);
        const char *pcie_speed_str[] = {"Gen1", "Gen2", "Gen3", "Gen4"};
        const char *pcie_lanes_str[] = {"x1", "x2", "x4", "x8"};
        printf("  PCIe Speed     : %s\n", pcie_speed_str[pcie_speed]);
        printf("  PCIe Lanes     : %s\n", pcie_lanes_str[pcie_lanes]);
        printf("  PCIe PTM       : %s\n", pcie_ptm ? "Enabled" : "Disabled");
#ifdef CSR_CAPABILITY_PCIE_CONFIG_DMAS_OFFSET
        /* DMA channels minus one (0 on gateware without the field: one channel). */
        int pcie_dmas = 1 + ((caps.pcie_config >> CSR_CAPABILITY_PCIE_CONFIG_DMAS_OFFSET) & ((1 << CSR_CAPABILITY_PCIE_CONFIG_DMAS_SIZE) - 1));
        printf("  PCIe DMAs      : %d\n", pcie_dmas);
#endif
    }

    if (eth_enabled) {
        int eth_speed = (caps.eth_config >> CSR_CAPABILITY_ETH_CONFIG_SPEED_OFFSET) & ((1 << CSR_CAPABILITY_ETH_CONFIG_SPEED_SIZE) - 1);
        const char *eth_speed_str[] = {"1Gbps", "2.5Gbps", "5Gbps", "Reserved"};
        printf("  Ethernet Speed : %s\n", eth_speed_str[eth_speed & 0x3]);
        {
            int eth_sfp  = (caps.board_info >> CSR_CAPABILITY_BOARD_INFO_ETH_SFP_OFFSET) & ((1 << CSR_CAPABILITY_BOARD_INFO_ETH_SFP_SIZE) - 1);
            printf("  Ethernet SFP   : %d\n", eth_sfp);
        }
        if (eth_ptp_enabled) {
            struct m2sdr_ptp_status ptp_status;
            if (m2sdr_get_ptp_status(conn, &ptp_status) == 0)
                ptp_print_status_summary(&ptp_status);
        }
    }

    if (sata_enabled) {
        int sata_gen = (caps.sata_config >> CSR_CAPABILITY_SATA_CONFIG_GEN_OFFSET) & ((1 << CSR_CAPABILITY_SATA_CONFIG_GEN_SIZE) - 1);
        const char *sata_gen_str[] = {"Gen1", "Gen2", "Gen3"};
        printf("  SATA Gen       : %s\n", sata_gen_str[sata_gen]);
        int sata_mode = (caps.sata_config >> CSR_CAPABILITY_SATA_CONFIG_MODE_OFFSET) & ((1 << CSR_CAPABILITY_SATA_CONFIG_MODE_SIZE) - 1);
        const char *sata_mode_str[] = {"Read-only", "Write-only", "Read+Write", "Reserved"};
        const char *sata_mode_name = (sata_mode < 4) ? sata_mode_str[sata_mode] : "Unknown";
        printf("  SATA Mode      : %s\n", sata_mode_name);
        {
            struct m2sdr_sata_info sata_info;
            int sata_rc = m2sdr_get_sata_info(conn, &sata_info, 1000);
            if (sata_rc == M2SDR_ERR_OK) {
                printf("  SATA PHY       : %s (status=0x%08" PRIx32 ")\n",
                    sata_info.phy_ready ? "Ready" : "Not ready",
                    sata_info.phy_status);
                printf("  SATA Disk      : %s\n",
                    sata_info.drive_present ? "Present" : "Not present");
                if (sata_info.drive_present) {
                    char capacity[32];
                    format_capacity(capacity, sizeof(capacity),
                        sata_info.sector_count,
                        sata_info.logical_sector_size ? sata_info.logical_sector_size : 512);
                    printf("  SATA Model     : %s\n", sata_info.model[0] ? sata_info.model : "Unknown");
                    printf("  SATA Serial    : %s\n", sata_info.serial[0] ? sata_info.serial : "Unknown");
                    printf("  SATA Firmware  : %s\n", sata_info.firmware[0] ? sata_info.firmware : "Unknown");
                    printf("  SATA Sectors   : %" PRIu64 "\n", sata_info.sector_count);
                    printf("  SATA Sector Sz : %" PRIu32 " bytes\n",
                        sata_info.logical_sector_size ? sata_info.logical_sector_size : 512);
                    printf("  SATA Capacity  : %s\n", capacity);
                }
            } else if (sata_rc == M2SDR_ERR_UNSUPPORTED) {
                printf("  SATA Disk      : Identify CSR not present\n");
            } else {
                printf("  SATA Disk      : Identify failed (%s)\n", m2sdr_strerror(sata_rc));
            }
        }
    }

    if (wr_enabled) {
        int wr_sfp   = (caps.board_info >> CSR_CAPABILITY_BOARD_INFO_WR_SFP_OFFSET)  & ((1 << CSR_CAPABILITY_BOARD_INFO_WR_SFP_SIZE)  - 1);
        printf("  WR SFP         : %d\n", wr_sfp);
    }
#endif
    printf("\n");

    printf("\e[1m[> FPGA Info:\e[0m\n");
    printf("-------------\n");

#ifdef CSR_DNA_BASE
    uint64_t dna;
    if (m2sdr_get_fpga_dna(conn, &dna) == M2SDR_ERR_OK)
        printf("FPGA DNA         : 0x%016" PRIx64 "\n", dna);
#endif
#ifdef CSR_XADC_BASE
    struct m2sdr_fpga_sensors sensors;
    if (m2sdr_get_fpga_sensors(conn, &sensors) == M2SDR_ERR_OK) {
        printf("FPGA Temperature : %0.1f °C\n", sensors.temperature_c);
        if (sensors.vccint_v > 0) {
            printf("FPGA VCC-INT     : %0.2f V\n",  sensors.vccint_v);
            printf("FPGA VCC-AUX     : %0.2f V\n",  sensors.vccaux_v);
            printf("FPGA VCC-BRAM    : %0.2f V\n",  sensors.vccbram_v);
        }
    }
#endif
#ifdef CSR_ICAP_BASE
    uint32_t status;
    if (icap_read(conn, ICAP_BOOTSTS_REG, &status))
        printf("FPGA Status      : %s\n", (status & ICAP_BOOTSTS_FALLBACK)? "Fallback" : "Operational");
#endif
    printf("\n");

#ifdef CSR_SI5351_BASE
    if (m2sdr_board_has_si5351(conn)) {
        printf("\e[1m[> SI5351 Info:\e[0m\n");
        printf("---------------\n");
        if (m2sdr_si5351_i2c_check_litei2c(handle)) {
            bool si5351_present = m2sdr_si5351_i2c_poll(handle, SI5351_I2C_ADDR);
            printf("SI5351 Presence  : %s\n", si5351_present ? "Yes" : "No");
            if (si5351_present) {
                uint8_t status;
                uint32_t control = m2sdr_read32(conn, CSR_SI5351_CONTROL_ADDR);
                bool si5351c = ((control >> CSR_SI5351_CONTROL_VERSION_OFFSET) & ((1u << CSR_SI5351_CONTROL_VERSION_SIZE) - 1u)) != 0;
                bool clkin_ufl = ((control >> CSR_SI5351_CONTROL_CLKIN_SRC_OFFSET) & ((1u << CSR_SI5351_CONTROL_CLKIN_SRC_SIZE) - 1u)) != 0;
                const char *configured_mode = si5351c ? (clkin_ufl ? "SI5351C / 10MHz from uFL" : "SI5351C / 10MHz from FPGA") : "SI5351B / internal XO";

                printf("Configured Mode  : %s\n", configured_mode);

                m2sdr_si5351_i2c_read(handle, SI5351_I2C_ADDR, 0x00, &status, 1, true);
                printf("Device Status    : 0x%02x\n", status);
                printf("  SYS_INIT       : %s\n", (status & 0x80) ? "Initializing"   : "Ready");
                printf("  LOL_B          : %s\n", (status & 0x40) ? "Unlocked"       : "Locked");
                printf("  LOL_A          : %s\n", (status & 0x20) ? "Unlocked"       : "Locked");
                printf("  LOS            : %s\n", (status & 0x10) ? "Loss of Signal" : "Valid Signal");
                printf("  REVID          : 0x%01x\n", status & 0x03);

                uint8_t rev;
                m2sdr_si5351_i2c_read(handle, SI5351_I2C_ADDR, 0x0F, &rev, 1, true);
                printf("PLL Input Source : 0x%02x\n", rev);
                printf("  PLLB_SRC       : %s\n", (rev & 0x08) ? "CLKIN" : "XTAL");
                printf("  PLLA_SRC       : %s\n", (rev & 0x04) ? "CLKIN" : "XTAL");
            }
        } else {
            printf("Old gateware detected: SI5351 Software I2C access is not supported. Please update gateware.\n");
        }
        printf("\n");
    }
#endif

    struct m2sdr_rfic_info rfic;
    if (m2sdr_get_rfic_info(conn, &rfic) == M2SDR_ERR_OK && rfic.type == M2SDR_RFIC_AD9361) {
        printf("\e[1m[> AD9361 Info:\e[0m\n");
        printf("---------------\n");
        m2sdr_ad9361_spi_init(handle, 0);
        uint16_t product_id = m2sdr_ad9361_spi_read(handle, REG_PRODUCT_ID);
        bool ad9361_present = (product_id == 0xa);
        printf("AD9361 Presence    : %s\n", ad9361_present ? "Yes" : "No");
        if (ad9361_present) {
            printf("AD9361 Product ID  : %04x \n", product_id);
            /* The sensor runs on the AuxADC, which stays powered down until m2sdr_rf initializes the RFIC. */
            if (m2sdr_ad9361_spi_read(handle, REG_AUXADC_CONFIG) & AUXADC_POWER_DOWN)
                printf("AD9361 Temperature : n/a (RFIC not initialized, run m2sdr_rf)\n");
            else
                printf("AD9361 Temperature : %0.1f °C\n",
                    (double)DIV_ROUND_CLOSEST(m2sdr_ad9361_spi_read(handle, REG_TEMPERATURE) * 1000000, 1140)/1000);
        }
    }

    printf("\n\e[1m[> Board Time:\e[0m\n");
    printf("--------------\n");
    uint32_t ctrl = m2sdr_read32(conn, CSR_TIME_GEN_CONTROL_ADDR);
    m2sdr_write32(conn, CSR_TIME_GEN_CONTROL_ADDR, ctrl | 0x2);
    m2sdr_write32(conn, CSR_TIME_GEN_CONTROL_ADDR, ctrl & ~0x2);
    uint64_t ts    = (
        ((uint64_t) m2sdr_read32(conn, CSR_TIME_GEN_READ_TIME_ADDR + 0)) << 32 |
        ((uint64_t) m2sdr_read32(conn, CSR_TIME_GEN_READ_TIME_ADDR + 4)) <<  0
    );
    time_t seconds = ts / 1000000000ULL;
    uint32_t ms    = (ts % 1000000000ULL) / 1000000;
    struct tm tm;
    gmtime_r(&seconds, &tm);
    char time_str[64];
    strftime(time_str, sizeof(time_str), "%Y-%m-%d %H:%M:%S", &tm);
    printf("Board Time : %s.%03u UTC\n", time_str, ms);

    m2sdr_close_dev(conn);
}

/* The board time counts from FPGA power-on until set; set it from the host's UTC clock. */
static void time_set(void)
{
    struct m2sdr_dev *conn = m2sdr_open_dev();
    struct timespec host;
    uint64_t board_ns = 0;
    int64_t host_ns;
    int rc;

    clock_gettime(CLOCK_REALTIME, &host);
    rc = m2sdr_set_time(conn, (uint64_t)host.tv_sec * 1000000000ULL + (uint64_t)host.tv_nsec);
    if (rc == M2SDR_ERR_OK)
        rc = m2sdr_get_time(conn, &board_ns);
    clock_gettime(CLOCK_REALTIME, &host);
    if (rc != M2SDR_ERR_OK) {
        fprintf(stderr, "Could not set the board time: %s%s\n", m2sdr_strerror(rc),
            rc == M2SDR_ERR_STATE ? " (Ethernet PTP disciplines the board time)" : "");
        exit(1);
    }
    host_ns = (int64_t)host.tv_sec * 1000000000LL + host.tv_nsec;
    printf("Board time set from the host clock (board - host after readback: %+.3f ms).\n",
        (double)((int64_t)board_ns - host_ns) / 1e6);
    m2sdr_close_dev(conn);
}

static void list_devices(void)
{
    struct m2sdr_discovered_device devices[16];
    size_t count = 0;
    int rc;

    rc = m2sdr_get_device_list_ex(NULL, devices,
                                  sizeof(devices) / sizeof(devices[0]),
                                  &count);
    if (rc != M2SDR_ERR_OK) {
        fprintf(stderr, "Device discovery failed: %s\n", m2sdr_strerror(rc));
        exit(1);
    }

    if (count == 0) {
        printf("No M2SDR devices found.\n");
        return;
    }

    for (size_t i = 0; i < count; i++) {
        printf("Device %zu:\n", i);
        printf("  dev_id         : %s\n", devices[i].addr.identifier);
        printf("  transport      : %s\n", devices[i].info.transport);
        printf("  path           : %s\n", devices[i].info.path);
        printf("  serial         : %s\n", devices[i].info.serial);
        printf("  identification : %s\n", devices[i].info.identification);
    }
}


/* FPGA Reg Access */
/*-----------------*/

static void test_reg_write(uint32_t offset, uint32_t value)
{
    struct m2sdr_dev *conn = m2sdr_open_dev();

    m2sdr_write32(conn, offset, value);
    printf("Wrote 0x%08x to reg 0x%08x\n", value, offset);

    m2sdr_close_dev(conn);
}

static void test_reg_read(uint32_t offset)
{
    uint32_t value;

    struct m2sdr_dev *conn = m2sdr_open_dev();

    value = m2sdr_read32(conn, offset);
    printf("Reg 0x%08x: 0x%08x\n", offset, value);

    m2sdr_close_dev(conn);
}

/* Scratch */
/*---------*/

void scratch_test(void)
{
    printf("\e[1m[> Scratch register test:\e[0m\n");
    printf("-------------------------\n");

    struct m2sdr_dev *conn = m2sdr_open_dev();

    /* Write to scratch register. */
    printf("Write 0x12345678 to Scratch register:\n");
    m2sdr_write32(conn, CSR_CTRL_SCRATCH_ADDR, 0x12345678);
    printf("Read: 0x%08x\n", m2sdr_read32(conn, CSR_CTRL_SCRATCH_ADDR));

    /* Read from scratch register. */
    printf("Write 0xdeadbeef to Scratch register:\n");
    m2sdr_write32(conn, CSR_CTRL_SCRATCH_ADDR, 0xdeadbeef);
    printf("Read: 0x%08x\n", m2sdr_read32(conn, CSR_CTRL_SCRATCH_ADDR));

    m2sdr_close_dev(conn);
}

/* SPI Flash */
/*-----------*/

#ifdef CSR_FLASH_BASE

#ifdef FLASH_WRITE

static void flash_progress(void *opaque, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vprintf(fmt, ap);
    fflush(stdout);
    va_end(ap);
}

static void flash_program(uint32_t base, const uint8_t *buf1, int size1)
{
    struct m2sdr_dev *conn = m2sdr_open_dev();
    void *handle = m2sdr_get_handle(conn);
    uint32_t size;
    uint8_t *buf;
    int sector_size;
    int errors;

    /* Get flash sector size and pad size to it. */
    sector_size = m2sdr_flash_get_erase_block_size(handle);
    size = ((size1 + sector_size - 1) / sector_size) * sector_size;

    /* Alloc buffer and copy data to it. */
    buf = calloc(1, size);
    if (!buf) {
        fprintf(stderr, "%d: alloc failed\n", __LINE__);
        exit(1);
    }
    memcpy(buf, buf1, size1);

    /* Program flash. */
    printf("Programming (%d bytes at 0x%08x)...\n", size, base);
    errors = m2sdr_flash_write(handle, buf, base, size, flash_progress, NULL);
    if (errors) {
        printf("Failed %d errors.\n", errors);
        exit(1);
    } else {
        printf("Success.\n");
    }

    /* Free buffer and close connection. */
    free(buf);
    m2sdr_close_dev(conn);
}

/* Size of a bitstream image in the SPI Flash (offset of the operational image): from the
 * gateware when it reports it (it differs between boards), else from soc.h. */
static uint32_t flash_image_size(void)
{
#ifdef CSR_CAPABILITY_FLASH_IMAGE_SIZE_ADDR
    struct m2sdr_dev *conn = m2sdr_open_dev();
    uint32_t size = m2sdr_read32(conn, CSR_CAPABILITY_FLASH_IMAGE_SIZE_ADDR);
    m2sdr_close_dev(conn);
    if (size != 0 && size != 0xffffffffu)
        return size;
#endif
    return CONFIG_FLASH_IMAGE_SIZE;
}

static void flash_write(const char *filename, uint32_t offset)
{
    uint8_t *data;
    int size;
    FILE * f;

    /* Open data source file. */
    f = fopen(filename, "rb");
    if (!f) {
        perror(filename);
        exit(1);
    }

    /* Get size, alloc buffer and copy data to it. */
    fseek(f, 0L, SEEK_END);
    size = ftell(f);
    fseek(f, 0L, SEEK_SET);
    data = malloc(size);
    if (!data) {
        fprintf(stderr, "%d: malloc failed\n", __LINE__);
        exit(1);
    }
    ssize_t ret = fread(data, size, 1, f);
    fclose(f);

    /* Program file to flash */
    if (ret != 1)
        perror(filename);
    else
        flash_program(offset, data, size);

    /* Free buffer */
    free(data);
}

#endif /* FLASH_WRITE */

static void flash_read(const char *filename, uint32_t size, uint32_t offset)
{
    struct m2sdr_dev *conn = m2sdr_open_dev();
    void *handle = m2sdr_get_handle(conn);
    FILE * f;
    uint32_t sector_size;
    uint8_t *buf;
    uint32_t i;

    /* Open data destination file. */
    f = fopen(filename, "wb");
    if (!f) {
        perror(filename);
        exit(1);
    }

    /* Get flash sector size. */
    sector_size = m2sdr_flash_get_erase_block_size(handle);
    buf = malloc(sector_size);
    if (!buf) {
        fprintf(stderr, "%d: malloc failed\n", __LINE__);
        exit(1);
    }

    /* Read flash a sector at a time and write to destination file. */
    for (i = 0; i < size; i += sector_size) {
        uint32_t n = size - i < sector_size ? size - i : sector_size;

        printf("Reading 0x%08x\r", offset + i);
        fflush(stdout);
        if (m2sdr_flash_read_range(handle, offset + i, buf, n) != 0) {
            fprintf(stderr, "\nflash read failed @0x%08x\n", offset + i);
            exit(1);
        }
        fwrite(buf, 1, n, f);
    }
    printf("\n");

    /* Close destination file and connection. */
    free(buf);
    fclose(f);
    m2sdr_close_dev(conn);
}

static void flash_reload(void)
{
    struct m2sdr_dev *conn = m2sdr_open_dev();

    /* Reload FPGA through ICAP.*/
    m2sdr_write32(conn, CSR_ICAP_ADDR_ADDR, ICAP_CMD_REG);
    m2sdr_write32(conn, CSR_ICAP_DATA_ADDR, ICAP_CMD_IPROG);
    m2sdr_write32(conn, CSR_ICAP_WRITE_ADDR, 1);

    /* Notice user to reboot/rescan the hardware.*/
    printf("===========================================================================\n");
    printf("= PLEASE REBOOT YOUR HARDWARE OR RESCAN PCIe BUS TO USE NEW FPGA GATEWARE =\n");
    printf("===========================================================================\n");

    m2sdr_close_dev(conn);
}

#endif /* CSR_FLASH_BASE */

/* Dynamic Function eXchange */
/*----------------------------*/

#ifdef CSR_ICAP_BITSTREAM_DATA_ADDR

#define DFX_STATUS_BUSY      (1u << CSR_ICAP_BITSTREAM_STATUS_BUSY_OFFSET)
#define DFX_STATUS_DONE      (1u << CSR_ICAP_BITSTREAM_STATUS_DONE_OFFSET)
#define DFX_STATUS_ISOLATED  (1u << CSR_ICAP_BITSTREAM_STATUS_ISOLATED_OFFSET)
#define DFX_STATUS_READY     (1u << CSR_ICAP_BITSTREAM_STATUS_READY_OFFSET)

#define DFX_CONTROL_START    (1u << CSR_ICAP_BITSTREAM_CONTROL_START_OFFSET)
#define DFX_CONTROL_FINISH   (1u << CSR_ICAP_BITSTREAM_CONTROL_FINISH_OFFSET)
#define DFX_CONTROL_RELEASE  (1u << CSR_ICAP_BITSTREAM_CONTROL_RELEASE_OFFSET)

static uint16_t dfx_be16(const uint8_t *p)
{
    return ((uint16_t)p[0] << 8) | p[1];
}

static uint32_t dfx_be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8)  |  (uint32_t)p[3];
}

static bool dfx_is_bit_filename(const char *filename)
{
    const char *suffix = strrchr(filename, '.');
    return suffix && !strcasecmp(suffix, ".bit");
}

/* Return the raw configuration payload embedded in a Vivado .bit file and
 * whether its design field marks it as a partial bitstream. */
static bool dfx_bit_payload(const uint8_t *data, size_t size,
                            const uint8_t **payload, size_t *payload_size,
                            bool *partial, uint32_t *user_id)
{
    static const char partial_tag[] = "PARTIAL=TRUE";
    static const char userid_tag[]  = "UserID=";

    size_t pos = 0;
    uint16_t length;
    uint8_t tag;

    if (size < 4)
        return false;
    length = dfx_be16(data + pos);
    pos += 2;
    if ((length == 0) || (length > size - pos))
        return false;
    pos += length;

    if (size - pos < 3)
        return false;
    length = dfx_be16(data + pos);
    pos += 2;
    if ((length != 1) || (length > size - pos))
        return false;
    tag = data[pos++];
    *partial = false;
    *user_id = 0xffffffff; /* Vivado's default: the build did not set one. */

    for (;;) {
        if (tag == 'e') {
            uint32_t bitstream_size;
            if (size - pos < 4)
                return false;
            bitstream_size = dfx_be32(data + pos);
            pos += 4;
            if ((bitstream_size == 0) || (bitstream_size > size - pos))
                return false;
            *payload = data + pos;
            *payload_size = bitstream_size;
            return true;
        }

        if ((tag < 'a') || (tag > 'd') || (size - pos < 2))
            return false;
        length = dfx_be16(data + pos);
        pos += 2;
        if (length > size - pos)
            return false;
        if (tag == 'a') {
            for (size_t i = 0; i + sizeof(partial_tag) - 1 <= length; i++)
                if (!memcmp(data + pos + i, partial_tag, sizeof(partial_tag) - 1))
                    *partial = true;
            /* Vivado writes "UserID=0XFFFFFFFF" by default and "UserID=C39A50F9" for a set one:
             * strtoul takes both, and stops at the ';' that ends the value. */
            for (size_t i = 0; i + sizeof(userid_tag) - 1 < length; i++)
                if (!memcmp(data + pos + i, userid_tag, sizeof(userid_tag) - 1)) {
                    char hex[11] = {0};
                    size_t n = length - i - (sizeof(userid_tag) - 1);
                    memcpy(hex, data + pos + i + sizeof(userid_tag) - 1, n < 10 ? n : 10);
                    *user_id = (uint32_t)strtoul(hex, NULL, 16);
                }
        }
        pos += length;
        if (pos == size)
            return false;
        tag = data[pos++];
    }
}

static uint8_t *dfx_read_file(const char *filename, size_t *size)
{
    FILE *f;
    long file_size;
    uint8_t *data;

    f = fopen(filename, "rb");
    if (!f) {
        perror(filename);
        return NULL;
    }
    if ((fseek(f, 0, SEEK_END) != 0) || ((file_size = ftell(f)) <= 0) ||
        (fseek(f, 0, SEEK_SET) != 0)) {
        fprintf(stderr, "Unable to determine size of '%s'\n", filename);
        fclose(f);
        return NULL;
    }
    data = malloc((size_t)file_size);
    if (!data) {
        fprintf(stderr, "Unable to allocate %ld bytes for '%s'\n", file_size, filename);
        fclose(f);
        return NULL;
    }
    if (fread(data, 1, (size_t)file_size, f) != (size_t)file_size) {
        fprintf(stderr, "Unable to read '%s'\n", filename);
        free(data);
        fclose(f);
        return NULL;
    }
    fclose(f);
    *size = (size_t)file_size;
    return data;
}

static const char *dfx_rm_name(uint32_t rm_id)
{
    switch (rm_id) {
    case 0: return "passthrough";
    case 1: return "loopback";
    case 2: return "channel_swap";
    default: return "unknown";
    }
}

/* Open the board and identify its static design: FNV-1a of the SoC identifier, which holds the
 * build time (dfx_static_id() of gateware/dfx.py; USERID of the bitstreams of that build). Refuses
 * an image without the DFX datapath: its registers are not there. */
static struct m2sdr_dev *dfx_open(uint32_t *static_id, char *ident, size_t ident_size)
{
    struct m2sdr_dev *conn = m2sdr_open_dev();
    struct m2sdr_capabilities caps;

    if (m2sdr_get_capabilities(conn, &caps) != 0 ||
        m2sdr_get_identifier(conn, ident, ident_size) != M2SDR_ERR_OK) {
        fprintf(stderr, "Failed to read the capabilities and the identifier of the board\n");
        m2sdr_close_dev(conn);
        exit(1);
    }
    if (!((caps.features >> CSR_CAPABILITY_FEATURES_DFX_OFFSET) & 1)) {
        fprintf(stderr, "The running image has no DFX datapath for this software (%s).\n"
            "Build it with --with-dfx from the same sources as this tool.\n", ident);
        m2sdr_close_dev(conn);
        exit(1);
    }
    *static_id = 0x811c9dc5;
    for (const char *c = ident; *c; c++)
        *static_id = (*static_id ^ (uint8_t)*c) * 0x01000193;
    return conn;
}

static void dfx_status(void)
{
    char ident[256];
    uint32_t static_id;
    struct m2sdr_dev *conn = dfx_open(&static_id, ident, sizeof(ident));
    uint32_t status = m2sdr_read32(conn, CSR_ICAP_BITSTREAM_STATUS_ADDR);

    printf("Static ID        : 0x%08" PRIx32 " (%s)\n", static_id, ident);
    printf("DFX status       : %s%s%s\n",
        (status & DFX_STATUS_BUSY) ? "busy" : "idle",
        (status & DFX_STATUS_DONE) ? ", complete" : "",
        (status & DFX_STATUS_ISOLATED) ? ", isolated" : ", connected");
    printf("FIFO ready       : %s\n", (status & DFX_STATUS_READY) ? "Yes" : "No");
    printf("Words accepted   : %" PRIu32 "\n",
        m2sdr_read32(conn, CSR_ICAP_BITSTREAM_WORDS_ADDR));
#ifdef CSR_RFIC_DFX_STATUS_ADDR
    {
        uint32_t raw = m2sdr_read32(conn, CSR_RFIC_DFX_STATUS_ADDR);
        uint32_t rm_id = (raw >> CSR_RFIC_DFX_STATUS_RM_ID_OFFSET) &
            ((1u << CSR_RFIC_DFX_STATUS_RM_ID_SIZE) - 1u);
        printf("Active RM        : %s (%" PRIu32 ")\n", dfx_rm_name(rm_id), rm_id);
        printf("RM control       : 0x%08" PRIx32 "\n", m2sdr_read32(conn, CSR_RFIC_DFX_CONTROL_ADDR));
    }
#endif
#ifdef CSR_RFIC_DFX_SB_STATUS_ADDR
    printf("Side-band status : 0x%08" PRIx32 " (DMA1, the second /dev/m2sdrN of this board)\n",
        m2sdr_read32(conn, CSR_RFIC_DFX_SB_STATUS_ADDR));
#endif
    m2sdr_close_dev(conn);
}

static void dfx_load(const char *filename)
{
    struct m2sdr_dev *conn;
    uint8_t *file_data;
    const uint8_t *payload;
    size_t file_size;
    size_t payload_size;
    size_t word_count;
    bool partial;
    uint32_t status;
    uint32_t user_id;
    uint32_t static_id;
    char ident[256];
    double deadline;

    file_data = dfx_read_file(filename, &file_size);
    if (!file_data)
        exit(1);
    /* Only a .bit header proves a partial: a full bitstream sent to ICAP would
     * overwrite the static shell, PCIe included, and drop the host link. */
    if (!dfx_is_bit_filename(filename) ||
        !dfx_bit_payload(file_data, file_size, &payload, &payload_size, &partial, &user_id)) {
        fprintf(stderr, "'%s' is not a Vivado .bit file\n", filename);
        free(file_data);
        exit(1);
    }
    if (!partial) {
        fprintf(stderr, "'%s' is not a partial bitstream (no PARTIAL=TRUE in its header)\n", filename);
        free(file_data);
        exit(1);
    }
    if ((payload_size == 0) || ((payload_size & 3u) != 0)) {
        fprintf(stderr, "DFX payload size (%zu) is not a non-zero multiple of four\n", payload_size);
        free(file_data);
        exit(1);
    }

    conn = dfx_open(&static_id, ident, sizeof(ident));
    /* A partial only fits the static design it was implemented in: elsewhere it would break
     * routes of the static part. */
    if (user_id != static_id) {
        fprintf(stderr, "'%s' was built for another full image (static ID 0x%08" PRIx32 "%s).\n"
            "The board runs 0x%08" PRIx32 " (%s).\n"
            "scripts/dfx_rm_build.py shows the build of the board and rebuilds the module for it.\n",
            filename, user_id, (user_id == 0xffffffff) ? ", none set" : "", static_id, ident);
        free(file_data);
        m2sdr_close_dev(conn);
        exit(1);
    }
    status = m2sdr_read32(conn, CSR_ICAP_BITSTREAM_STATUS_ADDR);
    if (status & DFX_STATUS_BUSY) {
        fprintf(stderr, "A DFX transfer is already active\n");
        free(file_data);
        m2sdr_close_dev(conn);
        exit(1);
    }

    word_count = payload_size / 4;
    printf("Loading %zu bytes (%zu words) from %s...\n", payload_size, word_count, filename);
#ifdef CSR_PCIE_DMA1_WRITER_ENABLE_ADDR
    /* The side band (DMA1) stops while the region is isolated: words in flight are lost.
     * Bit 0 is the enable; bit 1 reads back the engine's idle status. */
    if ((m2sdr_read32(conn, CSR_PCIE_DMA1_WRITER_ENABLE_ADDR) & 1) ||
        (m2sdr_read32(conn, CSR_PCIE_DMA1_READER_ENABLE_ADDR) & 1))
        fprintf(stderr, "Warning: DMA1 (DFX side band) is running; its data around the load is lost.\n");
#endif
    m2sdr_write32(conn, CSR_ICAP_BITSTREAM_CONTROL_ADDR, DFX_CONTROL_START);

    for (size_t i = 0; i < word_count; i++) {
        deadline = monotonic_seconds() + 5.0;
        do {
            status = m2sdr_read32(conn, CSR_ICAP_BITSTREAM_STATUS_ADDR);
            if (status & DFX_STATUS_READY)
                break;
            if (!keep_running || (monotonic_seconds() >= deadline)) {
                fprintf(stderr, "DFX FIFO did not become ready at word %zu; region remains isolated\n", i);
                free(file_data);
                m2sdr_close_dev(conn);
                exit(1);
            }
            usleep(10);
        } while (1);
        m2sdr_write32(conn, CSR_ICAP_BITSTREAM_DATA_ADDR, dfx_be32(payload + 4*i));
    }

    m2sdr_write32(conn, CSR_ICAP_BITSTREAM_CONTROL_ADDR, DFX_CONTROL_FINISH);
    deadline = monotonic_seconds() + 10.0;
    do {
        status = m2sdr_read32(conn, CSR_ICAP_BITSTREAM_STATUS_ADDR);
        if (!(status & DFX_STATUS_BUSY) && (status & DFX_STATUS_DONE))
            break;
        if (!keep_running || (monotonic_seconds() >= deadline)) {
            fprintf(stderr, "DFX completion timed out; region remains isolated\n");
            free(file_data);
            m2sdr_close_dev(conn);
            exit(1);
        }
        usleep(1000);
    } while (1);

    if (m2sdr_read32(conn, CSR_ICAP_BITSTREAM_WORDS_ADDR) != word_count) {
        fprintf(stderr, "DFX word-count mismatch; region remains isolated\n");
        free(file_data);
        m2sdr_close_dev(conn);
        exit(1);
    }

    if (!icap_read(conn, ICAP_STAT_REG, &status)) {
        fprintf(stderr, "ICAP status read timed out; region remains isolated\n");
        free(file_data);
        m2sdr_close_dev(conn);
        exit(1);
    }
    printf("ICAP status      : 0x%08" PRIx32 "\n", status);
    if (status & (ICAP_STAT_CRC_ERROR | ICAP_STAT_ID_ERROR | ICAP_STAT_DEC_ERROR)) {
        fprintf(stderr, "ICAP rejected the partial bitstream (STAT=0x%08" PRIx32 "); region remains isolated\n",
            status);
        free(file_data);
        m2sdr_close_dev(conn);
        exit(1);
    }
    m2sdr_write32(conn, CSR_ICAP_BITSTREAM_CONTROL_ADDR, DFX_CONTROL_RELEASE);
#ifdef CSR_RFIC_DFX_STATUS_ADDR
    {
        uint32_t raw = m2sdr_read32(conn, CSR_RFIC_DFX_STATUS_ADDR);
        uint32_t rm_id = (raw >> CSR_RFIC_DFX_STATUS_RM_ID_OFFSET) &
            ((1u << CSR_RFIC_DFX_STATUS_RM_ID_SIZE) - 1u);
        printf("DFX load complete: active RM is %s (%" PRIu32 ").\n",
            dfx_rm_name(rm_id), rm_id);
    }
#else
    printf("DFX load complete.\n");
#endif
    free(file_data);
    m2sdr_close_dev(conn);
}

#endif /* CSR_ICAP_BITSTREAM_DATA_ADDR */

/* DMA */
/*-----*/

#ifdef USE_LITEPCIE

#if (DMA_BUFFER_SIZE & (DMA_BUFFER_SIZE - 1)) == 0
static inline int64_t add_mod_int(int64_t a, int64_t b, int64_t m)
{
    /* Optimized for power of 2 */
    int64_t result;
    result = a + b;
    return result & (m - 1);
}
#else
static inline int64_t add_mod_int(int64_t a, int64_t b, int64_t m)
{
    /* Generic */
    a += b;
    if (a >= m)
        a -= m;
    return a;
}
#endif

static inline int get_next_pow2(int data_width)
{
    int x = 1;
    while (x < data_width)
        x <<= 1;
    return x;
}

#ifdef DMA_CHECK_DATA
typedef uint32_t u32x4 __attribute__((vector_size(16)));

static inline uint32_t seed_to_data(uint32_t seed)
{
#ifdef DMA_RANDOM_DATA
    /* Return pseudo random data from seed. */
    return seed * 69069 + 1;
#else
    /* Return seed. */
    return seed;
#endif
}

static inline uint32_t get_data_mask(int data_width)
{
    int i;
    uint32_t mask;
    mask = 0;
    for (i = 0; i < 32/get_next_pow2(data_width); i++) {
        mask <<= get_next_pow2(data_width);
        mask |= ((uint64_t) 1 << data_width) - 1;
    }
    return mask;
}

static inline void write_pn_data(uint32_t * restrict buf, int count, uint32_t *pseed, uint32_t mask, int dma_word_count)
{
    int i;
    uint32_t seed;

    seed = *pseed;
    for (i = 0; i + 4 <= count; i += 4) {
        uint32_t d0 = seed_to_data(seed) & mask; seed = add_mod_int(seed, 1, dma_word_count);
        uint32_t d1 = seed_to_data(seed) & mask; seed = add_mod_int(seed, 1, dma_word_count);
        uint32_t d2 = seed_to_data(seed) & mask; seed = add_mod_int(seed, 1, dma_word_count);
        uint32_t d3 = seed_to_data(seed) & mask; seed = add_mod_int(seed, 1, dma_word_count);
        u32x4 vec = {d0, d1, d2, d3};
        memcpy(&buf[i], &vec, sizeof(vec));
    }

    for (; i < count; i++) {
        buf[i] = (seed_to_data(seed) & mask);
        seed = add_mod_int(seed, 1, dma_word_count);
    }
    *pseed = seed;
}

static inline int check_pn_data(const uint32_t * restrict buf, int count, uint32_t *pseed, uint32_t mask, int dma_word_count)
{
    int i, errors;
    uint32_t seed;
    u32x4 mask_vec = {mask, mask, mask, mask};

    errors = 0;
    seed = *pseed;
    for (i = 0; i + 4 <= count; i += 4) {
        uint32_t e0 = seed_to_data(seed) & mask; seed = add_mod_int(seed, 1, dma_word_count);
        uint32_t e1 = seed_to_data(seed) & mask; seed = add_mod_int(seed, 1, dma_word_count);
        uint32_t e2 = seed_to_data(seed) & mask; seed = add_mod_int(seed, 1, dma_word_count);
        uint32_t e3 = seed_to_data(seed) & mask; seed = add_mod_int(seed, 1, dma_word_count);
        u32x4 expected = {e0, e1, e2, e3};
        u32x4 actual;
        u32x4 diff;

        memcpy(&actual, &buf[i], sizeof(actual));
        diff = (actual & mask_vec) ^ expected;
        errors += (diff[0] != 0) + (diff[1] != 0) + (diff[2] != 0) + (diff[3] != 0);
    }

    for (; i < count; i++) {
        if (unlikely((buf[i] & mask) != (seed_to_data(seed) & mask))) {
            errors ++;
        }
        seed = add_mod_int(seed, 1, dma_word_count);
    }
    *pseed = seed;
    return errors;
}

static void find_best_rx_delay(const uint32_t * restrict buf, uint32_t mask, int dma_word_count, uint32_t *best_delay, uint32_t *best_errors)
{
    uint32_t seed_rd;
    uint32_t errors;
    int count = dma_word_count;
    const int coarse_stride = 8;
    const int refine_radius = 8;
    int refine_start;
    int refine_stop;

    *best_delay  = 0;
    *best_errors = UINT32_MAX;

    /* Coarse sweep to quickly localize a good candidate. */
    for (int delay = 0; delay < count; delay += coarse_stride) {
        seed_rd = delay;
        errors = check_pn_data(buf, count, &seed_rd, mask, dma_word_count);
        if (errors < *best_errors) {
            *best_errors = errors;
            *best_delay  = delay;
            if (errors == 0)
                return;
        }
    }

    /* Local refinement around the best coarse candidate. */
    refine_start = (int)*best_delay - refine_radius;
    refine_stop  = (int)*best_delay + refine_radius;
    if (refine_start < 0)
        refine_start = 0;
    if (refine_stop >= count)
        refine_stop = count - 1;

    for (int delay = refine_start; delay <= refine_stop; delay++) {
        seed_rd = delay;
        errors = check_pn_data(buf, count, &seed_rd, mask, dma_word_count);
        if (errors < *best_errors) {
            *best_errors = errors;
            *best_delay  = delay;
            if (errors == 0)
                return;
        }
    }
}
#endif

static int dma_test(uint8_t zero_copy, uint8_t external_loopback, int data_width, int auto_rx_delay, int duration, int warmup_buffers)
{
    static struct litepcie_dma_ctrl dma = {.use_reader = 1, .use_writer = 1};
    const char *pcie_path;
    dma.loopback = external_loopback ? 0 : 1;
    keep_running = 1;

    if (!m2sdr_cli_finalize_device(&g_cli_dev))
        exit(1);
    pcie_path = m2sdr_cli_pcie_path(&g_cli_dev);
    if (!pcie_path || pcie_path[0] == '\0') {
        fprintf(stderr, "dma_test requires a LitePCIe device; selected device is %s\n",
                m2sdr_cli_device_id(&g_cli_dev));
        return 1;
    }

    if (unlikely(data_width > 32 || data_width < 1)) {
        fprintf(stderr, "Invalid data width %d\n", data_width);
        exit(1);
    }

    /* Statistics */
    int i = 0;
    int64_t reader_sw_count_last = 0;
    int64_t last_time;
    uint32_t errors = 0;
    uint64_t total_data_errors = 0;
    int64_t end_time = (duration > 0) ? get_time_ms() + duration * 1000 : 0;
    int status = 0;

#ifdef DMA_CHECK_DATA
    uint32_t seed_wr = 0;
    uint32_t seed_rd = 0;
    int dma_word_count = DMA_BUFFER_SIZE / sizeof(uint32_t);
    unsigned tx_buffers_per_pass = UINT_MAX;
    const uint32_t data_mask = get_data_mask(data_width);
    uint64_t validated_buffers = 0;
    uint8_t  run = (auto_rx_delay == 0);
    uint32_t rx_delay_errors_threshold = dma_word_count / 8;
    const int rx_delay_confirmations_needed = 3;
    const int rx_delay_max_attempts = 128;
    uint32_t rx_delay_candidate = UINT32_MAX;
    int rx_delay_candidate_confirmations = 0;
    int rx_delay_attempts = 0;
    uint32_t rx_delay_best_overall = UINT32_MAX;
    uint32_t rx_delay_best_overall_delay = 0;
#else
    uint8_t run = 1;
#endif

    signal(SIGINT, intHandler);

    printf("\e[1m[> DMA loopback test:\e[0m\n");
    printf("---------------------\n");

    if (unlikely(litepcie_dma_init(&dma, pcie_path, zero_copy)))
        exit(1);

#ifdef DMA_CHECK_DATA
    /* Check the pattern over the ring's real buffer size: the kernel reports
     * it at runtime, so a module running a non-default buffer size is
     * validated over the right number of words. */
    dma_word_count = (int)(dma.rd_buf_size / sizeof(uint32_t));
    rx_delay_errors_threshold = dma_word_count / 8;
    /* Zero-copy: the buffers granted for a pass are already given to the kernel, fill them all. */
    if (!zero_copy) {
        tx_buffers_per_pass = dma.wr_buf_count / 4;
        if (tx_buffers_per_pass == 0)
            tx_buffers_per_pass = 1;
    }
#endif

    dma.reader_enable = 1;
    dma.writer_enable = 1;

    /* Test loop. */
    last_time = get_time_ms();
    for (;;) {
        int work_done = 0;

        /* Exit loop on CTRL+C or when the duration is over. */
        if (!keep_running || (duration > 0 && get_time_ms() >= end_time))
            break;

        /* Update DMA status. */
        litepcie_dma_process(&dma);

#ifdef DMA_CHECK_DATA
        char *buf_wr;
        char *buf_rd;
        unsigned tx_filled = 0;

        /* DMA-TX Write. */
        /* Copy mode: a quarter of the ring at most per pass. There a buffer is given to the kernel
         * with a blocking write(), up to a full ring per pass. The RX buffers are only read
         * between two passes: with a full ring of writes they stay more than half a ring behind
         * the hardware, the kernel skips them and stale buffers get checked. */
        while (tx_filled < tx_buffers_per_pass) {
            /* Get Write buffer. */
            buf_wr = litepcie_dma_next_write_buffer(&dma);
            /* Break when no buffer available for Write. */
            if (!buf_wr)
                break;
            work_done = 1;
            tx_filled++;
            /* Write data to buffer. */
            write_pn_data((uint32_t *) buf_wr, dma_word_count, &seed_wr, data_mask, dma_word_count);
        }

        /* DMA-RX Read/Check */
        while (1) {
            /* Get Read buffer. */
            buf_rd = litepcie_dma_next_read_buffer(&dma);
            /* Break when no buffer available for Read. */
            if (!buf_rd)
                break;
            work_done = 1;
            /* Skip the first 128 DMA loops. */
            if (dma.writer_hw_count < warmup_buffers)
                continue;
            /* When running... */
            if (run) {
                /* Check data in Read buffer. */
                errors += check_pn_data((uint32_t *) buf_rd, dma_word_count, &seed_rd, data_mask, dma_word_count);
                validated_buffers++;
            } else {
                /* Find and confirm initial RX delay/seed over multiple buffers. */
                uint32_t best_delay;
                uint32_t best_errors;

                find_best_rx_delay((const uint32_t *)buf_rd, data_mask, dma_word_count, &best_delay, &best_errors);
                rx_delay_attempts++;

                if (best_errors < rx_delay_best_overall) {
                    rx_delay_best_overall = best_errors;
                    rx_delay_best_overall_delay = best_delay;
                }

                if (best_errors <= rx_delay_errors_threshold) {
                    if (best_delay == rx_delay_candidate) {
                        rx_delay_candidate_confirmations++;
                    } else {
                        rx_delay_candidate = best_delay;
                        rx_delay_candidate_confirmations = 1;
                    }

                    if (rx_delay_candidate_confirmations >= rx_delay_confirmations_needed) {
                        seed_rd = best_delay;
                        run = 1;
                        errors = 0;
                        printf("RX_DELAY: %d (errors: %d, confirmations: %d)\n",
                            best_delay,
                            best_errors,
                            rx_delay_candidate_confirmations);
                    }
                } else {
                    rx_delay_candidate = UINT32_MAX;
                    rx_delay_candidate_confirmations = 0;
                }

                if (unlikely(!run && (rx_delay_attempts >= rx_delay_max_attempts))) {
                    printf("Unable to find DMA RX_DELAY (best: delay=%d, errors=%d/%d, attempts=%d), exiting.\n",
                        rx_delay_best_overall_delay,
                        rx_delay_best_overall,
                        dma_word_count,
                        rx_delay_attempts);
                    status = 1;
                    goto end;
                }
            }

        }
#endif

        /* Statistics every 200ms. */
        int64_t duration_ms = get_time_ms() - last_time;
        if (run && (duration_ms > 200)) {
            /* Print banner every 10 lines. */
            if (i % 10 == 0)
                printf("\e[1mDMA_SPEED(Gbps)\tTX_BUFFERS\tRX_BUFFERS\tDIFF\tERRORS\e[0m\n");
            i++;
            /* Print statistics. */
            printf("%14.2f\t%10" PRIu64 "\t%10" PRIu64 "\t%4" PRIu64 "\t%6u\n",
                   (double)(dma.reader_sw_count - reader_sw_count_last) * dma.wr_buf_size * 8 * data_width / (get_next_pow2(data_width) * (double)duration_ms * 1e6),
                   dma.reader_sw_count,
                   dma.writer_sw_count,
                   (uint64_t) llabs(dma.reader_sw_count - dma.writer_sw_count),
                   errors);
            /* Update errors/time/count. */
            total_data_errors += errors;
            errors = 0;
            last_time = get_time_ms();
            reader_sw_count_last = dma.reader_sw_count;
        }

        if (!work_done)
            usleep(100);
    }

#ifdef DMA_CHECK_DATA
    total_data_errors += errors;

    if (total_data_errors != 0 && keep_running) {
        printf("DMA data validation errors detected: %" PRIu64 "\n", total_data_errors);
        status = 1;
    }

    if (validated_buffers == 0 && keep_running) {
        printf("DMA data validation did not run (warmup not completed before timeout), exiting.\n");
        status = 1;
    }

    if (auto_rx_delay && !run && keep_running) {
        printf("DMA RX_DELAY calibration did not complete before timeout, exiting.\n");
        status = 1;
    }
#endif

    /* Cleanup DMA. */
#ifdef DMA_CHECK_DATA
end:
#endif
    litepcie_dma_cleanup(&dma);
    return status;
}

#endif

/* Clk Measurement */
/*-----------------*/

#ifdef CSR_CLK_MEASUREMENT_CLK5_VALUE_ADDR
#define N_CLKS 6
#else
#define N_CLKS 5
#endif

static const uint32_t latch_addrs[N_CLKS] =
{
    CSR_CLK_MEASUREMENT_CLK0_LATCH_ADDR,
    CSR_CLK_MEASUREMENT_CLK1_LATCH_ADDR,
    CSR_CLK_MEASUREMENT_CLK2_LATCH_ADDR,
    CSR_CLK_MEASUREMENT_CLK3_LATCH_ADDR,
    CSR_CLK_MEASUREMENT_CLK4_LATCH_ADDR,
#ifdef CSR_CLK_MEASUREMENT_CLK5_LATCH_ADDR
    CSR_CLK_MEASUREMENT_CLK5_LATCH_ADDR,
#endif
};

static const uint32_t value_addrs[N_CLKS] =
{
    CSR_CLK_MEASUREMENT_CLK0_VALUE_ADDR,
    CSR_CLK_MEASUREMENT_CLK1_VALUE_ADDR,
    CSR_CLK_MEASUREMENT_CLK2_VALUE_ADDR,
    CSR_CLK_MEASUREMENT_CLK3_VALUE_ADDR,
    CSR_CLK_MEASUREMENT_CLK4_VALUE_ADDR,
#ifdef CSR_CLK_MEASUREMENT_CLK5_VALUE_ADDR
    CSR_CLK_MEASUREMENT_CLK5_VALUE_ADDR,
#endif
};

static const char* clk_names[N_CLKS] = {
    "       Sys Clk",
    "      PCIe Clk",
    "AD9361 Ref Clk",
    "AD9361 Dat Clk",
    "  Time Ref Clk",
#ifdef CSR_CLK_MEASUREMENT_CLK5_VALUE_ADDR
    "  FPGA 10M Clk",
#endif
};

static uint64_t read_64bit_register(void *conn, uint32_t addr)
{
    uint32_t lower = m2sdr_read32(conn, addr + 4);
    uint32_t upper = m2sdr_read32(conn, addr + 0);
    return ((uint64_t)upper << 32) | lower;
}

static void latch_all_clocks(void *conn)
{
    for (int i = 0; i < N_CLKS; i++) {
        m2sdr_write32(conn, latch_addrs[i], 1);
    }
}

static void read_all_clocks(void *conn, uint64_t *values)
{
    for (int i = 0; i < N_CLKS; i++) {
        values[i] = read_64bit_register(conn, value_addrs[i]);
    }
}

static void clk_test(int num_measurements, int delay_between_tests)
{
    struct m2sdr_dev *conn = m2sdr_open_dev();

    printf("\e[1m[> Clk Measurement Test:\e[0m\n");
    printf("-------------------------\n");

    uint64_t previous_values[N_CLKS], current_values[N_CLKS];
    struct timespec start_time, current_time;
    double elapsed_time;

    printf("\e[1m%-8s", "Meas.");
    for (int i = 0; i < N_CLKS; i++) {
        printf("  %-15s", clk_names[i]);
    }
    printf(" (MHz)\e[0m\n");
    printf("--------");
    for (int i = 0; i < N_CLKS; i++) {
        printf("  ---------------");
    }
    printf("\n");

    latch_all_clocks(conn);
    read_all_clocks(conn, previous_values);
    clock_gettime(CLOCK_MONOTONIC, &start_time);

    for (int i = 0; i < num_measurements; i++) {
        sleep(delay_between_tests);

        latch_all_clocks(conn);
        read_all_clocks(conn, current_values);
        clock_gettime(CLOCK_MONOTONIC, &current_time);

        elapsed_time = (current_time.tv_sec - start_time.tv_sec) +
                       (current_time.tv_nsec - start_time.tv_nsec) / 1e9;
        start_time = current_time;

        printf("%-8d", i + 1);
        for (int clk_index = 0; clk_index < N_CLKS; clk_index++) {
            uint64_t delta_value = current_values[clk_index] - previous_values[clk_index];
            double frequency_mhz = delta_value / (elapsed_time * 1e6);
            printf("  %15.2f", frequency_mhz);
            previous_values[clk_index] = current_values[clk_index];
        }
        printf("\n");
    }

    m2sdr_close_dev(conn);
}

/* VCXO Test */
/*-----------*/

#ifdef CSR_SI5351_BASE

#define VCXO_TEST_PWM_PERIOD             4096   /* PWM period */
#define VCXO_TEST_MEASUREMENT_SAMPLES    10     /* Number of samples for averaging frequency measurements */
#define VCXO_TEST_STABILIZATION_DELAY_MS 100    /* Milliseconds to wait for stabilization */
#define VCXO_TEST_MEASUREMENT_DELAY_MS   100    /* Milliseconds for measurement period */
#define VCXO_TEST_DETECTION_THRESHOLD_HZ 1000.0 /* Threshold for detecting VCXO presence (SI5351B) */

static double measure_frequency(void *conn, int clk_index)
{
    uint64_t previous_value, current_value;
    struct timespec start_time, current_time;
    double elapsed_time;
    double freq_sum = 0.0;

    for (int sample = 0; sample < VCXO_TEST_MEASUREMENT_SAMPLES; sample++) {
        latch_all_clocks(conn);
        previous_value = read_64bit_register(conn, value_addrs[clk_index]);
        clock_gettime(CLOCK_MONOTONIC, &start_time);

        struct timespec ts;
        ts.tv_sec = VCXO_TEST_MEASUREMENT_DELAY_MS / 1000;
        ts.tv_nsec = (VCXO_TEST_MEASUREMENT_DELAY_MS % 1000) * 1000000L;
        nanosleep(&ts, NULL);

        latch_all_clocks(conn);
        current_value = read_64bit_register(conn, value_addrs[clk_index]);
        clock_gettime(CLOCK_MONOTONIC, &current_time);

        elapsed_time = (current_time.tv_sec - start_time.tv_sec) +
                       (current_time.tv_nsec - start_time.tv_nsec) / 1e9;

        uint64_t delta_value = current_value - previous_value;
        freq_sum += delta_value / elapsed_time;
    }

    return freq_sum / VCXO_TEST_MEASUREMENT_SAMPLES;
}

static void vcxo_test(void)
{
    struct m2sdr_dev *conn = m2sdr_open_si5351_dev();

    printf("\e[1m[> VCXO Test:\e[0m\n");
    printf("-------------\n");

    /* Find clock index for AD9361 Ref Clk. */
    int clk_index = -1;
    for (int i = 0; i < N_CLKS; i++) {
        if (strcmp(clk_names[i], "AD9361 Ref Clk") == 0) {
            clk_index = i;
            break;
        }
    }
    if (clk_index == -1) {
        fprintf(stderr, "Error: Clock 'AD9361 Ref Clk' not found in clk_names\n");
        m2sdr_close_dev(conn);
        exit(1);
    }

    /* Set PWM period. */
    m2sdr_write32(conn, CSR_SI5351_PWM_PERIOD_ADDR, VCXO_TEST_PWM_PERIOD);
    /* Enable PWM. */
    m2sdr_write32(conn, CSR_SI5351_PWM_ENABLE_ADDR, 1);

    /* Set PWM to 0% and wait for stabilization. */
    m2sdr_write32(conn, CSR_SI5351_PWM_WIDTH_ADDR, 0);
    struct timespec ts_stab;
    ts_stab.tv_sec = VCXO_TEST_STABILIZATION_DELAY_MS / 1000;
    ts_stab.tv_nsec = (VCXO_TEST_STABILIZATION_DELAY_MS % 1000) * 1000000L;
    nanosleep(&ts_stab, NULL);

    /* Detection phase for SI5351B (VCXO) vs SI5351C. */
    double freq_0 = measure_frequency(conn, clk_index);
    m2sdr_write32(conn, CSR_SI5351_PWM_WIDTH_ADDR, VCXO_TEST_PWM_PERIOD / 2);  /* 50% */
    nanosleep(&ts_stab, NULL);
    double freq_50 = measure_frequency(conn, clk_index);
    m2sdr_write32(conn, CSR_SI5351_PWM_WIDTH_ADDR, VCXO_TEST_PWM_PERIOD);  /* 100% */
    nanosleep(&ts_stab, NULL);
    double freq_100 = measure_frequency(conn, clk_index);

    double max_diff = fabs(freq_0 - freq_50) + fabs(freq_100 - freq_50);
    int is_vcxo = (max_diff >= VCXO_TEST_DETECTION_THRESHOLD_HZ);

    if (!is_vcxo) {
        printf("Detected SI5351C (no VCXO), exiting.\n");
        /* Set back PWM to nominal width. */
        m2sdr_write32(conn, CSR_SI5351_PWM_WIDTH_ADDR, VCXO_TEST_PWM_PERIOD / 2);
        m2sdr_close_dev(conn);
        return;
    }

    printf("Detected SI5351B (with VCXO): Max frequency variation %.2f Hz >= threshold %.2f Hz.\n\n", max_diff, VCXO_TEST_DETECTION_THRESHOLD_HZ);

    /* Full test: Reset to 0% and stabilize again. */
    m2sdr_write32(conn, CSR_SI5351_PWM_WIDTH_ADDR, 0);
    nanosleep(&ts_stab, NULL);

    double nominal_frequency_hz = 0.0;
    double min_frequency = 1e12;
    double max_frequency = 0.0;
    double previous_frequency_hz = 0.0;

    /* Print table header. */
    printf("\e[1m%-12s  %-15s  %-15s\e[0m\n", "PWM Width (%)", "Frequency (MHz)", "Variation (Hz)");
    printf("------------  ---------------  ---------------\n");

    for (double pwm_width_percent = 0.0; pwm_width_percent <= 100.0; pwm_width_percent += 10.0) {
        uint32_t pwm_width = (uint32_t)((pwm_width_percent / 100.0) * VCXO_TEST_PWM_PERIOD);

        /* Set PWM width. */
        m2sdr_write32(conn, CSR_SI5351_PWM_WIDTH_ADDR, pwm_width);
        nanosleep(&ts_stab, NULL);

        double frequency_hz = measure_frequency(conn, clk_index);

        if (pwm_width == VCXO_TEST_PWM_PERIOD / 2) {
            nominal_frequency_hz = frequency_hz;
        }

        double variation_hz = (pwm_width_percent != 0.0) ? frequency_hz - previous_frequency_hz : 0.0;

        printf("%-12.2f  %15.6f  %c%14.2f\n",
               pwm_width_percent, frequency_hz / 1e6,
               (variation_hz >= 0 ? '+' : '-'), fabs(variation_hz));

        if (frequency_hz < min_frequency) min_frequency = frequency_hz;
        if (frequency_hz > max_frequency) max_frequency = frequency_hz;

        previous_frequency_hz = frequency_hz;
    }

    /* Set back PWM to nominal width. */
    m2sdr_write32(conn, CSR_SI5351_PWM_WIDTH_ADDR, VCXO_TEST_PWM_PERIOD / 2);

    m2sdr_close_dev(conn);

    /* Calculate PPM and Hz variation from nominal at 50% PWM. */
    double hz_variation_from_nominal_max = max_frequency - nominal_frequency_hz;
    double hz_variation_from_nominal_min = nominal_frequency_hz - min_frequency;
    double ppm_variation_from_nominal_max = (hz_variation_from_nominal_max / nominal_frequency_hz) * 1e6;
    double ppm_variation_from_nominal_min = (hz_variation_from_nominal_min / nominal_frequency_hz) * 1e6;

    printf("\n\e[1m[> Report:\e[0m\n");
    printf("----------\n");
    printf(" Hz Variation from Nominal (50%% PWM): -%10.2f Hz / +%10.2f Hz\n",
           hz_variation_from_nominal_min, hz_variation_from_nominal_max);
    printf("PPM Variation from Nominal (50%% PWM): -%10.2f PPM / +%10.2f PPM\n",
           ppm_variation_from_nominal_min, ppm_variation_from_nominal_max);
}

/* SI5351 PPM Trim Test */
/*----------------------*/

/* Step the SI5351 ppm trim around 0 and verify, with the frequency counter
 * CSRs also used by vcxo-test, that the AD9361 reference follows the
 * commanded value while the LOs stay locked. The board must already run the
 * selected nominal clock table (e.g. through a prior m2sdr_rf). */
static void si5351_ppm_test(const char *clock_source, double refclk_freq,
                            double span_ppm, double step_ppm)
{
    struct m2sdr_dev *conn = m2sdr_open_si5351_dev();
    void *handle = m2sdr_get_handle(conn);
    const uint8_t (*config)[2];
    size_t length;
    struct m2sdr_si5351_pllb_state state;
    struct m2sdr_si5351_pllb_trim_report report;
    double ppm_min, ppm_max;
    double f_base;
    double worst_err_ppm = 0.0;
    int clk_index = -1;
    int lock_fails = 0;
    int i;

    printf("\e[1m[> SI5351 PPM Trim Test:\e[0m\n");
    printf("------------------------\n");

    if (!m2sdr_si5351_i2c_check_litei2c(handle)) {
        fprintf(stderr, "Gateware without SI5351 LiteI2C support.\n");
        m2sdr_close_dev(conn);
        exit(1);
    }

    /* Nominal table for the topology the board is currently running. */
    if (strcmp(clock_source, "internal") == 0)
        config = (refclk_freq == 40e6) ? si5351_xo_40m_config : si5351_xo_38p4m_config;
    else
        config = (refclk_freq == 40e6) ? si5351_clkin_10m_40m_config : si5351_clkin_10m_38p4m_config;
    if (strcmp(clock_source, "internal") == 0)
        length = (refclk_freq == 40e6) ? sizeof(si5351_xo_40m_config) / sizeof(si5351_xo_40m_config[0])
                                       : sizeof(si5351_xo_38p4m_config) / sizeof(si5351_xo_38p4m_config[0]);
    else
        length = (refclk_freq == 40e6) ? sizeof(si5351_clkin_10m_40m_config) / sizeof(si5351_clkin_10m_40m_config[0])
                                       : sizeof(si5351_clkin_10m_38p4m_config) / sizeof(si5351_clkin_10m_38p4m_config[0]);

    for (i = 0; i < N_CLKS; i++) {
        if (strcmp(clk_names[i], "AD9361 Ref Clk") == 0) {
            clk_index = i;
            break;
        }
    }
    if (clk_index == -1) {
        fprintf(stderr, "Error: Clock 'AD9361 Ref Clk' not found in clk_names\n");
        m2sdr_close_dev(conn);
        exit(1);
    }

    if (m2sdr_si5351_pllb_trim_window(config, length, &ppm_min, &ppm_max))
        printf("Clock source %s, refclk %.1f MHz, glitch-free window %+.1f/%+.1f ppm.\n",
               clock_source, refclk_freq / 1e6, ppm_min, ppm_max);

    m2sdr_ad9361_spi_init(handle, 0);
    m2sdr_si5351_pllb_state_from_config(&state, config, length);

    /* Baseline at 0 ppm; the first trim may normalize the fractional
     * encoding of the shipped table once. */
    if (!m2sdr_si5351_i2c_trim_pllb_ppm(handle, SI5351_I2C_ADDR, config, length,
                                        0.0, &state, &report)) {
        fprintf(stderr, "SI5351 trim failed; is the board running this table?\n");
        m2sdr_close_dev(conn);
        exit(1);
    }
    sleep(1);
    f_base = measure_frequency(conn, clk_index);
    printf("Baseline: %.3f Hz. Counter resolution over the 1s gate is ~%.3f ppm.\n\n",
           f_base, 1.0 / (0.1 * f_base) * 1e6 / VCXO_TEST_MEASUREMENT_SAMPLES);

    printf("\e[1m%-12s  %-14s  %-12s  %-6s  %-8s  %-8s\e[0m\n",
           "Cmd (ppm)", "Meas (Hz)", "Meas (ppm)", "Err", "LO lock", "Update");
    printf("------------  --------------  ------------  ------  --------  --------\n");

    for (double ppm = -span_ppm; ppm <= span_ppm + step_ppm / 2; ppm += step_ppm) {
        double f, measured_ppm;
        uint8_t rx_lock = 0, tx_lock = 0, si5351_status = 0xff;
        bool locked;

        if (!m2sdr_si5351_i2c_trim_pllb_ppm(handle, SI5351_I2C_ADDR, config, length,
                                            ppm, &state, &report)) {
            fprintf(stderr, "SI5351 trim to %.3f ppm failed.\n", ppm);
            break;
        }
        /* 1 Hz update rate: the dwell doubles as loop pacing and PLL
         * settling; the measurement itself gates for another second. */
        sleep(1);
        f = measure_frequency(conn, clk_index);
        /* Commanding +ppm compensates a fast reference, so the output
         * frequency moves by -ppm. */
        measured_ppm = -(f - f_base) / f_base * 1e6;
        if (fabs(measured_ppm - ppm) > worst_err_ppm)
            worst_err_ppm = fabs(measured_ppm - ppm);

        /* LO lock must hold through every update; the AD9361 synthesizers
         * only report meaningfully once the RFIC has been initialized. */
        locked = m2sdr_ad9361_spi_read_checked(handle, REG_RX_CP_OVERRANGE_VCO_LOCK, &rx_lock) &&
                 m2sdr_ad9361_spi_read_checked(handle, REG_TX_CP_OVERRANGE_VCO_LOCK, &tx_lock) &&
                 (rx_lock & VCO_LOCK) && (tx_lock & VCO_LOCK);
        if (!locked)
            lock_fails++;
        (void)m2sdr_si5351_i2c_read(handle, SI5351_I2C_ADDR, 0x00, &si5351_status, 1, true);

        printf("%+12.3f  %14.3f  %+12.3f  %6.3f  %-8s  %-8s\n",
               ppm, f, measured_ppm, fabs(measured_ppm - ppm),
               locked ? "yes" : "NO",
               report.glitch_free ? "p2-only" : "recentre");
        if (si5351_status & 0x40)
            printf("              SI5351 PLLB loss-of-lock reported (status 0x%02x).\n", si5351_status);
    }

    /* Back to nominal. */
    (void)m2sdr_si5351_i2c_trim_pllb_ppm(handle, SI5351_I2C_ADDR, config, length,
                                         0.0, &state, &report);

    printf("\n\e[1m[> Report:\e[0m\n");
    printf("----------\n");
    printf("Worst commanded vs measured error: %.3f ppm.\n", worst_err_ppm);
    printf("LO lock failures: %d.\n", lock_fails);

    m2sdr_close_dev(conn);
}

#endif

#ifdef CSR_LEDS_BASE

/* LEDs */
/*------*/

static uint32_t csr_field_get(uint32_t value, unsigned int offset, unsigned int size)
{
    uint32_t mask;

    if (size >= 32)
        mask = 0xffffffffu;
    else
        mask = (1u << size) - 1u;

    return (value >> offset) & mask;
}

static void led_print_control(uint32_t control)
{
    printf("control raw        0x%08" PRIx32 "\n", control);
    printf("  manual_enable    %" PRIu32 "\n", csr_field_get(control, CSR_LEDS_CONTROL_MANUAL_ENABLE_OFFSET, CSR_LEDS_CONTROL_MANUAL_ENABLE_SIZE));
    printf("  time_running     %" PRIu32 "\n", csr_field_get(control, CSR_LEDS_CONTROL_TIME_RUNNING_OFFSET, CSR_LEDS_CONTROL_TIME_RUNNING_SIZE));
    printf("  time_valid       %" PRIu32 "\n", csr_field_get(control, CSR_LEDS_CONTROL_TIME_VALID_OFFSET, CSR_LEDS_CONTROL_TIME_VALID_SIZE));
    printf("  pcie_present     %" PRIu32 "\n", csr_field_get(control, CSR_LEDS_CONTROL_PCIE_PRESENT_OFFSET, CSR_LEDS_CONTROL_PCIE_PRESENT_SIZE));
    printf("  pcie_link_up     %" PRIu32 "\n", csr_field_get(control, CSR_LEDS_CONTROL_PCIE_LINK_UP_OFFSET, CSR_LEDS_CONTROL_PCIE_LINK_UP_SIZE));
    printf("  dma_synced       %" PRIu32 "\n", csr_field_get(control, CSR_LEDS_CONTROL_DMA_SYNCED_OFFSET, CSR_LEDS_CONTROL_DMA_SYNCED_SIZE));
    printf("  eth_present      %" PRIu32 "\n", csr_field_get(control, CSR_LEDS_CONTROL_ETH_PRESENT_OFFSET, CSR_LEDS_CONTROL_ETH_PRESENT_SIZE));
    printf("  eth_link_up      %" PRIu32 "\n", csr_field_get(control, CSR_LEDS_CONTROL_ETH_LINK_UP_OFFSET, CSR_LEDS_CONTROL_ETH_LINK_UP_SIZE));
    printf("  tx_activity      %" PRIu32 "\n", csr_field_get(control, CSR_LEDS_CONTROL_TX_ACTIVITY_OFFSET, CSR_LEDS_CONTROL_TX_ACTIVITY_SIZE));
    printf("  rx_activity      %" PRIu32 "\n", csr_field_get(control, CSR_LEDS_CONTROL_RX_ACTIVITY_OFFSET, CSR_LEDS_CONTROL_RX_ACTIVITY_SIZE));
    printf("  pps_level        %" PRIu32 "\n", csr_field_get(control, CSR_LEDS_CONTROL_PPS_LEVEL_OFFSET, CSR_LEDS_CONTROL_PPS_LEVEL_SIZE));
}

static void led_print_status(uint32_t status)
{
    printf("status raw         0x%08" PRIx32 "\n", status);
    printf("  level            %" PRIu32 "\n", csr_field_get(status, CSR_LEDS_STATUS_LEVEL_OFFSET, CSR_LEDS_STATUS_LEVEL_SIZE));
    printf("  output           %" PRIu32 "\n", csr_field_get(status, CSR_LEDS_STATUS_OUTPUT_OFFSET, CSR_LEDS_STATUS_OUTPUT_SIZE));
}

static void led_status(void)
{
    struct m2sdr_dev *conn = m2sdr_open_dev();
    uint32_t control = m2sdr_read32(conn, CSR_LEDS_CONTROL_ADDR);
    uint32_t status  = m2sdr_read32(conn, CSR_LEDS_STATUS_ADDR);

    printf("\e[1m[> LED Status:\e[0m\n");
    printf("-------------\n");
    led_print_control(control);
    led_print_status(status);

    m2sdr_close_dev(conn);
}

static void led_control(uint32_t control)
{
    struct m2sdr_dev *conn = m2sdr_open_dev();
    uint32_t status;

    m2sdr_write32(conn, CSR_LEDS_CONTROL_ADDR, control);
    status = m2sdr_read32(conn, CSR_LEDS_STATUS_ADDR);

    printf("LED control written.\n");
    led_print_control(control);
    led_print_status(status);

    m2sdr_close_dev(conn);
}

static void led_pulse(uint32_t pulse)
{
    struct m2sdr_dev *conn = m2sdr_open_dev();
    uint32_t status;

    m2sdr_write32(conn, CSR_LEDS_PULSE_ADDR, pulse);
    status = m2sdr_read32(conn, CSR_LEDS_STATUS_ADDR);

    printf("LED pulse written.\n");
    printf("pulse raw          0x%08" PRIx32 "\n", pulse);
    printf("  tx_activity      %" PRIu32 "\n", csr_field_get(pulse, CSR_LEDS_PULSE_TX_ACTIVITY_OFFSET, CSR_LEDS_PULSE_TX_ACTIVITY_SIZE));
    printf("  rx_activity      %" PRIu32 "\n", csr_field_get(pulse, CSR_LEDS_PULSE_RX_ACTIVITY_OFFSET, CSR_LEDS_PULSE_RX_ACTIVITY_SIZE));
    printf("  pps              %" PRIu32 "\n", csr_field_get(pulse, CSR_LEDS_PULSE_PPS_OFFSET, CSR_LEDS_PULSE_PPS_SIZE));
    led_print_status(status);

    m2sdr_close_dev(conn);
}

static void led_release(void)
{
    led_control(0);
}

#endif

#if defined(USE_LITEETH) || defined(USE_LITEPCIE)
enum stream_loopback_pace {
    STREAM_LOOPBACK_PACE_RX,
    STREAM_LOOPBACK_PACE_RATE,
    STREAM_LOOPBACK_PACE_NONE,
};

#define STREAM_LOOPBACK_PREFILL_BUFS       24u
#define STREAM_LOOPBACK_RX_TIMEOUT_MS     200u
#define STREAM_LOOPBACK_STALL_US      1000000u
#define LOOPBACK_PROGRESS_MS             1000u
/* TX buffers per m2sdr_sync_tx() call. Each call sends its samples right away: over USB3 a call
 * of one buffer is a USB transfer of one buffer, and limits the loopback to ~320 MB/s. Four buffers
 * fill a USB TX transfer (378 MB/s per direction, above the 369 MB/s of 46.08 MSPS 2T2R). */
#define LOOPBACK_TX_BATCH_BUFS              4u

static int64_t get_time_us(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000 + ts.tv_nsec / 1000;
}

static const char *stream_loopback_pace_name(enum stream_loopback_pace pace)
{
    switch (pace) {
    case STREAM_LOOPBACK_PACE_RX:
        return "rx";
    case STREAM_LOOPBACK_PACE_RATE:
        return "rate";
    case STREAM_LOOPBACK_PACE_NONE:
        return "none";
    default:
        return "unknown";
    }
}

static int stream_loopback_parse_pace(const char *s, enum stream_loopback_pace *pace)
{
    if (!s || !pace)
        return -1;
    if (!strcmp(s, "rx")) {
        *pace = STREAM_LOOPBACK_PACE_RX;
        return 0;
    }
    if (!strcmp(s, "rate")) {
        *pace = STREAM_LOOPBACK_PACE_RATE;
        return 0;
    }
    if (!strcmp(s, "none")) {
        *pace = STREAM_LOOPBACK_PACE_NONE;
        return 0;
    }
    return -1;
}

static uint32_t stream_data_mask(int data_width)
{
    if (data_width >= 32)
        return 0xffffffffu;
    return (1u << data_width) - 1u;
}

static uint32_t stream_pn_word(uint32_t seed)
{
    return seed * 69069u + 1u;
}

static uint32_t stream_pn_seed_from_word(uint32_t word)
{
    return (word - 1u) * UINT32_C(0xa5e2a705);
}

static void stream_write_pn_data(uint32_t *buf, unsigned words, uint32_t *seed, uint32_t mask)
{
    for (unsigned i = 0; i < words; i++) {
        buf[i] = stream_pn_word(*seed) & mask;
        *seed += 1;
    }
}

static uint32_t stream_check_pn_data(const uint32_t *buf, unsigned words, uint32_t *seed, uint32_t mask, bool verbose)
{
    uint32_t errors = 0;

    for (unsigned i = 0; i < words; i++) {
        uint32_t expected = stream_pn_word(*seed) & mask;
        if (unlikely((buf[i] & mask) != expected)) {
            if (verbose && errors < 8) {
                fprintf(stderr, "loopback mismatch[%u]: got=0x%08x expected=0x%08x\n",
                    i, buf[i] & mask, expected);
            }
            errors++;
        }
        *seed += 1;
    }

    return errors;
}

static void stream_loopback_rate_wait(int64_t start_us,
                                      uint64_t tx_buffers,
                                      unsigned samples_per_buf,
                                      int64_t sample_rate)
{
    if (sample_rate <= 0)
        return;

    double target_us_d = ((double)tx_buffers * (double)samples_per_buf * 1e6) /
                         (double)sample_rate;
    int64_t target_us = start_us + (int64_t)target_us_d;

    for (;;) {
        int64_t now = get_time_us();
        if (now >= target_us)
            break;
        int64_t delta = target_us - now;
        if (delta > 1000)
            delta = 1000;
        usleep((useconds_t)delta);
    }
}

static uint64_t stream_loopback_rx_observed_delta(struct m2sdr_dev *dev,
                                                  uint64_t base,
                                                  uint64_t fallback)
{
    struct m2sdr_liteeth_udp_stats stats;

    if (m2sdr_liteeth_get_udp_stats(dev, &stats) == M2SDR_ERR_OK &&
        stats.rx_buffers >= base) {
        uint64_t delta = stats.rx_buffers - base;

        if (delta > fallback)
            return delta;
    }

    return fallback;
}

/* Buffers of the next TX call: up to LOOPBACK_TX_BATCH_BUFS, within the room left. */
static unsigned loopback_tx_batch(uint64_t room)
{
    return room < LOOPBACK_TX_BATCH_BUFS ? (unsigned)room : LOOPBACK_TX_BATCH_BUFS;
}

/* The TX window is full when it has no room for a whole batch: refilling it one buffer at a time,
 * as each buffer comes back, would make calls of one buffer. */
static bool loopback_tx_window_full(uint64_t outstanding, uint64_t target)
{
    uint64_t batch = target < LOOPBACK_TX_BATCH_BUFS ? target : LOOPBACK_TX_BATCH_BUFS;

    return outstanding + batch > target;
}

static void loopback_print_compact_progress(double gbps,
                                            uint64_t checked_buffers,
                                            uint64_t errors,
                                            struct m2sdr_dev *dev)
{
    struct m2sdr_stream_stats stats;

    printf("RX %.2f Gbps | checked %" PRIu64 " buffers | errors %" PRIu64,
        gbps, checked_buffers, errors);
    if (m2sdr_get_stream_stats(dev, M2SDR_RX, &stats) == M2SDR_ERR_OK) {
        if (stats.transport == M2SDR_TRANSPORT_KIND_LITEETH) {
            if (stats.rx_kernel_drops || stats.rx_source_drops)
                printf(" | drops kernel=%" PRIu64 " source=%" PRIu64,
                    stats.rx_kernel_drops, stats.rx_source_drops);
            if (stats.rx_timeout_recoveries)
                printf(" | recoveries=%" PRIu64, stats.rx_timeout_recoveries);
            if (stats.tx_send_errors)
                printf(" | tx_errors=%" PRIu64, stats.tx_send_errors);
        } else if (stats.transport == M2SDR_TRANSPORT_KIND_LITEPCIE) {
            if (stats.overflow_events || stats.ring_high_water)
                printf(" | rx_overflows=%" PRIu64 " high_water=%" PRIu64 "/%zu",
                    stats.overflow_events, stats.ring_high_water, stats.buffer_count);
        }
    }
    printf("\n");
}

static double loopback_average_gbps(uint64_t checked_buffers, int64_t start_us)
{
    int64_t elapsed_us = get_time_us() - start_us;

    if (checked_buffers == 0 || elapsed_us <= 0)
        return 0.0;

    return (double)checked_buffers * M2SDR_BUFFER_BYTES * 8.0 /
        ((double)elapsed_us * 1e3);
}

static void loopback_print_stream_diagnostics(struct m2sdr_dev *dev)
{
    struct m2sdr_stream_stats rx_stats;
    struct m2sdr_stream_stats tx_stats;
    int rx_rc = m2sdr_get_stream_stats(dev, M2SDR_RX, &rx_stats);
    int tx_rc = m2sdr_get_stream_stats(dev, M2SDR_TX, &tx_stats);

    if (rx_rc != M2SDR_ERR_OK && tx_rc != M2SDR_ERR_OK)
        return;

    if (rx_rc == M2SDR_ERR_OK &&
        rx_stats.transport == M2SDR_TRANSPORT_KIND_LITEETH) {
        printf("UDP diagnostics: kernel_drops=%" PRIu64
               " source_drops=%" PRIu64
               " ring_full=%" PRIu64
               " recoveries=%" PRIu64
               " tx_send_errors=%" PRIu64 "\n",
            rx_stats.rx_kernel_drops,
            rx_stats.rx_source_drops,
            rx_stats.rx_ring_full_events,
            rx_stats.rx_timeout_recoveries,
            rx_stats.tx_send_errors);
        return;
    }

    printf("Stream diagnostics:");
    if (rx_rc == M2SDR_ERR_OK) {
        printf(" rx_overflows=%" PRIu64
               " rx_overflow_buffers=%" PRIu64
               " rx_high_water=%" PRIu64 "/%zu",
            rx_stats.overflow_events,
            rx_stats.overflow_buffers,
            rx_stats.ring_high_water,
            rx_stats.buffer_count);
    }
    if (tx_rc == M2SDR_ERR_OK) {
        printf(" tx_underflows=%" PRIu64
               " tx_underflow_buffers=%" PRIu64
               " tx_high_water=%" PRIu64 "/%zu",
            tx_stats.underflow_events,
            tx_stats.underflow_buffers,
            tx_stats.ring_high_water,
            tx_stats.buffer_count);
    }
    printf("\n");
}

/* The TX crossbar mux selects the stream source: 0 = PCIe DMA, 1 = Ethernet TX streamer. The
 * prefill hold/release below only makes sense for an Ethernet device, but USE_LITEETH is defined
 * in every build (all three Makefile INTERFACE settings emit -DUSE_LITEPCIE -DUSE_LITEETH), so it
 * has to be gated on the transport actually in use. */
static bool loopback_is_liteeth(struct m2sdr_dev *dev)
{
    enum m2sdr_transport_kind transport;

    return m2sdr_get_transport(dev, &transport) == M2SDR_ERR_OK &&
           transport == M2SDR_TRANSPORT_KIND_LITEETH;
}

static int loopback_reset_datapath(struct m2sdr_dev *dev, const char *phase)
{
    int rc = m2sdr_reset_datapath(dev);

    if (rc != M2SDR_ERR_OK) {
        if (phase && phase[0])
            fprintf(stderr, "m2sdr_reset_datapath(%s) failed: %s\n", phase, m2sdr_strerror(rc));
        else
            fprintf(stderr, "m2sdr_reset_datapath failed: %s\n", m2sdr_strerror(rc));
    }
    return rc;
}

static int loopback_config_sync_stream(struct m2sdr_dev *dev,
                                       enum m2sdr_direction direction,
                                       enum m2sdr_format format,
                                       unsigned samples_per_buf)
{
    int rc = m2sdr_sync_config(dev, direction, format, 64, samples_per_buf, 0, 1000);

    if (rc != M2SDR_ERR_OK) {
        fprintf(stderr, "m2sdr_sync_config(%s) failed: %s\n",
            direction == M2SDR_RX ? "RX" : "TX", m2sdr_strerror(rc));
    }
    return rc;
}

static int loopback_config_sync_streams(struct m2sdr_dev *dev,
                                        enum m2sdr_format format,
                                        unsigned samples_per_buf,
                                        bool with_tx)
{
    int rc = loopback_config_sync_stream(dev, M2SDR_RX, format, samples_per_buf);

    if (rc != M2SDR_ERR_OK || !with_tx)
        return rc;

    return loopback_config_sync_stream(dev, M2SDR_TX, format, samples_per_buf);
}

static int stream_loopback_test(int data_width,
                                int duration,
                                enum stream_loopback_pace pace,
                                int64_t sample_rate,
                                unsigned window,
                                bool verbose)
{
    struct m2sdr_dev *dev = NULL;
    enum m2sdr_format format = M2SDR_FORMAT_SC16_Q11;
    const unsigned samples_per_buf = m2sdr_bytes_to_samples(format, M2SDR_BUFFER_BYTES);
    const unsigned words_per_buf = M2SDR_BUFFER_BYTES / sizeof(uint32_t);
    uint8_t *tx_buf = NULL;
    uint8_t *rx_buf = NULL;
    uint32_t seed_wr = 0;
    uint32_t seed_rd = 0;
    uint32_t mask;
    uint64_t tx_buffers = 0;
    uint64_t rx_buffers = 0;
    uint64_t checked_buffers = 0;
    uint64_t total_errors = 0;
    uint64_t rx_observed_base = 0;
    uint64_t startup_skip_words = 0;
    uint64_t startup_discard_buffers = 0;
    uint64_t last_checked_buffers = 0;
    unsigned prefill_buffers;
    bool seed_synced = false;
    int64_t last_time;
    int64_t start_us;
    int64_t last_progress_us;
    int64_t end_time = 0;
    double last_gbps = 0.0;
    int i = 0;
    int rc;
    int status = 1;

    if (samples_per_buf == 0) {
        fprintf(stderr, "Invalid stream loopback buffer size.\n");
        return 1;
    }
    if (data_width < 1 || data_width > 32) {
        fprintf(stderr, "Invalid data width %d\n", data_width);
        return 1;
    }
    if (pace == STREAM_LOOPBACK_PACE_RATE && sample_rate <= 0) {
        fprintf(stderr, "--pace=rate requires a positive --sample-rate\n");
        return 1;
    }
    if (window == 0)
        window = 1;
    prefill_buffers = window < STREAM_LOOPBACK_PREFILL_BUFS ? window : STREAM_LOOPBACK_PREFILL_BUFS;
    mask = stream_data_mask(data_width);

    if (!m2sdr_cli_finalize_device(&g_cli_dev))
        return 1;
    rc = m2sdr_open(&dev, m2sdr_cli_device_id(&g_cli_dev));
    if (rc != M2SDR_ERR_OK) {
        m2sdr_print_open_error(m2sdr_cli_device_id(&g_cli_dev), rc);
        return 1;
    }

    tx_buf = aligned_alloc(64, LOOPBACK_TX_BATCH_BUFS * M2SDR_BUFFER_BYTES);
    rx_buf = aligned_alloc(64, M2SDR_BUFFER_BYTES);
    if (!tx_buf || !rx_buf) {
        fprintf(stderr, "buffer allocation failed\n");
        goto cleanup;
    }

    signal(SIGINT, intHandler);
    keep_running = 1;

    printf("\e[1m[> Stream loopback test:\e[0m\n");
    printf("-------------------------\n");
    printf("Device      : %s\n", m2sdr_cli_device_id(&g_cli_dev));
    printf("Path        : host TX -> FPGA stream loopback -> host RX\n");
    if (duration > 0)
        printf("Duration    : %d s\n", duration);
    else
        printf("Duration    : infinite\n");
    printf("Mode        : pace=%s, window=%u buffers\n",
        stream_loopback_pace_name(pace), window);
    if (verbose) {
        printf("Buffer      : %u bytes / %u samples\n", M2SDR_BUFFER_BYTES, samples_per_buf);
        printf("Data width  : %d bits\n", data_width);
        if (pace == STREAM_LOOPBACK_PACE_RATE)
            printf("Sample rate : %" PRId64 " S/s\n", sample_rate);
        printf("TX prefill  : %u buffers\n", prefill_buffers);
    }

    rc = loopback_reset_datapath(dev, NULL);
    if (rc != M2SDR_ERR_OK)
        goto cleanup;

    if (m2sdr_set_txrx_loopback(dev, true) != M2SDR_ERR_OK) {
        fprintf(stderr, "m2sdr_set_txrx_loopback(enable) failed\n");
        goto cleanup;
    }
    rc = loopback_config_sync_streams(dev, format, samples_per_buf, true);
    if (rc != M2SDR_ERR_OK)
        goto cleanup_disable_loopback;

#ifdef USE_LITEETH
    rc = m2sdr_liteeth_set_rx_timeout_recovery(dev, false);
    if (rc != M2SDR_ERR_OK && rc != M2SDR_ERR_UNSUPPORTED) {
        fprintf(stderr, "m2sdr_liteeth_set_rx_timeout_recovery(disable) failed: %s\n",
            m2sdr_strerror(rc));
        goto cleanup_disable_loopback;
    }
#ifdef CSR_CROSSBAR_MUX_SEL_ADDR
    if (loopback_is_liteeth(dev) && m2sdr_reg_write(dev, CSR_CROSSBAR_MUX_SEL_ADDR, 0) != 0) {
        fprintf(stderr, "m2sdr TX prefill hold failed\n");
        goto cleanup_disable_loopback;
    }
#endif
#endif

    last_time = get_time_ms();
    start_us = get_time_us();
    last_progress_us = start_us;

    while (tx_buffers < prefill_buffers) {
        unsigned n = loopback_tx_batch(prefill_buffers - tx_buffers);

        for (unsigned b = 0; b < n; b++)
            stream_write_pn_data((uint32_t *)tx_buf + b * words_per_buf, words_per_buf, &seed_wr, mask);
        rc = m2sdr_sync_tx(dev, tx_buf, n * samples_per_buf, NULL, 1000);
        if (rc != M2SDR_ERR_OK) {
            fprintf(stderr, "m2sdr_sync_tx prefill failed: %s\n", m2sdr_strerror(rc));
            goto cleanup_disable_loopback;
        }
        tx_buffers += n;
    }

#ifdef USE_LITEETH
    {
        struct m2sdr_liteeth_udp_stats stats;
        if (m2sdr_liteeth_get_udp_stats(dev, &stats) == M2SDR_ERR_OK)
            rx_observed_base = stats.rx_buffers;
    }
#ifdef CSR_CROSSBAR_MUX_SEL_ADDR
    if (loopback_is_liteeth(dev) && m2sdr_reg_write(dev, CSR_CROSSBAR_MUX_SEL_ADDR, 1) != 0) {
        fprintf(stderr, "m2sdr TX prefill release failed\n");
        goto cleanup_disable_loopback;
    }
#endif
#endif

    end_time = (duration > 0) ? last_time + duration * 1000 : 0;
    while (keep_running && (duration <= 0 || get_time_ms() < end_time)) {
        int did_work = 0;
        uint64_t rx_observed_buffers =
            stream_loopback_rx_observed_delta(dev, rx_observed_base, rx_buffers);
        uint64_t outstanding = tx_buffers > rx_observed_buffers ? tx_buffers - rx_observed_buffers : 0;
        uint64_t rx_pending = tx_buffers > rx_buffers ? tx_buffers - rx_buffers : 0;
        uint64_t tx_target = (pace == STREAM_LOOPBACK_PACE_RX) ? prefill_buffers : window;

        while (!loopback_tx_window_full(outstanding, tx_target)) {
            unsigned n = loopback_tx_batch(tx_target - outstanding);
            int rc;

            if (pace == STREAM_LOOPBACK_PACE_RATE)
                stream_loopback_rate_wait(start_us, tx_buffers, samples_per_buf, sample_rate);

            for (unsigned b = 0; b < n; b++)
                stream_write_pn_data((uint32_t *)tx_buf + b * words_per_buf, words_per_buf, &seed_wr, mask);
            rc = m2sdr_sync_tx(dev, tx_buf, n * samples_per_buf, NULL, 1000);
            if (rc != M2SDR_ERR_OK) {
                fprintf(stderr, "m2sdr_sync_tx failed: %s\n", m2sdr_strerror(rc));
                goto cleanup_disable_loopback;
            }
            tx_buffers += n;
            outstanding += n;
            rx_pending += n;
            did_work = 1;

            if (pace == STREAM_LOOPBACK_PACE_RATE)
                break;
        }

        if (rx_pending > 0) {
            int timeout_ms = (pace == STREAM_LOOPBACK_PACE_RX ||
                loopback_tx_window_full(outstanding, tx_target)) ? 1000 : 0;
            int rc = m2sdr_sync_rx(dev, rx_buf, samples_per_buf, NULL, timeout_ms);
            if (rc == M2SDR_ERR_OK) {
                uint32_t errors;

                if (!seed_synced && mask == 0xffffffffu) {
                    uint32_t observed_seed = stream_pn_seed_from_word(((const uint32_t *)rx_buf)[0]);
                    uint32_t tmp_seed = observed_seed;

                    if (observed_seed >= seed_wr ||
                        stream_check_pn_data((const uint32_t *)rx_buf, words_per_buf, &tmp_seed, mask, false) != 0) {
                        rx_buffers++;
                        rx_pending--;
                        if (outstanding > 0)
                            outstanding--;
                        startup_discard_buffers++;
                        did_work = 1;
                        last_progress_us = get_time_us();
                        continue;
                    }
                    if (observed_seed > seed_rd) {
                        startup_skip_words = observed_seed - seed_rd;
                        seed_rd = observed_seed;
                    }
                    seed_synced = true;
                }

                rx_buffers++;
                rx_pending--;
                if (outstanding > 0)
                    outstanding--;
                errors = stream_check_pn_data((const uint32_t *)rx_buf, words_per_buf, &seed_rd, mask,
                    checked_buffers == 0);
                total_errors += errors;
                checked_buffers++;
                did_work = 1;
                last_progress_us = get_time_us();
                if (errors)
                    status = 1;
            } else if (rc != M2SDR_ERR_TIMEOUT) {
                fprintf(stderr, "m2sdr_sync_rx failed: %s\n", m2sdr_strerror(rc));
                goto cleanup_disable_loopback;
            } else if (loopback_tx_window_full(outstanding, tx_target)) {
                fprintf(stderr, "m2sdr_sync_rx failed: timeout with TX window full\n");
                goto cleanup_disable_loopback;
            } else if ((get_time_us() - last_progress_us) > 1000000) {
                fprintf(stderr, "m2sdr_sync_rx failed: timeout waiting for loopback data\n");
                goto cleanup_disable_loopback;
            }
        }

        int64_t now = get_time_ms();
        int64_t elapsed = now - last_time;
        if (elapsed > LOOPBACK_PROGRESS_MS) {
            struct m2sdr_liteeth_udp_stats stats;
            uint64_t delta = checked_buffers - last_checked_buffers;
            double gbps = (double)delta * M2SDR_BUFFER_BYTES * 8.0 / ((double)elapsed * 1e6);
            last_gbps = gbps;

            if (verbose) {
                if (i % 10 == 0)
                    printf("\e[1mSTREAM_Gbps\tTX_BUFFERS\tRX_BUFFERS\tERRORS\tSTART_SKIP\tSTART_DROP\tKDROP\tSRC_DROP\tRING_FULL\tTX_SEND_ERR\e[0m\n");
                i++;

                if (m2sdr_liteeth_get_udp_stats(dev, &stats) == M2SDR_ERR_OK) {
                    printf("%14.2f\t%10" PRIu64 "\t%10" PRIu64 "\t%6" PRIu64 "\t%10" PRIu64 "\t%10" PRIu64 "\t%5" PRIu64 "\t%8" PRIu64 "\t%9" PRIu64 "\t%11" PRIu64 "\n",
                        gbps,
                        tx_buffers,
                        rx_buffers,
                        total_errors,
                        startup_skip_words,
                        startup_discard_buffers,
                        stats.rx_kernel_drops,
                        stats.rx_source_drops,
                        stats.rx_ring_full_events,
                        stats.tx_send_errors);
                } else {
                    printf("%14.2f\t%10" PRIu64 "\t%10" PRIu64 "\t%6" PRIu64 "\t%10" PRIu64 "\t%10" PRIu64 "\t%5u\t%8u\t%9u\t%11u\n",
                        gbps, tx_buffers, rx_buffers, total_errors, startup_skip_words, startup_discard_buffers, 0u, 0u, 0u, 0u);
                }
            } else {
                loopback_print_compact_progress(gbps, checked_buffers, total_errors, dev);
            }

            last_time = now;
            last_checked_buffers = checked_buffers;
        }

        if (!did_work)
            usleep(1000);
    }

    if (checked_buffers > 0 && total_errors == 0) {
        double final_gbps = last_gbps > 0.0 ?
            last_gbps : loopback_average_gbps(checked_buffers, start_us);

        printf("PASS: checked %" PRIu64 " buffers, 0 errors, RX %.2f Gbps\n",
            checked_buffers, final_gbps);
        if (startup_skip_words || startup_discard_buffers) {
            printf("Note: synchronized");
            if (startup_skip_words)
                printf(" after skipping %" PRIu64 " startup words", startup_skip_words);
            if (startup_discard_buffers)
                printf("%sdiscarding %" PRIu64 " stale startup buffers",
                    startup_skip_words ? " and " : " after ", startup_discard_buffers);
            printf(".\n");
        }
        status = 0;
    } else {
        if (checked_buffers == 0)
            printf("Stream loopback test failed: no synchronized RX data after discarding %" PRIu64 " stale startup buffers.\n",
                startup_discard_buffers);
        else
            printf("Stream loopback test failed: %" PRIu64 " data errors over %" PRIu64 " buffers.\n",
                total_errors, checked_buffers);
        printf("Diagnostics: tx=%" PRIu64 " rx=%" PRIu64 " checked=%" PRIu64
               " start_skip=%" PRIu64 " stale_start=%" PRIu64 "\n",
            tx_buffers, rx_buffers, checked_buffers,
            startup_skip_words, startup_discard_buffers);
        loopback_print_stream_diagnostics(dev);
    }

cleanup_disable_loopback:
#ifdef USE_LITEETH
    (void)m2sdr_liteeth_set_rx_timeout_recovery(dev, true);
#endif
    (void)loopback_reset_datapath(dev, "cleanup");
cleanup:
    free(tx_buf);
    free(rx_buf);
    m2sdr_close(dev);
    return status;
}

#ifdef USE_LITEETH
static int eth_rfic_rx_sweep(int duration)
{
    static const int64_t rates[] = {
        1920000,
        3840000,
        7680000,
        15360000,
        30720000,
        61440000,
    };
    enum m2sdr_format format = M2SDR_FORMAT_SC16_Q11;
    const unsigned samples_per_buf = m2sdr_bytes_to_samples(format, M2SDR_BUFFER_BYTES);
    uint8_t *rx_buf = NULL;
    int status = 0;

    if (duration <= 0)
        duration = 1;
    if (!m2sdr_cli_finalize_device(&g_cli_dev))
        return 1;

    rx_buf = aligned_alloc(64, M2SDR_BUFFER_BYTES);
    if (!rx_buf) {
        fprintf(stderr, "buffer allocation failed\n");
        return 1;
    }

    signal(SIGINT, intHandler);
    keep_running = 1;

    printf("\e[1m[> LiteEth RFIC RX sweep:\e[0m\n");
    printf("--------------------------\n");
    printf("Device      : %s\n", m2sdr_cli_device_id(&g_cli_dev));
    printf("Duration    : %d s/rate\n", duration);
    printf("Buffer      : %u bytes / %u samples\n", M2SDR_BUFFER_BYTES, samples_per_buf);
    printf("\e[1mRATE(MSPS)\tRX_Gbps\tBUFFERS\tKDROP\tSRC_DROP\tRING_FULL\tRECOVERIES\tSTATUS\e[0m\n");

    for (unsigned i = 0; keep_running && i < (sizeof(rates) / sizeof(rates[0])); i++) {
        struct m2sdr_dev *dev = NULL;
        struct m2sdr_config cfg;
        struct m2sdr_liteeth_udp_stats stats;
        uint64_t buffers = 0;
        int64_t start_ms;
        int rc;
        const char *rate_status = "ok";

        rc = m2sdr_open(&dev, m2sdr_cli_device_id(&g_cli_dev));
        if (rc != M2SDR_ERR_OK) {
            m2sdr_print_open_error(m2sdr_cli_device_id(&g_cli_dev), rc);
            free(rx_buf);
            return 1;
        }

        m2sdr_config_init(&cfg);
        cfg.sample_rate = (double)rates[i];
        cfg.bandwidth = (double)rates[i];
        cfg.loopback = 0;

        rc = m2sdr_apply_config(dev, &cfg);
        if (rc != M2SDR_ERR_OK) {
            printf("%10.2f\t%7.2f\t%7u\t%5u\t%8u\t%9u\t%10u\t%s\n",
                (double)rates[i] / 1e6, 0.0, 0u, 0u, 0u, 0u, 0u, m2sdr_strerror(rc));
            m2sdr_close(dev);
            status = 1;
            continue;
        }

        rc = m2sdr_sync_config(dev, M2SDR_RX, format, 64, samples_per_buf, 0, 1000);
        if (rc != M2SDR_ERR_OK) {
            printf("%10.2f\t%7.2f\t%7u\t%5u\t%8u\t%9u\t%10u\t%s\n",
                (double)rates[i] / 1e6, 0.0, 0u, 0u, 0u, 0u, 0u, m2sdr_strerror(rc));
            m2sdr_close(dev);
            status = 1;
            continue;
        }

        start_ms = get_time_ms();
        while (keep_running && (get_time_ms() - start_ms) < (int64_t)duration * 1000) {
            rc = m2sdr_sync_rx(dev, rx_buf, samples_per_buf, NULL, 1000);
            if (rc != M2SDR_ERR_OK) {
                rate_status = m2sdr_strerror(rc);
                status = 1;
                break;
            }
            buffers++;
        }

        memset(&stats, 0, sizeof(stats));
        (void)m2sdr_liteeth_get_udp_stats(dev, &stats);
        double elapsed_ms = (double)(get_time_ms() - start_ms);
        double gbps = elapsed_ms > 0.0
            ? (double)buffers * M2SDR_BUFFER_BYTES * 8.0 / (elapsed_ms * 1e6)
            : 0.0;

        printf("%10.2f\t%7.2f\t%7" PRIu64 "\t%5" PRIu64 "\t%8" PRIu64 "\t%9" PRIu64 "\t%10" PRIu64 "\t%s\n",
            (double)rates[i] / 1e6,
            gbps,
            buffers,
            stats.rx_kernel_drops,
            stats.rx_source_drops,
            stats.rx_ring_full_events,
            stats.rx_timeout_recoveries,
            rate_status);

        m2sdr_close(dev);
    }

    free(rx_buf);
    return status;
}
#endif

#define RFIC_LOOPBACK_SYNC_LANES       32u
#define RFIC_LOOPBACK_SEARCH_LANES   1024u
#define RFIC_LOOPBACK_LANES_PER_WORD    4u
#define RFIC_LOOPBACK_MAX_DELAY_BUFS  128u
/* RX lag searched for the TX pattern: TX window, gateware FIFOs and the RX backlog of the host
 * (~100 buffers measured over USB3 at 46.08 MSPS 2T2R, where the host has a 2% margin). */
#define RFIC_LOOPBACK_SEARCH_BUFS     512u
#define RFIC_LOOPBACK_PREFILL_BUFS     STREAM_LOOPBACK_PREFILL_BUFS
#define RFIC_DATA_LOOPBACK_PREFILL_BUFS  STREAM_LOOPBACK_PREFILL_BUFS
#define RFIC_LOOPBACK_DRAIN_BUFS      256u
#define RFIC_LOOPBACK_WARMUP_MS      4000u
#define RFIC_LOOPBACK_MIN_DURATION_S    8u
#define RFIC_PRBS_SEED             0x0a54u
#define RFIC_PRBS_LEN               65535u
#define RFIC_PRBS_SYNC_LANES          128u
#define RFIC_PRBS_MAX_STALE_BUFS      128u

static uint32_t rfic_loopback_mix32(uint64_t x)
{
    x += UINT64_C(0x9e3779b97f4a7c15);
    x = (x ^ (x >> 30)) * UINT64_C(0xbf58476d1ce4e5b9);
    x = (x ^ (x >> 27)) * UINT64_C(0x94d049bb133111eb);
    x ^= x >> 31;
    return (uint32_t)(x ^ (x >> 32));
}

static uint16_t rfic_loopback_lane12(uint32_t run_seed, uint64_t lane)
{
    uint64_t word = lane / RFIC_LOOPBACK_LANES_PER_WORD;
    uint64_t key = ((uint64_t)run_seed << 32) ^ word;
    return (uint16_t)(rfic_loopback_mix32(key) & 0x0fffu);
}

static int16_t rfic_loopback_sign_extend12(uint16_t v)
{
    v &= 0x0fffu;
    return (int16_t)((v & 0x0800u) ? (v | 0xf000u) : v);
}

static void rfic_loopback_fill(int16_t *buf, unsigned lanes, uint64_t *lane_wr, uint32_t run_seed)
{
    for (unsigned i = 0; i < lanes; i++) {
        buf[i] = rfic_loopback_sign_extend12(rfic_loopback_lane12(run_seed, *lane_wr));
        *lane_wr += 1;
    }
}

static uint64_t rfic_loopback_check(const int16_t *buf,
                                    unsigned lanes,
                                    uint64_t *lane_rd,
                                    uint32_t run_seed,
                                    bool verbose)
{
    uint64_t errors = 0;

    for (unsigned i = 0; i < lanes; i++) {
        uint16_t got = (uint16_t)buf[i] & 0x0fffu;
        uint16_t expected = rfic_loopback_lane12(run_seed, *lane_rd);

        if (unlikely(got != expected)) {
            if (verbose && errors < 8) {
                fprintf(stderr, "rfic loopback mismatch[%u]: got=0x%03x expected=0x%03x\n",
                    i, got, expected);
            }
            errors++;
        }
        *lane_rd += 1;
    }

    return errors;
}

static bool rfic_loopback_match_at(const int16_t *buf,
                                   unsigned lanes,
                                   unsigned sync_lanes,
                                   uint64_t lane,
                                   uint32_t run_seed)
{
    if (lanes < sync_lanes || sync_lanes < RFIC_LOOPBACK_SYNC_LANES)
        return false;

    for (unsigned i = 0; i < sync_lanes; i++) {
        uint16_t got = (uint16_t)buf[i] & 0x0fffu;
        uint16_t expected = rfic_loopback_lane12(run_seed, lane + i);

        if (got != expected)
            return false;
    }

    return true;
}

static bool rfic_loopback_find_sync(const int16_t *buf,
                                    unsigned lanes,
                                    uint64_t lane_wr,
                                    uint64_t *lane_rd,
                                    uint32_t run_seed)
{
    unsigned sync_lanes = lanes < RFIC_LOOPBACK_SEARCH_LANES ? lanes : RFIC_LOOPBACK_SEARCH_LANES;
    uint64_t search_lanes = (uint64_t)RFIC_LOOPBACK_SEARCH_BUFS * lanes;
    uint64_t start_lane = 0;

    if (lane_wr < sync_lanes || sync_lanes < RFIC_LOOPBACK_SYNC_LANES)
        return false;

    if (lane_wr > search_lanes)
        start_lane = lane_wr - search_lanes;
    start_lane &= ~(uint64_t)(RFIC_LOOPBACK_LANES_PER_WORD - 1u);

    /* Search from the newest candidate back: the RX data is only a few buffers behind TX (the
     * outstanding window plus the loop latency), so the match is near the end of the range.
     * Scanning from the oldest end took milliseconds, longer than the TX lead of the test,
     * and the TX underflow it caused aired stale buffers that were then counted as errors. */
    uint64_t lane = (lane_wr - sync_lanes) & ~(uint64_t)(RFIC_LOOPBACK_LANES_PER_WORD - 1u);
    for (;;) {
        if (rfic_loopback_match_at(buf, lanes, sync_lanes, lane, run_seed)) {
            *lane_rd = lane;
            return true;
        }
        if (lane < start_lane + RFIC_LOOPBACK_LANES_PER_WORD)
            break;
        lane -= RFIC_LOOPBACK_LANES_PER_WORD;
    }

    return false;
}

static void rfic_loopback_print_rx_preview(const int16_t *buf, unsigned lanes)
{
    unsigned preview = lanes < 16 ? lanes : 16;

    fprintf(stderr, "RFIC loopback RX preview:");
    for (unsigned i = 0; i < preview; i++)
        fprintf(stderr, " %03x", (uint16_t)buf[i] & 0x0fffu);
    fprintf(stderr, "\n");
}

static void rfic_loopback_drain_rx(struct m2sdr_dev *dev,
                                   int16_t *rx_buf,
                                   unsigned samples_per_buf)
{
    for (unsigned i = 0; i < RFIC_LOOPBACK_DRAIN_BUFS; i++) {
        int rc = m2sdr_sync_rx(dev, rx_buf, samples_per_buf, NULL, 10);
        if (rc != M2SDR_ERR_OK)
            break;
    }
}

static int rfic_loopback_test(int duration,
                              enum stream_loopback_pace pace,
                              int64_t sample_rate,
                              unsigned window,
                              bool fpga_data_loopback,
                              bool verbose)
{
    struct m2sdr_dev *dev = NULL;
    struct m2sdr_config cfg;
    enum m2sdr_format format = M2SDR_FORMAT_SC16_Q11;
    const unsigned samples_per_buf = m2sdr_bytes_to_samples(format, M2SDR_BUFFER_BYTES);
    const unsigned lanes_per_buf = M2SDR_BUFFER_BYTES / sizeof(int16_t);
    const unsigned stream_words_per_buf = lanes_per_buf / RFIC_LOOPBACK_LANES_PER_WORD;
    int16_t *tx_buf = NULL;
    int16_t *rx_buf = NULL;
    uint32_t run_seed = (uint32_t)get_time_us();
    uint64_t lane_wr = 0;
    uint64_t lane_rd = 0;
    uint64_t tx_buffers = 0;
    uint64_t rx_buffers = 0;
    uint64_t checked_buffers = 0;
    uint64_t stale_buffers = 0;
    uint64_t warmup_buffers = 0;
    uint64_t startup_skip_lanes = 0;
    uint64_t total_errors = 0;
    uint64_t last_checked_buffers = 0;
    uint64_t last_rx_timeout_recoveries = 0;
    uint64_t rx_observed_base = 0;
    unsigned prefill_buffers;
    uint64_t restart_window;
    bool restart_refilling = false;
    bool restart_waiting = false;
    bool warmup_done = fpga_data_loopback;
    bool seed_synced = false;
    int64_t start_us;
    int64_t last_time;
    int64_t last_rx_progress_us;
    int64_t warmup_end_time = 0;
    int64_t end_time;
    double last_gbps = 0.0;
    int i = 0;
    int rc;
    int status = 1;

    if (duration <= 0)
        duration = fpga_data_loopback ? 1 : RFIC_LOOPBACK_MIN_DURATION_S;
    if (!fpga_data_loopback && duration < (int)RFIC_LOOPBACK_MIN_DURATION_S)
        duration = RFIC_LOOPBACK_MIN_DURATION_S;
    if (window == 0)
        window = 1;
    if (sample_rate <= 0)
        sample_rate = DEFAULT_SAMPLERATE;
    unsigned max_prefill_buffers = fpga_data_loopback ?
        RFIC_DATA_LOOPBACK_PREFILL_BUFS : RFIC_LOOPBACK_PREFILL_BUFS;
    prefill_buffers = window < max_prefill_buffers ? window : max_prefill_buffers;
    restart_window = window + prefill_buffers;

    if (!m2sdr_cli_finalize_device(&g_cli_dev))
        return 1;

    rc = m2sdr_open(&dev, m2sdr_cli_device_id(&g_cli_dev));
    if (rc != M2SDR_ERR_OK) {
        m2sdr_print_open_error(m2sdr_cli_device_id(&g_cli_dev), rc);
        return 1;
    }

    tx_buf = aligned_alloc(64, LOOPBACK_TX_BATCH_BUFS * M2SDR_BUFFER_BYTES);
    rx_buf = aligned_alloc(64, M2SDR_BUFFER_BYTES);
    if (!tx_buf || !rx_buf) {
        fprintf(stderr, "buffer allocation failed\n");
        goto cleanup;
    }

    signal(SIGINT, intHandler);
    keep_running = 1;

    printf("\e[1m[> %s:\e[0m\n",
        fpga_data_loopback ? "FPGA PHY loopback test" : "AD9361 digital loopback test");
    printf("--------------------------------------\n");
    printf("Device      : %s\n", m2sdr_cli_device_id(&g_cli_dev));
    printf("Sample rate : %" PRId64 " S/s\n", sample_rate);
    printf("Duration    : %d s\n", duration);
    printf("Mode        : pace=%s, window=%u buffers\n",
        stream_loopback_pace_name(pace), window);
    printf("Path        : host TX -> %s -> host RX\n",
        fpga_data_loopback ? "FPGA RFIC data loopback" : "AD9361 digital loopback");
    if (!fpga_data_loopback)
        printf("Warmup      : %u ms ignored before checking\n", RFIC_LOOPBACK_WARMUP_MS);
    if (verbose) {
        printf("Buffer      : %u bytes / %u samples / %u int16 lanes\n",
            M2SDR_BUFFER_BYTES, samples_per_buf, lanes_per_buf);
        printf("RFIC words  : %u per buffer\n", stream_words_per_buf);
        printf("Pattern seed: 0x%08x\n", run_seed);
        printf("Precision   : 12-bit compare on lane[11:0]\n");
        printf("TX prefill  : %u buffers\n", prefill_buffers);
        printf("Restart fill: %" PRIu64 " outstanding buffers\n", restart_window);
    }
    fflush(stdout);

    rc = loopback_reset_datapath(dev, NULL);
    if (rc != M2SDR_ERR_OK)
        goto cleanup;

    m2sdr_config_init(&cfg);
    cfg.sample_rate = sample_rate;
    cfg.bandwidth = sample_rate;
    cfg.loopback = fpga_data_loopback ? 0 : 1;
    cfg.enable_8bit_mode = false;
    (void)m2sdr_set_log_enabled(verbose);
    rc = m2sdr_apply_config(dev, &cfg);
    (void)m2sdr_set_log_enabled(true);
    if (rc != M2SDR_ERR_OK) {
        fprintf(stderr, "m2sdr_apply_config failed: %s\n", m2sdr_strerror(rc));
        goto cleanup;
    }

    rc = loopback_reset_datapath(dev, NULL);
    if (rc != M2SDR_ERR_OK)
        goto cleanup_disable_loopback;

    rc = loopback_config_sync_streams(dev, format, samples_per_buf, true);
    if (rc != M2SDR_ERR_OK)
        goto cleanup_disable_loopback;
#ifdef USE_LITEETH
    if (fpga_data_loopback) {
        rc = m2sdr_liteeth_set_rx_timeout_recovery(dev, false);
        if (rc != M2SDR_ERR_OK && rc != M2SDR_ERR_UNSUPPORTED) {
            fprintf(stderr, "m2sdr_liteeth_set_rx_timeout_recovery(disable) failed: %s\n",
                m2sdr_strerror(rc));
            goto cleanup_disable_loopback;
        }
    }
#endif

#ifdef CSR_CROSSBAR_MUX_SEL_ADDR
    /* Keep LiteEth TX packets in the Ethernet-side FIFO during the explicit
     * test prefill. Releasing the crossbar after prefill avoids startup gaps
     * in the RFIC TX stream caused by host packet scheduling latency.
     * LiteEth only: the crossbar port is the one of the link (the library
     * selects it), and port 1 would take the TX stream away from another link. */
    if (loopback_is_liteeth(dev) && m2sdr_reg_write(dev, CSR_CROSSBAR_MUX_SEL_ADDR, 0) != 0) {
        fprintf(stderr, "m2sdr TX prefill hold failed\n");
        goto cleanup_disable_loopback;
    }
#endif

    if (fpga_data_loopback) {
        bool enabled = false;

        if (m2sdr_set_rfic_data_loopback(dev, true) != M2SDR_ERR_OK) {
            fprintf(stderr, "m2sdr_set_rfic_data_loopback(enable) failed\n");
            goto cleanup_disable_loopback;
        }
        if (m2sdr_get_rfic_data_loopback(dev, &enabled) != M2SDR_ERR_OK || !enabled) {
            fprintf(stderr, "m2sdr_set_rfic_data_loopback(enable) did not latch\n");
            goto cleanup_disable_loopback;
        }

        /* Let the CSR cross into the RFIC clock domain before TX is released. */
        usleep(1000);
        rfic_loopback_drain_rx(dev, rx_buf, samples_per_buf);
    }

    if (prefill_buffers > 0) {
        while (tx_buffers < prefill_buffers) {
            unsigned n = loopback_tx_batch(prefill_buffers - tx_buffers);

            for (unsigned b = 0; b < n; b++)
                rfic_loopback_fill(tx_buf + b * lanes_per_buf, lanes_per_buf, &lane_wr, run_seed);
            rc = m2sdr_sync_tx(dev, tx_buf, n * samples_per_buf, NULL, 1000);
            if (rc != M2SDR_ERR_OK) {
                fprintf(stderr, "m2sdr_sync_tx prefill failed: %s\n", m2sdr_strerror(rc));
                goto cleanup_disable_loopback;
            }
            tx_buffers += n;
        }
    }

#ifdef CSR_CROSSBAR_MUX_SEL_ADDR
    if (loopback_is_liteeth(dev) && m2sdr_reg_write(dev, CSR_CROSSBAR_MUX_SEL_ADDR, 1) != 0) {
        fprintf(stderr, "m2sdr TX prefill release failed\n");
        goto cleanup_disable_loopback;
    }
#endif
    {
        struct m2sdr_liteeth_udp_stats stats;
        if (m2sdr_liteeth_get_udp_stats(dev, &stats) == M2SDR_ERR_OK)
            rx_observed_base = stats.rx_buffers;
    }

    last_time = get_time_ms();
    warmup_end_time = last_time + (fpga_data_loopback ? 0 : RFIC_LOOPBACK_WARMUP_MS);
    start_us = get_time_us();
    last_rx_progress_us = start_us;
    end_time = last_time + (int64_t)duration * 1000;
    while (keep_running && get_time_ms() < end_time) {
        int did_work = 0;
        uint64_t rx_observed_buffers =
            stream_loopback_rx_observed_delta(dev, rx_observed_base, rx_buffers);
        uint64_t outstanding = tx_buffers > rx_observed_buffers ? tx_buffers - rx_observed_buffers : 0;
        uint64_t tx_target = (pace == STREAM_LOOPBACK_PACE_RX) ? prefill_buffers : window;

        if (pace == STREAM_LOOPBACK_PACE_RX && restart_refilling)
            tx_target = restart_window;

        while (!loopback_tx_window_full(outstanding, tx_target)) {
            unsigned n = loopback_tx_batch(tx_target - outstanding);

            if (pace == STREAM_LOOPBACK_PACE_RATE && tx_buffers >= prefill_buffers) {
                uint64_t paced_tx_buffers = tx_buffers - prefill_buffers + 1;
                stream_loopback_rate_wait(start_us, paced_tx_buffers, stream_words_per_buf, sample_rate);
            }
            for (unsigned b = 0; b < n; b++)
                rfic_loopback_fill(tx_buf + b * lanes_per_buf, lanes_per_buf, &lane_wr, run_seed);
            rc = m2sdr_sync_tx(dev, tx_buf, n * samples_per_buf, NULL, 1000);
            if (rc != M2SDR_ERR_OK) {
                fprintf(stderr, "m2sdr_sync_tx failed: %s\n", m2sdr_strerror(rc));
                goto cleanup_disable_loopback;
            }
            tx_buffers += n;
            outstanding += n;
            did_work = 1;
        }

        if (restart_refilling && loopback_tx_window_full(outstanding, tx_target)) {
            restart_refilling = false;
            restart_waiting = true;
        }

        if (outstanding > 0) {
            int timeout_ms = (pace == STREAM_LOOPBACK_PACE_RX) ?
                STREAM_LOOPBACK_RX_TIMEOUT_MS : 1000;
            if (fpga_data_loopback)
                timeout_ms = 1000;
            rc = m2sdr_sync_rx(dev, rx_buf, samples_per_buf, NULL, timeout_ms);
            if (rc != M2SDR_ERR_OK) {
                if (rc == M2SDR_ERR_TIMEOUT && fpga_data_loopback) {
                    fprintf(stderr, "m2sdr_sync_rx failed: timeout waiting for FPGA PHY loopback data\n");
                    goto cleanup_disable_loopback;
                }
                if (rc == M2SDR_ERR_TIMEOUT && pace == STREAM_LOOPBACK_PACE_RX) {
                    if (!restart_refilling && !restart_waiting) {
                        restart_refilling = true;
                        seed_synced = false;
                        did_work = 1;
                        continue;
                    }
                    if (restart_waiting &&
                        (get_time_us() - last_rx_progress_us) > STREAM_LOOPBACK_STALL_US) {
                        fprintf(stderr, "m2sdr_sync_rx failed: stalled after TX refill\n");
                        goto cleanup_disable_loopback;
                    }
                    continue;
                }
                fprintf(stderr, "m2sdr_sync_rx failed: %s\n", m2sdr_strerror(rc));
                goto cleanup_disable_loopback;
            }
            rx_buffers++;
            if (outstanding > 0)
                outstanding--;
            did_work = 1;
            restart_waiting = false;

            struct m2sdr_liteeth_udp_stats stats;
            int64_t now_us = get_time_us();
            last_rx_progress_us = now_us;

            if (m2sdr_liteeth_get_udp_stats(dev, &stats) == M2SDR_ERR_OK &&
                stats.rx_timeout_recoveries != last_rx_timeout_recoveries) {
                last_rx_timeout_recoveries = stats.rx_timeout_recoveries;
                if (pace == STREAM_LOOPBACK_PACE_RX)
                    restart_refilling = true;
                seed_synced = false;
                continue;
            }

            if (!warmup_done) {
                warmup_buffers++;
                if (get_time_ms() < warmup_end_time)
                    continue;
                warmup_done = true;
                last_time = get_time_ms();
                last_checked_buffers = checked_buffers;
            }

            if (!seed_synced) {
                if (!rfic_loopback_find_sync(rx_buf, lanes_per_buf, lane_wr, &lane_rd, run_seed)) {
                    stale_buffers++;
                    if (verbose && stale_buffers == 1)
                        rfic_loopback_print_rx_preview(rx_buf, lanes_per_buf);
                    if (stale_buffers > RFIC_LOOPBACK_MAX_DELAY_BUFS) {
                        if (!verbose)
                            rfic_loopback_print_rx_preview(rx_buf, lanes_per_buf);
                        fprintf(stderr, "RFIC loopback sync failed after %" PRIu64 " stale buffers.\n",
                            stale_buffers);
                        goto cleanup_disable_loopback;
                    }
                    continue;
                }
                startup_skip_lanes = lane_rd;
                seed_synced = true;
            }

            uint64_t errors = rfic_loopback_check(rx_buf, lanes_per_buf, &lane_rd, run_seed,
                total_errors == 0);
            total_errors += errors;
            checked_buffers++;
            if (errors)
                status = 1;
        }

        int64_t now = get_time_ms();
        int64_t elapsed = now - last_time;
        if (elapsed > LOOPBACK_PROGRESS_MS) {
            struct m2sdr_liteeth_udp_stats stats;
            uint64_t delta = checked_buffers - last_checked_buffers;
            double gbps = (double)delta * M2SDR_BUFFER_BYTES * 8.0 / ((double)elapsed * 1e6);
            uint64_t rx_kernel_drops = 0;
            uint64_t rx_source_drops = 0;
            uint64_t rx_ring_full = 0;
            uint64_t rx_recoveries = 0;
            uint64_t tx_send_errors = 0;
            last_gbps = gbps;

            if (m2sdr_liteeth_get_udp_stats(dev, &stats) == M2SDR_ERR_OK) {
                rx_kernel_drops = stats.rx_kernel_drops;
                rx_source_drops = stats.rx_source_drops;
                rx_ring_full = stats.rx_ring_full_events;
                rx_recoveries = stats.rx_timeout_recoveries;
                tx_send_errors = stats.tx_send_errors;
            }

            if (verbose) {
                if (i % 10 == 0)
                    printf("\e[1mRFIC_LB_Gbps\tTX_BUFFERS\tRX_BUFFERS\tCHECKED\tERRORS\tSTART_SKIP\tWARMUP\tSTALE\tKDROP\tSRC_DROP\tRING_FULL\tRECOV\tTX_SEND_ERR\e[0m\n");
                i++;
                printf("%12.2f\t%10" PRIu64 "\t%10" PRIu64 "\t%7" PRIu64 "\t%6" PRIu64 "\t%10" PRIu64 "\t%6" PRIu64 "\t%5" PRIu64 "\t%5" PRIu64 "\t%8" PRIu64 "\t%9" PRIu64 "\t%5" PRIu64 "\t%11" PRIu64 "\n",
                    gbps, tx_buffers, rx_buffers, checked_buffers, total_errors,
                    startup_skip_lanes, warmup_buffers, stale_buffers,
                    rx_kernel_drops, rx_source_drops, rx_ring_full,
                    rx_recoveries, tx_send_errors);
            } else if (checked_buffers != last_checked_buffers ||
                       total_errors || rx_kernel_drops || rx_source_drops ||
                       rx_ring_full || rx_recoveries || tx_send_errors) {
                loopback_print_compact_progress(gbps, checked_buffers, total_errors, dev);
            }

            last_time = now;
            last_checked_buffers = checked_buffers;
        }

        if (!did_work)
            usleep(1000);
    }

    if (!seed_synced) {
        fprintf(stderr, "RFIC loopback test failed: no synchronized RX data.\n");
        printf("Diagnostics: tx=%" PRIu64 " rx=%" PRIu64 " checked=%" PRIu64
               " errors=%" PRIu64 " warmup=%" PRIu64 " stale=%" PRIu64 "\n",
            tx_buffers, rx_buffers, checked_buffers,
            total_errors, warmup_buffers, stale_buffers);
        loopback_print_stream_diagnostics(dev);
    } else if (total_errors == 0) {
        double final_gbps = last_gbps > 0.0 ?
            last_gbps : loopback_average_gbps(checked_buffers, start_us);

        printf("PASS: checked %" PRIu64 " buffers, 0 errors, RX %.2f Gbps\n",
            checked_buffers, final_gbps);
        if (startup_skip_lanes || warmup_buffers || stale_buffers) {
            printf("Note:");
            if (warmup_buffers)
                printf(" ignored warmup=%" PRIu64 " buffers", warmup_buffers);
            if (startup_skip_lanes)
                printf("%ssynchronized after skipping %" PRIu64 " startup lanes",
                    warmup_buffers ? "; " : " ", startup_skip_lanes);
            if (stale_buffers)
                printf("%sdiscarded %" PRIu64 " stale startup buffer%s",
                    (startup_skip_lanes || warmup_buffers) ? "; " : " ",
                    stale_buffers, stale_buffers == 1 ? "" : "s");
            printf(".\n");
        }
        status = 0;
    } else {
        printf("RFIC loopback test failed: %" PRIu64 " lane errors over %" PRIu64 " buffers.\n",
            total_errors, checked_buffers);
        printf("Diagnostics: tx=%" PRIu64 " rx=%" PRIu64
               " start_skip=%" PRIu64 " warmup=%" PRIu64 " stale=%" PRIu64 "\n",
            tx_buffers, rx_buffers, startup_skip_lanes, warmup_buffers, stale_buffers);
        loopback_print_stream_diagnostics(dev);
    }

cleanup_disable_loopback:
    if (fpga_data_loopback && rx_buf)
        rfic_loopback_drain_rx(dev, rx_buf, samples_per_buf);
    (void)loopback_reset_datapath(dev, "cleanup");
    if (m2sdr_set_rfic_data_loopback(dev, false) != M2SDR_ERR_OK)
        fprintf(stderr, "m2sdr_set_rfic_data_loopback(disable) failed\n");
    if (m2sdr_set_rfic_loopback(dev, 0) != M2SDR_ERR_OK)
        fprintf(stderr, "m2sdr_set_rfic_loopback(disable) failed\n");
cleanup:
    free(tx_buf);
    free(rx_buf);
    m2sdr_close(dev);
    return status;
}

#ifdef USE_LITEETH
struct rfic_prbs_phase {
    unsigned phase;
    unsigned lane_mod;
};

static uint16_t rfic_prbs_next(uint16_t state)
{
    uint16_t feedback =
        ((state >> 1)  ^ (state >> 2)  ^ (state >> 4)  ^ (state >> 5)  ^
         (state >> 6)  ^ (state >> 7)  ^ (state >> 8)  ^ (state >> 9)  ^
         (state >> 10) ^ (state >> 11) ^ (state >> 12) ^ (state >> 13) ^
         (state >> 14) ^ (state >> 15)) & 0x1u;

    return (uint16_t)(((state << 1) & 0xfffeu) | feedback);
}

static void rfic_prbs_build_sequence(uint16_t *seq)
{
    uint16_t state = RFIC_PRBS_SEED;

    for (unsigned i = 0; i < RFIC_PRBS_LEN; i++) {
        seq[i] = state & 0x0fffu;
        state = rfic_prbs_next(state);
    }
}

static unsigned rfic_prbs_word_step(enum m2sdr_channel_layout channel_layout)
{
    return channel_layout == M2SDR_CHANNEL_LAYOUT_1T1R ? 2u : 1u;
}

static unsigned rfic_prbs_lane_step(enum m2sdr_channel_layout channel_layout,
                                    unsigned lane_in_word)
{
    if (channel_layout == M2SDR_CHANNEL_LAYOUT_1T1R && lane_in_word >= 2)
        return 1u;
    return 0u;
}

static uint16_t rfic_prbs_expected(const uint16_t *seq,
                                   const struct rfic_prbs_phase *phase,
                                   enum m2sdr_channel_layout channel_layout,
                                   unsigned lane)
{
    unsigned lane_index = phase->lane_mod + lane;
    unsigned word_advance = lane_index / RFIC_LOOPBACK_LANES_PER_WORD;
    unsigned lane_in_word = lane_index % RFIC_LOOPBACK_LANES_PER_WORD;
    unsigned phase_advance = word_advance * rfic_prbs_word_step(channel_layout);

    phase_advance += rfic_prbs_lane_step(channel_layout, lane_in_word);
    return seq[(phase->phase + phase_advance) % RFIC_PRBS_LEN];
}

static void rfic_prbs_advance(struct rfic_prbs_phase *phase,
                              enum m2sdr_channel_layout channel_layout,
                              unsigned lanes)
{
    unsigned total = phase->lane_mod + lanes;
    unsigned word_advance = total / RFIC_LOOPBACK_LANES_PER_WORD;

    phase->phase = (phase->phase +
        word_advance * rfic_prbs_word_step(channel_layout)) % RFIC_PRBS_LEN;
    phase->lane_mod = total % RFIC_LOOPBACK_LANES_PER_WORD;
}

static bool rfic_prbs_match_at(const int16_t *buf,
                               unsigned lanes,
                               const uint16_t *seq,
                               const struct rfic_prbs_phase *phase,
                               enum m2sdr_channel_layout channel_layout)
{
    unsigned sync_lanes = lanes < RFIC_PRBS_SYNC_LANES ? lanes : RFIC_PRBS_SYNC_LANES;

    if (sync_lanes == 0)
        return false;

    for (unsigned i = 0; i < sync_lanes; i++) {
        uint16_t got = (uint16_t)buf[i] & 0x0fffu;
        uint16_t expected = rfic_prbs_expected(seq, phase, channel_layout, i);

        if (got != expected)
            return false;
    }

    return true;
}

static bool rfic_prbs_find_sync(const int16_t *buf,
                                unsigned lanes,
                                const uint16_t *seq,
                                struct rfic_prbs_phase *phase,
                                enum m2sdr_channel_layout channel_layout)
{
    struct rfic_prbs_phase candidate;

    if (lanes < RFIC_PRBS_SYNC_LANES)
        return false;

    for (candidate.phase = 0; candidate.phase < RFIC_PRBS_LEN; candidate.phase++) {
        for (candidate.lane_mod = 0;
             candidate.lane_mod < RFIC_LOOPBACK_LANES_PER_WORD;
             candidate.lane_mod++) {
            if (rfic_prbs_match_at(buf, lanes, seq, &candidate, channel_layout)) {
                *phase = candidate;
                return true;
            }
        }
    }

    return false;
}

static uint64_t rfic_prbs_check(const int16_t *buf,
                                unsigned lanes,
                                const uint16_t *seq,
                                struct rfic_prbs_phase *phase,
                                enum m2sdr_channel_layout channel_layout,
                                bool verbose)
{
    uint64_t errors = 0;

    for (unsigned i = 0; i < lanes; i++) {
        uint16_t got = (uint16_t)buf[i] & 0x0fffu;
        uint16_t expected = rfic_prbs_expected(seq, phase, channel_layout, i);

        if (unlikely(got != expected)) {
            if (verbose && errors < 8) {
                fprintf(stderr, "rfic prbs mismatch[%u]: got=0x%03x expected=0x%03x phase=%u lane_mod=%u\n",
                    i, got, expected, phase->phase, phase->lane_mod);
            }
            errors++;
        }
    }

    rfic_prbs_advance(phase, channel_layout, lanes);
    return errors;
}

static void rfic_prbs_print_rx_preview(const int16_t *buf, unsigned lanes)
{
    unsigned preview = lanes < 16 ? lanes : 16;

    fprintf(stderr, "RFIC PRBS RX preview:");
    for (unsigned i = 0; i < preview; i++)
        fprintf(stderr, " %03x", (uint16_t)buf[i] & 0x0fffu);
    fprintf(stderr, "\n");
}

static int rfic_prbs_loopback_test(int duration, int64_t sample_rate)
{
    struct m2sdr_dev *dev = NULL;
    struct m2sdr_config cfg;
    enum m2sdr_format format = M2SDR_FORMAT_SC16_Q11;
    enum m2sdr_channel_layout channel_layout = M2SDR_CHANNEL_LAYOUT_2T2R;
    const unsigned samples_per_buf = m2sdr_bytes_to_samples(format, M2SDR_BUFFER_BYTES);
    const unsigned lanes_per_buf = M2SDR_BUFFER_BYTES / sizeof(int16_t);
    struct rfic_prbs_phase phase = {0, 0};
    uint16_t *seq = NULL;
    int16_t *rx_buf = NULL;
    uint64_t rx_buffers = 0;
    uint64_t checked_buffers = 0;
    uint64_t stale_buffers = 0;
    uint64_t total_errors = 0;
    uint64_t last_checked_buffers = 0;
    bool host_synced = false;
    bool fpga_synced = false;
    int64_t last_time;
    int64_t end_time;
    int i = 0;
    int rc;
    int status = 1;

    if (duration <= 0)
        duration = 1;
    if (sample_rate <= 0)
        sample_rate = DEFAULT_SAMPLERATE;

    if (!m2sdr_cli_finalize_device(&g_cli_dev))
        return 1;

    rc = m2sdr_open(&dev, m2sdr_cli_device_id(&g_cli_dev));
    if (rc != M2SDR_ERR_OK) {
        m2sdr_print_open_error(m2sdr_cli_device_id(&g_cli_dev), rc);
        return 1;
    }

    seq = malloc(RFIC_PRBS_LEN * sizeof(*seq));
    rx_buf = aligned_alloc(64, M2SDR_BUFFER_BYTES);
    if (!seq || !rx_buf) {
        fprintf(stderr, "buffer allocation failed\n");
        goto cleanup;
    }
    rfic_prbs_build_sequence(seq);

    signal(SIGINT, intHandler);
    keep_running = 1;

    printf("\e[1m[> RFIC PRBS loopback test:\e[0m\n");
    printf("----------------------------\n");
    printf("Device      : %s\n", m2sdr_cli_device_id(&g_cli_dev));
    printf("Duration    : %d s\n", duration);
    printf("Sample rate : %" PRId64 " S/s\n", sample_rate);
    printf("Buffer      : %u bytes / %u samples / %u int16 lanes\n",
        M2SDR_BUFFER_BYTES, samples_per_buf, lanes_per_buf);
    printf("Loopback    : FPGA PRBS TX -> AD9361 internal loopback -> FPGA RX -> LiteEth RX\n");
    printf("Precision   : 12-bit compare on lane[11:0]\n");

    m2sdr_config_init(&cfg);
    cfg.sample_rate = sample_rate;
    cfg.bandwidth = sample_rate;
    cfg.loopback = 1;
    cfg.enable_8bit_mode = false;
    channel_layout = cfg.channel_layout;
    rc = loopback_reset_datapath(dev, NULL);
    if (rc != M2SDR_ERR_OK)
        goto cleanup;
    rc = m2sdr_apply_config(dev, &cfg);
    if (rc != M2SDR_ERR_OK) {
        fprintf(stderr, "m2sdr_apply_config failed: %s\n", m2sdr_strerror(rc));
        goto cleanup;
    }

    rc = loopback_reset_datapath(dev, NULL);
    if (rc != M2SDR_ERR_OK)
        goto cleanup_disable_prbs;

    rc = loopback_config_sync_streams(dev, format, samples_per_buf, false);
    if (rc != M2SDR_ERR_OK)
        goto cleanup_disable_prbs;
    rc = m2sdr_set_fpga_prbs_tx(dev, true);
    if (rc != M2SDR_ERR_OK) {
        fprintf(stderr, "m2sdr_set_fpga_prbs_tx(enable) failed: %s\n", m2sdr_strerror(rc));
        goto cleanup_disable_prbs;
    }

    last_time = get_time_ms();
    end_time = last_time + (int64_t)duration * 1000;
    while (keep_running && get_time_ms() < end_time) {
        rc = m2sdr_sync_rx(dev, rx_buf, samples_per_buf, NULL, 1000);
        if (rc != M2SDR_ERR_OK) {
            fprintf(stderr, "m2sdr_sync_rx failed: %s\n", m2sdr_strerror(rc));
            goto cleanup_disable_prbs;
        }
        rx_buffers++;

        /* The FPGA checker status is a register read: once per buffer it takes longer than a
         * buffer lasts on the links where a register access is slow (USB3: 240 to 535 us for
         * 33 us of samples at 30.72 MSPS), the reader falls behind and the stream overflows.
         * Read it while looking for the sequence and with the periodic report. */
        if (!host_synced)
            (void)m2sdr_get_fpga_prbs_rx_synced(dev, &fpga_synced);

        if (!host_synced) {
            if (!rfic_prbs_find_sync(rx_buf, lanes_per_buf, seq, &phase, channel_layout)) {
                stale_buffers++;
                if (stale_buffers == 1)
                    rfic_prbs_print_rx_preview(rx_buf, lanes_per_buf);
                if (stale_buffers > RFIC_PRBS_MAX_STALE_BUFS) {
                    fprintf(stderr, "RFIC PRBS host sync failed after %" PRIu64 " stale buffers (FPGA synced: %s).\n",
                        stale_buffers, fpga_synced ? "yes" : "no");
                    goto cleanup_disable_prbs;
                }
                continue;
            }
            printf("Host PRBS sync: phase=%u lane_mod=%u after %" PRIu64 " stale buffers (FPGA synced: %s).\n",
                phase.phase, phase.lane_mod, stale_buffers, fpga_synced ? "yes" : "no");
            host_synced = true;
        }

        uint64_t errors = rfic_prbs_check(rx_buf, lanes_per_buf, seq, &phase,
            channel_layout, checked_buffers == 0);
        total_errors += errors;
        checked_buffers++;
        if (errors)
            status = 1;

        int64_t now = get_time_ms();
        int64_t elapsed = now - last_time;
        if (elapsed > 500) {
            uint64_t delta = checked_buffers - last_checked_buffers;
            double gbps = (double)delta * M2SDR_BUFFER_BYTES * 8.0 / ((double)elapsed * 1e6);

            (void)m2sdr_get_fpga_prbs_rx_synced(dev, &fpga_synced);
            if (i % 10 == 0)
                printf("\e[1mPRBS_Gbps\tRX_BUFFERS\tCHECKED\tERRORS\tSTALE\tFPGA_SYNC\tPHASE\tLANE_MOD\e[0m\n");
            i++;
            printf("%9.2f\t%10" PRIu64 "\t%7" PRIu64 "\t%6" PRIu64 "\t%5" PRIu64 "\t%9s\t%5u\t%8u\n",
                gbps, rx_buffers, checked_buffers, total_errors, stale_buffers,
                fpga_synced ? "yes" : "no", phase.phase, phase.lane_mod);

            last_time = now;
            last_checked_buffers = checked_buffers;
        }
    }

    (void)m2sdr_get_fpga_prbs_rx_synced(dev, &fpga_synced);
    if (!host_synced) {
        fprintf(stderr, "RFIC PRBS loopback test failed: no synchronized host RX data (FPGA synced: %s).\n",
            fpga_synced ? "yes" : "no");
    } else if (!fpga_synced) {
        fprintf(stderr, "RFIC PRBS loopback test failed: FPGA PRBS checker is not synced.\n");
    } else if (total_errors == 0) {
        printf("RFIC PRBS loopback test passed: checked %" PRIu64 " buffers", checked_buffers);
        if (stale_buffers)
            printf(" after discarding %" PRIu64 " stale startup buffers", stale_buffers);
        printf(".\n");
        status = 0;
    } else {
        struct m2sdr_stream_stats stats;

        printf("RFIC PRBS loopback test failed: %" PRIu64 " lane errors over %" PRIu64 " buffers (FPGA synced: %s).\n",
            total_errors, checked_buffers, fpga_synced ? "yes" : "no");
        /* The sequence is checked across the buffers: lost RX samples give errors on every
         * lane after them, without any fault of the RFIC interface. */
        if (m2sdr_get_stream_stats(dev, M2SDR_RX, &stats) == M2SDR_ERR_OK && stats.overflow_events)
            printf("The RX stream overflowed %" PRIu64 " times: the errors include the samples lost by the host link.\n",
                (uint64_t)stats.overflow_events);
    }

cleanup_disable_prbs:
    (void)loopback_reset_datapath(dev, "cleanup");
    if (m2sdr_set_rfic_loopback(dev, 0) != M2SDR_ERR_OK)
        fprintf(stderr, "m2sdr_set_rfic_loopback(disable) failed\n");
cleanup:
    free(seq);
    free(rx_buf);
    m2sdr_close(dev);
    return status;
}
#endif
#endif

/* AGC helpers */
/*-------------*/

static const char *agc_detector_name(enum m2sdr_agc_detector detector)
{
    switch (detector) {
    case M2SDR_AGC_DETECTOR_RX1_LOW:  return "rx1_low";
    case M2SDR_AGC_DETECTOR_RX1_HIGH: return "rx1_high";
    case M2SDR_AGC_DETECTOR_RX2_LOW:  return "rx2_low";
    case M2SDR_AGC_DETECTOR_RX2_HIGH: return "rx2_high";
    default:                          return "unknown";
    }
}

static bool parse_agc_detector(const char *text, enum m2sdr_agc_detector *detector)
{
    if (!text || !detector)
        return false;

    if (!strcmp(text, "rx1_low") || !strcmp(text, "rx1-low")) {
        *detector = M2SDR_AGC_DETECTOR_RX1_LOW;
        return true;
    }
    if (!strcmp(text, "rx1_high") || !strcmp(text, "rx1-high")) {
        *detector = M2SDR_AGC_DETECTOR_RX1_HIGH;
        return true;
    }
    if (!strcmp(text, "rx2_low") || !strcmp(text, "rx2-low")) {
        *detector = M2SDR_AGC_DETECTOR_RX2_LOW;
        return true;
    }
    if (!strcmp(text, "rx2_high") || !strcmp(text, "rx2-high")) {
        *detector = M2SDR_AGC_DETECTOR_RX2_HIGH;
        return true;
    }

    return false;
}

static void agc_status(void)
{
    static const enum m2sdr_agc_detector detectors[] = {
        M2SDR_AGC_DETECTOR_RX1_LOW,
        M2SDR_AGC_DETECTOR_RX1_HIGH,
        M2SDR_AGC_DETECTOR_RX2_LOW,
        M2SDR_AGC_DETECTOR_RX2_HIGH,
    };
    struct m2sdr_dev *conn = m2sdr_open_dev();
    bool agc_pin = false;
    int rc;

    printf("\e[1m[> AGC Status:\e[0m\n");
    printf("-------------\n");

    rc = m2sdr_get_agc_pin(conn, &agc_pin);
    if (rc == M2SDR_ERR_OK)
        printf("EN_AGC pin       : %s\n", agc_pin ? "enabled" : "disabled");
    else
        printf("EN_AGC pin       : unavailable (%s)\n", m2sdr_strerror(rc));

    for (unsigned i = 0; i < sizeof(detectors) / sizeof(detectors[0]); i++) {
        uint32_t count = 0;
        rc = m2sdr_get_agc_count(conn, detectors[i], &count);
        if (rc == M2SDR_ERR_OK)
            printf("%-16s: %" PRIu32 "\n", agc_detector_name(detectors[i]), count);
        else
            printf("%-16s: unavailable (%s)\n", agc_detector_name(detectors[i]), m2sdr_strerror(rc));
    }

    m2sdr_close_dev(conn);
}

static int agc_counter_configure(enum m2sdr_agc_detector detector, uint16_t threshold, bool enable)
{
    struct m2sdr_dev *conn = m2sdr_open_dev();
    struct m2sdr_agc_counter_config config = {
        .enable = enable,
        .clear = true,
        .threshold = threshold,
    };
    int rc = m2sdr_configure_agc_counter(conn, detector, &config);

    if (rc != M2SDR_ERR_OK) {
        fprintf(stderr, "m2sdr_configure_agc_counter(%s) failed: %s\n",
            agc_detector_name(detector), m2sdr_strerror(rc));
        m2sdr_close_dev(conn);
        return 1;
    }

    printf("%s threshold=%u enable=%s\n",
        agc_detector_name(detector), threshold, enable ? "yes" : "no");
    m2sdr_close_dev(conn);
    return 0;
}

static int agc_counter_clear(enum m2sdr_agc_detector detector)
{
    struct m2sdr_dev *conn = m2sdr_open_dev();
    int rc = m2sdr_clear_agc_counter(conn, detector);

    if (rc != M2SDR_ERR_OK) {
        fprintf(stderr, "m2sdr_clear_agc_counter(%s) failed: %s\n",
            agc_detector_name(detector), m2sdr_strerror(rc));
        m2sdr_close_dev(conn);
        return 1;
    }

    m2sdr_close_dev(conn);
    return 0;
}

/* Help */
/*------*/

static void help(void)
{
    printf("M2SDR Board Utility\n"
           "usage: m2sdr_util [options] cmd [args...]\n"
           "\n"
           "options:\n"
           "  -h, --help                       Show this help message.\n"
           "  -d, --device DEV                 Use explicit device id.\n"
           "      --watch                      Refresh supported status commands until Ctrl-C.\n"
           "      --watch-interval SEC         Refresh interval for --watch (default: 1.0).\n"
           "      --data-width N               Width of generated test data (default: 32).\n"
           "      --duration SEC               Duration of loopback tests (default: 0, infinite).\n"
           "  -v, --verbose                    Show detailed test progress and RF config logs.\n"
#ifdef USE_LITEPCIE
           "  -c, --device-num N               Select the device (default: 0).\n"
           "  -y, --force                      Skip confirmation prompts for destructive commands.\n"
           "      --zero-copy                  Enable zero-copy DMA mode.\n"
           "      --external-loopback          Use external loopback (default: internal).\n"
           "      --warmup-buffers N           Number of DMA buffers to skip before validation.\n"
           "      --auto-rx-delay              Automatic DMA RX-delay calibration.\n"
#endif
#ifdef USE_LITEETH
           "  -i, --ip ADDR                    Target IP address for Etherbone.\n"
           "  -p, --port PORT                  Port number (default: 1234).\n"
#endif
#if defined(USE_LITEETH) || defined(USE_LITEPCIE)
           "      --pace MODE                  TX pace: rx, rate, none (default: rx).\n"
           "      --sample-rate RATE           Sample rate for --pace=rate.\n"
           "      --window N                   TX buffers allowed ahead of RX (default: 64).\n"
#endif
           "\n"
           "device commands:\n"
           "  list | devices\n"
           "      Discover reachable PCIe and configured Ethernet boards.\n"
           "  info | show-info\n"
           "      Show board information.\n"
           "  time-set\n"
           "      Set the board time from the host's UTC clock (it counts from FPGA power-on until set).\n"
           "  reg-read OFFSET\n"
           "      Read an FPGA register.\n"
           "  reg-write OFFSET VALUE\n"
           "      Write an FPGA register.\n"
           "  agc-status\n"
           "      Show RF_EN_AGC pin state and FPGA AGC saturation counters.\n"
           "  agc-counter DETECTOR THRESHOLD [enable|disable]\n"
           "      Configure an AGC counter threshold and clear it. DETECTOR: rx1_low, rx1_high, rx2_low, rx2_high.\n"
           "  agc-clear [DETECTOR|all]\n"
           "      Clear one or all FPGA AGC saturation counters.\n"
           "\n"
           "ptp commands:\n"
           "  ptp-status\n"
           "      Show Ethernet PTP lock, identity, and board-time discipline status.\n"
           "  ptp-status --json\n"
           "      Emit one machine-readable JSON status object.\n"
           "  ptp-smoke [--duration SEC] [--watch-interval SEC] [--max-error-ns NS]\n"
           "      Poll PTP lock/error state and fail if the board is not disciplined.\n"
           "  ptp-config\n"
           "      Show PTP discipline configuration.\n"
           "  ptp-config FIELD VALUE\n"
           "      Update one PTP discipline field (enable, holdover, update-cycles, unlock-misses, coarse-confirm, ...).\n"
           "      coarse-confirm=0 disables runtime coarse realignment after initial acquisition.\n"
           "  ptp-config clear-counters\n"
           "      Clear PTP discipline and identity counters.\n"
           "  ptp-clock10-status\n"
           "      Show PTP-disciplined FPGA 10MHz/RFIC-reference clock status.\n"
           "  ptp-clock10-status --json\n"
           "      Emit one machine-readable JSON status object.\n"
           "  ptp-clock10-config\n"
           "      Show PTP clk10 discipline configuration.\n"
           "  ptp-clock10-config FIELD VALUE\n"
           "      Update one PTP clk10 field (enable, holdover, invert, update-cycles, p-gain, i-gain, rate-limit, ...).\n"
           "  ptp-clock10-config align\n"
           "      Reset the clk10 1Hz marker phase on the next PTP reference edge.\n"
           "  ptp-clock10-config clear-counters\n"
           "      Clear PTP clk10 monitor counters.\n"
           "\n"
#ifdef USE_LITEPCIE
           "test commands:\n"
           "  dma-test\n"
           "      Run the DMA test.\n"
#else
           "test commands:\n"
#endif
#if defined(USE_LITEETH) || defined(USE_LITEPCIE)
           "  fpga-loopback-test\n"
           "      Test host TX -> FPGA stream loopback -> host RX. Use --pace to compare pacing modes.\n"
           "  fpga-phy-loopback-test\n"
           "      Test host TX -> FPGA AD9361 PHY data loopback -> host RX.\n"
           "  ad9361-loopback-test\n"
           "      Test host TX -> AD9361 internal digital loopback -> host RX.\n"
#endif
#ifdef USE_LITEETH
           "  eth-rx-rate-sweep\n"
           "      Sweep RFIC sample rates and measure LiteEth RX throughput.\n"
           "  ad9361-prbs-test\n"
           "      Test FPGA PRBS TX -> AD9361 internal loopback -> FPGA/host RX.\n"
#endif
           "  scratch-test\n"
           "      Test the scratch register.\n"
           "  clk-test [COUNT] [DELAY]\n"
           "      Measure on-board clock frequencies.\n"
#ifdef CSR_LEDS_BASE
           "  led-status\n"
           "      Read and decode LED control/status CSRs.\n"
           "  led-control VALUE\n"
           "      Write raw LED control bits.\n"
           "  led-pulse VALUE\n"
           "      Trigger raw LED pulse bits.\n"
           "  led-release\n"
           "      Return LED ownership to the design (control=0).\n"
#endif
#ifdef  CSR_SI5351_BASE
           "  vcxo-test\n"
           "      Measure VCXO frequency variation.\n"
           "  si5351-ppm-test [CLOCK_SOURCE] [REFCLK_HZ] [SPAN_PPM] [STEP_PPM]\n"
           "      Step the SI5351 ppm trim around 0 (default: internal 38.4e6,\n"
           "      +-0.05 ppm in 0.01 ppm steps at 1 Hz) and report measured vs\n"
           "      commanded ppm and LO lock. Run m2sdr_rf first.\n"
#endif
           "\n"
#ifdef CSR_ICAP_BITSTREAM_DATA_ADDR
           "dfx commands:\n"
           "  dfx-status\n"
           "      Show partial-reconfiguration and active datapath status.\n"
           "  dfx-load FILE\n"
           "      Load a matching Vivado partial .bit file (PARTIAL=TRUE) through ICAP.\n"
           "\n"
#endif
#ifdef  CSR_SI5351_BASE
           "si5351 commands:\n"
           "  si5351-init\n"
           "      Initialize the SI5351.\n"
           "  si5351-dump\n"
           "      Dump SI5351 registers.\n"
           "  si5351-write REG VALUE\n"
           "      Write a SI5351 register.\n"
           "  si5351-read REG\n"
           "      Read a SI5351 register.\n"
           "\n"
#endif
           "ad9361 commands:\n"
           "  ad9361-dump\n"
           "      Dump AD9361 registers.\n"
           "  ad9361-write REG VALUE\n"
           "      Write an AD9361 register.\n"
           "  ad9361-read REG\n"
           "      Read an AD9361 register.\n"
           "  ad9361-tx-att [DB [CH]]\n"
           "      Show or set the TX attenuation (0..89.75 dB, CH 1 or 2, default both) at runtime.\n"
           "  ad9361-rx-gain [DB [CH [LO_MHZ]]]\n"
           "      Show or set the manual RX gain (full gain table, LO_MHZ selects the band, default 2400) at runtime.\n"
           "  ad9361-port-dump\n"
           "      Dump AD9361 port configuration.\n"
           "  ad9361-ensm-dump\n"
           "      Dump AD9361 ENSM state.\n"
           "\n"
#ifdef CSR_FLASH_BASE
           "flash commands:\n"
#ifdef FLASH_WRITE
           "  flash-write FILE [OFFSET]\n"
           "      Write a file to SPI flash.\n"
#endif
           "  flash-read FILE SIZE [OFFSET]\n"
           "      Read from SPI flash to a file.\n"
           "  flash-reload\n"
           "      Reload the FPGA image.\n"
#endif
           );
    exit(1);
}

static bool cmd_is(const char *cmd, const char *name, const char *alias)
{
    return (!strcmp(cmd, name) || (alias && !strcmp(cmd, alias)));
}

/* Main */
/*------*/

int main(int argc, char **argv)
{
    m2sdr_cli_handle_version(argc, argv);
    enum {
        OPTION_WATCH = 256,
        OPTION_WATCH_INTERVAL,
        OPTION_PACE,
        OPTION_SAMPLE_RATE,
        OPTION_WINDOW,
        OPTION_JSON,
        OPTION_MAX_ERROR_NS,
    };
    const char *cmd;
    int c;
    int option_index = 0;
    bool ptp_watch = false;
    double ptp_watch_interval = 1.0;
    bool ptp_json = false;
    int64_t ptp_max_error_ns = 1000000;
    static int test_data_width = 32;
    static int test_duration = 0; /* Default to 0 for infinite duration. */
    static bool test_verbose = false;
#if defined(USE_LITEETH) || defined(USE_LITEPCIE)
    static enum stream_loopback_pace stream_pace = STREAM_LOOPBACK_PACE_RX;
    static int64_t stream_sample_rate = 30720000;
    static unsigned stream_window = 64;
#endif
#ifdef USE_LITEPCIE
    static uint8_t m2sdr_device_zero_copy = 0;
    static uint8_t m2sdr_device_external_loopback = 0;
    static int litepcie_warmup_buffers = 128 * DMA_BUFFER_COUNT;
    static int litepcie_auto_rx_delay = 0;
#endif
    static struct option options[] = {
        { "help", no_argument, NULL, 'h' },
        { "device", required_argument, NULL, 'd' },
        { "device-num", required_argument, NULL, 'c' },
        { "ip", required_argument, NULL, 'i' },
        { "port", required_argument, NULL, 'p' },
        { "watch", no_argument, NULL, OPTION_WATCH },
        { "watch-interval", required_argument, NULL, OPTION_WATCH_INTERVAL },
        { "json", no_argument, NULL, OPTION_JSON },
        { "max-error-ns", required_argument, NULL, OPTION_MAX_ERROR_NS },
        { "data-width", required_argument, NULL, 'w' },
        { "duration", required_argument, NULL, 't' },
        { "verbose", no_argument, NULL, 'v' },
#if defined(USE_LITEETH) || defined(USE_LITEPCIE)
        { "pace", required_argument, NULL, OPTION_PACE },
        { "sample-rate", required_argument, NULL, OPTION_SAMPLE_RATE },
        { "window", required_argument, NULL, OPTION_WINDOW },
#endif
#ifdef USE_LITEPCIE
        { "warmup-buffers", required_argument, NULL, 'W' },
        { "force", no_argument, NULL, 'y' },
        { "zero-copy", no_argument, NULL, 'z' },
        { "external-loopback", no_argument, NULL, 'e' },
        { "auto-rx-delay", no_argument, NULL, 'a' },
#endif
        { NULL, 0, NULL, 0 }
    };

    /* Parameters. */
    m2sdr_cli_device_init(&g_cli_dev);
    for (;;) {
#ifdef USE_LITEPCIE
        c = getopt_long(argc, argv, "hd:c:i:p:w:W:yzeat:v", options, &option_index);
#else
        c = getopt_long(argc, argv, "hd:c:i:p:w:t:v", options, &option_index);
#endif
        if (c == -1)
            break;
        switch(c) {
        case 'h':
            help();
            return 0;
        case 'd':
        case 'c':
        case 'i':
        case 'p':
            if (m2sdr_cli_handle_device_option(&g_cli_dev, c, optarg) != 0)
                exit(1);
            break;
        case OPTION_WATCH:
            ptp_watch = true;
            break;
        case OPTION_WATCH_INTERVAL:
            if ((m2sdr_cli_parse_double(optarg, &ptp_watch_interval) != 0) || (ptp_watch_interval <= 0.0)) {
                fprintf(stderr, "Invalid --watch-interval value '%s'\n", optarg);
                exit(1);
            }
            break;
        case OPTION_JSON:
            ptp_json = true;
            break;
        case OPTION_MAX_ERROR_NS:
            if ((m2sdr_cli_parse_int64(optarg, &ptp_max_error_ns) != 0) || (ptp_max_error_ns < 0)) {
                fprintf(stderr, "Invalid --max-error-ns value '%s'\n", optarg);
                exit(1);
            }
            break;
#if defined(USE_LITEETH) || defined(USE_LITEPCIE)
        case OPTION_PACE:
            if (stream_loopback_parse_pace(optarg, &stream_pace) != 0) {
                fprintf(stderr, "Invalid --pace '%s' (expected rx, rate, or none)\n", optarg);
                exit(1);
            }
            break;
        case OPTION_SAMPLE_RATE:
            if (m2sdr_cli_parse_int64(optarg, &stream_sample_rate) != 0 || stream_sample_rate <= 0) {
                fprintf(stderr, "Invalid --sample-rate '%s'\n", optarg);
                exit(1);
            }
            break;
        case OPTION_WINDOW:
            if (!parse_uint_range_named_arg("--window", optarg, 1, UINT_MAX, &stream_window))
                exit(1);
            break;
#endif
        case 'w':
            if (!parse_int_range_named_arg("--data-width", optarg, 1, 32, &test_data_width))
                exit(1);
            break;
        case 't':
            if (!parse_int_range_named_arg("--duration", optarg, INT_MIN, INT_MAX, &test_duration))
                exit(1);
            break;
        case 'v':
            test_verbose = true;
            break;
#ifdef USE_LITEPCIE
        case 'y':
            g_force_flash_write = true;
            break;
        case 'W':
            if (!parse_int_range_named_arg("--warmup-buffers", optarg, 0, INT_MAX, &litepcie_warmup_buffers))
                exit(1);
            break;
        case 'z':
            m2sdr_device_zero_copy = 1;
            break;
        case 'e':
            m2sdr_device_external_loopback = 1;
            break;
        case 'a':
            litepcie_auto_rx_delay = 1;
            break;
#endif
        default:
            exit(1);
        }
    }

    /* Show help when too much args. */
    if (optind >= argc)
        help();

    cmd = argv[optind++];

    /* Info cmds. */
    if (cmd_is(cmd, "list", "devices"))
        list_devices();
    else if (cmd_is(cmd, "info", "show-info"))
        info();
    else if (cmd_is(cmd, "time_set", "time-set"))
        time_set();

    /* PTP cmds. */
    else if (cmd_is(cmd, "ptp_status", "ptp-status"))
        ptp_status(ptp_watch, ptp_watch_interval, ptp_json);
    else if (cmd_is(cmd, "ptp_smoke", "ptp-smoke"))
        ptp_smoke(test_duration, ptp_watch_interval, ptp_max_error_ns);
    else if (cmd_is(cmd, "ptp_config", "ptp-config")) {
        const char *field = NULL;
        const char *value = NULL;

        if (optind < argc) {
            field = argv[optind++];
        }
        if (optind < argc) {
            value = argv[optind++];
        }
        if (optind < argc)
            goto show_help;
        ptp_config(field, value);
    }
    else if (cmd_is(cmd, "ptp_clock10_status", "ptp-clock10-status") ||
             cmd_is(cmd, "ptp_rfic_clock_status", "ptp-rfic-clock-status")) {
        ptp_clock10_status(ptp_watch, ptp_watch_interval, ptp_json);
    }
    else if (cmd_is(cmd, "ptp_clock10_config", "ptp-clock10-config") ||
             cmd_is(cmd, "ptp_rfic_clock_config", "ptp-rfic-clock-config")) {
        const char *field = NULL;
        const char *value = NULL;

        if (optind < argc) {
            field = argv[optind++];
        }
        if (optind < argc) {
            value = argv[optind++];
        }
        if (optind < argc)
            goto show_help;
        ptp_clock10_config(field, value);
    }

    /* Reg cmds. */
    else if (cmd_is(cmd, "reg_write", "reg-write")) {
        uint32_t offset;
        uint32_t value;

        if (!have_args(optind, argc, 2))
            goto show_help;
        if (!parse_next_u32_arg("offset", argv, &optind, &offset) ||
            !parse_next_u32_arg("value", argv, &optind, &value))
            exit(1);
        test_reg_write(offset, value);
    }
    else if (cmd_is(cmd, "reg_read", "reg-read")) {
        uint32_t offset;

        if (!have_args(optind, argc, 1))
            goto show_help;
        if (!parse_next_u32_arg("offset", argv, &optind, &offset))
            exit(1);
        test_reg_read(offset);
    }
    else if (cmd_is(cmd, "agc_status", "agc-status")) {
        if (optind < argc)
            goto show_help;
        agc_status();
    }
    else if (cmd_is(cmd, "agc_counter", "agc-counter")) {
        enum m2sdr_agc_detector detector;
        uint16_t threshold;
        bool enable = true;

        if (!have_args(optind, argc, 2))
            goto show_help;
        if (!parse_agc_detector(argv[optind++], &detector)) {
            fprintf(stderr, "Invalid AGC detector (expected rx1_low, rx1_high, rx2_low, or rx2_high)\n");
            exit(1);
        }
        if (m2sdr_cli_parse_u16(argv[optind++], &threshold) != 0) {
            fprintf(stderr, "Invalid AGC threshold\n");
            exit(1);
        }
        if (optind < argc && m2sdr_cli_parse_bool(argv[optind++], &enable) != 0) {
            fprintf(stderr, "Invalid AGC counter enable value\n");
            exit(1);
        }
        if (optind < argc)
            goto show_help;
        return agc_counter_configure(detector, threshold, enable);
    }
    else if (cmd_is(cmd, "agc_clear", "agc-clear")) {
        static const enum m2sdr_agc_detector detectors[] = {
            M2SDR_AGC_DETECTOR_RX1_LOW,
            M2SDR_AGC_DETECTOR_RX1_HIGH,
            M2SDR_AGC_DETECTOR_RX2_LOW,
            M2SDR_AGC_DETECTOR_RX2_HIGH,
        };
        const char *selection = optind < argc ? argv[optind++] : "all";

        if (optind < argc)
            goto show_help;
        if (!strcmp(selection, "all")) {
            for (unsigned i = 0; i < sizeof(detectors) / sizeof(detectors[0]); i++) {
                if (agc_counter_clear(detectors[i]) != 0)
                    return 1;
            }
        } else {
            enum m2sdr_agc_detector detector;
            if (!parse_agc_detector(selection, &detector)) {
                fprintf(stderr, "Invalid AGC detector (expected rx1_low, rx1_high, rx2_low, rx2_high, or all)\n");
                return 1;
            }
            return agc_counter_clear(detector);
        }
    }

    /* Scratch cmds. */
    else if (cmd_is(cmd, "scratch_test", "scratch-test"))
        scratch_test();

    /* Clk cmds. */
    else if (cmd_is(cmd, "clk_test", "clk-test")) {
        int num_measurements = 10;
        int delay_between_tests = 1;

        if (optind < argc) {
            if (!parse_int_range_named_arg("measurement count", argv[optind++], 0, INT_MAX, &num_measurements))
                exit(1);
        }
        if (optind < argc) {
            if (!parse_int_range_named_arg("measurement delay", argv[optind++], 0, INT_MAX, &delay_between_tests))
                exit(1);
        }

        clk_test(num_measurements, delay_between_tests);
    }

#ifdef CSR_LEDS_BASE
    /* LED cmds. */
    else if (cmd_is(cmd, "led_status", "led-status"))
        led_status();
    else if (cmd_is(cmd, "led_control", "led-control")) {
        uint32_t control;

        if (!have_args(optind, argc, 1))
            goto show_help;
        if (!parse_next_u32_arg("LED control", argv, &optind, &control))
            exit(1);
        led_control(control);
    }
    else if (cmd_is(cmd, "led_pulse", "led-pulse")) {
        uint32_t pulse;

        if (!have_args(optind, argc, 1))
            goto show_help;
        if (!parse_next_u32_arg("LED pulse", argv, &optind, &pulse))
            exit(1);
        led_pulse(pulse);
    }
    else if (cmd_is(cmd, "led_release", "led-release"))
        led_release();
#endif

#ifdef  CSR_SI5351_BASE
    /* VCXO test cmd. */
    else if (cmd_is(cmd, "vcxo_test", "vcxo-test")) {
        vcxo_test();
    }
    else if (cmd_is(cmd, "si5351_ppm_test", "si5351-ppm-test")) {
        const char *clock_source = "internal";
        double refclk_freq = 38.4e6;
        double span_ppm    = 0.05;
        double step_ppm    = 0.01;

        if (optind < argc)
            clock_source = argv[optind++];
        if (optind < argc)
            refclk_freq = strtod(argv[optind++], NULL);
        if (optind < argc)
            span_ppm = strtod(argv[optind++], NULL);
        if (optind < argc)
            step_ppm = strtod(argv[optind++], NULL);
        if (optind < argc || span_ppm <= 0 || step_ppm <= 0)
            goto show_help;
        si5351_ppm_test(clock_source, refclk_freq, span_ppm, step_ppm);
    }
#endif

    /* SI5351 cmds. */
#ifdef CSR_SI5351_BASE
    else if (cmd_is(cmd, "si5351_init", "si5351-init"))
        test_si5351_init();
    else if (cmd_is(cmd, "si5351_dump", "si5351-dump"))
        test_si5351_dump();
    else if (cmd_is(cmd, "si5351_write", "si5351-write")) {
        uint8_t reg;
        uint8_t value;

        if (!have_args(optind, argc, 2))
            goto show_help;
        if (!parse_next_u8_arg("SI5351 register", argv, &optind, &reg) ||
            !parse_next_u8_arg("SI5351 value", argv, &optind, &value))
            exit(1);
        test_si5351_write(reg, value);
    }
    else if (cmd_is(cmd, "si5351_read", "si5351-read")) {
        uint8_t reg;

        if (!have_args(optind, argc, 1))
            goto show_help;
        if (!parse_next_u8_arg("SI5351 register", argv, &optind, &reg))
            exit(1);
        test_si5351_read(reg);
    }
#endif

    /* AD9361 cmds. */
    else if (cmd_is(cmd, "ad9361_dump", "ad9361-dump"))
        test_ad9361_dump();
    else if (cmd_is(cmd, "ad9361_write", "ad9361-write")) {
        uint16_t reg;
        uint16_t value;

        if (!have_args(optind, argc, 2))
            goto show_help;
        if (!parse_next_u16_arg("AD9361 register", argv, &optind, &reg) ||
            !parse_next_u16_arg("AD9361 value", argv, &optind, &value))
            exit(1);
        test_ad9361_write(reg, value);
    }
    else if (cmd_is(cmd, "ad9361_read", "ad9361-read")) {
        uint16_t reg;

        if (!have_args(optind, argc, 1))
            goto show_help;
        if (!parse_next_u16_arg("AD9361 register", argv, &optind, &reg))
            exit(1);
        test_ad9361_read(reg);
    }
    else if (cmd_is(cmd, "ad9361_tx_att", "ad9361-tx-att")) {
        bool     set  = optind < argc;
        double   db   = set ? strtod(argv[optind], NULL) : 0.0;
        unsigned mask = 0x3;

        if (set && (db < 0.0 || db > 89.75)) {
            fprintf(stderr, "TX attenuation %.2f dB out of range [0..89.75] dB\n", db);
            exit(1);
        }
        if (!parse_channel_mask(optind + 1 < argc ? argv[optind + 1] : NULL, &mask))
            exit(1);
        ad9361_tx_att(set, db, mask);
    }
    else if (cmd_is(cmd, "ad9361_rx_gain", "ad9361-rx-gain")) {
        bool     set  = optind < argc;
        double   db   = set ? strtod(argv[optind], NULL) : 0.0;
        double   lo   = optind + 2 < argc ? strtod(argv[optind + 2], NULL) : 2400.0;
        unsigned mask = 0x3;

        if (!parse_channel_mask(optind + 1 < argc ? argv[optind + 1] : NULL, &mask))
            exit(1);
        ad9361_rx_gain(set, db, mask, lo);
    }
    else if (cmd_is(cmd, "ad9361_port_dump", "ad9361-port-dump"))
        test_ad9361_port_dump();
    else if (cmd_is(cmd, "ad9361_ensm_dump", "ad9361-ensm-dump"))
        test_ad9361_ensm_dump();

    /* SPI Flash cmds. */
#if CSR_FLASH_BASE
#ifdef FLASH_WRITE
    else if (cmd_is(cmd, "flash_write", "flash-write")) {
        const char *filename;
        uint32_t offset = flash_image_size();  /* Operational */
        if (!have_args(optind, argc, 1))
            goto show_help;
        filename = argv[optind++];
        if (optind < argc) {
            if (!parse_next_u32_arg("flash offset", argv, &optind, &offset))
                exit(1);
        }
        if (!g_force_flash_write && !confirm_flash_write()) {
            fprintf(stderr, "Aborted.\n");
            exit(1);
        }
        flash_write(filename, offset);
    }
#endif
    else if (cmd_is(cmd, "flash_read", "flash-read")) {
        const char *filename;
        uint32_t size = 0;
        uint32_t offset = flash_image_size(); /* Operational */
        if (!have_args(optind, argc, 2))
            goto show_help;
        filename = argv[optind++];
        if (!parse_next_u32_arg("flash size", argv, &optind, &size))
            exit(1);
        if (optind < argc) {
            if (!parse_next_u32_arg("flash offset", argv, &optind, &offset))
                exit(1);
        }
        flash_read(filename, size, offset);
    }
    else if (cmd_is(cmd, "flash_reload", "flash-reload"))
        flash_reload();
#endif

    /* Dynamic Function eXchange cmds. */
#ifdef CSR_ICAP_BITSTREAM_DATA_ADDR
    else if (cmd_is(cmd, "dfx_status", "dfx-status"))
        dfx_status();
    else if (cmd_is(cmd, "dfx_load", "dfx-load")) {
        const char *filename;
        if (!have_args(optind, argc, 1))
            goto show_help;
        filename = argv[optind++];
        dfx_load(filename);
    }
#endif

#ifdef USE_LITEPCIE
    /* DMA cmds. */
    else if (cmd_is(cmd, "dma_test", "dma-test"))
        return dma_test(
            m2sdr_device_zero_copy,
            m2sdr_device_external_loopback,
            test_data_width,
            litepcie_auto_rx_delay,
            test_duration,
            litepcie_warmup_buffers);
#endif

#if defined(USE_LITEETH) || defined(USE_LITEPCIE)
    else if (cmd_is(cmd, "fpga_loopback_test", "fpga-loopback-test"))
        return stream_loopback_test(test_data_width, test_duration,
                                    stream_pace, stream_sample_rate, stream_window,
                                    test_verbose);
    else if (cmd_is(cmd, "fpga_phy_loopback_test", "fpga-phy-loopback-test"))
        return rfic_loopback_test(test_duration, stream_pace, stream_sample_rate, stream_window, true,
                                  test_verbose);
    else if (cmd_is(cmd, "ad9361_loopback_test", "ad9361-loopback-test"))
        return rfic_loopback_test(test_duration, stream_pace, stream_sample_rate, stream_window, false,
                                  test_verbose);
#endif
#ifdef USE_LITEETH
    else if (cmd_is(cmd, "eth_rx_rate_sweep", "eth-rx-rate-sweep"))
        return eth_rfic_rx_sweep(test_duration);
    else if (cmd_is(cmd, "ad9361_prbs_test", "ad9361-prbs-test"))
        return rfic_prbs_loopback_test(test_duration, stream_sample_rate);
#endif

    /* Show help otherwise. */
    else
        goto show_help;

    return 0;

show_help:
    help();

    return 0;
}
