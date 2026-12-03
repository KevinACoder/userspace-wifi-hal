/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * Public surface of the POSIX libusb backend.  The HAL and the adapter
 * applications open the radio through these three calls; the device/endpoint
 * objects handed to the LinuxKPI USB engine stay private to the backend.
 */
#ifndef UWIFI_USB_LIBUSB_H
#define UWIFI_USB_LIBUSB_H

#include <stddef.h>
#include <stdint.h>

struct uwifi_libusb;
struct usb_interface;	/* LinuxKPI USB interface, <linux/usb.h> */

struct uwifi_libusb *uwifi_libusb_open(uint16_t vid, uint16_t pid,
    char *err, size_t errlen);
struct usb_interface *uwifi_libusb_interface(struct uwifi_libusb *usb);
void uwifi_libusb_close(struct uwifi_libusb *usb);

#endif /* UWIFI_USB_LIBUSB_H */