/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Linux mac80211_hwsim medium for the userspace RTL8821CU HAL.
 *
 * The kernel's mac80211 (through mac80211_hwsim) owns scan, association,
 * WPA2 key handling, DHCP and IP on the wlanX it creates.  This file is the
 * wire between that radio and the chip:
 *
 *   kernel hwsim  --HWSIM_CMD_FRAME-->  tune + HAL TX  -->  chip
 *   chip  --HAL RX-->  HWSIM_CMD_FRAME  -->  kernel hwsim
 *   HAL TX completion  --HWSIM_CMD_TX_INFO_FRAME-->  kernel hwsim
 *
 * It is deliberately small: one radio, one vif, the frame path and the TX
 * status.  Channel tuning follows the frequency the kernel puts on each
 * outgoing frame (the SW-scan and management paths carry it), so scan works
 * without a channel-following thread.
 */
#include <errno.h>
#include <inttypes.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <linux/skbuff.h>
#include <linux/etherdevice.h>
#include <net/mac80211.h>

#include "linuxkpi_80211.h"
#include "lkpi_txlat.h"
#include "skbuff_pool.h"
#include "mac80211_hwsim.h"
#include "genl.h"
#include "medium.h"

#define TX_PENDING_MAX		256
#define TX_STATUS_TIMEOUT_MS	300
#define HWSIM_FRAME_MAX		2400
#define PEER_MAX		4

static int hwsim_debug;

struct tx_pending {
	uint64_t cookie;
	uint32_t flags;
	struct sk_buff *skb;
	struct hwsim_tx_rate rates[IEEE80211_TX_MAX_RATES];
	uint64_t sent_ms;
	bool noack;
};

/* One associated client of the AP role.  The kernel mac80211 owns the real
 * station; this record is what the user-space driver needs to transmit to it
 * (mac_id, rate set, AID) - the same information a hardware driver gets from
 * its association firmware event. */
struct medium_peer {
	uint8_t addr[6];
	struct ieee80211_sta *sta;
	uint16_t aid;
};

struct uwifi_hwsim {
	struct uwifi_genl *genl;
	struct ieee80211_hw *hw;
	struct ieee80211_vif *vif;
	uint8_t mac[6];
	char name[64];
	uint32_t freq;
	bool started;
	bool ap_vif;
	bool peer_sta;
	/* Monitor role: the chip's receive filter is open to all addresses and
	 * the radio is pinned to mon_freq.  The substitute vif stays the station
	 * port (a monitor is a receive state, not a port type). */
	bool monitor;
	uint32_t mon_freq;

	pthread_mutex_t lock;
	struct tx_pending pending[TX_PENDING_MAX];
	size_t n_pending;

	struct medium_peer peers[PEER_MAX];
	size_t n_peers;

	/* The diagnostic counters of the SIGUSR1 line.  They split the frame
	 * path by the question each one answers: what the kernel asked the
	 * radio to send (tx_*), what the medium promised to answer for
	 * (pend_add), what the driver's completion actually returned
	 * (pend_done), and what the sweep had to settle without one
	 * (pend_swept).  A ping that keeps working while pend_swept grows is
	 * "the frames went out but mac80211 was told they failed"; that is a
	 * different bug from a frame the driver refused (purges, read from the
	 * linuxkpi side) and the pair is what the two counters separate. */
	uint64_t tx_total, tx_mgmt, tx_data, tx_beacon, tx_ctrl;
	uint64_t tx_noack, tx_short;
	/* Data-frame length census: the AP's per-frame rate is not what limits
	 * its TCP throughput when the frames themselves arrive small, and the
	 * two causes (rate collapse vs sender segment size) look the same in a
	 * throughput number.  Bytes and four buckets separate them. */
	uint64_t data_bytes, data_lt256, data_lt600, data_lt1200, data_ge1200;
	/* The small data frames, by subtype and unicast/multicast: during the
	 * AP-3 run hundreds of them per second shared the transmit pipeline with
	 * the full-size data frames, and only the subtype says whether they are
	 * TCP ACKs (QoS data 8), power-save nulls (4/12) or broadcast traffic. */
	uint64_t small_uc, small_mc;
	uint64_t small_data, small_null, small_qos_data, small_qos_null,
	    small_other;
	uint64_t pend_added, pend_completed, pend_swept, pend_drop_full;
	size_t pend_max;
	/* The spacing between consecutive data frames: the medium cannot change
	 * how fast the kernel offers frames, so this is the number that tells
	 * "the pipeline is slow, frames arrive in bursts and wait" apart from
	 * "the sender is slow, frames arrive an ACK interval apart".  Log2
	 * millisecond buckets; gap_n counts the intervals. */
	uint64_t gap_n;
	uint64_t gap_bucket[8];
	uint64_t gap_last_ms;
};

static uint64_t
now_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

static uint8_t
freq_to_chan(uint32_t freq)
{
	if (freq >= 2412 && freq <= 2484)
		return (uint8_t)((freq - 2407) / 5);
	if (freq >= 5000 && freq < 5925)
		return (uint8_t)((freq - 5000) / 5);
	if (freq >= 5955 && freq <= 7115)
		return (uint8_t)((freq - 5950) / 5);
	return 0;
}

static uint8_t
freq_band(uint32_t freq)
{
	if (freq < 3000)
		return NL80211_BAND_2GHZ;
	if (freq >= 5955 && freq <= 7115)
		return NL80211_BAND_6GHZ;
	return NL80211_BAND_5GHZ;
}

static int
medium_tune(struct uwifi_hwsim *m, uint32_t freq)
{
	uint8_t chan;

	if (m->hw == NULL || freq == 0 || freq == m->freq)
		return 0;
	chan = freq_to_chan(freq);
	if (chan == 0)
		return -EINVAL;
	if (lkpi80211_drv_config_channel(m->hw, freq, chan, freq_band(freq),
	    NL80211_CHAN_WIDTH_20, 0) != 0)
		return -EIO;
	m->freq = freq;
	return 0;
}

/* Tell mac80211_hwsim what happened to a frame the radio sent. */
static void
medium_tx_info(struct uwifi_hwsim *m, const struct tx_pending *p, bool acked)
{
	struct uwifi_genl_msg *msg;
	struct hwsim_tx_rate rates[IEEE80211_TX_MAX_RATES];
	unsigned int i;

	msg = malloc(sizeof(*msg));
	if (msg == NULL)
		return;
	memcpy(rates, p->rates, sizeof(rates));
	if (acked) {
		if (rates[0].count == 0)
			rates[0].count = 1;
		for (i = 1; i < IEEE80211_TX_MAX_RATES; i++)
			rates[i].idx = -1;
	}

	uwifi_genl_msg_init(m->genl, msg, HWSIM_CMD_TX_INFO_FRAME, 0);
	uwifi_genl_put(msg, HWSIM_ATTR_ADDR_TRANSMITTER, m->mac, 6);
	uwifi_genl_put_u32(msg, HWSIM_ATTR_FLAGS,
	    p->flags | (acked ? HWSIM_TX_STAT_ACK : 0));
	uwifi_genl_put_u32(msg, HWSIM_ATTR_SIGNAL, (uint32_t)-50);
	uwifi_genl_put(msg, HWSIM_ATTR_TX_INFO, rates, sizeof(rates));
	uwifi_genl_put_u64(msg, HWSIM_ATTR_COOKIE, p->cookie);
	uwifi_genl_send(m->genl, msg);
	free(msg);
}

/* Bucket the arrival spacing of data frames (log2 milliseconds). */
static void
medium_count_gap(struct uwifi_hwsim *m, uint64_t now)
{
	uint64_t d;
	unsigned int idx = 0;

	if (m->gap_last_ms != 0) {
		d = now - m->gap_last_ms;
		while (d > 1u && idx < 7u) {
			d >>= 1;
			idx++;
		}
		m->gap_n++;
		m->gap_bucket[idx]++;
	}
	m->gap_last_ms = now;
}

/* Count a frame on its way to the driver, by what it is.  Beacons are the
 * AP's own 10 Hz traffic and never carry a completion the medium waits for;
 * mixing them into the unicast numbers would let a perfectly served beacon
 * stream hide a missing data-frame completion. */
static void
medium_count_tx(struct uwifi_hwsim *m, const uint8_t *data, size_t len)
{
	uint16_t fc;
	unsigned int type, subtype;

	m->tx_total++;
	if (len < 2) {
		m->tx_short++;
		return;
	}
	fc = (uint16_t)(data[0] | (uint16_t)data[1] << 8);
	type = (fc >> 2) & 0x3u;
	subtype = (fc >> 4) & 0xfu;
	switch (type) {
	case 0:			/* management; beacon is subtype 8 */
		if (subtype == 8)
			m->tx_beacon++;
		else
			m->tx_mgmt++;
		break;
	case 1:
		m->tx_ctrl++;
		break;
	case 2:
		m->tx_data++;
		m->data_bytes += len;
		medium_count_gap(m, now_ms());
		if (len < 256) {
			m->data_lt256++;
			if (subtype == 4)
				m->small_null++;
			else if (subtype == 8)
				m->small_qos_data++;
			else if (subtype == 12)
				m->small_qos_null++;
			else if (subtype == 0)
				m->small_data++;
			else
				m->small_other++;
			if (data[4] & 1)
				m->small_mc++;
			else
				m->small_uc++;
		} else if (len < 600)
			m->data_lt600++;
		else if (len < 1200)
			m->data_lt1200++;
		else
			m->data_ge1200++;
		break;
	default:
		break;
	}
}

static int
medium_peer_find(struct uwifi_hwsim *m, const uint8_t addr[6])
{
	size_t i;

	for (i = 0; i < m->n_peers; i++)
		if (memcmp(m->peers[i].addr, addr, 6) == 0)
			return (int)i;
	return -1;
}

/* The association response's fixed AID field: 24-byte header, capability (2),
 * status (2), AID (2), bits 0-13. */
static uint16_t
medium_assoc_aid(const uint8_t *data, size_t len)
{
	if (len < 30)
		return 0;
	return (uint16_t)((data[28] | (uint16_t)data[29] << 8) & 0x3fff);
}

/*
 * The AP client's station record.  In the station role the peer is the AP and
 * the kernel's own state is enough; in the AP role every client is a peer the
 * user-space driver has to know, or rtw88's data path takes its "no station"
 * branch and transmits at the fixed fallback rate (tx.c, rtw_tx_data_pkt_info:
 * `if (!sta) goto out` with rate = DESC_RATE6M).  The gate has one client, an
 * HT 1SS station, so the capability set below is the one the FreeBSD bridge
 * uploads for the same class of peer; parsing the ASSOC request IEs for an
 * unknown client is recorded as future work, not done here.
 */
static struct ieee80211_sta *
medium_peer_ensure(struct uwifi_hwsim *m, const uint8_t addr[6], uint16_t aid)
{
	struct lkpi80211_sta_caps caps;
	struct medium_peer *peer;
	struct ieee80211_sta *sta;
	int idx;

	if (!m->peer_sta || m->hw == NULL || m->vif == NULL)
		return NULL;
	if (memcmp(m->mac, addr, 6) == 0)
		return NULL;
	idx = medium_peer_find(m, addr);
	if (idx >= 0)
		return m->peers[idx].sta;
	if (m->n_peers >= PEER_MAX)
		return NULL;
	peer = &m->peers[m->n_peers];
	memset(peer, 0, sizeof(*peer));
	memcpy(peer->addr, addr, 6);
	peer->aid = aid != 0 ? aid : 1;
	sta = lkpi80211_drv_sta_add(m->hw, m->vif, addr, peer->aid);
	if (sta == NULL) {
		fprintf(stderr, "hwsim: peer station add failed for "
		    "%02x:%02x:%02x:%02x:%02x:%02x\n",
		    addr[0], addr[1], addr[2], addr[3], addr[4], addr[5]);
		return NULL;
	}
	peer->sta = sta;
	memset(&caps, 0, sizeof(caps));
	caps.supp_rates = 0xfff;	/* 1..54 Mbit/s in 2.4 GHz band order */
	caps.ht_cap = 0x2c;		/* LDPC, SGI-20: the negotiated 8812AU set */
	caps.ht_mcs = 0xff;		/* MCS0..7, one spatial stream */
	caps.ampdu_factor = 1;
	caps.ampdu_density = 0;
	caps.rx_nss = 1;
	(void)lkpi80211_drv_sta_caps(m->hw, sta, &caps);
	(void)lkpi80211_drv_sta_assoc(m->hw, m->vif, sta, peer->aid);
	(void)lkpi80211_drv_sta_authorized(m->hw, m->vif, sta);
	m->n_peers++;
	fprintf(stderr, "hwsim: peer station "
	    "%02x:%02x:%02x:%02x:%02x:%02x aid=%u\n",
	    addr[0], addr[1], addr[2], addr[3], addr[4], addr[5],
	    (unsigned)peer->aid);
	return sta;
}

/* A frame from the kernel radio: tune, hand it to the HAL driver, remember
 * the cookie so the driver's TX completion can answer hwsim. */
static void
medium_frame_from_radio(struct uwifi_hwsim *m,
    const struct uwifi_genl_attr *attrs)
{
	const struct uwifi_genl_attr *f = &attrs[HWSIM_ATTR_FRAME];
	struct hwsim_tx_rate rates[IEEE80211_TX_MAX_RATES];
	struct tx_pending p;
	struct sk_buff *skb;
	struct ieee80211_sta *sta = NULL;
	const uint8_t *data;
	uint32_t freq;
	uint16_t fc;
	size_t i, len;

	if (m->hw == NULL || m->vif == NULL || !m->started)
		return;
	if (attrs[HWSIM_ATTR_ADDR_TRANSMITTER].len != 6 ||
	    memcmp(attrs[HWSIM_ATTR_ADDR_TRANSMITTER].data, m->mac, 6) != 0)
		return;
	if (f->data == NULL || f->len < 24 || f->len > HWSIM_FRAME_MAX)
		return;
	data = f->data;
	len = f->len;
	medium_count_tx(m, data, len);

	freq = uwifi_genl_u32(&attrs[HWSIM_ATTR_FREQ]);
	if (hwsim_debug)
		fprintf(stderr, "hwsim: tx frame len=%zu freq=%u\n", len, freq);
	(void)medium_tune(m, freq);

	memset(&p, 0, sizeof(p));
	p.cookie = uwifi_genl_u64(&attrs[HWSIM_ATTR_COOKIE]);
	p.flags = uwifi_genl_u32(&attrs[HWSIM_ATTR_FLAGS]);
	for (i = 0; i < IEEE80211_TX_MAX_RATES; i++)
		rates[i].idx = -1;
	if (attrs[HWSIM_ATTR_TX_INFO].data != NULL)
		memcpy(rates, attrs[HWSIM_ATTR_TX_INFO].data,
		    attrs[HWSIM_ATTR_TX_INFO].len < sizeof(rates) ?
		    attrs[HWSIM_ATTR_TX_INFO].len : sizeof(rates));
	memcpy(p.rates, rates, sizeof(p.rates));
	fc = data[0] | (uint16_t)data[1] << 8;
	p.noack = (p.flags & HWSIM_TX_CTL_NO_ACK) != 0 || (data[4] & 1);
	p.sent_ms = now_ms();

	/*
	 * AP role: a unicast frame to a client is a frame to a station the
	 * user-space driver must know, or rtw88 falls back to the fixed 6 Mbit/s
	 * data rate.  The record is created on the association response (the
	 * AID lives there) and looked up for everything after it; a data frame
	 * that arrives first creates it with the default AID.
	 */
	if (m->peer_sta && !(data[4] & 1) && memcmp(&data[4], m->mac, 6) != 0) {
		int idx = medium_peer_find(m, &data[4]);

		if (idx >= 0) {
			sta = m->peers[idx].sta;
		} else if (ieee80211_is_assoc_resp((__le16)fc) ||
		    ieee80211_is_reassoc_resp((__le16)fc) ||
		    ieee80211_is_data((__le16)fc)) {
			uint16_t aid = 0;

			if (ieee80211_is_assoc_resp((__le16)fc) ||
			    ieee80211_is_reassoc_resp((__le16)fc))
				aid = medium_assoc_aid(data, len);
			sta = medium_peer_ensure(m, &data[4], aid);
		}
	}

	{
		unsigned int headroom = m->hw->extra_tx_headroom;

		if (headroom < 64)
			headroom = 64;
		skb = dev_alloc_skb((unsigned int)len + headroom);
		if (skb == NULL)
			return;
		skb_reserve(skb, headroom);
		memcpy(skb_put(skb, (unsigned int)len), data, len);
	}

	if (!p.noack) {
		pthread_mutex_lock(&m->lock);
		if (m->n_pending < TX_PENDING_MAX) {
			p.skb = skb;
			m->pending[m->n_pending++] = p;
			m->pend_added++;
			if (m->n_pending > m->pend_max)
				m->pend_max = m->n_pending;
		} else {
			/* The table is a diagnostic window, not flow control:
			 * a full table means the driver's completions stopped
			 * coming back and the sweep is the only release path
			 * left.  Report it now, so the frame does not wait
			 * 300 ms to be named. */
			p.noack = true;
			m->pend_drop_full++;
		}
		pthread_mutex_unlock(&m->lock);
	}
	if (p.noack)
		m->tx_noack++;

	/* Frames the medium is going to answer for also carry the timeline's
	 * first stamp: the point where the kernel's frame reached this process.
	 * The driver's PUSH/SUBMIT/URB_DONE marks and the completion's finish()
	 * then describe the whole per-frame service time (UWIFI_TX_LAT=1). */
	if (!p.noack)
		lkpi_txlat_mark(skb, LKPI_TXLAT_REQUEST);
	lkpi80211_drv_tx(m->hw, m->vif, sta, skb);
	if (hwsim_debug)
		fprintf(stderr, "hwsim: drv_tx returned for frame len=%zu\n", len);
	if (p.noack)
		medium_tx_info(m, &p, false);
	(void)fc;
}

static void
medium_hwsim_cb(void *ctx, uint8_t cmd, const struct uwifi_genl_attr *attrs,
    int max)
{
	struct uwifi_hwsim *m = ctx;

	(void)max;
	if (cmd == HWSIM_CMD_FRAME)
		medium_frame_from_radio(m, attrs);
}

/* The HAL received a frame on air: inject it into the kernel radio. */
void
uwifi_hwsim_rx(struct uwifi_hwsim *m, struct ieee80211_rx_status *rs,
    struct sk_buff *skb)
{
	struct uwifi_genl_msg *msg;
	uint32_t freq, signal;
	uint16_t fc;
	uint8_t *data;
	size_t len;

	/* The skb is BORROWED: the substitute's rx worker releases it after this
	 * call (linuxkpi_80211.c, lkpi80211_rx_work: lkpi_skb_free).  Freeing it
	 * here was the double free that poisoned the skb pool during the scan. */
	if (m == NULL || !m->started || m->genl == NULL)
		return;
	if (rs->flag & RX_FLAG_FAILED_FCS_CRC)
		return;
	len = skb->len;
	data = skb->data;
	if (len < 24 || len > HWSIM_FRAME_MAX)
		return;
	fc = data[0] | (uint16_t)data[1] << 8;
	/* Control frames (ACK/CTS/...) are shorter than the 3-address header
	 * hwsim accepts; the driver's TX status already carries the ACK. */
	if ((fc & 0x000c) == 0x0004)
		return;
	freq = rs->freq != 0 ? (uint32_t)rs->freq : m->freq;
	signal = (uint32_t)(int32_t)rs->signal;
	if (hwsim_debug)
		fprintf(stderr, "hwsim: rx frame len=%zu freq=%u signal=%d\n",
		    len, freq, rs->signal);

	msg = malloc(sizeof(*msg));
	if (msg == NULL)
		return;
	uwifi_genl_msg_init(m->genl, msg, HWSIM_CMD_FRAME, 0);
	uwifi_genl_put(msg, HWSIM_ATTR_ADDR_RECEIVER, m->mac, 6);
	uwifi_genl_put(msg, HWSIM_ATTR_FRAME, data, len);
	uwifi_genl_put_u32(msg, HWSIM_ATTR_RX_RATE, 0);
	uwifi_genl_put_u32(msg, HWSIM_ATTR_SIGNAL, signal);
	uwifi_genl_put_u32(msg, HWSIM_ATTR_FREQ, freq);
	uwifi_genl_send(m->genl, msg);
	free(msg);
}

/* The HAL driver finished a frame; answer the kernel's cookie. */
void
uwifi_hwsim_tx_complete(struct uwifi_hwsim *m, struct sk_buff *skb)
{
	struct tx_pending p;
	bool found = false, acked;
	size_t i;

	if (m == NULL)
		return;
	acked = (IEEE80211_SKB_CB(skb)->flags & IEEE80211_TX_STAT_ACK) != 0;

	pthread_mutex_lock(&m->lock);
	for (i = 0; i < m->n_pending; i++) {
		if (m->pending[i].skb == skb) {
			p = m->pending[i];
			m->pending[i] = m->pending[--m->n_pending];
			m->pend_completed++;
			found = true;
			break;
		}
	}
	pthread_mutex_unlock(&m->lock);

	if (found) {
		if (hwsim_debug)
			fprintf(stderr, "hwsim: tx done acked=%d\n", acked);
		lkpi_txlat_finish(skb);
		medium_tx_info(m, &p, acked);
	}
}

/* Frames whose driver completion never came still have to release the
 * kernel's cookie, or the hwsim TX queue stalls. */
static void
medium_sweep(struct uwifi_hwsim *m, uint64_t now)
{
	struct tx_pending expired[TX_PENDING_MAX];
	size_t n = 0, keep = 0, i;

	pthread_mutex_lock(&m->lock);
	for (i = 0; i < m->n_pending; i++) {
		if (now - m->pending[i].sent_ms >= TX_STATUS_TIMEOUT_MS)
			expired[n++] = m->pending[i];
		else
			m->pending[keep++] = m->pending[i];
	}
	m->n_pending = keep;
	m->pend_swept += n;
	pthread_mutex_unlock(&m->lock);

	for (i = 0; i < n; i++)
		medium_tx_info(m, &expired[i], false);
}

static int
medium_new_radio(struct uwifi_hwsim *m)
{
	struct uwifi_genl_msg *msg;
	int r = -EINVAL;
	int i;

	msg = malloc(sizeof(*msg));
	if (msg == NULL)
		return -ENOMEM;
	for (i = 0; i < 10; i++) {
		uwifi_genl_msg_init(m->genl, msg, HWSIM_CMD_NEW_RADIO, 0);
		uwifi_genl_put(msg, HWSIM_ATTR_PERM_ADDR, m->mac, 6);
		uwifi_genl_put_str(msg, HWSIM_ATTR_RADIO_NAME, m->name);
		uwifi_genl_put_flag(msg, HWSIM_ATTR_DESTROY_RADIO_ON_CLOSE);
		r = uwifi_genl_request(m->genl, msg, false, NULL, NULL,
		    HWSIM_ATTR_MAX);
		if (r != -EINVAL && r != -EEXIST)
			break;
		usleep(500 * 1000);
	}
	if (r >= 0) {
		uwifi_genl_msg_init(m->genl, msg, HWSIM_CMD_REGISTER, 0);
		r = uwifi_genl_request(m->genl, msg, false, NULL, NULL,
		    HWSIM_ATTR_MAX);
	}
	free(msg);
	return r < 0 ? r : 0;
}

struct uwifi_hwsim *
uwifi_hwsim_open(const char *name, char *err, size_t errlen)
{
	struct uwifi_hwsim *m;

	m = calloc(1, sizeof(*m));
	if (m == NULL) {
		snprintf(err, errlen, "out of memory");
		return NULL;
	}
	pthread_mutex_init(&m->lock, NULL);
	snprintf(m->name, sizeof(m->name), "%s", name != NULL ? name : "uwifi");
	hwsim_debug = getenv("UWIFI_HWSIM_DEBUG") != NULL;
	m->genl = uwifi_genl_open("MAC80211_HWSIM");
	if (m->genl == NULL) {
		snprintf(err, errlen, "MAC80211_HWSIM family missing (modprobe mac80211_hwsim)");
		pthread_mutex_destroy(&m->lock);
		free(m);
		return NULL;
	}
	return m;
}

int
uwifi_hwsim_attach(struct uwifi_hwsim *m, struct ieee80211_hw *hw,
    const uint8_t mac[6])
{
	if (m == NULL || hw == NULL)
		return -EINVAL;
	m->hw = hw;
	if (mac != NULL && (mac[0] | mac[1] | mac[2] | mac[3] | mac[4] |
	    mac[5]) != 0)
		memcpy(m->mac, mac, 6);
	return 0;
}

int
uwifi_hwsim_start(struct uwifi_hwsim *m, struct ieee80211_hw *hw,
    const uint8_t mac[6])
{
	bool monitor;
	uint32_t mon_freq = 0;
	int r;

	if (m == NULL || hw == NULL)
		return -EINVAL;
	/*
	 * Monitor role (UWIFI_HWSIM_MONITOR=1 + UWIFI_HWSIM_FREQ=<MHz>): the
	 * kernel's mac80211 owns the monitor interface, the radiotap header and
	 * the frame delivery.  This side only has to open the chip's receive
	 * filter to all addresses and pin the radio to one channel.  The
	 * substitute vif stays the station port: a monitor is a receive state,
	 * not a port type, and the imported driver has no monitor port.
	 */
	monitor = getenv("UWIFI_HWSIM_MONITOR") != NULL;
	if (monitor) {
		const char *fs = getenv("UWIFI_HWSIM_FREQ");

		if (fs == NULL || fs[0] == '\0') {
			fprintf(stderr, "hwsim: monitor mode needs "
			    "UWIFI_HWSIM_FREQ (MHz)\n");
			return -EINVAL;
		}
		mon_freq = (uint32_t)strtoul(fs, NULL, 0);
		if (freq_to_chan(mon_freq) == 0) {
			fprintf(stderr, "hwsim: monitor frequency %u is not "
			    "a known channel\n", mon_freq);
			return -EINVAL;
		}
	}
	m->hw = hw;
	memcpy(m->mac, mac, 6);
	if (m->vif == NULL) {
		/*
		 * The kernel's mac80211 owns the real interface and its type;
		 * this substitute vif only programs the chip's port.  The
		 * access-point role needs the chip in its AP port mode
		 * (RTW_NET_AP_MODE: the receive filter and the ACK behaviour
		 * differ from the station port), so the test harness selects it
		 * with UWIFI_HWSIM_AP_VIF=1 before the radio is created.  The
		 * station role stays the default: that is the interface the
		 * earlier radio gate was proven with, and it is also the port
		 * the monitor role uses (monitor wins over AP if both are set).
		 */
		u8 vif_type = NL80211_IFTYPE_STATION;
		const char *peer;

		if (!monitor && getenv("UWIFI_HWSIM_AP_VIF") != NULL)
			vif_type = NL80211_IFTYPE_AP;
		m->vif = lkpi80211_drv_vif_add(hw, vif_type, m->mac);
		if (m->vif == NULL)
			return -EIO;
		m->ap_vif = (vif_type == NL80211_IFTYPE_AP);
		/*
		 * AP role: synthesize the client's station record from the
		 * frames the kernel hands us (see medium_peer_ensure).  On by
		 * default for the AP, because without it rtw88's data path has
		 * no peer record and transmits at the fixed fallback rate;
		 * UWIFI_HWSIM_PEER_STA=0 keeps the pre-fix path for an A/B.
		 */
		peer = getenv("UWIFI_HWSIM_PEER_STA");
		m->peer_sta = m->ap_vif &&
		    (peer == NULL || strcmp(peer, "0") != 0);
		if (m->ap_vif)
			fprintf(stderr, "hwsim: AP vif, peer station synthesis %s\n",
			    m->peer_sta ? "on" : "off");
	}
	if (monitor) {
		/*
		 * Apply the channel and the receive filter only now: the
		 * driver's start path rewrote the receive control register, and
		 * the port the filter sits on has just been created.
		 */
		if (medium_tune(m, mon_freq) != 0) {
			fprintf(stderr, "hwsim: cannot tune the monitor radio "
			    "to %u MHz\n", mon_freq);
			return -EIO;
		}
		if (lkpi80211_drv_set_monitor(hw, true) != 0) {
			fprintf(stderr, "hwsim: the driver refused the monitor "
			    "receive filter\n");
			return -EIO;
		}
		m->monitor = true;
		m->mon_freq = mon_freq;
		fprintf(stderr, "hwsim: monitor freq=%u chan=%u\n",
		    mon_freq, freq_to_chan(mon_freq));
	}
	if ((r = medium_new_radio(m)) != 0)
		return r;
	m->started = true;
	fprintf(stdout, "uwifi-hwsim: radio %s mac %02x:%02x:%02x:%02x:%02x:%02x\n",
	    m->name, m->mac[0], m->mac[1], m->mac[2], m->mac[3], m->mac[4],
	    m->mac[5]);
	fflush(stdout);
	return 0;
}

/*
 * The diagnostic line the harness reads.  It prints the medium's own frame
 * path, the driver's completion bookkeeping and the skb pool's supply state
 * together because any one of them alone is ambiguous:
 *
 *   pend_add > pend_done + pend_cur  and  pend_swept > 0
 *       -> the driver never returned a completion for a unicast frame; the
 *          sweep answered hwsim with "not acknowledged" and mac80211 retried
 *   purges > 0 / inflight pinned
 *       -> the driver's transport refused or is holding the frames
 *   pool fail_hdr/fail_small growing
 *       -> the pool, not the air, is the limit
 *
 * The frame counters are read without the pending lock: a torn 64-bit read of
 * a diagnostic number is not worth stalling transmit for.  The fields the
 * medium writes under the lock are read under it.
 */
void
uwifi_hwsim_stats(struct uwifi_hwsim *m, FILE *out)
{
	struct lkpi_skb_pool_stats pool;
	uint32_t scan = 0, done = 0;
	uint32_t rx_in = 0, rx_refused = 0, rx_drops = 0, rx_frames = 0;
	uint32_t rx_qlen = 0, inflight, unacked, purges;
	uint64_t tx_total, tx_mgmt, tx_data, tx_beacon, tx_ctrl, tx_noack;
	uint64_t tx_short, pend_added, pend_completed, pend_swept, pend_drop_full;
	uint64_t data_bytes, data_lt256, data_lt600, data_lt1200, data_ge1200;
	uint64_t small_uc, small_mc, small_data, small_null, small_qos_data;
	uint64_t small_qos_null, small_other;
	uint64_t gap_n, gap_bucket[8];
	size_t pend_cur, pend_max, peers;
	bool peer_sta, monitor;
	uint32_t mon_freq;
	unsigned int i;

	if (m == NULL || out == NULL)
		return;

	pthread_mutex_lock(&m->lock);
	tx_total = m->tx_total;
	tx_mgmt = m->tx_mgmt;
	tx_data = m->tx_data;
	tx_beacon = m->tx_beacon;
	tx_ctrl = m->tx_ctrl;
	tx_short = m->tx_short;
	tx_noack = m->tx_noack;
	data_bytes = m->data_bytes;
	data_lt256 = m->data_lt256;
	data_lt600 = m->data_lt600;
	data_lt1200 = m->data_lt1200;
	data_ge1200 = m->data_ge1200;
	small_uc = m->small_uc;
	small_mc = m->small_mc;
	small_data = m->small_data;
	small_null = m->small_null;
	small_qos_data = m->small_qos_data;
	small_qos_null = m->small_qos_null;
	small_other = m->small_other;
	gap_n = m->gap_n;
	for (i = 0; i < 8u; i++)
		gap_bucket[i] = m->gap_bucket[i];
	pend_added = m->pend_added;
	pend_completed = m->pend_completed;
	pend_swept = m->pend_swept;
	pend_drop_full = m->pend_drop_full;
	pend_cur = m->n_pending;
	pend_max = m->pend_max;
	peers = m->n_peers;
	peer_sta = m->peer_sta;
	monitor = m->monitor;
	mon_freq = m->mon_freq;
	pthread_mutex_unlock(&m->lock);

	lkpi80211_completion_counters(&scan, &done);
	lkpi80211_rx_boundary_counters(&rx_in, &rx_refused, &rx_drops,
	    &rx_frames, &rx_qlen);
	inflight = lkpi80211_tx_inflight();
	unacked = lkpi80211_tx_failures();
	purges = lkpi80211_tx_purges();
	memset(&pool, 0, sizeof(pool));
	lkpi_skb_pool_stats(&pool);

	fprintf(out,
	    "uwifi-stats: tx=%" PRIu64 " mgmt=%" PRIu64 " data=%" PRIu64
	    " bcn=%" PRIu64 " ctrl=%" PRIu64 " short=%" PRIu64
	    " noack=%" PRIu64 " data_bytes=%" PRIu64 " data_lt256=%" PRIu64
	    " data_lt600=%" PRIu64 " data_lt1200=%" PRIu64
	    " data_ge1200=%" PRIu64
	    " small_uc=%" PRIu64 " small_mc=%" PRIu64
	    " small_data=%" PRIu64 " small_null=%" PRIu64
	    " small_qos_data=%" PRIu64 " small_qos_null=%" PRIu64
	    " small_other=%" PRIu64
	    " gap_n=%" PRIu64 " gap_lt1=%" PRIu64 " gap_1_2=%" PRIu64
	    " gap_2_4=%" PRIu64 " gap_4_8=%" PRIu64 " gap_8_16=%" PRIu64
	    " gap_16_32=%" PRIu64 " gap_32_64=%" PRIu64 " gap_ge64=%" PRIu64
	    " pend_add=%" PRIu64 " pend_done=%" PRIu64
	    " pend_swept=%" PRIu64 " pend_drop=%" PRIu64
	    " pend_cur=%zu pend_max=%zu peers=%zu peer_sta=%d"
	    " lkpi_done=%u lkpi_scan=%u inflight=%u unacked=%u purges=%u"
	    " rx_in=%u rx_refused=%u rx_drops=%u rx_frames=%u rx_qlen=%u"
	    " pool_used=%u pool_high=%u heap=%u/%u fail_hdr=%u fail_small=%u"
	    " fail_large=%u alloc_fail=%u double_free=%u"
	    " mon=%d mon_freq=%u\n",
	    tx_total, tx_mgmt, tx_data, tx_beacon, tx_ctrl, tx_short,
	    tx_noack, data_bytes, data_lt256, data_lt600, data_lt1200,
	    data_ge1200, small_uc, small_mc, small_data, small_null,
	    small_qos_data, small_qos_null, small_other,
	    gap_n, gap_bucket[0], gap_bucket[1], gap_bucket[2],
	    gap_bucket[3], gap_bucket[4], gap_bucket[5], gap_bucket[6],
	    gap_bucket[7],
	    pend_added, pend_completed, pend_swept, pend_drop_full,
	    pend_cur, pend_max, peers, peer_sta ? 1 : 0,
	    done, scan, inflight, unacked, purges,
	    rx_in, rx_refused, rx_drops, rx_frames, rx_qlen,
	    pool.skb_used, pool.skb_high, pool.heap_hdr_live, pool.heap_hdr_cap,
	    pool.fail_hdr, pool.fail_small, pool.fail_large,
	    pool.alloc_fail, pool.double_free,
	    monitor ? 1 : 0, mon_freq);
	fflush(out);

	/*
	 * The per-frame service time, when the diagnostic is on: the histogram
	 * covers the frames since the previous stats line, so the harness gets
	 * one window's worth per SIGUSR1.  print() then reset() is what makes
	 * each sample describe a finite interval; the counters that have to be
	 * cumulative are the medium's own, already printed above.
	 */
	if (lkpi_txlat_enabled()) {
		lkpi_txlat_print();
		lkpi_txlat_reset();
	}
}

int
uwifi_hwsim_run(struct uwifi_hwsim *m, volatile sig_atomic_t *stop,
    volatile sig_atomic_t *stats)
{
	while (stop == NULL || !*stop) {
		struct pollfd pfd;
		int r;

		if (stats != NULL && *stats) {
			*stats = 0;
			uwifi_hwsim_stats(m, stderr);
		}
		pfd.fd = uwifi_genl_fd(m->genl);
		pfd.events = POLLIN;
		pfd.revents = 0;
		if (poll(&pfd, 1, 50) > 0 && (pfd.revents & POLLIN)) {
			r = uwifi_genl_recv(m->genl, medium_hwsim_cb, m,
			    HWSIM_ATTR_MAX);
			if (r < 0 && r != -EAGAIN && r != -EINTR)
				return r;
		}
		medium_sweep(m, now_ms());
	}
	return 0;
}

void
uwifi_hwsim_close(struct uwifi_hwsim *m)
{
	if (m == NULL)
		return;
	if (m->genl != NULL)
		uwifi_genl_close(m->genl);
	pthread_mutex_destroy(&m->lock);
	free(m);
}
