// SPDX-License-Identifier: GPL-2.0-or-later
// Built in place of libusb's Darwin backend only in the isolated qtest fixture.
#include "libusbi.h"
#include <stdio.h>
#include <string.h>

static const unsigned char configuration[] = {
    9, 2, 121, 0, 1, 1, 0, 0x80, 50,   // configuration, one interface
    9, 4, 0, 0, 2, 8, 6, 0x50, 0,     // mass storage, SCSI, bulk-only
    7, 5, 0x01, 2, 0, 4, 0, 6, 48, 0, 0, 0, 0,
    7, 5, 0x81, 2, 0, 4, 0, 6, 48, 0, 0, 0, 0,
    9, 4, 0, 1, 4, 8, 6, 0x62, 0,    // alternate 1: USB Attached SCSI
    7, 5, 0x02, 2, 0, 4, 0, 6, 48, 0, 0, 0, 0, 4, 0x24, 1, 0,
    7, 5, 0x83, 2, 0, 4, 0, 6, 48, 0, 2, 0, 0, 4, 0x24, 2, 0,
    7, 5, 0x81, 2, 0, 4, 0, 6, 48, 0, 2, 0, 0, 4, 0x24, 3, 0,
    7, 5, 0x01, 2, 0, 4, 0, 6, 48, 0, 2, 0, 0, 4, 0x24, 4, 0,
};

static int start(struct libusb_context *ctx)
{
    // Same manufacturer and model on all ports. 41 is free, 42 has a
    // kernel driver, and macOS permission is denied on 43.
    for (unsigned session = 41; session <= 43; session++) {
        struct libusb_device *dev = usbi_alloc_device(ctx, session);
        if (!dev) return LIBUSB_ERROR_NO_MEM;
        dev->bus_number = 0;
        dev->port_number = session - 40;
        dev->device_address = session;
        dev->speed = LIBUSB_SPEED_SUPER_PLUS_X2;
        dev->device_descriptor = (struct libusb_device_descriptor){
            .bLength = 18, .bDescriptorType = 1, .bcdUSB = 0x0310,
            .bMaxPacketSize0 = 9, .idVendor = 0xfada, .idProduct = 0xab01,
            .bcdDevice = 0x0100, .bNumConfigurations = 1,
        };
        usbi_connect_device(dev);
    }
    return 0;
}

static int opened(struct libusb_device_handle *h) { return 0; }
static void closed(struct libusb_device_handle *h) {}

static int active(struct libusb_device *d, void *buf, size_t len)
{
    size_t size = MIN(len, sizeof(configuration));
    memcpy(buf, configuration, size);
    return (int)size;
}
static int config(struct libusb_device *d, uint8_t idx, void *buf, size_t len)
{
    return idx == 0 ? active(d, buf, len) : LIBUSB_ERROR_NOT_FOUND;
}

static int captured;
static int driver(struct libusb_device_handle *h, uint8_t n)
{
    return h->dev->device_address == 41 || captured ? 0 : 1;
}
static int detach(struct libusb_device_handle *h, uint8_t n)
{
    if (h->dev->device_address == 43) return LIBUSB_ERROR_ACCESS;
    if (captured) abort();
    captured = 1;
    fprintf(stderr, "fixture capture %u\n", h->dev->device_address);
    // Exercise a new IOKit session after macOS re-enumerates the device.
    h->dev->session_data = 142;
    return 0;
}
static int restore(struct libusb_device_handle *h, uint8_t n)
{
    if (!captured) abort();
    captured = 0;
    h->dev->session_data = h->dev->device_address;
    fprintf(stderr, "fixture release %u\n", h->dev->device_address);
    return 0;
}
static int claim(struct libusb_device_handle *h, uint8_t n)
{
    return n == 0 && !driver(h, n) ? 0 : LIBUSB_ERROR_BUSY;
}
static int release(struct libusb_device_handle *h, uint8_t n) { return 0; }

static int alternate;
static int set_alt(struct libusb_device_handle *h, uint8_t n, uint8_t alt)
{
    if (n != 0 || alt > 1) return LIBUSB_ERROR_INVALID_PARAM;
    alternate = alt;
    return 0;
}
static int alloc_streams(struct libusb_device_handle *h, uint32_t count,
                         unsigned char *eps, int num_eps)
{
    if (alternate != 1 || count != 4 || num_eps != 3) return LIBUSB_ERROR_INVALID_PARAM;
    return (int)count;
}
static int free_streams(struct libusb_device_handle *h, unsigned char *eps, int n) { return 0; }

static unsigned char tag[4];
static enum { idle, data_in, status_in } phase;

static int submit(struct usbi_transfer *it)
{
    struct libusb_transfer *t = USBI_TRANSFER_TO_LIBUSB_TRANSFER(it);
    unsigned char *p = t->buffer;
    if (t->type == LIBUSB_TRANSFER_TYPE_CONTROL && t->length == 26 &&
        p[0] == 0x80 && p[1] == 6 && p[3] == 1) {
        memcpy(p + 8, &t->dev_handle->dev->device_descriptor, 18);
        it->transferred = 18;
        usbi_signal_transfer_completion(it);
        return 0;
    }
    if (alternate == 1) {
        uint32_t stream = libusb_transfer_get_stream_id(t);
        if (phase == idle && t->endpoint == 2 && t->length == 32 && p[0] == 1 &&
            p[2] == 0 && p[3] == 1 && p[16] == 0x28 && p[21] == 7 && p[24] == 1) {
            phase = data_in;
        } else if (phase == data_in && t->type == LIBUSB_TRANSFER_TYPE_BULK_STREAM &&
                   stream == 1 && t->endpoint == 0x81 && t->length == 512) {
            for (int i = 0; i < 512; i++) p[i] = (unsigned char)(i + t->dev_handle->dev->device_address);
            phase = status_in;
        } else if (phase == status_in && t->type == LIBUSB_TRANSFER_TYPE_BULK_STREAM &&
                   stream == 1 && t->endpoint == 0x83 && t->length == 16) {
            memset(p, 0, 16);
            p[0] = 3;  // Status IU, tag 1, SCSI GOOD
            p[3] = 1;
            phase = idle;
        } else {
            return LIBUSB_ERROR_IO;
        }
        it->transferred = t->length;
        usbi_signal_transfer_completion(it);
        return 0;
    }
    if (t->type != LIBUSB_TRANSFER_TYPE_BULK) return LIBUSB_ERROR_NOT_SUPPORTED;
    if (phase == idle && t->endpoint == 1 && t->length == 31 &&
        !memcmp(p, "USBC", 4) && p[15] == 0x28 && p[20] == 7 && p[23] == 1) {
        memcpy(tag, p + 4, 4);
        phase = data_in;
    } else if (phase == data_in && t->endpoint == 0x81 && t->length == 512) {
        for (int i = 0; i < 512; i++) p[i] = (unsigned char)(i + t->dev_handle->dev->device_address);
        phase = status_in;
    } else if (phase == status_in && t->endpoint == 0x81 && t->length == 13) {
        memcpy(p, "USBS", 4);
        memcpy(p + 4, tag, 4);
        memset(p + 8, 0, 5);
        phase = idle;
    } else {
        return LIBUSB_ERROR_IO;
    }
    it->transferred = t->length;
    usbi_signal_transfer_completion(it);
    return 0;
}

static int complete(struct usbi_transfer *it)
{
    return usbi_handle_transfer_completion(it, LIBUSB_TRANSFER_COMPLETED);
}

const struct usbi_os_backend usbi_backend = {
    .name = "Guesthouse in-memory USB fixture",
    .caps = USBI_CAP_SUPPORTS_DETACH_KERNEL_DRIVER,
    .init = start, .open = opened, .close = closed,
    .get_config_descriptor = config, .get_active_config_descriptor = active,
    .kernel_driver_active = driver, .detach_kernel_driver = detach, .attach_kernel_driver = restore,
    .claim_interface = claim, .release_interface = release, .set_interface_altsetting = set_alt,
    .alloc_streams = alloc_streams, .free_streams = free_streams,
    .submit_transfer = submit, .handle_transfer_completion = complete,
};

void usbi_get_monotonic_time(struct timespec *tp) { clock_gettime(CLOCK_MONOTONIC, tp); }
void usbi_get_real_time(struct timespec *tp) { clock_gettime(CLOCK_REALTIME, tp); }
