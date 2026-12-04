/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * uwifi_cdev_client.h -- userspace transport client for the OpenBSD
 * kernel <-> userspace frame tunnel (/dev/uwifi).
 *
 * The kernel net80211 bridge exposes the tunnel as one character device; this
 * client turns its byte stream into decoded events for the bridge.  The wire
 * contract lives in include/uwifi_cdev.h and is shared with the kernel: a
 * 16-byte little-endian header, a fixed payload and, for frame-carrying
 * messages, the MPDU bytes after it.
 *
 * Threading: uwifi_cdev_open() starts one reader thread that blocks in
 * read(2).  A read may return a partial message or several complete messages,
 * so the reader reassembles the stream, decodes whole messages and queues them
 * in a fixed ring.  uwifi_cdev_recv() waits on a condition variable
 * (CLOCK_MONOTONIC where the platform provides it) and hands one event to the
 * caller.
 *
 * Event buffer ownership: an event's frame pointer points into a per-client
 * borrow buffer and stays valid until the next uwifi_cdev_recv() call.
 * uwifi_cdev_recv() is a single-consumer API: the daemon's bridge loop is the
 * only thread that calls it.
 *
 * This client is transport only: it never decides what an event means.  The
 * genl-compatible adapter in uwifi_cdev_compat.c maps these events onto the
 * existing struct uwifi_genl_event so the FreeBSD bridge code runs unchanged.
 */
#ifndef UWIFI_CDEV_CLIENT_H
#define UWIFI_CDEV_CLIENT_H

#include <sys/types.h>

#include <stddef.h>
#include <stdint.h>

#include "uwifi_cdev.h"

/* ATTACH waits this long for the kernel's ACK or NAK. */
#define UWIFI_CDEV_ATTACH_TIMEOUT_MS	5000

/* Decoded-event ring capacity.  One slot per queued message. */
#define UWIFI_CDEV_RING_SLOTS		256

/* Reassembly buffer: two maximum-size messages. */
#define UWIFI_CDEV_STREAM_SIZE		(2u * UWIFI_CDEV_MAX_MSG)

struct uwifi_cdev;

/*
 * One decoded wire message.  payload/frame point into the buffer that was
 * parsed and are borrowed: they stay valid as long as that buffer does (for
 * the stream helpers, until the next feed/consume/reset).
 */
struct uwifi_cdev_msg {
	uint16_t	type;		/* UWIFI_CDEV_CMD_* or UWIFI_CDEV_EVT_* */
	uint16_t	flags;		/* wire header flags */
	const uint8_t	*payload;	/* fixed payload after the header */
	size_t		payload_len;
	const uint8_t	*frame;		/* MPDU or ECHO data, if any */
	size_t		frame_len;
};

/*
 * One tunnelled event, decoded from the fixed payload.  Fields that the
 * event does not carry are zero.  `frame` is borrowed until the next recv.
 */
struct uwifi_cdev_event {
	uint16_t	type;		/* UWIFI_CDEV_EVT_* */
	uint16_t	flags;		/* TX: UWIFI_CDEV_TX_F_* */
	uint32_t	freq;		/* MHz (scan/channel events) */
	uint32_t	dwell;		/* scan dwell, ms */
	uint64_t	cookie;		/* TX cookie */
	uint16_t	rate;		/* TX: 0.5 Mbit/s units, 0 = auto */
	uint16_t	tid;		/* TX: QoS traffic id */
	uint16_t	aid;		/* BSS/STA: association id */
	uint16_t	sta_flags;	/* STA: UWIFI_CDEV_STA_F_* */
	uint16_t	sta_rates;	/* STA: mac80211 supp_rates bitmask */
	uint16_t	ht_cap;		/* STA: IEEE80211_HTCAP_* */
	uint32_t	ht_mcs;		/* STA: bit n = MCS n */
	uint8_t		ht_param;	/* STA: A-MPDU exponent/density */
	uint16_t	version;	/* ACK/NAK: kernel protocol version */
	int32_t		err;		/* NAK: negative errno */
	uint32_t	seq;		/* ECHO: sequence number */
	uint8_t		vif_type;	/* VIF_ADD: kernel net80211 opmode */
	uint8_t		state;		/* BSS: UWIFI_CDEV_STATE_* */
	uint8_t		mac[6];		/* VIF_ADD/ACK/NAK: MAC address */
	uint8_t		bssid[6];	/* BSS: BSSID */
	const void	*frame;		/* TX: MPDU; ECHO: echo data */
	size_t		frame_len;
};

/*
 * Transport counters.  The first block mirrors struct uwifi_genl_stats so the
 * compatibility adapter can fill it field for field; the second block is
 * specific to the character-device transport and separates stream/framing
 * effects from protocol effects.
 */
struct uwifi_cdev_stats {
	uint64_t	recv_calls;	/* read(2) calls */
	uint64_t	recv_batches;	/* read(2) calls that yielded a message */
	uint64_t	multi_batches;	/* reads with more than one message */
	uint64_t	max_batch;	/* largest message count in one read */
	uint64_t	ev_recv;	/* events returned to the caller */
	uint64_t	parse_err;	/* bad header / length / framing */
	uint64_t	recv_err;	/* read(2) errors, including EOF */
	uint64_t	skipped;	/* unsupported or unexpected messages */
	int		rcvbuf;		/* no socket buffer here: always -1 */

	uint64_t	attach_ack;	/* attach handshakes accepted */
	uint64_t	attach_nak;	/* attach handshakes refused */
	uint64_t	short_reads;	/* reads shorter than a wire header */
	uint64_t	short_writes;	/* writes that had to be looped */
	uint64_t	partial_msgs;	/* reads that ended mid-message */
	uint64_t	ring_drops;	/* events dropped because the ring was full */
	uint64_t	encode_err;	/* messages that could not be built */
	uint64_t	write_err;	/* write(2) failures */
	uint64_t	tx_done_sent;	/* TX_DONE commands written */
};

/* ------------------------------------------------------------------ */
/* wire codec (hardware independent)                                   */
/* ------------------------------------------------------------------ */

/*
 * Fixed payload length for a message type, or SIZE_MAX when the type is
 * unknown (the rest of the message is treated as payload).
 */
size_t uwifi_cdev_payload_size(uint16_t type);

/*
 * Parse one complete wire message from buf[0..len).  Returns the message's
 * total length (<= UWIFI_CDEV_MAX_MSG) on success and fills msg.
 *
 * Errors: -EAGAIN when buf holds only a prefix of the message; -EPROTO for a
 * bad magic/version or an inconsistent payload length; -EMSGSIZE when the
 * declared length or frame length is outside the protocol bounds.
 */
int uwifi_cdev_msg_parse(const void *buf, size_t len, struct uwifi_cdev_msg *msg);

/*
 * Build one complete wire message into buf.  Returns the total number of
 * bytes written, or -EMSGSIZE if it does not fit, or -EINVAL for a NULL
 * pointer with a nonzero length.  The header length covers header, payload
 * and frame.
 */
ssize_t uwifi_cdev_msg_build(void *buf, size_t buflen, uint16_t type,
    uint16_t flags, const void *payload, size_t payload_len,
    const void *frame, size_t frame_len);

/* Bounded reassembly of a read(2) byte stream. */
struct uwifi_cdev_stream {
	uint8_t	buf[UWIFI_CDEV_STREAM_SIZE];
	size_t	len;
};

void uwifi_cdev_stream_init(struct uwifi_cdev_stream *st);

/* Append bytes; returns 0 or -ENOSPC when the buffer cannot hold them. */
int uwifi_cdev_stream_feed(struct uwifi_cdev_stream *st, const void *data,
    size_t len);

/*
 * Look at the first complete message without consuming it.  Returns the
 * message's total length (> 0), 0 when only a prefix is buffered, or a
 * negative error from the header checks.
 */
ssize_t uwifi_cdev_stream_peek(const struct uwifi_cdev_stream *st,
    struct uwifi_cdev_msg *msg);

/* Remove the first len bytes (the message length returned by peek). */
void uwifi_cdev_stream_consume(struct uwifi_cdev_stream *st, size_t len);

/* Drop everything that is buffered (used after an unrecoverable desync). */
void uwifi_cdev_stream_reset(struct uwifi_cdev_stream *st);

/* ------------------------------------------------------------------ */
/* transport                                                           */
/* ------------------------------------------------------------------ */

/*
 * Open the kernel tunnel and start its reader thread.  path may be NULL or
 * empty for /dev/uwifi.  On failure returns NULL and fills err.
 */
struct uwifi_cdev *uwifi_cdev_open(const char *path, char *err, size_t errlen);

/*
 * Stop the reader, close the device and free the client.  The reader spends
 * its life in read(2), a cancellation point, so close cannot hang on a tunnel
 * that no longer produces data.  No events are delivered after this call.
 */
void uwifi_cdev_close(struct uwifi_cdev *g);

/* The character-device fd, or -1. */
int uwifi_cdev_fd(const struct uwifi_cdev *g);

void uwifi_cdev_get_stats(const struct uwifi_cdev *g,
    struct uwifi_cdev_stats *out);

/*
 * Send ATTACH and wait up to UWIFI_CDEV_ATTACH_TIMEOUT_MS for the kernel's
 * ACK or NAK.  Returns 0 on ACK, -EPROTO on NAK or a version mismatch,
 * -ETIMEDOUT when the kernel did not answer, and a negative errno when the
 * command could not be written.
 */
int uwifi_cdev_attach(struct uwifi_cdev *g, const uint8_t mac[6]);

/* Send DETACH (best effort; the kernel may already be gone). */
int uwifi_cdev_detach(struct uwifi_cdev *g);

/* Send one received MPDU with its receive metadata. */
int uwifi_cdev_rx(struct uwifi_cdev *g, const void *frame, size_t len,
    int8_t rssi, uint32_t freq);

/* Report one transmit completion. */
int uwifi_cdev_tx_done(struct uwifi_cdev *g, uint64_t cookie, int acked,
    int rc);

/*
 * Request a transmit block-ack session.  The initial tunnel protocol has no
 * BA command on the wire, so this is accepted and does nothing (0).
 */
int uwifi_cdev_ba_start(struct uwifi_cdev *g, const uint8_t mac[6],
    uint8_t tid);

/* Send one ECHO command; the kernel returns it as an UWIFI_CDEV_EVT_ECHO. */
int uwifi_cdev_echo(struct uwifi_cdev *g, uint32_t seq, const void *data,
    size_t len);

/*
 * Wait for one event.  Returns 1 with ev filled, 0 on timeout, -EIO after a
 * fatal read error/EOF, or a negative errno.  A zero timeout polls; a
 * negative timeout waits forever.
 */
int uwifi_cdev_recv(struct uwifi_cdev *g, struct uwifi_cdev_event *ev,
    int timeout_ms);

#endif /* UWIFI_CDEV_CLIENT_H */