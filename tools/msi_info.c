// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Erik Thiart
#define _DEFAULT_SOURCE   /* usleep, getopt, clock_gettime with -std=c11 on glibc */
/*
 * msi_info - dump the USB descriptors of attached MSi2500 based receivers.
 *
 * Read-only: opens no interface, sends no vendor requests.
 */
#include <stdio.h>
#include <libusb.h>

static const char *xfer_type(uint8_t attr)
{
    switch (attr & 0x03) {
    case LIBUSB_TRANSFER_TYPE_CONTROL:     return "control";
    case LIBUSB_TRANSFER_TYPE_ISOCHRONOUS: return "isochronous";
    case LIBUSB_TRANSFER_TYPE_BULK:        return "bulk";
    default:                               return "interrupt";
    }
}

int main(void)
{
    libusb_context *ctx = NULL;
    libusb_device **list = NULL;
    int found = 0;

    if (libusb_init(&ctx) != 0) {
        fprintf(stderr, "libusb_init failed\n");
        return 1;
    }

    ssize_t n = libusb_get_device_list(ctx, &list);
    for (ssize_t i = 0; i < n; i++) {
        struct libusb_device_descriptor dd;
        if (libusb_get_device_descriptor(list[i], &dd) != 0)
            continue;
        if (!(dd.idVendor == 0x1df7 && dd.idProduct == 0x2500))
            continue;
        found++;

        printf("Device %04x:%04x  bus %u addr %u  speed %d\n",
               dd.idVendor, dd.idProduct,
               libusb_get_bus_number(list[i]),
               libusb_get_device_address(list[i]),
               libusb_get_device_speed(list[i]));
        printf("  bcdUSB %04x  bcdDevice %04x  class %02x/%02x/%02x  ep0 %u\n",
               dd.bcdUSB, dd.bcdDevice, dd.bDeviceClass,
               dd.bDeviceSubClass, dd.bDeviceProtocol, dd.bMaxPacketSize0);
        printf("  strings: manufacturer %u  product %u  serial %u\n",
               dd.iManufacturer, dd.iProduct, dd.iSerialNumber);

        for (uint8_t c = 0; c < dd.bNumConfigurations; c++) {
            struct libusb_config_descriptor *cfg;
            if (libusb_get_config_descriptor(list[i], c, &cfg) != 0)
                continue;
            printf("  config %u: %u interface(s), maxpower %u mA, attrs %02x\n",
                   cfg->bConfigurationValue, cfg->bNumInterfaces,
                   cfg->MaxPower * 2, cfg->bmAttributes);
            for (int k = 0; k < cfg->bNumInterfaces; k++) {
                const struct libusb_interface *itf = &cfg->interface[k];
                for (int a = 0; a < itf->num_altsetting; a++) {
                    const struct libusb_interface_descriptor *id = &itf->altsetting[a];
                    printf("    interface %u alt %u: class %02x/%02x/%02x, %u endpoint(s)\n",
                           id->bInterfaceNumber, id->bAlternateSetting,
                           id->bInterfaceClass, id->bInterfaceSubClass,
                           id->bInterfaceProtocol, id->bNumEndpoints);
                    for (int e = 0; e < id->bNumEndpoints; e++) {
                        const struct libusb_endpoint_descriptor *ep = &id->endpoint[e];
                        unsigned mps = ep->wMaxPacketSize & 0x7ff;
                        unsigned mult = ((ep->wMaxPacketSize >> 11) & 0x3) + 1;
                        printf("      ep %02x %-11s wMaxPacketSize 0x%04x (%u x %u bytes) interval %u\n",
                               ep->bEndpointAddress, xfer_type(ep->bmAttributes),
                               ep->wMaxPacketSize, mult, mps, ep->bInterval);
                    }
                }
            }
            libusb_free_config_descriptor(cfg);
        }
    }

    if (!found)
        printf("No MSi2500 device (1df7:2500) found\n");

    libusb_free_device_list(list, 1);
    libusb_exit(ctx);
    return found ? 0 : 2;
}
