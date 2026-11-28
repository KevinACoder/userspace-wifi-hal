/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * userspace-wifi-hal: shared types for the HAL / stack seam.
 *
 * The HAL owns the chip and the air; the wireless stack (Linux mac80211,
 * FreeBSD net80211) owns MLME, crypto and rate control.  Nothing in this
 * header carries a crypto key, a station state machine or a rate-control
 * decision: those belong to the stack.
 */
#ifndef UWIFI_TYPES_H
#define UWIFI_TYPES_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define UWIFI_ETH_ALEN		6

/* Largest MPDU the seam will carry.  A-MPDU aggregation, if a later
 * adapter supports it, is expressed by the adapter, not by this limit. */
#define UWIFI_MAX_FRAME_LEN	4096

/* tx_info.flags */
#define UWIFI_TX_F_NOACK	0x0001	/* do not wait for an ACK */
#define UWIFI_TX_F_MGMT		0x0002	/* management frame */
#define UWIFI_TX_F_PS		0x0004	/* power-save delivery */

/* rx_info.flags */
#define UWIFI_RX_F_FCS_OK	0x0001	/* FCS checked by the hardware */
#define UWIFI_RX_F_MGMT		0x0002	/* management frame */
#define UWIFI_RX_F_MORE		0x0004	/* part of an aggregate */

/* Stack-side scan lifecycle.  The HAL only tunes; it does not scan. */
enum uwifi_scan_event {
	UWIFI_SCAN_START = 0,
	UWIFI_SCAN_CURCHAN = 1,
	UWIFI_SCAN_END = 2,
};

struct uwifi_tx_info {
	uint16_t	freq;	/* MHz; 0 = adapter's current channel */
	uint8_t		rate;	/* 0 = let the hardware/stack pick */
	uint8_t		flags;	/* UWIFI_TX_F_* */
};

struct uwifi_rx_info {
	uint16_t	freq;	/* MHz */
	int8_t		rssi;	/* dBm */
	int8_t		nf;	/* dBm noise floor */
	uint8_t		flags;	/* UWIFI_RX_F_* */
};

/* Return codes.  Positive values are adapter-specific and must be
 * documented by the adapter; the seam only standardises the negatives. */
enum uwifi_err {
	UWIFI_OK		= 0,
	UWIFI_ERR_INVAL		= -1,
	UWIFI_ERR_NOMEM		= -2,
	UWIFI_ERR_IO		= -3,
	UWIFI_ERR_TIMEOUT	= -4,
	UWIFI_ERR_BUSY		= -5,
	UWIFI_ERR_NOTSUPP	= -6,
	UWIFI_ERR_NOENT		= -7,
	UWIFI_ERR_STATE		= -8,
};

#ifdef __cplusplus
}
#endif

#endif /* UWIFI_TYPES_H */
