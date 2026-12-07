/* SPDX-License-Identifier: BSD-2-Clause
 *
 * M2SDR RF Spectrum Scan Utility (Dear ImGui + SDL2/OpenGL3).
 *
 * This file is part of LiteX-M2SDR.
 *
 * Copyright (c) 2026 Enjoy-Digital <enjoy-digital.fr>
 */

#include <getopt.h>
#include <inttypes.h>
#include <math.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <pthread.h>
#include <stddef.h>
#include <limits.h>

#define SDL_MAIN_HANDLED
#include <SDL2/SDL.h>
#ifndef GL_GLEXT_PROTOTYPES
#define GL_GLEXT_PROTOTYPES
#endif
#include <GL/gl.h>
#include <png.h>

#define CIMGUI_DEFINE_ENUMS_AND_STRUCTS
#include "cimgui/cimgui.h"
#include "scan_ui/imgui_sdl_gl3_bridge.h"

#include "ad9361/platform.h"
#include "ad9361/ad9361.h"
#include "ad9361/ad9361_api.h"

#include "liblitepcie.h"
#include "libm2sdr.h"
#include "m2sdr.h"
#include "m2sdr_cli.h"
#include "m2sdr_config.h"
#include "scan_ui/m2sdr_colormaps_gqrx.h"
#include "kissfft/kiss_fft.h"

#define igGetIO igGetIO_Nil

#define DEFAULT_SCAN_SAMPLERATE_HZ 61440000U
#define DEFAULT_SCAN_BANDWIDTH_HZ  56000000U
#define SCAN_TX_ATT_DB      30
#define DEFAULT_START_FREQ_HZ 2300000000LL
#define DEFAULT_STOP_FREQ_HZ  2500000000LL
#define DEFAULT_RX_GAIN_DB    50
#define DEFAULT_FFT_LEN       2048
#define DEFAULT_LINES         300
#define DEFAULT_DB_MIN        -120.0f
#define DEFAULT_DB_MAX        10.0f

#define DEFAULT_RX_SETTLE_US 20
#define MAX_WATERFALL_WIDTH 262144
#define MAX_PLOT_POINTS 4096
#define MAX_PEAK_MARKERS 8
#define MAX_DISPLAY_ROWS 8
#define FASTLOCK_HW_SLOTS 8
#define FASTLOCK_PROFILE_BYTES 16
#define FASTLOCK_MAX_SW_CACHE 4096

#define WATERFALL_VIEW_2D 0
#define WATERFALL_VIEW_3D 1
#define WATERFALL_PALETTE_COUNT 6
#define WATERFALL_3D_RENDER_LINES 0
#define WATERFALL_3D_RENDER_SOLID 1
#define WATERFALL_3D_RENDER_SOLID_LINES 2
#define WATERFALL_3D_RENDER_COUNT 3
#define DEFAULT_WATERFALL_3D_DEPTH 96
#define DEFAULT_WATERFALL_3D_LIFT 0.75f
#define DEFAULT_WATERFALL_3D_ZOOM 1.65f
#define DEFAULT_WATERFALL_3D_YAW 25.0f
#define DEFAULT_WATERFALL_3D_PITCH 42.0f
#define DEFAULT_WATERFALL_3D_RENDER_MODE WATERFALL_3D_RENDER_LINES
#define MAX_WATERFALL_3D_DEPTH 128
#define MAX_WATERFALL_3D_SAMPLES 512
#define MAX_WATERFALL_3D_CELLS ((MAX_WATERFALL_3D_DEPTH - 1) * (MAX_WATERFALL_3D_SAMPLES - 1))
#define MAX_WATERFALL_3D_TRIANGLES (2 * MAX_WATERFALL_3D_CELLS)
#define MAX_WATERFALL_3D_LINE_VERTICES (2 * MAX_WATERFALL_3D_DEPTH * (MAX_WATERFALL_3D_SAMPLES - 1))
#define MAX_WATERFALL_3D_GL_VERTICES (3 * MAX_WATERFALL_3D_TRIANGLES + MAX_WATERFALL_3D_LINE_VERTICES)
#define WATERFALL_3D_SURFACE_MAX_ROW_STEP 0.055f
#define WATERFALL_3D_SURFACE_MAX_X_STEP 0.035f

static const uint32_t k_scan_samplerates_hz[] = {
    61440000U,
    30720000U,
    15360000U,
    7680000U
};

static const char *k_scan_samplerate_labels[] = {
    "61.44 MSPS",
    "30.72 MSPS",
    "15.36 MSPS",
    "7.68 MSPS"
};

static const int k_fft_lengths[] = { 128, 256, 512, 1024, 2048, 4096, 8192, 16384 };
static const char *k_fft_length_labels[] = { "128", "256", "512", "1024", "2048", "4096", "8192", "16384" };

static volatile sig_atomic_t g_keep_running = 1;
static struct ad9361_rf_phy *ad9361_phy;
static struct m2sdr_dev *g_dev;

static struct m2sdr_cli_device g_cli_dev;

static uint32_t scan_bandwidth_from_samplerate(uint32_t sample_rate_hz);

static void int_handler(int dummy)
{
    (void)dummy;
    g_keep_running = 0;
}

static void *scan_get_conn(void)
{
    return m2sdr_get_handle(g_dev);
}

static bool scan_open_device(void)
{
    if (!m2sdr_cli_finalize_device(&g_cli_dev))
        return false;
    if (m2sdr_open(&g_dev, m2sdr_cli_device_id(&g_cli_dev)) != 0) {
        fprintf(stderr, "Could not open %s\n", m2sdr_cli_device_id(&g_cli_dev));
        g_dev = NULL;
        return false;
    }
    return true;
}

static void scan_close_device(void)
{
    if (g_dev) {
        m2sdr_rf_bind(g_dev, NULL);
        m2sdr_close(g_dev);
        g_dev = NULL;
    }
}

int spi_write_then_read(struct spi_device *spi,
    const unsigned char *txbuf, unsigned n_tx,
    unsigned char *rxbuf, unsigned n_rx)
{
    (void)spi;
    void *conn = scan_get_conn();
    bool ok;

    if (n_tx == 2 && n_rx == 1) {
        ok = m2sdr_ad9361_spi_read_checked(conn, txbuf[0] << 8 | txbuf[1], &rxbuf[0]);
    } else if (n_tx == 3 && n_rx == 0) {
        ok = m2sdr_ad9361_spi_write_checked(conn, txbuf[0] << 8 | txbuf[1], txbuf[2]);
    } else {
        fprintf(stderr, "Unsupported SPI transfer n_tx=%u n_rx=%u\n", n_tx, n_rx);
        return -1;
    }
    if (!ok) {
        /* Ends the m2sdr_*() call the transfer was issued in, if any. */
        m2sdr_rf_spi_failed();
        return -1;
    }

    return 0;
}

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

#define AD9361_GPIO_RESET_PIN 0

bool gpio_is_valid(int number)
{
    return number == AD9361_GPIO_RESET_PIN;
}

void gpio_set_value(unsigned gpio, int value)
{
    (void)gpio;
    (void)value;
}

struct scan_state {
    uint32_t sample_rate_hz;
    uint32_t rf_bandwidth_hz;
    int fft_len;
    int lines;
    int rx_gain;
    int64_t refclk_hz;
    int64_t scan_start_hz;
    int64_t scan_stop_hz;
    float db_min;
    float db_max;
    int rx_settle_us;
    int rx_gain_mode;
    int rx_gain_applied;
    int rx_gain_last_ret;
    int stitch_pct;
    bool auto_samplerate;
    bool run;
    int display_rows;
    int waterfall_palette;
    int waterfall_view_mode;
    int spectrum_autoscale_mode;
    bool waterfall_pause;
    int waterfall_speed_div;
    int waterfall_speed_ctr;
    float waterfall_contrast;
    float waterfall_gamma;
    int waterfall_3d_depth;
    int waterfall_3d_render_mode;
    float waterfall_3d_lift;
    float waterfall_3d_zoom;
    float waterfall_3d_yaw;
    float waterfall_3d_pitch;
    int waterfall_history_lines;
    int waterfall_scroll;
    int waterfall_write_row;
    int waterfall_valid_lines;
    bool waterfall_view_dirty;
    bool spectrum_show_peak;
    bool spectrum_show_avg;
    bool spectrum_show_bands;
    float spectrum_avg_alpha;
    float spectrum_peak_hold_s;
    bool spectrum_peak_marker;
    int spectrum_peak_markers;
    float marker_track_pos[MAX_DISPLAY_ROWS][MAX_PEAK_MARKERS];
    float marker_track_val[MAX_DISPLAY_ROWS][MAX_PEAK_MARKERS];
    uint8_t marker_track_miss[MAX_DISPLAY_ROWS][MAX_PEAK_MARKERS];
    bool marker_a_enable;
    bool marker_b_enable;
    double marker_a_hz;
    double marker_b_hz;
    bool export_csv_request;
    bool export_snapshot_request;
    bool hw_time_valid;
    uint64_t hw_time_ns;
    char hw_time_text[64];
    char pc_time_text[64];
    bool lo_valid;
    int64_t lo_hz;
    bool fastlock_enable;
    int fastlock_curr_slot;
    uint64_t fastlock_lru_tick;

    struct {
        bool valid;
        int64_t lo_hz;
        uint8_t values[FASTLOCK_PROFILE_BYTES];
    } *fastlock_sw;
    int fastlock_sw_count;
    int fastlock_sw_cap;

    struct {
        bool valid;
        int64_t lo_hz;
        int sw_index;
        uint64_t lru;
    } fastlock_slots[FASTLOCK_HW_SLOTS];

    int segments;
    int stride_bins;
    int overlap_bins;
    double step_hz;
    int waterfall_width;
    int waterfall_tex_width;
    int gl_max_texture_size;

    enum m2sdr_transport_kind transport;
    bool stream_active;
    bool use_pcie_dma;
    struct litepcie_dma_ctrl dma;
    uint8_t *rx_buf;
    unsigned rx_samples_per_buf;
    kiss_fft_cfg fft_cfg;
    kiss_fft_cpx *fft_in;
    kiss_fft_cpx *fft_out;
    pthread_t fft_worker_thread;
    pthread_mutex_t fft_lock;
    pthread_cond_t fft_cond;
    bool fft_worker_alive;
    bool fft_worker_stop;
    bool fft_job_pending;
    bool fft_job_done;
    int fft_job_seg;
    double fft_job_time_s;

    float *in_re;
    float *in_im;
    float *fft_job_re;
    float *fft_job_im;
    float *out_re;
    float *out_im;
    float *window;
    float *line_db;
    float *line_peak_db;
    double *line_peak_seen_s;
    float *line_avg_db;
    float *line_pow_accum;
    float *line_w_accum;
    float *plot_db;
    float *plot_avg;
    float *plot_peak;
    ImVec2 *plot_points;
    uint32_t *waterfall_rgba;
    uint32_t *waterfall_view_rgba;
    uint8_t *waterfall_level;

    GLuint waterfall_tex;

    struct {
        double last_line_ms, ema_line_ms;
        double last_tune_ms, ema_tune_ms;
        double last_tune_lo_ms, ema_tune_lo_ms;
        double last_tune_settle_ms, ema_tune_settle_ms;
        double last_tune_discard_ms, ema_tune_discard_ms;
        double last_capture_ms, ema_capture_ms;
        double last_fft_ms, ema_fft_ms;
        double last_waterfall_ms, ema_waterfall_ms;
        double lines_per_sec, captures_per_sec, retunes_per_sec;
        double iq_msps, sweep_mhz_per_sec;
        uint64_t lines_total, captures_total, retunes_total;
        uint64_t fastlock_recall_total, fastlock_load_total;
        uint64_t fastlock_store_total, fastlock_cold_tune_total;
        uint64_t dma_wait_total, dma_wait_at_prev_rate;
        uint64_t lines_at_prev_rate, captures_at_prev_rate, retunes_at_prev_rate;
        uint64_t fastlock_recall_at_prev_rate, fastlock_load_at_prev_rate;
        uint64_t fastlock_store_at_prev_rate, fastlock_cold_tune_at_prev_rate;
        double fastlock_recall_per_sec, fastlock_load_per_sec;
        double fastlock_store_per_sec, fastlock_cold_tune_per_sec;
        double dma_wait_per_sec;
        double prev_rate_t;
    } perf;
};

struct spectrum_band {
    const char *name;
    double f0_hz;
    double f1_hz;
    ImU32 color;
};

static const struct spectrum_band k_spectrum_bands[] = {
    { "FM BC",   88.0e6,   108.0e6,  0x3329B6F6u },
    { "AIR COM", 118.0e6,  137.0e6,  0x3348CAE4u },
    { "NOAA WX", 162.4e6,  162.55e6, 0x3344D17Au },
    { "2m HAM",  144.0e6,  148.0e6,  0x3379C15Du },
    { "70cm",    420.0e6,  450.0e6,  0x336DBB8Du },
    { "ISM 915", 902.0e6,  928.0e6,  0x3375B9FFu },
    { "ADS-B",   1087.0e6, 1093.0e6, 0x33FFB703u },
    { "GPS L1",  1575.42e6,1575.42e6,0x33FFD166u },
    { "ISM 2.4", 2400.0e6, 2483.5e6, 0x33FF9F1Cu },
    { "WiFi 5G", 5150.0e6, 5850.0e6, 0x33FF595Eu }
};

static double now_s(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

static double ema_update(double prev, double sample, double alpha)
{
    if (prev <= 0.0)
        return sample;
    return (1.0 - alpha) * prev + alpha * sample;
}

static void reset_peak_marker_tracking(struct scan_state *s)
{
    int r, m;
    if (!s)
        return;
    for (r = 0; r < MAX_DISPLAY_ROWS; r++) {
        for (m = 0; m < MAX_PEAK_MARKERS; m++) {
            s->marker_track_pos[r][m] = -1.0f;
            s->marker_track_val[r][m] = -1e30f;
            s->marker_track_miss[r][m] = 255;
        }
    }
}

static bool retune_rx(int64_t freq_hz);
static bool fft_worker_start(struct scan_state *s);
static void fft_worker_stop(struct scan_state *s);

static void make_timestamp(char *buf, size_t buflen)
{
    time_t t = time(NULL);
    struct tm tmv;
    localtime_r(&t, &tmv);
    strftime(buf, buflen, "%Y%m%d_%H%M%S", &tmv);
}

static void format_wallclock_time_ns(uint64_t time_ns, char *buf, size_t buflen)
{
    time_t seconds;
    uint32_t ms;
    struct tm tmv;

    if (!buf || buflen == 0)
        return;

    seconds = (time_t)(time_ns / 1000000000ULL);
    ms = (uint32_t)((time_ns % 1000000000ULL) / 1000000ULL);
    localtime_r(&seconds, &tmv);
    strftime(buf, buflen, "%Y-%m-%d %H:%M:%S", &tmv);
    snprintf(buf + strlen(buf), buflen - strlen(buf), ".%03u", ms);
}

static void refresh_display_times(struct scan_state *s)
{
    struct timespec ts;
    uint64_t hw_time_ns;

    if (!s)
        return;

    if (clock_gettime(CLOCK_REALTIME, &ts) == 0) {
        uint64_t pc_time_ns = (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
        format_wallclock_time_ns(pc_time_ns, s->pc_time_text, sizeof(s->pc_time_text));
    } else {
        snprintf(s->pc_time_text, sizeof(s->pc_time_text), "unavailable");
    }

    if (g_dev && m2sdr_get_time(g_dev, &hw_time_ns) == 0) {
        s->hw_time_valid = true;
        s->hw_time_ns = hw_time_ns;
        format_wallclock_time_ns(hw_time_ns, s->hw_time_text, sizeof(s->hw_time_text));
    } else {
        s->hw_time_valid = false;
        s->hw_time_ns = 0;
        snprintf(s->hw_time_text, sizeof(s->hw_time_text), "unavailable");
    }
}

static bool get_display_bounds_safe(int display_index, SDL_Rect *bounds)
{
    if (!bounds)
        return false;
    if (SDL_GetDisplayUsableBounds(display_index, bounds) == 0)
        return true;
    return SDL_GetDisplayBounds(display_index, bounds) == 0;
}

static bool move_window_to_display(SDL_Window *window, int display_index, bool maximize)
{
    SDL_Rect bounds;
    Uint32 flags;
    int width, height;
    int x, y;

    if (!window || !get_display_bounds_safe(display_index, &bounds))
        return false;

    flags = SDL_GetWindowFlags(window);
    if (flags & SDL_WINDOW_MAXIMIZED)
        SDL_RestoreWindow(window);

    SDL_GetWindowSize(window, &width, &height);
    if (width < 640)
        width = 640;
    if (height < 480)
        height = 480;
    if (width > bounds.w)
        width = bounds.w;
    if (height > bounds.h)
        height = bounds.h;

    x = bounds.x + (bounds.w - width) / 2;
    y = bounds.y + (bounds.h - height) / 2;
    SDL_SetWindowPosition(window, x, y);
    SDL_SetWindowSize(window, width, height);

    if (maximize)
        SDL_MaximizeWindow(window);

    return true;
}

static void cycle_window_display(SDL_Window *window, int direction)
{
    int displays;
    int current;
    int next;
    bool maximize;

    if (!window)
        return;

    displays = SDL_GetNumVideoDisplays();
    if (displays <= 1)
        return;

    current = SDL_GetWindowDisplayIndex(window);
    if (current < 0)
        current = 0;

    next = (current + direction) % displays;
    if (next < 0)
        next += displays;

    maximize = (SDL_GetWindowFlags(window) & SDL_WINDOW_MAXIMIZED) != 0;
    (void)move_window_to_display(window, next, maximize);
}

static bool get_all_display_bounds(SDL_Rect *all_bounds)
{
    SDL_Rect bounds;
    int displays;
    int i;

    if (!all_bounds)
        return false;

    displays = SDL_GetNumVideoDisplays();
    if (displays <= 0)
        return false;
    if (SDL_GetDisplayBounds(0, all_bounds) != 0)
        return false;

    for (i = 1; i < displays; i++) {
        if (SDL_GetDisplayBounds(i, &bounds) != 0)
            continue;
        if (bounds.x < all_bounds->x) {
            all_bounds->w += all_bounds->x - bounds.x;
            all_bounds->x = bounds.x;
        }
        if (bounds.y < all_bounds->y) {
            all_bounds->h += all_bounds->y - bounds.y;
            all_bounds->y = bounds.y;
        }
        if (bounds.x + bounds.w > all_bounds->x + all_bounds->w)
            all_bounds->w = (bounds.x + bounds.w) - all_bounds->x;
        if (bounds.y + bounds.h > all_bounds->y + all_bounds->h)
            all_bounds->h = (bounds.y + bounds.h) - all_bounds->y;
    }

    return true;
}

static bool span_window_all_displays(SDL_Window *window)
{
    SDL_Rect all_bounds;
    Uint32 flags;

    if (!window || !get_all_display_bounds(&all_bounds))
        return false;

    flags = SDL_GetWindowFlags(window);
    if (flags & SDL_WINDOW_MAXIMIZED)
        SDL_RestoreWindow(window);

    SDL_SetWindowPosition(window, all_bounds.x, all_bounds.y);
    SDL_SetWindowSize(window, all_bounds.w, all_bounds.h);
    return true;
}

static bool toggle_fullscreen_span_all_displays(SDL_Window *window)
{
    static struct {
        bool active;
        bool valid;
        bool bordered;
        bool maximized;
        int x;
        int y;
        int w;
        int h;
    } saved = {0};

    if (!window)
        return false;

    if (!saved.active) {
        Uint32 flags = SDL_GetWindowFlags(window);

        SDL_GetWindowPosition(window, &saved.x, &saved.y);
        SDL_GetWindowSize(window, &saved.w, &saved.h);
        saved.bordered = SDL_GetWindowBordersSize(window, NULL, NULL, NULL, NULL) == 0;
        saved.maximized = (flags & SDL_WINDOW_MAXIMIZED) != 0;
        saved.valid = true;

        if (saved.maximized)
            SDL_RestoreWindow(window);
        SDL_SetWindowBordered(window, SDL_FALSE);
        if (!span_window_all_displays(window))
            return false;
        saved.active = true;
        return true;
    }

    SDL_SetWindowBordered(window, saved.bordered ? SDL_TRUE : SDL_FALSE);
    if (saved.valid) {
        SDL_SetWindowPosition(window, saved.x, saved.y);
        SDL_SetWindowSize(window, saved.w, saved.h);
        if (saved.maximized)
            SDL_MaximizeWindow(window);
    }
    saved.active = false;
    return true;
}

static bool export_csv_path(struct scan_state *s, const char *path)
{
    FILE *f;
    int i;
    double bin_hz;
    double range_hz;

    if (s->fft_len <= 0 || s->sample_rate_hz == 0 || !path)
        return false;

    bin_hz = (double)s->sample_rate_hz / (double)s->fft_len;
    range_hz = bin_hz * (double)(s->waterfall_width - 1);

    f = fopen(path, "w");
    if (!f) {
        fprintf(stderr, "Failed to write %s\n", path);
        return false;
    }
    fprintf(f, "# start_hz,%" PRId64 "\n", s->scan_start_hz);
    fprintf(f, "# stop_hz,%" PRId64 "\n", s->scan_stop_hz);
    fprintf(f, "# sample_rate_hz,%u\n", s->sample_rate_hz);
    fprintf(f, "# fft_len,%d\n", s->fft_len);
    fprintf(f, "freq_hz,power_db\n");
    for (i = 0; i < s->waterfall_width; i++) {
        double frac = (s->waterfall_width > 1) ?
                      ((double)i / (double)(s->waterfall_width - 1)) : 0.0;
        double fhz = (double)s->scan_start_hz + frac * range_hz;
        fprintf(f, "%.3f,%.4f\n", fhz, s->line_db[i]);
    }
    fclose(f);
    fprintf(stderr, "Saved %s\n", path);
    return true;
}

static void export_current_csv(struct scan_state *s)
{
    char ts[32], path[128];

    make_timestamp(ts, sizeof(ts));
    snprintf(path, sizeof(path), "m2sdr_scan_%s.csv", ts);
    (void)export_csv_path(s, path);
}

static bool write_rgb_png(const char *path, int width, int height, const unsigned char *pixels, int stride_bytes)
{
    FILE *f = NULL;
    png_structp png_ptr = NULL;
    png_infop info_ptr = NULL;
    int y;

    if (!path || width <= 0 || height <= 0 || !pixels || stride_bytes < width * 3)
        return false;

    f = fopen(path, "wb");
    if (!f) {
        fprintf(stderr, "Failed to write %s\n", path);
        return false;
    }

    png_ptr = png_create_write_struct(PNG_LIBPNG_VER_STRING, NULL, NULL, NULL);
    info_ptr = png_create_info_struct(png_ptr);
    if (!png_ptr || !info_ptr) {
        fprintf(stderr, "Failed to initialize PNG writer for %s\n", path);
        fclose(f);
        if (png_ptr)
            png_destroy_write_struct(&png_ptr, &info_ptr);
        return false;
    }

    if (setjmp(png_jmpbuf(png_ptr))) {
        fprintf(stderr, "Failed to encode %s\n", path);
        png_destroy_write_struct(&png_ptr, &info_ptr);
        fclose(f);
        return false;
    }

    png_init_io(png_ptr, f);
    png_set_IHDR(png_ptr, info_ptr,
                 (png_uint_32)width, (png_uint_32)height,
                 8, PNG_COLOR_TYPE_RGB, PNG_INTERLACE_NONE,
                 PNG_COMPRESSION_TYPE_DEFAULT, PNG_FILTER_TYPE_DEFAULT);
    png_write_info(png_ptr, info_ptr);
    for (y = 0; y < height; y++) {
        png_bytep row = (png_bytep)(pixels + (size_t)y * (size_t)stride_bytes);
        png_write_row(png_ptr, row);
    }
    png_write_end(png_ptr, NULL);
    png_destroy_write_struct(&png_ptr, &info_ptr);
    fclose(f);

    fprintf(stderr, "Saved %s\n", path);
    return true;
}

static void export_snapshot_png(int width, int height)
{
    char ts[32], path[128];
    unsigned char *pix;
    unsigned char *tmp;
    int y;
    size_t stride_bytes;

    if (width <= 0 || height <= 0)
        return;

    stride_bytes = (size_t)width * 3;
    pix = (unsigned char *)malloc((size_t)height * stride_bytes);
    tmp = (unsigned char *)malloc(stride_bytes);
    if (!pix || !tmp) {
        free(tmp);
        free(pix);
        return;
    }

    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    glReadPixels(0, 0, width, height, GL_RGB, GL_UNSIGNED_BYTE, pix);

    for (y = 0; y < height / 2; y++) {
        unsigned char *top = pix + (size_t)y * stride_bytes;
        unsigned char *bottom = pix + (size_t)(height - 1 - y) * stride_bytes;
        memcpy(tmp, top, stride_bytes);
        memcpy(top, bottom, stride_bytes);
        memcpy(bottom, tmp, stride_bytes);
    }

    make_timestamp(ts, sizeof(ts));
    snprintf(path, sizeof(path), "m2sdr_scan_%s.png", ts);
    (void)write_rgb_png(path, width, height, pix, (int)stride_bytes);

    free(tmp);
    free(pix);
}

static int waterfall_history_row_from_age(const struct scan_state *s, int age_from_newest)
{
    int hist_lines;
    int newest_row;
    int src_row;

    if (!s)
        return -1;

    hist_lines = s->waterfall_history_lines;
    if (hist_lines < 1)
        return -1;
    if (age_from_newest < 0 || age_from_newest >= s->waterfall_valid_lines)
        return -1;

    newest_row = s->waterfall_write_row - 1;
    if (newest_row < 0)
        newest_row += hist_lines;

    src_row = newest_row - age_from_newest;
    src_row %= hist_lines;
    if (src_row < 0)
        src_row += hist_lines;
    return src_row;
}

static void waterfall_compose_view(struct scan_state *s)
{
    int y;
    int hist_lines = s->waterfall_history_lines;
    int max_scroll;

    if (!s->waterfall_rgba || !s->waterfall_view_rgba)
        return;
    if (hist_lines < 1 || s->lines < 1 || s->waterfall_tex_width < 1)
        return;

    if (s->waterfall_valid_lines < 0)
        s->waterfall_valid_lines = 0;
    if (s->waterfall_valid_lines > hist_lines)
        s->waterfall_valid_lines = hist_lines;

    max_scroll = s->waterfall_valid_lines - s->lines;
    if (max_scroll < 0)
        max_scroll = 0;
    if (s->waterfall_scroll < 0)
        s->waterfall_scroll = 0;
    if (s->waterfall_scroll > max_scroll)
        s->waterfall_scroll = max_scroll;

    for (y = 0; y < s->lines; y++) {
        int age_from_newest = (s->lines - 1 - y) + s->waterfall_scroll;
        int src_row = waterfall_history_row_from_age(s, age_from_newest);
        if (src_row < 0) {
            uint32_t *dst = s->waterfall_view_rgba + (size_t)y * (size_t)s->waterfall_tex_width;
            memset(dst, 0, (size_t)s->waterfall_tex_width * sizeof(uint32_t));
            continue;
        }
        memcpy(s->waterfall_view_rgba + (size_t)y * (size_t)s->waterfall_tex_width,
               s->waterfall_rgba + (size_t)src_row * (size_t)s->waterfall_tex_width,
               (size_t)s->waterfall_tex_width * sizeof(uint32_t));
    }
}

static bool export_waterfall_png_path(struct scan_state *s, const char *path)
{
    unsigned char *rgb;
    size_t stride_bytes;
    int x, y;

    if (!path || !s->waterfall_view_rgba || s->waterfall_tex_width <= 0 || s->lines <= 0)
        return false;

    waterfall_compose_view(s);

    stride_bytes = (size_t)s->waterfall_tex_width * 3;
    rgb = (unsigned char *)malloc((size_t)s->lines * stride_bytes);
    if (!rgb)
        return false;

    for (y = 0; y < s->lines; y++) {
        const uint32_t *row = s->waterfall_view_rgba + (size_t)y * (size_t)s->waterfall_tex_width;
        unsigned char *out = rgb + (size_t)y * stride_bytes;
        for (x = 0; x < s->waterfall_tex_width; x++) {
            uint32_t px = row[x];
            out[x * 3 + 0] = (unsigned char)((px >> 16) & 0xff);
            out[x * 3 + 1] = (unsigned char)((px >> 8) & 0xff);
            out[x * 3 + 2] = (unsigned char)(px & 0xff);
        }
    }

    y = write_rgb_png(path, s->waterfall_tex_width, s->lines, rgb, (int)stride_bytes);
    free(rgb);
    return y;
}

static bool save_preset_file(const struct scan_state *s, const char *path)
{
    FILE *f;

    if (!path || !s)
        return false;

    f = fopen(path, "w");
    if (!f) {
        fprintf(stderr, "Failed to write %s\n", path);
        return false;
    }

    fprintf(f, "refclk_hz=%" PRId64 "\n", s->refclk_hz);
    fprintf(f, "start_hz=%" PRId64 "\n", s->scan_start_hz);
    fprintf(f, "stop_hz=%" PRId64 "\n", s->scan_stop_hz);
    fprintf(f, "sample_rate_hz=%u\n", s->sample_rate_hz);
    fprintf(f, "fft_len=%d\n", s->fft_len);
    fprintf(f, "lines=%d\n", s->lines);
    fprintf(f, "rx_gain=%d\n", s->rx_gain);
    fprintf(f, "settle_us=%d\n", s->rx_settle_us);
    fprintf(f, "stitch_pct=%d\n", s->stitch_pct);
    fprintf(f, "auto_samplerate=%d\n", s->auto_samplerate ? 1 : 0);
    fprintf(f, "db_min=%.3f\n", s->db_min);
    fprintf(f, "db_max=%.3f\n", s->db_max);
    fprintf(f, "display_rows=%d\n", s->display_rows);
    fprintf(f, "waterfall_palette=%d\n", s->waterfall_palette);
    fprintf(f, "waterfall_view_mode=%d\n", s->waterfall_view_mode);
    fprintf(f, "waterfall_3d_depth=%d\n", s->waterfall_3d_depth);
    fprintf(f, "waterfall_3d_render_mode=%d\n", s->waterfall_3d_render_mode);
    fprintf(f, "waterfall_3d_lift=%.3f\n", s->waterfall_3d_lift);
    fprintf(f, "waterfall_3d_zoom=%.3f\n", s->waterfall_3d_zoom);
    fprintf(f, "waterfall_3d_yaw=%.3f\n", s->waterfall_3d_yaw);
    fprintf(f, "waterfall_3d_pitch=%.3f\n", s->waterfall_3d_pitch);
    fclose(f);
    fprintf(stderr, "Saved preset %s\n", path);
    return true;
}

static bool parse_preset_int64(const char *path, const char *key, const char *text, int64_t *value)
{
    if (m2sdr_cli_parse_int64(text, value) == 0)
        return true;
    fprintf(stderr, "Invalid %s in preset %s: '%s'\n", key, path, text);
    return false;
}

static bool parse_preset_u32(const char *path, const char *key, const char *text, uint32_t *value)
{
    if (m2sdr_cli_parse_u32(text, value) == 0)
        return true;
    fprintf(stderr, "Invalid %s in preset %s: '%s'\n", key, path, text);
    return false;
}

static bool parse_preset_int(const char *path, const char *key, const char *text, int *value)
{
    if (m2sdr_cli_parse_int_range(text, INT_MIN, INT_MAX, value) == 0)
        return true;
    fprintf(stderr, "Invalid %s in preset %s: '%s'\n", key, path, text);
    return false;
}

static bool parse_preset_float(const char *path, const char *key, const char *text, float *value)
{
    double parsed;

    if (m2sdr_cli_parse_double(text, &parsed) == 0) {
        *value = (float)parsed;
        return true;
    }
    fprintf(stderr, "Invalid %s in preset %s: '%s'\n", key, path, text);
    return false;
}

static bool parse_preset_bool(const char *path, const char *key, const char *text, bool *value)
{
    int parsed;

    if (m2sdr_cli_parse_int_range(text, 0, 1, &parsed) == 0) {
        *value = parsed != 0;
        return true;
    }
    fprintf(stderr, "Invalid %s in preset %s: '%s'\n", key, path, text);
    return false;
}

static bool load_preset_value(struct scan_state *s, const char *path, const char *key, const char *value)
{
    if (!strcmp(key, "refclk_hz"))
        return parse_preset_int64(path, key, value, &s->refclk_hz);
    if (!strcmp(key, "start_hz"))
        return parse_preset_int64(path, key, value, &s->scan_start_hz);
    if (!strcmp(key, "stop_hz"))
        return parse_preset_int64(path, key, value, &s->scan_stop_hz);
    if (!strcmp(key, "sample_rate_hz"))
        return parse_preset_u32(path, key, value, &s->sample_rate_hz);
    if (!strcmp(key, "fft_len"))
        return parse_preset_int(path, key, value, &s->fft_len);
    if (!strcmp(key, "lines"))
        return parse_preset_int(path, key, value, &s->lines);
    if (!strcmp(key, "rx_gain"))
        return parse_preset_int(path, key, value, &s->rx_gain);
    if (!strcmp(key, "settle_us"))
        return parse_preset_int(path, key, value, &s->rx_settle_us);
    if (!strcmp(key, "stitch_pct"))
        return parse_preset_int(path, key, value, &s->stitch_pct);
    if (!strcmp(key, "auto_samplerate"))
        return parse_preset_bool(path, key, value, &s->auto_samplerate);
    if (!strcmp(key, "db_min"))
        return parse_preset_float(path, key, value, &s->db_min);
    if (!strcmp(key, "db_max"))
        return parse_preset_float(path, key, value, &s->db_max);
    if (!strcmp(key, "display_rows"))
        return parse_preset_int(path, key, value, &s->display_rows);
    if (!strcmp(key, "waterfall_palette"))
        return parse_preset_int(path, key, value, &s->waterfall_palette);
    if (!strcmp(key, "waterfall_view_mode"))
        return parse_preset_int(path, key, value, &s->waterfall_view_mode);
    if (!strcmp(key, "waterfall_3d_depth"))
        return parse_preset_int(path, key, value, &s->waterfall_3d_depth);
    if (!strcmp(key, "waterfall_3d_render_mode"))
        return parse_preset_int(path, key, value, &s->waterfall_3d_render_mode);
    if (!strcmp(key, "waterfall_3d_lift"))
        return parse_preset_float(path, key, value, &s->waterfall_3d_lift);
    if (!strcmp(key, "waterfall_3d_zoom"))
        return parse_preset_float(path, key, value, &s->waterfall_3d_zoom);
    if (!strcmp(key, "waterfall_3d_yaw"))
        return parse_preset_float(path, key, value, &s->waterfall_3d_yaw);
    if (!strcmp(key, "waterfall_3d_pitch"))
        return parse_preset_float(path, key, value, &s->waterfall_3d_pitch);

    return true;
}

static void sanitize_loaded_preset(struct scan_state *s)
{
    s->rf_bandwidth_hz = scan_bandwidth_from_samplerate(s->sample_rate_hz);
    if (s->waterfall_view_mode < WATERFALL_VIEW_2D || s->waterfall_view_mode > WATERFALL_VIEW_3D)
        s->waterfall_view_mode = WATERFALL_VIEW_2D;
    if (s->waterfall_palette < 0 || s->waterfall_palette >= WATERFALL_PALETTE_COUNT)
        s->waterfall_palette = 0;
    if (s->display_rows < 1 || s->display_rows > MAX_DISPLAY_ROWS)
        s->display_rows = 1;
    if (s->waterfall_3d_depth < 16)
        s->waterfall_3d_depth = DEFAULT_WATERFALL_3D_DEPTH;
    if (s->waterfall_3d_render_mode < 0 ||
        s->waterfall_3d_render_mode >= WATERFALL_3D_RENDER_COUNT)
        s->waterfall_3d_render_mode = DEFAULT_WATERFALL_3D_RENDER_MODE;
    if (s->waterfall_3d_lift < 0.10f || s->waterfall_3d_lift > 1.20f)
        s->waterfall_3d_lift = DEFAULT_WATERFALL_3D_LIFT;
    if (s->waterfall_3d_zoom < 0.50f || s->waterfall_3d_zoom > 4.00f)
        s->waterfall_3d_zoom = DEFAULT_WATERFALL_3D_ZOOM;
    if (s->waterfall_3d_yaw < -80.0f || s->waterfall_3d_yaw > 80.0f)
        s->waterfall_3d_yaw = DEFAULT_WATERFALL_3D_YAW;
    if (s->waterfall_3d_pitch < 15.0f || s->waterfall_3d_pitch > 75.0f)
        s->waterfall_3d_pitch = DEFAULT_WATERFALL_3D_PITCH;
}

static bool load_preset_file(struct scan_state *s, const char *path)
{
    FILE *f;
    char line[256];
    bool ok = true;

    if (!path || !s)
        return false;

    f = fopen(path, "r");
    if (!f) {
        fprintf(stderr, "Failed to read %s\n", path);
        return false;
    }

    while (fgets(line, sizeof(line), f)) {
        char *eq = strchr(line, '=');
        if (!eq)
            continue;
        *eq++ = '\0';
        line[strcspn(line, "\r\n")] = '\0';
        eq[strcspn(eq, "\r\n")] = '\0';

        ok = load_preset_value(s, path, line, eq);
        if (!ok)
            break;
    }
    fclose(f);
    if (!ok)
        return false;

    sanitize_loaded_preset(s);
    return true;
}

static void refresh_rx_gain_status(struct scan_state *s)
{
    int32_t gain_db = s->rx_gain;
    uint8_t gc_mode = 0;

    s->rx_gain_last_ret = ad9361_get_rx_rf_gain(ad9361_phy, 0, &gain_db);
    if (s->rx_gain_last_ret == 0)
        s->rx_gain_applied = gain_db;
    else
        s->rx_gain_applied = s->rx_gain;

    if (ad9361_get_rx_gain_control_mode(ad9361_phy, 0, &gc_mode) == 0)
        s->rx_gain_mode = (int)gc_mode;
}

static void apply_rx_gain_request(struct scan_state *s, int gain_db)
{
    uint8_t gc_mode = 0;

    s->rx_gain = gain_db;
    if (ad9361_get_rx_gain_control_mode(ad9361_phy, 0, &gc_mode) == 0 &&
        gc_mode != RF_GAIN_MGC) {
        (void)ad9361_set_rx_gain_control_mode(ad9361_phy, 0, RF_GAIN_MGC);
    }

    s->rx_gain_last_ret = ad9361_set_rx_rf_gain(ad9361_phy, 0, s->rx_gain);
    refresh_rx_gain_status(s);
}

static void reset_spectrum_view(struct scan_state *s)
{
    int i;
    if (!s)
        return;
    s->db_min = DEFAULT_DB_MIN;
    s->db_max = DEFAULT_DB_MAX;
    if (s->line_peak_db && s->line_avg_db && s->line_db) {
        for (i = 0; i < s->waterfall_width; i++) {
            s->line_peak_db[i] = s->line_db[i];
            s->line_avg_db[i] = s->line_db[i];
        }
    }
    reset_peak_marker_tracking(s);
}

static void show_help_tooltip(const char *text)
{
    if (igIsItemHovered(ImGuiHoveredFlags_DelayShort) && text)
        igSetTooltip("%s", text);
}

static void fastlock_reset(struct scan_state *s)
{
    int i;

    s->fastlock_curr_slot = -1;
    s->fastlock_lru_tick = 1;
    s->fastlock_sw_count = 0;
    for (i = 0; i < FASTLOCK_HW_SLOTS; i++) {
        s->fastlock_slots[i].valid = false;
        s->fastlock_slots[i].lo_hz = 0;
        s->fastlock_slots[i].sw_index = -1;
        s->fastlock_slots[i].lru = 0;
    }
}

static bool fastlock_cache_ensure(struct scan_state *s, int need_entries)
{
    void *p;
    int new_cap;

    if (need_entries <= s->fastlock_sw_cap)
        return true;

    new_cap = s->fastlock_sw_cap > 0 ? s->fastlock_sw_cap : 64;
    while (new_cap < need_entries && new_cap < FASTLOCK_MAX_SW_CACHE)
        new_cap *= 2;
    if (new_cap > FASTLOCK_MAX_SW_CACHE)
        new_cap = FASTLOCK_MAX_SW_CACHE;
    if (new_cap < need_entries)
        return false;

    p = realloc(s->fastlock_sw, (size_t)new_cap * sizeof(*s->fastlock_sw));
    if (!p)
        return false;
    s->fastlock_sw = p;
    s->fastlock_sw_cap = new_cap;
    return true;
}

static int fastlock_find_sw_by_freq(const struct scan_state *s, int64_t lo_hz)
{
    int i;
    for (i = 0; i < s->fastlock_sw_count; i++) {
        if (s->fastlock_sw[i].valid && s->fastlock_sw[i].lo_hz == lo_hz)
            return i;
    }
    return -1;
}

static int fastlock_find_slot_by_freq(const struct scan_state *s, int64_t lo_hz)
{
    int i;
    for (i = 0; i < FASTLOCK_HW_SLOTS; i++) {
        if (s->fastlock_slots[i].valid && s->fastlock_slots[i].lo_hz == lo_hz)
            return i;
    }
    return -1;
}

static int fastlock_select_slot(struct scan_state *s)
{
    int i;
    int best = -1;
    uint64_t best_lru = UINT64_MAX;

    for (i = 0; i < FASTLOCK_HW_SLOTS; i++) {
        if (!s->fastlock_slots[i].valid)
            return i;
    }

    for (i = 0; i < FASTLOCK_HW_SLOTS; i++) {
        if (i == s->fastlock_curr_slot)
            continue;
        if (s->fastlock_slots[i].lru < best_lru) {
            best_lru = s->fastlock_slots[i].lru;
            best = i;
        }
    }

    if (best < 0)
        best = 0;
    return best;
}

static void fastlock_touch_slot(struct scan_state *s, int slot)
{
    if (slot < 0 || slot >= FASTLOCK_HW_SLOTS)
        return;
    s->fastlock_slots[slot].lru = s->fastlock_lru_tick++;
}

static bool fastlock_recall_slot(int slot)
{
    return ad9361_rx_fastlock_recall(ad9361_phy, (uint32_t)slot) == 0;
}

static bool fastlock_load_slot(int slot, uint8_t values[FASTLOCK_PROFILE_BYTES])
{
    return ad9361_rx_fastlock_load(ad9361_phy, (uint32_t)slot, values) == 0;
}

static bool fastlock_store_slot(int slot)
{
    return ad9361_rx_fastlock_store(ad9361_phy, (uint32_t)slot) == 0;
}

static bool fastlock_save_slot(int slot, uint8_t values[FASTLOCK_PROFILE_BYTES])
{
    return ad9361_rx_fastlock_save(ad9361_phy, (uint32_t)slot, values) == 0;
}

enum tune_mode {
    TUNE_MODE_NONE = 0,
    TUNE_MODE_COLD,
    TUNE_MODE_RECALL,
    TUNE_MODE_LOAD_RECALL
};

static bool tune_rx_target(struct scan_state *s, int64_t center_hz,
                           double *t_lo_s,
                           int *retuned_count,
                           int *fastlock_recall_count,
                           int *fastlock_load_count,
                           int *fastlock_store_count,
                           int *fastlock_cold_tune_count,
                           enum tune_mode *mode_out)
{
    double t0, t1;
    int slot, sw_idx;
    int target_slot;

    if (!s->fastlock_enable) {
        t0 = now_s();
        if (!retune_rx(center_hz))
            return false;
        t1 = now_s();
        *t_lo_s += t1 - t0;
        s->lo_valid = true;
        s->lo_hz = center_hz;
        if (retuned_count)
            (*retuned_count)++;
        if (mode_out)
            *mode_out = TUNE_MODE_COLD;
        return true;
    }

    slot = fastlock_find_slot_by_freq(s, center_hz);
    if (slot >= 0) {
        t0 = now_s();
        if (!fastlock_recall_slot(slot))
            return false;
        t1 = now_s();
        *t_lo_s += t1 - t0;
        fastlock_touch_slot(s, slot);
        s->fastlock_curr_slot = slot;
        s->lo_valid = true;
        s->lo_hz = center_hz;
        if (fastlock_recall_count)
            (*fastlock_recall_count)++;
        if (mode_out)
            *mode_out = TUNE_MODE_RECALL;
        return true;
    }

    sw_idx = fastlock_find_sw_by_freq(s, center_hz);
    if (sw_idx >= 0) {
        target_slot = fastlock_select_slot(s);
        t0 = now_s();
        if (!fastlock_load_slot(target_slot, s->fastlock_sw[sw_idx].values))
            return false;
        t1 = now_s();
        *t_lo_s += t1 - t0;
        if (fastlock_load_count)
            (*fastlock_load_count)++;

        s->fastlock_slots[target_slot].valid = true;
        s->fastlock_slots[target_slot].lo_hz = center_hz;
        s->fastlock_slots[target_slot].sw_index = sw_idx;

        t0 = now_s();
        if (!fastlock_recall_slot(target_slot))
            return false;
        t1 = now_s();
        *t_lo_s += t1 - t0;
        if (fastlock_recall_count)
            (*fastlock_recall_count)++;

        fastlock_touch_slot(s, target_slot);
        s->fastlock_curr_slot = target_slot;
        s->lo_valid = true;
        s->lo_hz = center_hz;
        if (mode_out)
            *mode_out = TUNE_MODE_LOAD_RECALL;
        return true;
    }

    t0 = now_s();
    if (!retune_rx(center_hz))
        return false;
    t1 = now_s();
    *t_lo_s += t1 - t0;
    if (retuned_count)
        (*retuned_count)++;
    if (fastlock_cold_tune_count)
        (*fastlock_cold_tune_count)++;

    target_slot = fastlock_select_slot(s);
    t0 = now_s();
    if (!fastlock_store_slot(target_slot))
        return false;
    t1 = now_s();
    *t_lo_s += t1 - t0;
    if (fastlock_store_count)
        (*fastlock_store_count)++;

    if (!fastlock_cache_ensure(s, s->fastlock_sw_count + 1))
        return false;
    sw_idx = s->fastlock_sw_count++;
    s->fastlock_sw[sw_idx].valid = true;
    s->fastlock_sw[sw_idx].lo_hz = center_hz;

    t0 = now_s();
    if (!fastlock_save_slot(target_slot, s->fastlock_sw[sw_idx].values))
        return false;
    t1 = now_s();
    *t_lo_s += t1 - t0;

    s->fastlock_slots[target_slot].valid = true;
    s->fastlock_slots[target_slot].lo_hz = center_hz;
    s->fastlock_slots[target_slot].sw_index = sw_idx;
    fastlock_touch_slot(s, target_slot);
    s->fastlock_curr_slot = target_slot;
    s->lo_valid = true;
    s->lo_hz = center_hz;
    if (mode_out)
        *mode_out = TUNE_MODE_COLD;
    return true;
}

static bool fastlock_prefetch_freq(struct scan_state *s, int64_t lo_hz,
                                   double *t_lo_s,
                                   int *fastlock_load_count)
{
    double t0, t1;
    int sw_idx;
    int slot;

    if (!s->fastlock_enable)
        return true;

    if (fastlock_find_slot_by_freq(s, lo_hz) >= 0)
        return true;

    sw_idx = fastlock_find_sw_by_freq(s, lo_hz);
    if (sw_idx < 0)
        return true;

    slot = fastlock_select_slot(s);
    if (slot == s->fastlock_curr_slot)
        return true;

    t0 = now_s();
    if (!fastlock_load_slot(slot, s->fastlock_sw[sw_idx].values))
        return false;
    t1 = now_s();
    *t_lo_s += t1 - t0;
    if (fastlock_load_count)
        (*fastlock_load_count)++;

    s->fastlock_slots[slot].valid = true;
    s->fastlock_slots[slot].lo_hz = lo_hz;
    s->fastlock_slots[slot].sw_index = sw_idx;
    fastlock_touch_slot(s, slot);
    return true;
}

static int settle_us_for_tune_mode(const struct scan_state *s, enum tune_mode mode)
{
    switch (mode) {
    case TUNE_MODE_RECALL:
        return s->rx_settle_us < 5 ? s->rx_settle_us : 5;
    case TUNE_MODE_LOAD_RECALL:
        return s->rx_settle_us < 8 ? s->rx_settle_us : 8;
    case TUNE_MODE_COLD:
    case TUNE_MODE_NONE:
    default:
        return s->rx_settle_us;
    }
}

static int discard_samples_for_tune_mode(const struct scan_state *s, enum tune_mode mode)
{
    int n = s->fft_len / 2;
    switch (mode) {
    case TUNE_MODE_RECALL:
        n = s->fft_len / 8;
        break;
    case TUNE_MODE_LOAD_RECALL:
        n = s->fft_len / 6;
        break;
    case TUNE_MODE_COLD:
    case TUNE_MODE_NONE:
    default:
        n = s->fft_len / 2;
        break;
    }
    if (n < 0)
        n = 0;
    return n;
}

static uint32_t scan_bandwidth_from_samplerate(uint32_t sample_rate_hz)
{
    uint64_t bw = (uint64_t)sample_rate_hz * (uint64_t)DEFAULT_SCAN_BANDWIDTH_HZ;
    bw /= (uint64_t)DEFAULT_SCAN_SAMPLERATE_HZ;
    if (bw < 2000000ULL)
        bw = 2000000ULL;
    if (bw > sample_rate_hz)
        bw = sample_rate_hz;
    return (uint32_t)bw;
}

static int samplerate_index_from_hz(uint32_t sample_rate_hz)
{
    int i;
    for (i = 0; i < (int)(sizeof(k_scan_samplerates_hz) / sizeof(k_scan_samplerates_hz[0])); i++) {
        if (k_scan_samplerates_hz[i] == sample_rate_hz)
            return i;
    }
    return 0;
}

static bool is_supported_samplerate(uint32_t sample_rate_hz)
{
    int i;
    for (i = 0; i < (int)(sizeof(k_scan_samplerates_hz) / sizeof(k_scan_samplerates_hz[0])); i++) {
        if (k_scan_samplerates_hz[i] == sample_rate_hz)
            return true;
    }
    return false;
}

static uint32_t recommended_samplerate_for_span(double span_hz)
{
    int i;
    double need_hz;
    uint32_t best = k_scan_samplerates_hz[0];

    if (span_hz < 0.0)
        span_hz = 0.0;
    need_hz = span_hz * 1.10; /* headroom to avoid edge clipping */

    for (i = (int)(sizeof(k_scan_samplerates_hz) / sizeof(k_scan_samplerates_hz[0])) - 1; i >= 0; i--) {
        uint32_t sr = k_scan_samplerates_hz[i];
        if ((double)sr >= need_hz) {
            best = sr;
            break;
        }
    }

    return best;
}

static int fft_len_index_from_value(int fft_len)
{
    int i;
    for (i = 0; i < (int)(sizeof(k_fft_lengths) / sizeof(k_fft_lengths[0])); i++) {
        if (k_fft_lengths[i] == fft_len)
            return i;
    }
    return 3; /* 1024 default */
}

static void make_window(float *dst, int n)
{
    int i;
    if (n <= 1)
        return;
    for (i = 0; i < n; i++)
        dst[i] = 0.5f - 0.5f * cosf((2.0f * (float)M_PI * i) / (float)(n - 1));
}

static uint32_t pack_rgba_u8(int r, int g, int b)
{
    if (r < 0) r = 0;
    if (r > 255) r = 255;
    if (g < 0) g = 0;
    if (g > 255) g = 255;
    if (b < 0) b = 0;
    if (b > 255) b = 255;
    return (0xFFu << 24) |
           ((uint32_t)b << 16) |
           ((uint32_t)g << 8) |
           (uint32_t)r;
}

static uint32_t colormap_turbo_idx(int i)
{
    return pack_rgba_u8(gqrx_turbo[i][0], gqrx_turbo[i][1], gqrx_turbo[i][2]);
}

static uint32_t colormap_plasma_idx(int i)
{
    return pack_rgba_u8(gqrx_plasma[i][0], gqrx_plasma[i][1], gqrx_plasma[i][2]);
}

static uint32_t colormap_viridis_idx(int i)
{
    return pack_rgba_u8((int)(gqrx_viridis[i][0] * 256.0f),
                        (int)(gqrx_viridis[i][1] * 256.0f),
                        (int)(gqrx_viridis[i][2] * 256.0f));
}

static uint32_t colormap_white_hot_compressed_idx(int i)
{
    if (i < 64)
        return pack_rgba_u8(i * 4, i * 4, i * 4);
    return pack_rgba_u8(255, 255, 255);
}

static uint32_t colormap_white_hot_idx(int i)
{
    return pack_rgba_u8(i, i, i);
}

static uint32_t colormap_black_hot_idx(int i)
{
    return pack_rgba_u8(255 - i, 255 - i, 255 - i);
}

static uint32_t colormap_apply(int palette, float x)
{
    int idx;
    if (x < 0.0f) x = 0.0f;
    if (x > 1.0f) x = 1.0f;
    idx = (int)(x * 255.0f + 0.5f);
    if (idx < 0) idx = 0;
    if (idx > 255) idx = 255;

    switch (palette) {
    case 0: return colormap_turbo_idx(idx);
    case 1: return colormap_plasma_idx(idx);
    case 2: return colormap_viridis_idx(idx);
    case 3: return colormap_white_hot_compressed_idx(idx);
    case 4: return colormap_white_hot_idx(idx);
    case 5: return colormap_black_hot_idx(idx);
    default:
        return colormap_turbo_idx(idx);
    }
}

static bool scan_stream_init(struct scan_state *s)
{
    enum m2sdr_transport_kind transport = M2SDR_TRANSPORT_KIND_UNKNOWN;

    if (m2sdr_get_transport(g_dev, &transport) != 0) {
        fprintf(stderr, "m2sdr_get_transport failed\n");
        return false;
    }

    s->transport = transport;
    s->rx_samples_per_buf = m2sdr_bytes_to_samples(M2SDR_FORMAT_SC16_Q11, M2SDR_BUFFER_BYTES);
    if (s->rx_samples_per_buf == 0) {
        fprintf(stderr, "Invalid RX buffer size\n");
        return false;
    }

    if (transport != M2SDR_TRANSPORT_KIND_LITEPCIE) {
        int rc;

        s->rx_buf = (uint8_t *)m2sdr_alloc_buffer(M2SDR_FORMAT_SC16_Q11, s->rx_samples_per_buf);
        if (!s->rx_buf) {
            fprintf(stderr, "Could not allocate RX buffer\n");
            return false;
        }

        rc = m2sdr_sync_config(g_dev, M2SDR_RX, M2SDR_FORMAT_SC16_Q11,
                               0, s->rx_samples_per_buf, 0, 1000);
        if (rc != 0) {
            fprintf(stderr, "m2sdr_sync_config failed: %s\n", m2sdr_strerror(rc));
            m2sdr_free_buffer(s->rx_buf);
            s->rx_buf = NULL;
            return false;
        }

        s->stream_active = true;
        return true;
    }

    memset(&s->dma, 0, sizeof(s->dma));
    s->dma.shared_fd = 1;
    s->dma.use_writer = 1;
    s->dma.zero_copy = 0;
    s->dma.fds.fd = m2sdr_get_fd(g_dev);
    if (s->dma.fds.fd < 0) {
        fprintf(stderr, "m2sdr_get_fd failed\n");
        return false;
    }

    if (litepcie_dma_init(&s->dma, "", 0) < 0) {
        fprintf(stderr, "litepcie_dma_init failed\n");
        return false;
    }

    s->dma.writer_enable = 1;

    if (m2sdr_set_rx_header(g_dev, false, false) != 0) {
        fprintf(stderr, "m2sdr_set_rx_header failed\n");
        litepcie_dma_cleanup(&s->dma);
        return false;
    }
    if (m2sdr_reg_write(g_dev, CSR_CROSSBAR_DEMUX_SEL_ADDR, 0) != 0) {
        fprintf(stderr, "CROSSBAR RX select failed\n");
        litepcie_dma_cleanup(&s->dma);
        return false;
    }

    s->use_pcie_dma = true;
    s->stream_active = true;
    return true;
}

static void scan_stream_cleanup(struct scan_state *s)
{
    if (!s->stream_active)
        return;

    if (s->use_pcie_dma) {
        litepcie_dma_cleanup(&s->dma);
    } else {
        (void)m2sdr_stream_release(g_dev, M2SDR_RX);
        m2sdr_free_buffer(s->rx_buf);
        s->rx_buf = NULL;
    }

    s->stream_active = false;
    s->use_pcie_dma = false;
}

/* Outside PCIe the RX buffers are read oldest first: after a retune (or any pause in the reads)
 * they hold samples captured before it. Drop them, so the next reads are captured after the
 * call (the PCIe path skips ahead by itself). */
static bool flush_rx_stream(void)
{
    int rc = m2sdr_sync_rx_flush(g_dev);

    if (rc != 0) {
        fprintf(stderr, "m2sdr_sync_rx_flush failed: %s\n", m2sdr_strerror(rc));
        return false;
    }
    return true;
}

static bool capture_iq_block(struct scan_state *s)
{
    int got = 0;

    if (!s->use_pcie_dma) {
        if (!flush_rx_stream())
            return false;
        while (g_keep_running && got < s->fft_len) {
            int rc = m2sdr_sync_rx(g_dev, s->rx_buf, s->rx_samples_per_buf, NULL, 0);
            const int16_t *iq = (const int16_t *)s->rx_buf;
            unsigned p;

            if (rc != 0) {
                fprintf(stderr, "m2sdr_sync_rx failed: %s\n", m2sdr_strerror(rc));
                return false;
            }

            for (p = 0; p < s->rx_samples_per_buf && got < s->fft_len; p++) {
                s->in_re[got] = (float)iq[p * 2 + 0] / 32768.0f;
                s->in_im[got] = (float)iq[p * 2 + 1] / 32768.0f;
                got++;
            }
        }

        return got == s->fft_len;
    }

    while (g_keep_running && got < s->fft_len) {
        litepcie_dma_process(&s->dma);

        while (got < s->fft_len) {
            char *buf = litepcie_dma_next_read_buffer(&s->dma);
            if (!buf) {
                s->perf.dma_wait_total++;
                break;
            }

            const int16_t *iq = (const int16_t *)buf;
            int iq_count = (int)(s->dma.rd_buf_size / sizeof(int16_t));
            int pairs = iq_count / 2;
            int p;

            for (p = 0; p < pairs && got < s->fft_len; p++) {
                s->in_re[got] = (float)iq[p * 2 + 0] / 32768.0f;
                s->in_im[got] = (float)iq[p * 2 + 1] / 32768.0f;
                got++;
            }
        }
    }

    return got == s->fft_len;
}

static bool discard_iq_samples(struct scan_state *s, int nsamples)
{
    int got = 0;

    if (nsamples <= 0)
        return true;

    if (!s->use_pcie_dma) {
        if (!flush_rx_stream())
            return false;
        while (g_keep_running && got < nsamples) {
            int rc = m2sdr_sync_rx(g_dev, s->rx_buf, s->rx_samples_per_buf, NULL, 0);

            if (rc != 0) {
                fprintf(stderr, "m2sdr_sync_rx failed: %s\n", m2sdr_strerror(rc));
                return false;
            }

            got += (int)s->rx_samples_per_buf;
        }

        return got >= nsamples;
    }

    while (g_keep_running && got < nsamples) {
        litepcie_dma_process(&s->dma);

        while (got < nsamples) {
            char *buf = litepcie_dma_next_read_buffer(&s->dma);
            if (!buf)
                break;

            const int16_t *iq = (const int16_t *)buf;
            int iq_count = (int)(s->dma.rd_buf_size / sizeof(int16_t));
            int pairs = iq_count / 2;
            int p;

            (void)iq;
            for (p = 0; p < pairs && got < nsamples; p++)
                got++;
        }
    }

    return got == nsamples;
}

static bool retune_rx(int64_t freq_hz)
{
    int ret = m2sdr_set_rx_frequency(g_dev, freq_hz);
    return ret == 0;
}

static void accumulate_fft_segment(struct scan_state *s, int seg_index)
{
    int i;
    for (i = 0; i < s->fft_len; i++) {
        int shifted = (i + s->fft_len / 2) % s->fft_len;
        float re = s->out_re[shifted];
        float im = s->out_im[shifted];
        float pwr_lin = re * re + im * im + 1e-20f;
        float w = 1.0f;
        int dst = seg_index * s->stride_bins + i;

        if (s->overlap_bins > 0) {
            if (seg_index > 0 && i < s->overlap_bins) {
                float t = (float)(i + 1) / (float)(s->overlap_bins + 1);
                w *= t * t * (3.0f - 2.0f * t); /* smoothstep fade-in */
            }
            if (seg_index < s->segments - 1 && i >= s->fft_len - s->overlap_bins) {
                float t = (float)(s->fft_len - i) / (float)(s->overlap_bins + 1);
                w *= t * t * (3.0f - 2.0f * t); /* smoothstep fade-out */
            }
        }

        if (dst >= 0 && dst < s->waterfall_width) {
            s->line_pow_accum[dst] += pwr_lin * w;
            s->line_w_accum[dst] += w;
        }
    }
}

static void *fft_worker_main(void *arg)
{
    struct scan_state *s = (struct scan_state *)arg;

    for (;;) {
        int i;
        int seg;
        double t0, t1;

        pthread_mutex_lock(&s->fft_lock);
        while (!s->fft_worker_stop && !s->fft_job_pending)
            pthread_cond_wait(&s->fft_cond, &s->fft_lock);
        if (s->fft_worker_stop) {
            pthread_mutex_unlock(&s->fft_lock);
            break;
        }
        seg = s->fft_job_seg;
        s->fft_job_pending = false;
        pthread_mutex_unlock(&s->fft_lock);

        t0 = now_s();
        for (i = 0; i < s->fft_len; i++) {
            s->fft_job_re[i] *= s->window[i];
            s->fft_job_im[i] *= s->window[i];
            s->fft_in[i].r = s->fft_job_re[i];
            s->fft_in[i].i = s->fft_job_im[i];
        }
        kiss_fft(s->fft_cfg, s->fft_in, s->fft_out);
        for (i = 0; i < s->fft_len; i++) {
            s->out_re[i] = s->fft_out[i].r;
            s->out_im[i] = s->fft_out[i].i;
        }
        accumulate_fft_segment(s, seg);
        t1 = now_s();

        pthread_mutex_lock(&s->fft_lock);
        s->fft_job_time_s = t1 - t0;
        s->fft_job_done = true;
        pthread_cond_broadcast(&s->fft_cond);
        pthread_mutex_unlock(&s->fft_lock);
    }

    return NULL;
}

static bool fft_worker_start(struct scan_state *s)
{
    if (s->fft_worker_alive)
        return true;

    if (pthread_mutex_init(&s->fft_lock, NULL) != 0)
        return false;
    if (pthread_cond_init(&s->fft_cond, NULL) != 0) {
        pthread_mutex_destroy(&s->fft_lock);
        return false;
    }

    s->fft_worker_stop = false;
    s->fft_job_pending = false;
    s->fft_job_done = false;
    s->fft_job_seg = -1;
    s->fft_job_time_s = 0.0;

    if (pthread_create(&s->fft_worker_thread, NULL, fft_worker_main, s) != 0) {
        pthread_cond_destroy(&s->fft_cond);
        pthread_mutex_destroy(&s->fft_lock);
        return false;
    }

    s->fft_worker_alive = true;
    return true;
}

static void fft_worker_stop(struct scan_state *s)
{
    if (!s->fft_worker_alive)
        return;

    pthread_mutex_lock(&s->fft_lock);
    s->fft_worker_stop = true;
    pthread_cond_broadcast(&s->fft_cond);
    pthread_mutex_unlock(&s->fft_lock);

    pthread_join(s->fft_worker_thread, NULL);
    pthread_cond_destroy(&s->fft_cond);
    pthread_mutex_destroy(&s->fft_lock);
    s->fft_worker_alive = false;
}

static bool fft_wait_and_account(struct scan_state *s, double *t_fft_s)
{
    pthread_mutex_lock(&s->fft_lock);
    while (!s->fft_job_done && !s->fft_worker_stop)
        pthread_cond_wait(&s->fft_cond, &s->fft_lock);
    if (s->fft_job_done) {
        *t_fft_s += s->fft_job_time_s;
        s->fft_job_done = false;
    }
    pthread_mutex_unlock(&s->fft_lock);
    return !s->fft_worker_stop;
}

static bool fft_submit_segment(struct scan_state *s, int seg_index)
{
    memcpy(s->fft_job_re, s->in_re, (size_t)s->fft_len * sizeof(float));
    memcpy(s->fft_job_im, s->in_im, (size_t)s->fft_len * sizeof(float));

    pthread_mutex_lock(&s->fft_lock);
    while (s->fft_job_pending && !s->fft_worker_stop)
        pthread_cond_wait(&s->fft_cond, &s->fft_lock);
    if (s->fft_worker_stop) {
        pthread_mutex_unlock(&s->fft_lock);
        return false;
    }
    s->fft_job_seg = seg_index;
    s->fft_job_pending = true;
    pthread_cond_broadcast(&s->fft_cond);
    pthread_mutex_unlock(&s->fft_lock);
    return true;
}

static bool scan_segment(struct scan_state *s, int64_t center_hz, int seg_index,
                         double *t_tune_s,
                         double *t_tune_lo_s,
                         double *t_tune_settle_s,
                         double *t_tune_discard_s,
                         int *retuned_count,
                         int *fastlock_recall_count,
                         int *fastlock_load_count,
                         int *fastlock_store_count,
                         int *fastlock_cold_tune_count,
                         double *t_capture_s,
                         double *t_fft_s)
{
    double t0, t1;
    double t_lo_s = 0.0, t_settle_s = 0.0, t_discard_s = 0.0;
    enum tune_mode mode = TUNE_MODE_NONE;
    int settle_us = 0;
    int discard_samples = 0;

    if (!s->lo_valid || s->lo_hz != center_hz) {
        if (!tune_rx_target(s, center_hz, &t_lo_s, retuned_count,
                            fastlock_recall_count, fastlock_load_count,
                            fastlock_store_count, fastlock_cold_tune_count, &mode)) {
            fprintf(stderr, "Failed to tune RX LO to %" PRId64 " Hz\n", center_hz);
            return false;
        }

        settle_us = settle_us_for_tune_mode(s, mode);
        discard_samples = discard_samples_for_tune_mode(s, mode);

        t0 = now_s();
        if (settle_us > 0)
            usleep((useconds_t)settle_us);
        t1 = now_s();
        t_settle_s = t1 - t0;

        /* Drop stale pre-retune DMA samples before taking the FFT capture block. */
        t0 = now_s();
        if (!discard_iq_samples(s, discard_samples))
            return false;
        t1 = now_s();
        t_discard_s = t1 - t0;

        *t_tune_lo_s += t_lo_s;
        *t_tune_settle_s += t_settle_s;
        *t_tune_discard_s += t_discard_s;
        *t_tune_s += t_lo_s + t_settle_s + t_discard_s;
        s->lo_hz = center_hz;
        s->lo_valid = true;
    }

    t0 = now_s();
    if (!capture_iq_block(s))
        return false;
    t1 = now_s();
    *t_capture_s += (t1 - t0);
    (void)seg_index;
    (void)t_fft_s;

    return true;
}

static void waterfall_push_line(struct scan_state *s)
{
    int x;
    uint32_t *dst_row;
    uint8_t *dst_level;
    int hist_lines = s->waterfall_history_lines;
    int row = s->waterfall_write_row;
    float contrast = s->waterfall_contrast;
    float gamma = s->waterfall_gamma;

    if (hist_lines < 1)
        return;
    if (!s->waterfall_rgba || !s->waterfall_level)
        return;
    if (row < 0 || row >= hist_lines)
        row = 0;
    dst_row = s->waterfall_rgba + (size_t)row * (size_t)s->waterfall_tex_width;
    dst_level = s->waterfall_level + (size_t)row * (size_t)s->waterfall_tex_width;
    for (x = 0; x < s->waterfall_tex_width; x++) {
        int start = (int)((int64_t)x * s->waterfall_width / s->waterfall_tex_width);
        int stop  = (int)((int64_t)(x + 1) * s->waterfall_width / s->waterfall_tex_width);
        int j;
        float pwr = 0.0f;
        int n = stop - start;
        if (n < 1)
            n = 1;
        for (j = start; j < stop; j++)
            pwr += s->line_db[j];
        pwr /= (float)n;

        float t = (pwr - s->db_min) / (s->db_max - s->db_min + 1e-6f);
        t = (t - 0.5f) * contrast + 0.5f;
        if (t < 0.0f) t = 0.0f;
        if (t > 1.0f) t = 1.0f;
        if (gamma > 0.01f)
            t = powf(t, gamma);
        dst_level[x] = (uint8_t)(t * 255.0f + 0.5f);
        dst_row[x] = colormap_apply(s->waterfall_palette, t);
    }

    s->waterfall_write_row = (row + 1) % hist_lines;
    if (s->waterfall_valid_lines < hist_lines)
        s->waterfall_valid_lines++;
    s->waterfall_view_dirty = true;
}

static void waterfall_update_view_texture(struct scan_state *s)
{
    if (!s->waterfall_view_dirty || !s->waterfall_tex || !s->waterfall_rgba || !s->waterfall_view_rgba)
        return;
    waterfall_compose_view(s);

    glBindTexture(GL_TEXTURE_2D, s->waterfall_tex);
    glTexSubImage2D(GL_TEXTURE_2D,
                    0,
                    0,
                    0,
                    s->waterfall_tex_width,
                    s->lines,
                    GL_BGRA,
                    GL_UNSIGNED_BYTE,
                    s->waterfall_view_rgba);
    s->waterfall_view_dirty = false;
}

static void free_scan_state(struct scan_state *s)
{
    if (!s)
        return;

    if (s->waterfall_tex)
        glDeleteTextures(1, &s->waterfall_tex);
    scan_stream_cleanup(s);

    fft_worker_stop(s);
    if (s->fft_cfg) {
        kiss_fft_free(s->fft_cfg);
        s->fft_cfg = NULL;
    }
    free(s->in_re);
    free(s->in_im);
    free(s->fft_job_re);
    free(s->fft_job_im);
    free(s->fft_in);
    free(s->fft_out);
    free(s->out_re);
    free(s->out_im);
    free(s->window);
    free(s->line_db);
    free(s->line_peak_db);
    free(s->line_peak_seen_s);
    free(s->line_avg_db);
    free(s->line_pow_accum);
    free(s->line_w_accum);
    free(s->plot_db);
    free(s->plot_avg);
    free(s->plot_peak);
    free(s->plot_points);
    free(s->waterfall_rgba);
    free(s->waterfall_view_rgba);
    free(s->waterfall_level);
    free(s->fastlock_sw);
}

static int build_plot_slice_from(const struct scan_state *s, const float *src,
                                 float *dst, int bin0, int bin1)
{
    int i;
    int bins = bin1 - bin0;

    if (bins <= 0)
        return 0;

    if (bins <= MAX_PLOT_POINTS) {
        for (i = 0; i < bins; i++)
            dst[i] = src[bin0 + i];
        return bins;
    }

    for (i = 0; i < MAX_PLOT_POINTS; i++) {
        int start = bin0 + (int)((int64_t)i * bins / MAX_PLOT_POINTS);
        int stop  = bin0 + (int)((int64_t)(i + 1) * bins / MAX_PLOT_POINTS);
        int j;
        float acc = 0.0f;
        int n = stop - start;
        if (n < 1)
            n = 1;
        for (j = start; j < stop; j++)
            acc += src[j];
        dst[i] = acc / (float)n;
    }

    return MAX_PLOT_POINTS;
}

static double choose_125_step(double span, int target_ticks)
{
    static const double mults[] = { 1.0, 2.0, 5.0, 10.0 };
    double raw;
    double decade;
    double norm;
    int i;

    if (span <= 0.0 || target_ticks <= 0)
        return 1.0;

    raw = span / (double)target_ticks;
    decade = pow(10.0, floor(log10(raw)));
    norm = raw / decade;

    for (i = 0; i < (int)(sizeof(mults) / sizeof(mults[0])); i++) {
        if (norm <= mults[i])
            return mults[i] * decade;
    }

    return 10.0 * decade;
}

static double choose_minor_step(double major_step)
{
    double decade;
    double norm;

    if (major_step <= 0.0)
        return 1.0;

    decade = pow(10.0, floor(log10(major_step)));
    norm = major_step / decade;
    if (norm >= 5.0)
        return decade;
    if (norm >= 2.0)
        return 0.5 * decade;
    return 0.2 * decade;
}

static int decimals_for_step(double step)
{
    double s = fabs(step);

    if (s >= 100.0)
        return 0;
    if (s >= 10.0)
        return 1;
    if (s >= 1.0)
        return 2;
    return 3;
}

static void format_freq_label(double hz, double step_hz, char *buf, size_t buflen)
{
    double abs_hz = fabs(hz);
    double scale;
    double scaled_step;
    int decimals;
    const char *unit;

    if (abs_hz >= 1e9) {
        scale = 1e9;
        unit = "G";
    } else if (abs_hz >= 1e6) {
        scale = 1e6;
        unit = "M";
    } else if (abs_hz >= 1e3) {
        scale = 1e3;
        unit = "k";
    } else {
        scale = 1.0;
        unit = "Hz";
    }

    scaled_step = step_hz / scale;
    decimals = decimals_for_step(scaled_step);
    snprintf(buf, buflen, "%.*f%s", decimals, hz / scale, unit);
}

static float clamp_float(float v, float v_min, float v_max)
{
    if (v < v_min)
        return v_min;
    if (v > v_max)
        return v_max;
    return v;
}

static ImU32 color_with_alpha(ImU32 color, int alpha)
{
    if (alpha < 0)
        alpha = 0;
    if (alpha > 255)
        alpha = 255;
    return (color & 0x00FFFFFFu) | ((ImU32)alpha << 24);
}

static ImU32 waterfall_draw_color_from_pixel(uint32_t px)
{
    return pack_rgba_u8((int)((px >> 16) & 0xff),
                        (int)((px >> 8) & 0xff),
                        (int)(px & 0xff));
}

static float waterfall_sample_level(const struct scan_state *s, int row, int col0, int col1)
{
    const uint8_t *line;
    int n;
    int samples;
    int i;
    unsigned int acc = 0;

    if (!s || !s->waterfall_level || s->waterfall_tex_width <= 0)
        return 0.0f;
    if (row < 0 || row >= s->waterfall_history_lines)
        return 0.0f;

    if (col0 < 0)
        col0 = 0;
    if (col1 > s->waterfall_tex_width)
        col1 = s->waterfall_tex_width;
    if (col0 >= s->waterfall_tex_width)
        col0 = s->waterfall_tex_width - 1;
    if (col1 <= col0)
        col1 = col0 + 1;

    line = s->waterfall_level + (size_t)row * (size_t)s->waterfall_tex_width;
    n = col1 - col0;
    samples = n;
    if (samples > 16)
        samples = 16;

    for (i = 0; i < samples; i++) {
        int idx;
        if (samples == n) {
            idx = col0 + i;
        } else {
            idx = col0 + (int)(((float)i + 0.5f) * (float)n / (float)samples);
            if (idx >= col1)
                idx = col1 - 1;
        }
        acc += line[idx];
    }

    return (float)acc / (255.0f * (float)samples);
}

static ImU32 waterfall_sample_color(const struct scan_state *s, int row, int col0, int col1)
{
    const uint32_t *line;
    int n;
    int samples;
    int i;
    unsigned int r_acc = 0;
    unsigned int g_acc = 0;
    unsigned int b_acc = 0;

    if (!s || !s->waterfall_rgba || s->waterfall_tex_width <= 0)
        return color_with_alpha(colormap_turbo_idx(0), 255);
    if (row < 0 || row >= s->waterfall_history_lines)
        return color_with_alpha(colormap_turbo_idx(0), 255);

    if (col0 < 0)
        col0 = 0;
    if (col1 > s->waterfall_tex_width)
        col1 = s->waterfall_tex_width;
    if (col0 >= s->waterfall_tex_width)
        col0 = s->waterfall_tex_width - 1;
    if (col1 <= col0)
        col1 = col0 + 1;

    line = s->waterfall_rgba + (size_t)row * (size_t)s->waterfall_tex_width;
    n = col1 - col0;
    samples = n;
    if (samples > 16)
        samples = 16;

    for (i = 0; i < samples; i++) {
        int idx;
        uint32_t px;
        if (samples == n) {
            idx = col0 + i;
        } else {
            idx = col0 + (int)(((float)i + 0.5f) * (float)n / (float)samples);
            if (idx >= col1)
                idx = col1 - 1;
        }
        px = waterfall_draw_color_from_pixel(line[idx]);
        r_acc += (px >> 0) & 0xff;
        g_acc += (px >> 8) & 0xff;
        b_acc += (px >> 16) & 0xff;
    }

    return color_with_alpha(pack_rgba_u8((int)(r_acc / (unsigned int)samples),
                                         (int)(g_acc / (unsigned int)samples),
                                         (int)(b_acc / (unsigned int)samples)),
                            255);
}

static int waterfall_visible_history_lines(const struct scan_state *s)
{
    int visible_lines;

    if (!s)
        return 0;

    visible_lines = s->lines;
    if (visible_lines < 1)
        visible_lines = 1;
    if (s->waterfall_history_lines > 0 && visible_lines > s->waterfall_history_lines)
        visible_lines = s->waterfall_history_lines;
    return visible_lines;
}

static void waterfall_3d_trace_age_span(const struct scan_state *s,
                                        int trace,
                                        int trace_count,
                                        int visible_lines,
                                        int *age0,
                                        int *age1)
{
    int trace_from_newest;
    int a0;
    int a1;

    if (trace_count < 1)
        trace_count = 1;
    if (visible_lines < 1)
        visible_lines = 1;

    trace_from_newest = trace_count - 1 - trace;
    if (trace_from_newest < 0)
        trace_from_newest = 0;
    if (trace_from_newest >= trace_count)
        trace_from_newest = trace_count - 1;

    a0 = s->waterfall_scroll + (int)((int64_t)trace_from_newest * visible_lines / trace_count);
    a1 = s->waterfall_scroll + (int)((int64_t)(trace_from_newest + 1) * visible_lines / trace_count);
    if (a1 <= a0)
        a1 = a0 + 1;

    *age0 = a0;
    *age1 = a1;
}

static float waterfall_sample_level_age_span(const struct scan_state *s,
                                             int age0,
                                             int age1,
                                             int col0,
                                             int col1)
{
    float acc = 0.0f;
    int samples = 0;
    int age;

    for (age = age0; age < age1; age++) {
        int row = waterfall_history_row_from_age(s, age);
        if (row < 0)
            continue;
        acc += waterfall_sample_level(s, row, col0, col1);
        samples++;
    }

    if (samples < 1)
        return 0.0f;
    return acc / (float)samples;
}

static ImU32 waterfall_sample_color_age_span(const struct scan_state *s,
                                             int age0,
                                             int age1,
                                             int col0,
                                             int col1)
{
    unsigned int r_acc = 0;
    unsigned int g_acc = 0;
    unsigned int b_acc = 0;
    int age_span;
    int age_samples;
    int samples = 0;
    int i;

    if (age1 <= age0)
        age1 = age0 + 1;

    age_span = age1 - age0;
    age_samples = age_span;
    if (age_samples > 8)
        age_samples = 8;

    for (i = 0; i < age_samples; i++) {
        int age = age0 + (int)(((int64_t)i * age_span + age_span / 2) / age_samples);
        int row;
        ImU32 col;

        if (age >= age1)
            age = age1 - 1;
        row = waterfall_history_row_from_age(s, age);
        if (row < 0)
            continue;

        col = waterfall_sample_color(s, row, col0, col1);
        r_acc += (col >> 0) & 0xff;
        g_acc += (col >> 8) & 0xff;
        b_acc += (col >> 16) & 0xff;
        samples++;
    }

    if (samples < 1)
        return color_with_alpha(colormap_turbo_idx(0), 255);

    return color_with_alpha(pack_rgba_u8((int)(r_acc / (unsigned int)samples),
                                         (int)(g_acc / (unsigned int)samples),
                                         (int)(b_acc / (unsigned int)samples)),
                            255);
}

static ImU32 waterfall_3d_surface_color(const struct scan_state *s,
                                        float v00,
                                        float v10,
                                        float v11,
                                        float v01)
{
    float v = 0.25f * (v00 + v10 + v11 + v01);

    return color_with_alpha(waterfall_draw_color_from_pixel(
                                colormap_apply(s->waterfall_palette,
                                               clamp_float(v, 0.0f, 1.0f))),
                            255);
}

struct waterfall_3d_projector {
    float cx;
    float cy;
    float scale;
    float yaw_c;
    float yaw_s;
    float pitch_s;
    float pitch_c;
    float amp_scale;
};

struct waterfall_3d_gl_vertex {
    float x;
    float y;
    float z;
    ImU32 col;
};

struct waterfall_3d_gl_callback_data {
    ImVec2 pmin;
    ImVec2 pmax;
    ImVec2 display_size;
    ImVec2 framebuffer_scale;
};

struct waterfall_3d_gl_state {
    GLuint program;
    GLuint vbo;
    bool initialized;
    bool failed;
};

static struct waterfall_3d_gl_vertex g_waterfall_3d_gl_vertices[MAX_WATERFALL_3D_GL_VERTICES];
static int g_waterfall_3d_gl_vertex_count;
static int g_waterfall_3d_gl_line_start;
static int g_waterfall_3d_gl_line_count;
static struct waterfall_3d_gl_state g_waterfall_3d_gl_state;

static void waterfall_3d_raw_point(const struct waterfall_3d_projector *pr,
                                   float freq_t,
                                   float depth_t,
                                   float amp,
                                   float *x_out,
                                   float *y_out)
{
    float x = freq_t * 2.0f - 1.0f;
    float z = (1.0f - depth_t) - 0.5f;
    float xr = x * pr->yaw_c - z * pr->yaw_s;
    float zr = x * pr->yaw_s + z * pr->yaw_c;

    *x_out = xr;
    *y_out = zr * pr->pitch_s - amp * pr->amp_scale;
}

static void waterfall_3d_project_point(const struct waterfall_3d_projector *pr,
                                       float freq_t,
                                       float depth_t,
                                       float amp,
                                       ImVec2 *out)
{
    float x, y;
    waterfall_3d_raw_point(pr, freq_t, depth_t, amp, &x, &y);
    out->x = pr->cx + x * pr->scale;
    out->y = pr->cy + y * pr->scale;
}

static float waterfall_3d_view_depth(const struct waterfall_3d_projector *pr,
                                     float freq_t,
                                     float depth_t,
                                     float amp)
{
    float x = freq_t * 2.0f - 1.0f;
    float z = (1.0f - depth_t) - 0.5f;
    float zr = x * pr->yaw_s + z * pr->yaw_c;
    float y = amp * pr->amp_scale;

    return zr * pr->pitch_c + y * pr->pitch_s;
}

static void waterfall_3d_projector_init(const struct scan_state *s,
                                        ImVec2 pmin,
                                        ImVec2 pmax,
                                        struct waterfall_3d_projector *pr)
{
    float yaw_rad;
    float pitch_rad;
    float raw_min_x = 1e30f, raw_max_x = -1e30f;
    float raw_min_y = 1e30f, raw_max_y = -1e30f;
    float plot_min_x = pmin.x + 42.0f;
    float plot_max_x = pmax.x - 16.0f;
    float plot_min_y = pmin.y + 8.0f;
    float plot_max_y = pmax.y - 24.0f;
    float avail_w;
    float avail_h;
    float raw_w;
    float raw_h;
    int fi, di, ai;

    yaw_rad = clamp_float(s->waterfall_3d_yaw, -80.0f, 80.0f) * (float)M_PI / 180.0f;
    pitch_rad = clamp_float(s->waterfall_3d_pitch, 15.0f, 75.0f) * (float)M_PI / 180.0f;
    pr->yaw_c = cosf(yaw_rad);
    pr->yaw_s = sinf(yaw_rad);
    pr->pitch_s = sinf(pitch_rad);
    pr->pitch_c = cosf(pitch_rad);
    pr->amp_scale = clamp_float(s->waterfall_3d_lift, 0.10f, 1.20f);

    for (fi = 0; fi < 2; fi++) {
        for (di = 0; di < 2; di++) {
            for (ai = 0; ai < 2; ai++) {
                float x, y;
                waterfall_3d_raw_point(pr, (float)fi, (float)di, (float)ai, &x, &y);
                if (x < raw_min_x) raw_min_x = x;
                if (x > raw_max_x) raw_max_x = x;
                if (y < raw_min_y) raw_min_y = y;
                if (y > raw_max_y) raw_max_y = y;
            }
        }
    }

    avail_w = plot_max_x - plot_min_x;
    avail_h = plot_max_y - plot_min_y;
    if (avail_w < 8.0f)
        avail_w = 8.0f;
    if (avail_h < 8.0f)
        avail_h = 8.0f;

    raw_w = raw_max_x - raw_min_x;
    raw_h = raw_max_y - raw_min_y;
    if (raw_w < 1e-6f)
        raw_w = 1.0f;
    if (raw_h < 1e-6f)
        raw_h = 1.0f;

    pr->scale = avail_w / raw_w;
    if (avail_h / raw_h < pr->scale)
        pr->scale = avail_h / raw_h;
    pr->scale *= clamp_float(s->waterfall_3d_zoom, 0.50f, 4.00f);
    pr->cx = 0.5f * (plot_min_x + plot_max_x) - 0.5f * (raw_min_x + raw_max_x) * pr->scale;
    pr->cy = 0.5f * (plot_min_y + plot_max_y) - 0.5f * (raw_min_y + raw_max_y) * pr->scale;
}

static float imvec2_tri_area2(ImVec2 a, ImVec2 b, ImVec2 c)
{
    return fabsf((b.x - a.x) * (c.y - a.y) - (b.y - a.y) * (c.x - a.x));
}

static void waterfall_3d_filter_surface_heights(float *dst,
                                                const float *src,
                                                const float *prev,
                                                int n,
                                                bool have_prev)
{
    int i;

    if (!dst || !src || n <= 0)
        return;

    /* Damp only the filled mesh geometry; colors and line overlays stay raw. */
    for (i = 0; i < n; i++) {
        float v = src[i];

        if (n >= 5) {
            int i0 = i - 2;
            int i1 = i - 1;
            int i3 = i + 1;
            int i4 = i + 2;

            if (i0 < 0) i0 = 0;
            if (i1 < 0) i1 = 0;
            if (i3 >= n) i3 = n - 1;
            if (i4 >= n) i4 = n - 1;

            v = 0.0625f * src[i0] + 0.2500f * src[i1] +
                0.3750f * v       + 0.2500f * src[i3] +
                0.0625f * src[i4];
        } else if (n >= 3) {
            float left = src[(i > 0) ? i - 1 : i];
            float right = src[(i + 1 < n) ? i + 1 : i];

            v = 0.25f * left + 0.50f * v + 0.25f * right;
        }

        if (have_prev && prev) {
            float lo = prev[i] - WATERFALL_3D_SURFACE_MAX_ROW_STEP;
            float hi = prev[i] + WATERFALL_3D_SURFACE_MAX_ROW_STEP;
            v = clamp_float(v, lo, hi);
        }

        dst[i] = clamp_float(v, 0.0f, 1.0f);
    }

    for (i = 1; i < n; i++)
        dst[i] = clamp_float(dst[i],
                             dst[i - 1] - WATERFALL_3D_SURFACE_MAX_X_STEP,
                             dst[i - 1] + WATERFALL_3D_SURFACE_MAX_X_STEP);
    for (i = n - 2; i >= 0; i--)
        dst[i] = clamp_float(dst[i],
                             dst[i + 1] - WATERFALL_3D_SURFACE_MAX_X_STEP,
                             dst[i + 1] + WATERFALL_3D_SURFACE_MAX_X_STEP);
}

static bool waterfall_3d_gl_compile_shader(GLuint shader, const char *src, const char *name)
{
    GLint ok = GL_FALSE;

    glShaderSource(shader, 1, &src, NULL);
    glCompileShader(shader);
    glGetShaderiv(shader, GL_COMPILE_STATUS, &ok);
    if (ok != GL_TRUE) {
        char log[1024];
        GLsizei len = 0;
        glGetShaderInfoLog(shader, sizeof(log), &len, log);
        fprintf(stderr, "3D waterfall %s shader compile failed: %.*s\n", name, (int)len, log);
        return false;
    }
    return true;
}

static bool waterfall_3d_gl_init(void)
{
    static const char *vs_src =
        "#version 130\n"
        "in vec3 Position;\n"
        "in vec4 Color;\n"
        "out vec4 FragColor;\n"
        "void main() {\n"
        "    FragColor = Color;\n"
        "    gl_Position = vec4(Position.xy, Position.z * 2.0 - 1.0, 1.0);\n"
        "}\n";
    static const char *fs_src =
        "#version 130\n"
        "in vec4 FragColor;\n"
        "out vec4 OutColor;\n"
        "void main() {\n"
        "    OutColor = FragColor;\n"
        "}\n";
    GLuint vs;
    GLuint fs;
    GLint ok = GL_FALSE;

    if (g_waterfall_3d_gl_state.initialized)
        return true;
    if (g_waterfall_3d_gl_state.failed)
        return false;

    vs = glCreateShader(GL_VERTEX_SHADER);
    fs = glCreateShader(GL_FRAGMENT_SHADER);
    g_waterfall_3d_gl_state.program = glCreateProgram();
    if (!vs || !fs || !g_waterfall_3d_gl_state.program)
        goto fail;

    if (!waterfall_3d_gl_compile_shader(vs, vs_src, "vertex") ||
        !waterfall_3d_gl_compile_shader(fs, fs_src, "fragment"))
        goto fail;

    glAttachShader(g_waterfall_3d_gl_state.program, vs);
    glAttachShader(g_waterfall_3d_gl_state.program, fs);
    glBindAttribLocation(g_waterfall_3d_gl_state.program, 0, "Position");
    glBindAttribLocation(g_waterfall_3d_gl_state.program, 1, "Color");
    glLinkProgram(g_waterfall_3d_gl_state.program);
    glGetProgramiv(g_waterfall_3d_gl_state.program, GL_LINK_STATUS, &ok);
    if (ok != GL_TRUE) {
        char log[1024];
        GLsizei len = 0;
        glGetProgramInfoLog(g_waterfall_3d_gl_state.program, sizeof(log), &len, log);
        fprintf(stderr, "3D waterfall shader link failed: %.*s\n", (int)len, log);
        goto fail;
    }

    glDeleteShader(vs);
    glDeleteShader(fs);
    glGenBuffers(1, &g_waterfall_3d_gl_state.vbo);
    if (!g_waterfall_3d_gl_state.vbo)
        goto fail;

    g_waterfall_3d_gl_state.initialized = true;
    return true;

fail:
    if (vs)
        glDeleteShader(vs);
    if (fs)
        glDeleteShader(fs);
    if (g_waterfall_3d_gl_state.program) {
        glDeleteProgram(g_waterfall_3d_gl_state.program);
        g_waterfall_3d_gl_state.program = 0;
    }
    g_waterfall_3d_gl_state.failed = true;
    return false;
}

static void waterfall_3d_gl_add_vertex(int *vertex_count,
                                       ImVec2 p,
                                       float depth,
                                       ImU32 col,
                                       float display_w,
                                       float display_h,
                                       float *depth_min,
                                       float *depth_max)
{
    struct waterfall_3d_gl_vertex *v;

    if (!vertex_count || *vertex_count >= MAX_WATERFALL_3D_GL_VERTICES ||
        display_w <= 1.0f || display_h <= 1.0f)
        return;

    v = &g_waterfall_3d_gl_vertices[(*vertex_count)++];
    v->x = 2.0f * p.x / display_w - 1.0f;
    v->y = 1.0f - 2.0f * p.y / display_h;
    v->z = depth;
    v->col = col;

    if (depth < *depth_min)
        *depth_min = depth;
    if (depth > *depth_max)
        *depth_max = depth;
}

static void waterfall_3d_gl_add_triangle(int *vertex_count,
                                         ImVec2 a,
                                         ImVec2 b,
                                         ImVec2 c,
                                         float da,
                                         float db,
                                         float dc,
                                         ImU32 col,
                                         float display_w,
                                         float display_h,
                                         float *depth_min,
                                         float *depth_max)
{
    if (imvec2_tri_area2(a, b, c) < 0.001f)
        return;

    waterfall_3d_gl_add_vertex(vertex_count, a, da, col, display_w, display_h, depth_min, depth_max);
    waterfall_3d_gl_add_vertex(vertex_count, b, db, col, display_w, display_h, depth_min, depth_max);
    waterfall_3d_gl_add_vertex(vertex_count, c, dc, col, display_w, display_h, depth_min, depth_max);
}

static void waterfall_3d_gl_add_line(int *vertex_count,
                                     ImVec2 a,
                                     ImVec2 b,
                                     float da,
                                     float db,
                                     ImU32 col,
                                     float display_w,
                                     float display_h,
                                     float *depth_min,
                                     float *depth_max)
{
    waterfall_3d_gl_add_vertex(vertex_count, a, da, col, display_w, display_h, depth_min, depth_max);
    waterfall_3d_gl_add_vertex(vertex_count, b, db, col, display_w, display_h, depth_min, depth_max);
}

static void waterfall_3d_gl_add_cell(int *vertex_count,
                                     ImVec2 p00,
                                     ImVec2 p10,
                                     ImVec2 p11,
                                     ImVec2 p01,
                                     float d00,
                                     float d10,
                                     float d11,
                                     float d01,
                                     ImU32 col,
                                     float display_w,
                                     float display_h,
                                     float *depth_min,
                                     float *depth_max)
{
    waterfall_3d_gl_add_triangle(vertex_count, p00, p10, p11, d00, d10, d11, col,
                                 display_w, display_h, depth_min, depth_max);
    waterfall_3d_gl_add_triangle(vertex_count, p00, p11, p01, d00, d11, d01, col,
                                 display_w, display_h, depth_min, depth_max);
}

static void waterfall_3d_gl_normalize_depth(int line_start,
                                            int line_count,
                                            float depth_min,
                                            float depth_max)
{
    float range = depth_max - depth_min;
    float inv_range;
    int i;

    if (range < 1e-6f)
        range = 1.0f;
    inv_range = 1.0f / range;

    for (i = 0; i < g_waterfall_3d_gl_vertex_count; i++) {
        float z = (g_waterfall_3d_gl_vertices[i].z - depth_min) * inv_range;
        if (i >= line_start && i < line_start + line_count)
            z -= 0.0008f;
        g_waterfall_3d_gl_vertices[i].z = clamp_float(z, 0.0f, 1.0f);
    }
}

static void waterfall_3d_gl_callback(const ImDrawList *parent_list, const ImDrawCmd *cmd)
{
    const struct waterfall_3d_gl_callback_data *cb =
        (const struct waterfall_3d_gl_callback_data *)cmd->UserCallbackData;
    int fb_w;
    int fb_h;
    int sx;
    int sy;
    int sw;
    int sh;

    (void)parent_list;

    if (!cb || g_waterfall_3d_gl_vertex_count <= 0 || !waterfall_3d_gl_init())
        return;

    fb_w = (int)(cb->display_size.x * cb->framebuffer_scale.x);
    fb_h = (int)(cb->display_size.y * cb->framebuffer_scale.y);
    if (fb_w <= 0 || fb_h <= 0)
        return;

    sx = (int)floorf(cb->pmin.x * cb->framebuffer_scale.x);
    sy = (int)floorf((cb->display_size.y - cb->pmax.y) * cb->framebuffer_scale.y);
    sw = (int)ceilf((cb->pmax.x - cb->pmin.x) * cb->framebuffer_scale.x);
    sh = (int)ceilf((cb->pmax.y - cb->pmin.y) * cb->framebuffer_scale.y);
    if (sw <= 0 || sh <= 0)
        return;

    glViewport(0, 0, fb_w, fb_h);
    glEnable(GL_SCISSOR_TEST);
    glScissor(sx, sy, sw, sh);
    glClearDepth(1.0);
    glClear(GL_DEPTH_BUFFER_BIT);
    glEnable(GL_DEPTH_TEST);
    glDepthFunc(GL_LEQUAL);
    glDepthMask(GL_TRUE);
    glDisable(GL_CULL_FACE);
    glDisable(GL_BLEND);
    glUseProgram(g_waterfall_3d_gl_state.program);
    glBindTexture(GL_TEXTURE_2D, 0);
    glBindBuffer(GL_ARRAY_BUFFER, g_waterfall_3d_gl_state.vbo);
    glBufferData(GL_ARRAY_BUFFER,
                 (GLsizeiptr)((size_t)g_waterfall_3d_gl_vertex_count * sizeof(g_waterfall_3d_gl_vertices[0])),
                 g_waterfall_3d_gl_vertices,
                 GL_STREAM_DRAW);
    glEnableVertexAttribArray(0);
    glEnableVertexAttribArray(1);
    glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE,
                          sizeof(g_waterfall_3d_gl_vertices[0]),
                          (const GLvoid *)offsetof(struct waterfall_3d_gl_vertex, x));
    glVertexAttribPointer(1, 4, GL_UNSIGNED_BYTE, GL_TRUE,
                          sizeof(g_waterfall_3d_gl_vertices[0]),
                          (const GLvoid *)offsetof(struct waterfall_3d_gl_vertex, col));
    if (g_waterfall_3d_gl_line_start > 0)
        glDrawArrays(GL_TRIANGLES, 0, g_waterfall_3d_gl_line_start);
    if (g_waterfall_3d_gl_line_count > 0) {
        glDepthMask(GL_FALSE);
        glLineWidth(1.1f);
        glDrawArrays(GL_LINES, g_waterfall_3d_gl_line_start, g_waterfall_3d_gl_line_count);
        glDepthMask(GL_TRUE);
    }
    glDisableVertexAttribArray(0);
    glDisableVertexAttribArray(1);
}

static void waterfall_3d_reset_view(struct scan_state *s)
{
    s->waterfall_3d_depth = DEFAULT_WATERFALL_3D_DEPTH;
    s->waterfall_3d_yaw = DEFAULT_WATERFALL_3D_YAW;
    s->waterfall_3d_pitch = DEFAULT_WATERFALL_3D_PITCH;
    s->waterfall_3d_lift = DEFAULT_WATERFALL_3D_LIFT;
    s->waterfall_3d_zoom = DEFAULT_WATERFALL_3D_ZOOM;
}

static const char *waterfall_3d_render_mode_name(int mode)
{
    switch (mode) {
    case WATERFALL_3D_RENDER_SOLID:
        return "Solid";
    case WATERFALL_3D_RENDER_SOLID_LINES:
        return "Solid+Lines";
    case WATERFALL_3D_RENDER_LINES:
    default:
        return "Lines";
    }
}

static void waterfall_3d_cycle_render_mode(struct scan_state *s, int dir)
{
    int mode;

    if (!s)
        return;

    mode = s->waterfall_3d_render_mode;
    if (mode < 0 || mode >= WATERFALL_3D_RENDER_COUNT)
        mode = DEFAULT_WATERFALL_3D_RENDER_MODE;
    mode = (mode + dir) % WATERFALL_3D_RENDER_COUNT;
    if (mode < 0)
        mode += WATERFALL_3D_RENDER_COUNT;
    s->waterfall_3d_render_mode = mode;
}

static void draw_waterfall_3d_hint(const struct scan_state *s, ImDrawList *dl, ImVec2 pmin, ImVec2 pmax)
{
    char hint[128];
    char short_hint[128];
    const char *hint_text;
    ImVec2 text_sz;
    ImVec2 pos;
    ImVec2 bg_min;
    ImVec2 bg_max;
    float pad = 5.0f;

    snprintf(hint, sizeof(hint), "Render: %s | 4: style | Drag: rotate | Wheel: zoom | Double-click: reset | 3: 2D/3D",
             waterfall_3d_render_mode_name(s->waterfall_3d_render_mode));
    snprintf(short_hint, sizeof(short_hint), "%s | 4 style | Drag rotate | Wheel zoom | 3 toggles",
             waterfall_3d_render_mode_name(s->waterfall_3d_render_mode));

    hint_text = hint;
    igCalcTextSize(&text_sz, hint_text, NULL, false, 0.0f);
    if (text_sz.x + 2.0f * pad + 16.0f > pmax.x - pmin.x)
        hint_text = short_hint;
    igCalcTextSize(&text_sz, hint_text, NULL, false, 0.0f);
    if (text_sz.x + 2.0f * pad + 16.0f > pmax.x - pmin.x ||
        text_sz.y + 2.0f * pad + 16.0f > pmax.y - pmin.y)
        return;

    pos = (ImVec2){pmin.x + 8.0f + pad, pmin.y + 8.0f + pad};
    bg_min = (ImVec2){pos.x - pad, pos.y - pad};
    bg_max = (ImVec2){pos.x + text_sz.x + pad, pos.y + text_sz.y + pad};
    ImDrawList_AddRectFilled(dl, bg_min, bg_max, 0xB0181B1Fu, 3.0f, 0);
    ImDrawList_AddRect(dl, bg_min, bg_max, 0x554A5560u, 3.0f, 0, 1.0f);
    ImDrawList_AddText_Vec2(dl, pos, 0xD8D8DEE9u, hint_text, NULL);
}

static void draw_waterfall_3d(struct scan_state *s,
                              const char *id,
                              float width,
                              float height,
                              int tex_col0,
                              int tex_col1,
                              double f0_hz,
                              double f1_hz)
{
    ImVec2 pmin, pmax;
    ImDrawList *dl;
    ImGuiIO *io;
    struct waterfall_3d_projector pr;
    ImVec2 front_l, front_r, back_l, back_r, axis_top;
    int depth_lines;
    int visible_lines;
    int valid_lines;
    int max_scroll;
    int max_depth_by_height;
    int col_span;
    int x_samples;
    int d;
    int g;
    int render_mode;
    bool draw_surface;
    bool draw_lines;
    ImVec2 prev_points[MAX_WATERFALL_3D_SAMPLES];
    float prev_depth[MAX_WATERFALL_3D_SAMPLES];
    float curr_depth[MAX_WATERFALL_3D_SAMPLES];
    float raw_height[MAX_WATERFALL_3D_SAMPLES];
    float geom_height[MAX_WATERFALL_3D_SAMPLES];
    float prev_geom_height[MAX_WATERFALL_3D_SAMPLES];
    bool prev_valid;
    int vertex_count;
    float depth_min;
    float depth_max;
    float display_w;
    float display_h;
    double freq_step;

    if (width <= 8.0f || height <= 8.0f)
        return;

    igInvisibleButton(id, (ImVec2){width, height}, 0);
    igGetItemRectMin(&pmin);
    igGetItemRectMax(&pmax);
    dl = igGetWindowDrawList();
    io = igGetIO();
    display_w = io->DisplaySize.x;
    display_h = io->DisplaySize.y;

    if (igIsItemActive() && igIsMouseDragging(ImGuiMouseButton_Left, 0.0f)) {
        s->waterfall_3d_yaw += io->MouseDelta.x * 0.35f;
        s->waterfall_3d_pitch -= io->MouseDelta.y * 0.25f;
        s->waterfall_3d_yaw = clamp_float(s->waterfall_3d_yaw, -80.0f, 80.0f);
        s->waterfall_3d_pitch = clamp_float(s->waterfall_3d_pitch, 15.0f, 75.0f);
    }
    if (igIsItemHovered(0) && fabsf(io->MouseWheel) > 0.0f) {
        s->waterfall_3d_zoom *= powf(1.12f, io->MouseWheel);
        s->waterfall_3d_zoom = clamp_float(s->waterfall_3d_zoom, 0.50f, 4.00f);
    }
    if (igIsItemHovered(0) && igIsMouseDoubleClicked_Nil(ImGuiMouseButton_Left))
        waterfall_3d_reset_view(s);

    ImDrawList_AddRectFilled(dl, pmin, pmax, 0xFF111315u, 2.0f, 0);
    ImDrawList_AddRect(dl, pmin, pmax, 0xFF3A3A3Au, 2.0f, 0, 1.0f);

    if (!s->waterfall_level || s->waterfall_history_lines <= 0 || s->waterfall_tex_width <= 1)
        return;

    if (tex_col0 < 0)
        tex_col0 = 0;
    if (tex_col1 > s->waterfall_tex_width)
        tex_col1 = s->waterfall_tex_width;
    if (tex_col1 <= tex_col0)
        tex_col1 = tex_col0 + 1;

    col_span = tex_col1 - tex_col0;
    depth_lines = s->waterfall_3d_depth;
    if (depth_lines < 8)
        depth_lines = 8;
    if (depth_lines > s->lines)
        depth_lines = s->lines;
    if (depth_lines > s->waterfall_history_lines)
        depth_lines = s->waterfall_history_lines;
    max_depth_by_height = (int)(height / 3.0f);
    if (max_depth_by_height < 8)
        max_depth_by_height = 8;
    if (max_depth_by_height > MAX_WATERFALL_3D_DEPTH)
        max_depth_by_height = MAX_WATERFALL_3D_DEPTH;
    if (depth_lines > max_depth_by_height)
        depth_lines = max_depth_by_height;

    visible_lines = waterfall_visible_history_lines(s);
    if (visible_lines < 2)
        return;
    valid_lines = s->waterfall_valid_lines;
    if (valid_lines < 0)
        valid_lines = 0;
    if (valid_lines > s->waterfall_history_lines)
        valid_lines = s->waterfall_history_lines;
    if (valid_lines < 1)
        return;
    if (depth_lines > visible_lines)
        depth_lines = visible_lines;
    max_scroll = valid_lines - visible_lines;
    if (max_scroll < 0)
        max_scroll = 0;
    if (s->waterfall_scroll < 0)
        s->waterfall_scroll = 0;
    if (s->waterfall_scroll > max_scroll)
        s->waterfall_scroll = max_scroll;

    x_samples = (int)(width / 4.0f);
    if (x_samples < 32)
        x_samples = 32;
    if (x_samples > MAX_WATERFALL_3D_SAMPLES)
        x_samples = MAX_WATERFALL_3D_SAMPLES;
    if (x_samples > col_span)
        x_samples = col_span;
    if (x_samples > MAX_PLOT_POINTS)
        x_samples = MAX_PLOT_POINTS;
    if (depth_lines < 2 || x_samples < 2)
        return;

    waterfall_3d_projector_init(s, pmin, pmax, &pr);
    waterfall_3d_project_point(&pr, 0.0f, 1.0f, 0.0f, &front_l);
    waterfall_3d_project_point(&pr, 1.0f, 1.0f, 0.0f, &front_r);
    waterfall_3d_project_point(&pr, 0.0f, 0.0f, 0.0f, &back_l);
    waterfall_3d_project_point(&pr, 1.0f, 0.0f, 0.0f, &back_r);
    waterfall_3d_project_point(&pr, 0.0f, 1.0f, 1.0f, &axis_top);

    ImDrawList_PushClipRect(dl, pmin, pmax, true);

    ImDrawList_AddLine(dl, back_l, back_r, 0x66343A40u, 1.0f);
    ImDrawList_AddLine(dl, back_l, front_l, 0x66343A40u, 1.0f);
    ImDrawList_AddLine(dl, back_r, front_r, 0x66343A40u, 1.0f);
    ImDrawList_AddLine(dl, front_l, front_r, 0x994D5660u, 1.2f);
    ImDrawList_AddLine(dl, front_l, axis_top, 0x775D6670u, 1.0f);

    for (g = 1; g < 5; g++) {
        float t = (float)g / 5.0f;
        ImVec2 b, f;
        waterfall_3d_project_point(&pr, t, 0.0f, 0.0f, &b);
        waterfall_3d_project_point(&pr, t, 1.0f, 0.0f, &f);
        ImDrawList_AddLine(dl, b, f, 0x44303840u, 0.8f);
    }
    for (g = 1; g < 4; g++) {
        float t = (float)g / 4.0f;
        ImVec2 l, r;
        waterfall_3d_project_point(&pr, 0.0f, t, 0.0f, &l);
        waterfall_3d_project_point(&pr, 1.0f, t, 0.0f, &r);
        ImDrawList_AddLine(dl, l, r, 0x44303840u, 0.8f);
    }

    render_mode = s->waterfall_3d_render_mode;
    if (render_mode < 0 || render_mode >= WATERFALL_3D_RENDER_COUNT)
        render_mode = DEFAULT_WATERFALL_3D_RENDER_MODE;
    draw_surface = (render_mode == WATERFALL_3D_RENDER_SOLID ||
                    render_mode == WATERFALL_3D_RENDER_SOLID_LINES);
    draw_lines = (render_mode == WATERFALL_3D_RENDER_LINES ||
                  render_mode == WATERFALL_3D_RENDER_SOLID_LINES);

    vertex_count = 0;
    depth_min = 1e30f;
    depth_max = -1e30f;
    g_waterfall_3d_gl_vertex_count = 0;
    g_waterfall_3d_gl_line_start = 0;
    g_waterfall_3d_gl_line_count = 0;
    if (draw_surface && display_w > 1.0f && display_h > 1.0f) {
        prev_valid = false;
        for (d = 0; d < depth_lines; d++) {
            int x;
            int age0;
            int age1;
            float depth_t = (float)d / (float)(depth_lines - 1);

            waterfall_3d_trace_age_span(s, d, depth_lines, visible_lines, &age0, &age1);
            if (age0 >= valid_lines) {
                prev_valid = false;
                continue;
            }
            if (age1 > valid_lines)
                age1 = valid_lines;
            if (age1 <= age0) {
                prev_valid = false;
                continue;
            }

            for (x = 0; x < x_samples; x++) {
                int c0 = tex_col0 + (int)((int64_t)x * col_span / x_samples);
                int c1 = tex_col0 + (int)((int64_t)(x + 1) * col_span / x_samples);

                raw_height[x] = waterfall_sample_level_age_span(s, age0, age1, c0, c1);
            }

            waterfall_3d_filter_surface_heights(geom_height, raw_height,
                                                prev_geom_height, x_samples,
                                                prev_valid);

            for (x = 0; x < x_samples; x++) {
                float freq_t = (x_samples > 1) ? (float)x / (float)(x_samples - 1) : 0.0f;
                float v = geom_height[x];

                curr_depth[x] = waterfall_3d_view_depth(&pr, freq_t, depth_t, v);
                waterfall_3d_project_point(&pr, freq_t, depth_t, v, &s->plot_points[x]);
            }

            if (prev_valid) {
                for (x = 0; x < x_samples - 1; x++) {
                    ImU32 col = waterfall_3d_surface_color(s,
                                                            prev_geom_height[x],
                                                            prev_geom_height[x + 1],
                                                            geom_height[x + 1],
                                                            geom_height[x]);

                    if (vertex_count >= MAX_WATERFALL_3D_GL_VERTICES)
                        break;

                    waterfall_3d_gl_add_cell(&vertex_count,
                                             prev_points[x],
                                             prev_points[x + 1],
                                             s->plot_points[x + 1],
                                             s->plot_points[x],
                                             prev_depth[x],
                                             prev_depth[x + 1],
                                             curr_depth[x + 1],
                                             curr_depth[x],
                                             color_with_alpha(col, 255),
                                             display_w,
                                             display_h,
                                             &depth_min,
                                             &depth_max);
                }
            }

            memcpy(prev_points, s->plot_points, (size_t)x_samples * sizeof(ImVec2));
            memcpy(prev_depth, curr_depth, (size_t)x_samples * sizeof(float));
            memcpy(prev_geom_height, geom_height, (size_t)x_samples * sizeof(float));
            prev_valid = true;
        }

        if (render_mode == WATERFALL_3D_RENDER_SOLID_LINES) {
            g_waterfall_3d_gl_line_start = vertex_count;
            for (d = 0; d < depth_lines; d++) {
                int x;
                int age0;
                int age1;
                float depth_t = (float)d / (float)(depth_lines - 1);

                waterfall_3d_trace_age_span(s, d, depth_lines, visible_lines, &age0, &age1);
                if (age0 >= valid_lines)
                    continue;
                if (age1 > valid_lines)
                    age1 = valid_lines;
                if (age1 <= age0)
                    continue;

                for (x = 0; x < x_samples; x++) {
                    int c0 = tex_col0 + (int)((int64_t)x * col_span / x_samples);
                    int c1 = tex_col0 + (int)((int64_t)(x + 1) * col_span / x_samples);
                    float freq_t = (x_samples > 1) ? (float)x / (float)(x_samples - 1) : 0.0f;
                    float v = waterfall_sample_level_age_span(s, age0, age1, c0, c1);

                    curr_depth[x] = waterfall_3d_view_depth(&pr, freq_t, depth_t, v);
                    waterfall_3d_project_point(&pr, freq_t, depth_t, v, &s->plot_points[x]);
                }

                for (x = 0; x < x_samples - 1; x++) {
                    int c0 = tex_col0 + (int)((int64_t)x * col_span / x_samples);
                    int c1 = tex_col0 + (int)((int64_t)(x + 2) * col_span / x_samples);
                    ImU32 col = waterfall_sample_color_age_span(s, age0, age1, c0, c1);

                    if (vertex_count >= MAX_WATERFALL_3D_GL_VERTICES)
                        break;

                    waterfall_3d_gl_add_line(&vertex_count,
                                             s->plot_points[x],
                                             s->plot_points[x + 1],
                                             curr_depth[x],
                                             curr_depth[x + 1],
                                             color_with_alpha(col, 255),
                                             display_w,
                                             display_h,
                                             &depth_min,
                                             &depth_max);
                }
            }
            g_waterfall_3d_gl_line_count = vertex_count - g_waterfall_3d_gl_line_start;
        } else {
            g_waterfall_3d_gl_line_start = vertex_count;
            g_waterfall_3d_gl_line_count = 0;
        }

        if (vertex_count > 0 && waterfall_3d_gl_init()) {
            struct waterfall_3d_gl_callback_data cb;

            g_waterfall_3d_gl_vertex_count = vertex_count;
            waterfall_3d_gl_normalize_depth(g_waterfall_3d_gl_line_start,
                                            g_waterfall_3d_gl_line_count,
                                            depth_min,
                                            depth_max);
            cb.pmin = pmin;
            cb.pmax = pmax;
            cb.display_size = io->DisplaySize;
            cb.framebuffer_scale = io->DisplayFramebufferScale;
            ImDrawList_AddCallback(dl, waterfall_3d_gl_callback, &cb, sizeof(cb));
            ImDrawList_AddCallback(dl, ImDrawCallback_ResetRenderState, NULL, 0);
        } else {
            draw_lines = true;
            draw_surface = false;
        }
    }

    if (draw_lines && !draw_surface) {
        for (d = 0; d < depth_lines; d++) {
            int x;
            int age0;
            int age1;
            float depth_t = (float)d / (float)(depth_lines - 1);

            waterfall_3d_trace_age_span(s, d, depth_lines, visible_lines, &age0, &age1);
            if (age0 >= valid_lines)
                continue;
            if (age1 > valid_lines)
                age1 = valid_lines;
            if (age1 <= age0)
                continue;

            for (x = 0; x < x_samples; x++) {
                int c0 = tex_col0 + (int)((int64_t)x * col_span / x_samples);
                int c1 = tex_col0 + (int)((int64_t)(x + 1) * col_span / x_samples);
                float freq_t = (x_samples > 1) ? (float)x / (float)(x_samples - 1) : 0.0f;
                float v = waterfall_sample_level_age_span(s, age0, age1, c0, c1);

                s->plot_db[x] = v;
                waterfall_3d_project_point(&pr, freq_t, depth_t, v, &s->plot_points[x]);
            }

            for (x = 0; x < x_samples - 1; x++) {
                int c0 = tex_col0 + (int)((int64_t)x * col_span / x_samples);
                int c1 = tex_col0 + (int)((int64_t)(x + 2) * col_span / x_samples);
                ImU32 col = waterfall_sample_color_age_span(s, age0, age1, c0, c1);
                float thickness = 0.75f + 0.55f * depth_t;
                ImDrawList_AddLine(dl, s->plot_points[x], s->plot_points[x + 1], col, thickness);
            }
        }
    }

    freq_step = choose_125_step(f1_hz - f0_hz, 4);
    for (g = 0; g <= 4; g += 2) {
        char txt[32];
        float t = (float)g / 4.0f;
        double hz = f0_hz + (f1_hz - f0_hz) * (double)t;
        ImVec2 label_pos;
        waterfall_3d_project_point(&pr, t, 1.0f, 0.0f, &label_pos);
        format_freq_label(hz, freq_step, txt, sizeof(txt));
        if (g == 4)
            label_pos.x -= 46.0f;
        ImDrawList_AddText_Vec2(dl, (ImVec2){label_pos.x + 2.0f, label_pos.y + 4.0f},
                                0xB8D8DEE9u, txt, NULL);
    }
    {
        char txt[32];
        snprintf(txt, sizeof(txt), "%.0f dB", s->db_max);
        ImDrawList_AddText_Vec2(dl, (ImVec2){axis_top.x + 4.0f, axis_top.y - 8.0f},
                                0xA8D8DEE9u, txt, NULL);
        snprintf(txt, sizeof(txt), "%.0f", s->db_min);
        ImDrawList_AddText_Vec2(dl, (ImVec2){front_l.x + 4.0f, front_l.y - 14.0f},
                                0x88D8DEE9u, txt, NULL);
    }

    ImDrawList_AddRect(dl, pmin, pmax, 0xFF3A3A3Au, 2.0f, 0, 1.0f);
    draw_waterfall_3d_hint(s, dl, pmin, pmax);

    ImDrawList_PopClipRect(dl);
}

static void draw_spectrum_with_grid(struct scan_state *s,
                                    const char *id,
                                    float width,
                                    float height,
                                    int plot_count,
                                    const float *plot_main,
                                    const float *plot_avg,
                                    const float *plot_peak,
                                    bool show_avg,
                                    bool show_peak,
                                    bool show_peak_marker,
                                    int peak_marker_count,
                                    int row_idx,
                                    bool marker_a_enable,
                                    bool marker_b_enable,
                                    double marker_a_hz,
                                    double marker_b_hz,
                                    double f0_hz,
                                    double f1_hz)
{
    int i;
    float y_min = s->db_min;
    float y_max = s->db_max;
    ImVec2 pmin, pmax;
    ImDrawList *dl;
    ImU32 col_bg = 0xFF131415u;
    ImU32 col_border = 0xFF3A3A3Au;
    ImU32 col_grid_v = 0xFF4A4A4Au;
    ImU32 col_grid_v_minor = 0xFF313131u;
    ImU32 col_grid_h = 0xFF2A2A2Au;
    ImU32 col_grid_h_minor = 0xFF232323u;
    ImU32 col_trace = 0xFF66D9FFu;
    ImU32 col_avg = 0xFF63E2A7u;
    ImU32 col_peak = 0xFFFFD166u;
    ImU32 col_marker_peak = 0xFFFFA500u;
    ImU32 col_marker_a = 0xFF8AC926u;
    ImU32 col_marker_b = 0xFFFF595Eu;
    ImU32 col_text = 0xFFAFAFAFu;
    ImU32 col_band_text = 0xFFF5F7FAu;
    ImU32 col_band_text_shadow = 0xCC000000u;
    float band_label_font_size = 11.0f;
    int b;
    double freq_major_step;
    double freq_minor_step;
    double freq_tick;
    double db_major_step;
    double db_minor_step;
    double db_tick;

    if (plot_count <= 1 || width <= 4.0f || height <= 4.0f)
        return;

    igInvisibleButton(id, (ImVec2){width, height}, 0);
    igGetItemRectMin(&pmin);
    igGetItemRectMax(&pmax);
    dl = igGetWindowDrawList();

    ImDrawList_AddRectFilled(dl, pmin, pmax, col_bg, 2.0f, 0);
    ImDrawList_AddRect(dl, pmin, pmax, col_border, 2.0f, 0, 1.0f);

    if (s->spectrum_show_bands && f1_hz > f0_hz) {
        for (b = 0; b < (int)(sizeof(k_spectrum_bands) / sizeof(k_spectrum_bands[0])); b++) {
            double bf0 = k_spectrum_bands[b].f0_hz;
            double bf1 = k_spectrum_bands[b].f1_hz;
            if (bf1 < bf0) {
                double t = bf0;
                bf0 = bf1;
                bf1 = t;
            }
            double ov0 = bf0 > f0_hz ? bf0 : f0_hz;
            double ov1 = bf1 < f1_hz ? bf1 : f1_hz;
            if (ov1 < ov0)
                continue;

            if (bf0 == bf1) {
                float x = pmin.x + (float)((bf0 - f0_hz) / (f1_hz - f0_hz + 1e-12)) * (pmax.x - pmin.x);
                ImDrawList_AddLine(dl, (ImVec2){x, pmin.y}, (ImVec2){x, pmax.y},
                                   0x66FFE08Au, 1.2f);
                if (x > pmin.x + 6.0f && x < pmax.x - 60.0f) {
                    ImVec2 txt_sz;
                    float chip_w;
                    float chip_x;
                    ImVec2 c0;
                    igCalcTextSize(&txt_sz, k_spectrum_bands[b].name, NULL, false, 0.0f);
                    chip_w = txt_sz.x + 8.0f;
                    chip_x = x - 0.5f * chip_w;
                    if (chip_x < pmin.x + 2.0f)
                        chip_x = pmin.x + 2.0f;
                    if (chip_x + chip_w > pmax.x - 2.0f)
                        chip_x = pmax.x - chip_w - 2.0f;
                    c0 = (ImVec2){ chip_x, pmin.y + 4.0f };
                    ImDrawList_AddText_FontPtr(dl, NULL, band_label_font_size,
                                               (ImVec2){c0.x + 4.0f + 1.0f, c0.y + 2.0f + 1.0f},
                                               col_band_text_shadow, k_spectrum_bands[b].name, NULL, 0.0f, NULL);
                    ImDrawList_AddText_FontPtr(dl, NULL, band_label_font_size,
                                               (ImVec2){c0.x + 4.0f, c0.y + 2.0f},
                                               col_band_text, k_spectrum_bands[b].name, NULL, 0.0f, NULL);
                }
            } else {
                float x0 = pmin.x + (float)((ov0 - f0_hz) / (f1_hz - f0_hz + 1e-12)) * (pmax.x - pmin.x);
                float x1 = pmin.x + (float)((ov1 - f0_hz) / (f1_hz - f0_hz + 1e-12)) * (pmax.x - pmin.x);
                float w = x1 - x0;
                if (w < 1.0f)
                    continue;
                ImDrawList_AddRectFilled(dl, (ImVec2){x0, pmin.y}, (ImVec2){x1, pmax.y},
                                         k_spectrum_bands[b].color, 0.0f, 0);
                ImDrawList_AddLine(dl, (ImVec2){x0, pmin.y}, (ImVec2){x0, pmax.y}, 0x55FFFFFFu, 1.0f);
                ImDrawList_AddLine(dl, (ImVec2){x1, pmin.y}, (ImVec2){x1, pmax.y}, 0x55FFFFFFu, 1.0f);
                if (w > 36.0f) {
                    ImVec2 txt_sz;
                    float chip_w = txt_sz.x + 8.0f;
                    float chip_x;
                    ImVec2 c0;
                    igCalcTextSize(&txt_sz, k_spectrum_bands[b].name, NULL, false, 0.0f);
                    chip_w = txt_sz.x + 8.0f;
                    chip_x = 0.5f * (x0 + x1) - 0.5f * chip_w;
                    if (chip_x < x0 + 2.0f)
                        chip_x = x0 + 2.0f;
                    if (chip_x + chip_w > x1 - 2.0f)
                        chip_x = x1 - chip_w - 2.0f;
                    c0 = (ImVec2){chip_x, pmin.y + 4.0f};
                    ImDrawList_AddText_FontPtr(dl, NULL, band_label_font_size,
                                               (ImVec2){c0.x + 4.0f + 1.0f, c0.y + 2.0f + 1.0f},
                                               col_band_text_shadow, k_spectrum_bands[b].name, NULL, 0.0f, NULL);
                    ImDrawList_AddText_FontPtr(dl, NULL, band_label_font_size,
                                               (ImVec2){c0.x + 4.0f, c0.y + 2.0f},
                                               col_band_text, k_spectrum_bands[b].name, NULL, 0.0f, NULL);
                }
            }
        }
    }

    freq_major_step = choose_125_step(f1_hz - f0_hz, (int)(width / 110.0f));
    freq_minor_step = choose_minor_step(freq_major_step);
    for (freq_tick = floor(f0_hz / freq_minor_step) * freq_minor_step;
         freq_tick <= f1_hz + 0.5 * freq_minor_step;
         freq_tick += freq_minor_step) {
        float x;
        bool is_major;
        double major_pos;

        if (freq_tick < f0_hz - 0.5 * freq_minor_step)
            continue;
        x = pmin.x + (float)((freq_tick - f0_hz) / (f1_hz - f0_hz + 1e-12)) * (pmax.x - pmin.x);
        if (x < pmin.x - 1.0f || x > pmax.x + 1.0f)
            continue;
        major_pos = freq_tick / freq_major_step;
        is_major = fabs(major_pos - round(major_pos)) < 1e-6;
        ImDrawList_AddLine(dl, (ImVec2){x, pmin.y}, (ImVec2){x, pmax.y},
                           is_major ? col_grid_v : col_grid_v_minor,
                           is_major ? 1.2f : 0.8f);
    }

    db_major_step = 10.0;
    if ((y_max - y_min) <= 35.0f)
        db_major_step = 5.0;
    db_minor_step = db_major_step / 2.0;
    for (db_tick = floor(y_min / db_minor_step) * db_minor_step;
         db_tick <= y_max + 0.5 * db_minor_step;
         db_tick += db_minor_step) {
        float y;
        bool is_major;
        double major_pos;

        if (db_tick < y_min - 0.5 * db_minor_step)
            continue;
        y = pmax.y - (float)((db_tick - y_min) / (y_max - y_min + 1e-6f)) * (pmax.y - pmin.y);
        if (y < pmin.y - 1.0f || y > pmax.y + 1.0f)
            continue;
        major_pos = db_tick / db_major_step;
        is_major = fabs(major_pos - round(major_pos)) < 1e-6;
        ImDrawList_AddLine(dl, (ImVec2){pmin.x, y}, (ImVec2){pmax.x, y},
                           is_major ? col_grid_h : col_grid_h_minor,
                           is_major ? 1.0f : 0.8f);
    }

    for (i = 0; i < plot_count; i++) {
        float t = (float)i / (float)(plot_count - 1);
        float x = pmin.x + t * (pmax.x - pmin.x);
        float yn = (plot_main[i] - y_min) / (y_max - y_min + 1e-6f);
        float y = pmax.y - yn * (pmax.y - pmin.y);
        if (y < pmin.y) y = pmin.y;
        if (y > pmax.y) y = pmax.y;
        s->plot_points[i] = (ImVec2){x, y};
    }
    ImDrawList_AddPolyline(dl, s->plot_points, plot_count, col_trace, 0, 1.6f);

    if (show_avg && plot_avg) {
        for (i = 0; i < plot_count; i++) {
            float t = (float)i / (float)(plot_count - 1);
            float x = pmin.x + t * (pmax.x - pmin.x);
            float yn = (plot_avg[i] - y_min) / (y_max - y_min + 1e-6f);
            float y = pmax.y - yn * (pmax.y - pmin.y);
            if (y < pmin.y) y = pmin.y;
            if (y > pmax.y) y = pmax.y;
            s->plot_points[i] = (ImVec2){x, y};
        }
        ImDrawList_AddPolyline(dl, s->plot_points, plot_count, col_avg, 0, 1.2f);
    }

    if (show_peak && plot_peak) {
        for (i = 0; i < plot_count; i++) {
            float t = (float)i / (float)(plot_count - 1);
            float x = pmin.x + t * (pmax.x - pmin.x);
            float yn = (plot_peak[i] - y_min) / (y_max - y_min + 1e-6f);
            float y = pmax.y - yn * (pmax.y - pmin.y);
            if (y < pmin.y) y = pmin.y;
            if (y > pmax.y) y = pmax.y;
            s->plot_points[i] = (ImVec2){x, y};
        }
        ImDrawList_AddPolyline(dl, s->plot_points, plot_count, col_peak, 0, 1.1f);
    }

    if (show_peak_marker && plot_count > 2) {
        int top_idx[MAX_PEAK_MARKERS];
        float top_val[MAX_PEAK_MARKERS];
        bool top_used[MAX_PEAK_MARKERS];
        int picked = 0;
        int pm = peak_marker_count;
        int min_sep;
        int lock_bins;
        int assign_sep;
        int edge_guard;
        bool row_ok = (row_idx >= 0 && row_idx < MAX_DISPLAY_ROWS);
        if (pm < 1)
            pm = 1;
        if (pm > MAX_PEAK_MARKERS)
            pm = MAX_PEAK_MARKERS;
        for (i = 0; i < pm; i++) {
            top_idx[i] = -1;
            top_val[i] = -1e30f;
        }
        min_sep = plot_count / 40;
        if (min_sep < 2)
            min_sep = 2;
        lock_bins = plot_count / 35;
        if (lock_bins < 3)
            lock_bins = 3;
        assign_sep = min_sep;
        if (assign_sep < 3)
            assign_sep = 3;
        edge_guard = plot_count / 160;
        if (edge_guard < 2)
            edge_guard = 2;
        if (edge_guard > 16)
            edge_guard = 16;
        if (plot_count < 2 * edge_guard + 3)
            edge_guard = 1;

        for (i = edge_guard; i < plot_count - edge_guard; i++) {
            int j, k;
            bool is_local_max = (plot_main[i] >= plot_main[i - 1] && plot_main[i] >= plot_main[i + 1]);
            if (!is_local_max)
                continue;
            for (j = 0; j < picked; j++) {
                if (abs(i - top_idx[j]) < min_sep && plot_main[i] <= top_val[j]) {
                    is_local_max = false;
                    break;
                }
            }
            if (!is_local_max)
                continue;
            for (j = 0; j < pm; j++) {
                if (plot_main[i] > top_val[j]) {
                    for (k = pm - 1; k > j; k--) {
                        top_val[k] = top_val[k - 1];
                        top_idx[k] = top_idx[k - 1];
                    }
                    top_val[j] = plot_main[i];
                    top_idx[j] = i;
                    if (picked < pm)
                        picked++;
                    break;
                }
            }
        }

        for (i = 0; i < pm; i++)
            top_used[i] = false;

        for (i = 0; i < pm; i++) {
            double freq;
            char txt[48];
            float tx;
            float x;
            int idx = (i < picked) ? top_idx[i] : -1;
            float idx_f = (float)idx;

            if (picked == 0) {
                if (row_ok) {
                    s->marker_track_pos[row_idx][i] = -1.0f;
                    s->marker_track_val[row_idx][i] = -1e30f;
                    s->marker_track_miss[row_idx][i] = 255;
                }
                continue;
            }

            if (row_ok) {
                float prev_pos = s->marker_track_pos[row_idx][i];
                float prev_val = s->marker_track_val[row_idx][i];
                uint8_t miss = s->marker_track_miss[row_idx][i];
                bool have_prev = (prev_pos >= (float)edge_guard &&
                                  prev_pos <= (float)(plot_count - edge_guard - 1) &&
                                  miss < 255);
                int j, near_j = -1, best_j = -1;
                float near_val = -1e30f;
                float best_val = -1e30f;
                bool too_close = false;

                if (have_prev) {
                    for (j = 0; j < picked; j++) {
                        if (top_used[j])
                            continue;
                        if (fabsf((float)top_idx[j] - prev_pos) <= (float)lock_bins &&
                            top_val[j] > near_val) {
                            near_val = top_val[j];
                            near_j = j;
                        }
                    }
                }
                for (j = 0; j < picked; j++) {
                    if (top_used[j])
                        continue;
                    if (top_val[j] > best_val) {
                        best_val = top_val[j];
                        best_j = j;
                    }
                }

                if (near_j >= 0) {
                    float alpha = 0.30f;
                    idx_f = prev_pos + alpha * ((float)top_idx[near_j] - prev_pos);
                    prev_val = 0.80f * prev_val + 0.20f * top_val[near_j];
                    miss = 0;
                    top_used[near_j] = true;
                } else if (best_j >= 0 && (!have_prev || top_val[best_j] > prev_val + 4.0f)) {
                    idx_f = (float)top_idx[best_j];
                    prev_val = top_val[best_j];
                    miss = 0;
                    top_used[best_j] = true;
                } else if (have_prev) {
                    idx_f = prev_pos;
                    if (miss < 255)
                        miss++;
                    if (miss > 15) {
                        idx_f = -1.0f;
                        prev_val = -1e30f;
                        miss = 255;
                    }
                } else {
                    idx_f = -1.0f;
                    prev_val = -1e30f;
                    miss = 255;
                }

                /* Keep markers spread: avoid ending up at almost identical bins. */
                if (idx_f >= 0.0f) {
                    for (j = 0; j < i; j++) {
                        float other = s->marker_track_pos[row_idx][j];
                        if (other >= 0.0f && fabsf(other - idx_f) < (float)assign_sep) {
                            too_close = true;
                            break;
                        }
                    }
                    if (too_close) {
                        int alt_j = -1;
                        float alt_val = -1e30f;
                        for (j = 0; j < picked; j++) {
                            bool clash = false;
                            int k;
                            if (top_used[j])
                                continue;
                            for (k = 0; k < i; k++) {
                                float other = s->marker_track_pos[row_idx][k];
                                if (other >= 0.0f &&
                                    fabsf(other - (float)top_idx[j]) < (float)assign_sep) {
                                    clash = true;
                                    break;
                                }
                            }
                            if (!clash && top_val[j] > alt_val) {
                                alt_val = top_val[j];
                                alt_j = j;
                            }
                        }
                        if (alt_j >= 0) {
                            idx_f = (float)top_idx[alt_j];
                            prev_val = top_val[alt_j];
                            miss = 0;
                            top_used[alt_j] = true;
                        }
                    }
                }

                s->marker_track_pos[row_idx][i] = idx_f;
                s->marker_track_val[row_idx][i] = prev_val;
                s->marker_track_miss[row_idx][i] = miss;
            }

            if (idx_f < 0.0f)
                continue;
            if (idx_f > (float)(plot_count - 1))
                idx_f = (float)(plot_count - 1);
            if (idx_f < 0.0f)
                idx_f = 0.0f;
            if (idx_f < (float)edge_guard || idx_f > (float)(plot_count - edge_guard - 1))
                continue;

            x = pmin.x + (pmax.x - pmin.x) * idx_f / (float)(plot_count - 1);
            ImDrawList_AddLine(dl, (ImVec2){x, pmin.y}, (ImVec2){x, pmax.y}, col_marker_peak, 1.1f);
            freq = f0_hz + (f1_hz - f0_hz) * (double)idx_f / (double)(plot_count - 1);
            format_freq_label(freq, freq_major_step, txt, sizeof(txt));
            tx = x + 3.0f;
            if (tx > pmax.x - 54.0f)
                tx = pmax.x - 54.0f;
            ImDrawList_AddText_Vec2(dl, (ImVec2){tx, pmin.y + 2.0f + i * 11.0f}, col_marker_peak, txt, NULL);
        }
    }

    if (marker_a_enable && marker_a_hz >= f0_hz && marker_a_hz <= f1_hz) {
        float xa = pmin.x + (float)((marker_a_hz - f0_hz) / (f1_hz - f0_hz + 1e-12)) * (pmax.x - pmin.x);
        ImDrawList_AddLine(dl, (ImVec2){xa, pmin.y}, (ImVec2){xa, pmax.y}, col_marker_a, 1.2f);
    }
    if (marker_b_enable && marker_b_hz >= f0_hz && marker_b_hz <= f1_hz) {
        float xb = pmin.x + (float)((marker_b_hz - f0_hz) / (f1_hz - f0_hz + 1e-12)) * (pmax.x - pmin.x);
        ImDrawList_AddLine(dl, (ImVec2){xb, pmin.y}, (ImVec2){xb, pmax.y}, col_marker_b, 1.2f);
    }

    for (freq_tick = ceil(f0_hz / freq_major_step) * freq_major_step;
         freq_tick <= f1_hz + 0.5 * freq_major_step;
         freq_tick += freq_major_step) {
        char txt[32];
        float x = pmin.x + (float)((freq_tick - f0_hz) / (f1_hz - f0_hz + 1e-12)) * (pmax.x - pmin.x);
        format_freq_label(freq_tick, freq_major_step, txt, sizeof(txt));
        ImDrawList_AddText_Vec2(dl, (ImVec2){x + 2.0f, pmax.y - 16.0f}, col_text, txt, NULL);
    }

}

static bool scan_line(struct scan_state *s)
{
    double fs = (double)s->sample_rate_hz;
    double start = (double)s->scan_start_hz;
    double t_line0, t_line1, t_wf0, t_wf1;
    double t_tune_s = 0.0, t_capture_s = 0.0, t_fft_s = 0.0;
    double t_tune_lo_s = 0.0, t_tune_settle_s = 0.0, t_tune_discard_s = 0.0;
    double dt;
    int retunes_this_line = 0;
    int fastlock_recall_this_line = 0;
    int fastlock_load_this_line = 0;
    int fastlock_store_this_line = 0;
    int fastlock_cold_tune_this_line = 0;
    int seg;

    if (!s->line_pow_accum || !s->line_w_accum || !s->line_db || !s->window ||
        !s->fft_job_re || !s->fft_job_im || !s->fft_in || !s->fft_out ||
        !s->out_re || !s->out_im) {
        fprintf(stderr, "Scan buffers are not initialized.\n");
        return false;
    }

    memset(s->line_pow_accum, 0, (size_t)s->waterfall_width * sizeof(float));
    memset(s->line_w_accum, 0, (size_t)s->waterfall_width * sizeof(float));

    t_line0 = now_s();
    for (seg = 0; seg < s->segments; seg++) {
        double seg_start = start + (double)seg * s->step_hz;
        int64_t center_hz = (int64_t)(seg_start + fs * 0.5);
        int64_t next_center_hz = center_hz;
        if (seg > 0) {
            if (!fft_wait_and_account(s, &t_fft_s))
                return false;
        }
        if (!scan_segment(s, center_hz, seg, &t_tune_s, &t_tune_lo_s, &t_tune_settle_s,
                          &t_tune_discard_s, &retunes_this_line,
                          &fastlock_recall_this_line, &fastlock_load_this_line,
                          &fastlock_store_this_line, &fastlock_cold_tune_this_line,
                          &t_capture_s, &t_fft_s))
            return false;
        if (!fft_submit_segment(s, seg))
            return false;

        if (seg + 1 < s->segments) {
            double next_seg_start = start + (double)(seg + 1) * s->step_hz;
            next_center_hz = (int64_t)(next_seg_start + fs * 0.5);
            if (!fastlock_prefetch_freq(s, next_center_hz, &t_tune_lo_s, &fastlock_load_this_line))
                return false;
        }
    }
    if (s->segments > 0) {
        if (!fft_wait_and_account(s, &t_fft_s))
            return false;
    }

    for (seg = 0; seg < s->waterfall_width; seg++) {
        float w = s->line_w_accum[seg];
        if (w > 1e-12f)
            s->line_db[seg] = 10.0f * log10f(s->line_pow_accum[seg] / w + 1e-20f);
        else
            s->line_db[seg] = s->db_min;
    }

    if (s->spectrum_autoscale_mode > 0 && s->waterfall_width > 0) {
        float mn = s->line_db[0], mx = s->line_db[0];
        float alpha = (s->spectrum_autoscale_mode == 1) ? 0.05f : 0.20f;
        for (seg = 1; seg < s->waterfall_width; seg++) {
            if (s->line_db[seg] < mn)
                mn = s->line_db[seg];
            if (s->line_db[seg] > mx)
                mx = s->line_db[seg];
        }
        mn -= 5.0f;
        mx += 10.0f;
        if (mx < mn + 20.0f)
            mx = mn + 20.0f;
        s->db_min = (1.0f - alpha) * s->db_min + alpha * mn;
        s->db_max = (1.0f - alpha) * s->db_max + alpha * mx;
    }

    {
        double peak_now_s = now_s();
        double peak_hold_s = (double)s->spectrum_peak_hold_s;
        if (peak_hold_s < 0.05)
            peak_hold_s = 0.05;
        for (seg = 0; seg < s->waterfall_width; seg++) {
            float cur = s->line_db[seg];
            double seen = s->line_peak_seen_s[seg];

            if (s->perf.lines_total == 0 || seen <= 0.0 || cur >= s->line_peak_db[seg]) {
                s->line_peak_db[seg] = cur;
                s->line_peak_seen_s[seg] = peak_now_s;
            } else if ((peak_now_s - seen) >= peak_hold_s) {
                /* Peak-hold timeout reached: drop stale peak to current level. */
                s->line_peak_db[seg] = cur;
                s->line_peak_seen_s[seg] = peak_now_s;
            }

            if (s->perf.lines_total == 0) {
                s->line_avg_db[seg] = cur;
            } else {
                s->line_avg_db[seg] = (1.0f - s->spectrum_avg_alpha) * s->line_avg_db[seg] +
                                      s->spectrum_avg_alpha * cur;
            }
        }
    }

    t_wf0 = now_s();
    if (!s->waterfall_pause) {
        if (s->waterfall_speed_div < 1)
            s->waterfall_speed_div = 1;
        s->waterfall_speed_ctr++;
        if (s->waterfall_speed_ctr >= s->waterfall_speed_div) {
            waterfall_push_line(s);
            s->waterfall_speed_ctr = 0;
            s->waterfall_scroll = 0;
        }
    }
    t_wf1 = now_s();
    t_line1 = now_s();

    s->perf.lines_total++;
    s->perf.captures_total += (uint64_t)s->segments;
    s->perf.retunes_total += (uint64_t)retunes_this_line;
    s->perf.fastlock_recall_total += (uint64_t)fastlock_recall_this_line;
    s->perf.fastlock_load_total += (uint64_t)fastlock_load_this_line;
    s->perf.fastlock_store_total += (uint64_t)fastlock_store_this_line;
    s->perf.fastlock_cold_tune_total += (uint64_t)fastlock_cold_tune_this_line;

    s->perf.last_tune_ms = t_tune_s * 1e3;
    s->perf.last_tune_lo_ms = t_tune_lo_s * 1e3;
    s->perf.last_tune_settle_ms = t_tune_settle_s * 1e3;
    s->perf.last_tune_discard_ms = t_tune_discard_s * 1e3;
    s->perf.last_capture_ms = t_capture_s * 1e3;
    s->perf.last_fft_ms = t_fft_s * 1e3;
    s->perf.last_waterfall_ms = (t_wf1 - t_wf0) * 1e3;
    s->perf.last_line_ms = (t_line1 - t_line0) * 1e3;

    s->perf.ema_tune_ms = ema_update(s->perf.ema_tune_ms, s->perf.last_tune_ms, 0.2);
    s->perf.ema_tune_lo_ms = ema_update(s->perf.ema_tune_lo_ms, s->perf.last_tune_lo_ms, 0.2);
    s->perf.ema_tune_settle_ms = ema_update(s->perf.ema_tune_settle_ms, s->perf.last_tune_settle_ms, 0.2);
    s->perf.ema_tune_discard_ms = ema_update(s->perf.ema_tune_discard_ms, s->perf.last_tune_discard_ms, 0.2);
    s->perf.ema_capture_ms = ema_update(s->perf.ema_capture_ms, s->perf.last_capture_ms, 0.2);
    s->perf.ema_fft_ms = ema_update(s->perf.ema_fft_ms, s->perf.last_fft_ms, 0.2);
    s->perf.ema_waterfall_ms = ema_update(s->perf.ema_waterfall_ms, s->perf.last_waterfall_ms, 0.2);
    s->perf.ema_line_ms = ema_update(s->perf.ema_line_ms, s->perf.last_line_ms, 0.2);

    if (s->perf.prev_rate_t <= 0.0)
        s->perf.prev_rate_t = t_line1;

    dt = t_line1 - s->perf.prev_rate_t;
    if (dt >= 0.25) {
        double d_lines = (double)(s->perf.lines_total - s->perf.lines_at_prev_rate);
        double d_caps = (double)(s->perf.captures_total - s->perf.captures_at_prev_rate);
        double d_retunes = (double)(s->perf.retunes_total - s->perf.retunes_at_prev_rate);
        double d_fl_recall = (double)(s->perf.fastlock_recall_total - s->perf.fastlock_recall_at_prev_rate);
        double d_fl_load = (double)(s->perf.fastlock_load_total - s->perf.fastlock_load_at_prev_rate);
        double d_fl_store = (double)(s->perf.fastlock_store_total - s->perf.fastlock_store_at_prev_rate);
        double d_fl_cold = (double)(s->perf.fastlock_cold_tune_total - s->perf.fastlock_cold_tune_at_prev_rate);
        double d_dma_wait = (double)(s->perf.dma_wait_total - s->perf.dma_wait_at_prev_rate);

        s->perf.lines_per_sec = d_lines / dt;
        s->perf.captures_per_sec = d_caps / dt;
        s->perf.retunes_per_sec = d_retunes / dt;
        s->perf.fastlock_recall_per_sec = d_fl_recall / dt;
        s->perf.fastlock_load_per_sec = d_fl_load / dt;
        s->perf.fastlock_store_per_sec = d_fl_store / dt;
        s->perf.fastlock_cold_tune_per_sec = d_fl_cold / dt;
        s->perf.dma_wait_per_sec = d_dma_wait / dt;
        s->perf.iq_msps = (s->perf.captures_per_sec * (double)s->fft_len) / 1e6;
        s->perf.sweep_mhz_per_sec = s->perf.lines_per_sec *
            ((double)(s->scan_stop_hz - s->scan_start_hz) / 1e6);

        s->perf.lines_at_prev_rate = s->perf.lines_total;
        s->perf.captures_at_prev_rate = s->perf.captures_total;
        s->perf.retunes_at_prev_rate = s->perf.retunes_total;
        s->perf.fastlock_recall_at_prev_rate = s->perf.fastlock_recall_total;
        s->perf.fastlock_load_at_prev_rate = s->perf.fastlock_load_total;
        s->perf.fastlock_store_at_prev_rate = s->perf.fastlock_store_total;
        s->perf.fastlock_cold_tune_at_prev_rate = s->perf.fastlock_cold_tune_total;
        s->perf.dma_wait_at_prev_rate = s->perf.dma_wait_total;
        s->perf.prev_rate_t = t_line1;
    }

    return true;
}

static bool resize_buffers(struct scan_state *s)
{
    double range_hz;
    double stride_ratio;
    double step_hz;
    double bin_hz;
    int64_t scan_stop_hz;
    int new_segments;
    int stitched_width;
    int active_width;
    int stride_bins;
    int overlap_bins;
    int hist_lines;
    int tex_width;

    scan_stop_hz = s->scan_stop_hz;
    if (scan_stop_hz <= s->scan_start_hz)
        scan_stop_hz = s->scan_start_hz + s->sample_rate_hz;

    range_hz = (double)(scan_stop_hz - s->scan_start_hz);
    {
        double quality_ratio = (double)s->rf_bandwidth_hz / (double)s->sample_rate_hz;
        double blend = (double)s->stitch_pct / 100.0;
        if (quality_ratio < 0.5)
            quality_ratio = 0.5;
        if (quality_ratio > 1.0)
            quality_ratio = 1.0;
        if (blend < 0.0)
            blend = 0.0;
        if (blend > 1.6)
            blend = 1.6;
        /* 0% -> fast/no-overlap, 100% -> baseline quality, >100% -> extra overlap. */
        stride_ratio = 1.0 - blend * (1.0 - quality_ratio);
        if (stride_ratio < 0.5)
            stride_ratio = 0.5;
        if (stride_ratio > 1.0)
            stride_ratio = 1.0;
    }

    stride_bins = (int)llround((double)s->fft_len * stride_ratio);
    if (stride_bins < 1)
        stride_bins = 1;
    if (stride_bins > s->fft_len)
        stride_bins = s->fft_len;
    overlap_bins = s->fft_len - stride_bins;
    step_hz = (double)s->sample_rate_hz * (double)stride_bins / (double)s->fft_len;

    if (range_hz <= (double)s->sample_rate_hz) {
        new_segments = 1;
    } else {
        new_segments = 1 + (int)ceil((range_hz - (double)s->sample_rate_hz) / step_hz);
    }
    if (new_segments < 1)
        new_segments = 1;

    stitched_width = (new_segments - 1) * stride_bins + s->fft_len;
    if (stitched_width <= 0 || stitched_width > MAX_WATERFALL_WIDTH) {
        fprintf(stderr,
            "Waterfall width %d is invalid (range too wide or FFT too large).\n",
            stitched_width);
        return false;
    }
    bin_hz = (double)s->sample_rate_hz / (double)s->fft_len;
    active_width = (int)ceil(range_hz / bin_hz);
    if (active_width < 1)
        active_width = 1;
    if (active_width > stitched_width)
        active_width = stitched_width;

    if (s->gl_max_texture_size <= 0) {
        GLint max_tex = 0;
        glGetIntegerv(GL_MAX_TEXTURE_SIZE, &max_tex);
        if (max_tex <= 0)
            max_tex = 4096;
        s->gl_max_texture_size = (int)max_tex;
    }

    tex_width = active_width;
    if (tex_width > s->gl_max_texture_size)
        tex_width = s->gl_max_texture_size;

    fft_worker_stop(s);
    if (s->fft_cfg) {
        kiss_fft_free(s->fft_cfg);
        s->fft_cfg = NULL;
    }

    free(s->in_re);
    free(s->in_im);
    free(s->fft_job_re);
    free(s->fft_job_im);
    free(s->fft_in);
    free(s->fft_out);
    free(s->out_re);
    free(s->out_im);
    free(s->window);
    free(s->line_db);
    free(s->line_peak_db);
    free(s->line_peak_seen_s);
    free(s->line_avg_db);
    free(s->line_pow_accum);
    free(s->line_w_accum);
    free(s->plot_db);
    free(s->plot_avg);
    free(s->plot_peak);
    free(s->plot_points);
    free(s->waterfall_rgba);
    free(s->waterfall_view_rgba);
    free(s->waterfall_level);

    s->in_re = NULL;
    s->in_im = NULL;
    s->fft_job_re = NULL;
    s->fft_job_im = NULL;
    s->fft_in = NULL;
    s->fft_out = NULL;
    s->out_re = NULL;
    s->out_im = NULL;
    s->window = NULL;
    s->line_db = NULL;
    s->line_peak_db = NULL;
    s->line_peak_seen_s = NULL;
    s->line_avg_db = NULL;
    s->line_pow_accum = NULL;
    s->line_w_accum = NULL;
    s->plot_db = NULL;
    s->plot_avg = NULL;
    s->plot_peak = NULL;
    s->plot_points = NULL;
    s->waterfall_rgba = NULL;
    s->waterfall_view_rgba = NULL;
    s->waterfall_level = NULL;

    s->in_re = (float *)calloc((size_t)s->fft_len, sizeof(float));
    s->in_im = (float *)calloc((size_t)s->fft_len, sizeof(float));
    s->fft_job_re = (float *)calloc((size_t)s->fft_len, sizeof(float));
    s->fft_job_im = (float *)calloc((size_t)s->fft_len, sizeof(float));
    s->fft_in = (kiss_fft_cpx *)calloc((size_t)s->fft_len, sizeof(kiss_fft_cpx));
    s->fft_out = (kiss_fft_cpx *)calloc((size_t)s->fft_len, sizeof(kiss_fft_cpx));
    s->out_re = (float *)calloc((size_t)s->fft_len, sizeof(float));
    s->out_im = (float *)calloc((size_t)s->fft_len, sizeof(float));
    s->window = (float *)calloc((size_t)s->fft_len, sizeof(float));
    s->line_db = (float *)calloc((size_t)active_width, sizeof(float));
    s->line_peak_db = (float *)calloc((size_t)active_width, sizeof(float));
    s->line_peak_seen_s = (double *)calloc((size_t)active_width, sizeof(double));
    s->line_avg_db = (float *)calloc((size_t)active_width, sizeof(float));
    s->line_pow_accum = (float *)calloc((size_t)active_width, sizeof(float));
    s->line_w_accum = (float *)calloc((size_t)active_width, sizeof(float));
    s->plot_db = (float *)calloc((size_t)MAX_PLOT_POINTS, sizeof(float));
    s->plot_avg = (float *)calloc((size_t)MAX_PLOT_POINTS, sizeof(float));
    s->plot_peak = (float *)calloc((size_t)MAX_PLOT_POINTS, sizeof(float));
    s->plot_points = (ImVec2 *)calloc((size_t)MAX_PLOT_POINTS, sizeof(ImVec2));
    hist_lines = s->lines * 4;
    if (hist_lines < s->lines)
        hist_lines = s->lines;
    if (hist_lines > 4096)
        hist_lines = 4096;
    s->waterfall_rgba = (uint32_t *)calloc((size_t)tex_width * (size_t)hist_lines, sizeof(uint32_t));
    s->waterfall_view_rgba = (uint32_t *)calloc((size_t)tex_width * (size_t)s->lines, sizeof(uint32_t));
    s->waterfall_level = (uint8_t *)calloc((size_t)tex_width * (size_t)hist_lines, sizeof(uint8_t));

    if (!s->in_re || !s->in_im || !s->fft_job_re || !s->fft_job_im || !s->fft_in || !s->fft_out ||
        !s->out_re || !s->out_im ||
        !s->window || !s->line_db || !s->line_peak_db || !s->line_peak_seen_s || !s->line_avg_db ||
        !s->line_pow_accum || !s->line_w_accum ||
        !s->plot_db || !s->plot_avg || !s->plot_peak || !s->plot_points ||
        !s->waterfall_rgba || !s->waterfall_view_rgba || !s->waterfall_level) {
        fprintf(stderr, "Out of memory allocating scan buffers.\n");
        return false;
    }

    s->fft_cfg = kiss_fft_alloc(s->fft_len, 0, NULL, NULL);
    if (!s->fft_cfg) {
        fprintf(stderr, "Failed to initialize KISS FFT plan for length %d.\n", s->fft_len);
        return false;
    }
    if (!fft_worker_start(s)) {
        fprintf(stderr, "Failed to start FFT worker thread.\n");
        return false;
    }

    make_window(s->window, s->fft_len);

    s->segments = new_segments;
    s->stride_bins = stride_bins;
    s->overlap_bins = overlap_bins;
    s->step_hz = step_hz;
    s->waterfall_width = active_width;
    s->scan_stop_hz = scan_stop_hz;
    s->waterfall_tex_width = tex_width;
    s->waterfall_history_lines = hist_lines;
    s->waterfall_scroll = 0;
    s->waterfall_write_row = 0;
    s->waterfall_valid_lines = 0;
    s->waterfall_view_dirty = true;

    if (!s->waterfall_tex)
        glGenTextures(1, &s->waterfall_tex);

    glBindTexture(GL_TEXTURE_2D, s->waterfall_tex);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glTexImage2D(GL_TEXTURE_2D,
                 0,
                 GL_RGBA8,
                 s->waterfall_tex_width,
                 s->lines,
                 0,
                 GL_BGRA,
                 GL_UNSIGNED_BYTE,
                 s->waterfall_view_rgba);

    return true;
}

static bool m2sdr_rfic_init(struct scan_state *s)
{
    void *conn = scan_get_conn();

#ifdef CSR_SI5351_BASE
    if (m2sdr_board_has_si5351(g_dev)) {
        m2sdr_reg_write(g_dev, CSR_SI5351_CONTROL_ADDR,
            SI5351B_VERSION * (1 << CSR_SI5351_CONTROL_VERSION_OFFSET));
        if (s->refclk_hz == 40000000)
            m2sdr_si5351_i2c_config(conn, SI5351_I2C_ADDR,
                si5351_xo_40m_config,
                sizeof(si5351_xo_40m_config) / sizeof(si5351_xo_40m_config[0]));
        else
            m2sdr_si5351_i2c_config(conn, SI5351_I2C_ADDR,
                si5351_xo_38p4m_config,
                sizeof(si5351_xo_38p4m_config) / sizeof(si5351_xo_38p4m_config[0]));
    }
#endif

    m2sdr_ad9361_spi_init(conn, 1);

    default_init_param.reference_clk_rate = s->refclk_hz;
    default_init_param.gpio_resetb = AD9361_GPIO_RESET_PIN;
    default_init_param.gpio_sync = -1;
    default_init_param.gpio_cal_sw1 = -1;
    default_init_param.gpio_cal_sw2 = -1;

    default_init_param.two_rx_two_tx_mode_enable = 0;
    default_init_param.one_rx_one_tx_mode_use_rx_num = 0;
    default_init_param.one_rx_one_tx_mode_use_tx_num = 0;
    default_init_param.two_t_two_r_timing_enable = 0;
    m2sdr_reg_write(g_dev, CSR_AD9361_PHY_CONTROL_ADDR, 1);

    if (ad9361_init(&ad9361_phy, &default_init_param, 1) < 0) {
        fprintf(stderr, "Failed to initialize AD9361.\n");
        return false;
    }

    m2sdr_rf_bind(g_dev, ad9361_phy);

    m2sdr_set_sample_rate(g_dev, s->sample_rate_hz);
    m2sdr_set_bandwidth(g_dev, s->rf_bandwidth_hz);
    m2sdr_set_tx_att(g_dev, SCAN_TX_ATT_DB);
    apply_rx_gain_request(s, s->rx_gain);

    m2sdr_set_tx_frequency(g_dev, (s->scan_start_hz + s->scan_stop_hz) / 2);
    m2sdr_set_rx_frequency(g_dev, (s->scan_start_hz + s->scan_stop_hz) / 2);

    m2sdr_set_bitmode(g_dev, false);

    return true;
}

static void help(void)
{
    printf("M2SDR Scan (Dear ImGui)\n"
           "usage: m2sdr_scan [options]\n"
           "\n"
           "Options:\n"
           "  -h, --help             Show this help message and exit.\n"
           "  -d, --device DEV       Use explicit device id.\n"
           "  -c, --device-num N     Use /dev/m2sdrN (default: 0).\n"
           "  -i, --ip ADDR          Target IP address for Etherbone.\n"
           "  -p, --port PORT        Port number (default: 1234).\n"
           "      --refclk-freq HZ   AD9361 reference clock in Hz (default: %" PRId64 ").\n"
           "      --start-freq HZ    Scan start frequency in Hz (default: %" PRId64 ").\n"
           "      --stop-freq HZ     Scan stop frequency in Hz (default: %" PRId64 ").\n"
           "      --rx-gain DB       RX gain in dB [0..73] (default: %d).\n"
           "      --sample-rate HZ   Scan sample rate in Hz (default: %u).\n"
           "      --fft-len N        FFT length (power of two, default: %d).\n"
           "      --lines N          Waterfall lines (default: %d).\n"
           "      --display N        Open the UI on display N (default: current display).\n"
           "      --preset-load FILE Load scan preset before starting.\n"
           "      --preset-save FILE Save current scan preset.\n"
           "      --no-ui            Run headless capture/export without SDL/ImGui.\n"
           "      --export-csv FILE  Export the final spectrum line to CSV.\n"
           "      --export-png FILE  Export the waterfall buffer to PNG.\n"
           "\n"
           "Runtime controls in UI:\n"
           "  - Scan start/stop (MHz), sample rate, stitch mode, settle time, FFT length, line count,\n"
            "    RX gain, dB scale, colormap, and 2D/3D waterfall view.\n"
           "  - Parameters are applied live while moving sliders.\n"
           "  - Press 3 to toggle the waterfall view mode; drag/wheel the 3D view to rotate/zoom.\n"
           "    Double-click the 3D view to reset the camera.\n"
           "    Press 4 / Shift+4 to cycle 3D render modes.\n"
           "  - F8 cycles the window across monitors; Shift+F8 spans across all monitors.\n"
           "  - F11 toggles borderless fullscreen spanning all monitors.\n"
           "\n"
           "Notes:\n"
           "  - Supported samplerates are submultiples of 61.44 MSPS.\n"
           "  - Full-spectrum scans are possible but slower because they retune LO per segment.\n",
           DEFAULT_REFCLK_FREQ,
           (int64_t)DEFAULT_START_FREQ_HZ,
           (int64_t)DEFAULT_STOP_FREQ_HZ,
           DEFAULT_RX_GAIN_DB,
           DEFAULT_SCAN_SAMPLERATE_HZ,
           DEFAULT_FFT_LEN,
           DEFAULT_LINES);
}

static bool is_power_of_two_int(int n)
{
    return (n > 0) && ((n & (n - 1)) == 0);
}

static bool validate_scan_config(int64_t start_hz,
                                 int64_t stop_hz,
                                 uint32_t sample_rate_hz,
                                 int fft_len,
                                 int lines,
                                 int rx_gain,
                                 int rx_settle_us,
                                 int stitch_pct)
{
    if (!is_power_of_two_int(fft_len) || fft_len < 128 || fft_len > 16384) {
        fprintf(stderr, "Invalid FFT length %d (must be power of two between 128 and 16384).\n", fft_len);
        return false;
    }
    if (lines < 32 || lines > 2048) {
        fprintf(stderr, "Invalid line count %d (must be 32..2048).\n", lines);
        return false;
    }
    if (start_hz < RX_FREQ_MIN || start_hz > RX_FREQ_MAX ||
        stop_hz < RX_FREQ_MIN || stop_hz > RX_FREQ_MAX) {
        fprintf(stderr, "Invalid scan range: %" PRId64 "..%" PRId64 " Hz\n", start_hz, stop_hz);
        return false;
    }
    if (stop_hz <= start_hz) {
        fprintf(stderr, "Invalid scan range: stop must be greater than start.\n");
        return false;
    }
    if (rx_gain < RX_GAIN_MIN || rx_gain > RX_GAIN_MAX) {
        fprintf(stderr, "Invalid rx_gain %d (must be %d..%d).\n", rx_gain, RX_GAIN_MIN, RX_GAIN_MAX);
        return false;
    }
    if (!is_supported_samplerate(sample_rate_hz)) {
        fprintf(stderr, "Invalid sample rate %u Hz (supported: 61440000, 30720000, 15360000, 7680000).\n",
                sample_rate_hz);
        return false;
    }
    if (rx_settle_us < 0 || rx_settle_us > 100000) {
        fprintf(stderr, "Invalid settle time %d us (must be 0..100000).\n", rx_settle_us);
        return false;
    }
    if (stitch_pct < 0 || stitch_pct > 160) {
        fprintf(stderr, "Invalid stitch %d%% (must be 0..160).\n", stitch_pct);
        return false;
    }

    return true;
}

static bool apply_runtime_config(struct scan_state *s,
                                 int64_t start_hz,
                                 int64_t stop_hz,
                                 uint32_t sample_rate_hz,
                                 int fft_len,
                                 int lines,
                                 int rx_gain,
                                 int rx_settle_us,
                                 int stitch_pct,
                                 bool auto_samplerate)
{
    int64_t old_start_hz, old_stop_hz;
    uint32_t old_sample_rate_hz, old_rf_bandwidth_hz;
    int old_fft_len, old_lines, old_rx_gain, old_rx_settle_us, old_stitch_pct;
    bool old_auto_samplerate;

    if (!validate_scan_config(start_hz, stop_hz, sample_rate_hz, fft_len, lines,
                              rx_gain, rx_settle_us, stitch_pct))
        return false;

    old_start_hz = s->scan_start_hz;
    old_stop_hz = s->scan_stop_hz;
    old_sample_rate_hz = s->sample_rate_hz;
    old_rf_bandwidth_hz = s->rf_bandwidth_hz;
    old_fft_len = s->fft_len;
    old_lines = s->lines;
    old_rx_gain = s->rx_gain;
    old_rx_settle_us = s->rx_settle_us;
    old_stitch_pct = s->stitch_pct;
    old_auto_samplerate = s->auto_samplerate;

    s->scan_start_hz = start_hz;
    s->scan_stop_hz = stop_hz;
    s->sample_rate_hz = sample_rate_hz;
    s->rf_bandwidth_hz = scan_bandwidth_from_samplerate(sample_rate_hz);
    s->fft_len = fft_len;
    s->lines = lines;
    s->rx_gain = rx_gain;
    s->rx_settle_us = rx_settle_us;
    s->stitch_pct = stitch_pct;
    s->auto_samplerate = auto_samplerate;
    if (!resize_buffers(s)) {
        s->scan_start_hz = old_start_hz;
        s->scan_stop_hz = old_stop_hz;
        s->sample_rate_hz = old_sample_rate_hz;
        s->rf_bandwidth_hz = old_rf_bandwidth_hz;
        s->fft_len = old_fft_len;
        s->lines = old_lines;
        s->rx_gain = old_rx_gain;
        s->rx_settle_us = old_rx_settle_us;
        s->stitch_pct = old_stitch_pct;
        s->auto_samplerate = old_auto_samplerate;
        return false;
    }

    s->lo_valid = false;
    reset_peak_marker_tracking(s);
    s->waterfall_speed_ctr = 0;
    fastlock_reset(s);

    s->perf.prev_rate_t = now_s();
    s->perf.lines_at_prev_rate = s->perf.lines_total;
    s->perf.captures_at_prev_rate = s->perf.captures_total;
    s->perf.retunes_at_prev_rate = s->perf.retunes_total;
    s->perf.dma_wait_at_prev_rate = s->perf.dma_wait_total;

    m2sdr_set_sample_rate(g_dev, s->sample_rate_hz);
    m2sdr_set_bandwidth(g_dev, s->rf_bandwidth_hz);
    apply_rx_gain_request(s, s->rx_gain);

    return true;
}

struct ui_state {
    float start_mhz;
    float stop_mhz;
    int samplerate_idx;
    int fft_idx;
    int rx_gain;
    int settle_us;
    int stitch_pct;
    bool auto_samplerate;
    bool show_peak;
    bool show_avg;
    float peak_hold_s;
    bool show_peak_marker;
    int peak_markers;
    bool marker_a_enable;
    bool marker_b_enable;
    float marker_a_mhz;
    float marker_b_mhz;
};

static void ui_state_from_scan(const struct scan_state *s, struct ui_state *ui)
{
    ui->start_mhz = (float)s->scan_start_hz / 1e6f;
    ui->stop_mhz = (float)s->scan_stop_hz / 1e6f;
    ui->samplerate_idx = samplerate_index_from_hz(s->sample_rate_hz);
    ui->fft_idx = fft_len_index_from_value(s->fft_len);
    ui->rx_gain = s->rx_gain;
    ui->settle_us = s->rx_settle_us;
    ui->stitch_pct = s->stitch_pct;
    ui->auto_samplerate = s->auto_samplerate;
    ui->show_peak = s->spectrum_show_peak;
    ui->show_avg = s->spectrum_show_avg;
    ui->peak_hold_s = s->spectrum_peak_hold_s;
    ui->show_peak_marker = s->spectrum_peak_marker;
    ui->peak_markers = s->spectrum_peak_markers;
    ui->marker_a_enable = s->marker_a_enable;
    ui->marker_b_enable = s->marker_b_enable;
    ui->marker_a_mhz = (float)(s->marker_a_hz / 1e6);
    ui->marker_b_mhz = (float)(s->marker_b_hz / 1e6);
}

static void ui_apply_preset(struct ui_state *ui, int stitch_pct, int fft_len, int settle_us)
{
    ui->stitch_pct = stitch_pct;
    ui->fft_idx = fft_len_index_from_value(fft_len);
    ui->settle_us = settle_us;
}

static bool apply_ui_runtime_config(struct scan_state *s, struct ui_state *ui)
{
    int64_t new_start = (int64_t)(ui->start_mhz * 1e6f);
    int64_t new_stop = (int64_t)(ui->stop_mhz * 1e6f);
    uint32_t new_samplerate;
    int new_fft_len;
    bool ok;

    if (ui->samplerate_idx < 0 ||
        ui->samplerate_idx >= (int)(sizeof(k_scan_samplerates_hz) / sizeof(k_scan_samplerates_hz[0])))
        ui->samplerate_idx = 0;
    if (ui->fft_idx < 0 ||
        ui->fft_idx >= (int)(sizeof(k_fft_lengths) / sizeof(k_fft_lengths[0])))
        ui->fft_idx = fft_len_index_from_value(s->fft_len);

    new_samplerate = k_scan_samplerates_hz[ui->samplerate_idx];
    if (ui->auto_samplerate) {
        double span_hz = (double)(new_stop - new_start);
        new_samplerate = recommended_samplerate_for_span(span_hz);
        ui->samplerate_idx = samplerate_index_from_hz(new_samplerate);
    }
    new_fft_len = k_fft_lengths[ui->fft_idx];

    ok = apply_runtime_config(s, new_start, new_stop, new_samplerate, new_fft_len, s->lines,
                              ui->rx_gain, ui->settle_us, ui->stitch_pct, ui->auto_samplerate);
    ui_state_from_scan(s, ui);
    return ok;
}

static void draw_controls_panel(struct scan_state *s, struct ui_state *ui, float controls_h)
{
    static const char *palette_items[] = {
        "Google Turbo",
        "Plasma",
        "Viridis",
        "White Hot Compressed",
        "White Hot",
        "Black Hot"
    };
    static const char *view_items[] = {
        "2D",
        "3D"
    };
    static const char *autoscale_items[] = {
        "Off",
        "Slow",
        "Fast"
    };
    const float min_span_mhz = 1.0f;
    int p = s->waterfall_palette;
    int view_mode = s->waterfall_view_mode;
    bool changed = false;
    bool changed_start = false;
    bool changed_stop = false;
    int bi;
    int band_clicked = -1;
    static const struct {
        const char *name;
        float f0_mhz;
        float f1_mhz;
        uint32_t sr_hz;
        int fft_len;
    } band_presets[] = {
        { "FM", 88.0f, 108.0f, 15360000U, 16384 },
        { "Air", 118.0f, 137.0f, 15360000U, 16384 },
        { "ADS-B", 1087.0f, 1093.0f, 15360000U, 16384 },
        { "2.4G", 2400.0f, 2483.5f, 61440000U, 8192 },
        { "WiFi5G", 5150.0f, 5850.0f, 61440000U, 8192 }
    };

    if (!igBeginChild_Str("##controls_panel", (ImVec2){0.0f, controls_h}, 0, 0)) {
        igEndChild();
        return;
    }

    ui->show_peak = s->spectrum_show_peak;
    ui->show_avg = s->spectrum_show_avg;
    ui->peak_hold_s = s->spectrum_peak_hold_s;
    ui->show_peak_marker = s->spectrum_peak_marker;
    ui->peak_markers = s->spectrum_peak_markers;
    ui->marker_a_enable = s->marker_a_enable;
    ui->marker_b_enable = s->marker_b_enable;

    igSeparatorText("Scan Controls");

    if (s->run) {
        if (igButton("Pause Scan", (ImVec2){120.0f, 0.0f}))
            s->run = false;
    } else {
        if (igButton("Resume Scan", (ImVec2){120.0f, 0.0f}))
            s->run = true;
    }
    igSameLine(0.0f, 10.0f);
    if (igButton("Fast", (ImVec2){60.0f, 0.0f})) {
        ui_apply_preset(ui, 0, 512, 5);
        changed = true;
    }
    igSameLine(0.0f, 6.0f);
    if (igButton("Balanced", (ImVec2){80.0f, 0.0f})) {
        ui_apply_preset(ui, 100, 1024, 20);
        changed = true;
    }
    igSameLine(0.0f, 6.0f);
    if (igButton("Clean", (ImVec2){65.0f, 0.0f})) {
        ui_apply_preset(ui, 145, 2048, 40);
        changed = true;
    }
    igSameLine(0.0f, 10.0f);
    if (igButton("Export CSV", (ImVec2){90.0f, 0.0f}))
        s->export_csv_request = true;
    igSameLine(0.0f, 6.0f);
    if (igButton("Snapshot", (ImVec2){85.0f, 0.0f}))
        s->export_snapshot_request = true;

    refresh_display_times(s);
    igSameLine(0.0f, 12.0f);
    igText("Device %s", m2sdr_cli_device_id(&g_cli_dev));
    igSameLine(0.0f, 12.0f);
    igText("LO %.3f MHz | retune %.2f/s | dma waits %.1f/s | stitch %d%%",
           (double)s->lo_hz / 1e6, s->perf.retunes_per_sec, s->perf.dma_wait_per_sec, s->stitch_pct);
    igSameLine(0.0f, 12.0f);
    igText("SR %.2f MSPS / BW %.2f MHz", (double)s->sample_rate_hz / 1e6, (double)s->rf_bandwidth_hz / 1e6);
    igSameLine(0.0f, 12.0f);
    igText("HW %s", s->hw_time_text);
    igSameLine(0.0f, 12.0f);
    igText("PC %s", s->pc_time_text);

    igSeparatorText("Scan Range");
    igSetNextItemWidth(160.0f);
    changed_start = igDragFloat("Scan Start (MHz)", &ui->start_mhz, 0.2f, 70.0f, 6000.0f, "%.3f", 0);
    igSameLine(0.0f, 10.0f);
    igSetNextItemWidth(160.0f);
    changed_stop = igDragFloat("Scan Stop (MHz)", &ui->stop_mhz, 0.2f, 70.0f, 6000.0f, "%.3f", 0);
    changed = changed_start || changed_stop;
    igSameLine(0.0f, 10.0f);
    igText("Bands:");
    for (bi = 0; bi < (int)(sizeof(band_presets) / sizeof(band_presets[0])); bi++) {
        igSameLine(0.0f, 4.0f);
        if (igSmallButton(band_presets[bi].name))
            band_clicked = bi;
    }

    if (band_clicked >= 0) {
        ui->start_mhz = band_presets[band_clicked].f0_mhz;
        ui->stop_mhz = band_presets[band_clicked].f1_mhz;
        ui->samplerate_idx = samplerate_index_from_hz(band_presets[band_clicked].sr_hz);
        ui->fft_idx = fft_len_index_from_value(band_presets[band_clicked].fft_len);
        ui->auto_samplerate = false;
        changed = true;
    }

    if (changed_start && ui->start_mhz > ui->stop_mhz - min_span_mhz)
        ui->stop_mhz = ui->start_mhz + min_span_mhz;
    if (changed_stop && ui->stop_mhz < ui->start_mhz + min_span_mhz)
        ui->start_mhz = ui->stop_mhz - min_span_mhz;

    igSeparatorText("Acquisition");
    igSetNextItemWidth(160.0f);
    changed |= igCombo_Str_arr("Sample Rate", &ui->samplerate_idx,
                               k_scan_samplerate_labels,
                               (int)(sizeof(k_scan_samplerate_labels) / sizeof(k_scan_samplerate_labels[0])),
                               4);
    igSameLine(0.0f, 8.0f);
    changed |= igCheckbox("Auto SR", &ui->auto_samplerate);
    igSameLine(0.0f, 10.0f);
    igSetNextItemWidth(130.0f);
    changed |= igCombo_Str_arr("FFT Points", &ui->fft_idx,
                               k_fft_length_labels,
                               (int)(sizeof(k_fft_length_labels) / sizeof(k_fft_length_labels[0])),
                               5);
    show_help_tooltip("Higher FFT points improve frequency resolution but increase compute cost.");
    igSameLine(0.0f, 10.0f);
    igSetNextItemWidth(120.0f);
    changed |= igSliderInt("Stitch (%)", &ui->stitch_pct, 0, 160, "%d", 0);
    show_help_tooltip("0% favors speed; 100% is baseline quality; >100% increases overlap to hide seams.");
    igSameLine(0.0f, 10.0f);
    igSetNextItemWidth(120.0f);
    if (igSliderInt("RX Gain (dB)", &ui->rx_gain, 0, 73, "%d", 0))
        apply_rx_gain_request(s, ui->rx_gain);

    igSeparatorText("Display");
    igSetNextItemWidth(120.0f);
    igSliderInt("Rows", &s->display_rows, 1, 8, "%d", 0);
    igSameLine(0.0f, 10.0f);
    igSetNextItemWidth(80.0f);
    if (view_mode < WATERFALL_VIEW_2D || view_mode > WATERFALL_VIEW_3D)
        view_mode = WATERFALL_VIEW_2D;
    if (igCombo_Str_arr("View", &view_mode, view_items, 2, 2))
        s->waterfall_view_mode = view_mode;
    igSameLine(0.0f, 10.0f);
    igSetNextItemWidth(170.0f);
    if (p < 0 || p >= WATERFALL_PALETTE_COUNT)
        p = 0;
    if (igCombo_Str_arr("Colormap", &p, palette_items, WATERFALL_PALETTE_COUNT, WATERFALL_PALETTE_COUNT)) {
        s->waterfall_palette = p;
    }
    igSameLine(0.0f, 10.0f);
    igSetNextItemWidth(95.0f);
    changed |= igDragInt("Settle (us)", &ui->settle_us, 1.0f, 0, 5000, "%d", 0);
    show_help_tooltip("Post-tune wait before capture. Lower is faster, higher can improve spectral cleanliness.");
    igSameLine(0.0f, 10.0f);
    igSetNextItemWidth(80.0f);
    igDragFloat("Min dB", &s->db_min, 0.2f, -160.0f, 20.0f, "%.1f", 0);
    igSameLine(0.0f, 10.0f);
    igSetNextItemWidth(80.0f);
    igDragFloat("Max dB", &s->db_max, 0.2f, -160.0f, 40.0f, "%.1f", 0);
    igSameLine(0.0f, 10.0f);
    igSetNextItemWidth(80.0f);
    if (s->spectrum_autoscale_mode < 0 || s->spectrum_autoscale_mode > 2)
        s->spectrum_autoscale_mode = 0;
    igCombo_Str_arr("Auto", &s->spectrum_autoscale_mode, autoscale_items, 3, 3);
    igSameLine(0.0f, 10.0f);
    igCheckbox("Bands", &s->spectrum_show_bands);
    igSameLine(0.0f, 10.0f);
    if (igCheckbox("Peak", &ui->show_peak))
        s->spectrum_show_peak = ui->show_peak;
    igSameLine(0.0f, 10.0f);
    igSetNextItemWidth(80.0f);
    if (igDragFloat("PHold (s)", &ui->peak_hold_s, 0.1f, 0.1f, 30.0f, "%.1f", 0))
        s->spectrum_peak_hold_s = ui->peak_hold_s;

    igSameLine(0.0f, 10.0f);
    if (igCheckbox("Avg", &ui->show_avg))
        s->spectrum_show_avg = ui->show_avg;
    igSameLine(0.0f, 10.0f);
    if (igCheckbox("Marker", &ui->show_peak_marker))
        s->spectrum_peak_marker = ui->show_peak_marker;
    igSameLine(0.0f, 8.0f);
    igSetNextItemWidth(80.0f);
    if (igSliderInt("Peaks", &ui->peak_markers, 1, MAX_PEAK_MARKERS, "%d", 0))
        s->spectrum_peak_markers = ui->peak_markers;
    igSameLine(0.0f, 10.0f);
    igCheckbox("Pause", &s->waterfall_pause);
    igSameLine(0.0f, 8.0f);
    igSetNextItemWidth(80.0f);
    igSliderInt("Speed", &s->waterfall_speed_div, 1, 8, "%dx", 0);
    if (s->waterfall_pause) {
        int valid_lines = s->waterfall_valid_lines;
        int max_scroll;
        if (valid_lines < 0)
            valid_lines = 0;
        if (valid_lines > s->waterfall_history_lines)
            valid_lines = s->waterfall_history_lines;
        max_scroll = valid_lines - s->lines;
        if (max_scroll < 0)
            max_scroll = 0;
        igSameLine(0.0f, 8.0f);
        igSetNextItemWidth(110.0f);
        if (igSliderInt("Scroll", &s->waterfall_scroll, 0, max_scroll, "%d", 0))
            s->waterfall_view_dirty = true;
    }

    if (s->db_max <= s->db_min + 1.0f) {
        s->db_max = s->db_min + 1.0f;
    }

    if (changed)
        (void)apply_ui_runtime_config(s, ui);

    igEndChild();
}

static void draw_view_panel(struct scan_state *s, float mid_h)
{
    if (!igBeginChild_Str("##view_panel", (ImVec2){0.0f, mid_h}, 0, 0)) {
        igEndChild();
        return;
    }

    {
        ImVec2 avail;
        igGetContentRegionAvail(&avail);
        if (avail.x > 10.0f && avail.y > 10.0f) {
            int row;
            int rows = s->display_rows;
            const float row_spacing = 4.0f;
            const float spectrum_row_h = 56.0f;
            float waterfall_avail_h;
            float waterfall_row_h;
            ImTextureRef tex_ref;

            if (rows < 1)
                rows = 1;

            /* No per-row text labels anymore: reserve only spectrum + spacing + waterfall area. */
            waterfall_avail_h = avail.y - rows * (spectrum_row_h + row_spacing);
            if (waterfall_avail_h < rows * 8.0f)
                waterfall_avail_h = rows * 8.0f;
            waterfall_row_h = (waterfall_avail_h - rows * row_spacing) / rows;
            if (waterfall_row_h < 8.0f)
                waterfall_row_h = 8.0f;

            tex_ref._TexData = NULL;
            tex_ref._TexID = (ImTextureID)(uintptr_t)s->waterfall_tex;
            if (s->waterfall_view_mode == WATERFALL_VIEW_2D)
                waterfall_update_view_texture(s);

            for (row = 0; row < rows; row++) {
                double bin_hz = (s->fft_len > 0) ?
                    ((double)s->sample_rate_hz / (double)s->fft_len) : 0.0;
                int bin0 = (int)((int64_t)row * s->waterfall_width / rows);
                int bin1 = (int)((int64_t)(row + 1) * s->waterfall_width / rows);
                int tex_col0 = (int)((int64_t)bin0 * s->waterfall_tex_width / s->waterfall_width);
                int tex_col1 = (int)((int64_t)bin1 * s->waterfall_tex_width / s->waterfall_width);
                int plot_count = build_plot_slice_from(s, s->line_db, s->plot_db, bin0, bin1);
                double f0_hz = (double)s->scan_start_hz + (double)bin0 * bin_hz;
                double f1_hz = (double)s->scan_start_hz + (double)(bin1 - 1) * bin_hz;
                char plot_id[32];
                char wf_id[32];
                float u0 = (float)row / (float)rows;
                float u1 = (float)(row + 1) / (float)rows;

                if (s->spectrum_show_avg)
                    (void)build_plot_slice_from(s, s->line_avg_db, s->plot_avg, bin0, bin1);
                if (s->spectrum_show_peak)
                    (void)build_plot_slice_from(s, s->line_peak_db, s->plot_peak, bin0, bin1);

                snprintf(plot_id, sizeof(plot_id), "##spectrum_row_%d", row);
                draw_spectrum_with_grid(s, plot_id, avail.x, spectrum_row_h, plot_count,
                                        s->plot_db,
                                        s->spectrum_show_avg ? s->plot_avg : NULL,
                                        s->spectrum_show_peak ? s->plot_peak : NULL,
                                        s->spectrum_show_avg, s->spectrum_show_peak,
                                        s->spectrum_peak_marker,
                                        s->spectrum_peak_markers,
                                        row,
                                        s->marker_a_enable, s->marker_b_enable,
                                        s->marker_a_hz, s->marker_b_hz,
                                        f0_hz, f1_hz);
                snprintf(wf_id, sizeof(wf_id), "##waterfall3d_row_%d", row);
                if (s->waterfall_view_mode == WATERFALL_VIEW_3D) {
                    draw_waterfall_3d(s, wf_id, avail.x, waterfall_row_h,
                                      tex_col0, tex_col1, f0_hz, f1_hz);
                } else {
                    igImage(tex_ref, (ImVec2){avail.x, waterfall_row_h}, (ImVec2){u0, 1.0f}, (ImVec2){u1, 0.0f});
                }

                if (row != rows - 1)
                    igSeparator();
            }
        }
    }

    igEndChild();
}

static void draw_stats_panel(struct scan_state *s)
{
    double line_ms = s->perf.ema_line_ms;

    if (!igBeginChild_Str("##stats_panel", (ImVec2){0.0f, 0.0f}, 0, 0)) {
        igEndChild();
        return;
    }

    igSeparatorText("Performance");
    if (igBeginTable("##perf_hsplit", 2,
                     ImGuiTableFlags_SizingStretchSame | ImGuiTableFlags_BordersInnerV,
                     (ImVec2){0.0f, 0.0f}, 0.0f)) {
        igTableSetupColumn("Left", ImGuiTableColumnFlags_WidthStretch, 0.0f, 0);
        igTableSetupColumn("Right", ImGuiTableColumnFlags_WidthStretch, 0.0f, 1);
        igTableNextRow(0, 0.0f);

        igTableSetColumnIndex(0);
        if (igBeginTable("##perf_timing_table", 4,
                         ImGuiTableFlags_SizingFixedFit | ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerV,
                         (ImVec2){0.0f, 0.0f}, 0.0f)) {
            igTableSetupColumn("Timing", ImGuiTableColumnFlags_WidthFixed, 120.0f, 0);
            igTableSetupColumn("Avg (ms)", ImGuiTableColumnFlags_WidthFixed, 90.0f, 0);
            igTableSetupColumn("Avg (%)", ImGuiTableColumnFlags_WidthFixed, 80.0f, 0);
            igTableSetupColumn("Notes", ImGuiTableColumnFlags_WidthStretch, 0.0f, 0);
            igTableHeadersRow();

            igTableNextRow(0, 0.0f);
            igTableSetColumnIndex(0); igText("Line");
            igTableSetColumnIndex(1); igText("%.3f", line_ms);
            igTableSetColumnIndex(2); igText("100.0");
            igTableSetColumnIndex(3); igText("Full sweep line time");

            igTableNextRow(0, 0.0f);
            igTableSetColumnIndex(0); igText("Tune");
            igTableSetColumnIndex(1); igText("%.3f", s->perf.ema_tune_ms);
            if (line_ms > 0.0) {
                igTableSetColumnIndex(2); igText("%.1f", 100.0 * s->perf.ema_tune_ms / line_ms);
            } else {
                igTableSetColumnIndex(2); igText("-");
            }
            igTableSetColumnIndex(3); igText("LO + settle + discard");

            igTableNextRow(0, 0.0f);
            igTableSetColumnIndex(0); igText("Capture");
            igTableSetColumnIndex(1); igText("%.3f", s->perf.ema_capture_ms);
            if (line_ms > 0.0) {
                igTableSetColumnIndex(2); igText("%.1f", 100.0 * s->perf.ema_capture_ms / line_ms);
            } else {
                igTableSetColumnIndex(2); igText("-");
            }
            igTableSetColumnIndex(3); igText("DMA IQ fetch");

            igTableNextRow(0, 0.0f);
            igTableSetColumnIndex(0); igText("FFT");
            igTableSetColumnIndex(1); igText("%.3f", s->perf.ema_fft_ms);
            if (line_ms > 0.0) {
                igTableSetColumnIndex(2); igText("%.1f", 100.0 * s->perf.ema_fft_ms / line_ms);
            } else {
                igTableSetColumnIndex(2); igText("-");
            }
            igTableSetColumnIndex(3); igText("Window + FFT + stitch");

            igTableNextRow(0, 0.0f);
            igTableSetColumnIndex(0); igText("Waterfall");
            igTableSetColumnIndex(1); igText("%.3f", s->perf.ema_waterfall_ms);
            if (line_ms > 0.0) {
                igTableSetColumnIndex(2); igText("%.1f", 100.0 * s->perf.ema_waterfall_ms / line_ms);
            } else {
                igTableSetColumnIndex(2); igText("-");
            }
            igTableSetColumnIndex(3); igText("Texture update");

            igTableNextRow(0, 0.0f);
            igTableSetColumnIndex(0); igText("Tune: LO");
            igTableSetColumnIndex(1); igText("%.3f", s->perf.ema_tune_lo_ms);
            if (line_ms > 0.0) {
                igTableSetColumnIndex(2); igText("%.1f", 100.0 * s->perf.ema_tune_lo_ms / line_ms);
            } else {
                igTableSetColumnIndex(2); igText("-");
            }
            igTableSetColumnIndex(3); igText("Retune/recall/load/store");

            igTableNextRow(0, 0.0f);
            igTableSetColumnIndex(0); igText("Tune: settle");
            igTableSetColumnIndex(1); igText("%.3f", s->perf.ema_tune_settle_ms);
            if (line_ms > 0.0) {
                igTableSetColumnIndex(2); igText("%.1f", 100.0 * s->perf.ema_tune_settle_ms / line_ms);
            } else {
                igTableSetColumnIndex(2); igText("-");
            }
            igTableSetColumnIndex(3); igText("Post-tune wait");

            igTableNextRow(0, 0.0f);
            igTableSetColumnIndex(0); igText("Tune: discard");
            igTableSetColumnIndex(1); igText("%.3f", s->perf.ema_tune_discard_ms);
            if (line_ms > 0.0) {
                igTableSetColumnIndex(2); igText("%.1f", 100.0 * s->perf.ema_tune_discard_ms / line_ms);
            } else {
                igTableSetColumnIndex(2); igText("-");
            }
            igTableSetColumnIndex(3); igText("DMA flush");

            igEndTable();
        }

        igTableSetColumnIndex(1);
        if (igBeginTable("##perf_rate_table", 5,
                         ImGuiTableFlags_SizingFixedFit | ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerV,
                         (ImVec2){0.0f, 0.0f}, 0.0f)) {
            igTableSetupColumn("Rates", ImGuiTableColumnFlags_WidthFixed, 120.0f, 0);
            igTableSetupColumn("/s", ImGuiTableColumnFlags_WidthFixed, 90.0f, 0);
            igTableSetupColumn("Total", ImGuiTableColumnFlags_WidthFixed, 110.0f, 0);
            igTableSetupColumn("Unit", ImGuiTableColumnFlags_WidthFixed, 80.0f, 0);
            igTableSetupColumn("Details", ImGuiTableColumnFlags_WidthStretch, 0.0f, 0);
            igTableHeadersRow();

            igTableNextRow(0, 0.0f);
            igTableSetColumnIndex(0); igText("Line");
            igTableSetColumnIndex(1); igText("%.2f", s->perf.lines_per_sec);
            igTableSetColumnIndex(2); igText("%" PRIu64, s->perf.lines_total);
            igTableSetColumnIndex(3); igText("lines");
            igTableSetColumnIndex(4); igText("Sweep updates");

            igTableNextRow(0, 0.0f);
            igTableSetColumnIndex(0); igText("Capture");
            igTableSetColumnIndex(1); igText("%.2f", s->perf.captures_per_sec);
            igTableSetColumnIndex(2); igText("%" PRIu64, s->perf.captures_total);
            igTableSetColumnIndex(3); igText("captures");
            igTableSetColumnIndex(4); igText("Segment captures");

            igTableNextRow(0, 0.0f);
            igTableSetColumnIndex(0); igText("Retune");
            igTableSetColumnIndex(1); igText("%.2f", s->perf.retunes_per_sec);
            igTableSetColumnIndex(2); igText("%" PRIu64, s->perf.retunes_total);
            igTableSetColumnIndex(3); igText("retunes");
            igTableSetColumnIndex(4); igText("Cold retunes only");

            igTableNextRow(0, 0.0f);
            igTableSetColumnIndex(0); igText("Fastlock recall");
            igTableSetColumnIndex(1); igText("%.2f", s->perf.fastlock_recall_per_sec);
            igTableSetColumnIndex(2); igText("%" PRIu64, s->perf.fastlock_recall_total);
            igTableSetColumnIndex(3); igText("ops");
            igTableSetColumnIndex(4); igText("Profile recalls");

            igTableNextRow(0, 0.0f);
            igTableSetColumnIndex(0); igText("Fastlock load");
            igTableSetColumnIndex(1); igText("%.2f", s->perf.fastlock_load_per_sec);
            igTableSetColumnIndex(2); igText("%" PRIu64, s->perf.fastlock_load_total);
            igTableSetColumnIndex(3); igText("ops");
            igTableSetColumnIndex(4); igText("SW->HW profile loads");

            igTableNextRow(0, 0.0f);
            igTableSetColumnIndex(0); igText("Fastlock store");
            igTableSetColumnIndex(1); igText("%.2f", s->perf.fastlock_store_per_sec);
            igTableSetColumnIndex(2); igText("%" PRIu64, s->perf.fastlock_store_total);
            igTableSetColumnIndex(3); igText("ops");
            igTableSetColumnIndex(4); igText("Cold profile stores");

            igEndTable();
        }

        if (igBeginTable("##perf_scan_cfg_table", 4,
                         ImGuiTableFlags_SizingFixedFit | ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerV,
                         (ImVec2){0.0f, 0.0f}, 0.0f)) {
            igTableSetupColumn("Scan", ImGuiTableColumnFlags_WidthFixed, 120.0f, 0);
            igTableSetupColumn("Value", ImGuiTableColumnFlags_WidthFixed, 150.0f, 0);
            igTableSetupColumn("Scan", ImGuiTableColumnFlags_WidthFixed, 120.0f, 0);
            igTableSetupColumn("Value", ImGuiTableColumnFlags_WidthStretch, 0.0f, 0);
            igTableHeadersRow();

            igTableNextRow(0, 0.0f);
            igTableSetColumnIndex(0); igText("Stitch");
            igTableSetColumnIndex(1); igText("%d%%", s->stitch_pct);
            igTableSetColumnIndex(2); igText("Segments");
            igTableSetColumnIndex(3); igText("%d", s->segments);

            igTableNextRow(0, 0.0f);
            igTableSetColumnIndex(0); igText("Step");
            igTableSetColumnIndex(1); igText("%.3f MHz", s->step_hz / 1e6);
            igTableSetColumnIndex(2); igText("Overlap");
            igTableSetColumnIndex(3); igText("%d bins", s->overlap_bins);

            igTableNextRow(0, 0.0f);
            igTableSetColumnIndex(0); igText("Sweep speed");
            igTableSetColumnIndex(1); igText("%.2f MHz/s", s->perf.sweep_mhz_per_sec);
            igTableSetColumnIndex(2); igText("IQ rate");
            igTableSetColumnIndex(3); igText("%.2f MSPS", s->perf.iq_msps);

            igTableNextRow(0, 0.0f);
            igTableSetColumnIndex(0); igText("Width");
            igTableSetColumnIndex(1); igText("%d bins", s->waterfall_width);
            igTableSetColumnIndex(2); igText("Texture");
            igTableSetColumnIndex(3); igText("%d px", s->waterfall_tex_width);

            igEndTable();
        }

        igEndTable();
    }

    igEndChild();
}

int main(int argc, char **argv)
{
    m2sdr_cli_handle_version(argc, argv);
    int c;
    int option_index = 0;
    struct scan_state s;
    SDL_Window *window = NULL;
    SDL_GLContext gl_context = NULL;
    bool quit = false;
    const char *glsl_version = "#version 130";
    struct ui_state ui;
    const char *preset_load_path = NULL;
    const char *preset_save_path = NULL;
    const char *export_csv_pathname = NULL;
    const char *export_png_pathname = NULL;
    bool no_ui = false;
    int initial_display = -1;

    static struct option options[] = {
        { "help", no_argument, NULL, 'h' },
        { "device", required_argument, NULL, 'd' },
        { "device-num", required_argument, NULL, 'c' },
        { "ip", required_argument, NULL, 'i' },
        { "port", required_argument, NULL, 'p' },
        { "refclk-freq", required_argument, NULL, 1 },
        { "refclk_freq", required_argument, NULL, 1 },
        { "start-freq", required_argument, NULL, 2 },
        { "start_freq", required_argument, NULL, 2 },
        { "stop-freq", required_argument, NULL, 3 },
        { "stop_freq", required_argument, NULL, 3 },
        { "rx-gain", required_argument, NULL, 4 },
        { "rx_gain", required_argument, NULL, 4 },
        { "fft-len", required_argument, NULL, 5 },
        { "fft_len", required_argument, NULL, 5 },
        { "lines", required_argument, NULL, 6 },
        { "sample-rate", required_argument, NULL, 7 },
        { "sample_rate", required_argument, NULL, 7 },
        { "display", required_argument, NULL, 8 },
        { "preset-load", required_argument, NULL, 9 },
        { "preset-save", required_argument, NULL, 10 },
        { "no-ui", no_argument, NULL, 11 },
        { "export-csv", required_argument, NULL, 12 },
        { "export-png", required_argument, NULL, 13 },
        { NULL, 0, NULL, 0 }
    };

    memset(&s, 0, sizeof(s));
    s.refclk_hz = DEFAULT_REFCLK_FREQ;
    s.sample_rate_hz = DEFAULT_SCAN_SAMPLERATE_HZ;
    s.rf_bandwidth_hz = scan_bandwidth_from_samplerate(s.sample_rate_hz);
    s.scan_start_hz = DEFAULT_START_FREQ_HZ;
    s.scan_stop_hz = DEFAULT_STOP_FREQ_HZ;
    s.rx_gain = DEFAULT_RX_GAIN_DB;
    s.fft_len = DEFAULT_FFT_LEN;
    s.lines = DEFAULT_LINES;
    s.db_min = DEFAULT_DB_MIN;
    s.db_max = DEFAULT_DB_MAX;
    s.rx_settle_us = DEFAULT_RX_SETTLE_US;
    s.fastlock_enable = true;
    s.fastlock_curr_slot = -1;
    s.stitch_pct = 100;
    s.run = true;
    s.lo_valid = false;
    s.lo_hz = 0;
    s.display_rows = 1;
    s.waterfall_palette = 0;
    s.waterfall_view_mode = WATERFALL_VIEW_2D;
    s.spectrum_autoscale_mode = 0;
    s.waterfall_pause = false;
    s.waterfall_speed_div = 1;
    s.waterfall_speed_ctr = 0;
    s.waterfall_contrast = 1.0f;
    s.waterfall_gamma = 1.0f;
    s.waterfall_3d_depth = DEFAULT_WATERFALL_3D_DEPTH;
    s.waterfall_3d_render_mode = DEFAULT_WATERFALL_3D_RENDER_MODE;
    s.waterfall_3d_lift = DEFAULT_WATERFALL_3D_LIFT;
    s.waterfall_3d_zoom = DEFAULT_WATERFALL_3D_ZOOM;
    s.waterfall_3d_yaw = DEFAULT_WATERFALL_3D_YAW;
    s.waterfall_3d_pitch = DEFAULT_WATERFALL_3D_PITCH;
    s.waterfall_history_lines = s.lines;
    s.waterfall_scroll = 0;
    s.waterfall_write_row = 0;
    s.waterfall_valid_lines = 0;
    s.waterfall_view_dirty = true;
    s.spectrum_show_peak = true;
    s.spectrum_show_avg = false;
    s.spectrum_show_bands = true;
    s.spectrum_avg_alpha = 0.10f;
    s.spectrum_peak_hold_s = 2.0f;
    s.spectrum_peak_marker = true;
    s.spectrum_peak_markers = 4;
    s.auto_samplerate = false;
    reset_peak_marker_tracking(&s);
    s.marker_a_enable = false;
    s.marker_b_enable = false;
    s.marker_a_hz = (double)s.scan_start_hz;
    s.marker_b_hz = (double)s.scan_stop_hz;
    m2sdr_cli_device_init(&g_cli_dev);

    for (;;) {
        c = getopt_long(argc, argv, "hd:c:i:p:", options, &option_index);
        if (c == -1)
            break;

        switch (c) {
        case 'h':
            help();
            return 0;
        case 'd':
        case 'c':
        case 'i':
        case 'p':
            if (m2sdr_cli_handle_device_option(&g_cli_dev, c, optarg) != 0)
                return 1;
            break;
        case 0:
            break;
        case 1:
            if (m2sdr_cli_parse_int64(optarg, &s.refclk_hz) != 0 || s.refclk_hz <= 0) {
                fprintf(stderr, "Invalid --refclk-freq '%s'\n", optarg);
                return 1;
            }
            break;
        case 2:
            if (m2sdr_cli_parse_int64(optarg, &s.scan_start_hz) != 0) {
                fprintf(stderr, "Invalid --start-freq '%s'\n", optarg);
                return 1;
            }
            break;
        case 3:
            if (m2sdr_cli_parse_int64(optarg, &s.scan_stop_hz) != 0) {
                fprintf(stderr, "Invalid --stop-freq '%s'\n", optarg);
                return 1;
            }
            break;
        case 4:
            if (m2sdr_cli_parse_int_range(optarg, RX_GAIN_MIN, RX_GAIN_MAX, &s.rx_gain) != 0) {
                fprintf(stderr, "Invalid --rx-gain '%s'\n", optarg);
                return 1;
            }
            break;
        case 5:
            if (m2sdr_cli_parse_int_range(optarg, 128, 16384, &s.fft_len) != 0 ||
                !is_power_of_two_int(s.fft_len)) {
                fprintf(stderr, "Invalid --fft-len '%s'\n", optarg);
                return 1;
            }
            break;
        case 6:
            if (m2sdr_cli_parse_int_range(optarg, 32, 2048, &s.lines) != 0) {
                fprintf(stderr, "Invalid --lines '%s'\n", optarg);
                return 1;
            }
            break;
        case 7:
            if (m2sdr_cli_parse_u32(optarg, &s.sample_rate_hz) != 0 ||
                !is_supported_samplerate(s.sample_rate_hz)) {
                fprintf(stderr, "Unsupported sample rate '%s'.\n", optarg);
                return 1;
            }
            s.rf_bandwidth_hz = scan_bandwidth_from_samplerate(s.sample_rate_hz);
            break;
        case 8:
            if (m2sdr_cli_parse_int_range(optarg, 0, INT_MAX, &initial_display) != 0) {
                fprintf(stderr, "Invalid --display '%s'\n", optarg);
                return 1;
            }
            break;
        case 9:
            preset_load_path = optarg;
            if (!load_preset_file(&s, preset_load_path))
                return 1;
            break;
        case 10:
            preset_save_path = optarg;
            break;
        case 11:
            no_ui = true;
            break;
        case 12:
            export_csv_pathname = optarg;
            break;
        case 13:
            export_png_pathname = optarg;
            break;
        default:
            return 1;
        }
    }

    if (preset_save_path && !save_preset_file(&s, preset_save_path))
        return 1;

    if (!validate_scan_config(s.scan_start_hz, s.scan_stop_hz, s.sample_rate_hz,
                              s.fft_len, s.lines, s.rx_gain,
                              s.rx_settle_us, s.stitch_pct))
        return 1;

    signal(SIGINT, int_handler);

    if (!scan_open_device())
        goto fail;

    if (!m2sdr_rfic_init(&s))
        goto fail;

    if (!scan_stream_init(&s))
        goto fail;

    if (SDL_Init(SDL_INIT_VIDEO) < 0) {
        fprintf(stderr, "SDL init failed: %s\n", SDL_GetError());
        goto fail;
    }

    if (initial_display >= 0) {
        int displays = SDL_GetNumVideoDisplays();
        if (initial_display >= displays) {
            fprintf(stderr, "Invalid display index %d (available: 0..%d).\n",
                    initial_display, displays > 0 ? displays - 1 : 0);
            goto fail;
        }
    }

    SDL_GL_SetAttribute(SDL_GL_CONTEXT_FLAGS, 0);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_CORE);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 3);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 0);
    SDL_GL_SetAttribute(SDL_GL_DOUBLEBUFFER, 1);
    SDL_GL_SetAttribute(SDL_GL_DEPTH_SIZE, 24);
    SDL_GL_SetAttribute(SDL_GL_STENCIL_SIZE, 8);

    window = SDL_CreateWindow("M2SDR Scan - Wideband Spectrum and Waterfall",
                              initial_display >= 0 ? SDL_WINDOWPOS_CENTERED_DISPLAY(initial_display) : SDL_WINDOWPOS_CENTERED,
                              initial_display >= 0 ? SDL_WINDOWPOS_CENTERED_DISPLAY(initial_display) : SDL_WINDOWPOS_CENTERED,
                              1400,
                              850,
                              SDL_WINDOW_OPENGL | SDL_WINDOW_RESIZABLE | SDL_WINDOW_ALLOW_HIGHDPI |
                              SDL_WINDOW_MAXIMIZED);
    if (!window) {
        fprintf(stderr, "SDL_CreateWindow failed: %s\n", SDL_GetError());
        goto fail;
    }

    gl_context = SDL_GL_CreateContext(window);
    if (!gl_context) {
        fprintf(stderr, "SDL_GL_CreateContext failed: %s\n", SDL_GetError());
        goto fail;
    }

    SDL_GL_SetSwapInterval(1);

    igCreateContext(NULL);
    igStyleColorsDark(NULL);

    ImGuiIO *io = igGetIO();
    io->ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;

    if (!m2sdr_imgui_sdl2_init_for_opengl(window, gl_context)) {
        fprintf(stderr, "ImGui SDL2 backend init failed.\n");
        goto fail;
    }
    if (!m2sdr_imgui_opengl3_init(glsl_version)) {
        fprintf(stderr, "ImGui OpenGL3 backend init failed.\n");
        goto fail;
    }

    if (!resize_buffers(&s))
        goto fail;

    ui_state_from_scan(&s, &ui);

    if (no_ui) {
        int i;
        int lines_to_run = s.lines > 0 ? s.lines : 1;

        for (i = 0; i < lines_to_run && g_keep_running; i++) {
            if (!scan_line(&s)) {
                fprintf(stderr, "Scan failed during headless capture.\n");
                goto fail;
            }
        }

        if (export_csv_pathname && !export_csv_path(&s, export_csv_pathname))
            goto fail;
        if (export_png_pathname && !export_waterfall_png_path(&s, export_png_pathname))
            goto fail;
        if (!export_csv_pathname && !export_png_pathname)
            fprintf(stderr, "Headless scan completed with no export requested.\n");

        free_scan_state(&s);
        scan_close_device();
        return 0;
    }

    while (!quit && g_keep_running) {
        SDL_Event e;

        while (SDL_PollEvent(&e)) {
            m2sdr_imgui_sdl2_process_event(&e);
            if (e.type == SDL_QUIT)
                quit = true;
            if (e.type == SDL_WINDOWEVENT &&
                e.window.event == SDL_WINDOWEVENT_CLOSE &&
                e.window.windowID == SDL_GetWindowID(window))
                quit = true;
            if (e.type == SDL_KEYDOWN && e.key.repeat == 0) {
                SDL_Keycode kc = e.key.keysym.sym;
                SDL_Keymod mod = SDL_GetModState();
                if (kc == SDLK_SPACE) {
                    s.run = !s.run;
                } else if (kc == SDLK_p) {
                    s.spectrum_show_peak = !s.spectrum_show_peak;
                } else if (kc == SDLK_m) {
                    s.spectrum_peak_marker = !s.spectrum_peak_marker;
                } else if (kc == SDLK_3) {
                    s.waterfall_view_mode =
                        (s.waterfall_view_mode == WATERFALL_VIEW_3D) ? WATERFALL_VIEW_2D : WATERFALL_VIEW_3D;
                } else if (kc == SDLK_4) {
                    waterfall_3d_cycle_render_mode(&s, (mod & KMOD_SHIFT) ? -1 : 1);
                } else if (kc == SDLK_r) {
                    reset_spectrum_view(&s);
                } else if (kc == SDLK_F8) {
                    if (mod & KMOD_SHIFT)
                        (void)span_window_all_displays(window);
                    else
                        cycle_window_display(window, 1);
                } else if (kc == SDLK_F11) {
                    (void)toggle_fullscreen_span_all_displays(window);
                }
            }
        }

        if (s.run) {
            if (!scan_line(&s)) {
                fprintf(stderr, "Scan failed, stopping.\n");
                quit = true;
            }
        }

        m2sdr_imgui_opengl3_new_frame();
        m2sdr_imgui_sdl2_new_frame();
        igNewFrame();

        igSetNextWindowPos((ImVec2){0, 0}, ImGuiCond_Always, (ImVec2){0, 0});
        igSetNextWindowSize(io->DisplaySize, ImGuiCond_Always);

        igBegin("##M2SDRScanMain", NULL,
                ImGuiWindowFlags_NoMove |
                ImGuiWindowFlags_NoResize |
                ImGuiWindowFlags_NoCollapse |
                ImGuiWindowFlags_NoTitleBar);
        {
            ImVec2 avail_root;
            float controls_h = 210.0f;
            float stats_h = 245.0f;

            igGetContentRegionAvail(&avail_root);
            if (avail_root.y < controls_h + stats_h + 120.0f) {
                controls_h = 172.0f;
                stats_h = 200.0f;
            }

            draw_controls_panel(&s, &ui, controls_h);

            {
                ImVec2 avail_mid;
                float mid_h;
                igGetContentRegionAvail(&avail_mid);
                mid_h = avail_mid.y - stats_h;
                if (mid_h < 100.0f)
                    mid_h = 100.0f;
                draw_view_panel(&s, mid_h);
            }

            draw_stats_panel(&s);
        }

        igEnd();

        igRender();

        glViewport(0, 0, (int)io->DisplaySize.x, (int)io->DisplaySize.y);
        glClearColor(0.08f, 0.08f, 0.09f, 1.0f);
        glClear(GL_COLOR_BUFFER_BIT);
        m2sdr_imgui_opengl3_render_draw_data(igGetDrawData());

        if (s.export_csv_request) {
            export_current_csv(&s);
            s.export_csv_request = false;
        }
        if (s.export_snapshot_request) {
            export_snapshot_png((int)io->DisplaySize.x, (int)io->DisplaySize.y);
            s.export_snapshot_request = false;
        }

        SDL_GL_SwapWindow(window);
    }

    if (export_csv_pathname && !export_csv_path(&s, export_csv_pathname))
        goto fail;
    if (export_png_pathname && !export_waterfall_png_path(&s, export_png_pathname))
        goto fail;

    m2sdr_imgui_opengl3_shutdown();
    m2sdr_imgui_sdl2_shutdown();
    igDestroyContext(NULL);
    free_scan_state(&s);

    if (gl_context)
        SDL_GL_DeleteContext(gl_context);
    if (window)
        SDL_DestroyWindow(window);
    SDL_Quit();

    scan_close_device();
    return 0;

fail:
    if (gl_context)
        SDL_GL_DeleteContext(gl_context);
    if (window)
        SDL_DestroyWindow(window);
    SDL_Quit();
    free_scan_state(&s);

    scan_close_device();
    return 1;
}
