/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * FreeBSD bridge: the kernel net80211 (if_uwifi) asks for frames/control
 * through the "uwifi" generic-netlink family; this file maps those to the
 * mac80211-substitute API of the userspace HAL (lkpi80211_drv_*), and the
 * HAL's receive/TX-completion/scan events back to the kernel.
 *
 * Threading: the HAL's USB event thread runs the driver; this bridge runs in
 * the daemon's main thread (the genl poll loop).  The substitute serializes
 * the driver entry points, so both may call into it.
 */
#include <errno.h>
#include <pthread.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#include <linux/skbuff.h>
#include <linux/etherdevice.h>
#include <net/mac80211.h>

#include "linuxkpi_80211.h"

#include "uwifi_genl.h"
#include "uwifi_genl_client.h"
#include "uwifi_genl_bridge.h"

#define UWIFI_TXMAP_MAX		128
#define UWIFI_TXMAP_STALE_MS	3000

struct uwifi_txmap {
	const struct sk_buff	*skb;
	uint64_t		cookie;
	uint64_t		stamp;		/* CLOCK_MONOTONIC ms */
};

struct uwifi_bridge {
	struct uwifi_genl	*genl;
	struct ieee80211_hw	*hw;
	struct ieee80211_vif	*vif;
	struct ieee80211_sta	*sta;
	pthread_mutex_t		lock;
	struct uwifi_txmap	txmap[UWIFI_TXMAP_MAX];
	struct uwifi_bridge_stats stats;
	int			started;
	int			stop;
};

static struct uwifi_bridge g_bridge;

/*
 * bridge_tx() runs in the daemon's main thread while bridge_tx_complete() is
 * called from the HAL's event thread; the counters are updated from both.
 */
static void
stat_inc(uint64_t *counter)
{
	__atomic_add_fetch(counter, 1, __ATOMIC_RELAXED);
}

static uint64_t
now_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ((uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000);
}

/*
 * Remember which kernel cookie a skb belongs to so the HAL's tx_complete
 * callback can tell the kernel which frame completed.  The table used to
 * silently drop the mapping when full; the kernel then never got a TX_DONE
 * for that frame and leaked its txq entry.  UWFI_TXQ_MAX lost completions
 * later made the driver reject every TX (auth frames included), which is how
 * the intermittent association stall looked.  Never drop silently: either
 * reuse a stale slot (the HAL will never complete a frame this old) or
 * report the failure so the caller can complete the frame immediately.
 */
static int
txmap_add(const struct sk_buff *skb, uint64_t cookie)
{
	uint64_t now = now_ms();
	int i, stale = -1;

	pthread_mutex_lock(&g_bridge.lock);
	for (i = 0; i < UWIFI_TXMAP_MAX; i++) {
		if (g_bridge.txmap[i].skb == NULL) {
			g_bridge.txmap[i].skb = skb;
			g_bridge.txmap[i].cookie = cookie;
			g_bridge.txmap[i].stamp = now;
			pthread_mutex_unlock(&g_bridge.lock);
			return (1);
		}
		if (stale < 0 &&
		    now - g_bridge.txmap[i].stamp > UWIFI_TXMAP_STALE_MS)
			stale = i;
	}
	if (stale >= 0) {
		g_bridge.txmap[stale].skb = skb;
		g_bridge.txmap[stale].cookie = cookie;
		g_bridge.txmap[stale].stamp = now;
		pthread_mutex_unlock(&g_bridge.lock);
		return (1);
	}
	pthread_mutex_unlock(&g_bridge.lock);
	return (0);
}

static uint64_t
txmap_take(const struct sk_buff *skb)
{
	uint64_t cookie = 0;
	int i;

	pthread_mutex_lock(&g_bridge.lock);
	for (i = 0; i < UWIFI_TXMAP_MAX; i++) {
		if (g_bridge.txmap[i].skb == skb) {
			cookie = g_bridge.txmap[i].cookie;
			g_bridge.txmap[i].skb = NULL;
			g_bridge.txmap[i].cookie = 0;
			g_bridge.txmap[i].stamp = 0;
			break;
		}
	}
	pthread_mutex_unlock(&g_bridge.lock);
	return (cookie);
}

static uint8_t
map_iftype(uint8_t vif_type)
{
	switch (vif_type) {
	case 0: /* IEEE80211_M_IBSS */
		return (NL80211_IFTYPE_ADHOC);
	case 1: /* IEEE80211_M_STA */
		return (NL80211_IFTYPE_STATION);
	case 4: /* IEEE80211_M_HOSTAP */
		return (NL80211_IFTYPE_AP);
	case 5: /* IEEE80211_M_MONITOR */
		return (NL80211_IFTYPE_MONITOR);
	case 6: /* IEEE80211_M_MBSS */
		return (NL80211_IFTYPE_MESH_POINT);
	default:
		return (NL80211_IFTYPE_STATION);
	}
}

static void
bridge_attach_hw(struct ieee80211_hw *hw)
{
	char err[128];
	const uint8_t *mac;

	g_bridge.hw = hw;
	g_bridge.genl = uwifi_genl_open(UWIFI_GENL_NAME, err, sizeof(err));
	if (g_bridge.genl == NULL) {
		fprintf(stderr, "uwifi: genl: %s\n", err);
		return;
	}
	mac = hw->wiphy != NULL ? hw->wiphy->perm_addr : NULL;
	if (mac != NULL) {
		if (uwifi_genl_attach(g_bridge.genl, mac) != 0)
			fprintf(stderr, "uwifi: attach command failed\n");
	}
}

static int
bridge_attach(struct ieee80211_hw *hw)
{
	bridge_attach_hw(hw);
	if (g_bridge.genl == NULL)
		return (-ENODEV);
	return (lkpi80211_drv_start(hw));
}

static void
bridge_detach(struct ieee80211_hw *hw)
{
	(void)hw;
	if (g_bridge.genl != NULL) {
		uwifi_genl_detach(g_bridge.genl);
		uwifi_genl_close(g_bridge.genl);
		g_bridge.genl = NULL;
	}
}

static void
bridge_rx(struct ieee80211_hw *hw, struct ieee80211_rx_status *rs,
    struct sk_buff *skb)
{
	(void)hw;
	if (g_bridge.genl == NULL || rs == NULL || skb == NULL)
		return;
	stat_inc(&g_bridge.stats.rx_ev);
	if (getenv("UWIFI_BRIDGE_DEBUG") != NULL)
		fprintf(stderr, "bridge: RX len=%u freq=%u signal=%d\n",
		    skb->len, rs->freq, rs->signal);
	uwifi_genl_rx(g_bridge.genl, skb->data, skb->len, (int8_t)rs->signal,
	    rs->freq, (uint16_t)rs->rate_idx);
}

static void
bridge_tx_complete(struct ieee80211_hw *hw, struct sk_buff *skb)
{
	uint64_t cookie;

	(void)hw;
	if (g_bridge.genl == NULL || skb == NULL)
		return;
	cookie = txmap_take(skb);
	if (cookie == 0) {
		stat_inc(&g_bridge.stats.txdone_miss);
		if (getenv("UWIFI_BRIDGE_DEBUG") != NULL)
			fprintf(stderr,
			    "bridge: TXDONE-MISS (no cookie for skb)\n");
	}
	stat_inc(&g_bridge.stats.txdone);
	uwifi_genl_tx_done(g_bridge.genl, cookie, 1, 0);
}

static void
bridge_scan_complete(struct ieee80211_hw *hw)
{
	(void)hw;
	if (g_bridge.genl != NULL)
		uwifi_genl_scan_done(g_bridge.genl);
}

static const struct lkpi80211_bridge_ops uwifi_bridge_ops = {
	.attach = bridge_attach,
	.detach = bridge_detach,
	.rx = bridge_rx,
	.tx_complete = bridge_tx_complete,
	.scan_complete = bridge_scan_complete,
};

/*
 * Decode the CCMP header of an outbound data frame.  The CCMP header follows
 * the 802.11 MAC header (24 bytes, +2 for QoS, +6 when address4 is present);
 * its fourth byte carries the Key ID in bits 6-7 (0 = pairwise key, 1-3 =
 * group key) while the 6-byte packet number spans bytes 0,1,4,5,6,7.  A
 * nonzero Key ID on a unicast frame means net80211 fell back to the group
 * key, which the AP cannot use to decrypt that frame.
 */
static void
bridge_tx_ccmp(const uint8_t *frame, size_t len, int *keyid, uint64_t *pn)
{
	size_t hdrlen = 24;

	*keyid = -1;
	*pn = 0;
	if ((frame[1] & 0x40) == 0)	/* Protected bit clear */
		return;
	if ((frame[0] & 0x80) != 0 && (frame[0] & 0x08) != 0)	/* QoS data */
		hdrlen += 2;
	if ((frame[1] & 0x03) == 0x03)	/* ToDS and FromDS: address4 */
		hdrlen += 6;
	if (len < hdrlen + 8)
		return;
	*keyid = (frame[hdrlen + 3] >> 6) & 0x3;
	*pn = ((uint64_t)frame[hdrlen + 0] << 0) |
	      ((uint64_t)frame[hdrlen + 1] << 8) |
	      ((uint64_t)frame[hdrlen + 4] << 16) |
	      ((uint64_t)frame[hdrlen + 5] << 24) |
	      ((uint64_t)frame[hdrlen + 6] << 32) |
	      ((uint64_t)frame[hdrlen + 7] << 40);
}

static void
bridge_tx(struct uwifi_genl_event *ev)
{
	struct sk_buff *skb;
	struct ieee80211_tx_info *info;
	const uint8_t *frame;
	uint8_t fc0;
	int ccmp_keyid = -1;
	uint64_t ccmp_pn = 0;

	if (ev->frame == NULL || ev->frame_len < 24) {
		stat_inc(&g_bridge.stats.tx_bad);
		return;
	}
	frame = ev->frame;
	fc0 = frame[0];
	stat_inc(&g_bridge.stats.tx_ev);
	if ((fc0 & 0x0c) == 0x00) {		/* management */
		switch (fc0 & 0xf0) {
		case 0xb0:			/* AUTH */
			stat_inc(&g_bridge.stats.tx_auth);
			break;
		case 0x00:			/* ASSOC_REQ */
		case 0x20:			/* REASSOC_REQ */
			stat_inc(&g_bridge.stats.tx_assoc);
			break;
		case 0x40:			/* PROBE_REQ */
			stat_inc(&g_bridge.stats.tx_probe);
			break;
		default:
			stat_inc(&g_bridge.stats.tx_other_mgmt);
			break;
		}
	} else if ((fc0 & 0x0c) == 0x08) {	/* data */
		stat_inc(&g_bridge.stats.tx_data);
	}
	/*
	 * The driver pushes its per-frame transmit descriptor into the skb
	 * headroom (48 bytes for rtw88).  Frames arriving from the kernel have
	 * no headroom, so reserve it here.
	 */
	skb = alloc_skb((unsigned int)ev->frame_len + 64, GFP_KERNEL);
	if (skb == NULL) {
		stat_inc(&g_bridge.stats.tx_alloc_fail);
		uwifi_genl_tx_done(g_bridge.genl, ev->cookie, 0, 1);
		return;
	}
	skb_reserve(skb, 64);
	skb_put(skb, (unsigned int)ev->frame_len);
	memcpy(skb->data, ev->frame, ev->frame_len);
	info = IEEE80211_SKB_CB(skb);
	memset(info, 0, sizeof(*info));
	info->control.rates[0].idx = 0;	/* 1 Mbit/s basic rate */
	info->control.rates[0].count = 1;
	info->flags = IEEE80211_TX_CTL_REQ_TX_STATUS;
	if (getenv("UWIFI_BRIDGE_DEBUG") != NULL) {
		bridge_tx_ccmp(ev->frame, ev->frame_len, &ccmp_keyid,
		    &ccmp_pn);
		fprintf(stderr,
		    "bridge: TX len=%u cookie=%llu flags=0x%x rate=%u/%u"
		    " sta=%p vif=%p hwkey=%p ftype=0x%02x fc0=0x%02x fc1=0x%02x"
		    " ccmp_keyid=%d ccmp_pn=%012llx\n",
		    (unsigned)ev->frame_len, (unsigned long long)ev->cookie,
		    (unsigned)info->flags,
		    (unsigned)info->control.rates[0].idx,
		    (unsigned)info->control.rates[0].count,
		    (void *)g_bridge.sta, (void *)g_bridge.vif,
		    (void *)info->control.hw_key,
		    (unsigned)(skb->data[0] & 0x0c),
		    (unsigned)skb->data[0], (unsigned)skb->data[1],
		    ccmp_keyid, (unsigned long long)ccmp_pn);
	}
	if (!txmap_add(skb, ev->cookie)) {
		stat_inc(&g_bridge.stats.txmap_full);
		if (getenv("UWIFI_BRIDGE_DEBUG") != NULL)
			fprintf(stderr, "bridge: TXMAP-FULL cookie=%llu len=%u\n",
			    (unsigned long long)ev->cookie,
			    (unsigned)ev->frame_len);
		uwifi_genl_tx_done(g_bridge.genl, ev->cookie, 0, ENOSPC);
		kfree_skb(skb);
		return;
	}
	stat_inc(&g_bridge.stats.tx_to_driver);
	lkpi80211_drv_tx(g_bridge.hw, g_bridge.vif, g_bridge.sta, skb);
}

static void
bridge_bss(struct uwifi_genl_event *ev)
{
	struct ieee80211_vif *vif = g_bridge.vif;
	struct ieee80211_bss_conf *bss;
	uint64_t changed = 0;

	if (vif == NULL)
		return;
	bss = &vif->bss_conf;
	if (memcmp(bss->addr, ev->bssid, 6) != 0) {
		memcpy(bss->addr, ev->bssid, 6);
		bss->bssid = bss->addr;
		changed |= BSS_CHANGED_BSSID;
	}
	vif->cfg.assoc = (ev->state == 5 /* IEEE80211_S_RUN */);
	vif->cfg.aid = 1;
	changed |= BSS_CHANGED_ASSOC;
	lkpi80211_drv_bss_changed(g_bridge.hw, vif, changed);
}

static int
bridge_handle(struct uwifi_genl_event *ev)
{
	switch (ev->cmd) {
	case UWIFI_EVT_TX:
		bridge_tx(ev);
		break;
	case UWIFI_EVT_SCAN_START:
		stat_inc(&g_bridge.stats.scan_start);
		lkpi80211_drv_scan_start(g_bridge.hw);
		break;
	case UWIFI_EVT_SCAN_CHAN:
	case UWIFI_EVT_SET_CHANNEL: {
		uint8_t ch = 0;

		stat_inc(&g_bridge.stats.set_channel);
		if (getenv("UWIFI_BRIDGE_DEBUG") != NULL)
			fprintf(stderr, "bridge: CHAN freq=%u\n", ev->freq);
		if (ev->freq >= 2412 && ev->freq <= 2472)
			ch = (uint8_t)((ev->freq - 2407) / 5);
		lkpi80211_drv_config_channel(g_bridge.hw, ev->freq, ch,
		    NL80211_BAND_2GHZ, NL80211_CHAN_WIDTH_20, ev->freq);
		break;
	}
	case UWIFI_EVT_SCAN_END:
		stat_inc(&g_bridge.stats.scan_end);
		lkpi80211_drv_scan_complete(g_bridge.hw);
		break;
	case UWIFI_EVT_VIF_ADD:
		stat_inc(&g_bridge.stats.vif_add);
		if (getenv("UWIFI_BRIDGE_DEBUG") != NULL)
			fprintf(stderr, "bridge: VIF_ADD type=%u\n",
			    ev->vif_type);
		g_bridge.vif = lkpi80211_drv_vif_add(g_bridge.hw,
		    map_iftype(ev->vif_type), ev->mac);
		break;
	case UWIFI_EVT_VIF_REMOVE:
		if (g_bridge.vif != NULL) {
			lkpi80211_drv_vif_remove(g_bridge.hw, g_bridge.vif);
			g_bridge.vif = NULL;
		}
		break;
	case UWIFI_EVT_START:
		stat_inc(&g_bridge.stats.start);
		if (getenv("UWIFI_BRIDGE_DEBUG") != NULL)
			fprintf(stderr, "bridge: START\n");
		if (!g_bridge.started) {
			if (lkpi80211_drv_start(g_bridge.hw) == 0)
				g_bridge.started = 1;
		}
		break;
	case UWIFI_EVT_STOP:
		if (g_bridge.started) {
			lkpi80211_drv_stop(g_bridge.hw, false);
			g_bridge.started = 0;
		}
		break;
	case UWIFI_EVT_BSS:
		stat_inc(&g_bridge.stats.bss);
		bridge_bss(ev);
		break;
	case UWIFI_EVT_STA_ADD:
		stat_inc(&g_bridge.stats.sta_add);
		if (g_bridge.vif != NULL) {
			g_bridge.sta = lkpi80211_drv_sta_add(g_bridge.hw,
			    g_bridge.vif, ev->mac, 1);
			if (g_bridge.sta != NULL) {
				lkpi80211_drv_sta_assoc(g_bridge.hw,
				    g_bridge.vif, g_bridge.sta, 1);
				lkpi80211_drv_sta_authorized(g_bridge.hw,
				    g_bridge.vif, g_bridge.sta);
			}
		}
		break;
	default:
		break;
	}
	return (0);
}

int
uwifi_genl_bridge_register(void)
{
	memset(&g_bridge, 0, sizeof(g_bridge));
	pthread_mutex_init(&g_bridge.lock, NULL);
	lkpi80211_bridge_register(&uwifi_bridge_ops, NULL);
	return (0);
}

int
uwifi_genl_bridge_poll(int timeout_ms)
{
	struct uwifi_genl_event ev;

	if (g_bridge.genl == NULL)
		return (0);
	{
		int r, n = 0;

		r = uwifi_genl_recv(g_bridge.genl, &ev, timeout_ms);
		if (r == 1) {
			bridge_handle(&ev);
			n++;
			/* Drain the rest of the burst without sleeping: the
			 * kernel drops events when this socket's receive
			 * buffer is full (see the SO_RCVBUF note in the
			 * client). */
			while (n < 64 &&
			    uwifi_genl_recv(g_bridge.genl, &ev, 0) == 1) {
				bridge_handle(&ev);
				n++;
			}
		} else if (r < 0 && getenv("UWIFI_BRIDGE_DEBUG") != NULL) {
			fprintf(stderr, "bridge: recv error %d\n", r);
		}
	}
	return (0);
}

void
uwifi_genl_bridge_dump_stats(void)
{
	struct uwifi_genl_stats cs;
	struct uwifi_bridge_stats *bs = &g_bridge.stats;

	uwifi_genl_get_stats(g_bridge.genl, &cs);
#define	SL(_field)	(unsigned long long)__atomic_load_n(&bs->_field, \
			    __ATOMIC_RELAXED)
	fprintf(stderr,
	    "bridge-stats: ev_recv=%llu parse_err=%llu recv_err=%llu "
	    "skipped=%llu batches=%llu multi_batches=%llu max_batch=%llu "
	    "rcvbuf=%d tx_ev=%llu auth=%llu assoc=%llu probe=%llu data=%llu "
	    "other_mgmt=%llu tx_bad=%llu tx_alloc_fail=%llu txmap_full=%llu "
	    "tx_to_driver=%llu txdone=%llu txdone_miss=%llu rx_ev=%llu "
	    "scan_start=%llu scan_end=%llu set_channel=%llu vif_add=%llu "
	    "start=%llu bss=%llu sta_add=%llu\n",
	    (unsigned long long)cs.ev_recv,
	    (unsigned long long)cs.parse_err,
	    (unsigned long long)cs.recv_err,
	    (unsigned long long)cs.skipped,
	    (unsigned long long)cs.recv_batches,
	    (unsigned long long)cs.multi_batches,
	    (unsigned long long)cs.max_batch,
	    cs.rcvbuf,
	    SL(tx_ev), SL(tx_auth), SL(tx_assoc), SL(tx_probe), SL(tx_data),
	    SL(tx_other_mgmt), SL(tx_bad), SL(tx_alloc_fail),
	    SL(txmap_full), SL(tx_to_driver), SL(txdone), SL(txdone_miss),
	    SL(rx_ev), SL(scan_start), SL(scan_end), SL(set_channel),
	    SL(vif_add), SL(start), SL(bss), SL(sta_add));
#undef	SL
}

void
uwifi_genl_bridge_stop(void)
{
	if (g_bridge.genl != NULL) {
		uwifi_genl_detach(g_bridge.genl);
		uwifi_genl_close(g_bridge.genl);
		g_bridge.genl = NULL;
	}
}
