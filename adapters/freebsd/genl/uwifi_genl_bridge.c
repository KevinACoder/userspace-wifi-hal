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
#include "lkpi_txlat.h"

#include "uwifi_genl.h"
#include "uwifi_genl_client.h"
#include "uwifi_genl_bridge.h"

/*
 * Where data frames enter the driver by default on this build.
 *
 * On the OpenBSD character-device transport the queue route costs several
 * milliseconds per frame: the frame's own entry statements measure in
 * microseconds, the wait sits in the queue hand-off and its worker, and the
 * same traffic through the driver's own transmit entry runs at more than
 * twice the rate (measured on the bench link; the management route is
 * unaffected because its volume is trivial and it carries the association
 * protection).  Data frames therefore take the driver entry directly there.
 * A build that enables aggregation has to move them back to the queue route.
 */
#ifdef __OpenBSD__
#define	UWIFI_TXQ_DATA_DEFAULT	0
#else
#define	UWIFI_TXQ_DATA_DEFAULT	1
#endif

/*
 * Per-frame bridge cookie.  The kernel assigns a 64-bit cookie to every TX
 * event and the HAL's tx_complete callback gets the same skb back, so the
 * cookie travels in the skb control block instead of a side table.  The area
 * after struct ieee80211_tx_info is unused by the mac80211 substitute and by
 * rtw88; the static assertion keeps it inside skb->cb.
 */
struct uwifi_bridge_cb {
	uint64_t	cookie;
	uint32_t	magic;
};

#define UWIFI_BRIDGE_CB_MAGIC	0x57554649u	/* "WUFI" */

/*
 * The cookie follows the transmit-timeline record (lkpi_txlat.h owns the area
 * right behind struct ieee80211_tx_info), so the two never overlap.
 */
#define	UWIFI_BRIDGE_CB_OFFSET \
	(sizeof(struct ieee80211_tx_info) + LKPI_TXLAT_SLOT_SIZE)

static inline struct uwifi_bridge_cb *
uwifi_bridge_cb(struct sk_buff *skb)
{
	return ((struct uwifi_bridge_cb *)(void *)
	    ((char *)skb->cb + UWIFI_BRIDGE_CB_OFFSET));
}

_Static_assert(UWIFI_BRIDGE_CB_OFFSET +
    sizeof(struct uwifi_bridge_cb) <= sizeof(((struct sk_buff *)0)->cb),
    "uwifi bridge cookie must fit in skb->cb");

/*
 * One userspace station record per associated client.  The kernel's net80211
 * node table is the authority; this table only mirrors what the userspace
 * driver needs (mac-id, rate adaptation table, per-peer queues), so it is
 * sized for the single-client bench and for a small hotspot, not for a large
 * deployment (the chip has RTW_MAX_MAC_ID_NUM mac ids, 32 in the imported
 * driver).
 */
#define	UWIFI_BRIDGE_MAX_STAS	16

struct uwifi_bridge_sta {
	uint8_t			addr[6];
	uint16_t		aid;
	struct ieee80211_sta	*sta;
};

struct uwifi_bridge {
	struct uwifi_genl	*genl;
	struct ieee80211_hw	*hw;
	struct ieee80211_vif	*vif;
	uint8_t			vif_type;	/* NL80211_IFTYPE_* of the vif */
	struct uwifi_bridge_sta	stas[UWIFI_BRIDGE_MAX_STAS];
	struct uwifi_bridge_stats stats;
	int			started;
	int			stop;
	int			debug;
	/*
	 * Diagnostic (UWIFI_BRIDGE_TXTRACE=<n>): print the first n transmit
	 * events with the cookie, frame identity and station pointer.  Unlike
	 * UWIFI_BRIDGE_DEBUG this is finite and only touches TX, so a short
	 * ping can be correlated with the HAL descriptor dump without paying
	 * the per-frame debug cost for the whole run.
	 */
	int			txtrace;
	/*
	 * Whether data frames ask the HAL for a per-frame TX status report.
	 * Always requesting it (the default) is what the product path does;
	 * UWIFI_TX_STATUS_DATA=0 turns it off for data frames only, for the
	 * throughput A/B of that per-frame firmware report (management frames
	 * keep it: the completion-reaper attribution showed the reaper depends
	 * on the report path there).
	 */
	int			use_txq;	/* 0 = hand every frame to .tx directly */
	/*
	 * Whether data frames take the queue route (1) or the driver's own
	 * transmit entry (0).  The platform default is set where the cost
	 * differs; management frames keep the queue route either way.
	 */
	int			txq_data;
	int			tx_status_data;
	/*
	 * Whether management frames ask for a per-frame TX status report.
	 * Default 1 (the AP round's behaviour); UWIFI_TX_STATUS_MGMT=0 removes
	 * the beacon/mgmt C2H request for the throughput A/B of that path.
	 */
	int			tx_status_mgmt;
	/*
	 * The access point's state as the platform reports it: the vif's real
	 * configuration arrives as an APCFG event (net80211 reaching RUN and
	 * every later WME change), so start_ap/conf_tx/bss_info_changed are
	 * dispatched from the authenticator's own values instead of from a
	 * hard-coded replay.  ap_started latches start_ap; have_beacon latches
	 * the first beacon template, so BSS_CHANGED_BEACON is only ever
	 * dispatched with a template the shim can actually return.
	 */
	int			ap_started;
	int			have_beacon;
	/*
	 * Monitor role (UWIFI_VIF_MONITOR from the kernel): a receive-filter
	 * state on the station anchor vif, not a driver interface.  mon_freq is
	 * the channel the kernel asked for, mon_enabled latches the HAL filter
	 * so a repeated START/channel event does not replay it needlessly.
	 */
	int			monitor;
	int			mon_enabled;
	uint32_t		mon_freq;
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

static uint8_t
map_iftype(uint8_t vif_type)
{
	switch (vif_type) {
	case UWIFI_VIF_IBSS:
		return (NL80211_IFTYPE_ADHOC);
	case UWIFI_VIF_STA:
		return (NL80211_IFTYPE_STATION);
	case UWIFI_VIF_HOSTAP:
		return (NL80211_IFTYPE_AP);
	case UWIFI_VIF_MONITOR:
		return (NL80211_IFTYPE_MONITOR);
	case UWIFI_VIF_MBSS:
		return (NL80211_IFTYPE_MESH_POINT);
	default:
		return (NL80211_IFTYPE_STATION);
	}
}

/*
 * The userspace station table.  Keyed by MAC (addr1 of the frames the kernel
 * hands down); a broadcast or multicast destination finds no entry and the
 * transmit path falls back to a per-vif frame, which is what the driver
 * expects for group-addressed traffic.
 */
static struct uwifi_bridge_sta *
bridge_sta_find(const uint8_t *addr)
{
	unsigned int i;

	if (addr == NULL)
		return (NULL);
	for (i = 0; i < UWIFI_BRIDGE_MAX_STAS; i++) {
		if (g_bridge.stas[i].sta != NULL &&
		    memcmp(g_bridge.stas[i].addr, addr, 6) == 0)
			return (&g_bridge.stas[i]);
	}
	return (NULL);
}

static struct uwifi_bridge_sta *
bridge_sta_slot(const uint8_t *addr)
{
	struct uwifi_bridge_sta *st;
	unsigned int i;

	/* re-association of the same client reuses its record */
	st = bridge_sta_find(addr);
	if (st != NULL)
		return (st);
	for (i = 0; i < UWIFI_BRIDGE_MAX_STAS; i++) {
		if (g_bridge.stas[i].sta == NULL)
			return (&g_bridge.stas[i]);
	}
	return (NULL);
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
	if (g_bridge.monitor)
		stat_inc(&g_bridge.stats.mon_rx);
	/*
	 * Per-class receive counters: the AP-side station table shows whether a
	 * client got through, but not whether its AUTH/ASSOC frames arrived at
	 * all.  The software monitor on the Pi drops frames, so the daemon is
	 * the authoritative receiver for these.
	 */
	if (skb->len >= 24 && g_bridge.vif != NULL &&
	    (skb->data[4] & 0x01) == 0 &&
	    memcmp(skb->data + 4, g_bridge.vif->addr, 6) == 0) {
		stat_inc(&g_bridge.stats.rx_uni_ap);
		if ((skb->data[0] & 0x0c) == 0x00)
			stat_inc(&g_bridge.stats.rx_uni_mgmt);
	}
	if (skb->len >= 24) {
		uint8_t fc0 = skb->data[0];

		switch (fc0 & 0x0c) {
		case 0x00:			/* management */
			switch (fc0 & 0xf0) {
			case 0xb0:
				stat_inc(&g_bridge.stats.rx_mgmt_auth);
				break;
			case 0x00:
			case 0x20:
				stat_inc(&g_bridge.stats.rx_mgmt_assoc);
				break;
			case 0x40:
				stat_inc(&g_bridge.stats.rx_mgmt_probe);
				break;
			default:
				stat_inc(&g_bridge.stats.rx_mgmt_other);
				break;
			}
			break;
		case 0x08:			/* data */
			stat_inc(&g_bridge.stats.rx_data);
			break;
		default:
			stat_inc(&g_bridge.stats.rx_mgmt_other);
			break;
		}
	} else {
		stat_inc(&g_bridge.stats.rx_short);
	}
	if (g_bridge.debug)
		fprintf(stderr, "bridge: RX len=%u fc0=0x%02x freq=%u signal=%d\n",
		    skb->len, skb->len >= 1 ? skb->data[0] : 0,
		    rs->freq, rs->signal);
	uwifi_genl_rx(g_bridge.genl, skb->data, skb->len, (int8_t)rs->signal,
	    rs->freq);
}

static void
bridge_tx_complete(struct ieee80211_hw *hw, struct sk_buff *skb)
{
	struct uwifi_bridge_cb *cb;
	uint64_t cookie = 0;

	(void)hw;
	if (g_bridge.genl == NULL || skb == NULL)
		return;
	lkpi_txlat_finish(skb);
	cb = uwifi_bridge_cb(skb);
	if (cb->magic == UWIFI_BRIDGE_CB_MAGIC) {
		cookie = cb->cookie;
		cb->magic = 0;
		cb->cookie = 0;
	} else {
		stat_inc(&g_bridge.stats.txdone_miss);
		if (g_bridge.debug)
			fprintf(stderr,
			    "bridge: TXDONE-MISS (no cookie for skb)\n");
	}
	stat_inc(&g_bridge.stats.txdone);
	uwifi_genl_tx_done(g_bridge.genl, cookie, 1, 0);
}

static const struct lkpi80211_bridge_ops uwifi_bridge_ops = {
	.attach = bridge_attach,
	.detach = bridge_detach,
	.rx = bridge_rx,
	.tx_complete = bridge_tx_complete,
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

/*
 * net80211 carries the rate as ni_txrate.dot11rate: the low 7 bits are the
 * rate in 500 kbit/s units.  The HAL rate table's first 12 entries are the
 * legacy CCK/OFDM rates in kbit/s, in the same order as the net80211 codes.
 */
static uint8_t
rate_idx_from_dot11(uint16_t dot11rate)
{
	static const uint16_t legacy[12] = {
		1000, 2000, 5500, 11000,
		6000, 9000, 12000, 18000, 24000, 36000, 48000, 54000
	};
	uint16_t kbps = (uint16_t)((dot11rate & 0x7f) * 500);
	int i;

	for (i = 0; i < (int)(sizeof(legacy) / sizeof(legacy[0])); i++)
		if (legacy[i] == kbps)
			return ((uint8_t)i);
	return (0);
}

static void
bridge_tx(struct uwifi_genl_event *ev)
{
	struct uwifi_bridge_sta *st = NULL;
	struct sk_buff *skb;
	struct ieee80211_tx_info *info;
	const uint8_t *frame;
	uint8_t fc0;
	bool is_data;
	int ccmp_keyid = -1;
	uint64_t ccmp_pn = 0;

	if (ev->frame == NULL || ev->frame_len < 24) {
		stat_inc(&g_bridge.stats.tx_bad);
		return;
	}
	frame = ev->frame;
	fc0 = frame[0];
	is_data = ((fc0 & 0x0c) == 0x08);
	stat_inc(&g_bridge.stats.tx_ev);
	/*
	 * Access point: the userspace driver needs the per-peer station (mac id,
	 * rate-adaptation table, queues) for unicast traffic.  In station mode
	 * the table holds the AP itself, so the same lookup works there.  Group
	 * addresses have no peer and use the per-vif default.
	 */
	if ((frame[4] & 0x01) == 0)
		st = bridge_sta_find(frame + 4);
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
	} else if (is_data) {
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
	info->control.rates[0].idx = rate_idx_from_dot11(ev->rate);
	info->control.rates[0].count = 1;
	if (g_bridge.tx_status_data ||
	    ((ev->flags & UWIFI_TX_F_MGMT) != 0 && g_bridge.tx_status_mgmt))
		info->flags = IEEE80211_TX_CTL_REQ_TX_STATUS;
	/*
	 * The platform's per-frame aggregation truth.  net80211 sets
	 * M_AMPDU_MPDU on a frame once the session is RUNNING
	 * (ieee80211_output.c); the kernel turns that into UWIFI_TX_F_AMPDU and
	 * this is where mac80211's IEEE80211_TX_CTL_AMPDU is set, which is the
	 * only input rtw88's descriptor AGG_EN is built from
	 * (rtw_tx_data_pkt_info_update).  Before version 4 the flag did not
	 * cross the tunnel at all, so every AP data frame went out with AGG_EN
	 * clear no matter what net80211 decided.
	 */
	if ((ev->flags & UWIFI_TX_F_AMPDU) != 0) {
		info->flags |= IEEE80211_TX_CTL_AMPDU;
		stat_inc(&g_bridge.stats.ampdu_tx);
	}
	/*
	 * The QoS traffic id the kernel read off the 802.11 header.  The shim's
	 * txq selection reads skb->priority (mac80211's own contract:
	 * ieee80211_select_queue() writes it), and a freshly allocated skb
	 * carries 0 - which is AC_VO, so every frame used to land on the voice
	 * queue and a VO queue must not arm aggregation.
	 */
	skb->priority = ev->tid;
	if (g_bridge.txtrace > 0) {
		g_bridge.txtrace--;
		fprintf(stderr,
		    "bridge-tx: skb=%p cookie=%llu len=%u fc=0x%02x%02x "
		    "addr1=%02x:%02x:%02x:%02x:%02x:%02x tid=%u sta=%p\n",
		    (void *)skb, (unsigned long long)ev->cookie,
		    (unsigned)ev->frame_len, frame[1], frame[0],
		    frame[4], frame[5], frame[6], frame[7], frame[8], frame[9],
		    (unsigned)ev->tid, (void *)(st != NULL ? st->sta : NULL));
	}
	uwifi_bridge_cb(skb)->cookie = ev->cookie;
	uwifi_bridge_cb(skb)->magic = UWIFI_BRIDGE_CB_MAGIC;
	lkpi_txlat_mark(skb, LKPI_TXLAT_REQUEST);	if (g_bridge.debug) {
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
		    (void *)(st != NULL ? st->sta : NULL), (void *)g_bridge.vif,
		    (void *)info->control.hw_key,
		    (unsigned)(skb->data[0] & 0x0c),
		    (unsigned)skb->data[0], (unsigned)skb->data[1],
		    ccmp_keyid, (unsigned long long)ccmp_pn);
	}
	stat_inc(&g_bridge.stats.tx_to_driver);
	/*
	 * Every frame - data and management - takes the interface's own
	 * selection (net/mac80211/tx.c:ieee80211_get_txq()): it puts data
	 * frames on the station's per-TID queue and wakes the driver's
	 * wake_tx_queue, and it falls back to the driver's .tx for the
	 * management frames that have no queue.  Calling the driver's .tx
	 * directly - the pre-version-4 shape - kept the whole txq engine, the
	 * per-TID AMPDU state and rtw88's rtw_txq_check_agg() dead on this
	 * platform, while the same code ran on the Linux role.
	 */
	if (g_bridge.use_txq && (g_bridge.txq_data || !is_data))
		lkpi80211_tx(g_bridge.hw, g_bridge.vif,
		    st != NULL ? st->sta : NULL, skb);
	else
		lkpi80211_drv_tx(g_bridge.hw, g_bridge.vif,
		    st != NULL ? st->sta : NULL, skb);
}

static void
bridge_bss(struct uwifi_genl_event *ev)
{
	struct ieee80211_vif *vif = g_bridge.vif;
	struct ieee80211_bss_conf *bss;
	uint64_t changed = 0;

	/*
	 * A monitor vap has no BSS to program: its transition is the receive
	 * filter in bridge_monitor_apply().  The kernel suppresses its own BSS
	 * events for monitor vaps; this guard covers the anchor vif the bridge
	 * created for the driver.
	 */
	if (g_bridge.monitor)
		return;
	if (vif == NULL)
		return;
	bss = &vif->bss_conf;
	if (memcmp(bss->addr, ev->bssid, 6) != 0) {
		memcpy(bss->addr, ev->bssid, 6);
		bss->bssid = bss->addr;
		changed |= BSS_CHANGED_BSSID;
	}
	/*
	 * Association semantics belong to the station role.  An access point is
	 * always "associated" to itself; telling the driver BSS_CHANGED_ASSOC
	 * for an AP vif would make rtw88 download a reserved-page beacon it
	 * does not have (the beacons are built by net80211 and sent through the
	 * tunnel here), so the AP only gets the BSSID.
	 */
	if (g_bridge.vif_type == NL80211_IFTYPE_STATION) {
		vif->cfg.assoc = (ev->state == 5 /* IEEE80211_S_RUN */);
		if (ev->aid != 0)
			vif->cfg.aid = ev->aid;
		changed |= BSS_CHANGED_ASSOC;
	}
	if (changed != 0)
		lkpi80211_drv_bss_changed(g_bridge.hw, vif, changed);
}

/*
 * The tunnel carries the interface's frequency and nothing else, so the band
 * and the channel number are derived here.  Both bands the radio supports are
 * mapped; a frequency outside them is not guessed at, because programming the
 * wrong band would move the radio somewhere the kernel is not and lose the
 * join - dropping the switch is the smaller failure.
 */
static int
bridge_freq_band_chan(uint32_t freq, uint8_t *hw_value, uint8_t *band)
{
	if (freq == 2484) {
		*hw_value = 14;
		*band = NL80211_BAND_2GHZ;
		return (0);
	}
	if (freq >= 2412 && freq <= 2472) {
		*hw_value = (uint8_t)((freq - 2407) / 5);
		*band = NL80211_BAND_2GHZ;
		return (0);
	}
	if (freq >= 5180 && freq <= 5900) {
		*hw_value = (uint8_t)((freq - 5000) / 5);
		*band = NL80211_BAND_5GHZ;
		return (0);
	}
	return (-1);
}

/*
 * The monitor receive state.  The kernel's net80211 monitor vap is what the
 * capture tool attaches to and what copies the radiotap header; the driver
 * only has to pin the radio and open the chip's receive filter to addresses
 * other than this station's.  Both steps must follow ops->start (the driver's
 * start path rewrites the receive control register); the bridge re-applies
 * them after every start, so a stop/start cycle cannot silently drop the
 * filter.
 */
static void
bridge_monitor_apply(void)
{
	uint8_t ch = 0;
	uint8_t band = NL80211_BAND_2GHZ;

	if (g_bridge.vif == NULL || !g_bridge.started)
		return;
	if (g_bridge.mon_freq != 0 &&
	    bridge_freq_band_chan(g_bridge.mon_freq, &ch, &band) == 0)
		lkpi80211_drv_config_channel(g_bridge.hw, g_bridge.mon_freq,
		    ch, band, NL80211_CHAN_WIDTH_20, g_bridge.mon_freq);
	if (g_bridge.mon_enabled)
		return;
	if (lkpi80211_drv_set_monitor(g_bridge.hw, true) != 0) {
		fprintf(stderr, "bridge: monitor receive filter failed\n");
		return;
	}
	g_bridge.mon_enabled = 1;
	stat_inc(&g_bridge.stats.mon_on);
	fprintf(stderr, "bridge: monitor on freq=%u\n", g_bridge.mon_freq);
}

static void
bridge_monitor_off(void)
{
	if (!g_bridge.mon_enabled)
		return;
	g_bridge.mon_enabled = 0;
	(void)lkpi80211_drv_set_monitor(g_bridge.hw, false);
	stat_inc(&g_bridge.stats.mon_off);
	fprintf(stderr, "bridge: monitor off\n");
}

/*
 * The driver-initiated session start.  Returns 0 (accepted): the negotiation
 * itself runs in the kernel's net80211 and its outcome arrives as an event, so
 * this call is a request, not the state transition.  A refusal here would set
 * rtw88's permanent RTW_TXQ_BLOCK_BA bit, which is the wrong answer for a
 * request that the platform may yet be able to serve.
 */
static int
bridge_ba_start_cb(struct ieee80211_sta *sta, u16 tid, u16 timeout)
{
	(void)timeout;
	if (g_bridge.genl == NULL || sta == NULL || tid >= 16)
		return (-EINVAL);
	return (uwifi_genl_ba_start(g_bridge.genl, sta->addr, (uint8_t)tid));
}

/*
 * The driver's "the session is stopped" acknowledgement
 * (ieee80211_stop_tx_ba_cb_irqsafe).  The platform already stopped the
 * session - BA_STOP came from it - so there is nothing to send back.
 */
static void
bridge_ba_stop_cb(const u8 *ra, u16 tid)
{
	(void)ra;
	(void)tid;
	stat_inc(&g_bridge.stats.ba_stop_cb);
}

/*
 * A block-ack transition from the platform: the point at which mac80211 calls
 * drv_ampdu_action().  The driver-side mirror is updated here (rtw88 sets or
 * clears RTW_TXQ_AMPDU), which is what makes rtw_txq_check_agg() mark frames
 * for aggregation - and what the data path lacked while it bypassed the txq.
 */
static void
bridge_ba(struct uwifi_genl_event *ev)
{
	struct uwifi_bridge_sta *st;
	struct ieee80211_ampdu_params params;

	st = bridge_sta_find(ev->mac);
	if (st == NULL || st->sta == NULL) {
		stat_inc(&g_bridge.stats.ba_no_sta);
		return;
	}
	memset(&params, 0, sizeof(params));
	params.sta = st->sta;
	params.tid = ev->tid;
	params.buf_size = ev->ba_bufsiz;
	switch (ev->ba_op) {
	case UWIFI_BA_OP_START:
		stat_inc(&g_bridge.stats.ba_start);
		params.action = IEEE80211_AMPDU_TX_START;
		break;
	case UWIFI_BA_OP_OPERATIONAL:
		stat_inc(&g_bridge.stats.ba_operational);
		params.action = IEEE80211_AMPDU_TX_OPERATIONAL;
		break;
	case UWIFI_BA_OP_NAK:
		/* rtw88 has no driver action for a refusal; net80211's own
		 * backoff (txa_attempts/txa_nextrequest) owns the retry. */
		stat_inc(&g_bridge.stats.ba_nak);
		return;
	case UWIFI_BA_OP_STOP:
		stat_inc(&g_bridge.stats.ba_stop);
		params.action = IEEE80211_AMPDU_TX_STOP_CONT;
		break;
	case UWIFI_BA_OP_RX_START:
		stat_inc(&g_bridge.stats.ba_rx_start);
		params.action = IEEE80211_AMPDU_RX_START;
		break;
	case UWIFI_BA_OP_RX_STOP:
		stat_inc(&g_bridge.stats.ba_rx_stop);
		params.action = IEEE80211_AMPDU_RX_STOP;
		break;
	default:
		stat_inc(&g_bridge.stats.ba_unknown);
		return;
	}
	(void)lkpi80211_drv_ampdu_action(g_bridge.hw, g_bridge.vif, &params);
}

/*
 * The access point's real configuration (version 4).  Until this event
 * existed, the bridge replayed hard-coded WMM/DTIM/interval values from a test
 * knob; now start_ap/conf_tx/bss_info_changed are driven by what the
 * authenticator configured, which is mac80211's AP-start sequence.
 */
static void
bridge_apcfg(struct uwifi_genl_event *ev)
{
	struct ieee80211_vif *vif = g_bridge.vif;
	struct ieee80211_bss_conf *conf;
	uint64_t changed = 0;
	unsigned int ac;
	int rc;

	stat_inc(&g_bridge.stats.apcfg);
	if (vif == NULL)
		return;
	conf = &vif->bss_conf;
	if (memcmp(conf->addr, ev->bssid, 6) != 0) {
		memcpy(conf->addr, ev->bssid, 6);
		conf->bssid = conf->addr;
		changed |= BSS_CHANGED_BSSID;
	}
	/*
	 * The SSID the AP advertises.  mac80211 keeps an AP's SSID in its link
	 * configuration; this substitute carries it on the interface's own cfg
	 * record (the same field the station role's connect path fills), and no
	 * driver op rtw88 has reads it - the beacon the air carries is the
	 * platform's, not built here.  Kept for contract completeness.
	 */
	if (ev->ssid_len != 0 && (vif->cfg.ssid_len != ev->ssid_len ||
	    memcmp(vif->cfg.ssid, ev->ssid, ev->ssid_len) != 0)) {
		memcpy(vif->cfg.ssid, ev->ssid, ev->ssid_len);
		vif->cfg.ssid_len = ev->ssid_len;
	}
	if (ev->intval != 0 && conf->beacon_int != ev->intval) {
		conf->beacon_int = ev->intval;
		changed |= BSS_CHANGED_BEACON_INT;
	}
	if (ev->dtim != 0)
		conf->dtim_period = ev->dtim;
	conf->enable_beacon = true;
	changed |= BSS_CHANGED_BEACON_ENABLED;
	/*
	 * BSS_CHANGED_BEACON makes the driver download its reserved page, and
	 * that path asks the substitute for the beacon.  Dispatch it only once
	 * a template exists: net80211 emits APCFG when the AP reaches RUN and
	 * builds the first beacon right after, so the BEACON event carries this
	 * change and the driver never asks for a template that is not there.
	 */
	if (g_bridge.have_beacon)
		changed |= BSS_CHANGED_BEACON;
	lkpi80211_drv_bss_changed(g_bridge.hw, vif, changed);
	for (ac = 0; ac < 4; ac++) {
		struct ieee80211_tx_queue_params params;

		memset(&params, 0, sizeof(params));
		params.txop = ev->edca[ac].txop;
		params.cw_min = ev->edca[ac].cw_min;
		params.cw_max = ev->edca[ac].cw_max;
		params.aifs = ev->edca[ac].aifs;
		(void)lkpi80211_drv_conf_tx(g_bridge.hw, vif, (u16)ac,
		    &params);
	}
	if (g_bridge.vif_type == NL80211_IFTYPE_AP && !g_bridge.ap_started) {
		rc = lkpi80211_drv_start_ap(g_bridge.hw, vif);
		fprintf(stderr, "bridge: start_ap rc=%d ssid_len=%u intval=%u "
		    "dtim=%u\n", rc, (unsigned)ev->ssid_len,
		    (unsigned)ev->intval, (unsigned)ev->dtim);
		if (rc == 0)
			g_bridge.ap_started = 1;
	}
}

static void
bridge_ap_stop(void)
{
	struct ieee80211_vif *vif = g_bridge.vif;

	stat_inc(&g_bridge.stats.ap_stop);
	if (vif == NULL)
		return;
	if (g_bridge.ap_started) {
		lkpi80211_drv_stop_ap(g_bridge.hw, vif);
		g_bridge.ap_started = 0;
	}
	vif->bss_conf.enable_beacon = false;
	lkpi80211_drv_bss_changed(g_bridge.hw, vif,
	    BSS_CHANGED_BEACON_ENABLED);
	g_bridge.have_beacon = 0;
}

/*
 * The beacon template the platform built.  The substitute keeps it and hands
 * it back through ieee80211_beacon_get_tim(), so the driver's reserved-page
 * path downloads exactly the frame the air carries (net80211 owns the beacon;
 * re-building the IEs here would be a second source of truth).
 */
static void
bridge_beacon(struct uwifi_genl_event *ev)
{
	struct ieee80211_vif *vif = g_bridge.vif;
	uint64_t changed;

	stat_inc(&g_bridge.stats.beacon_tpl);
	if (vif == NULL || ev->frame == NULL || ev->frame_len < 24)
		return;
	lkpi80211_beacon_set(g_bridge.hw, vif, ev->frame, ev->frame_len,
	    ev->tim_offset);
	changed = BSS_CHANGED_BEACON;
	if (!g_bridge.have_beacon)
		changed |= BSS_CHANGED_BEACON_ENABLED;
	g_bridge.have_beacon = 1;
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
		uint8_t band = NL80211_BAND_2GHZ;

		stat_inc(&g_bridge.stats.set_channel);
		if (g_bridge.debug)
			fprintf(stderr, "bridge: CHAN freq=%u\n", ev->freq);
		if (bridge_freq_band_chan(ev->freq, &ch, &band) != 0) {
			stat_inc(&g_bridge.stats.set_chan_bad);
			break;
		}
		if (g_bridge.monitor) {
			/* bridge_monitor_apply() programs the channel itself */
			g_bridge.mon_freq = ev->freq;
			bridge_monitor_apply();
			break;
		}
		lkpi80211_drv_config_channel(g_bridge.hw, ev->freq, ch, band,
		    NL80211_CHAN_WIDTH_20, ev->freq);
		break;
	}
	case UWIFI_EVT_SCAN_END:
		stat_inc(&g_bridge.stats.scan_end);
		lkpi80211_drv_scan_complete(g_bridge.hw);
		break;
	case UWIFI_EVT_VIF_ADD:
		stat_inc(&g_bridge.stats.vif_add);
		if (g_bridge.debug)
			fprintf(stderr, "bridge: VIF_ADD type=%u\n",
			    ev->vif_type);
		if (ev->vif_type == UWIFI_VIF_MONITOR) {
			/*
			 * A monitor is a receive state, not a driver interface:
			 * the imported driver has no monitor vif type and must
			 * not be taught one.  The station anchor is the port the
			 * receive filter sits on; the kernel's net80211 monitor
			 * vap is the one that copies the radiotap header and
			 * hands frames to the capture tool.
			 */
			g_bridge.monitor = 1;
			if (g_bridge.vif == NULL) {
				g_bridge.vif_type = NL80211_IFTYPE_STATION;
				g_bridge.vif = lkpi80211_drv_vif_add(g_bridge.hw,
				    g_bridge.vif_type, ev->mac);
			}
			if (g_bridge.vif == NULL) {
				fprintf(stderr,
				    "bridge: monitor anchor vif failed\n");
				break;
			}
			if (g_bridge.started)
				bridge_monitor_apply();
			break;
		}
		g_bridge.vif_type = map_iftype(ev->vif_type);
		g_bridge.vif = lkpi80211_drv_vif_add(g_bridge.hw,
		    g_bridge.vif_type, ev->mac);
		break;
	case UWIFI_EVT_VIF_REMOVE:
		if (g_bridge.monitor) {
			if (g_bridge.started)
				bridge_monitor_off();
			g_bridge.monitor = 0;
			g_bridge.mon_freq = 0;
		}
		if (g_bridge.vif != NULL) {
			lkpi80211_drv_vif_remove(g_bridge.hw, g_bridge.vif);
			g_bridge.vif = NULL;
		}
		break;
	case UWIFI_EVT_START:
		stat_inc(&g_bridge.stats.start);
		if (g_bridge.debug)
			fprintf(stderr, "bridge: START\n");
		if (!g_bridge.started) {
			if (lkpi80211_drv_start(g_bridge.hw) == 0) {
				g_bridge.started = 1;
				if (g_bridge.monitor)
					bridge_monitor_apply();
			}
		}
		break;
	case UWIFI_EVT_STOP:
		if (g_bridge.started) {
			/*
			 * The chip is about to be powered down; the filter
			 * state in the chip does not survive it and the next
			 * START replays it, so only the latch is cleared here.
			 */
			if (g_bridge.mon_enabled) {
				g_bridge.mon_enabled = 0;
				stat_inc(&g_bridge.stats.mon_off);
			}
			/*
			 * The platform stops the AP through its own state
			 * machine (AP_STOP arrives from uwifi_newstate), so
			 * the radio going down only clears the latch here; a
			 * duplicate stop_ap would run the driver's teardown
			 * twice.
			 */
			g_bridge.ap_started = 0;
			g_bridge.have_beacon = 0;
			lkpi80211_drv_stop(g_bridge.hw, false);
			g_bridge.started = 0;
		}
		break;
	case UWIFI_EVT_BSS:
		stat_inc(&g_bridge.stats.bss);
		bridge_bss(ev);
		break;
	case UWIFI_EVT_STA_ADD: {
		/*
		 * The kernel net80211 node owns the negotiated rate set and HT
		 * capabilities; hand them to the station record before the
		 * association step, exactly where mac80211 would have them.
		 * Without this the driver's firmware rate-adaptation table is
		 * built from an empty station and data frames fall back to the
		 * basic rate.
		 */
		struct lkpi80211_sta_caps caps;

		struct uwifi_bridge_sta *st;

		stat_inc(&g_bridge.stats.sta_add);
		if (g_bridge.vif == NULL)
			break;
		st = bridge_sta_slot(ev->mac);
		if (st == NULL) {
			stat_inc(&g_bridge.stats.sta_table_full);
			break;
		}
		memset(&caps, 0, sizeof(caps));
		caps.supp_rates = ev->sta_rates;
		caps.ht_cap = ev->ht_cap;
		caps.ht_mcs = ev->ht_mcs;
		caps.ampdu_factor = ev->ht_param & 0x3;
		caps.ampdu_density = (ev->ht_param >> 2) & 0x7;
		caps.rx_nss = 1;
		if (g_bridge.debug)
			fprintf(stderr,
			    "bridge: STA_ADD aid=%u rates=0x%x ht_cap=0x%x "
			    "mcs=0x%x param=0x%x\n", ev->aid,
			    (unsigned)ev->sta_rates, (unsigned)ev->ht_cap,
			    (unsigned)ev->ht_mcs, (unsigned)ev->ht_param);
		st->sta = lkpi80211_drv_sta_add(g_bridge.hw, g_bridge.vif,
		    ev->mac, ev->aid);
		if (st->sta != NULL) {
			memcpy(st->addr, ev->mac, 6);
			st->aid = ev->aid;
			lkpi80211_drv_sta_caps(g_bridge.hw, st->sta, &caps);
			lkpi80211_drv_sta_assoc(g_bridge.hw, g_bridge.vif,
			    st->sta, ev->aid);
			lkpi80211_drv_sta_authorized(g_bridge.hw,
			    g_bridge.vif, st->sta);
		}
		break;
	}
	case UWIFI_EVT_BA:
		bridge_ba(ev);
		break;
	case UWIFI_EVT_APCFG:
		bridge_apcfg(ev);
		break;
	case UWIFI_EVT_AP_STOP:
		bridge_ap_stop();
		break;
	case UWIFI_EVT_BEACON:
		bridge_beacon(ev);
		break;
	case UWIFI_EVT_STA_REMOVE: {
		struct uwifi_bridge_sta *st;

		stat_inc(&g_bridge.stats.sta_remove);
		st = bridge_sta_find(ev->mac);
		if (st == NULL) {
			stat_inc(&g_bridge.stats.sta_remove_miss);
			break;
		}
		if (g_bridge.debug)
			fprintf(stderr, "bridge: STA_REMOVE %02x:%02x:%02x:"
			    "%02x:%02x:%02x aid=%u\n", ev->mac[0],
			    ev->mac[1], ev->mac[2], ev->mac[3], ev->mac[4],
			    ev->mac[5], (unsigned)st->aid);
		if (st->sta != NULL && g_bridge.vif != NULL)
			lkpi80211_drv_sta_remove(g_bridge.hw, g_bridge.vif,
			    st->sta);
		memset(st, 0, sizeof(*st));
		break;
	}
	default:
		break;
	}
	return (0);
}

int
uwifi_genl_bridge_register(void)
{
	memset(&g_bridge, 0, sizeof(g_bridge));
	{
		/*
		 * "set but not 1" used to enable the per-frame bridge trace:
		 * the AP-mode arms pass UWIFI_BRIDGE_DEBUG=0 intending it off,
		 * and a set-but-zero variable is not a request for the trace -
		 * the per-frame fprintf costs several times the throughput
		 * (round 20261201-wifi-txpipe measured ~5x).  Parse the value
		 * instead of the presence.
		 */
		const char *dbg = getenv("UWIFI_BRIDGE_DEBUG");

		g_bridge.debug = (dbg != NULL && dbg[0] != '0');
	}
	{
		const char *tt = getenv("UWIFI_BRIDGE_TXTRACE");

		if (tt != NULL)
			g_bridge.txtrace = atoi(tt);
		if (g_bridge.txtrace > 0)
			fprintf(stderr, "bridge: txtrace=%d\n",
			    g_bridge.txtrace);
	}
	/*
	 * Data frames do not ask the firmware for a per-frame transmit status by
	 * default: over USB that status arrives as a separate C2H report whose
	 * arrival pace sets how fast the kernel's in-flight window drains, and
	 * the driver's own completion path already reports the frame as sent
	 * once its bulk transfer completed (the semantics every non-status frame
	 * gets).  Management frames keep asking: the join's completion and the
	 * reaper accounting were brought up on that path.
	 * UWIFI_TX_STATUS_DATA=1 restores the per-frame request for data.
	 */
	g_bridge.use_txq = 1;
	g_bridge.txq_data = UWIFI_TXQ_DATA_DEFAULT;
	g_bridge.tx_status_data = 0;
	g_bridge.tx_status_mgmt = 1;
	{
		const char *v = getenv("UWIFI_BRIDGE_TXQ");
		const char *d = getenv("UWIFI_BRIDGE_TXQ_DATA");

		if (v != NULL && v[0] == '0')
			g_bridge.use_txq = 0;
		if (d != NULL)
			g_bridge.txq_data = (d[0] != '0');
	}
	{
		const char *v = getenv("UWIFI_TX_STATUS_DATA");
		const char *m = getenv("UWIFI_TX_STATUS_MGMT");

		if (v != NULL && v[0] == '1')
			g_bridge.tx_status_data = 1;
		if (m != NULL && m[0] == '0')
			g_bridge.tx_status_mgmt = 0;
	}
	fprintf(stderr, "bridge: protocol=%d txq=%d txq_data=%d "
	    "tx_status_data=%d tx_status_mgmt=%d ampdu=1\n",
	    UWIFI_GENL_VERSION, g_bridge.use_txq, g_bridge.txq_data,
	    g_bridge.tx_status_data, g_bridge.tx_status_mgmt);
	/*
	 * The driver side of the block-ack contract: net80211 owns the ADDBA
	 * state machine, and the driver asks for a session through
	 * ieee80211_start_tx_ba_session().  The kernel's start path is gated on
	 * per-AC traffic (BE: 64 pps) and an AP queue held down by the absence
	 * of aggregation never crosses it, so the request has to come from the
	 * driver - exactly mac80211's driver-initiated start.  The outcome
	 * arrives as a BA event and is dispatched as ampdu_action().
	 */
	lkpi80211_set_ba_cbs(bridge_ba_start_cb, bridge_ba_stop_cb);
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
			/*
			 * Drain the rest of the burst without sleeping: the
			 * kernel drops events when this socket's receive
			 * buffer is full (see the SO_RCVBUF note in the
			 * client).  The budget only bounds one loop iteration;
			 * a run that hits it is counted, not silently lost.
			 */
			while (n < 1024 &&
			    uwifi_genl_recv(g_bridge.genl, &ev, 0) == 1) {
				bridge_handle(&ev);
				n++;
			}
			if (n == 1024) {
				stat_inc(&g_bridge.stats.drain_budget_hit);
				if (g_bridge.debug)
					fprintf(stderr,
					    "bridge: drain budget hit\n");
			}
		} else if (r < 0 && g_bridge.debug) {
			fprintf(stderr, "bridge: recv error %d\n", r);
		}
	}
	return (0);
}

/*
 * The HAL's receive-boundary counters (drivers/rtw88/usb.c).  Printing them
 * next to the bridge counters separates "the chip never delivered the frame"
 * from "the bridge dropped it", which the bridge counters alone cannot.
 */
extern unsigned int uwifi_hal_rx_total;
extern unsigned int uwifi_hal_rx_mgmt;
extern unsigned int uwifi_hal_rx_auth;
extern unsigned int uwifi_hal_rx_assoc;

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
	    "other_mgmt=%llu tx_bad=%llu tx_alloc_fail=%llu "
	    "drain_budget_hit=%llu tx_to_driver=%llu txdone=%llu "
	    "txdone_miss=%llu rx_ev=%llu rx_auth=%llu rx_assoc=%llu "
	    "rx_probe=%llu rx_mgmt_other=%llu rx_data=%llu rx_short=%llu "
	    "rx_uni_ap=%llu rx_uni_mgmt=%llu mon_rx=%llu "
	    "mon_on=%llu mon_off=%llu "
	    "scan_start=%llu scan_end=%llu set_channel=%llu "
	    "set_chan_bad=%llu vif_add=%llu "
	    "start=%llu bss=%llu sta_add=%llu sta_remove=%llu "
	    "sta_table_full=%llu sta_remove_miss=%llu "
	    "ampdu_tx=%llu ba_start=%llu ba_ok=%llu ba_nak=%llu "
	    "ba_stop=%llu ba_rx_start=%llu ba_rx_stop=%llu ba_stop_cb=%llu "
	    "ba_no_sta=%llu ba_unknown=%llu apcfg=%llu ap_stop=%llu "
	    "beacon_tpl=%llu "
	    "hal_rx=%u hal_mgmt=%u hal_auth=%u hal_assoc=%u\n",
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
	    SL(drain_budget_hit), SL(tx_to_driver), SL(txdone),
	    SL(txdone_miss),
	    SL(rx_ev), SL(rx_mgmt_auth), SL(rx_mgmt_assoc), SL(rx_mgmt_probe),
	    SL(rx_mgmt_other), SL(rx_data), SL(rx_short),
	    SL(rx_uni_ap), SL(rx_uni_mgmt), SL(mon_rx),
	    SL(mon_on), SL(mon_off),
	    SL(scan_start), SL(scan_end), SL(set_channel),
	    SL(set_chan_bad), SL(vif_add), SL(start), SL(bss), SL(sta_add),
	    SL(sta_remove), SL(sta_table_full), SL(sta_remove_miss),
	    SL(ampdu_tx), SL(ba_start), SL(ba_operational), SL(ba_nak),
	    SL(ba_stop), SL(ba_rx_start), SL(ba_rx_stop), SL(ba_stop_cb),
	    SL(ba_no_sta), SL(ba_unknown), SL(apcfg), SL(ap_stop),
	    SL(beacon_tpl),
	    uwifi_hal_rx_total, uwifi_hal_rx_mgmt, uwifi_hal_rx_auth,
	    uwifi_hal_rx_assoc);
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
