/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * Host contract test for the /dev/uwifi wire codec.
 *
 * Hardware independent: no character device, no HAL, no libusb.  The test
 * links the transport client for its exported message and stream helpers and
 * exercises the protocol constants in include/uwifi_cdev.h directly:
 *
 *   - header size/field offsets and the fixed payload sizes;
 *   - one golden message, byte for byte;
 *   - build/parse round trips for every command and event the tunnel uses;
 *   - rejection of bad magic, bad version, bad lengths and oversized frames;
 *   - byte-stream reassembly when read(2) splits or coalesces messages.
 */
#include <errno.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(__OpenBSD__) || defined(__FreeBSD__) || defined(__NetBSD__) || \
    defined(__DragonFly__)
#include <sys/endian.h>
#else
#include <endian.h>
#endif

#include "uwifi_cdev_client.h"

static int failures;

static void
check(int cond, const char *what)
{
	if (!cond) {
		fprintf(stderr, "cdev codec: FAIL: %s\n", what);
		failures++;
	}
}

static void
check_rc(long long got, long long want, const char *what)
{
	if (got != want) {
		fprintf(stderr, "cdev codec: FAIL: %s (got %lld want %lld)\n",
		    what, got, want);
		failures++;
	}
}

/*
 * The ATTACH command as it must appear on the wire, written out by hand so
 * the test does not only check the builder against itself.
 */
static const uint8_t golden_attach[26] = {
	0x55, 0x57, 0x49, 0x46,		/* magic "UWIF" little-endian */
	0x02, 0x00,			/* protocol version */
	0x01, 0x00,			/* type: UWIFI_CDEV_CMD_ATTACH */
	0x1a, 0x00, 0x00, 0x00,		/* len: 16 + 10 */
	0x00, 0x00,			/* flags */
	0x00, 0x00,			/* reserved */
	0x02, 0x00,			/* attach version */
	0x66, 0x55, 0x44, 0x33, 0x22, 0x11,	/* mac */
	0x00, 0x10,			/* max_msg 4096 */
};

static void
fill_bytes(uint8_t *p, size_t len, uint8_t seed)
{
	size_t i;

	for (i = 0; i < len; i++)
		p[i] = (uint8_t)(seed + i * 3u);
}

/* Overwrite a little-endian field of a raw message. */
static void
poke16(uint8_t *msg, size_t off, uint16_t value)
{
	uint16_t v = htole16(value);

	memcpy(msg + off, &v, sizeof(v));
}

static void
poke32(uint8_t *msg, size_t off, uint32_t value)
{
	uint32_t v = htole32(value);

	memcpy(msg + off, &v, sizeof(v));
}


/* Read little-endian fields out of a raw message without casting. */
static uint16_t
peek16(const uint8_t *msg, size_t off)
{
	uint16_t v;

	memcpy(&v, msg + off, sizeof(v));
	return (le16toh(v));
}

static uint32_t
peek32(const uint8_t *msg, size_t off)
{
	uint32_t v;

	memcpy(&v, msg + off, sizeof(v));
	return (le32toh(v));
}

static void
test_constants(void)
{
	check(sizeof(struct uwifi_cdev_hdr) == 16, "header is 16 bytes");
	check(UWIFI_CDEV_HDR_LEN == 16, "UWIFI_CDEV_HDR_LEN is 16");
	check(offsetof(struct uwifi_cdev_hdr, magic) == 0, "magic offset");
	check(offsetof(struct uwifi_cdev_hdr, version) == 4, "version offset");
	check(offsetof(struct uwifi_cdev_hdr, type) == 6, "type offset");
	check(offsetof(struct uwifi_cdev_hdr, len) == 8, "len offset");
	check(offsetof(struct uwifi_cdev_hdr, flags) == 12, "flags offset");
	check(offsetof(struct uwifi_cdev_hdr, reserved) == 14,
	    "reserved offset");
	check(UWIFI_CDEV_MAGIC == 0x46495755u, "magic value");
	check(UWIFI_CDEV_VERSION == 2, "protocol version");
	check(UWIFI_CDEV_MAX_MSG == 4096, "maximum message size");
	check(UWIFI_CDEV_MAX_FRAME == 2400, "maximum frame size");

	check(uwifi_cdev_payload_size(UWIFI_CDEV_CMD_ATTACH) == 10,
	    "attach payload size");
	check(uwifi_cdev_payload_size(UWIFI_CDEV_CMD_DETACH) == 0,
	    "detach payload size");
	check(uwifi_cdev_payload_size(UWIFI_CDEV_CMD_RX) == 8,
	    "rx payload size");
	check(uwifi_cdev_payload_size(UWIFI_CDEV_CMD_TX_DONE) == 16,
	    "tx_done payload size");
	check(uwifi_cdev_payload_size(UWIFI_CDEV_CMD_ECHO) == 8,
	    "echo command payload size");
	check(uwifi_cdev_payload_size(UWIFI_CDEV_EVT_ACK) == 8,
	    "ack payload size");
	check(uwifi_cdev_payload_size(UWIFI_CDEV_EVT_NAK) == 8,
	    "nak payload size");
	check(uwifi_cdev_payload_size(UWIFI_CDEV_EVT_TX) == 16,
	    "tx event payload size");
	check(uwifi_cdev_payload_size(UWIFI_CDEV_EVT_SCAN_START) == 0,
	    "scan start payload size");
	check(uwifi_cdev_payload_size(UWIFI_CDEV_EVT_SCAN_CHAN) == 4,
	    "scan channel payload size");
	check(uwifi_cdev_payload_size(UWIFI_CDEV_EVT_SCAN_END) == 0,
	    "scan end payload size");
	check(uwifi_cdev_payload_size(UWIFI_CDEV_EVT_SET_CHANNEL) == 4,
	    "set channel payload size");
	check(uwifi_cdev_payload_size(UWIFI_CDEV_EVT_VIF_ADD) == 12,
	    "vif add payload size");
	check(uwifi_cdev_payload_size(UWIFI_CDEV_EVT_START) == 0,
	    "start payload size");
	check(uwifi_cdev_payload_size(UWIFI_CDEV_EVT_STOP) == 0,
	    "stop payload size");
	check(uwifi_cdev_payload_size(UWIFI_CDEV_EVT_BSS) == 10,
	    "bss payload size");
	check(uwifi_cdev_payload_size(UWIFI_CDEV_EVT_ECHO) == 8,
	    "echo event payload size");
	check(uwifi_cdev_payload_size(UWIFI_CDEV_EVT_STA_ADD) == 20,
	    "sta add payload size");
	check(uwifi_cdev_payload_size(UWIFI_CDEV_EVT_STA_REMOVE) == 6,
	    "sta remove payload size");
	check(uwifi_cdev_payload_size(0x1234) == SIZE_MAX,
	    "unknown type has no fixed payload");
}

static void
test_golden_attach(void)
{
	struct uwifi_cdev_attach at;
	struct uwifi_cdev_msg msg;
	uint8_t buf[64];
	ssize_t n;

	memset(&at, 0, sizeof(at));
	at.version = htole16(UWIFI_CDEV_VERSION);
	at.mac[0] = 0x66;
	at.mac[1] = 0x55;
	at.mac[2] = 0x44;
	at.mac[3] = 0x33;
	at.mac[4] = 0x22;
	at.mac[5] = 0x11;
	at.max_msg = htole16(UWIFI_CDEV_MAX_MSG);
	n = uwifi_cdev_msg_build(buf, sizeof(buf), UWIFI_CDEV_CMD_ATTACH, 0,
	    &at, sizeof(at), NULL, 0);
	check_rc(n, (long long)sizeof(golden_attach), "golden attach length");
	check(memcmp(buf, golden_attach, sizeof(golden_attach)) == 0,
	    "golden attach bytes");

	check_rc(uwifi_cdev_msg_parse(buf, sizeof(golden_attach), &msg),
	    (long long)sizeof(golden_attach), "parse golden attach");
	check(msg.type == UWIFI_CDEV_CMD_ATTACH, "golden attach type");
	check(msg.payload_len == sizeof(at), "golden attach payload length");
	check(msg.frame_len == 0 && msg.frame == NULL,
	    "golden attach has no frame");
	check(memcmp(msg.payload, &at, sizeof(at)) == 0,
	    "golden attach payload bytes");
}

static void
test_round_trips(void)
{
	struct uwifi_cdev_msg msg;
	uint8_t buf[UWIFI_CDEV_MAX_MSG];
	uint8_t frame[256];
	ssize_t n;

	fill_bytes(frame, sizeof(frame), 0x40);

	/* RX command with a frame. */
	{
		struct uwifi_cdev_rx rx;

		memset(&rx, 0, sizeof(rx));
		rx.rssi = -42;
		rx.freq = htole16(2432);
		rx.len = htole16(120);
		n = uwifi_cdev_msg_build(buf, sizeof(buf), UWIFI_CDEV_CMD_RX, 0,
		    &rx, sizeof(rx), frame, 120);
		check_rc(n, 16 + 8 + 120, "build rx");
		check_rc(uwifi_cdev_msg_parse(buf, (size_t)n, &msg), n,
		    "parse rx");
		check(msg.type == UWIFI_CDEV_CMD_RX, "rx type");
		check(msg.payload_len == 8, "rx payload length");
		check(msg.frame_len == 120, "rx frame length");
		check(msg.frame != NULL && memcmp(msg.frame, frame, 120) == 0,
		    "rx frame bytes");
		check((int8_t)msg.payload[0] == -42, "rx rssi");
		check(peek16(msg.payload, 2) == 2432, "rx freq");
	}

	/* TX event: cookie, flags, rate, length, TID and the MPDU. */
	{
		struct uwifi_cdev_tx tx;
		struct uwifi_cdev_msg parsed;
		uint8_t small[24];

		fill_bytes(small, sizeof(small), 0x01);
		memset(&tx, 0, sizeof(tx));
		tx.cookie = htole64(0x1122334455667788ULL);
		tx.flags = htole16(UWIFI_CDEV_TX_F_MGMT);
		tx.rate = htole16(12);
		tx.len = htole16(sizeof(small));
		tx.tid = htole16(5);
		n = uwifi_cdev_msg_build(buf, sizeof(buf), UWIFI_CDEV_EVT_TX, 0,
		    &tx, sizeof(tx), small, sizeof(small));
		check_rc(n, 16 + 16 + 24, "build tx");
		check_rc(uwifi_cdev_msg_parse(buf, (size_t)n, &parsed), n,
		    "parse tx");
		check(parsed.type == UWIFI_CDEV_EVT_TX, "tx type");
		check(parsed.frame_len == sizeof(small), "tx frame length");
		check(memcmp(parsed.frame, small, sizeof(small)) == 0,
		    "tx frame bytes");
	}

	/* TX_DONE command. */
	{
		struct uwifi_cdev_tx_done done;

		memset(&done, 0, sizeof(done));
		done.cookie = htole64(42);
		done.acked = 1;
		done.rc = 0;
		n = uwifi_cdev_msg_build(buf, sizeof(buf),
		    UWIFI_CDEV_CMD_TX_DONE, 0, &done, sizeof(done), NULL, 0);
		check_rc(n, 16 + 16, "build tx_done");
		check_rc(uwifi_cdev_msg_parse(buf, (size_t)n, &msg), n,
		    "parse tx_done");
		check(msg.type == UWIFI_CDEV_CMD_TX_DONE, "tx_done type");
		check(msg.payload_len == 16, "tx_done payload length");
	}

	/* Channel event. */
	{
		struct uwifi_cdev_chan chan;

		memset(&chan, 0, sizeof(chan));
		chan.freq = htole16(5180);
		chan.dwell = htole16(120);
		n = uwifi_cdev_msg_build(buf, sizeof(buf),
		    UWIFI_CDEV_EVT_SCAN_CHAN, 0, &chan, sizeof(chan), NULL, 0);
		check_rc(n, 16 + 4, "build chan");
		check_rc(uwifi_cdev_msg_parse(buf, (size_t)n, &msg), n,
		    "parse chan");
		check(msg.type == UWIFI_CDEV_EVT_SCAN_CHAN, "chan type");
		check(peek16(msg.payload, 0) == 5180, "chan freq");
		check(peek16(msg.payload, 2) == 120, "chan dwell");
	}

	/* BSS event. */
	{
		struct uwifi_cdev_bss bss;

		memset(&bss, 0, sizeof(bss));
		bss.bssid[0] = 0x02;
		bss.bssid[5] = 0xee;
		bss.state = UWIFI_CDEV_STATE_RUN;
		bss.aid = htole16(7);
		n = uwifi_cdev_msg_build(buf, sizeof(buf), UWIFI_CDEV_EVT_BSS, 0,
		    &bss, sizeof(bss), NULL, 0);
		check_rc(n, 16 + 10, "build bss");
		check_rc(uwifi_cdev_msg_parse(buf, (size_t)n, &msg), n,
		    "parse bss");
		check(msg.type == UWIFI_CDEV_EVT_BSS, "bss type");
		check(msg.payload_len == 10, "bss payload length");
		check(msg.payload[0] == 0x02 && msg.payload[5] == 0xee,
		    "bss bssid bytes");
		check(msg.payload[6] == UWIFI_CDEV_STATE_RUN, "bss state");
		check(peek16(msg.payload, 8) == 7, "bss aid");
	}

	/* STA_ADD: the peer's negotiated capabilities. */
	{
		struct uwifi_cdev_sta sta;

		memset(&sta, 0, sizeof(sta));
		sta.mac[0] = 0xfc;
		sta.mac[5] = 0x11;
		sta.flags = htole16(UWIFI_CDEV_STA_F_HT);
		sta.aid = htole16(9);
		sta.rates = htole16(0x033f);
		sta.ht_cap = htole16(0x002c);
		sta.ht_param = 0x17;
		sta.ht_mcs = htole32(0xff);
		n = uwifi_cdev_msg_build(buf, sizeof(buf),
		    UWIFI_CDEV_EVT_STA_ADD, 0, &sta, sizeof(sta), NULL, 0);
		check_rc(n, 16 + 20, "build sta");
		check_rc(uwifi_cdev_msg_parse(buf, (size_t)n, &msg), n,
		    "parse sta");
		check(msg.type == UWIFI_CDEV_EVT_STA_ADD, "sta type");
		check(msg.payload_len == 20, "sta payload length");
		check(msg.payload[0] == 0xfc && msg.payload[5] == 0x11,
		    "sta mac bytes");
		check(peek16(msg.payload, 6) == UWIFI_CDEV_STA_F_HT,
		    "sta flags");
		check(peek16(msg.payload, 8) == 9, "sta aid");
		check(peek16(msg.payload, 10) == 0x033f, "sta rates");
		check(peek16(msg.payload, 12) == 0x002c, "sta ht cap");
		check(msg.payload[14] == 0x17, "sta ht param");
		check(peek32(msg.payload, 16) == 0xff, "sta ht mcs");
	}

	/* STA_REMOVE carries the MAC alone. */
	{
		uint8_t mac[6] = { 0xfc, 0x22, 0x1c, 0x40, 0x2e, 0xa8 };

		n = uwifi_cdev_msg_build(buf, sizeof(buf),
		    UWIFI_CDEV_EVT_STA_REMOVE, 0, mac, sizeof(mac), NULL, 0);
		check_rc(n, 16 + 6, "build sta remove");
		check_rc(uwifi_cdev_msg_parse(buf, (size_t)n, &msg), n,
		    "parse sta remove");
		check(msg.type == UWIFI_CDEV_EVT_STA_REMOVE, "sta remove type");
		check(msg.payload_len == 6, "sta remove payload length");
		check(memcmp(msg.payload, mac, sizeof(mac)) == 0,
		    "sta remove mac");
	}

	/* ECHO event with data. */
	{
		struct uwifi_cdev_echo echo;
		uint8_t data[32];

		fill_bytes(data, sizeof(data), 0x77);
		memset(&echo, 0, sizeof(echo));
		echo.seq = htole32(1000);
		echo.len = htole16(sizeof(data));
		n = uwifi_cdev_msg_build(buf, sizeof(buf), UWIFI_CDEV_EVT_ECHO, 0,
		    &echo, sizeof(echo), data, sizeof(data));
		check_rc(n, 16 + 8 + 32, "build echo");
		check_rc(uwifi_cdev_msg_parse(buf, (size_t)n, &msg), n,
		    "parse echo");
		check(msg.type == UWIFI_CDEV_EVT_ECHO, "echo type");
		check(msg.frame_len == sizeof(data), "echo data length");
		check(memcmp(msg.frame, data, sizeof(data)) == 0,
		    "echo data bytes");
		check(peek32(msg.payload, 0) == 1000, "echo sequence");
	}
}

static void
test_rejects(void)
{
	struct uwifi_cdev_attach at;
	struct uwifi_cdev_msg msg;
	uint8_t buf[UWIFI_CDEV_MAX_MSG];
	uint8_t raw[UWIFI_CDEV_MAX_MSG];
	uint8_t frame[UWIFI_CDEV_MAX_FRAME + 1];
	ssize_t n;

	memset(&at, 0, sizeof(at));
	at.version = htole16(UWIFI_CDEV_VERSION);
	at.max_msg = htole16(UWIFI_CDEV_MAX_MSG);
	n = uwifi_cdev_msg_build(buf, sizeof(buf), UWIFI_CDEV_CMD_ATTACH, 0,
	    &at, sizeof(at), NULL, 0);
	check_rc(n, 26, "reject fixture build");

	/* Bad magic. */
	memcpy(raw, buf, (size_t)n);
	poke32(raw, 0, 0x41414141);
	check_rc(uwifi_cdev_msg_parse(raw, (size_t)n, &msg), -EPROTO,
	    "reject bad magic");

	/* Bad version. */
	memcpy(raw, buf, (size_t)n);
	poke16(raw, 4, UWIFI_CDEV_VERSION + 1);
	check_rc(uwifi_cdev_msg_parse(raw, (size_t)n, &msg), -EPROTO,
	    "reject bad version");

	/* Header length smaller than the header itself. */
	memcpy(raw, buf, (size_t)n);
	poke32(raw, 8, 8);
	check_rc(uwifi_cdev_msg_parse(raw, (size_t)n, &msg), -EPROTO,
	    "reject short declared length");

	/* Header length larger than the maximum message. */
	memcpy(raw, buf, (size_t)n);
	poke32(raw, 8, UWIFI_CDEV_MAX_MSG + 1);
	check_rc(uwifi_cdev_msg_parse(raw, (size_t)n, &msg), -EMSGSIZE,
	    "reject oversized message length");

	/* Declared message is longer than the bytes supplied. */
	check_rc(uwifi_cdev_msg_parse(buf, (size_t)n - 1, &msg), -EAGAIN,
	    "reject truncated message");

	/* Too short for even a header. */
	check_rc(uwifi_cdev_msg_parse(buf, 10, &msg), -EAGAIN,
	    "reject short buffer");

	/* Fixed payload does not fit in the declared length. */
	memcpy(raw, buf, (size_t)n);
	poke32(raw, 8, 16 + 4);
	check_rc(uwifi_cdev_msg_parse(raw, 16 + 4, &msg), -EPROTO,
	    "reject short attach payload");

	/* Frame bytes on a type that carries none. */
	memcpy(raw, buf, (size_t)n);
	poke32(raw, 8, 16 + 10 + 1);
	check_rc(uwifi_cdev_msg_parse(raw, 16 + 10 + 1, &msg), -EPROTO,
	    "reject frame on attach");

	/* Builder bounds. */
	check_rc(uwifi_cdev_msg_build(buf, 10, UWIFI_CDEV_CMD_ATTACH, 0,
	    &at, sizeof(at), NULL, 0), -EMSGSIZE, "build into short buffer");
	fill_bytes(frame, sizeof(frame), 0);
	check_rc(uwifi_cdev_msg_build(buf, sizeof(buf), UWIFI_CDEV_EVT_TX, 0,
	    NULL, 0, frame, UWIFI_CDEV_MAX_FRAME + 1), -EMSGSIZE,
	    "build oversized frame");
	check_rc(uwifi_cdev_msg_build(NULL, 64, UWIFI_CDEV_CMD_DETACH, 0,
	    NULL, 0, NULL, 0), -EINVAL, "build NULL buffer");
	check_rc(uwifi_cdev_msg_parse(NULL, 32, &msg), -EINVAL,
	    "parse NULL buffer");

	/* Oversized frame in a raw TX message: header says 16 + 16 + 2401. */
	{
		struct uwifi_cdev_tx tx;
		uint32_t total = 16 + 16 + UWIFI_CDEV_MAX_FRAME + 1;

		memset(raw, 0, sizeof(raw));
		poke32(raw, 0, UWIFI_CDEV_MAGIC);
		poke16(raw, 4, UWIFI_CDEV_VERSION);
		poke16(raw, 6, UWIFI_CDEV_EVT_TX);
		poke32(raw, 8, total);
		memset(&tx, 0, sizeof(tx));
		tx.len = htole16(UWIFI_CDEV_MAX_FRAME + 1);
		memcpy(raw + 16, &tx, sizeof(tx));
		check_rc(uwifi_cdev_msg_parse(raw, total, &msg), -EMSGSIZE,
		    "reject oversized frame");
	}

	/* Embedded frame length disagrees with the bytes that follow. */
	{
		struct uwifi_cdev_tx tx;
		uint8_t small[60];

		fill_bytes(small, sizeof(small), 0x10);
		memset(&tx, 0, sizeof(tx));
		tx.len = htole16(sizeof(small) - 1);
		n = uwifi_cdev_msg_build(buf, sizeof(buf), UWIFI_CDEV_EVT_TX, 0,
		    &tx, sizeof(tx), small, sizeof(small));
		check_rc(n, 16 + 16 + 60, "mismatch fixture build");
		check_rc(uwifi_cdev_msg_parse(buf, (size_t)n, &msg), -EPROTO,
		    "reject embedded length mismatch");
	}

	/* An unknown type is carried as opaque payload, not rejected. */
	{
		uint8_t payload[4] = { 1, 2, 3, 4 };

		n = uwifi_cdev_msg_build(buf, sizeof(buf), 0x9f, 0, payload,
		    sizeof(payload), NULL, 0);
		check_rc(n, 20, "build unknown type");
		check_rc(uwifi_cdev_msg_parse(buf, (size_t)n, &msg), n,
		    "parse unknown type");
		check(msg.type == 0x9f, "unknown type kept");
		check(msg.payload_len == 4 && msg.frame_len == 0,
		    "unknown type payload");
		check(memcmp(msg.payload, payload, sizeof(payload)) == 0,
		    "unknown type bytes");
	}
}

static void
test_stream(void)
{
	struct uwifi_cdev_stream *st;
	struct uwifi_cdev_attach at;
	struct uwifi_cdev_chan chan;
	struct uwifi_cdev_msg msg;
	uint8_t attach_msg[32];
	uint8_t chan_msg[32];
	uint8_t combined[64];
	uint8_t bad[32];
	uint8_t *big;
	ssize_t attach_len, chan_len;
	ssize_t n;
	size_t i;

	st = calloc(1, sizeof(*st));
	big = calloc(1, UWIFI_CDEV_STREAM_SIZE + 1);
	check(st != NULL && big != NULL, "stream allocations");
	if (st == NULL || big == NULL) {
		free(st);
		free(big);
		return;
	}
	uwifi_cdev_stream_init(st);

	memset(&at, 0, sizeof(at));
	at.version = htole16(UWIFI_CDEV_VERSION);
	at.max_msg = htole16(UWIFI_CDEV_MAX_MSG);
	attach_len = uwifi_cdev_msg_build(attach_msg, sizeof(attach_msg),
	    UWIFI_CDEV_CMD_ATTACH, 0, &at, sizeof(at), NULL, 0);
	check_rc(attach_len, 26, "stream attach build");

	memset(&chan, 0, sizeof(chan));
	chan.freq = htole16(2412);
	chan.dwell = htole16(60);
	chan_len = uwifi_cdev_msg_build(chan_msg, sizeof(chan_msg),
	    UWIFI_CDEV_EVT_SET_CHANNEL, 0, &chan, sizeof(chan), NULL, 0);
	check_rc(chan_len, 20, "stream chan build");

	/* Split read: a prefix must not be parsed yet. */
	check_rc(uwifi_cdev_stream_feed(st, attach_msg, 8), 0,
	    "feed attach prefix");
	check_rc(uwifi_cdev_stream_peek(st, &msg), 0, "peek attach prefix");
	check_rc(uwifi_cdev_stream_feed(st, attach_msg + 8,
	    (size_t)(attach_len - 8)), 0, "feed attach remainder");
	check_rc(uwifi_cdev_stream_peek(st, &msg), attach_len,
	    "peek complete attach");
	check(msg.type == UWIFI_CDEV_CMD_ATTACH, "stream attach type");
	uwifi_cdev_stream_consume(st, (size_t)attach_len);
	check(st->len == 0, "stream empty after consume");
	check_rc(uwifi_cdev_stream_peek(st, &msg), 0, "peek empty stream");

	/* Coalesced read: two messages in one feed. */
	memcpy(combined, attach_msg, (size_t)attach_len);
	memcpy(combined + attach_len, chan_msg, (size_t)chan_len);
	check_rc(uwifi_cdev_stream_feed(st, combined,
	    (size_t)(attach_len + chan_len)), 0, "feed coalesced messages");
	check_rc(uwifi_cdev_stream_peek(st, &msg), attach_len,
	    "peek coalesced first");
	check(msg.type == UWIFI_CDEV_CMD_ATTACH, "coalesced first type");
	uwifi_cdev_stream_consume(st, (size_t)attach_len);
	check_rc(uwifi_cdev_stream_peek(st, &msg), chan_len,
	    "peek coalesced second");
	check(msg.type == UWIFI_CDEV_EVT_SET_CHANNEL, "coalesced second type");
	check(peek16(msg.payload, 0) == 2412, "coalesced second freq");
	uwifi_cdev_stream_consume(st, (size_t)chan_len);
	check(st->len == 0, "stream empty after coalesced consume");

	/* One byte at a time: nothing parses until the last byte arrives. */
	for (i = 0; i < (size_t)attach_len; i++) {
		check_rc(uwifi_cdev_stream_feed(st, attach_msg + i, 1), 0,
		    "feed byte");
		n = uwifi_cdev_stream_peek(st, &msg);
		if (i + 1 < (size_t)attach_len)
			check_rc(n, 0, "peek while incomplete");
		else
			check_rc(n, attach_len, "peek when complete");
	}
	uwifi_cdev_stream_consume(st, (size_t)attach_len);

	/* Bad magic is reported as soon as the header is present. */
	memset(bad, 0, sizeof(bad));
	poke32(bad, 0, 0x41414141);
	poke16(bad, 4, UWIFI_CDEV_VERSION);
	poke16(bad, 6, UWIFI_CDEV_EVT_START);
	poke32(bad, 8, 16);
	check_rc(uwifi_cdev_stream_feed(st, bad, 16), 0, "feed bad magic");
	check_rc(uwifi_cdev_stream_peek(st, &msg), -EPROTO,
	    "peek bad magic");
	uwifi_cdev_stream_reset(st);

	/* Oversized declared length is reported from the header too. */
	poke32(bad, 0, UWIFI_CDEV_MAGIC);
	poke16(bad, 6, UWIFI_CDEV_EVT_TX);
	poke32(bad, 8, UWIFI_CDEV_MAX_MSG + 1);
	check_rc(uwifi_cdev_stream_feed(st, bad, 16), 0, "feed bad length");
	check_rc(uwifi_cdev_stream_peek(st, &msg), -EMSGSIZE,
	    "peek oversized length");
	uwifi_cdev_stream_reset(st);

	/* A full reassembly buffer refuses more bytes instead of overrunning. */
	check_rc(uwifi_cdev_stream_feed(st, big, UWIFI_CDEV_STREAM_SIZE), 0,
	    "fill stream buffer");
	check_rc(uwifi_cdev_stream_feed(st, big, 1), -ENOSPC,
	    "reject stream overflow");
	uwifi_cdev_stream_reset(st);
	check(st->len == 0, "stream reset");

	/* Consuming more than is buffered empties the stream safely. */
	check_rc(uwifi_cdev_stream_feed(st, attach_msg, 4), 0, "feed short");
	uwifi_cdev_stream_consume(st, 100);
	check(st->len == 0, "over-consume empties stream");

	free(big);
	free(st);
}

int
main(void)
{
	test_constants();
	test_golden_attach();
	test_round_trips();
	test_rejects();
	test_stream();
	if (failures != 0) {
		fprintf(stderr, "cdev codec: %d check(s) failed\n", failures);
		return (1);
	}
	printf("cdev codec: OK\n");
	return (0);
}