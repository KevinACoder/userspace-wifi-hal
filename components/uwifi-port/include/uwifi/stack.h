/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * The HAL <-> wireless-stack seam.
 *
 * Direction of every call:
 *
 *   HAL  -> stack : uwifi_stack_ops   (this is what the HAL calls)
 *   stack -> HAL : uwifi_hal_ops     (this is what the adapter calls)
 *
 * The HAL calls tx_frame() to put an MPDU on the air and scan_hint() while
 * the stack is scanning.  The adapter calls rx_frame() for every received
 * MPDU, set_channel() when the stack wants another channel, and
 * tx_status() when the hardware reports the fate of a previously submitted
 * frame.
 *
 * There is deliberately no auth/assoc/4-way/CCMP/rate-control entry: the
 * stack keeps all of that.  An adapter that needs to know the associated
 * station's address learns it from the MPDU headers, as a hardware driver
 * does.
 *
 * Both directions may be called from more than one thread.  Implementations
 * must not sleep inside the stack->HAL callbacks; the adapter may defer work.
 */
#ifndef UWIFI_STACK_H
#define UWIFI_STACK_H

#include "types.h"

#ifdef __cplusplus
extern "C" {
#endif

struct uwifi_stack;

/*
 * Implemented by the stack adapter, called by the HAL.
 */
struct uwifi_stack_ops {
	/* Put one MPDU on the air.  *cookie is opaque to the stack and is
	 * returned in tx_status(); it may be NULL.  Returns UWIFI_OK on
	 * accept, or a negative uwifi_err on failure. */
	int (*tx_frame)(void *ctx, const uint8_t *mpdu, size_t len,
			const struct uwifi_tx_info *info, uint64_t *cookie);

	/* The stack is starting/stopping a channel visit or a scan.  Advisory:
	 * the adapter may be unable to tune immediately (busy, off-channel). */
	int (*scan_hint)(void *ctx, enum uwifi_scan_event event, uint16_t freq);

	/* Ask the adapter to accept or drop certain received frame classes.
	 * filter is a bitmask owned by the adapter; 0 clears all filters. */
	int (*set_rx_filter)(void *ctx, uint32_t filter);
	void *ctx;
};

/*
 * Implemented by the HAL, called by the stack adapter.
 * All callbacks must be non-blocking and must copy the frame if they keep it.
 */
struct uwifi_hal_ops {
	/* Deliver one received MPDU.  Called from the adapter's RX context. */
	int (*rx_frame)(void *ctx, const uint8_t *mpdu, size_t len,
			const struct uwifi_rx_info *info);

	/* Tune the radio.  width is 0 (20 MHz), 1 (40 MHz), 2 (80 MHz). */
	int (*set_channel)(void *ctx, uint16_t freq, uint8_t width);

	/* Hardware TX result for a cookie returned by tx_frame(). */
	int (*tx_status)(void *ctx, uint64_t cookie, int acked,
			 uint8_t retries);

	void *ctx;
};

/*
 * A composed stack: one ops pair and one HAL ops pair.  The adapter owns the
 * structure; the HAL only borrows it.
 */
struct uwifi_stack {
	const struct uwifi_stack_ops	*ops;
	const struct uwifi_hal_ops	*hal;
	void				*hal_ctx;
};

#ifdef __cplusplus
}
#endif

#endif /* UWIFI_STACK_H */
