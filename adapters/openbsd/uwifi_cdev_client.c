/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * Userspace side of the OpenBSD kernel <-> userspace frame tunnel.
 *
 * The kernel net80211 bridge publishes /dev/uwifi.  One message is a 16-byte
 * little-endian header, a fixed payload and (for frame-carrying messages) the
 * MPDU bytes.  read(2) is a byte stream: one call can deliver a partial
 * message or several complete messages, so the reader thread reassembles the
 * stream, decodes whole messages and queues them for uwifi_cdev_recv().
 *
 * The wire constants are in include/uwifi_cdev.h, which the kernel side also
 * includes; nothing here changes them.
 */
#include "uwifi_cdev_client.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#if defined(__OpenBSD__) || defined(__FreeBSD__) || defined(__NetBSD__) || \
    defined(__DragonFly__)
#include <sys/endian.h>
#else
#include <endian.h>
#endif

#ifndef O_CLOEXEC
#define O_CLOEXEC 0
#endif

/* Bytes requested per read(2).  One maximum-size message fits either side of
 * a message boundary, so the reassembly buffer only ever holds a prefix. */
#define UWIFI_CDEV_READ_CHUNK	UWIFI_CDEV_MAX_MSG

struct uwifi_cdev_slot {
	uint32_t	len;
	uint8_t		data[UWIFI_CDEV_MAX_MSG];
};

struct uwifi_cdev {
	int			fd;
	int			stop;		/* close() asked the reader to stop */
	int			fatal;		/* read error/EOF: tunnel is dead */
	int			reader_running;
	pthread_t		reader;
	pthread_mutex_t		lock;		/* ring, handshake, stats users */
	pthread_mutex_t		write_lock;	/* serializes write(2) */
	pthread_cond_t		cond;
	clockid_t		cond_clock;

	struct uwifi_cdev_stream	stream;	/* reader thread only */
	struct uwifi_cdev_slot	*slots;
	unsigned int		head, tail, count;
	/*
	 * The event returned by the last recv borrows this buffer.  Copying the
	 * raw message out of its ring slot before returning keeps the pointer
	 * valid for exactly the documented window ("until the next recv") even
	 * when the reader refills a slot while the caller still reads it.
	 */
	uint8_t			last_msg[UWIFI_CDEV_MAX_MSG];

	/* ATTACH handshake state, protected by lock. */
	int			hs_wait;
	int			hs_state;	/* 0 none, 1 ACK, 2 NAK */
	struct uwifi_cdev_ack	hs_ack;
	struct uwifi_cdev_nak	hs_nak;

	struct uwifi_cdev_stats	stats;
};

#define CDEV_STAT_ADD(g, field, v) \
	__atomic_add_fetch(&(g)->stats.field, (uint64_t)(v), __ATOMIC_RELAXED)
#define CDEV_STAT_LOAD(g, field) \
	__atomic_load_n(&(g)->stats.field, __ATOMIC_RELAXED)

static void
cdev_seterr(char *err, size_t errlen, const char *fmt, ...)
{
	va_list ap;

	if (err == NULL || errlen == 0)
		return;
	va_start(ap, fmt);
	(void)vsnprintf(err, errlen, fmt, ap);
	va_end(ap);
}

/* ------------------------------------------------------------------ */
/* wire codec                                                          */
/* ------------------------------------------------------------------ */

size_t
uwifi_cdev_payload_size(uint16_t type)
{
	switch (type) {
	case UWIFI_CDEV_CMD_ATTACH:
		return (sizeof(struct uwifi_cdev_attach));
	case UWIFI_CDEV_CMD_DETACH:
		return (0);
	case UWIFI_CDEV_CMD_RX:
		return (sizeof(struct uwifi_cdev_rx));
	case UWIFI_CDEV_CMD_TX_DONE:
		return (sizeof(struct uwifi_cdev_tx_done));
	case UWIFI_CDEV_CMD_ECHO:
		return (sizeof(struct uwifi_cdev_echo));
	case UWIFI_CDEV_EVT_ACK:
		return (sizeof(struct uwifi_cdev_ack));
	case UWIFI_CDEV_EVT_NAK:
		return (sizeof(struct uwifi_cdev_nak));
	case UWIFI_CDEV_EVT_TX:
		return (sizeof(struct uwifi_cdev_tx));
	case UWIFI_CDEV_EVT_SCAN_START:
		return (0);
	case UWIFI_CDEV_EVT_SCAN_CHAN:
		return (sizeof(struct uwifi_cdev_chan));
	case UWIFI_CDEV_EVT_SCAN_END:
		return (0);
	case UWIFI_CDEV_EVT_SET_CHANNEL:
		return (sizeof(struct uwifi_cdev_chan));
	case UWIFI_CDEV_EVT_VIF_ADD:
		return (sizeof(struct uwifi_cdev_vif));
	case UWIFI_CDEV_EVT_START:
		return (0);
	case UWIFI_CDEV_EVT_STOP:
		return (0);
	case UWIFI_CDEV_EVT_BSS:
		return (sizeof(struct uwifi_cdev_bss));
	case UWIFI_CDEV_EVT_STA_ADD:
		return (sizeof(struct uwifi_cdev_sta));
	case UWIFI_CDEV_EVT_STA_REMOVE:
		return (6);	/* the peer's MAC address */
	case UWIFI_CDEV_EVT_ECHO:
		return (sizeof(struct uwifi_cdev_echo));
	default:
		break;
	}
	return (SIZE_MAX);
}

/* Types whose message ends with frame/data bytes after the fixed payload. */
static int
cdev_type_has_frame(uint16_t type)
{
	switch (type) {
	case UWIFI_CDEV_CMD_RX:
	case UWIFI_CDEV_CMD_ECHO:
	case UWIFI_CDEV_EVT_TX:
	case UWIFI_CDEV_EVT_ECHO:
		return (1);
	default:
		return (0);
	}
}

/* Events this client exposes through uwifi_cdev_recv(). */
static int
cdev_is_event_type(uint16_t type)
{
	switch (type) {
	case UWIFI_CDEV_EVT_TX:
	case UWIFI_CDEV_EVT_SCAN_START:
	case UWIFI_CDEV_EVT_SCAN_CHAN:
	case UWIFI_CDEV_EVT_SCAN_END:
	case UWIFI_CDEV_EVT_SET_CHANNEL:
	case UWIFI_CDEV_EVT_VIF_ADD:
	case UWIFI_CDEV_EVT_START:
	case UWIFI_CDEV_EVT_STOP:
	case UWIFI_CDEV_EVT_BSS:
	case UWIFI_CDEV_EVT_STA_ADD:
	case UWIFI_CDEV_EVT_STA_REMOVE:
	case UWIFI_CDEV_EVT_ECHO:
		return (1);
	default:
		return (0);
	}
}

/*
 * Cross-check a frame-carrying payload's own length field against the bytes
 * that follow it.  A mismatch means the writer and the reader disagree about
 * the message shape, which must not be guessed at.
 */
static int
cdev_check_embedded_len(uint16_t type, const uint8_t *payload, size_t frame_len)
{
	uint16_t wlen;

	switch (type) {
	case UWIFI_CDEV_CMD_RX: {
		struct uwifi_cdev_rx rx;

		memcpy(&rx, payload, sizeof(rx));
		wlen = le16toh(rx.len);
		break;
	}
	case UWIFI_CDEV_CMD_ECHO:
	case UWIFI_CDEV_EVT_ECHO: {
		struct uwifi_cdev_echo echo;

		memcpy(&echo, payload, sizeof(echo));
		wlen = le16toh(echo.len);
		break;
	}
	case UWIFI_CDEV_EVT_TX: {
		struct uwifi_cdev_tx tx;

		memcpy(&tx, payload, sizeof(tx));
		wlen = le16toh(tx.len);
		break;
	}
	default:
		return (0);
	}
	return ((size_t)wlen == frame_len ? 0 : -EPROTO);
}

int
uwifi_cdev_msg_parse(const void *buf, size_t len, struct uwifi_cdev_msg *msg)
{
	const uint8_t *p = buf;
	struct uwifi_cdev_hdr hdr;
	uint32_t total;
	size_t payload_len, frame_len;
	uint16_t type;

	if (buf == NULL || msg == NULL)
		return (-EINVAL);
	memset(msg, 0, sizeof(*msg));
	if (len < sizeof(hdr))
		return (-EAGAIN);
	memcpy(&hdr, p, sizeof(hdr));
	if (le32toh(hdr.magic) != UWIFI_CDEV_MAGIC)
		return (-EPROTO);
	if (le16toh(hdr.version) != UWIFI_CDEV_VERSION)
		return (-EPROTO);
	total = le32toh(hdr.len);
	if (total > UWIFI_CDEV_MAX_MSG)
		return (-EMSGSIZE);
	if (total < sizeof(hdr))
		return (-EPROTO);
	if (len < (size_t)total)
		return (-EAGAIN);
	type = le16toh(hdr.type);
	payload_len = uwifi_cdev_payload_size(type);
	if (payload_len == SIZE_MAX) {
		/* Unknown extension type: expose the rest as opaque payload so a
		 * future event can be counted instead of misparsed. */
		payload_len = (size_t)total - sizeof(hdr);
		frame_len = 0;
	} else {
		if ((size_t)total < sizeof(hdr) + payload_len)
			return (-EPROTO);
		frame_len = (size_t)total - sizeof(hdr) - payload_len;
		if (frame_len != 0 && !cdev_type_has_frame(type))
			return (-EPROTO);
		if (frame_len > UWIFI_CDEV_MAX_FRAME)
			return (-EMSGSIZE);
		if (cdev_check_embedded_len(type, p + sizeof(hdr),
		    frame_len) != 0)
			return (-EPROTO);
	}
	msg->type = type;
	msg->flags = le16toh(hdr.flags);
	msg->payload = p + sizeof(hdr);
	msg->payload_len = payload_len;
	if (frame_len != 0) {
		msg->frame = p + sizeof(hdr) + payload_len;
		msg->frame_len = frame_len;
	}
	return ((int)total);
}

ssize_t
uwifi_cdev_msg_build(void *buf, size_t buflen, uint16_t type, uint16_t flags,
    const void *payload, size_t payload_len, const void *frame,
    size_t frame_len)
{
	struct uwifi_cdev_hdr hdr;
	uint8_t *p = buf;
	size_t total;

	if (buf == NULL)
		return (-EINVAL);
	if ((payload == NULL && payload_len != 0) ||
	    (frame == NULL && frame_len != 0))
		return (-EINVAL);
	if (frame_len > UWIFI_CDEV_MAX_FRAME)
		return (-EMSGSIZE);
	total = sizeof(hdr) + payload_len + frame_len;
	if (total > UWIFI_CDEV_MAX_MSG || total > buflen)
		return (-EMSGSIZE);
	memset(&hdr, 0, sizeof(hdr));
	hdr.magic = htole32(UWIFI_CDEV_MAGIC);
	hdr.version = htole16(UWIFI_CDEV_VERSION);
	hdr.type = htole16(type);
	hdr.len = htole32((uint32_t)total);
	hdr.flags = htole16(flags);
	memcpy(p, &hdr, sizeof(hdr));
	if (payload_len != 0)
		memcpy(p + sizeof(hdr), payload, payload_len);
	if (frame_len != 0)
		memcpy(p + sizeof(hdr) + payload_len, frame, frame_len);
	return ((ssize_t)total);
}

void
uwifi_cdev_stream_init(struct uwifi_cdev_stream *st)
{
	if (st != NULL)
		st->len = 0;
}

int
uwifi_cdev_stream_feed(struct uwifi_cdev_stream *st, const void *data,
    size_t len)
{
	if (st == NULL || (data == NULL && len != 0))
		return (-EINVAL);
	if (len > sizeof(st->buf) - st->len)
		return (-ENOSPC);
	if (len != 0)
		memcpy(st->buf + st->len, data, len);
	st->len += len;
	return (0);
}

ssize_t
uwifi_cdev_stream_peek(const struct uwifi_cdev_stream *st,
    struct uwifi_cdev_msg *msg)
{
	struct uwifi_cdev_hdr hdr;
	uint32_t total;

	if (st == NULL || msg == NULL)
		return (-EINVAL);
	if (st->len < sizeof(hdr))
		return (0);
	memcpy(&hdr, st->buf, sizeof(hdr));
	/*
	 * Validate the header before waiting for the rest of the message: a
	 * bad magic/version cannot be a "partial message", it is a desync and
	 * must be reported now.
	 */
	if (le32toh(hdr.magic) != UWIFI_CDEV_MAGIC)
		return (-EPROTO);
	if (le16toh(hdr.version) != UWIFI_CDEV_VERSION)
		return (-EPROTO);
	total = le32toh(hdr.len);
	if (total < sizeof(hdr))
		return (-EPROTO);
	if (total > UWIFI_CDEV_MAX_MSG)
		return (-EMSGSIZE);
	if (st->len < (size_t)total)
		return (0);
	return (uwifi_cdev_msg_parse(st->buf, (size_t)total, msg));
}

void
uwifi_cdev_stream_consume(struct uwifi_cdev_stream *st, size_t len)
{
	if (st == NULL)
		return;
	if (len >= st->len) {
		st->len = 0;
		return;
	}
	memmove(st->buf, st->buf + len, st->len - len);
	st->len -= len;
}

void
uwifi_cdev_stream_reset(struct uwifi_cdev_stream *st)
{
	if (st != NULL)
		st->len = 0;
}

/* ------------------------------------------------------------------ */
/* event decoding                                                      */
/* ------------------------------------------------------------------ */

static void
cdev_decode_event(const struct uwifi_cdev_msg *msg, struct uwifi_cdev_event *ev)
{
	ev->type = msg->type;
	ev->flags = msg->flags;
	ev->frame = msg->frame;
	ev->frame_len = msg->frame_len;
	switch (msg->type) {
	case UWIFI_CDEV_EVT_TX: {
		struct uwifi_cdev_tx tx;

		memcpy(&tx, msg->payload, sizeof(tx));
		/*
		 * The transmit flags live in the TX payload.  The header has a
		 * generic flags word as well; accept either encoding by ORing
		 * the known bits, so a kernel writer that filled only one of
		 * them still reaches the bridge.
		 */
		ev->flags = (uint16_t)(le16toh(tx.flags) | msg->flags);
		ev->cookie = le64toh(tx.cookie);
		ev->rate = le16toh(tx.rate);
		ev->tid = le16toh(tx.tid);
		break;
	}
	case UWIFI_CDEV_EVT_SCAN_CHAN:
	case UWIFI_CDEV_EVT_SET_CHANNEL: {
		struct uwifi_cdev_chan chan;

		memcpy(&chan, msg->payload, sizeof(chan));
		ev->freq = le16toh(chan.freq);
		ev->dwell = le16toh(chan.dwell);
		break;
	}
	case UWIFI_CDEV_EVT_VIF_ADD: {
		struct uwifi_cdev_vif vif;

		memcpy(&vif, msg->payload, sizeof(vif));
		ev->vif_type = vif.type;
		memcpy(ev->mac, vif.mac, sizeof(ev->mac));
		break;
	}
	case UWIFI_CDEV_EVT_BSS: {
		struct uwifi_cdev_bss bss;

		memcpy(&bss, msg->payload, sizeof(bss));
		memcpy(ev->bssid, bss.bssid, sizeof(ev->bssid));
		ev->state = bss.state;
		ev->aid = le16toh(bss.aid);
		break;
	}
	case UWIFI_CDEV_EVT_STA_ADD: {
		struct uwifi_cdev_sta sta;

		memcpy(&sta, msg->payload, sizeof(sta));
		memcpy(ev->mac, sta.mac, sizeof(ev->mac));
		ev->aid = le16toh(sta.aid);
		ev->sta_flags = le16toh(sta.flags);
		ev->sta_rates = le16toh(sta.rates);
		ev->ht_cap = le16toh(sta.ht_cap);
		ev->ht_mcs = le32toh(sta.ht_mcs);
		ev->ht_param = sta.ht_param;
		break;
	}
	case UWIFI_CDEV_EVT_STA_REMOVE:
		memcpy(ev->mac, msg->payload, sizeof(ev->mac));
		break;
	case UWIFI_CDEV_EVT_ACK: {
		struct uwifi_cdev_ack ack;

		memcpy(&ack, msg->payload, sizeof(ack));
		ev->version = le16toh(ack.version);
		memcpy(ev->mac, ack.mac, sizeof(ev->mac));
		break;
	}
	case UWIFI_CDEV_EVT_NAK: {
		struct uwifi_cdev_nak nak;

		memcpy(&nak, msg->payload, sizeof(nak));
		ev->version = le16toh(nak.version);
		ev->err = (int32_t)le32toh((uint32_t)nak.err);
		break;
	}
	case UWIFI_CDEV_EVT_ECHO: {
		struct uwifi_cdev_echo echo;

		memcpy(&echo, msg->payload, sizeof(echo));
		ev->seq = le32toh(echo.seq);
		break;
	}
	default:
		break;
	}
}

/* ------------------------------------------------------------------ */
/* reader thread                                                       */
/* ------------------------------------------------------------------ */

/* Called with lock held.  Returns 1 when a waiting ATTACH consumed the frame. */
static int
cdev_handle_handshake(struct uwifi_cdev *g, const struct uwifi_cdev_msg *msg)
{
	struct uwifi_cdev_ack ack;
	struct uwifi_cdev_nak nak;

	if (!g->hs_wait) {
		/* A spontaneous ACK/NAK is not an event: count and drop it. */
		CDEV_STAT_ADD(g, skipped, 1);
		return (0);
	}
	if (msg->type == UWIFI_CDEV_EVT_ACK) {
		memcpy(&ack, msg->payload, sizeof(ack));
		g->hs_ack = ack;
		g->hs_state = 1;
	} else {
		memcpy(&nak, msg->payload, sizeof(nak));
		g->hs_nak = nak;
		g->hs_state = 2;
	}
	return (1);
}

static void
cdev_set_fatal(struct uwifi_cdev *g)
{
	pthread_mutex_lock(&g->lock);
	g->fatal = 1;
	pthread_cond_broadcast(&g->cond);
	pthread_mutex_unlock(&g->lock);
}

static void *
cdev_reader(void *arg)
{
	struct uwifi_cdev *g = arg;
	uint8_t *chunk;
	int wake;

	chunk = malloc(UWIFI_CDEV_READ_CHUNK);
	if (chunk == NULL) {
		cdev_set_fatal(g);
		return (NULL);
	}
	for (;;) {
		ssize_t n;
		unsigned int msgs = 0;
		struct uwifi_cdev_slot *slot;

		CDEV_STAT_ADD(g, recv_calls, 1);
		n = read(g->fd, chunk, UWIFI_CDEV_READ_CHUNK);
		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0) {
			/* EOF or a read error: the tunnel is gone.  There is no
			 * transparent reconnect; the consumer must fail. */
			pthread_mutex_lock(&g->lock);
			CDEV_STAT_ADD(g, recv_err, 1);
			g->fatal = 1;
			pthread_cond_broadcast(&g->cond);
			pthread_mutex_unlock(&g->lock);
			break;
		}
		if ((size_t)n < sizeof(struct uwifi_cdev_hdr))
			CDEV_STAT_ADD(g, short_reads, 1);
		if (uwifi_cdev_stream_feed(&g->stream, chunk, (size_t)n) != 0) {
			CDEV_STAT_ADD(g, parse_err, 1);
			uwifi_cdev_stream_reset(&g->stream);
		}
		wake = 0;
		pthread_mutex_lock(&g->lock);
		for (;;) {
			struct uwifi_cdev_msg msg;
			ssize_t len;

			len = uwifi_cdev_stream_peek(&g->stream, &msg);
			if (len == 0)
				break;
			if (len < 0) {
				/* A bad header cannot be resynchronised inside a
				 * byte stream; drop what is buffered and count
				 * it rather than misparse the next message. */
				CDEV_STAT_ADD(g, parse_err, 1);
				uwifi_cdev_stream_reset(&g->stream);
				break;
			}
			if (msg.type == UWIFI_CDEV_EVT_ACK ||
			    msg.type == UWIFI_CDEV_EVT_NAK) {
				if (cdev_handle_handshake(g, &msg) != 0)
					wake = 1;
				uwifi_cdev_stream_consume(&g->stream,
				    (size_t)len);
				continue;
			}
			if (!cdev_is_event_type(msg.type)) {
				/* Future/unsupported event: count, keep framing. */
				CDEV_STAT_ADD(g, skipped, 1);
				uwifi_cdev_stream_consume(&g->stream,
				    (size_t)len);
				continue;
			}
			if (g->count == UWIFI_CDEV_RING_SLOTS) {
				CDEV_STAT_ADD(g, ring_drops, 1);
				uwifi_cdev_stream_consume(&g->stream,
				    (size_t)len);
				continue;
			}
			slot = &g->slots[g->tail];
			memcpy(slot->data, g->stream.buf, (size_t)len);
			slot->len = (uint32_t)len;
			g->tail = (g->tail + 1) % UWIFI_CDEV_RING_SLOTS;
			g->count++;
			uwifi_cdev_stream_consume(&g->stream, (size_t)len);
			msgs++;
		}
		if (g->stream.len != 0)
			CDEV_STAT_ADD(g, partial_msgs, 1);
		if (msgs != 0) {
			CDEV_STAT_ADD(g, recv_batches, 1);
			if (msgs > 1)
				CDEV_STAT_ADD(g, multi_batches, 1);
			if ((uint64_t)msgs > CDEV_STAT_LOAD(g, max_batch)) {
				__atomic_store_n(&g->stats.max_batch,
				    (uint64_t)msgs, __ATOMIC_RELAXED);
			}
			wake = 1;
		}
		if (wake)
			pthread_cond_broadcast(&g->cond);
		pthread_mutex_unlock(&g->lock);
	}
	free(chunk);
	return (NULL);
}

/* ------------------------------------------------------------------ */
/* open / close / stats                                                */
/* ------------------------------------------------------------------ */

static void
cdev_deadline(const struct uwifi_cdev *g, int timeout_ms, struct timespec *ts)
{
	clock_gettime(g->cond_clock, ts);
	ts->tv_sec += timeout_ms / 1000;
	ts->tv_nsec += (long)(timeout_ms % 1000) * 1000000L;
	if (ts->tv_nsec >= 1000000000L) {
		ts->tv_sec++;
		ts->tv_nsec -= 1000000000L;
	}
}

struct uwifi_cdev *
uwifi_cdev_open(const char *path, char *err, size_t errlen)
{
	struct uwifi_cdev *g;
	pthread_condattr_t cattr;
	const char *dev = path != NULL && path[0] != '\0' ? path :
	    UWIFI_CDEV_DEVICE;
	int mutex_ok = 0, wlock_ok = 0, cond_ok = 0, slots_ok = 0;
	int fd_ok = 0;
	int rc;

	if (err != NULL && errlen != 0)
		err[0] = '\0';
	g = calloc(1, sizeof(*g));
	if (g == NULL) {
		cdev_seterr(err, errlen, "out of memory");
		return (NULL);
	}
	g->fd = -1;
	g->cond_clock = CLOCK_REALTIME;
	g->slots = calloc(UWIFI_CDEV_RING_SLOTS, sizeof(*g->slots));
	if (g->slots == NULL) {
		cdev_seterr(err, errlen, "out of memory");
		free(g);
		return (NULL);
	}
	slots_ok = 1;
	rc = pthread_mutex_init(&g->lock, NULL);
	if (rc != 0) {
		cdev_seterr(err, errlen, "mutex: %s", strerror(rc));
		goto fail;
	}
	mutex_ok = 1;
	rc = pthread_mutex_init(&g->write_lock, NULL);
	if (rc != 0) {
		cdev_seterr(err, errlen, "write mutex: %s", strerror(rc));
		goto fail;
	}
	wlock_ok = 1;
	rc = pthread_condattr_init(&cattr);
	if (rc != 0) {
		cdev_seterr(err, errlen, "cond attr: %s", strerror(rc));
		goto fail;
	}
#if defined(CLOCK_MONOTONIC)
	/* Timed waits must not jump when the wall clock is stepped.  Both the
	 * OpenBSD and Linux pthread implementations support this. */
	if (pthread_condattr_setclock(&cattr, CLOCK_MONOTONIC) == 0)
		g->cond_clock = CLOCK_MONOTONIC;
#endif
	rc = pthread_cond_init(&g->cond, &cattr);
	(void)pthread_condattr_destroy(&cattr);
	if (rc != 0) {
		cdev_seterr(err, errlen, "cond: %s", strerror(rc));
		goto fail;
	}
	cond_ok = 1;
	uwifi_cdev_stream_init(&g->stream);
	g->fd = open(dev, O_RDWR | O_CLOEXEC);
	if (g->fd < 0) {
		cdev_seterr(err, errlen, "open %s: %s", dev, strerror(errno));
		goto fail;
	}
	fd_ok = 1;
	rc = pthread_create(&g->reader, NULL, cdev_reader, g);
	if (rc != 0) {
		cdev_seterr(err, errlen, "reader thread: %s", strerror(rc));
		goto fail;
	}
	g->reader_running = 1;
	return (g);

fail:
	if (fd_ok)
		(void)close(g->fd);
	if (cond_ok)
		(void)pthread_cond_destroy(&g->cond);
	if (wlock_ok)
		(void)pthread_mutex_destroy(&g->write_lock);
	if (mutex_ok)
		(void)pthread_mutex_destroy(&g->lock);
	if (slots_ok)
		free(g->slots);
	free(g);
	return (NULL);
}

void
uwifi_cdev_close(struct uwifi_cdev *g)
{
	int have_reader;

	if (g == NULL)
		return;
	/*
	 * Wake a waiter, then cancel the reader: it blocks in read(2), which is
	 * a cancellation point, so close cannot hang on a tunnel that stopped
	 * delivering bytes.  The reader never holds a lock at a cancellation
	 * point, so no cleanup handler is needed.
	 */
	pthread_mutex_lock(&g->lock);
	g->stop = 1;
	pthread_cond_broadcast(&g->cond);
	pthread_mutex_unlock(&g->lock);
	have_reader = g->reader_running;
	if (have_reader) {
		(void)pthread_cancel(g->reader);
		(void)pthread_join(g->reader, NULL);
	}
	/* Serialize against an in-flight write before the fd goes away. */
	pthread_mutex_lock(&g->write_lock);
	if (g->fd >= 0) {
		(void)close(g->fd);
		g->fd = -1;
	}
	pthread_mutex_unlock(&g->write_lock);
	(void)pthread_cond_destroy(&g->cond);
	(void)pthread_mutex_destroy(&g->write_lock);
	(void)pthread_mutex_destroy(&g->lock);
	free(g->slots);
	free(g);
}

int
uwifi_cdev_fd(const struct uwifi_cdev *g)
{
	return (g != NULL ? g->fd : -1);
}

void
uwifi_cdev_get_stats(const struct uwifi_cdev *cg, struct uwifi_cdev_stats *out)
{
	struct uwifi_cdev *g = (struct uwifi_cdev *)(void *)cg;

	if (out == NULL)
		return;
	memset(out, 0, sizeof(*out));
	out->rcvbuf = -1;
	if (g == NULL)
		return;
	out->recv_calls = CDEV_STAT_LOAD(g, recv_calls);
	out->recv_batches = CDEV_STAT_LOAD(g, recv_batches);
	out->multi_batches = CDEV_STAT_LOAD(g, multi_batches);
	out->max_batch = CDEV_STAT_LOAD(g, max_batch);
	out->ev_recv = CDEV_STAT_LOAD(g, ev_recv);
	out->parse_err = CDEV_STAT_LOAD(g, parse_err);
	out->recv_err = CDEV_STAT_LOAD(g, recv_err);
	out->skipped = CDEV_STAT_LOAD(g, skipped);
	out->attach_ack = CDEV_STAT_LOAD(g, attach_ack);
	out->attach_nak = CDEV_STAT_LOAD(g, attach_nak);
	out->short_reads = CDEV_STAT_LOAD(g, short_reads);
	out->short_writes = CDEV_STAT_LOAD(g, short_writes);
	out->partial_msgs = CDEV_STAT_LOAD(g, partial_msgs);
	out->ring_drops = CDEV_STAT_LOAD(g, ring_drops);
	out->encode_err = CDEV_STAT_LOAD(g, encode_err);
	out->write_err = CDEV_STAT_LOAD(g, write_err);
	out->tx_done_sent = CDEV_STAT_LOAD(g, tx_done_sent);
	out->rcvbuf = -1;
}

/* ------------------------------------------------------------------ */
/* commands                                                            */
/* ------------------------------------------------------------------ */

static int
cdev_send(struct uwifi_cdev *g, uint16_t type, uint16_t flags,
    const void *payload, size_t payload_len, const void *frame,
    size_t frame_len)
{
	uint8_t msg[UWIFI_CDEV_MAX_MSG];
	ssize_t total;
	ssize_t off = 0;

	if (g == NULL || g->fd < 0)
		return (-EINVAL);
	total = uwifi_cdev_msg_build(msg, sizeof(msg), type, flags, payload,
	    payload_len, frame, frame_len);
	if (total < 0) {
		CDEV_STAT_ADD(g, encode_err, 1);
		return ((int)total);
	}
	/* One complete message per write(2) sequence, serialized by the mutex;
	 * a short write is looped so a partly written message is completed
	 * before the next command starts. */
	pthread_mutex_lock(&g->write_lock);
	while (off < total) {
		ssize_t n;

		n = write(g->fd, msg + off, (size_t)(total - off));
		if (n < 0) {
			if (errno == EINTR)
				continue;
			CDEV_STAT_ADD(g, write_err, 1);
			pthread_mutex_unlock(&g->write_lock);
			return (-errno);
		}
		if (n == 0) {
			CDEV_STAT_ADD(g, write_err, 1);
			pthread_mutex_unlock(&g->write_lock);
			return (-EIO);
		}
		if (n < total - off)
			CDEV_STAT_ADD(g, short_writes, 1);
		off += n;
	}
	pthread_mutex_unlock(&g->write_lock);
	return (0);
}

int
uwifi_cdev_attach(struct uwifi_cdev *g, const uint8_t mac[6])
{
	struct uwifi_cdev_attach at;
	struct timespec deadline;
	int rc;

	if (g == NULL || mac == NULL)
		return (-EINVAL);
	memset(&at, 0, sizeof(at));
	at.version = htole16(UWIFI_CDEV_VERSION);
	memcpy(at.mac, mac, sizeof(at.mac));
	at.max_msg = htole16(UWIFI_CDEV_MAX_MSG);

	pthread_mutex_lock(&g->lock);
	g->hs_state = 0;
	g->hs_wait = 1;
	pthread_mutex_unlock(&g->lock);
	rc = cdev_send(g, UWIFI_CDEV_CMD_ATTACH, 0, &at, sizeof(at), NULL, 0);
	if (rc != 0) {
		pthread_mutex_lock(&g->lock);
		g->hs_wait = 0;
		pthread_mutex_unlock(&g->lock);
		return (rc);
	}
	cdev_deadline(g, UWIFI_CDEV_ATTACH_TIMEOUT_MS, &deadline);
	pthread_mutex_lock(&g->lock);
	for (;;) {
		if (g->fatal) {
			rc = -EIO;
			break;
		}
		if (g->stop) {
			rc = -EIO;
			break;
		}
		if (g->hs_state == 1) {
			rc = 0;
			break;
		}
		if (g->hs_state == 2) {
			rc = -EPROTO;
			break;
		}
		rc = pthread_cond_timedwait(&g->cond, &g->lock, &deadline);
		if (rc == ETIMEDOUT) {
			rc = -ETIMEDOUT;
			break;
		}
	}
	g->hs_wait = 0;
	if (rc == 0) {
		struct uwifi_cdev_ack ack = g->hs_ack;

		if (le16toh(ack.version) != UWIFI_CDEV_VERSION) {
			fprintf(stderr,
			    "uwifi: tunnel protocol %u, kernel expects %u\n",
			    (unsigned)UWIFI_CDEV_VERSION,
			    (unsigned)le16toh(ack.version));
			rc = -EPROTO;
		} else {
			CDEV_STAT_ADD(g, attach_ack, 1);
		}
	} else if (rc == -EPROTO) {
		struct uwifi_cdev_nak nak = g->hs_nak;
		int err = (int)le32toh((uint32_t)nak.err);

		CDEV_STAT_ADD(g, attach_nak, 1);
		if (le16toh(nak.version) != UWIFI_CDEV_VERSION) {
			fprintf(stderr,
			    "uwifi: tunnel protocol %u, kernel expects %u\n",
			    (unsigned)UWIFI_CDEV_VERSION,
			    (unsigned)le16toh(nak.version));
		} else if (err < 0) {
			fprintf(stderr, "uwifi: attach rejected: %s (%d)\n",
			    strerror(-err), err);
		} else {
			fprintf(stderr, "uwifi: attach rejected (%d)\n", err);
		}
	} else if (rc == -ETIMEDOUT) {
		fprintf(stderr, "uwifi: attach timed out after %u ms\n",
		    (unsigned)UWIFI_CDEV_ATTACH_TIMEOUT_MS);
	} else {
		fprintf(stderr, "uwifi: attach failed: %s\n", strerror(-rc));
	}
	pthread_mutex_unlock(&g->lock);
	return (rc);
}

int
uwifi_cdev_detach(struct uwifi_cdev *g)
{
	if (g == NULL)
		return (-EINVAL);
	return (cdev_send(g, UWIFI_CDEV_CMD_DETACH, 0, NULL, 0, NULL, 0));
}

int
uwifi_cdev_rx(struct uwifi_cdev *g, const void *frame, size_t len, int8_t rssi,
    uint32_t freq)
{
	struct uwifi_cdev_rx rx;

	if (g == NULL || (frame == NULL && len != 0))
		return (-EINVAL);
	if (len > UWIFI_CDEV_MAX_FRAME)
		return (-EMSGSIZE);
	if (freq > UINT16_MAX)
		return (-EINVAL);
	memset(&rx, 0, sizeof(rx));
	rx.rssi = rssi;
	rx.freq = htole16((uint16_t)freq);
	rx.len = htole16((uint16_t)len);
	return (cdev_send(g, UWIFI_CDEV_CMD_RX, 0, &rx, sizeof(rx), frame,
	    len));
}

int
uwifi_cdev_tx_done(struct uwifi_cdev *g, uint64_t cookie, int acked, int rc)
{
	struct uwifi_cdev_tx_done done;
	int ret;

	if (g == NULL)
		return (-EINVAL);
	memset(&done, 0, sizeof(done));
	done.cookie = htole64(cookie);
	done.acked = (uint8_t)(acked != 0);
	done.rc = (int8_t)rc;
	ret = cdev_send(g, UWIFI_CDEV_CMD_TX_DONE, 0, &done, sizeof(done),
	    NULL, 0);
	if (ret == 0)
		CDEV_STAT_ADD(g, tx_done_sent, 1);
	return (ret);
}

int
uwifi_cdev_ba_start(struct uwifi_cdev *g, const uint8_t mac[6], uint8_t tid)
{
	/* The initial tunnel protocol has no block-ack command on the wire. */
	(void)g;
	(void)mac;
	(void)tid;
	return (0);
}

int
uwifi_cdev_echo(struct uwifi_cdev *g, uint32_t seq, const void *data,
    size_t len)
{
	struct uwifi_cdev_echo echo;

	if (g == NULL || (data == NULL && len != 0))
		return (-EINVAL);
	if (len > UWIFI_CDEV_MAX_FRAME)
		return (-EMSGSIZE);
	memset(&echo, 0, sizeof(echo));
	echo.seq = htole32(seq);
	echo.len = htole16((uint16_t)len);
	return (cdev_send(g, UWIFI_CDEV_CMD_ECHO, 0, &echo, sizeof(echo), data,
	    len));
}

/* ------------------------------------------------------------------ */
/* receive                                                             */
/* ------------------------------------------------------------------ */

int
uwifi_cdev_recv(struct uwifi_cdev *g, struct uwifi_cdev_event *ev,
    int timeout_ms)
{
	struct timespec deadline;
	int rc;

	if (g == NULL || ev == NULL)
		return (-EINVAL);
	memset(ev, 0, sizeof(*ev));
	if (timeout_ms > 0)
		cdev_deadline(g, timeout_ms, &deadline);
	pthread_mutex_lock(&g->lock);
	for (;;) {
		if (g->fatal) {
			pthread_mutex_unlock(&g->lock);
			return (-EIO);
		}
		if (g->stop) {
			pthread_mutex_unlock(&g->lock);
			return (-EIO);
		}
		if (g->count != 0) {
			struct uwifi_cdev_slot *slot = &g->slots[g->head];
			struct uwifi_cdev_msg msg;
			ssize_t len;

			/*
			 * Copy the message out of the ring before parsing: the
			 * ring slot becomes writable again immediately and the
			 * caller's frame pointer must stay stable until its next
			 * recv call.
			 */
			memcpy(g->last_msg, slot->data, slot->len);
			len = uwifi_cdev_msg_parse(g->last_msg, slot->len, &msg);
			g->head = (g->head + 1) % UWIFI_CDEV_RING_SLOTS;
			g->count--;
			if (len < 0) {
				/* Cannot happen: the reader only queues messages
				 * that parsed.  Count and keep draining. */
				CDEV_STAT_ADD(g, parse_err, 1);
				continue;
			}
			cdev_decode_event(&msg, ev);
			CDEV_STAT_ADD(g, ev_recv, 1);
			pthread_mutex_unlock(&g->lock);
			return (1);
		}
		if (timeout_ms == 0) {
			pthread_mutex_unlock(&g->lock);
			return (0);
		}
		if (timeout_ms < 0)
			rc = pthread_cond_wait(&g->cond, &g->lock);
		else
			rc = pthread_cond_timedwait(&g->cond, &g->lock,
			    &deadline);
		if (rc == ETIMEDOUT) {
			pthread_mutex_unlock(&g->lock);
			return (0);
		}
	}
}