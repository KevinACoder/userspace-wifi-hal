/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * libusb backend for the imported LinuxKPI USB engine.
 *
 * The engine is the adapter-neutral URB core (linuxkpi_usb.c); this file is
 * one adapter.  It maps the seam's three operations onto libusb, and it also
 * constructs the minimal Linux USB device/interface/endpoint objects the
 * rtw88 probe expects from a host controller.
 *
 * The device objects are built from libusb's descriptors, not from a kernel
 * hub: the single adapter is opened by VID/PID, the WiFi interface (the one
 * with the bulk IN/OUT pair) is claimed, and the endpoints are registered with
 * the engine's hub-port object.
 */
#include <errno.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <libusb-1.0/libusb.h>

#include <linux/usb.h>

#include "lkpi_usb_backend.h"
#include "linuxkpi_usb.h"

/* usleep() is not declared under strict POSIX on FreeBSD; the backend only
 * needs millisecond sleeps. */
static void
uwifi_sleep_ms(unsigned int ms)
{
	struct timespec ts;

	ts.tv_sec = ms / 1000u;
	ts.tv_nsec = (long)(ms % 1000u) * 1000000L;
	(void)nanosleep(&ts, NULL);
}

/* ------------------------------------------------------------------ */
/* objects handed to the engine                                        */
/* ------------------------------------------------------------------ */

struct uwifi_libusb_ep {
	uint8_t		addr;	/* bEndpointAddress, 0 for ep0 */
	uint8_t		type;	/* USB_ENDPOINT_XFER_* */
	uint8_t		maxp_hi;	/* high-bandwidth companion, unused */
};

struct uwifi_libusb_dev {
	libusb_context		*libusb;
	libusb_device_handle	*handle;
	uint8_t			interface;
	uint8_t			config_value;
	uint16_t		vid;
	uint16_t		pid;
};

#define UWIFI_MAX_EPS	8

struct uwifi_libusb {
	struct uwifi_libusb_dev	dev;
	struct lkpi_usb_be_hubport hport;
	struct lkpi_usb_be_ep	ep0;
	struct uwifi_libusb_ep	ep0_ctx;
	struct lkpi_usb_be_ep	eps[UWIFI_MAX_EPS];
	struct uwifi_libusb_ep	ep_ctx[UWIFI_MAX_EPS];

	struct usb_device	udev;
	struct usb_interface	intf;
	struct usb_host_interface alt;
	struct usb_host_endpoint heps[UWIFI_MAX_EPS];
	struct usb_host_config	config;

	pthread_t		event_thread;
	int			event_thread_started;
	volatile int		stop;
};

static struct uwifi_libusb *g_uwifi_usb;

/* ------------------------------------------------------------------ */
/* error mapping                                                       */
/* ------------------------------------------------------------------ */

static int
map_libusb_error(int rc)
{
	switch (rc) {
	case LIBUSB_SUCCESS:
		return 0;
	case LIBUSB_ERROR_NO_MEM:
		return -LKPI_USB_BE_ERR_NOMEM;
	case LIBUSB_ERROR_INVALID_PARAM:
		return -LKPI_USB_BE_ERR_INVAL;
	case LIBUSB_ERROR_NO_DEVICE:
	case LIBUSB_ERROR_NOT_FOUND:
		return -LKPI_USB_BE_ERR_NODEV;
	case LIBUSB_ERROR_NOT_SUPPORTED:
		return -LKPI_USB_BE_ERR_NOTSUPP;
	case LIBUSB_ERROR_BUSY:
		return -LKPI_USB_BE_ERR_BUSY;
	case LIBUSB_ERROR_TIMEOUT:
		return -LKPI_USB_BE_ERR_TIMEOUT;
	case LIBUSB_ERROR_PIPE:
	case LIBUSB_ERROR_OVERFLOW:
		return -LKPI_USB_BE_ERR_STALL;
	case LIBUSB_ERROR_NO_MEM + 1000:
		return -LKPI_USB_BE_ERR_NOMEM;
	case LIBUSB_ERROR_IO:
	case LIBUSB_ERROR_INTERRUPTED:
	case LIBUSB_ERROR_OTHER:
	default:
		return -LKPI_USB_BE_ERR_IO;
	}
}

static int
map_transfer_status(enum libusb_transfer_status st)
{
	switch (st) {
	case LIBUSB_TRANSFER_COMPLETED:
		return 0;
	case LIBUSB_TRANSFER_TIMED_OUT:
		return -LKPI_USB_BE_ERR_TIMEOUT;
	case LIBUSB_TRANSFER_CANCELLED:
		return -LKPI_USB_BE_ERR_CANCELLED;
	case LIBUSB_TRANSFER_STALL:
	case LIBUSB_TRANSFER_OVERFLOW:
		return -LKPI_USB_BE_ERR_STALL;
	case LIBUSB_TRANSFER_NO_DEVICE:
		return -LKPI_USB_BE_ERR_NODEV;
	case LIBUSB_TRANSFER_ERROR:
	default:
		return -LKPI_USB_BE_ERR_IO;
	}
}

/* ------------------------------------------------------------------ */
/* asynchronous transfers                                              */
/* ------------------------------------------------------------------ */

struct uwifi_libusb_xfer {
	struct lkpi_usb_be_urb	*be;
	struct libusb_transfer	*xfer;
	struct uwifi_libusb	*usb;
};

static void LIBUSB_CALL
xfer_complete(struct libusb_transfer *xfer)
{
	struct uwifi_libusb_xfer *x = xfer->user_data;
	struct lkpi_usb_be_urb *be = x->be;
	int nbytes = (int)xfer->actual_length;

	if (be != NULL) {
		be->actual_length = xfer->actual_length;
		be->errorcode = map_transfer_status(xfer->status);
		be->hcpriv = NULL;
		if (be->complete != NULL)
			be->complete(be->arg, nbytes);
	}
	libusb_free_transfer(xfer);
	free(x);
}

/* ------------------------------------------------------------------ */
/* the seam                                                            */
/* ------------------------------------------------------------------ */

static int
uwifi_libusb_submit_urb(void *ctx, struct lkpi_usb_be_urb *be)
{
	struct uwifi_libusb *usb = ctx;
	struct uwifi_libusb_ep *ep;
	int rc;

	if (usb == NULL || be == NULL || be->ep == NULL)
		return -LKPI_USB_BE_ERR_INVAL;
	ep = be->ep->hcpriv;
	if (ep == NULL)
		return -LKPI_USB_BE_ERR_INVAL;

	/* Control transfers the engine stages through the sync lane; an async
	 * control URB is served synchronously here (the driver's control path
	 * uses usb_control_msg, not this lane). */
	if (be->setup != NULL && ep->type == USB_ENDPOINT_XFER_CONTROL) {
		const struct lkpi_usb_setup_packet *s = be->setup;

		rc = libusb_control_transfer(usb->dev.handle,
		    s->bmRequestType, s->bRequest, s->wValue, s->wIndex,
		    be->transfer_buffer, s->wLength, 5000);
		be->actual_length = rc > 0 ? (u32)rc : 0;
		be->errorcode = rc >= 0 ? 0 : map_libusb_error(rc);
		if (be->complete != NULL) {
			/* async control URB (the driver's usb_control_msg wait):
			 * the result is delivered through the engine's completion
			 * instead of the submit return */
			be->complete(be->arg,
			    rc > 0 ? rc : 0);
			return 0;
		}
		return rc >= 0 ? 0 : be->errorcode;
	}

	/* Synchronous lane: the caller blocks for the result. */
	if (be->timeout != 0) {
		int actual = 0;
		unsigned char *buf = be->transfer_buffer;

		if (ep->type == USB_ENDPOINT_XFER_INT) {
			rc = libusb_interrupt_transfer(usb->dev.handle, ep->addr,
			    buf, (int)be->transfer_buffer_length, &actual,
			    (int)be->timeout);
		} else {
			rc = libusb_bulk_transfer(usb->dev.handle, ep->addr,
			    buf, (int)be->transfer_buffer_length, &actual,
			    (int)be->timeout);
		}
		be->actual_length = actual > 0 ? (size_t)actual : 0;
		be->errorcode = rc >= 0 ? 0 : map_libusb_error(rc);
		return rc >= 0 ? 0 : be->errorcode;
	}

	/* Asynchronous bulk/interrupt lane. */
	{
		struct uwifi_libusb_xfer *x;
		struct libusb_transfer *xfer;

		x = calloc(1, sizeof(*x));
		if (x == NULL)
			return -LKPI_USB_BE_ERR_NOMEM;
		xfer = libusb_alloc_transfer(0);
		if (xfer == NULL) {
			free(x);
			return -LKPI_USB_BE_ERR_NOMEM;
		}
		x->be = be;
		x->xfer = xfer;
		x->usb = usb;
		if (ep->type == USB_ENDPOINT_XFER_INT) {
			libusb_fill_interrupt_transfer(xfer, usb->dev.handle,
			    ep->addr, be->transfer_buffer,
			    (int)be->transfer_buffer_length, xfer_complete,
			    x, 0);
		} else {
			libusb_fill_bulk_transfer(xfer, usb->dev.handle,
			    ep->addr, be->transfer_buffer,
			    (int)be->transfer_buffer_length, xfer_complete,
			    x, 0);
		}
		be->hcpriv = x;
		rc = libusb_submit_transfer(xfer);
		if (rc != 0) {
			be->hcpriv = NULL;
			libusb_free_transfer(xfer);
			free(x);
			be->errorcode = map_libusb_error(rc);
			return be->errorcode;
		}
	}
	return 0;
}

static int
uwifi_libusb_kill_urb(void *ctx, struct lkpi_usb_be_urb *be)
{
	struct uwifi_libusb_xfer *x;

	(void)ctx;
	if (be == NULL)
		return -LKPI_USB_BE_ERR_INVAL;
	x = be->hcpriv;
	if (x == NULL)
		return 0;	/* nothing owned, nothing to cancel */
	return libusb_cancel_transfer(x->xfer) == 0 ? 0 :
	    -LKPI_USB_BE_ERR_NODEV;
}

static int
uwifi_libusb_control_transfer(void *ctx, struct lkpi_usb_be_hubport *port,
    const struct lkpi_usb_setup_packet *setup, void *buffer)
{
	struct uwifi_libusb *usb = ctx;
	int rc;

	(void)port;
	if (usb == NULL || setup == NULL)
		return -LKPI_USB_BE_ERR_INVAL;
	rc = libusb_control_transfer(usb->dev.handle, setup->bmRequestType,
	    setup->bRequest, setup->wValue, setup->wIndex, buffer,
	    setup->wLength, 5000);
	if (rc < 0)
		return map_libusb_error(rc);
	if (setup->wLength != 0 && rc != setup->wLength)
		return -LKPI_USB_BE_ERR_SHORT;
	return 0;
}

/*
 * The engine's async completions are the "controller interrupt".  A
 * dedicated event thread is that interrupt: it is cheaper and less timing
 * dependent than making the engine's drain thread poll the libusb context.
 */
static void *
uwifi_libusb_event_thread(void *arg)
{
	struct uwifi_libusb *usb = arg;

	while (!usb->stop) {
		struct timeval tv = { 0, 200000 };

		(void)libusb_handle_events_timeout(usb->dev.libusb, &tv);
	}
	return NULL;
}

static const struct lkpi_usb_be_ops uwifi_libusb_ops = {
	.submit_urb = uwifi_libusb_submit_urb,
	.kill_urb = uwifi_libusb_kill_urb,
	.control_transfer = uwifi_libusb_control_transfer,
	.poll = NULL,	/* the event thread is the completion source */
};

/* ------------------------------------------------------------------ */
/* ZeroCD persona switch and device construction                       */
/* ------------------------------------------------------------------ */

#define UWIFI_ZEROCD_VID	0x0bda
#define UWIFI_ZEROCD_PID	0x1a2b
#define UWIFI_WIFI_VID		0x0bda
#define UWIFI_WIFI_PID		0xc820

static int
libusb_find(libusb_context *ctx, uint16_t vid, uint16_t pid,
    libusb_device **out_dev)
{
	libusb_device **list;
	ssize_t n;
	ssize_t i;

	n = libusb_get_device_list(ctx, &list);
	if (n < 0)
		return (int)n;
	for (i = 0; i < n; i++) {
		struct libusb_device_descriptor d;

		if (libusb_get_device_descriptor(list[i], &d) != 0)
			continue;
		if (d.idVendor == vid && d.idProduct == pid) {
			*out_dev = list[i];
			libusb_ref_device(*out_dev);
			libusb_free_device_list(list, 1);
			return 0;
		}
	}
	libusb_free_device_list(list, 1);
	return LIBUSB_ERROR_NOT_FOUND;
}

/*
 * The RTL8821CU arrives as a mass-storage "ZeroCD" device.  Send the SCSI
 * START/STOP UNIT with LoEj=1 and read the 13-byte CSW; the device
 * re-enumerates as the WiFi persona.
 */
static int
zerocd_switch(libusb_context *ctx)
{
	static const unsigned char cbw[31] = {
		0x55, 0x53, 0x42, 0x43,		/* USBC */
		0x12, 0x34, 0x56, 0x78,		/* tag */
		0x00, 0x00, 0x00, 0x00,		/* length */
		0x00,				/* flags: OUT */
		0x00,				/* LUN */
		0x06,				/* CBWCB length */
		0x1b, 0x00, 0x00, 0x00, 0x02, 0x00,	/* START STOP */
		0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
		0x00, 0x00,
	};
	libusb_device *dev = NULL;
	libusb_device_handle *h = NULL;
	unsigned char csw[13];
	int rc;
	int sent = 0;

	if (libusb_find(ctx, UWIFI_ZEROCD_VID, UWIFI_ZEROCD_PID, &dev) != 0)
		return 0;	/* already switched or absent */
	rc = libusb_open(dev, &h);
	libusb_unref_device(dev);
	if (rc != 0)
		return rc;
	(void)libusb_set_auto_detach_kernel_driver(h, 1);
	if (libusb_claim_interface(h, 0) == 0) {
		/* first bulk-OUT endpoint of the mass-storage interface */
		struct libusb_config_descriptor *cfg = NULL;

		if (libusb_get_active_config_descriptor(
		    libusb_get_device(h), &cfg) == 0) {
			uint8_t out_ep = 0, in_ep = 0;
			const struct libusb_interface *itf;
			const struct libusb_interface_descriptor *alt;
			int e;

			itf = &cfg->interface[0];
			alt = &itf->altsetting[0];
			for (e = 0; e < alt->bNumEndpoints; e++) {
				uint8_t addr = alt->endpoint[e].
				    bEndpointAddress;
				uint8_t type = alt->endpoint[e].
				    bmAttributes & 0x03;

				if (type != LIBUSB_TRANSFER_TYPE_BULK)
					continue;
				if ((addr & LIBUSB_ENDPOINT_DIR_MASK) ==
				    LIBUSB_ENDPOINT_OUT)
					out_ep = addr;
				else
					in_ep = addr;
			}
			if (in_ep == 0 && out_ep != 0)
				in_ep = out_ep | LIBUSB_ENDPOINT_IN;
			if (out_ep != 0 && in_ep != 0) {
				int actual = 0;

				/* The status stage is not optional: the
				 * device does not flip until the 13-byte CSW
				 * has been consumed. */
				rc = libusb_bulk_transfer(h, out_ep,
				    (unsigned char *)cbw, sizeof(cbw),
				    &actual, 1000);
				if (rc == 0 && actual == (int)sizeof(cbw)) {
					(void)libusb_bulk_transfer(h, in_ep,
					    csw, sizeof(csw), &actual, 1000);
					sent = 1;
				}
			}
			libusb_free_config_descriptor(cfg);
		}
		libusb_release_interface(h, 0);
	}
	libusb_close(h);
	if (sent)
		uwifi_sleep_ms(1500);
	return sent ? 0 : LIBUSB_ERROR_OTHER;
}

static uint8_t
map_speed(enum libusb_speed speed)
{
	switch (speed) {
	case LIBUSB_SPEED_LOW:
		return USB_SPEED_LOW;
	case LIBUSB_SPEED_FULL:
		return USB_SPEED_FULL;
	case LIBUSB_SPEED_HIGH:
		return USB_SPEED_HIGH;
	case LIBUSB_SPEED_SUPER:
		return USB_SPEED_SUPER;
	case LIBUSB_SPEED_SUPER_PLUS:
		return USB_SPEED_SUPER_PLUS;
	case LIBUSB_SPEED_UNKNOWN:
	default:
		return USB_SPEED_UNKNOWN;
	}
}

static int
build_kernel_device(struct uwifi_libusb *usb, libusb_device *ldev)
{
	struct libusb_config_descriptor *cfg = NULL;
	const struct libusb_interface *itf = NULL;
	const struct libusb_interface_descriptor *alt = NULL;
	struct libusb_device_descriptor dd;
	int found = 0;
	int i, e;
	int rc;

	rc = libusb_get_device_descriptor(ldev, &dd);
	if (rc != 0)
		return rc;
	rc = libusb_get_active_config_descriptor(ldev, &cfg);
	if (rc != 0)
		return rc;

	for (i = 0; i < (int)cfg->bNumInterfaces; i++) {
		const struct libusb_interface *candidate = &cfg->interface[i];
		const struct libusb_interface_descriptor *a =
		    &candidate->altsetting[0];
		int bulk_in = 0, bulk_out = 0;
		int preferred = (a->bInterfaceNumber == 2);

		for (e = 0; e < a->bNumEndpoints; e++) {
			if ((a->endpoint[e].bmAttributes & 0x03) !=
			    LIBUSB_TRANSFER_TYPE_BULK)
				continue;
			if (a->endpoint[e].bEndpointAddress &
			    LIBUSB_ENDPOINT_IN)
				bulk_in++;
			else
				bulk_out++;
		}
		if (bulk_in && bulk_out) {
			if (!found || preferred) {
				itf = candidate;
				alt = a;
				found = 1;
			}
			if (preferred)
				break;
		}
	}
	if (!found) {
		libusb_free_config_descriptor(cfg);
		return LIBUSB_ERROR_NOT_FOUND;
	}

	memset(&usb->udev, 0, sizeof(usb->udev));
	memset(&usb->intf, 0, sizeof(usb->intf));
	memset(&usb->alt, 0, sizeof(usb->alt));
	memset(&usb->config, 0, sizeof(usb->config));
	memset(usb->heps, 0, sizeof(usb->heps));
	memset(usb->eps, 0, sizeof(usb->eps));
	memset(usb->ep_ctx, 0, sizeof(usb->ep_ctx));

	usb->config.desc.bLength = cfg->bLength;
	usb->config.desc.bDescriptorType = cfg->bDescriptorType;
	usb->config.desc.bNumInterfaces = cfg->bNumInterfaces;
	usb->config.desc.bConfigurationValue = cfg->bConfigurationValue;
	usb->config.desc.bmAttributes = cfg->bmAttributes;
	usb->config.desc.bMaxPower = cfg->MaxPower;

	usb->alt.desc.bInterfaceNumber = alt->bInterfaceNumber;
	usb->alt.desc.bAlternateSetting = alt->bAlternateSetting;
	usb->alt.desc.bNumEndpoints = alt->bNumEndpoints;
	usb->alt.desc.bInterfaceClass = alt->bInterfaceClass;
	usb->alt.desc.bInterfaceSubClass = alt->bInterfaceSubClass;
	usb->alt.desc.bInterfaceProtocol = alt->bInterfaceProtocol;
	usb->alt.num_endpoints = alt->bNumEndpoints;
	usb->alt.endpoint = usb->heps;

	for (e = 0; e < alt->bNumEndpoints && e < UWIFI_MAX_EPS; e++) {
		usb->heps[e].desc.bLength = alt->endpoint[e].bLength;
		usb->heps[e].desc.bDescriptorType =
		    alt->endpoint[e].bDescriptorType;
		usb->heps[e].desc.bEndpointAddress =
		    alt->endpoint[e].bEndpointAddress;
		usb->heps[e].desc.bmAttributes =
		    alt->endpoint[e].bmAttributes;
		usb->heps[e].desc.wMaxPacketSize =
		    alt->endpoint[e].wMaxPacketSize;
		usb->heps[e].desc.bInterval = alt->endpoint[e].bInterval;
		usb->heps[e].hcpriv = &usb->eps[e];
		usb->ep_ctx[e].addr = alt->endpoint[e].bEndpointAddress;
		usb->ep_ctx[e].type = alt->endpoint[e].bmAttributes & 0x03;
		usb->eps[e].hcpriv = &usb->ep_ctx[e];
		usb->eps[e].data_toggle = 0;
	}

	usb->udev.descriptor.bLength = dd.bLength;
	usb->udev.descriptor.bDescriptorType = dd.bDescriptorType;
	usb->udev.descriptor.bcdUSB = dd.bcdUSB;
	usb->udev.descriptor.bDeviceClass = dd.bDeviceClass;
	usb->udev.descriptor.bDeviceSubClass = dd.bDeviceSubClass;
	usb->udev.descriptor.bDeviceProtocol = dd.bDeviceProtocol;
	usb->udev.descriptor.bMaxPacketSize0 = dd.bMaxPacketSize0;
	usb->udev.descriptor.idVendor = dd.idVendor;
	usb->udev.descriptor.idProduct = dd.idProduct;
	usb->udev.descriptor.bcdDevice = dd.bcdDevice;
	usb->udev.descriptor.iManufacturer = dd.iManufacturer;
	usb->udev.descriptor.iProduct = dd.iProduct;
	usb->udev.descriptor.iSerialNumber = dd.iSerialNumber;
	usb->udev.descriptor.bNumConfigurations = dd.bNumConfigurations;
	usb->udev.speed = map_speed(libusb_get_device_speed(ldev));
	usb->udev.devnum = libusb_get_device_address(ldev);
	usb->udev.state = USB_STATE_CONFIGURED;
	usb->udev.actconfig = &usb->config;
	usb->udev._hport = &usb->hport;
	usb->udev._intf = &usb->intf;
	usb->udev._vendor = dd.idVendor;
	usb->udev._product = dd.idProduct;

	usb->intf.cur_altsetting = &usb->alt;
	usb->intf.altsetting = &usb->alt;
	usb->intf.num_altsetting = 1;
	usb->intf.udev = &usb->udev;
	usb->intf.claimed = true;

	usb->hport.hcpriv = &usb->dev;
	usb->hport.port = 1;
	usb->ep0_ctx.addr = 0;
	usb->ep0_ctx.type = USB_ENDPOINT_XFER_CONTROL;
	usb->ep0.hcpriv = &usb->ep0_ctx;
	usb->hport.ep0 = usb->ep0;

	usb->dev.interface = alt->bInterfaceNumber;
	usb->dev.config_value = cfg->bConfigurationValue;
	usb->dev.vid = dd.idVendor;
	usb->dev.pid = dd.idProduct;

	{
		int k;

		fprintf(stderr, "usb: interface %u alt %u endpoints %u:",
		    alt->bInterfaceNumber, alt->bAlternateSetting,
		    alt->bNumEndpoints);
		for (k = 0; k < alt->bNumEndpoints; k++)
			fprintf(stderr, " 0x%02x/%u",
			    alt->endpoint[k].bEndpointAddress,
			    alt->endpoint[k].bmAttributes & 0x03);
		fprintf(stderr, "\n");
	}

	libusb_free_config_descriptor(cfg);
	return 0;
}

/* ------------------------------------------------------------------ */
/* public API                                                          */
/* ------------------------------------------------------------------ */

struct uwifi_libusb *
uwifi_libusb_open(uint16_t vid, uint16_t pid, char *err, size_t errlen)
{
	struct uwifi_libusb *usb;
	libusb_device *ldev = NULL;
	libusb_device_handle *handle = NULL;
	int rc;
	int i;

	usb = calloc(1, sizeof(*usb));
	if (usb == NULL) {
		snprintf(err, errlen, "out of memory");
		return NULL;
	}
	rc = libusb_init(&usb->dev.libusb);
	if (rc != 0) {
		snprintf(err, errlen, "libusb_init: %s",
		    libusb_error_name(rc));
		free(usb);
		return NULL;
	}
	if (libusb_find(usb->dev.libusb, UWIFI_WIFI_VID, pid, &ldev) != 0) {
		rc = zerocd_switch(usb->dev.libusb);
		if (rc != 0) {
			snprintf(err, errlen,
			    "device %04x:%04x not found (ZeroCD switch rc=%d)",
			    vid, pid, rc);
			libusb_exit(usb->dev.libusb);
			free(usb);
			return NULL;
		}
		for (i = 0; i < 20; i++) {
			if (libusb_find(usb->dev.libusb, UWIFI_WIFI_VID, pid,
			    &ldev) == 0)
				break;
			uwifi_sleep_ms(150);
		}
		if (ldev == NULL) {
			snprintf(err, errlen,
			    "device did not re-enumerate as %04x:%04x",
			    vid, pid);
			libusb_exit(usb->dev.libusb);
			free(usb);
			return NULL;
		}
	}
	rc = libusb_open(ldev, &handle);
	libusb_unref_device(ldev);
	if (rc != 0) {
		snprintf(err, errlen, "libusb_open: %s",
		    libusb_error_name(rc));
		libusb_exit(usb->dev.libusb);
		free(usb);
		return NULL;
	}
	usb->dev.handle = handle;
	(void)libusb_set_auto_detach_kernel_driver(handle, 1);

	rc = build_kernel_device(usb,
	    libusb_get_device(handle));
	if (rc != 0) {
		snprintf(err, errlen, "no WiFi interface with bulk endpoints");
		libusb_close(handle);
		libusb_exit(usb->dev.libusb);
		free(usb);
		return NULL;
	}
	rc = libusb_claim_interface(handle, usb->dev.interface);
	if (rc != 0) {
		snprintf(err, errlen, "claim interface %u: %s",
		    usb->dev.interface, libusb_error_name(rc));
		libusb_close(handle);
		libusb_exit(usb->dev.libusb);
		free(usb);
		return NULL;
	}

	lkpi_usb_be_register(&uwifi_libusb_ops, usb);
	/* The POSIX backend completes asynchronously; the engine's default is
	 * the RTOS blocking lane, which never runs the driver's URB callbacks
	 * (no TX status, RX URBs time out).  Flip it before the probe. */
	lkpi_usb_force_sync_set(false);
	usb->stop = 0;
	if (pthread_create(&usb->event_thread, NULL,
	    uwifi_libusb_event_thread, usb) != 0) {
		snprintf(err, errlen, "cannot start libusb event thread");
		libusb_release_interface(handle, usb->dev.interface);
		libusb_close(handle);
		libusb_exit(usb->dev.libusb);
		free(usb);
		return NULL;
	}
	usb->event_thread_started = 1;
	g_uwifi_usb = usb;
	return usb;
}

struct usb_interface *
uwifi_libusb_interface(struct uwifi_libusb *usb)
{
	return &usb->intf;
}

void
uwifi_libusb_close(struct uwifi_libusb *usb)
{
	if (usb == NULL)
		return;
	if (usb->event_thread_started) {
		usb->stop = 1;
		pthread_join(usb->event_thread, NULL);
		usb->event_thread_started = 0;
	}
	if (usb->dev.handle != NULL) {
		libusb_release_interface(usb->dev.handle, usb->dev.interface);
		libusb_close(usb->dev.handle);
	}
	if (usb->dev.libusb != NULL)
		libusb_exit(usb->dev.libusb);
	g_uwifi_usb = NULL;
	free(usb);
}
