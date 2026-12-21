/* SPDX-License-Identifier: BSD-2-Clause */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <stdarg.h>
#include <ctype.h>
#include <errno.h>
#include <math.h>
#include <stdint.h>

#include "m2sdr_cli.h"
#include "m2sdr_revision.h"

void m2sdr_cli_handle_version(int argc, char **argv)
{
    const char *tool;

    /* Only a lone --version, so an option value spelled "--version" never matches. */
    if (argc != 2 || strcmp(argv[1], "--version") != 0)
        return;
    tool = strrchr(argv[0], '/');
    printf("%s %s (git %s)\n", tool ? tool + 1 : argv[0], M2SDR_VERSION, M2SDR_GIT_REVISION);
    exit(0);
}

/* Gateware commit from a SoC identifier ("... / git <revision> / built on ...").
 * Returns 0 and copies it, or -1 if the identifier has none (bitstreams built
 * before the revision was stored) or it does not fit. */
int m2sdr_cli_identifier_git_revision(const char *identifier, char *revision, size_t len)
{
    const char *start;
    size_t n;

    if (!identifier || !revision || len == 0)
        return -1;
    start = strstr(identifier, " / git ");
    if (!start)
        return -1;
    start += strlen(" / git ");
    n = strcspn(start, " ");
    if (n == 0 || n >= len)
        return -1;
    memcpy(revision, start, n);
    revision[n] = '\0';
    return 0;
}

void m2sdr_cli_device_init(struct m2sdr_cli_device *dev)
{
    if (!dev)
        return;

    memset(dev, 0, sizeof(*dev));
#if defined(M2SDR_DEFAULT_TRANSPORT_LITEETH)
    dev->transport = M2SDR_CLI_TRANSPORT_LITEETH;
#elif defined(M2SDR_DEFAULT_TRANSPORT_LITEUSB)
    dev->transport = M2SDR_CLI_TRANSPORT_LITEUSB;
#else
    dev->transport = M2SDR_CLI_TRANSPORT_DEFAULT;
#endif
    dev->device_num = 0;
    strncpy(dev->ip_address, "192.168.1.50", sizeof(dev->ip_address) - 1);
    strncpy(dev->port, "1234", sizeof(dev->port) - 1);
}

int m2sdr_cli_handle_device_option(struct m2sdr_cli_device *dev, int opt, const char *optarg)
{
    if (!dev || !optarg)
        return -1;

    if (opt == 'd')
        return m2sdr_cli_set_device_id(dev, optarg);

    if (opt == 'c') {
        if (m2sdr_cli_parse_int_range(optarg, 0, 255, &dev->device_num) != 0) {
            m2sdr_cli_error("invalid device number '%s'", optarg);
            return -1;
        }
        dev->transport = M2SDR_CLI_TRANSPORT_LITEPCIE;
        return 0;
    }
    if (opt == 'i') {
        strncpy(dev->ip_address, optarg, sizeof(dev->ip_address) - 1);
        dev->ip_address[sizeof(dev->ip_address) - 1] = '\0';
        dev->transport = M2SDR_CLI_TRANSPORT_LITEETH;
        return 0;
    }
    if (opt == 'p') {
        strncpy(dev->port, optarg, sizeof(dev->port) - 1);
        dev->port[sizeof(dev->port) - 1] = '\0';
        dev->transport = M2SDR_CLI_TRANSPORT_LITEETH;
        return 0;
    }
    return -1;
}

int m2sdr_cli_set_device_id(struct m2sdr_cli_device *dev, const char *device_id)
{
    if (!dev || !device_id)
        return -1;

    if (snprintf(dev->device_id, sizeof(dev->device_id), "%s", device_id) >= (int)sizeof(dev->device_id)) {
        fprintf(stderr, "Device identifier too long\n");
        return -1;
    }
    dev->use_explicit_device_id = true;

    if (strncmp(device_id, "pcie:", 5) == 0) {
        if (snprintf(dev->pcie_path, sizeof(dev->pcie_path), "%s", device_id + 5) >= (int)sizeof(dev->pcie_path)) {
            fprintf(stderr, "PCIe device path too long\n");
            return -1;
        }
        dev->transport = M2SDR_CLI_TRANSPORT_LITEPCIE;
    } else if (strncmp(device_id, "/dev/m2sdr", 10) == 0) {
        if (snprintf(dev->pcie_path, sizeof(dev->pcie_path), "%s", device_id) >= (int)sizeof(dev->pcie_path)) {
            fprintf(stderr, "PCIe device path too long\n");
            return -1;
        }
        if (snprintf(dev->device_id, sizeof(dev->device_id), "pcie:%s", dev->pcie_path) >= (int)sizeof(dev->device_id)) {
            fprintf(stderr, "Device identifier too long\n");
            return -1;
        }
        dev->transport = M2SDR_CLI_TRANSPORT_LITEPCIE;
    } else if (strncmp(device_id, "usb:", 4) == 0 || strcmp(device_id, "usb") == 0) {
        dev->pcie_path[0] = '\0';
        dev->transport = M2SDR_CLI_TRANSPORT_LITEUSB;
    } else {
        dev->pcie_path[0] = '\0';
        dev->transport = M2SDR_CLI_TRANSPORT_LITEETH;
    }
    return 0;
}

bool m2sdr_cli_finalize_device(struct m2sdr_cli_device *dev)
{
    if (!dev)
        return false;

    if (dev->use_explicit_device_id)
        return true;

    if (dev->transport == M2SDR_CLI_TRANSPORT_LITEETH) {
        if (snprintf(dev->device_id, sizeof(dev->device_id), "eth:%s:%s", dev->ip_address, dev->port) >= (int)sizeof(dev->device_id)) {
            fprintf(stderr, "Device address too long\n");
            return false;
        }
    } else if (dev->transport == M2SDR_CLI_TRANSPORT_LITEUSB) {
        snprintf(dev->device_id, sizeof(dev->device_id), "usb:");
    } else {
        snprintf(dev->pcie_path, sizeof(dev->pcie_path), "/dev/m2sdr%d", dev->device_num);
        if (snprintf(dev->device_id, sizeof(dev->device_id), "pcie:%s", dev->pcie_path) >= (int)sizeof(dev->device_id)) {
            fprintf(stderr, "Device path too long\n");
            return false;
        }
    }
    return true;
}

const char *m2sdr_cli_device_id(const struct m2sdr_cli_device *dev)
{
    return dev ? dev->device_id : NULL;
}

const char *m2sdr_cli_pcie_path(const struct m2sdr_cli_device *dev)
{
    return dev ? dev->pcie_path : NULL;
}

void m2sdr_cli_print_device_help(void)
{
    fputs("Device options:\n", stdout);
    fputs("  -d, --device DEV      Use explicit device id (pcie:/dev/m2sdrN, eth:IP[:PORT],\n", stdout);
    fputs("                        usb:[VID:PID|serial=S|path=B-P.P]).\n", stdout);
    fputs("  -c, --device-num N    Use /dev/m2sdrN (default: 0).\n", stdout);
    fputs("  -i, --ip ADDR         Target IP address (default: 192.168.1.50).\n", stdout);
    fputs("  -p, --port PORT       Target port (default: 1234).\n", stdout);
}

int m2sdr_cli_parse_int64(const char *text, int64_t *value)
{
    char *end = NULL;
    double parsed;
    double diff;
    int64_t rounded;

    if (!text || !value)
        return -1;

    errno = 0;
    parsed = strtod(text, &end);
    if (end == text || errno == ERANGE)
        return -1;

    while (*end && isspace((unsigned char)*end))
        end++;

    switch (*end) {
    case 'k':
    case 'K':
        parsed *= 1e3;
        end++;
        break;
    case 'M':
        parsed *= 1e6;
        end++;
        break;
    case 'G':
        parsed *= 1e9;
        end++;
        break;
    default:
        break;
    }

    while (*end && isspace((unsigned char)*end))
        end++;
    if (*end != '\0')
        return -1;

    if (!isfinite(parsed))
        return -1;
    if (parsed > (double)INT64_MAX || parsed < (double)INT64_MIN)
        return -1;

    rounded = (parsed >= 0.0) ? (int64_t)(parsed + 0.5) : (int64_t)(parsed - 0.5);
    diff = parsed - (double)rounded;
    if (diff < 0.0)
        diff = -diff;
    if (diff > 1e-3)
        return -1;

    *value = rounded;
    return 0;
}

int m2sdr_cli_parse_double(const char *text, double *value)
{
    char *end = NULL;
    double parsed;

    if (!text || !value)
        return -1;
    errno = 0;
    parsed = strtod(text, &end);
    if (end == text || errno == ERANGE)
        return -1;

    while (*end && isspace((unsigned char)*end))
        end++;

    switch (*end) {
    case 'k':
    case 'K':
        parsed *= 1e3;
        end++;
        break;
    case 'M':
        parsed *= 1e6;
        end++;
        break;
    case 'G':
        parsed *= 1e9;
        end++;
        break;
    default:
        break;
    }

    while (*end && isspace((unsigned char)*end))
        end++;
    if (*end != '\0')
        return -1;

    if (!isfinite(parsed))
        return -1;

    *value = parsed;
    return 0;
}

int m2sdr_cli_parse_u64(const char *text, uint64_t *value)
{
    char *end = NULL;
    unsigned long long parsed;

    if (!text || !value)
        return -1;

    while (*text && isspace((unsigned char)*text))
        text++;
    if (*text == '-')
        return -1;

    errno = 0;
    parsed = strtoull(text, &end, 0);
    if ((errno != 0) || (end == text))
        return -1;

    while (*end && isspace((unsigned char)*end))
        end++;
    if (*end != '\0')
        return -1;

    *value = (uint64_t)parsed;
    return 0;
}

int m2sdr_cli_parse_u32(const char *text, uint32_t *value)
{
    uint64_t parsed;

    if (!value)
        return -1;
    if (m2sdr_cli_parse_u64(text, &parsed) != 0 || parsed > UINT32_MAX)
        return -1;

    *value = (uint32_t)parsed;
    return 0;
}

int m2sdr_cli_parse_u16(const char *text, uint16_t *value)
{
    uint32_t parsed;

    if (!value)
        return -1;
    if (m2sdr_cli_parse_u32(text, &parsed) != 0 || parsed > UINT16_MAX)
        return -1;

    *value = (uint16_t)parsed;
    return 0;
}

int m2sdr_cli_parse_u8(const char *text, uint8_t *value)
{
    uint32_t parsed;

    if (!value)
        return -1;
    if (m2sdr_cli_parse_u32(text, &parsed) != 0 || parsed > UINT8_MAX)
        return -1;

    *value = (uint8_t)parsed;
    return 0;
}

int m2sdr_cli_parse_bool(const char *text, bool *value)
{
    if (!text || !value)
        return -1;

    if ((strcasecmp(text, "1") == 0) ||
        (strcasecmp(text, "true") == 0) ||
        (strcasecmp(text, "yes") == 0) ||
        (strcasecmp(text, "on") == 0) ||
        (strcasecmp(text, "enable") == 0) ||
        (strcasecmp(text, "enabled") == 0)) {
        *value = true;
        return 0;
    }

    if ((strcasecmp(text, "0") == 0) ||
        (strcasecmp(text, "false") == 0) ||
        (strcasecmp(text, "no") == 0) ||
        (strcasecmp(text, "off") == 0) ||
        (strcasecmp(text, "disable") == 0) ||
        (strcasecmp(text, "disabled") == 0)) {
        *value = false;
        return 0;
    }

    return -1;
}

int m2sdr_cli_parse_uint_range(const char *text, unsigned min, unsigned max, unsigned *value)
{
    uint64_t parsed;

    if (!value || min > max)
        return -1;
    if (m2sdr_cli_parse_u64(text, &parsed) != 0 || parsed < min || parsed > max)
        return -1;

    *value = (unsigned)parsed;
    return 0;
}

int m2sdr_cli_parse_int_range(const char *text, int min, int max, int *value)
{
    int64_t parsed;

    if (!value || min > max)
        return -1;
    if (m2sdr_cli_parse_int64(text, &parsed) != 0 || parsed < min || parsed > max)
        return -1;

    *value = (int)parsed;
    return 0;
}

int m2sdr_cli_parse_double_range(const char *text, double min, double max, double *value)
{
    double parsed;

    if (!value || min > max)
        return -1;
    if (m2sdr_cli_parse_double(text, &parsed) != 0 || parsed < min || parsed > max)
        return -1;

    *value = parsed;
    return 0;
}

int m2sdr_cli_parse_format(const char *text, enum m2sdr_format *format)
{
    if (!text || !format)
        return -1;

    if (strcmp(text, "sc16") == 0) {
        *format = M2SDR_FORMAT_SC16_Q11;
        return 0;
    }
    if (strcmp(text, "sc8") == 0) {
        *format = M2SDR_FORMAT_SC8_Q7;
        return 0;
    }
    if (strcmp(text, "bfp8") == 0) {
        *format = M2SDR_FORMAT_BFP8_Q11;
        return 0;
    }

    return -1;
}

const char *m2sdr_cli_format_name(enum m2sdr_format format)
{
    switch (format) {
    case M2SDR_FORMAT_SC16_Q11:
        return "sc16";
    case M2SDR_FORMAT_SC8_Q7:
        return "sc8";
    case M2SDR_FORMAT_BFP8_Q11:
        return "bfp8";
    default:
        return "unknown";
    }
}

void m2sdr_cli_error(const char *fmt, ...)
{
    va_list ap;

    fprintf(stderr, "error: ");
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
}

void m2sdr_cli_invalid_choice(const char *what, const char *value, const char *expected)
{
    m2sdr_cli_error("invalid %s '%s' (expected %s)",
                    what ? what : "value",
                    value ? value : "(null)",
                    expected ? expected : "a supported value");
}

void m2sdr_cli_unknown_option(const char *opt)
{
    m2sdr_cli_error("unknown option: %s", opt ? opt : "(null)");
}
