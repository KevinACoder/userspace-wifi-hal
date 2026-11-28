/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * if_uwifi -- a virtual net80211 radio whose MPDUs travel over generic
 * netlink to a userspace daemon that owns the real RTL8821CU through the
 * BSD-3 userspace HAL (rtw88 + libusb).
 *
 * Kernel side of the bridge:
 *
 *   net80211 (wlan0)  --ic_transmit/ic_raw_xmit-->  uwifi genl "TX" event
 *   uwifi genl "RX" command  -->  ieee80211_input_all()  --> net80211
 *   uwifi genl "TX_DONE"     -->  ieee80211_tx_complete()
 *
 * The driver presents one wlandev, "uwifi0" (sysctl net.wlan.devices).  Scan,
 * association, rate control and the WPA2 state machine stay in net80211; the
 * daemon is only the radio (the HAL does the USB, firmware, channel tuning
 * and MPDU TX/RX).  Crypto stays in net80211 too
 * (ieee80211_set_software_ciphers), so the daemon only ever sees the MPDUs
 * net80211 wants on air / hands up.
 *
 * No TAP, no LinuxKPI, no second wireless stack.
 */
#include <sys/param.h>
#include <sys/kernel.h>
#include <sys/mbuf.h>
#include <sys/module.h>
#include <sys/mutex.h>
#include <sys/queue.h>
#include <sys/socket.h>
#include <sys/systm.h>
#include <sys/taskqueue.h>

#include <net/if.h>
#include <net/if_media.h>
#include <net/ethernet.h>

#include <net80211/ieee80211_var.h>
#include <net80211/ieee80211_ioctl.h>
#include <net80211/ieee80211_proto.h>

#include <netlink/netlink.h>
#include <netlink/netlink_ctl.h>
#include <netlink/netlink_generic.h>

#include "uwifi_genl.h"

#define UWIFI_TXQ_MAX		128
#define UWIFI_FRAME_MAX		2400

struct uwifi_tx {
	uint64_t		cookie;
	struct mbuf		*m;
	struct ieee80211_node	*ni;
	int			raw;
	TAILQ_ENTRY(uwifi_tx)	next;
};

struct uwifi_rx {
	struct mbuf		*m;
	int			rssi;
	int			nf;
	STAILQ_ENTRY(uwifi_rx)	next;
};

struct uwifi_softc {
	struct ieee80211com	ic;
	struct mtx		sc_mtx;
	uint16_t		genl_family;
	uint32_t		genl_group;
	int			daemon_up;
	int			running;
	int			(*default_newstate)(struct ieee80211vap *,
				    enum ieee80211_state, int);
	uint8_t			mac[6];
	uint64_t		cookie;
	TAILQ_HEAD(, uwifi_tx)	txq;
	int			ntx;
	STAILQ_HEAD(, uwifi_rx)	rxq;
	struct task		rx_task;
};

static struct uwifi_softc uwifi_sc;

static void uwifi_parent(struct ieee80211com *);
static int uwifi_wme_update(struct ieee80211com *);
static void uwifi_getradiocaps(struct ieee80211com *, int, int *,
    struct ieee80211_channel[]);
static int uwifi_transmit(struct ieee80211com *, struct mbuf *);
static int uwifi_raw_xmit(struct ieee80211_node *, struct mbuf *,
    const struct ieee80211_bpf_params *);
static void uwifi_scan_start(struct ieee80211com *);
static void uwifi_scan_end(struct ieee80211com *);
static void uwifi_set_channel(struct ieee80211com *);
static void uwifi_rx_task(void *, int);
static struct ieee80211vap *uwifi_vap_create(struct ieee80211com *,
    const char[IFNAMSIZ], int, enum ieee80211_opmode, int,
    const uint8_t[IEEE80211_ADDR_LEN], const uint8_t[IEEE80211_ADDR_LEN]);
static void uwifi_vap_delete(struct ieee80211vap *);
static int uwifi_newstate(struct ieee80211vap *, enum ieee80211_state, int);

/* ------------------------------------------------------------------ */
/* generic netlink events: kernel -> daemon                            */
/* ------------------------------------------------------------------ */

static struct nl_writer *
uwifi_evt_begin(struct uwifi_softc *sc, uint8_t cmd, struct nl_writer *nw,
    uint32_t payload)
{
	uint32_t total = GENL_HDRLEN + payload;
	struct genlmsghdr *ghdr;

	if (!nl_writer_group(nw, NLMSG_LARGE + total, NETLINK_GENERIC,
	    sc->genl_group, 0, false))
		return (NULL);
	if (!nlmsg_add(nw, 0, 0, sc->genl_family, 0, total)) {
		nlmsg_abort(nw);
		return (NULL);
	}
	ghdr = nlmsg_reserve_data_raw(nw, GENL_HDRLEN);
	if (ghdr == NULL) {
		nlmsg_abort(nw);
		return (NULL);
	}
	ghdr->cmd = cmd;
	ghdr->version = UWIFI_GENL_VERSION;
	ghdr->reserved = 0;
	return (nw);
}

static void
uwifi_evt_end(struct nl_writer *nw)
{
	nlmsg_end(nw);
	nlmsg_flush(nw);
}

static void
uwifi_evt_tx(struct uwifi_softc *sc, struct mbuf *m, uint64_t cookie,
    uint32_t flags, uint16_t rate, uint16_t seq)
{
	struct nl_writer nw;
	struct nl_writer *w;
	uint32_t len = m->m_pkthdr.len;
	uint32_t payload;
	uint8_t *buf;
	int error;

	(void)error;
	if (len > UWIFI_FRAME_MAX || len == 0)
		return;
	payload = 16 + len;	/* frame + cookie + flags + rate + seq */
	w = uwifi_evt_begin(sc, UWIFI_EVT_TX, &nw,
	    payload + 5 * (NLA_HDRLEN + 8));
	if (w == NULL)
		return;
	buf = malloc(len, M_TEMP, M_NOWAIT);
	if (buf == NULL) {
		nlmsg_abort(w);
		return;
	}
	m_copydata(m, 0, len, buf);
	nlattr_add(w, UWIFI_ATTR_FRAME, len, buf);
	nlattr_add_u64(w, UWIFI_ATTR_COOKIE, cookie);
	nlattr_add_u32(w, UWIFI_ATTR_FLAGS, flags);
	nlattr_add_u16(w, UWIFI_ATTR_RATE, rate);
	nlattr_add_u16(w, UWIFI_ATTR_SEQ, seq);
	free(buf, M_TEMP);
	uwifi_evt_end(w);
}

static void
uwifi_evt_simple(struct uwifi_softc *sc, uint8_t cmd)
{
	struct nl_writer nw;
	struct nl_writer *w;

	w = uwifi_evt_begin(sc, cmd, &nw, 0);
	if (w != NULL)
		uwifi_evt_end(w);
}

static void
uwifi_evt_channel(struct uwifi_softc *sc, uint8_t cmd, uint32_t freq,
    uint32_t dwell)
{
	struct nl_writer nw;
	struct nl_writer *w;

	w = uwifi_evt_begin(sc, cmd, &nw, 8 + 2 * (NLA_HDRLEN + 8));
	if (w == NULL)
		return;
	nlattr_add_u32(w, UWIFI_ATTR_FREQ, freq);
	if (dwell != 0)
		nlattr_add_u32(w, UWIFI_ATTR_DWELL, dwell);
	uwifi_evt_end(w);
}

static void
uwifi_evt_vif(struct uwifi_softc *sc, uint8_t cmd, uint8_t type,
    const uint8_t mac[6])
{
	struct nl_writer nw;
	struct nl_writer *w;

	w = uwifi_evt_begin(sc, cmd, &nw, 8 + 2 * (NLA_HDRLEN + 8));
	if (w == NULL)
		return;
	nlattr_add_u8(w, UWIFI_ATTR_VIF_TYPE, type);
	if (cmd == UWIFI_EVT_VIF_ADD)
		nlattr_add(w, UWIFI_ATTR_MAC, 6, mac);
	uwifi_evt_end(w);
}

static void
uwifi_evt_bss(struct uwifi_softc *sc, struct ieee80211vap *vap)
{
	struct nl_writer nw;
	struct nl_writer *w;
	struct ieee80211_node *ni = vap->iv_bss;

	if (ni == NULL)
		return;
	w = uwifi_evt_begin(sc, UWIFI_EVT_BSS, &nw, 16 + 2 * (NLA_HDRLEN + 8));
	if (w == NULL)
		return;
	nlattr_add(w, UWIFI_ATTR_BSSID, 6, ni->ni_bssid);
	nlattr_add_u8(w, UWIFI_ATTR_STATE, (uint8_t)vap->iv_state);
	nlattr_add_u8(w, UWIFI_ATTR_VIF_ID, 0);
	nlattr_add_u16(w, UWIFI_ATTR_SEQ, 0);
	uwifi_evt_end(w);
}

static void
uwifi_evt_sta(struct uwifi_softc *sc, uint8_t cmd, struct ieee80211_node *ni)
{
	struct nl_writer nw;
	struct nl_writer *w;

	if (ni == NULL)
		return;
	w = uwifi_evt_begin(sc, cmd, &nw, 16 + 2 * (NLA_HDRLEN + 8));
	if (w == NULL)
		return;
	nlattr_add(w, UWIFI_ATTR_MAC, 6, ni->ni_macaddr);
	nlattr_add_u16(w, UWIFI_ATTR_RATE, 0);
	uwifi_evt_end(w);
}

/* ------------------------------------------------------------------ */
/* transmit                                                            */
/* ------------------------------------------------------------------ */

static int
uwifi_tx_start(struct uwifi_softc *sc, struct ieee80211_node *ni,
    struct mbuf *m, int raw)
{
	struct uwifi_tx *tx;
	uint16_t rate = 0;
	uint16_t seq = 0;
	uint32_t flags = 0;

	if (m->m_pkthdr.len < 24 || m->m_pkthdr.len > UWIFI_FRAME_MAX)
		return (EMSGSIZE);
	mtx_lock(&sc->sc_mtx);
	if (sc->ntx >= UWIFI_TXQ_MAX) {
		mtx_unlock(&sc->sc_mtx);
		return (ENOBUFS);
	}
	tx = malloc(sizeof(*tx), M_TEMP, M_NOWAIT);
	if (tx == NULL) {
		mtx_unlock(&sc->sc_mtx);
		return (ENOMEM);
	}
	sc->cookie++;
	tx->cookie = sc->cookie;
	tx->m = m;
	tx->ni = ni;
	tx->raw = raw;
	TAILQ_INSERT_TAIL(&sc->txq, tx, next);
	sc->ntx++;
	mtx_unlock(&sc->sc_mtx);

	if (!sc->daemon_up)
		return (ENETDOWN);
	if (ni != NULL) {
		rate = (uint16_t)ni->ni_txrate.dot11rate;
		if (ni->ni_macaddr[0] & 0x01)
			flags |= UWIFI_TX_F_NOACK;
	}
	if (raw)
		flags |= UWIFI_TX_F_RAW;
	if (m->m_pkthdr.len >= 24 && (m->m_data[0] & 0x0c) == 0)
		flags |= UWIFI_TX_F_MGMT;
	if ((m->m_flags & M_TXCB) != 0 || raw)
		flags |= UWIFI_TX_F_RAW;
	uwifi_evt_tx(sc, m, tx->cookie, flags, rate, seq);
	return (0);
}

static int
uwifi_transmit(struct ieee80211com *ic, struct mbuf *m)
{
	struct uwifi_softc *sc = ic->ic_softc;
	struct ieee80211_node *ni;
	int error;

	ni = (struct ieee80211_node *)m->m_pkthdr.rcvif;
	m->m_pkthdr.rcvif = NULL;
	error = uwifi_tx_start(sc, ni, m, 0);
	if (error != 0) {
		if (ni != NULL)
			ieee80211_free_node(ni);
		m_freem(m);
	}
	return (error);
}

static int
uwifi_raw_xmit(struct ieee80211_node *ni, struct mbuf *m,
    const struct ieee80211_bpf_params *params)
{
	struct uwifi_softc *sc;
	int error;

	(void)params;
	if (ni == NULL) {
		m_freem(m);
		return (EINVAL);
	}
	sc = ni->ni_ic->ic_softc;
	error = uwifi_tx_start(sc, ni, m, 1);
	if (error != 0) {
		ieee80211_free_node(ni);
		m_freem(m);
	}
	return (error);
}

/* ------------------------------------------------------------------ */
/* TX completion (daemon -> kernel)                                    */
/* ------------------------------------------------------------------ */

static void
uwifi_tx_complete(struct uwifi_softc *sc, uint64_t cookie, int acked, int rc)
{
	struct uwifi_tx *tx = NULL, *t;

	mtx_lock(&sc->sc_mtx);
	TAILQ_FOREACH(t, &sc->txq, next) {
		if (t->cookie == cookie) {
			tx = t;
			TAILQ_REMOVE(&sc->txq, t, next);
			sc->ntx--;
			break;
		}
	}
	mtx_unlock(&sc->sc_mtx);
	if (tx == NULL)
		return;
	(void)acked;
	ieee80211_tx_complete(tx->ni, tx->m, rc > 0 ? rc : 0);
	free(tx, M_TEMP);
}

/* ------------------------------------------------------------------ */
/* receive (daemon -> kernel)                                          */
/* ------------------------------------------------------------------ */

static void
uwifi_rx(struct uwifi_softc *sc, const uint8_t *data, size_t len, int8_t rssi,
    uint32_t freq)
{
	struct ieee80211com *ic = &sc->ic;
	struct mbuf *m;
	struct uwifi_rx *rx;

	(void)freq;
	if (len < 24 || len > UWIFI_FRAME_MAX)
		return;
	m = m_getm2(NULL, len, M_NOWAIT, MT_DATA, M_PKTHDR);
	if (m == NULL)
		return;
	m_copyback(m, 0, len, data);
	if (m->m_pkthdr.len < (int)len)
		m->m_pkthdr.len = (int)len;
	/*
	 * The genl command handler runs on the netlink taskqueue: it neither
	 * holds the net80211 com lock nor serializes with the iv_newstate and
	 * scan tasks.  Handing the frame to ieee80211_input_all() directly
	 * races the state machine over vap->iv_bss (seen as a use-after-free
	 * panic in ieee80211_input_mimo).  Queue it to the net80211 state
	 * taskqueue (ic_tq) instead, where input and state changes serialize.
	 */
	rx = malloc(sizeof(*rx), M_TEMP, M_NOWAIT);
	if (rx == NULL) {
		m_freem(m);
		return;
	}
	rx->m = m;
	rx->rssi = rssi;
	rx->nf = 0;
	mtx_lock(&sc->sc_mtx);
	STAILQ_INSERT_TAIL(&sc->rxq, rx, next);
	mtx_unlock(&sc->sc_mtx);
	ieee80211_runtask(ic, &sc->rx_task);
}

static void
uwifi_rx_task(void *arg, int pending)
{
	struct uwifi_softc *sc = arg;
	struct uwifi_rx *rx;

	(void)pending;
	for (;;) {
		mtx_lock(&sc->sc_mtx);
		rx = STAILQ_FIRST(&sc->rxq);
		if (rx != NULL)
			STAILQ_REMOVE_HEAD(&sc->rxq, next);
		mtx_unlock(&sc->sc_mtx);
		if (rx == NULL)
			break;
		ieee80211_input_all(&sc->ic, rx->m, rx->rssi, rx->nf);
		free(rx, M_TEMP);
	}
}

/* ------------------------------------------------------------------ */
/* net80211 callbacks                                                  */
/* ------------------------------------------------------------------ */

static void
uwifi_parent(struct ieee80211com *ic)
{
	struct uwifi_softc *sc = ic->ic_softc;
	int startall = 0;

	mtx_lock(&sc->sc_mtx);
	if (ic->ic_nrunning > 0) {
		if (!sc->running) {
			sc->running = 1;
			startall = 1;
		}
	} else if (sc->running) {
		sc->running = 0;
	}
	mtx_unlock(&sc->sc_mtx);
	if (startall) {
		uwifi_evt_simple(sc, UWIFI_EVT_START);
		ieee80211_start_all(ic);
	} else if (ic->ic_nrunning == 0) {
		uwifi_evt_simple(sc, UWIFI_EVT_STOP);
	}
}

static void
uwifi_getradiocaps(struct ieee80211com *ic, int maxchans, int *nchans,
    struct ieee80211_channel chans[])
{
	uint8_t bands[IEEE80211_MODE_BYTES];

	memset(bands, 0, sizeof(bands));
	setbit(bands, IEEE80211_MODE_11B);
	setbit(bands, IEEE80211_MODE_11G);
	setbit(bands, IEEE80211_MODE_11NG);
	ieee80211_add_channels_default_2ghz(chans, maxchans, nchans, bands, 0);
}

static void
uwifi_scan_start(struct ieee80211com *ic)
{
	struct uwifi_softc *sc = ic->ic_softc;

	uwifi_evt_simple(sc, UWIFI_EVT_SCAN_START);
}

static void
uwifi_scan_end(struct ieee80211com *ic)
{
	struct uwifi_softc *sc = ic->ic_softc;

	uwifi_evt_simple(sc, UWIFI_EVT_SCAN_END);
}

static void
uwifi_set_channel(struct ieee80211com *ic)
{
	struct uwifi_softc *sc = ic->ic_softc;
	uint32_t freq = 0;

	if (ic->ic_curchan != NULL &&
	    ic->ic_curchan->ic_freq != 0)
		freq = ic->ic_curchan->ic_freq;
	if (freq != 0)
		uwifi_evt_channel(sc, UWIFI_EVT_SET_CHANNEL, freq, 0);
}

static struct ieee80211vap *
uwifi_vap_create(struct ieee80211com *ic, const char name[IFNAMSIZ], int unit,
    enum ieee80211_opmode opmode, int flags,
    const uint8_t bssid[IEEE80211_ADDR_LEN],
    const uint8_t mac[IEEE80211_ADDR_LEN])
{
	struct uwifi_softc *sc = ic->ic_softc;
	struct ieee80211vap *vap;
	uint8_t myaddr[IEEE80211_ADDR_LEN] = { 0 };

	if (opmode != IEEE80211_M_STA && opmode != IEEE80211_M_MONITOR)
		return (NULL);
	vap = malloc(sizeof(*vap), M_80211_VAP, M_WAITOK | M_ZERO);
	if (ieee80211_vap_setup(ic, vap, name, unit, opmode,
	    flags | IEEE80211_CLONE_NOBEACONS, bssid) != 0) {
		free(vap, M_80211_VAP);
		return (NULL);
	}
	if (memcmp(ic->ic_macaddr, "\x00\x00\x00\x00\x00\x00", 6) != 0)
		IEEE80211_ADDR_COPY(myaddr, ic->ic_macaddr);
	else if (mac != NULL)
		IEEE80211_ADDR_COPY(myaddr, mac);
	else
		IEEE80211_ADDR_COPY(myaddr, ic->ic_macaddr);
	sc->default_newstate = vap->iv_newstate;
	vap->iv_newstate = uwifi_newstate;
	ieee80211_vap_attach(vap, ieee80211_media_change,
	    ieee80211_media_status, myaddr);
	uwifi_evt_vif(sc, UWIFI_EVT_VIF_ADD, (uint8_t)opmode, myaddr);
	return (vap);
}

static void
uwifi_vap_delete(struct ieee80211vap *vap)
{
	struct uwifi_softc *sc = vap->iv_ic->ic_softc;

	uwifi_evt_simple(sc, UWIFI_EVT_VIF_REMOVE);
	ieee80211_vap_detach(vap);
	free(vap, M_80211_VAP);
}

/*
 * The net80211 WME update task (vap_update_wme) calls the com's wme_update
 * when the vap has no per-vap handler; net80211 provides no default, every
 * driver must supply one.  The virtual radio has no hardware WME registers:
 * the HAL's rtw88 owns the EDCA configuration, so this is a no-op.
 */
static int
uwifi_wme_update(struct ieee80211com *ic)
{
	(void)ic;
	return (0);
}

static int
uwifi_newstate(struct ieee80211vap *vap, enum ieee80211_state nstate, int arg)
{
	struct uwifi_softc *sc = vap->iv_ic->ic_softc;
	int error;

	/*
	 * if_uwifi is a virtual radio: the per-opmode net80211 state machine
	 * (saved in vap_create) does all the protocol work (scan, auth, assoc)
	 * and calls back into the ic_* hooks, which turn into genl events.
	 * Calling the public ieee80211_new_state() here would defer the very
	 * transition this callback is already executing (EINPROGRESS) and trip
	 * the net80211 KASSERT in ieee80211_newstate_cb().
	 */
	if (sc->default_newstate != NULL)
		error = sc->default_newstate(vap, nstate, arg);
	else
		error = 0;
	if (error == 0) {
		switch (nstate) {
		case IEEE80211_S_ASSOC:
			uwifi_evt_bss(sc, vap);
			break;
		case IEEE80211_S_RUN:
			uwifi_evt_bss(sc, vap);
			if (vap->iv_bss != NULL)
				uwifi_evt_sta(sc, UWIFI_EVT_STA_ADD,
				    vap->iv_bss);
			break;
		default:
			break;
		}
	}
	return (error);
}

/* ------------------------------------------------------------------ */
/* generic netlink family: commands from the daemon                    */
/* ------------------------------------------------------------------ */

static struct nlattr *
uwifi_attr_find(struct nlmsghdr *hdr, uint16_t type)
{
	struct genlmsghdr *ghdr;
	struct nlattr *a;
	char *end;

	ghdr = (struct genlmsghdr *)((char *)hdr + NLMSG_HDRLEN);
	a = (struct nlattr *)((char *)ghdr + GENL_HDRLEN);
	end = (char *)hdr + hdr->nlmsg_len;
	while ((char *)a + NLA_HDRLEN <= end && a->nla_len >= NLA_HDRLEN &&
	    (char *)a + a->nla_len <= end) {
		if ((a->nla_type & NLA_TYPE_MASK) == type)
			return (a);
		a = (struct nlattr *)((char *)a + NLA_ALIGN(a->nla_len));
	}
	return (NULL);
}

static int
uwifi_genl_attach(struct nlmsghdr *hdr, struct nl_pstate *npt)
{
	struct uwifi_softc *sc = &uwifi_sc;
	struct nlattr *a;

	(void)npt;
	if (!sc->daemon_up)
		printf("uwifi: daemon attached\n");
	a = uwifi_attr_find(hdr, UWIFI_ATTR_MAC);
	mtx_lock(&sc->sc_mtx);
	if (a != NULL && NLA_DATA_LEN(a) >= 6)
		memcpy(sc->mac, NLA_DATA(a), 6);
	if (memcmp(sc->mac, "\x00\x00\x00\x00\x00\x00", 6) != 0)
		IEEE80211_ADDR_COPY(sc->ic.ic_macaddr, sc->mac);
	sc->daemon_up = 1;
	mtx_unlock(&sc->sc_mtx);
	/*
	 * The daemon may attach after the vaps already exist (restart, or a
	 * late daemon start): replay them so the userspace side builds the
	 * driver vifs and knows the current radio state.
	 */
	{
		struct ieee80211vap *vap;

		TAILQ_FOREACH(vap, &sc->ic.ic_vaps, iv_next) {
			uwifi_evt_vif(sc, UWIFI_EVT_VIF_ADD,
			    (uint8_t)vap->iv_opmode, vap->iv_myaddr);
		}
		if (sc->running)
			uwifi_evt_simple(sc, UWIFI_EVT_START);
	}
	return (0);
}

static int
uwifi_genl_detach(struct nlmsghdr *hdr, struct nl_pstate *npt)
{
	struct uwifi_softc *sc = &uwifi_sc;

	(void)hdr;
	(void)npt;
	mtx_lock(&sc->sc_mtx);
	sc->daemon_up = 0;
	mtx_unlock(&sc->sc_mtx);
	printf("uwifi: daemon detached\n");
	return (0);
}

static int
uwifi_genl_rx(struct nlmsghdr *hdr, struct nl_pstate *npt)
{
	struct uwifi_softc *sc = &uwifi_sc;
	struct nlattr *a, *af, *ar, *ai;
	int8_t rssi = -50;
	uint32_t freq = 0;

	(void)npt;
	af = uwifi_attr_find(hdr, UWIFI_ATTR_FRAME);
	if (af == NULL)
		return (EINVAL);
	ar = uwifi_attr_find(hdr, UWIFI_ATTR_RSSI);
	if (ar != NULL && NLA_DATA_LEN(ar) >= 1)
		rssi = *(int8_t *)NLA_DATA(ar);
	ai = uwifi_attr_find(hdr, UWIFI_ATTR_FREQ);
	if (ai != NULL && NLA_DATA_LEN(ai) >= 4)
		freq = *(uint32_t *)NLA_DATA(ai);
	a = af;
	uwifi_rx(sc, NLA_DATA(a), NLA_DATA_LEN(a), rssi, freq);
	return (0);
}

static int
uwifi_genl_tx_done(struct nlmsghdr *hdr, struct nl_pstate *npt)
{
	struct uwifi_softc *sc = &uwifi_sc;
	struct nlattr *a;
	uint64_t cookie = 0;
	int acked = 0, rc = 0;

	(void)npt;
	a = uwifi_attr_find(hdr, UWIFI_ATTR_COOKIE);
	if (a == NULL || NLA_DATA_LEN(a) < 8)
		return (EINVAL);
	cookie = *(uint64_t *)NLA_DATA(a);
	a = uwifi_attr_find(hdr, UWIFI_ATTR_ACKED);
	if (a != NULL && NLA_DATA_LEN(a) >= 1)
		acked = *(uint8_t *)NLA_DATA(a);
	a = uwifi_attr_find(hdr, UWIFI_ATTR_RC);
	if (a != NULL && NLA_DATA_LEN(a) >= 1)
		rc = *(int8_t *)NLA_DATA(a);
	uwifi_tx_complete(sc, cookie, acked, rc);
	return (0);
}

static int
uwifi_genl_scan_done(struct nlmsghdr *hdr, struct nl_pstate *npt)
{
	(void)hdr;
	(void)npt;
	return (0);
}

static const struct genl_cmd uwifi_cmds[] = {
	{ .cmd_num = UWIFI_CMD_ATTACH, .cmd_name = "attach",
	  .cmd_cb = uwifi_genl_attach },
	{ .cmd_num = UWIFI_CMD_DETACH, .cmd_name = "detach",
	  .cmd_cb = uwifi_genl_detach },
	{ .cmd_num = UWIFI_CMD_RX, .cmd_name = "rx",
	  .cmd_cb = uwifi_genl_rx },
	{ .cmd_num = UWIFI_CMD_TX_DONE, .cmd_name = "tx_done",
	  .cmd_cb = uwifi_genl_tx_done },
	{ .cmd_num = UWIFI_CMD_SCAN_DONE, .cmd_name = "scan_done",
	  .cmd_cb = uwifi_genl_scan_done },
};

static int
uwifi_genl_register(struct uwifi_softc *sc)
{
	sc->genl_family = genl_register_family(UWIFI_GENL_NAME, 0,
	    UWIFI_GENL_VERSION, UWIFI_ATTR_MAX);
	if (sc->genl_family == 0)
		return (ENXIO);
	if (!genl_register_cmds(sc->genl_family, uwifi_cmds,
	    nitems(uwifi_cmds)))
		return (ENXIO);
	sc->genl_group = genl_register_group(sc->genl_family,
	    UWIFI_GENL_MCGRP);
	if (sc->genl_group == 0)
		return (ENXIO);
	printf("uwifi: genl family %u group %u\n", sc->genl_family,
	    sc->genl_group);
	return (0);
}

static void
uwifi_genl_unregister(struct uwifi_softc *sc)
{
	if (sc->genl_family != 0)
		genl_unregister_family(sc->genl_family);
	sc->genl_family = 0;
	sc->genl_group = 0;
}

/* ------------------------------------------------------------------ */
/* attach / detach                                                     */
/* ------------------------------------------------------------------ */

static int
uwifi_attach(void)
{
	struct uwifi_softc *sc = &uwifi_sc;
	struct ieee80211com *ic = &sc->ic;
	int error;

	memset(sc, 0, sizeof(*sc));
	mtx_init(&sc->sc_mtx, "uwifi", MTX_NETWORK_LOCK, MTX_DEF);
	TAILQ_INIT(&sc->txq);
	STAILQ_INIT(&sc->rxq);
	TASK_INIT(&sc->rx_task, 0, uwifi_rx_task, sc);

	error = uwifi_genl_register(sc);
	if (error != 0) {
		printf("uwifi: netlink family registration failed\n");
		return (error);
	}

	ic->ic_name = "uwifi0";
	ic->ic_softc = sc;
	ic->ic_phytype = IEEE80211_T_OFDM;
	ic->ic_opmode = IEEE80211_M_STA;
	ic->ic_caps = IEEE80211_C_STA | IEEE80211_C_MONITOR |
	    IEEE80211_C_WPA | IEEE80211_C_WME | IEEE80211_C_SHPREAMBLE |
	    IEEE80211_C_SHSLOT | IEEE80211_C_TXPMGT;
	ic->ic_htcaps = IEEE80211_HTCAP_SHORTGI20 |
	    IEEE80211_HTCAP_MAXAMSDU_3839 | IEEE80211_HTC_HT;
	ic->ic_txstream = 1;
	ic->ic_rxstream = 1;
	ic->ic_wme.wme_update = uwifi_wme_update;
	ic->ic_getradiocaps = uwifi_getradiocaps;
	uwifi_getradiocaps(ic, IEEE80211_CHAN_MAX, &ic->ic_nchans,
	    ic->ic_channels);
	ieee80211_ifattach(ic);
	ic->ic_raw_xmit = uwifi_raw_xmit;
	ic->ic_transmit = uwifi_transmit;
	ic->ic_parent = uwifi_parent;
	ic->ic_set_channel = uwifi_set_channel;
	ic->ic_scan_start = uwifi_scan_start;
	ic->ic_scan_end = uwifi_scan_end;
	ic->ic_vap_create = uwifi_vap_create;
	ic->ic_vap_delete = uwifi_vap_delete;
	ieee80211_set_software_ciphers(ic, IEEE80211_CRYPTO_WEP |
	    IEEE80211_CRYPTO_TKIP | IEEE80211_CRYPTO_AES_CCM);
	if (bootverbose)
		ieee80211_announce(ic);
	printf("uwifi: uwifi0 attached\n");
	return (0);
}

static void
uwifi_detach(void)
{
	struct uwifi_softc *sc = &uwifi_sc;
	struct uwifi_tx *tx;
	struct uwifi_rx *rx;

	ieee80211_draintask(&sc->ic, &sc->rx_task);
	ieee80211_ifdetach(&sc->ic);
	mtx_lock(&sc->sc_mtx);
	while ((tx = TAILQ_FIRST(&sc->txq)) != NULL) {
		TAILQ_REMOVE(&sc->txq, tx, next);
		sc->ntx--;
		ieee80211_tx_complete(tx->ni, tx->m, 0);
		free(tx, M_TEMP);
	}
	while ((rx = STAILQ_FIRST(&sc->rxq)) != NULL) {
		STAILQ_REMOVE_HEAD(&sc->rxq, next);
		m_freem(rx->m);
		free(rx, M_TEMP);
	}
	mtx_unlock(&sc->sc_mtx);
	uwifi_genl_unregister(sc);
	mtx_destroy(&sc->sc_mtx);
	printf("uwifi: uwifi0 detached\n");
}

static int
uwifi_modevent(module_t mod, int type, void *data)
{
	int error = 0;

	(void)mod;
	(void)data;
	switch (type) {
	case MOD_LOAD:
		error = uwifi_attach();
		break;
	case MOD_UNLOAD:
		uwifi_detach();
		break;
	default:
		error = EOPNOTSUPP;
		break;
	}
	return (error);
}

static moduledata_t uwifi_mod = {
	"uwifi",
	uwifi_modevent,
	NULL,
};

DECLARE_MODULE(uwifi, uwifi_mod, SI_SUB_PSEUDO, SI_ORDER_ANY);
MODULE_VERSION(uwifi, 1);
MODULE_DEPEND(uwifi, wlan, 1, 1, 1);
MODULE_DEPEND(uwifi, netlink, 1, 1, 1);
