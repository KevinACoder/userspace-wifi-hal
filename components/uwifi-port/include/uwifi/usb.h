/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * USB seam used by the HAL.
 *
 * The reference backend is libusb (Linux and FreeBSD).  A future RTOS
 * backend is CherryUSB; the HAL only sees this struct.
 *
 * The HAL treats the device as "a vendor device with one bulk IN endpoint,
 * one bulk OUT endpoint and control transfers".  ZeroCD switching, interface
 * claiming and endpoint discovery are adapter policy; the seam exposes the
 * primitives, not the policy.
 */
#ifndef UWIFI_USB_H
#define UWIFI_USB_H

#include <stddef.h>
#include <stdint.h>

#include "types.h"

#ifdef __cplusplus
extern "C" {
#endif

struct uwifi_usb_dev;

struct uwifi_usb_match {
	uint16_t	vendor;
	uint16_t	product;
};

struct uwifi_usb_info {
	uint16_t	vendor;
	uint16_t	product;
	uint8_t		bus;
	uint8_t		address;
	uint8_t		configuration;
	char		path[64];	/* backend-specific, for logs only */
};

struct uwifi_urb;

/* Completion runs in the backend's event context and must not sleep. */
typedef void (*uwifi_urb_complete_fn)(struct uwifi_urb *urb);

struct uwifi_urb {
	void			*priv;
	uint8_t			endpoint;	/* 0x80 | ep for IN, ep for OUT */
	uint8_t			*data;
	size_t			length;
	size_t			actual_length;
	int			status;		/* 0 = ok, negative uwifi_err */
	uint32_t		flags;		/* adapter-specific */
	uwifi_urb_complete_fn	complete;
};

struct uwifi_usb_ops {
	/* Enumerate/claim the device matching `match`.  The backend may
	 * perform a ZeroCD persona switch before returning. */
	int	(*open)(void *ctx, const struct uwifi_usb_match *match,
			struct uwifi_usb_dev **out);
	void	(*close)(void *ctx, struct uwifi_usb_dev *dev);
	int	(*info)(void *ctx, struct uwifi_usb_dev *dev,
			struct uwifi_usb_info *out);

	int	(*claim_interface)(void *ctx, struct uwifi_usb_dev *dev,
			uint8_t interface, uint8_t alt_setting);
	int	(*release_interface)(void *ctx, struct uwifi_usb_dev *dev,
			uint8_t interface);
	int	(*reset)(void *ctx, struct uwifi_usb_dev *dev);

	/* Synchronous control transfer.  Returns bytes transferred or a
	 * negative uwifi_err. */
	int	(*control)(void *ctx, struct uwifi_usb_dev *dev,
			uint8_t request_type, uint8_t request,
			uint16_t value, uint16_t index, void *data,
			size_t length, unsigned int timeout_ms);

	/* Synchronous bulk transfer. */
	int	(*bulk_in)(void *ctx, struct uwifi_usb_dev *dev,
			uint8_t endpoint, void *data, size_t length,
			size_t *actual, unsigned int timeout_ms);
	int	(*bulk_out)(void *ctx, struct uwifi_usb_dev *dev,
			uint8_t endpoint, const void *data, size_t length,
			size_t *actual, unsigned int timeout_ms);

	/* Asynchronous bulk transfer ring used for RX. */
	int	(*submit_urb)(void *ctx, struct uwifi_usb_dev *dev,
			struct uwifi_urb *urb);
	int	(*cancel_urb)(void *ctx, struct uwifi_usb_dev *dev,
			struct uwifi_urb *urb);

	void	*ctx;
};

struct uwifi_usb {
	const struct uwifi_usb_ops	*ops;
	void				*ctx;
};

#ifdef __cplusplus
}
#endif

#endif /* UWIFI_USB_H */
