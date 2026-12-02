/* SPDX-License-Identifier: BSD-3-Clause */
/* Userspace client of the "uwifi" generic-netlink frame tunnel. */
#ifndef UWIFI_GENL_CLIENT_H
#define UWIFI_GENL_CLIENT_H

#include <stddef.h>
#include <stdint.h>

#include "uwifi_genl.h"

struct uwifi_genl;

/*
 * Receive-path counters.  A single recv(2) can carry several netlink
 * messages; recv_batches/multi_batches/max_batch make the batching visible so
 * "kernel sent N events but the bridge saw fewer" can be attributed to the
 * writer, the socket buffer or the parser instead of guessed.
 */
struct uwifi_genl_stats {
	uint64_t	recv_calls;	/* recv(2) calls */
	uint64_t	recv_batches;	/* successful recv batches */
	uint64_t	multi_batches;	/* batches with more than one message */
	uint64_t	max_batch;	/* largest message count in one batch */
	uint64_t	ev_recv;	/* events returned to the caller */
	uint64_t	parse_err;	/* malformed / overlong messages */
	uint64_t	recv_err;	/* recv(2) errors */
	uint64_t	skipped;	/* acks / foreign-family messages */
	int		rcvbuf;		/* actual SO_RCVBUF, -1 if unknown */
};

struct uwifi_genl_event {
	uint8_t		cmd;
	const void	*frame;		/* borrowed until the next recv */
	size_t		frame_len;
	uint64_t	cookie;
	uint32_t	freq;
	uint32_t	flags;
	uint32_t	dwell;
	uint16_t	rate;
	uint16_t	aid;
	uint16_t	sta_rates;	/* STA_ADD: mac80211 supp_rates bitmask */
	uint16_t	ht_cap;		/* STA_ADD: IEEE80211_HT_CAP_* */
	uint32_t	ht_mcs;		/* STA_ADD: MCS rx_mask, bit n = MCS n */
	uint8_t		ht_param;	/* STA_ADD: ni_htparam */
	uint8_t		vif_type;
	uint8_t		state;
	uint8_t		mac[6];
	uint8_t		bssid[6];
	/* version 4 */
	uint8_t		tid;		/* TX: QoS TID; BA: the session's TID */
	uint8_t		ba_op;		/* BA: enum uwifi_ba_op */
	uint16_t	ba_status;	/* BA: IEEE80211_STATUS_* */
	uint16_t	ba_bufsiz;	/* BA: negotiated buffer size */
	uint16_t	intval;		/* APCFG: beacon interval (TU) */
	uint16_t	tim_offset;	/* BEACON: TIM element offset */
	uint8_t		dtim;		/* APCFG: DTIM period */
	uint8_t		ssid_len;	/* APCFG: 0..32 */
	uint8_t		ssid[32];	/* APCFG */
	uint32_t	ht_flags;	/* APCFG: net80211 iv_flags_ht */
	struct uwifi_edca edca[4];	/* APCFG: per access category */
};

struct uwifi_genl *uwifi_genl_open(const char *family, char *err,
    size_t errlen);
void uwifi_genl_close(struct uwifi_genl *g);
int uwifi_genl_fd(const struct uwifi_genl *g);
void uwifi_genl_get_stats(const struct uwifi_genl *g,
    struct uwifi_genl_stats *out);

int uwifi_genl_attach(struct uwifi_genl *g, const uint8_t mac[6]);
int uwifi_genl_detach(struct uwifi_genl *g);
int uwifi_genl_rx(struct uwifi_genl *g, const void *frame, size_t len,
    int8_t rssi, uint32_t freq);
int uwifi_genl_tx_done(struct uwifi_genl *g, uint64_t cookie, int acked,
    int rc);
int uwifi_genl_ba_start(struct uwifi_genl *g, const uint8_t mac[6],
    uint8_t tid);

/* 1 = an event, 0 = timeout, -errno = error.  The event's `frame` points into
 * the client's receive buffer and is valid until the next call. */
int uwifi_genl_recv(struct uwifi_genl *g, struct uwifi_genl_event *ev,
    int timeout_ms);

#endif
