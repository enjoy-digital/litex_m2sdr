/* SPDX-License-Identifier: BSD-2-Clause
 *
 * LiteUSB lib (USB3-PIPE device: EP0 Wishbone bridge + Bulk streams, or another USB link, libusb-1.0).
 *
 * This file is part of LiteX-M2SDR.
 *
 * Copyright (c) 2026 Enjoy-Digital <enjoy-digital.fr>
 *
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <libusb.h>

#include "liteusb.h"
#include "liteusb_internal.h"

#define LITEUSB_CONTROL_TIMEOUT_MS 1000
#define LITEUSB_MAX_LINKS          4

/* Links */
/*-------*/

static const struct liteusb_link *liteusb_links[LITEUSB_MAX_LINKS];

int liteusb_register_link(const struct liteusb_link *link)
{
    for (int i = 0; i < LITEUSB_MAX_LINKS; i++) {
        if (liteusb_links[i] == link)
            return 0;
        if (!liteusb_links[i]) {
            liteusb_links[i] = link;
            return 0;
        }
    }
    return LIBUSB_ERROR_NO_MEM;
}

static const struct liteusb_link *liteusb_find_link(uint16_t vid, uint16_t pid)
{
    for (int i = 0; i < LITEUSB_MAX_LINKS && liteusb_links[i]; i++)
        if (liteusb_links[i]->vid == vid && liteusb_links[i]->pid == pid)
            return liteusb_links[i];
    return NULL;
}

/* Helpers */
/*---------*/

static void liteusb_device_path(libusb_device *udev, char *path, size_t size)
{
    uint8_t ports[8];
    int n = libusb_get_port_numbers(udev, ports, sizeof(ports));
    int len = snprintf(path, size, "%u", libusb_get_bus_number(udev));

    for (int i = 0; i < n && len > 0 && (size_t)len < size; i++)
        len += snprintf(path + len, size - len, "%c%u", i == 0 ? '-' : '.', ports[i]);
}

static int liteusb_device_matches(libusb_device *udev, uint16_t vid, uint16_t pid,
                                  struct libusb_device_descriptor *desc)
{
    if (libusb_get_device_descriptor(udev, desc) != 0)
        return 0;
    if (!vid && !pid && liteusb_find_link(desc->idVendor, desc->idProduct))
        return 1;
    return desc->idVendor  == (vid ? vid : LITEUSB_DEFAULT_VID) &&
           desc->idProduct == (pid ? pid : LITEUSB_DEFAULT_PID);
}

static void liteusb_device_serial(libusb_device *udev, const struct libusb_device_descriptor *desc,
                                  char *serial, size_t size)
{
    libusb_device_handle *handle = NULL;

    serial[0] = '\0';
    if (!desc->iSerialNumber || libusb_open(udev, &handle) != 0)
        return;
    if (libusb_get_string_descriptor_ascii(handle, desc->iSerialNumber,
                                           (unsigned char *)serial, (int)size) < 0)
        serial[0] = '\0';
    libusb_close(handle);
}

static void liteusb_fill_info(libusb_device *udev, const struct libusb_device_descriptor *desc,
                              struct liteusb_device_info *info)
{
    memset(info, 0, sizeof(*info));
    info->vid   = desc->idVendor;
    info->pid   = desc->idProduct;
    info->speed = libusb_get_device_speed(udev);
    liteusb_device_path(udev, info->path, sizeof(info->path));
    liteusb_device_serial(udev, desc, info->serial, sizeof(info->serial));
}

/* Discovery */
/*-----------*/

int liteusb_list(uint16_t vid, uint16_t pid, struct liteusb_device_info *infos, int max_infos)
{
    libusb_context *ctx = NULL;
    libusb_device **list = NULL;
    ssize_t n;
    int found = 0;

    if (libusb_init(&ctx) != 0)
        return LIBUSB_ERROR_OTHER;

    n = libusb_get_device_list(ctx, &list);
    for (ssize_t i = 0; i < n && found < max_infos; i++) {
        struct libusb_device_descriptor desc;
        if (!liteusb_device_matches(list[i], vid, pid, &desc))
            continue;
        if (infos)
            liteusb_fill_info(list[i], &desc, &infos[found]);
        found++;
    }
    if (list)
        libusb_free_device_list(list, 1);
    libusb_exit(ctx);
    return n < 0 ? (int)n : found;
}

/* Connection */
/*------------*/

static void liteusb_release_all(struct liteusb_connection *conn)
{
    for (int i = 0; i < 32; i++)
        while (conn->claimed[i])
            liteusb_release_interface(conn, i);
}

struct liteusb_connection *liteusb_connect(uint16_t vid, uint16_t pid,
                                           const char *serial, const char *path)
{
    struct liteusb_connection *conn;
    libusb_device **list = NULL;
    ssize_t n;

    conn = calloc(1, sizeof(*conn));
    if (!conn)
        return NULL;
    conn->magic = LITEUSB_CONNECTION_MAGIC;
    if (libusb_init(&conn->ctx) != 0) {
        free(conn);
        return NULL;
    }

    n = libusb_get_device_list(conn->ctx, &list);
    for (ssize_t i = 0; i < n; i++) {
        struct libusb_device_descriptor desc;
        struct liteusb_device_info info;

        if (!liteusb_device_matches(list[i], vid, pid, &desc))
            continue;
        liteusb_fill_info(list[i], &desc, &info);
        if (path && path[0] && strcmp(path, info.path) != 0)
            continue;
        if (serial && serial[0] && strcmp(serial, info.serial) != 0)
            continue;
        if (libusb_open(list[i], &conn->handle) != 0) {
            conn->handle = NULL;
            continue;
        }
        conn->info = info;
        conn->link = liteusb_find_link(info.vid, info.pid);
        (void)libusb_set_auto_detach_kernel_driver(conn->handle, 1);
        if (conn->link && conn->link->open && conn->link->open(conn) < 0) {
            liteusb_release_all(conn);
            libusb_close(conn->handle);
            conn->handle = NULL;
            conn->link   = NULL;
            continue;
        }
        break;
    }
    if (list)
        libusb_free_device_list(list, 1);

    if (!conn->handle) {
        liteusb_disconnect(conn);
        return NULL;
    }
    return conn;
}

void liteusb_disconnect(struct liteusb_connection *conn)
{
    if (!conn)
        return;
    if (conn->link && conn->link->close)
        conn->link->close(conn);
    liteusb_release_all(conn);
    if (conn->handle)
        libusb_close(conn->handle);
    if (conn->ctx)
        libusb_exit(conn->ctx);
    conn->magic = 0;
    free(conn);
}

int liteusb_get_info(struct liteusb_connection *conn, struct liteusb_device_info *info)
{
    if (!conn || !info)
        return LIBUSB_ERROR_INVALID_PARAM;
    *info = conn->info;
    return 0;
}

int liteusb_last_error(struct liteusb_connection *conn)
{
    return conn ? conn->last_error : LIBUSB_ERROR_INVALID_PARAM;
}

/* Interfaces */
/*------------*/

static int liteusb_fail(struct liteusb_connection *conn, int err)
{
    conn->last_error = err;
    return err;
}

int liteusb_claim_endpoint(struct liteusb_connection *conn, unsigned char ep)
{
    struct libusb_config_descriptor *config;
    int interface = LIBUSB_ERROR_NOT_FOUND;
    int rc;

    if (!conn)
        return LIBUSB_ERROR_INVALID_PARAM;
    rc = libusb_get_active_config_descriptor(libusb_get_device(conn->handle), &config);
    if (rc != 0)
        return rc;
    for (int i = 0; i < config->bNumInterfaces && interface < 0; i++) {
        const struct libusb_interface_descriptor *alt = &config->interface[i].altsetting[0];
        for (int j = 0; j < alt->bNumEndpoints; j++)
            if (alt->endpoint[j].bEndpointAddress == ep)
                interface = alt->bInterfaceNumber;
    }
    libusb_free_config_descriptor(config);
    if (interface < 0 || interface >= 32)
        return LIBUSB_ERROR_NOT_FOUND;

    if (!conn->claimed[interface]) {
        rc = libusb_claim_interface(conn->handle, interface);
        if (rc != 0)
            return liteusb_fail(conn, rc);
    }
    conn->claimed[interface]++;
    return interface;
}

void liteusb_release_interface(struct liteusb_connection *conn, int interface)
{
    if (!conn || interface < 0 || interface >= 32 || !conn->claimed[interface])
        return;
    if (--conn->claimed[interface] == 0)
        libusb_release_interface(conn->handle, interface);
}

/* SoC bus/CSR accesses */
/*----------------------*/

int liteusb_read_burst(struct liteusb_connection *conn, uint32_t addr, uint32_t *vals, size_t count)
{
    uint8_t data[4*LITEUSB_WB_MAX_WORDS];

    if (!conn || (!vals && count))
        return LIBUSB_ERROR_INVALID_PARAM;
    conn->last_error = 0;
    if (conn->link) {
        int rc = conn->link->read(conn, addr, vals, count);
        return rc < 0 ? liteusb_fail(conn, rc) : 0;
    }

    while (count) {
        size_t words = count > LITEUSB_WB_MAX_WORDS ? LITEUSB_WB_MAX_WORDS : count;
        int rc = libusb_control_transfer(conn->handle, LITEUSB_WB_READ, LITEUSB_WB_REQUEST,
                                         addr & 0xffff, (addr >> 16) & 0xffff,
                                         data, (uint16_t)(4*words), LITEUSB_CONTROL_TIMEOUT_MS);
        if (rc < 0)
            return liteusb_fail(conn, rc);
        if ((size_t)rc != 4*words)
            return liteusb_fail(conn, LIBUSB_ERROR_IO);
        for (size_t i = 0; i < words; i++)
            vals[i] = (uint32_t)data[4*i + 0] <<  0 |
                      (uint32_t)data[4*i + 1] <<  8 |
                      (uint32_t)data[4*i + 2] << 16 |
                      (uint32_t)data[4*i + 3] << 24;
        vals  += words;
        addr  += 4*words;
        count -= words;
    }
    return 0;
}

int liteusb_write_burst(struct liteusb_connection *conn, uint32_t addr, const uint32_t *vals, size_t count)
{
    uint8_t data[4*LITEUSB_WB_MAX_WORDS];

    if (!conn || (!vals && count))
        return LIBUSB_ERROR_INVALID_PARAM;
    conn->last_error = 0;
    if (conn->link) {
        int rc = conn->link->write(conn, addr, vals, count);
        return rc < 0 ? liteusb_fail(conn, rc) : 0;
    }

    while (count) {
        size_t words = count > LITEUSB_WB_MAX_WORDS ? LITEUSB_WB_MAX_WORDS : count;
        for (size_t i = 0; i < words; i++) {
            data[4*i + 0] = (vals[i] >>  0) & 0xff;
            data[4*i + 1] = (vals[i] >>  8) & 0xff;
            data[4*i + 2] = (vals[i] >> 16) & 0xff;
            data[4*i + 3] = (vals[i] >> 24) & 0xff;
        }
        int rc = libusb_control_transfer(conn->handle, LITEUSB_WB_WRITE, LITEUSB_WB_REQUEST,
                                         addr & 0xffff, (addr >> 16) & 0xffff,
                                         data, (uint16_t)(4*words), LITEUSB_CONTROL_TIMEOUT_MS);
        if (rc < 0)
            return liteusb_fail(conn, rc);
        if ((size_t)rc != 4*words)
            return liteusb_fail(conn, LIBUSB_ERROR_IO);
        vals  += words;
        addr  += 4*words;
        count -= words;
    }
    return 0;
}

int liteusb_batch(struct liteusb_connection *conn, struct liteusb_op *ops, size_t count)
{
    int rc = 0;

    if (!conn || (!ops && count))
        return LIBUSB_ERROR_INVALID_PARAM;
    conn->last_error = 0;
    if (conn->link && conn->link->batch) {
        rc = conn->link->batch(conn, ops, count);
        return rc < 0 ? liteusb_fail(conn, rc) : 0;
    }

    for (size_t i = 0; i < count && rc == 0; i++) {
        struct liteusb_op *op = &ops[i];
        struct timespec t0, t;
        uint32_t val = 0;

        switch (op->type) {
        case LITEUSB_OP_WRITE:
            rc = liteusb_write32(conn, op->addr, op->value);
            break;
        case LITEUSB_OP_READ:
            rc = liteusb_read32(conn, op->addr, &op->value);
            break;
        case LITEUSB_OP_POLL:
            clock_gettime(CLOCK_MONOTONIC, &t0);
            for (;;) {
                rc = liteusb_read32(conn, op->addr, &val);
                if (rc != 0 || (val & op->mask) == op->value)
                    break;
                clock_gettime(CLOCK_MONOTONIC, &t);
                if ((t.tv_sec - t0.tv_sec)*1000000LL + (t.tv_nsec - t0.tv_nsec)/1000 > (long long)op->timeout_us) {
                    rc = liteusb_fail(conn, LIBUSB_ERROR_TIMEOUT);
                    break;
                }
            }
            break;
        default:
            rc = liteusb_fail(conn, LIBUSB_ERROR_INVALID_PARAM);
        }
    }
    return rc;
}

int liteusb_read32(struct liteusb_connection *conn, uint32_t addr, uint32_t *val)
{
    return liteusb_read_burst(conn, addr, val, 1);
}

int liteusb_write32(struct liteusb_connection *conn, uint32_t addr, uint32_t val)
{
    return liteusb_write_burst(conn, addr, &val, 1);
}
