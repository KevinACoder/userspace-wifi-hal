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
#include "skbuff_pool.h"
#include "mac80211_hwsim.h"
#include "genl.h"
#include "medium.h"

#define TX_PENDING_MAX		256
#define TX_STATUS_TIMEOUT_MS	300
#define HWSIM_FRAME_MAX		2400

static int hwsim_debug;

struct tx_pending {
	uint64_t cookie;
	uint32_t flags;
	struct sk_buff *skb;
	struct hwsim_tx_rate rates[IEEE80211_TX_MAX_RATES];
	uint64_t sent_ms;
	bool noack;
};

struct uwifi_hwsim {
	struct uwifi_genl *genl;
	struct ieee80211_hw *hw;
	struct ieee80211_vif *vif;
	uint8_t mac[6];
	char name[64];
	uint32_t freq;
	bool started;

	pthread_mutex_t lock;
	struct tx_pending pending[TX_PENDING_MAX];
	size_t n_pending;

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
	uint64_t pend_added, pend_completed, pend_swept, pend_drop_full;
	size_t pend_max;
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
		break;
	default:
		break;
	}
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

	lkpi80211_drv_tx(m->hw, m->vif, NULL, skb);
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
	int r;

	if (m == NULL || hw == NULL)
		return -EINVAL;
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
		 * earlier radio gate was proven with.
		 */
		u8 vif_type = NL80211_IFTYPE_STATION;

		if (getenv("UWIFI_HWSIM_AP_VIF") != NULL)
			vif_type = NL80211_IFTYPE_AP;
		m->vif = lkpi80211_drv_vif_add(hw, vif_type, m->mac);
		if (m->vif == NULL)
			return -EIO;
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
	size_t pend_cur, pend_max;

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
	pend_added = m->pend_added;
	pend_completed = m->pend_completed;
	pend_swept = m->pend_swept;
	pend_drop_full = m->pend_drop_full;
	pend_cur = m->n_pending;
	pend_max = m->pend_max;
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
	    " noack=%" PRIu64 " pend_add=%" PRIu64 " pend_done=%" PRIu64
	    " pend_swept=%" PRIu64 " pend_drop=%" PRIu64
	    " pend_cur=%zu pend_max=%zu"
	    " lkpi_done=%u lkpi_scan=%u inflight=%u unacked=%u purges=%u"
	    " rx_in=%u rx_refused=%u rx_drops=%u rx_frames=%u rx_qlen=%u"
	    " pool_used=%u pool_high=%u heap=%u/%u fail_hdr=%u fail_small=%u"
	    " fail_large=%u alloc_fail=%u double_free=%u\n",
	    tx_total, tx_mgmt, tx_data, tx_beacon, tx_ctrl, tx_short,
	    tx_noack, pend_added, pend_completed, pend_swept, pend_drop_full,
	    pend_cur, pend_max,
	    done, scan, inflight, unacked, purges,
	    rx_in, rx_refused, rx_drops, rx_frames, rx_qlen,
	    pool.skb_used, pool.skb_high, pool.heap_hdr_live, pool.heap_hdr_cap,
	    pool.fail_hdr, pool.fail_small, pool.fail_large,
	    pool.alloc_fail, pool.double_free);
	fflush(out);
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
