/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * genl API on top of the OpenBSD /dev/uwifi character-device transport.
 *
 * The FreeBSD product path drives the userspace bridge through
 * uwifi_genl_*().  On OpenBSD the tunnel is a character device instead of a
 * generic-netlink family, so this file keeps those symbol names and their
 * semantics while the bytes move through uwifi_cdev_client.c.  The bridge
 * (uwifi_genl_bridge.c) and the daemon therefore compile unchanged.
 *
 * Event translation is deliberately explicit: the character device has its
 * own wire values in include/uwifi_cdev.h, while the bridge switches on the
 * existing enum uwifi_genl_evt.  The table below is the whole mapping and is
 * documented in adapters/openbsd/README.md.
 */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "uwifi_cdev_client.h"
#include "uwifi_genl.h"
#include "uwifi_genl_client.h"

/*
 * The bridge keeps the client opaque (`struct uwifi_genl *`); on this
 * platform the object behind it is the cdev client.
 */
struct uwifi_genl {
	struct uwifi_cdev	*cdev;
};

static void
genl_seterr(char *err, size_t errlen, const char *text)
{
	if (err != NULL && errlen != 0)
		(void)snprintf(err, errlen, "%s", text);
}

/* ------------------------------------------------------------------ */
/* event translation                                                   */
/* ------------------------------------------------------------------ */

/*
 * Character-device TX flags (include/uwifi_cdev.h) to the mac80211-compatible
 * flags the bridge tests.  The initial protocol has no A-MPDU bit, so
 * UWIFI_TX_F_AMPDU is never produced here.
 */
static uint32_t
map_tx_flags(uint16_t flags)
{
	uint32_t out = 0;

	if ((flags & UWIFI_CDEV_TX_F_MGMT) != 0)
		out |= UWIFI_TX_F_MGMT;
	if ((flags & UWIFI_CDEV_TX_F_NOACK) != 0)
		out |= UWIFI_TX_F_NOACK;
	return (out);
}

/*
 * VIF type mapping.  The character device carries the kernel's net80211
 * opmode value (OpenBSD: IBSS 0, STA 1, AHDEMO 3, HOSTAP 6, MONITOR 8), while
 * the bridge's map_iftype() expects enum uwifi_vif_type (IBSS 0, STA 1,
 * HOSTAP 4, MONITOR 5, MBSS 6).  The station value is identical on both
 * sides; the others are translated here.
 */
static uint8_t
map_vif_type(uint8_t opmode)
{
	switch (opmode) {
	case 0:
		return (UWIFI_VIF_IBSS);
	case 1:
		return (UWIFI_VIF_STA);
	case 3:
		/* AHDEMO has no mac80211 interface type; adhoc is the closest. */
		return (UWIFI_VIF_IBSS);
	case 4:
		/* mac80211-style hostap value; not an OpenBSD opmode. */
		return (UWIFI_VIF_HOSTAP);
	case 5:
		/* mac80211-style monitor value; not an OpenBSD opmode. */
		return (UWIFI_VIF_MONITOR);
	case 6:
		return (UWIFI_VIF_HOSTAP);
	case 8:
		return (UWIFI_VIF_MONITOR);
	default:
		return (UWIFI_VIF_STA);
	}
}

/*
 * Translate one character-device event into struct uwifi_genl_event.  Returns
 * 1 when the event is representable, 0 for a type the bridge has no consumer
 * for (those are counted as skipped by the client and normally never reach
 * this function).
 */
static int
cdev_event_to_genl(const struct uwifi_cdev_event *ce,
    struct uwifi_genl_event *ev)
{
	memset(ev, 0, sizeof(*ev));
	switch (ce->type) {
	case UWIFI_CDEV_EVT_TX:
		ev->cmd = UWIFI_EVT_TX;
		ev->frame = ce->frame;
		ev->frame_len = ce->frame_len;
		ev->cookie = ce->cookie;
		ev->rate = ce->rate;
		ev->tid = ce->tid;
		ev->flags = map_tx_flags(ce->flags);
		return (1);
	case UWIFI_CDEV_EVT_SCAN_START:
		ev->cmd = UWIFI_EVT_SCAN_START;
		return (1);
	case UWIFI_CDEV_EVT_SCAN_CHAN:
		ev->cmd = UWIFI_EVT_SCAN_CHAN;
		ev->freq = ce->freq;
		ev->dwell = ce->dwell;
		return (1);
	case UWIFI_CDEV_EVT_SCAN_END:
		ev->cmd = UWIFI_EVT_SCAN_END;
		return (1);
	case UWIFI_CDEV_EVT_SET_CHANNEL:
		ev->cmd = UWIFI_EVT_SET_CHANNEL;
		ev->freq = ce->freq;
		return (1);
	case UWIFI_CDEV_EVT_VIF_ADD:
		ev->cmd = UWIFI_EVT_VIF_ADD;
		ev->vif_type = map_vif_type(ce->vif_type);
		memcpy(ev->mac, ce->mac, sizeof(ev->mac));
		return (1);
	case UWIFI_CDEV_EVT_START:
		ev->cmd = UWIFI_EVT_START;
		return (1);
	case UWIFI_CDEV_EVT_STOP:
		ev->cmd = UWIFI_EVT_STOP;
		return (1);
	case UWIFI_CDEV_EVT_BSS:
		ev->cmd = UWIFI_EVT_BSS;
		memcpy(ev->bssid, ce->bssid, sizeof(ev->bssid));
		/* The kernel already sends the protocol-level state value
		 * (UWIFI_CDEV_STATE_RUN == the mac80211-compatible 5). */
		ev->state = ce->state;
		ev->aid = ce->aid;
		return (1);
	case UWIFI_CDEV_EVT_STA_ADD:
		/*
		 * The bridge's station-add consumer is the same one the FreeBSD
		 * path drives: the negotiated capability set goes straight into
		 * the driver's station record, so the firmware's rate-adaptation
		 * table is built from the real peer.
		 */
		ev->cmd = UWIFI_EVT_STA_ADD;
		memcpy(ev->mac, ce->mac, sizeof(ev->mac));
		ev->aid = ce->aid;
		ev->sta_rates = ce->sta_rates;
		ev->ht_cap = (ce->sta_flags & UWIFI_CDEV_STA_F_HT) != 0 ?
		    ce->ht_cap : 0;
		ev->ht_mcs = (ce->sta_flags & UWIFI_CDEV_STA_F_HT) != 0 ?
		    ce->ht_mcs : 0;
		ev->ht_param = (ce->sta_flags & UWIFI_CDEV_STA_F_HT) != 0 ?
		    ce->ht_param : 0;
		return (1);
	case UWIFI_CDEV_EVT_STA_REMOVE:
		ev->cmd = UWIFI_EVT_STA_REMOVE;
		memcpy(ev->mac, ce->mac, sizeof(ev->mac));
		return (1);
	case UWIFI_CDEV_EVT_ECHO:
		/*
		 * Test-only round trip.  The bridge has no case for it, so it
		 * is mapped to the neutral cmd and would fall through the
		 * switch if one ever arrived; the echo self-test drives the
		 * cdev client directly instead.
		 */
		ev->cmd = UWIFI_EVT_UNSPEC;
		ev->frame = ce->frame;
		ev->frame_len = ce->frame_len;
		ev->cookie = ce->seq;
		return (1);
	default:
		return (0);
	}
}

/* ------------------------------------------------------------------ */
/* client API                                                          */
/* ------------------------------------------------------------------ */

struct uwifi_genl *
uwifi_genl_open(const char *family, char *err, size_t errlen)
{
	struct uwifi_genl *g;

	/* One tunnel, one name: the family argument only keeps the FreeBSD
	 * API shape. */
	(void)family;
	if (err != NULL && errlen != 0)
		err[0] = '\0';
	g = calloc(1, sizeof(*g));
	if (g == NULL) {
		genl_seterr(err, errlen, "out of memory");
		return (NULL);
	}
	g->cdev = uwifi_cdev_open(NULL, err, errlen);
	if (g->cdev == NULL) {
		free(g);
		return (NULL);
	}
	fprintf(stderr, "uwifi: cdev transport %s open\n", UWIFI_CDEV_DEVICE);
	return (g);
}

void
uwifi_genl_close(struct uwifi_genl *g)
{
	if (g == NULL)
		return;
	uwifi_cdev_close(g->cdev);
	free(g);
}

int
uwifi_genl_fd(const struct uwifi_genl *g)
{
	return (g != NULL ? uwifi_cdev_fd(g->cdev) : -1);
}

void
uwifi_genl_get_stats(const struct uwifi_genl *g, struct uwifi_genl_stats *out)
{
	struct uwifi_cdev_stats cs;

	if (out == NULL)
		return;
	memset(out, 0, sizeof(*out));
	out->rcvbuf = -1;
	if (g == NULL)
		return;
	uwifi_cdev_get_stats(g->cdev, &cs);
	out->recv_calls = cs.recv_calls;
	out->recv_batches = cs.recv_batches;
	out->multi_batches = cs.multi_batches;
	out->max_batch = cs.max_batch;
	out->ev_recv = cs.ev_recv;
	out->parse_err = cs.parse_err;
	out->recv_err = cs.recv_err;
	out->skipped = cs.skipped;
	out->rcvbuf = cs.rcvbuf;
	/*
	 * The bridge's own printer already covers the fields above; print only
	 * the counters that are specific to the character-device transport.
	 * This function is called from the daemon's statistics path, so the
	 * line appears next to bridge-stats with no daemon change.
	 */
	fprintf(stderr,
	    "cdev-stats: attach_ack=%llu attach_nak=%llu short_reads=%llu "
	    "short_writes=%llu partial_msgs=%llu ring_drops=%llu "
	    "encode_err=%llu write_err=%llu tx_done=%llu\n",
	    (unsigned long long)cs.attach_ack,
	    (unsigned long long)cs.attach_nak,
	    (unsigned long long)cs.short_reads,
	    (unsigned long long)cs.short_writes,
	    (unsigned long long)cs.partial_msgs,
	    (unsigned long long)cs.ring_drops,
	    (unsigned long long)cs.encode_err,
	    (unsigned long long)cs.write_err,
	    (unsigned long long)cs.tx_done_sent);
}

int
uwifi_genl_attach(struct uwifi_genl *g, const uint8_t mac[6])
{
	int rc;

	if (g == NULL)
		return (-EINVAL);
	rc = uwifi_cdev_attach(g->cdev, mac);
	if (rc == 0) {
		/* One line so a daemon log shows the handshake completed instead
		 * of only showing that the device was opened. */
		fprintf(stderr, "uwifi: cdev attach ack\n");
	}
	return (rc);
}

int
uwifi_genl_detach(struct uwifi_genl *g)
{
	if (g == NULL)
		return (-EINVAL);
	return (uwifi_cdev_detach(g->cdev));
}

int
uwifi_genl_rx(struct uwifi_genl *g, const void *frame, size_t len, int8_t rssi,
    uint32_t freq)
{
	if (g == NULL)
		return (-EINVAL);
	return (uwifi_cdev_rx(g->cdev, frame, len, rssi, freq));
}

int
uwifi_genl_tx_done(struct uwifi_genl *g, uint64_t cookie, int acked, int rc)
{
	if (g == NULL)
		return (-EINVAL);
	return (uwifi_cdev_tx_done(g->cdev, cookie, acked, rc));
}

int
uwifi_genl_ba_start(struct uwifi_genl *g, const uint8_t mac[6], uint8_t tid)
{
	if (g == NULL)
		return (0);
	return (uwifi_cdev_ba_start(g->cdev, mac, tid));
}

int
uwifi_genl_recv(struct uwifi_genl *g, struct uwifi_genl_event *ev,
    int timeout_ms)
{
	struct uwifi_cdev_event ce;
	int r;

	if (g == NULL || ev == NULL)
		return (-EINVAL);
	for (;;) {
		r = uwifi_cdev_recv(g->cdev, &ce, timeout_ms);
		if (r < 0) {
			if (r == -EIO) {
				/*
				 * The tunnel is gone for good: the character
				 * device hit EOF or a read error.  There is no
				 * transparent reconnect, and the bridge poll
				 * loop has no error channel, so the daemon must
				 * exit nonzero for the service manager to treat
				 * this as a failure and restart it cleanly.
				 */
				fprintf(stderr,
				    "uwifi: cdev tunnel lost (no reconnect), "
				    "exiting\n");
				(void)fflush(NULL);
				_exit(1);
			}
			return (r);
		}
		if (r == 0)
			return (0);
		if (cdev_event_to_genl(&ce, ev) != 0)
			return (1);
		/* Not representable: keep draining without blocking.  The
		 * client normally filters these already. */
		timeout_ms = 0;
	}
}