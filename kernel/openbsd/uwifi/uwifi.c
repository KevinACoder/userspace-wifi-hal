/* SPDX-License-Identifier: BSD-3-Clause */
/*	$OpenBSD$	*/

/*
 * Copyright (c) 2026 The freeipc contributors
 *
 * Permission to use, copy, modify, and distribute this software for any
 * purpose with or without fee is hereby granted, provided that the above
 * copyright notice and this permission notice appear in all copies.
 *
 * THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL WARRANTIES
 * WITH REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED WARRANTIES OF
 * MERCHANTABILITY AND FITNESS. IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR
 * ANY SPECIAL, DIRECT, INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES
 * WHATSOEVER RESULTING FROM LOSS OF USE, DATA OR PROFITS, WHETHER IN AN
 * ACTION OF CONTRACT, NEGLIGENCE OR OTHER TORTIOUS ACTION, ARISING OUT OF
 * OR IN CONNECTION WITH THE USE OR PERFORMANCE OF THIS SOFTWARE.
 */

/*
 * uwifi(4) -- a pseudo 802.11 radio whose MPDUs travel over the /dev/uwifi
 * character device to a userspace daemon that owns the real USB chip
 * (the BSD-3 userspace HAL: rtw88 + libusb).
 *
 * Kernel side of the bridge:
 *
 *	net80211 (uwifi0)  --ic_transmit/if_start-->  cdev "TX" event
 *	cdev "RX" command  -->  ieee80211_inputm()  --> net80211
 *	cdev "TX_DONE"     -->  bookkeeping only (the frame and the node
 *			       reference are released at submit time)
 *
 * The driver presents one fixed pseudo interface, uwifi0, created by
 * uwifiattach().  Scan, association, rate selection, WPA2 and CCMP stay in
 * net80211; the daemon is only the radio (it does the USB, the firmware,
 * channel tuning and the over-the-air MPDU TX/RX).  Software CCMP is used:
 * ic_set_key/ic_delete_key are not overridden, so net80211 installs the
 * keys and ieee80211_encrypt() produces the protected frame before it is
 * handed to the daemon; received protected frames are decrypted by
 * ieee80211_inputm().  No key material ever crosses the tunnel.
 *
 * Transport: one complete message per read(2)/write(2), little-endian,
 * layout defined by sys/dev/uwifi_cdev.h (the canonical userspace header).
 * /dev/uwifi is character major 101, minor 0, 0600 root:wheel.
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/proc.h>
#include <sys/mbuf.h>
#include <sys/malloc.h>
#include <sys/uio.h>
#include <sys/errno.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/sockio.h>
#include <sys/conf.h>
#include <sys/vnode.h>
#include <sys/event.h>
#include <sys/mutex.h>
#include <sys/task.h>
#include <sys/timeout.h>
#include <sys/endian.h>
#include <sys/kernel.h>

#include <machine/intr.h>

#include <net/if.h>
#include <net/if_media.h>
#include <netinet/in.h>
#include <netinet/if_ether.h>

#include <net80211/ieee80211_var.h>

#include <dev/uwifi_cdev.h>

#define UWIFI_NAME		"uwifi0"

/*
 * Number of fixed ring slots for kernel->userspace messages.  Every slot
 * carries one whole cdev message (header + payload + MPDU), so the ring is
 * also the transmit queue and the event queue.  The ring is drained by the
 * single daemon reader; a slot is released when its message has been copied
 * to userspace.
 */
#define UWIFI_TXQ_MAX		128
#define UWIFI_RXQ_MAX		256

/* Dwell time per channel in the scan, in milliseconds. */
#define UWIFI_SCAN_DWELL	200

/*
 * Driver private packet tag used to carry the receive metadata (rssi and
 * frequency) from the cdev write path to the receive task.  mbuf.h keeps
 * PACKET_TAG_* bits 0x0001..0x4000 for the stack; the payload is a
 * struct uwifi_rxinfo and disappears with the mbuf.
 */
#define UWIFI_M_TAG_RXINFO	0x8000

struct uwifi_rxinfo {
	int8_t		 ri_rssi;	/* dBm */
	uint16_t	 ri_freq;	/* MHz */
};

struct uwifi_txmsg {
	u_int		 tm_len;	/* bytes of tm_buf in use */
	uint8_t		*tm_buf;	/* UWIFI_CDEV_MAX_MSG bytes */
};

struct uwifi_softc {
	struct ieee80211com	 sc_ic;		/* must be first */
	struct ifnet		*sc_ifp;
	struct mutex		 sc_mtx;	/* protects the ring and state */
	struct klist		 sc_rklist;	/* knotes for read */
	dev_t			 sc_dev;	/* /dev/uwifi holder, 0 = closed */
	int			 sc_daemon_up;	/* ATTACH received, no DETACH */
	int			 sc_mac_known;
	uint8_t			 sc_mac[IEEE80211_ADDR_LEN];
	uint16_t		 sc_max_msg;	/* daemon's max message size */
	int			(*sc_newstate)(struct ieee80211com *,
				    enum ieee80211_state, int);
	uint64_t		 sc_cookie;
	u_int			 sc_gen;	/* daemon session generation */
	u_int			 sc_stop_gen;	/* session a queued stop belongs to */
	struct uwifi_txmsg	 sc_txq[UWIFI_TXQ_MAX];
	uint8_t			*sc_txq_mem;	/* backing store for the slots */
	u_int			 sc_txq_head;	/* next slot to read */
	u_int			 sc_txq_tail;	/* next slot to write */
	u_int			 sc_txq_count;
	struct mbuf_queue	 sc_rxq;
	struct taskq		*sc_taskq;
	struct task		 sc_rx_task;
	struct task		 sc_scan_task;
	struct task		 sc_tx_restart_task;
	struct task		 sc_cfg_task;
	struct task		 sc_stop_task;
	struct timeout		 sc_scan_to;
	/* statistics; read-only, for printf-based bring-up */
	u_int			 sc_evt_drop;
	u_int			 sc_tx_drop;
	u_int			 sc_rx_drop;
	u_int			 sc_tx_done;
};

static struct uwifi_softc *uwifi_sc;

void	uwifiattach(int);
void	uwifi_watchdog(struct ifnet *);
int	uwifi_ioctl(struct ifnet *, u_long, caddr_t);
void	uwifi_start(struct ifnet *);

int	uwifiopen(dev_t, int, int, struct proc *);
int	uwificlose(dev_t, int, int, struct proc *);
int	uwifiread(dev_t, struct uio *, int);
int	uwifiwrite(dev_t, struct uio *, int);
int	uwifiioctl(dev_t, u_long, caddr_t, int, struct proc *);
int	uwifikqfilter(dev_t, struct knote *);

static int	uwifi_newstate(struct ieee80211com *, enum ieee80211_state,
		    int);
static void	uwifi_scan_timeout(void *);
static void	uwifi_scan_task(void *);
static void	uwifi_tx_restart(void *);
static void	uwifi_rx_task(void *);
static void	uwifi_cfg_task(void *);
static void	uwifi_stop_task(void *);
static uint8_t *uwifi_evt_reserve(struct uwifi_softc *, uint16_t, size_t,
		    size_t);
static void	uwifi_evt_commit(struct uwifi_softc *);
static int	uwifi_evt(struct uwifi_softc *, uint16_t, const void *,
		    size_t, const void *, size_t);
static int	uwifi_evt_mbuf(struct uwifi_softc *, uint16_t, const void *,
		    size_t, struct mbuf *);
static void	uwifi_evt_simple(struct uwifi_softc *, uint16_t);
static void	uwifi_evt_chan(struct uwifi_softc *, uint16_t, u_int, u_int);
static void	uwifi_evt_bss(struct uwifi_softc *, uint8_t, uint16_t);
static void	uwifi_evt_vif(struct uwifi_softc *, uint8_t, const uint8_t *);
static void	uwifi_evt_sta(struct uwifi_softc *, uint16_t,
		    const struct ieee80211_node *);
static void	uwifi_evt_nak(struct uwifi_softc *, int);
static u_int	uwifi_chanfreq(const struct ieee80211_channel *);
static uint8_t	uwifi_freq2chan(struct ieee80211com *, u_int);
static uint16_t	uwifi_txrate(const struct ieee80211_node *);
static void	uwifi_init(struct ifnet *);
static void	uwifi_stop(struct ifnet *);
static void	uwifi_daemon_down(struct uwifi_softc *, dev_t);
static void	uwifi_attach_daemon(struct uwifi_softc *,
		    const struct uwifi_cdev_attach *, const uint8_t *);
static int	uwifi_discard(struct uio *);
static void	uwifi_txq_purge(struct uwifi_softc *);
static int	uwifi_txq_room(struct uwifi_softc *);
static int	uwifi_tx_compress(struct uwifi_softc *, struct mbuf *,
		    struct ieee80211_node *, uint16_t);
static void	uwifi_wakeup(struct uwifi_softc *);

int	filt_uwifiread(struct knote *, long);
int	filt_uwifimodify(struct kevent *, struct knote *);
int	filt_uwifiprocess(struct knote *, struct kevent *);
void	filt_uwifirdetach(struct knote *);

const struct filterops uwifiread_filtops = {
	.f_flags	= FILTEROP_ISFD | FILTEROP_MPSAFE,
	.f_attach	= NULL,
	.f_detach	= filt_uwifirdetach,
	.f_event	= filt_uwifiread,
	.f_modify	= filt_uwifimodify,
	.f_process	= filt_uwifiprocess,
};

/* ------------------------------------------------------------------ */
/* cdev events: kernel -> daemon                                       */
/* ------------------------------------------------------------------ */

/*
 * Reserve one ring slot and fill in the wire header.  The caller holds
 * sc_mtx, appends the fixed payload and the frame at the returned address
 * and then calls uwifi_evt_commit().  Messages are dropped rather than
 * blocking when the daemon is gone or the ring is full; the only producer
 * that must not lose frames (management TX) checks for room before taking
 * a frame off ic_mgtq.
 */
static uint8_t *
uwifi_evt_reserve(struct uwifi_softc *sc, uint16_t type, size_t plen,
    size_t dlen)
{
	struct uwifi_cdev_hdr *hdr;
	struct uwifi_txmsg *tm;
	size_t total = UWIFI_CDEV_HDR_LEN + plen + dlen;

	MUTEX_ASSERT_LOCKED(&sc->sc_mtx);

	if (total > UWIFI_CDEV_MAX_MSG || sc->sc_dev == 0 ||
	    sc->sc_txq_count >= UWIFI_TXQ_MAX) {
		sc->sc_evt_drop++;
		return (NULL);
	}
	tm = &sc->sc_txq[sc->sc_txq_tail];
	hdr = (struct uwifi_cdev_hdr *)tm->tm_buf;
	memset(hdr, 0, sizeof(*hdr));
	hdr->magic = htole32(UWIFI_CDEV_MAGIC);
	hdr->version = htole16(UWIFI_CDEV_VERSION);
	hdr->type = htole16(type);
	hdr->len = htole32((uint32_t)total);
	tm->tm_len = (u_int)total;
	sc->sc_txq_tail = (sc->sc_txq_tail + 1) % UWIFI_TXQ_MAX;
	sc->sc_txq_count++;
	return (tm->tm_buf + UWIFI_CDEV_HDR_LEN);
}

static void
uwifi_evt_commit(struct uwifi_softc *sc)
{
	mtx_leave(&sc->sc_mtx);
	uwifi_wakeup(sc);
}

/* Queue one event with a fixed payload and an optional data blob. */
static int
uwifi_evt(struct uwifi_softc *sc, uint16_t type, const void *payload,
    size_t plen, const void *data, size_t dlen)
{
	uint8_t *p;

	mtx_enter(&sc->sc_mtx);
	p = uwifi_evt_reserve(sc, type, plen, dlen);
	if (p == NULL) {
		mtx_leave(&sc->sc_mtx);
		return (ENOBUFS);
	}
	if (plen != 0)
		memcpy(p, payload, plen);
	if (dlen != 0)
		memcpy(p + plen, data, dlen);
	uwifi_evt_commit(sc);
	return (0);
}

/* Queue one event carrying an mbuf as the trailing frame. */
static int
uwifi_evt_mbuf(struct uwifi_softc *sc, uint16_t type, const void *payload,
    size_t plen, struct mbuf *m)
{
	uint8_t *p;
	size_t dlen = m->m_pkthdr.len;

	if (dlen < sizeof(struct ieee80211_frame) ||
	    dlen > UWIFI_CDEV_MAX_FRAME)
		return (EMSGSIZE);
	mtx_enter(&sc->sc_mtx);
	p = uwifi_evt_reserve(sc, type, plen, dlen);
	if (p == NULL) {
		mtx_leave(&sc->sc_mtx);
		return (ENOBUFS);
	}
	memcpy(p, payload, plen);
	m_copydata(m, 0, dlen, p + plen);
	uwifi_evt_commit(sc);
	return (0);
}

static void
uwifi_evt_simple(struct uwifi_softc *sc, uint16_t type)
{
	(void)uwifi_evt(sc, type, NULL, 0, NULL, 0);
}

static void
uwifi_evt_chan(struct uwifi_softc *sc, uint16_t type, u_int freq, u_int dwell)
{
	struct uwifi_cdev_chan ch;

	memset(&ch, 0, sizeof(ch));
	ch.freq = htole16((uint16_t)freq);
	ch.dwell = htole16((uint16_t)dwell);
	(void)uwifi_evt(sc, type, &ch, sizeof(ch), NULL, 0);
}

static void
uwifi_evt_bss(struct uwifi_softc *sc, uint8_t state, uint16_t aid)
{
	struct uwifi_cdev_bss bss;
	struct ieee80211_node *ni = sc->sc_ic.ic_bss;

	memset(&bss, 0, sizeof(bss));
	if (ni != NULL)
		IEEE80211_ADDR_COPY(bss.bssid, ni->ni_bssid);
	bss.state = state;
	bss.aid = htole16(aid);
	(void)uwifi_evt(sc, UWIFI_CDEV_EVT_BSS, &bss, sizeof(bss), NULL, 0);
}

static void
uwifi_evt_vif(struct uwifi_softc *sc, uint8_t type, const uint8_t *mac)
{
	struct uwifi_cdev_vif vif;

	memset(&vif, 0, sizeof(vif));
	vif.type = type;
	IEEE80211_ADDR_COPY(vif.mac, mac);
	(void)uwifi_evt(sc, UWIFI_CDEV_EVT_VIF_ADD, &vif, sizeof(vif),
	    NULL, 0);
}

/*
 * The peer's negotiated legacy rate set, in the bitmask the userspace
 * driver's rate-adaptation table is indexed by: bit 0 is 1 Mbit/s, and bits
 * 0..11 cover the 802.11b/g rates.  net80211 stores rates in 500 kbit/s units
 * with the basic flag in the top bit; an unnamed rate is skipped, never
 * guessed.
 */
static uint16_t
uwifi_rates_to_mask(const struct ieee80211_rateset *rs)
{
	uint16_t mask = 0;
	int i;

	for (i = 0; i < rs->rs_nrates; i++) {
		switch (rs->rs_rates[i] & IEEE80211_RATE_VAL) {
		case 2:		mask |= 1U << 0;	break;	/* 1 Mbit/s */
		case 4:		mask |= 1U << 1;	break;	/* 2 */
		case 11:	mask |= 1U << 2;	break;	/* 5.5 */
		case 22:	mask |= 1U << 3;	break;	/* 11 */
		case 12:	mask |= 1U << 4;	break;	/* 6 */
		case 18:	mask |= 1U << 5;	break;	/* 9 */
		case 24:	mask |= 1U << 6;	break;	/* 12 */
		case 36:	mask |= 1U << 7;	break;	/* 18 */
		case 48:	mask |= 1U << 8;	break;	/* 24 */
		case 72:	mask |= 1U << 9;	break;	/* 36 */
		case 96:	mask |= 1U << 10;	break;	/* 48 */
		case 108:	mask |= 1U << 11;	break;	/* 54 */
		default:	break;
		}
	}
	return (mask);
}

/*
 * Tell the userspace driver about the peer.  In station mode the peer is the
 * access point whose node net80211 negotiated the association with, and that
 * node owns the rate set and the HT capabilities the sender has to respect.
 * The event is emitted when the interface reaches RUN and replayed when a
 * daemon reconnects; the userspace side builds its firmware rate-adaptation
 * table from it, so a missing event means every data frame falls back to the
 * basic rate.
 */
static void
uwifi_evt_sta(struct uwifi_softc *sc, uint16_t cmd,
    const struct ieee80211_node *ni)
{
	struct ieee80211com *ic = &sc->sc_ic;
	struct uwifi_cdev_sta sta;
	uint32_t mcs = 0;
	uint16_t flags = 0;
	int i;

	if (ni == NULL)
		return;
	memset(&sta, 0, sizeof(sta));
	IEEE80211_ADDR_COPY(sta.mac, ni->ni_macaddr);
	sta.aid = htole16(ni->ni_associd & 0x3fff);
	sta.rates = htole16(uwifi_rates_to_mask(&ni->ni_rates));
	if ((cmd == UWIFI_CDEV_EVT_STA_ADD) &&
	    (ni->ni_flags & IEEE80211_NODE_HT) != 0) {
		/*
		 * Only offer what this side can send: the peer advertises its
		 * own receive set, which on a wider radio includes streams this
		 * one does not have.  The intersection keeps the firmware's
		 * table inside the local capability.
		 */
		for (i = 0; i < 32; i++)
			if (isset(ni->ni_rxmcs, i) && isset(ic->ic_sup_mcs, i))
				mcs |= 1U << i;
		if (mcs != 0) {
			flags |= UWIFI_CDEV_STA_F_HT;
			sta.ht_cap = htole16(ni->ni_htcaps);
			sta.ht_param = ni->ni_ampdu_param;
			sta.ht_mcs = htole32(mcs);
		}
	}
	sta.flags = htole16(flags);
	(void)uwifi_evt(sc, cmd, &sta, sizeof(sta), NULL, 0);
}

static void
uwifi_evt_nak(struct uwifi_softc *sc, int error)
{
	struct uwifi_cdev_nak nak;

	memset(&nak, 0, sizeof(nak));
	nak.err = (int32_t)htole32((uint32_t)error);
	nak.version = htole16(UWIFI_CDEV_VERSION);
	(void)uwifi_evt(sc, UWIFI_CDEV_EVT_NAK, &nak, sizeof(nak), NULL, 0);
}

/* ------------------------------------------------------------------ */
/* helpers                                                             */
/* ------------------------------------------------------------------ */

/* Frequency of a channel, or 0 when the pointer does not name one. */
static u_int
uwifi_chanfreq(const struct ieee80211_channel *c)
{
	if (c == NULL || c == IEEE80211_CHAN_ANYC || c->ic_freq == 0)
		return (0);
	return (c->ic_freq);
}

/*
 * Map the frequency the daemon reports for a received frame back to the
 * IEEE channel number net80211 expects in rxi_chan.  The value is only
 * filled in when the frequency is exactly one of our channels, so a frame
 * from an unexpected frequency is not silently attributed to channel 1.
 */
static uint8_t
uwifi_freq2chan(struct ieee80211com *ic, u_int freq)
{
	u_int chan;

	if (freq == 0)
		return (0);
	chan = ieee80211_mhz2ieee(freq, IEEE80211_CHAN_2GHZ);
	if (chan == 0 || chan > 14)
		return (0);
	if (ic->ic_channels[chan].ic_freq != freq)
		return (0);
	return ((uint8_t)chan);
}

/*
 * The rate hint handed to the daemon, in 0.5 Mbit/s units, or 0 for "let
 * the radio decide".  net80211 keeps ni_txrate as an index into the rates
 * the peer negotiated; this driver has no rate control of its own, so the
 * value is normally the lowest basic rate until a fixed rate is configured
 * with ifconfig(8).  The daemon's firmware rate adaptation treats it as a
 * hint.
 */
static uint16_t
uwifi_txrate(const struct ieee80211_node *ni)
{
	int idx;

	if (ni == NULL || ni->ni_rates.rs_nrates == 0)
		return (0);
	/*
	 * An HT node's ni_txrate is an MCS index (or an index into the 11n
	 * rate set), not an index into the legacy set: mapping it through
	 * ni_rates would hand the radio a rate the peer never negotiated.
	 * Zero means "let the firmware's rate adaptation decide", which is
	 * what the station's own chosen rate is here.
	 */
	if ((ni->ni_flags & IEEE80211_NODE_HT) != 0)
		return (0);
	idx = ni->ni_txrate;
	if (idx < 0)
		idx = 0;
	else if (idx >= ni->ni_rates.rs_nrates)
		idx = ni->ni_rates.rs_nrates - 1;
	return ((uint16_t)(ni->ni_rates.rs_rates[idx] & IEEE80211_RATE_VAL));
}

/* Wake a blocked reader and the EVFILT_READ knotes. */
static void
uwifi_wakeup(struct uwifi_softc *sc)
{
	wakeup(sc);
	knote(&sc->sc_rklist, 0);
}

/* Drop every queued kernel->userspace message; caller holds sc_mtx. */
static void
uwifi_txq_purge(struct uwifi_softc *sc)
{
	MUTEX_ASSERT_LOCKED(&sc->sc_mtx);

	sc->sc_txq_head = sc->sc_txq_tail = sc->sc_txq_count = 0;
}

/* Is there room for another message?  Takes and releases sc_mtx. */
static int
uwifi_txq_room(struct uwifi_softc *sc)
{
	int room;

	mtx_enter(&sc->sc_mtx);
	room = (sc->sc_txq_count < UWIFI_TXQ_MAX);
	mtx_leave(&sc->sc_mtx);
	return (room);
}

/* ------------------------------------------------------------------ */
/* attach                                                              */
/* ------------------------------------------------------------------ */

void
uwifiattach(int count)
{
	struct uwifi_softc *sc;
	struct ieee80211com *ic;
	struct ifnet *ifp;
	int i;

	if (uwifi_sc != NULL)
		return;

	sc = malloc(sizeof(*sc), M_DEVBUF, M_WAITOK | M_ZERO);
	sc->sc_txq_mem = malloc(UWIFI_TXQ_MAX * UWIFI_CDEV_MAX_MSG,
	    M_DEVBUF, M_WAITOK);
	for (i = 0; i < UWIFI_TXQ_MAX; i++)
		sc->sc_txq[i].tm_buf = sc->sc_txq_mem +
		    i * UWIFI_CDEV_MAX_MSG;

	mtx_init(&sc->sc_mtx, IPL_NET);
	klist_init_mutex(&sc->sc_rklist, &sc->sc_mtx);
	mq_init(&sc->sc_rxq, UWIFI_RXQ_MAX, IPL_NET);

	sc->sc_taskq = taskq_create("uwifi", 1, IPL_NET, 0);
	if (sc->sc_taskq == NULL) {
		printf("uwifi: could not create task queue\n");
		goto free;
	}
	task_set(&sc->sc_rx_task, uwifi_rx_task, sc);
	task_set(&sc->sc_scan_task, uwifi_scan_task, sc);
	task_set(&sc->sc_tx_restart_task, uwifi_tx_restart, sc);
	task_set(&sc->sc_cfg_task, uwifi_cfg_task, sc);
	task_set(&sc->sc_stop_task, uwifi_stop_task, sc);
	timeout_set(&sc->sc_scan_to, uwifi_scan_timeout, sc);

	sc->sc_ifp = ifp = &sc->sc_ic.ic_if;
	ic = &sc->sc_ic;

	/*
	 * Static configuration: a 2.4 GHz 802.11b/g/n station.  HT is 20 MHz
	 * single-stream without aggregation or QoS: the userspace radio sends
	 * one MPDU at a time, and A-MPDU is a separate axis (it needs the
	 * block-ack contract, which this wire version does not carry).
	 */
	ic->ic_phytype = IEEE80211_T_OFDM;
	ic->ic_opmode = IEEE80211_M_STA;
	ic->ic_state = IEEE80211_S_INIT;
	ic->ic_caps = IEEE80211_C_SHPREAMBLE | IEEE80211_C_SHSLOT |
	    IEEE80211_C_WEP | IEEE80211_C_RSN;
	/*
	 * HT capabilities are the HT Capabilities element's own bits: short
	 * guard interval on 20 MHz and spatial multiplexing disabled (this
	 * radio transmits from all its chains).  The MCS set is one spatial
	 * stream (MCS 0..7); A-MPDU parameters stay zero because no
	 * aggregation is offered.
	 */
	ic->ic_htcaps = IEEE80211_HTCAP_SGI20 |
	    (IEEE80211_HTCAP_SMPS_DIS << IEEE80211_HTCAP_SMPS_SHIFT);
	ic->ic_htxcaps = 0;
	ic->ic_txbfcaps = 0;
	ic->ic_aselcaps = 0;
	ic->ic_ampdu_params = 0;
	ic->ic_sup_mcs[0] = 0xff;
	ic->ic_tx_mcs_set = IEEE80211_TX_MCS_SET_DEFINED;
	ic->ic_sup_rates[IEEE80211_MODE_11B] = ieee80211_std_rateset_11b;
	ic->ic_sup_rates[IEEE80211_MODE_11G] = ieee80211_std_rateset_11g;
	for (i = 1; i <= 14; i++) {
		ic->ic_channels[i].ic_freq =
		    ieee80211_ieee2mhz(i, IEEE80211_CHAN_2GHZ);
		/*
		 * IEEE80211_CHAN_HT is what makes this an 11n interface at
		 * all: ieee80211_attach() derives the 11N mode from the
		 * channel set, and the mode is what enables HT negotiation
		 * and F_HTON.  Without the flag the driver advertises HT
		 * capabilities that net80211 never uses.
		 */
		ic->ic_channels[i].ic_flags =
		    IEEE80211_CHAN_CCK | IEEE80211_CHAN_OFDM |
		    IEEE80211_CHAN_DYN | IEEE80211_CHAN_2GHZ |
		    IEEE80211_CHAN_HT;
	}

	ifp->if_softc = sc;
	ifp->if_flags = IFF_BROADCAST | IFF_SIMPLEX | IFF_MULTICAST;
	ifp->if_ioctl = uwifi_ioctl;
	ifp->if_start = uwifi_start;
	ifp->if_watchdog = uwifi_watchdog;
	strlcpy(ifp->if_xname, UWIFI_NAME, sizeof(ifp->if_xname));

	ether_fakeaddr(ifp);
	IEEE80211_ADDR_COPY(ic->ic_myaddr, ic->ic_ac.ac_enaddr);

	if_attach(ifp);
	ieee80211_ifattach(ifp);

	/* Override the state transition machine. */
	sc->sc_newstate = ic->ic_newstate;
	ic->ic_newstate = uwifi_newstate;

	ieee80211_media_init(ifp, ieee80211_media_change,
	    ieee80211_media_status);

	/*
	 * ieee80211_node_lateattach() (called from ieee80211_media_init)
	 * allocates ic_bss with ni_chan == IEEE80211_CHAN_ANYC (NULL).
	 * ieee80211_newstate() dereferences ni_chan through
	 * ieee80211_node_abg_mode() on the first INIT->SCAN transition, so
	 * give the BSS node a real channel now, as urtw(4) does.
	 */
	ic->ic_bss->ni_chan = &ic->ic_channels[1];

	uwifi_sc = sc;
	printf("%s: userspace 802.11 bridge, %s\n", ifp->if_xname,
	    UWIFI_CDEV_DEVICE);
	return;

free:
	klist_free(&sc->sc_rklist);
	free(sc->sc_txq_mem, M_DEVBUF, UWIFI_TXQ_MAX * UWIFI_CDEV_MAX_MSG);
	free(sc, M_DEVBUF, sizeof(*sc));
}

/* ------------------------------------------------------------------ */
/* character device                                                    */
/* ------------------------------------------------------------------ */

int
uwifiopen(dev_t dev, int flag, int mode, struct proc *p)
{
	struct uwifi_softc *sc = uwifi_sc;

	if (sc == NULL || minor(dev) != 0)
		return (ENXIO);

	mtx_enter(&sc->sc_mtx);
	if (sc->sc_dev != 0) {
		mtx_leave(&sc->sc_mtx);
		return (EBUSY);
	}
	/* A fresh session starts without a daemon and without a MAC. */
	sc->sc_dev = dev;
	sc->sc_daemon_up = 0;
	sc->sc_mac_known = 0;
	uwifi_txq_purge(sc);
	mtx_leave(&sc->sc_mtx);
	mq_purge(&sc->sc_rxq);

	return (0);
}

int
uwificlose(dev_t dev, int flag, int mode, struct proc *p)
{
	struct uwifi_softc *sc = uwifi_sc;

	if (sc == NULL || minor(dev) != 0)
		return (ENXIO);

	uwifi_daemon_down(sc, dev);
	return (0);
}

/*
 * Read one whole kernel->userspace message.  The message is copied out of
 * the ring under the mutex into a temporary buffer so that uiomove() (which
 * may fault and sleep) never runs with the lock held; the slot is released
 * before the copy-out and a TX restart is scheduled so the send path can
 * refill the ring even if the copy-out is slow.
 */
int
uwifiread(dev_t dev, struct uio *uio, int ioflag)
{
	struct uwifi_softc *sc = uwifi_sc;
	struct uwifi_txmsg *tm;
	uint8_t *buf;
	u_int len;
	int error = 0;

	if (sc == NULL || minor(dev) != 0)
		return (ENXIO);
	if (uio->uio_resid == 0)
		return (0);

	mtx_enter(&sc->sc_mtx);
	for (;;) {
		if (sc->sc_dev != dev) {
			error = EIO;
			goto out;
		}
		if (sc->sc_txq_count != 0)
			break;
		if (ISSET(ioflag, IO_NDELAY)) {
			error = EWOULDBLOCK;
			goto out;
		}
		error = msleep_nsec(sc, &sc->sc_mtx, PZERO | PCATCH,
		    "uwifiread", INFSLP);
		if (error != 0)
			goto out;
	}

	tm = &sc->sc_txq[sc->sc_txq_head];
	len = tm->tm_len;
	if (uio->uio_resid < len) {
		/*
		 * The daemon's buffer is smaller than the message.  Drop the
		 * message: keeping it would make every retry return the same
		 * error.
		 */
		sc->sc_txq_head = (sc->sc_txq_head + 1) % UWIFI_TXQ_MAX;
		sc->sc_txq_count--;
		mtx_leave(&sc->sc_mtx);
		task_add(sc->sc_taskq, &sc->sc_tx_restart_task);
		return (EMSGSIZE);
	}
	buf = malloc(len, M_TEMP, M_NOWAIT);
	if (buf == NULL) {
		error = ENOMEM;
		goto out;
	}
	memcpy(buf, tm->tm_buf, len);
	sc->sc_txq_head = (sc->sc_txq_head + 1) % UWIFI_TXQ_MAX;
	sc->sc_txq_count--;
	mtx_leave(&sc->sc_mtx);

	error = uiomove(buf, len, uio);
	free(buf, M_TEMP, len);
	task_add(sc->sc_taskq, &sc->sc_tx_restart_task);
	return (error);

out:
	mtx_leave(&sc->sc_mtx);
	return (error);
}

/* Consume and discard the rest of a rejected message. */
static int
uwifi_discard(struct uio *uio)
{
	uint8_t buf[64];
	u_int n;
	int error;

	while (uio->uio_resid > 0) {
		n = ulmin(uio->uio_resid, sizeof(buf));
		error = uiomove(buf, n, uio);
		if (error != 0)
			return (error);
	}
	return (0);
}

/*
 * Write one command from the daemon.  One write(2) is exactly one message:
 * the length in the header must match the number of bytes offered and every
 * fixed payload must fit.  The daemon must be prepared for a short write or
 * an error when it hands us a malformed message.
 */
int
uwifiwrite(dev_t dev, struct uio *uio, int ioflag)
{
	struct uwifi_softc *sc = uwifi_sc;
	struct uwifi_cdev_hdr hdr;
	struct uwifi_cdev_attach att;
	struct uwifi_cdev_rx rx;
	struct uwifi_cdev_tx_done done;
	struct uwifi_cdev_echo echo;
	struct uwifi_cdev_echo out;
	struct ifnet *ifp;
	struct m_tag *mt;
	struct uwifi_rxinfo *ri;
	struct mbuf *m;
	size_t msglen, flen;
	uint8_t *data;
	int error;

	if (sc == NULL || minor(dev) != 0 || sc->sc_dev != dev)
		return (ENXIO);
	ifp = sc->sc_ifp;

	msglen = uio->uio_resid;
	if (msglen < sizeof(hdr) || msglen > UWIFI_CDEV_MAX_MSG)
		return (EMSGSIZE);
	error = uiomove(&hdr, sizeof(hdr), uio);
	if (error != 0)
		return (error);
	if (letoh32(hdr.magic) != UWIFI_CDEV_MAGIC)
		return (EINVAL);
	if (letoh32(hdr.len) != msglen)
		return (EMSGSIZE);
	if (letoh16(hdr.version) != UWIFI_CDEV_VERSION) {
		uwifi_evt_nak(sc, -EPROTONOSUPPORT);
		return (uwifi_discard(uio));
	}

	switch (letoh16(hdr.type)) {
	case UWIFI_CDEV_CMD_ATTACH:
		if (uio->uio_resid != sizeof(att))
			return (EMSGSIZE);
		error = uiomove(&att, sizeof(att), uio);
		if (error != 0)
			return (error);
		if (letoh16(att.version) != UWIFI_CDEV_VERSION) {
			uwifi_evt_nak(sc, -EPROTONOSUPPORT);
			return (0);
		}
		uwifi_attach_daemon(sc, &att, att.mac);
		return (0);

	case UWIFI_CDEV_CMD_DETACH:
		if (uio->uio_resid != 0)
			return (EMSGSIZE);
		uwifi_daemon_down(sc, 0);
		return (0);

	case UWIFI_CDEV_CMD_RX:
		if (uio->uio_resid < sizeof(rx))
			return (EMSGSIZE);
		error = uiomove(&rx, sizeof(rx), uio);
		if (error != 0)
			return (error);
		flen = uio->uio_resid;
		if (letoh16(rx.len) != flen ||
		    flen < sizeof(struct ieee80211_frame) ||
		    flen > UWIFI_CDEV_MAX_FRAME || flen > MCLBYTES) {
			/*
			 * net80211 wants the MPDU contiguous in one mbuf and
			 * OpenBSD has no jumbo clusters, so the hard input
			 * limit is MCLBYTES (2048).  A legacy 2.4 GHz MPDU
			 * carrying a 1500 byte MSDU is ~1532 bytes including
			 * the CCMP header and MIC, so this only rejects
			 * aggregated or oversized frames.
			 */
			ifp->if_ierrors++;
			sc->sc_rx_drop++;
			return (uwifi_discard(uio));
		}
		MGETHDR(m, M_NOWAIT, MT_DATA);
		if (m == NULL)
			return (ENOMEM);
		if (flen > MHLEN) {
			MCLGET(m, M_NOWAIT);
			if ((m->m_flags & M_EXT) == 0) {
				m_freem(m);
				return (ENOMEM);
			}
		}
		error = uiomove(mtod(m, void *), flen, uio);
		if (error != 0) {
			m_freem(m);
			return (error);
		}
		m->m_pkthdr.len = m->m_len = (int)flen;
		mt = m_tag_get(UWIFI_M_TAG_RXINFO, sizeof(*ri), M_NOWAIT);
		if (mt == NULL) {
			m_freem(m);
			return (ENOMEM);
		}
		ri = (struct uwifi_rxinfo *)(mt + 1);
		ri->ri_rssi = rx.rssi;
		ri->ri_freq = letoh16(rx.freq);
		m_tag_prepend(m, mt);
		if (mq_enqueue(&sc->sc_rxq, m) != 0) {
			m_freem(m);
			ifp->if_ierrors++;
			sc->sc_rx_drop++;
			return (ENOBUFS);
		}
		task_add(sc->sc_taskq, &sc->sc_rx_task);
		return (0);

	case UWIFI_CDEV_CMD_TX_DONE:
		if (uio->uio_resid != sizeof(done))
			return (EMSGSIZE);
		error = uiomove(&done, sizeof(done), uio);
		if (error != 0)
			return (error);
		/*
		 * The frame and the node reference were released when the
		 * MPDU was handed to the daemon, so a completion has no
		 * ownership to unwind; it is counted for bring-up only.
		 */
		sc->sc_tx_done++;
		return (0);

	case UWIFI_CDEV_CMD_ECHO:
		if (uio->uio_resid < sizeof(echo))
			return (EMSGSIZE);
		error = uiomove(&echo, sizeof(echo), uio);
		if (error != 0)
			return (error);
		flen = uio->uio_resid;
		if (letoh16(echo.len) != flen)
			return (EMSGSIZE);
		if (flen > UWIFI_CDEV_MAX_MSG - UWIFI_CDEV_HDR_LEN -
		    sizeof(out))
			return (EMSGSIZE);
		data = NULL;
		if (flen != 0) {
			data = malloc(flen, M_TEMP, M_WAITOK);
			error = uiomove(data, flen, uio);
			if (error != 0) {
				free(data, M_TEMP, flen);
				return (error);
			}
		}
		memset(&out, 0, sizeof(out));
		out.seq = echo.seq;
		out.len = htole16((uint16_t)flen);
		error = uwifi_evt(sc, UWIFI_CDEV_EVT_ECHO, &out,
		    sizeof(out), data, flen);
		if (data != NULL)
			free(data, M_TEMP, flen);
		return (error);

	default:
		(void)uwifi_discard(uio);
		return (EINVAL);
	}
}

int
uwifiioctl(dev_t dev, u_long cmd, caddr_t data, int flag, struct proc *p)
{
	struct uwifi_softc *sc = uwifi_sc;

	(void)data;
	if (sc == NULL || minor(dev) != 0)
		return (ENXIO);

	/*
	 * No private ioctl is needed: the protocol runs over read/write.
	 * ENOTTY makes ifconfig(8) and friends fall back to their usual
	 * behaviour on a character device.
	 */
	return (ENOTTY);
}

int
uwifikqfilter(dev_t dev, struct knote *kn)
{
	struct uwifi_softc *sc = uwifi_sc;

	if (sc == NULL || minor(dev) != 0 || sc->sc_dev != dev)
		return (ENXIO);
	if (kn->kn_filter != EVFILT_READ)
		return (EINVAL);

	kn->kn_fop = &uwifiread_filtops;
	kn->kn_hook = sc;
	klist_insert(&sc->sc_rklist, kn);

	return (0);
}

void
filt_uwifirdetach(struct knote *kn)
{
	struct uwifi_softc *sc = kn->kn_hook;

	klist_remove(&sc->sc_rklist, kn);
}

int
filt_uwifiread(struct knote *kn, long hint)
{
	struct uwifi_softc *sc = kn->kn_hook;

	MUTEX_ASSERT_LOCKED(&sc->sc_mtx);

	kn->kn_data = (sc->sc_txq_count != 0) ?
	    sc->sc_txq[sc->sc_txq_head].tm_len : 0;
	return (kn->kn_data != 0);
}

int
filt_uwifimodify(struct kevent *kev, struct knote *kn)
{
	struct uwifi_softc *sc = kn->kn_hook;
	int active;

	mtx_enter(&sc->sc_mtx);
	active = knote_modify(kev, kn);
	mtx_leave(&sc->sc_mtx);

	return (active);
}

int
filt_uwifiprocess(struct knote *kn, struct kevent *kev)
{
	struct uwifi_softc *sc = kn->kn_hook;
	int active;

	mtx_enter(&sc->sc_mtx);
	active = knote_process(kn, kev);
	mtx_leave(&sc->sc_mtx);

	return (active);
}

/* ------------------------------------------------------------------ */
/* daemon session                                                      */
/* ------------------------------------------------------------------ */

/*
 * The daemon told us its MAC and its message limit.  Replay the radio
 * state when the interface is already running (a reconnecting daemon must
 * end up with the same channel/state as a freshly brought up one).  The
 * lladdr may only change while the interface is down; the userspace side
 * gets a NAK instead of a silent no-op.
 */
static void
uwifi_attach_daemon(struct uwifi_softc *sc,
    const struct uwifi_cdev_attach *att, const uint8_t *mac)
{
	struct ieee80211com *ic = &sc->sc_ic;
	struct ifnet *ifp = sc->sc_ifp;
	struct uwifi_cdev_ack ack;
	uint16_t max_msg;
	int error;

	if (ETHER_IS_MULTICAST(mac) ||
	    IEEE80211_ADDR_EQ(mac, etheranyaddr)) {
		uwifi_evt_nak(sc, -EINVAL);
		return;
	}

	max_msg = letoh16(att->max_msg);
	if (max_msg == 0 || max_msg > UWIFI_CDEV_MAX_MSG)
		max_msg = UWIFI_CDEV_MAX_MSG;

	mtx_enter(&sc->sc_mtx);
	error = 0;
	if (ISSET(ifp->if_flags, IFF_RUNNING) &&
	    !IEEE80211_ADDR_EQ(sc->sc_mac, mac))
		error = EBUSY;
	if (error == 0) {
		sc->sc_max_msg = max_msg;
		IEEE80211_ADDR_COPY(sc->sc_mac, mac);
		sc->sc_mac_known = 1;
		sc->sc_daemon_up = 1;
		/* invalidate a stop task queued by a previous session */
		sc->sc_gen++;
	}
	mtx_leave(&sc->sc_mtx);
	if (error != 0) {
		uwifi_evt_nak(sc, -error);
		return;
	}

	NET_LOCK();
	error = if_setlladdr(ifp, mac);
	if (error == 0)
		IEEE80211_ADDR_COPY(ic->ic_myaddr, mac);
	NET_UNLOCK();
	if (error != 0) {
		mtx_enter(&sc->sc_mtx);
		sc->sc_daemon_up = 0;
		sc->sc_mac_known = 0;
		mtx_leave(&sc->sc_mtx);
		uwifi_evt_nak(sc, -error);
		return;
	}

	printf("%s: daemon attached, mac %s\n", ifp->if_xname,
	    ether_sprintf((u_char *)mac));

	memset(&ack, 0, sizeof(ack));
	ack.version = htole16(UWIFI_CDEV_VERSION);
	IEEE80211_ADDR_COPY(ack.mac, mac);
	(void)uwifi_evt(sc, UWIFI_CDEV_EVT_ACK, &ack, sizeof(ack), NULL, 0);
	uwifi_evt_vif(sc, UWIFI_CDEV_VIF_STA, mac);

	task_add(sc->sc_taskq, &sc->sc_cfg_task);
}

/*
 * Tear the session down: stop feeding the daemon, drop queued frames and
 * queued messages, then let the taskq (which runs with the kernel lock and
 * can therefore touch net80211) put the interface back into INIT.  dev is
 * 0 for an explicit DETACH command and the open device for close(2).
 *
 * This runs from cdev entry points, and those must not wait for the taskq:
 * write(2)/read(2) are NOLOCK syscalls (syscalls.master) so they do not
 * hold the kernel lock, while close(2) reaches d_close with it held
 * (vn_closefile), and a non-MPSAFE taskq worker needs the kernel lock to
 * run.  The softc is static and never freed, so nothing here has a
 * lifetime reason to wait.  Ordering is instead preserved by giving every
 * daemon session a generation: the queued stop task only acts if the
 * interface still belongs to the session that went away.
 */
static void
uwifi_daemon_down(struct uwifi_softc *sc, dev_t dev)
{
	struct ifnet *ifp = sc->sc_ifp;

	mtx_enter(&sc->sc_mtx);
	if (dev != 0) {
		if (sc->sc_dev != dev) {
			mtx_leave(&sc->sc_mtx);
			return;
		}
		sc->sc_dev = 0;
	}
	sc->sc_daemon_up = 0;
	sc->sc_mac_known = 0;
	sc->sc_stop_gen = sc->sc_gen;
	uwifi_txq_purge(sc);
	mtx_leave(&sc->sc_mtx);

	mq_purge(&sc->sc_rxq);
	uwifi_wakeup(sc);
	task_add(sc->sc_taskq, &sc->sc_stop_task);

	if (dev != 0)
		printf("%s: daemon closed (evt %u tx %u rx %u drops, %u tx done)\n",
		    ifp->if_xname, sc->sc_evt_drop, sc->sc_tx_drop,
		    sc->sc_rx_drop, sc->sc_tx_done);
}

static void
uwifi_cfg_task(void *arg)
{
	struct uwifi_softc *sc = arg;
	struct ieee80211com *ic = &sc->sc_ic;
	struct ifnet *ifp = sc->sc_ifp;
	u_int freq;
	int s;

	s = splnet();
	if (!sc->sc_daemon_up) {
		splx(s);
		return;
	}
	if (!ISSET(ifp->if_flags, IFF_RUNNING)) {
		splx(s);
		return;
	}

	/* A reconnecting daemon lost the radio state: replay it. */
	uwifi_evt_simple(sc, UWIFI_CDEV_EVT_START);
	freq = uwifi_chanfreq(ic->ic_bss->ni_chan);
	if (freq != 0)
		uwifi_evt_chan(sc, UWIFI_CDEV_EVT_SET_CHANNEL, freq, 0);
	switch (ic->ic_state) {
	case IEEE80211_S_RUN:
		uwifi_evt_sta(sc, UWIFI_CDEV_EVT_STA_ADD, ic->ic_bss);
		uwifi_evt_bss(sc, UWIFI_CDEV_STATE_RUN,
		    (uint16_t)(ic->ic_bss->ni_associd & 0x3fff));
		break;
	case IEEE80211_S_SCAN:
		uwifi_evt_simple(sc, UWIFI_CDEV_EVT_SCAN_START);
		uwifi_evt_bss(sc, 1, 0);
		if (freq != 0) {
			uwifi_evt_chan(sc, UWIFI_CDEV_EVT_SCAN_CHAN, freq,
			    UWIFI_SCAN_DWELL);
			/*
			 * A scan that was in progress when the daemon went
			 * away has no dwell timer left; resume it.
			 */
			timeout_add_msec(&sc->sc_scan_to, UWIFI_SCAN_DWELL);
		}
		break;
	case IEEE80211_S_INIT:
		uwifi_evt_bss(sc, 0, 0);
		break;
	default:
		break;
	}

	/*
	 * Frames may have been left on the send queue by start() while the
	 * daemon was away; the ring is empty again, so restart the output.
	 */
	ifq_clr_oactive(&ifp->if_snd);
	if_start(ifp);
	splx(s);
}

static void
uwifi_stop_task(void *arg)
{
	struct uwifi_softc *sc = arg;
	struct ifnet *ifp = sc->sc_ifp;
	int stale, s;

	mtx_enter(&sc->sc_mtx);
	stale = (sc->sc_stop_gen != sc->sc_gen);
	mtx_leave(&sc->sc_mtx);
	if (stale)
		return;		/* a newer daemon session owns the interface */

	s = splnet();
	timeout_del(&sc->sc_scan_to);
	if (ISSET(ifp->if_flags, IFF_RUNNING)) {
		CLR(ifp->if_flags, IFF_RUNNING);
		ifq_clr_oactive(&ifp->if_snd);
		ieee80211_new_state(&sc->sc_ic, IEEE80211_S_INIT, -1);
	}
	ifq_purge(&ifp->if_snd);
	splx(s);
}

/* ------------------------------------------------------------------ */
/* ifnet entry points                                                  */
/* ------------------------------------------------------------------ */

static void
uwifi_init(struct ifnet *ifp)
{
	struct uwifi_softc *sc = ifp->if_softc;
	struct ieee80211com *ic = &sc->sc_ic;

	ifp->if_flags |= IFF_RUNNING;
	ifq_clr_oactive(&ifp->if_snd);

	uwifi_evt_simple(sc, UWIFI_CDEV_EVT_START);
	ieee80211_new_state(ic, IEEE80211_S_SCAN, -1);
}

static void
uwifi_stop(struct ifnet *ifp)
{
	struct uwifi_softc *sc = ifp->if_softc;
	struct ieee80211com *ic = &sc->sc_ic;

	timeout_del(&sc->sc_scan_to);
	ifp->if_flags &= ~IFF_RUNNING;
	ifq_clr_oactive(&ifp->if_snd);

	uwifi_evt_simple(sc, UWIFI_CDEV_EVT_STOP);
	ieee80211_new_state(ic, IEEE80211_S_INIT, -1);
	ifq_purge(&ifp->if_snd);
}

int
uwifi_ioctl(struct ifnet *ifp, u_long cmd, caddr_t data)
{
	struct uwifi_softc *sc = ifp->if_softc;
	struct ieee80211com *ic = &sc->sc_ic;
	struct ifreq *ifr = (struct ifreq *)data;
	int error = 0;
	int s;

	s = splnet();
	switch (cmd) {
	case SIOCSIFADDR:
		SET(ifp->if_flags, IFF_UP);
		/* FALLTHROUGH */
	case SIOCSIFFLAGS:
		if (ISSET(ifp->if_flags, IFF_UP)) {
			if (!ISSET(ifp->if_flags, IFF_RUNNING)) {
				/*
				 * The radio lives in userspace: refuse to
				 * come up until the daemon has attached and
				 * told us the chip's MAC address.
				 */
				if (!sc->sc_daemon_up || !sc->sc_mac_known) {
					error = ENXIO;
					break;
				}
				uwifi_init(ifp);
			}
		} else if (ISSET(ifp->if_flags, IFF_RUNNING)) {
			uwifi_stop(ifp);
		}
		break;

	case SIOCSIFLLADDR:
		if (ISSET(ifp->if_flags, IFF_UP)) {
			error = EBUSY;
			break;
		}
		IEEE80211_ADDR_COPY(ic->ic_myaddr, ifr->ifr_addr.sa_data);
		break;

	default:
		error = ieee80211_ioctl(ifp, cmd, data);
		break;
	}

	if (error == ENETRESET) {
		if ((ifp->if_flags & (IFF_UP | IFF_RUNNING)) ==
		    (IFF_UP | IFF_RUNNING)) {
			uwifi_stop(ifp);
			uwifi_init(ifp);
		}
		error = 0;
	}
	splx(s);

	return (error);
}

void
uwifi_watchdog(struct ifnet *ifp)
{
	ieee80211_watchdog(ifp);
}

/*
 * Queue one MPDU for the daemon.  k is the software cipher selected above;
 * the frame handed in is still plaintext.  Ownership: on success the mbuf
 * and the node reference are released by the caller-visible contract below
 * (net80211 gave both to the driver), so start() frees them right after the
 * message has been copied into the ring.
 */
static int
uwifi_tx_compress(struct uwifi_softc *sc, struct mbuf *m,
    struct ieee80211_node *ni, uint16_t flags)
{
	struct uwifi_cdev_tx tx;
	uint16_t max_frame;

	max_frame = sc->sc_max_msg;
	if (max_frame == 0 || max_frame > UWIFI_CDEV_MAX_MSG)
		max_frame = UWIFI_CDEV_MAX_MSG;
	if (m->m_pkthdr.len + UWIFI_CDEV_HDR_LEN + sizeof(tx) > max_frame)
		return (EMSGSIZE);

	memset(&tx, 0, sizeof(tx));
	sc->sc_cookie++;
	tx.cookie = htole64(sc->sc_cookie);
	tx.flags = htole16(flags);
	tx.rate = htole16(uwifi_txrate(ni));
	tx.len = htole16((uint16_t)m->m_pkthdr.len);
	tx.tid = htole16(0);		/* legacy 11b/g: no QoS */

	return (uwifi_evt_mbuf(sc, UWIFI_CDEV_EVT_TX, &tx, sizeof(tx), m));
}

void
uwifi_start(struct ifnet *ifp)
{
	struct uwifi_softc *sc = ifp->if_softc;
	struct ieee80211com *ic = &sc->sc_ic;
	struct ieee80211_node *ni;
	struct ieee80211_key *k;
	struct ieee80211_frame *wh;
	struct mbuf *m;
	uint16_t flags;
	int error;

	splassert(IPL_NET);

	if (!ISSET(ifp->if_flags, IFF_RUNNING) || !sc->sc_daemon_up) {
		ifq_set_oactive(&ifp->if_snd);
		return;
	}

	for (;;) {
		/*
		 * Do not take a management frame off ic_mgtq unless a ring
		 * slot is free: management frames must not be dropped by ring
		 * pressure (a lost AUTH or ASSOC stalls the join).
		 */
		if (!uwifi_txq_room(sc)) {
			ifq_set_oactive(&ifp->if_snd);
			break;
		}

		/* Management frames first. */
		m = mq_dequeue(&ic->ic_mgtq);
		if (m != NULL) {
			ni = m->m_pkthdr.ph_cookie;
			if (m->m_pkthdr.len < sizeof(*wh) ||
			    m->m_pkthdr.len > UWIFI_CDEV_MAX_FRAME) {
				ieee80211_release_node(ic, ni);
				m_freem(m);
				ifp->if_oerrors++;
				continue;
			}
			wh = mtod(m, struct ieee80211_frame *);
			flags = UWIFI_CDEV_TX_F_MGMT;
			if (IEEE80211_IS_MULTICAST(wh->i_addr1))
				flags |= UWIFI_CDEV_TX_F_NOACK;
			if (uwifi_tx_compress(sc, m, ni, flags) != 0) {
				ieee80211_release_node(ic, ni);
				m_freem(m);
				ifp->if_oerrors++;
				ifq_set_oactive(&ifp->if_snd);
				break;
			}
			ieee80211_release_node(ic, ni);
			m_freem(m);
			ifp->if_timer = 1;
			continue;
		}

		if (ic->ic_state != IEEE80211_S_RUN)
			break;

		/* Encapsulate and send data frames. */
		m = ifq_dequeue(&ifp->if_snd);
		if (m == NULL)
			break;
		m = ieee80211_encap(ifp, m, &ni);
		if (m == NULL)
			continue;

		wh = mtod(m, struct ieee80211_frame *);
		if (ISSET(wh->i_fc[1], IEEE80211_FC1_PROTECTED)) {
			/*
			 * Software crypto: net80211 builds the CCMP header,
			 * encrypts the payload and appends the MIC.  There is
			 * no hardware key offload here, so keys never leave
			 * the kernel.  On failure ieee80211_encrypt() has
			 * already freed the mbuf.
			 */
			k = ieee80211_get_txkey(ic, wh, ni);
			m = ieee80211_encrypt(ic, m, k);
			if (m == NULL) {
				ieee80211_release_node(ic, ni);
				ifp->if_oerrors++;
				continue;
			}
			wh = mtod(m, struct ieee80211_frame *);
		}

		flags = 0;
		if (IEEE80211_IS_MULTICAST(wh->i_addr1))
			flags |= UWIFI_CDEV_TX_F_NOACK;
		error = uwifi_tx_compress(sc, m, ni, flags);
		if (error != 0) {
			ieee80211_release_node(ic, ni);
			m_freem(m);
			ifp->if_oerrors++;
			sc->sc_tx_drop++;
			ifq_set_oactive(&ifp->if_snd);
			break;
		}
		ieee80211_release_node(ic, ni);
		m_freem(m);
		ifp->if_timer = 1;
	}
}

/*
 * Runs when the daemon has consumed a message: a ring slot is free again,
 * restart the output queue that start() paused.
 */
static void
uwifi_tx_restart(void *arg)
{
	struct uwifi_softc *sc = arg;
	struct ifnet *ifp = sc->sc_ifp;
	int s;

	s = splnet();
	if (ISSET(ifp->if_flags, IFF_RUNNING)) {
		ifq_clr_oactive(&ifp->if_snd);
		if_start(ifp);
	}
	splx(s);
}

/* ------------------------------------------------------------------ */
/* state machine and scan                                              */
/* ------------------------------------------------------------------ */

/*
 * Mirror the net80211 state machine onto the tunnel.  The daemon owns the
 * radio, so it needs to know which channel to tune to while scanning, when
 * the scan ended and when the station is associated.  The saved handler is
 * always called last: it is the one that actually drives net80211, and for
 * the first SCAN transition it is what causes the channel hop that produces
 * the nested SCAN -> SCAN call carrying the channel we must tune to.
 */
static int
uwifi_newstate(struct ieee80211com *ic, enum ieee80211_state nstate, int arg)
{
	struct uwifi_softc *sc = ic->ic_softc;
	enum ieee80211_state ostate = ic->ic_state;
	u_int freq;

	if (!sc->sc_daemon_up)
		return (sc->sc_newstate(ic, nstate, arg));

	if (nstate == IEEE80211_S_SCAN) {
		if (ostate != IEEE80211_S_SCAN) {
			/* scan begins; the first channel hop follows below */
			uwifi_evt_simple(sc, UWIFI_CDEV_EVT_SCAN_START);
			uwifi_evt_bss(sc, 1, 0);
		} else {
			/* a channel hop: tune and dwell */
			freq = uwifi_chanfreq(ic->ic_bss->ni_chan);
			if (freq != 0) {
				uwifi_evt_chan(sc, UWIFI_CDEV_EVT_SCAN_CHAN,
				    freq, UWIFI_SCAN_DWELL);
				timeout_add_msec(&sc->sc_scan_to,
				    UWIFI_SCAN_DWELL);
			}
		}
	} else if (ostate == IEEE80211_S_SCAN) {
		timeout_del(&sc->sc_scan_to);
		uwifi_evt_simple(sc, UWIFI_CDEV_EVT_SCAN_END);
	}

	switch (nstate) {
	case IEEE80211_S_INIT:
		uwifi_evt_bss(sc, 0, 0);
		uwifi_evt_sta(sc, UWIFI_CDEV_EVT_STA_REMOVE, ic->ic_bss);
		break;
	case IEEE80211_S_AUTH:
	case IEEE80211_S_RUN:
		freq = uwifi_chanfreq(ic->ic_bss->ni_chan);
		if (freq != 0)
			uwifi_evt_chan(sc, UWIFI_CDEV_EVT_SET_CHANNEL, freq,
			    0);
		if (nstate == IEEE80211_S_RUN) {
			/*
			 * The peer's capabilities first, then the association:
			 * the userspace driver's station record has to exist
			 * before the first frame that names it goes down.
			 */
			uwifi_evt_sta(sc, UWIFI_CDEV_EVT_STA_ADD, ic->ic_bss);
			uwifi_evt_bss(sc, UWIFI_CDEV_STATE_RUN,
			    (uint16_t)(ic->ic_bss->ni_associd & 0x3fff));
		}
		break;
	default:
		break;
	}

	return (sc->sc_newstate(ic, nstate, arg));
}

/*
 * The scan dwell expired.  This runs in softclock context, where net80211
 * must not be entered, so only a task is scheduled; the task runs on the
 * driver's non-MPSAFE taskq (kernel lock held) and hops to the next channel.
 */
static void
uwifi_scan_timeout(void *arg)
{
	struct uwifi_softc *sc = arg;

	task_add(sc->sc_taskq, &sc->sc_scan_task);
}

static void
uwifi_scan_task(void *arg)
{
	struct uwifi_softc *sc = arg;
	struct ieee80211com *ic = &sc->sc_ic;
	int s;

	s = splnet();
	if (sc->sc_daemon_up && ic->ic_state == IEEE80211_S_SCAN)
		ieee80211_next_scan(&ic->ic_if);
	splx(s);
}

/* ------------------------------------------------------------------ */
/* receive path                                                        */
/* ------------------------------------------------------------------ */

/*
 * Drain the receive queue into net80211.  This is the only place where
 * received frames enter the stack; the cdev write path just copies the
 * MPDU and schedules this task.  Software decrypt happens inside
 * ieee80211_inputm(), which is why rxi_flags is left 0.
 */
static void
uwifi_rx_task(void *arg)
{
	struct uwifi_softc *sc = arg;
	struct ieee80211com *ic = &sc->sc_ic;
	struct ifnet *ifp = &ic->ic_if;
	struct mbuf_list ml = MBUF_LIST_INITIALIZER();
	struct ieee80211_rxinfo rxi;
	struct uwifi_rxinfo *ri;
	struct ieee80211_frame *wh;
	struct ieee80211_node *ni;
	struct m_tag *mt;
	struct mbuf *m;
	uint8_t chan;
	int s;

	s = splnet();
	while ((m = mq_dequeue(&sc->sc_rxq)) != NULL) {
		/*
		 * The daemon went away between queueing this frame and this
		 * task running: the frame belongs to a dead session.
		 */
		if (!sc->sc_daemon_up || sc->sc_dev == 0) {
			m_freem(m);
			continue;
		}
		mt = m_tag_find(m, UWIFI_M_TAG_RXINFO, NULL);
		if (mt == NULL) {
			m_freem(m);
			continue;
		}
		ri = (struct uwifi_rxinfo *)(mt + 1);
		wh = mtod(m, struct ieee80211_frame *);

		ni = ieee80211_find_rxnode(ic, wh);
		memset(&rxi, 0, sizeof(rxi));
		rxi.rxi_rssi = ri->ri_rssi;
		chan = uwifi_freq2chan(ic, ri->ri_freq);
		if (chan != 0)
			rxi.rxi_chan = chan;
		m_tag_delete(m, mt);

		ieee80211_inputm(ifp, m, ni, &rxi, &ml);
		ieee80211_release_node(ic, ni);
	}
	splx(s);

	/*
	 * if_input() hands the decapsulated ethernet frames to the stack; it
	 * takes the network lock itself, so it must run outside splnet().
	 */
	if_input(ifp, &ml);
}