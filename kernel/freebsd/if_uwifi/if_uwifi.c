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
#include <machine/atomic.h>
#include <sys/endian.h>
#include <sys/kernel.h>
#include <sys/mbuf.h>
#include <sys/module.h>
#include <sys/mutex.h>
#include <sys/queue.h>
#include <sys/socket.h>
#include <sys/systm.h>
#include <sys/sysctl.h>
#include <sys/systm.h>
#include <sys/taskqueue.h>
#include <sys/time.h>

#include <net/if.h>
#include <net/if_media.h>
#include <net/ethernet.h>
#include <net/vnet.h>

#include <net80211/ieee80211_var.h>
#include <net80211/ieee80211_ioctl.h>
#include <net80211/ieee80211_proto.h>
#include <net80211/ieee80211_ht.h>
#include <net80211/ieee80211_radiotap.h>

#include <netlink/netlink.h>
#include <netlink/netlink_ctl.h>
#include <netlink/netlink_generic.h>

#include "uwifi_genl.h"

#define UWIFI_TXQ_MAX		128
#define UWIFI_FRAME_MAX		2400

/*
 * Radiotap headers.  A monitor tap on a wlandev needs the driver to attach a
 * receive radiotap header (net80211 KASSERTs ic_rh != NULL when a frame is
 * delivered to a monitor vap).  The receive set is the minimum the bench
 * needs: frame flags (none), the channel (net80211 fills it from ic_curchan at
 * delivery) and the antenna signal from the HAL's RX event.  The transmit
 * header is only attached because ieee80211_radiotap_attach() wants both; this
 * radio does not accept injected frames.
 */
struct uwifi_rx_radiotap_header {
	struct ieee80211_radiotap_header wr_ihdr;
	uint8_t		wr_flags;
	uint8_t		wr_pad;
	uint16_t	wr_chan_freq;
	uint16_t	wr_chan_flags;
	int8_t		wr_dbm_antsignal;
	uint8_t		wr_pad2;
} __packed __aligned(8);

#define	UWIFI_RX_RADIOTAP_PRESENT				\
	((1 << IEEE80211_RADIOTAP_FLAGS) |			\
	 (1 << IEEE80211_RADIOTAP_CHANNEL) |			\
	 (1 << IEEE80211_RADIOTAP_DBM_ANTSIGNAL))

struct uwifi_tx_radiotap_header {
	struct ieee80211_radiotap_header wt_ihdr;
	uint8_t		wt_flags;
	uint8_t		wt_pad;
	uint16_t	wt_chan_freq;
	uint16_t	wt_chan_flags;
} __packed;

#define	UWIFI_TX_RADIOTAP_PRESENT				\
	((1 << IEEE80211_RADIOTAP_FLAGS) |			\
	 (1 << IEEE80211_RADIOTAP_CHANNEL))

/*
 * The userspace side maps UWIFI_ATTR_VIF_TYPE through enum uwifi_vif_type;
 * keep the shared numbers pinned to the net80211 operation modes.
 */
_Static_assert((unsigned int)IEEE80211_M_IBSS ==
    (unsigned int)UWIFI_VIF_IBSS, "vif type IBSS");
_Static_assert((unsigned int)IEEE80211_M_STA ==
    (unsigned int)UWIFI_VIF_STA, "vif type STA");
_Static_assert((unsigned int)IEEE80211_M_HOSTAP ==
    (unsigned int)UWIFI_VIF_HOSTAP, "vif type HOSTAP");
_Static_assert((unsigned int)IEEE80211_M_MONITOR ==
    (unsigned int)UWIFI_VIF_MONITOR, "vif type MONITOR");
_Static_assert((unsigned int)IEEE80211_M_MBSS ==
    (unsigned int)UWIFI_VIF_MBSS, "vif type MBSS");

struct uwifi_tx {
	uint64_t		cookie;
	struct mbuf		*m;
	struct ieee80211_node	*ni;
	int			raw;
	int			birth;		/* ticks at queue time */
	TAILQ_ENTRY(uwifi_tx)	next;
};

struct uwifi_rx {
	struct mbuf		*m;
	int			rssi;
	int			nf;
	STAILQ_ENTRY(uwifi_rx)	next;
};

/*
 * Driver-private part of a vap.  The access-point mode needs state that lives
 * as long as the vap: the soft-beacon timer and the beacon template.  The
 * transmit path for both modes is unchanged (beacons go out through the same
 * uwifi_tx_start() tunnel as every other MPDU).
 */
struct uwifi_vap {
	struct ieee80211vap	vap;		/* must be first */
	struct timeout_task	bcn_task;
	struct mbuf		*bcn_mbuf;	/* current template, may be NULL */
	int			bcn_running;	/* timer armed (RUN state) */
	int			bcn_dirty;	/* template must be rebuilt */
	/*
	 * The beacon template the driver reserved-page path consumes: the last
	 * template handed to the daemon (FNV-1a of the frame with the TSF
	 * zeroed) so an unchanged template is not re-sent every beacon period,
	 * and the AP's RUN latch so AP_STOP is only emitted for a running AP.
	 */
	uint32_t		bcn_fp;
	int			bcn_fp_valid;
	int			ap_running;
};

/*
 * A TX completion from the daemon.  The generic-netlink command handler
 * runs on the netlink taskqueue, which is not the context the rest of
 * net80211 runs in; hand the completion to the net80211 taskqueue
 * (ic_tq) so it serialises with the state machine, scan and RX input.
 */
struct uwifi_txdone {
	uint64_t		cookie;
	int			acked;
	int			rc;
	STAILQ_ENTRY(uwifi_txdone) next;
};

/* hw.uwifi.tx_age_*: 0-1, 2-3, 4-7, 8-15, 16-31, 32-63, 64-127, 128+ ms;
 * the open-ended tail is also split into 128-511 ms and >=512 ms
 * (hw.uwifi.tx_age_128_511ms / tx_age_512ms_up) so a queueing wall shows
 * its scale instead of hiding behind one bucket. */
#define	UWIFI_TX_AGE_BUCKETS	8

struct uwifi_softc {
	struct ieee80211com	ic;
	struct mtx		sc_mtx;
	uint16_t		genl_family;
	uint32_t		genl_group;
	int			daemon_up;
	int			running;
	int			radio_up;
	int			(*default_newstate)(struct ieee80211vap *,
				    enum ieee80211_state, int);
	void			(*default_node_free)(struct ieee80211_node *);
	uint8_t			mac[6];
	struct uwifi_rx_radiotap_header sc_rxtap;
	struct uwifi_tx_radiotap_header sc_txtap;
	uint64_t		cookie;
	TAILQ_HEAD(, uwifi_tx)	txq;
	int			ntx;
	u_int			txq_full;
	u_int			txdone_ok;
	u_int			txdone_miss;
	u_int			tx_reaped;
	u_int			tx_reaped_mgmt;
	u_int			tx_reaped_data;
	/*
	 * Event-delivery observability.  Every kernel->daemon event either
	 * reaches the netlink writer (evt_*_ok) or fails at a named point; the
	 * TX counters additionally separate "net80211 handed the frame to the
	 * driver" (tx_mgmt_auth/assoc/probe, tx_data) from "the event was sent"
	 * (evt_tx_ok/evt_tx_fail_*).  Without that split a lost AUTH cannot be
	 * attributed to net80211, the netlink writer or the userspace receiver.
	 */
	u_int			evt_tx_ok;
	u_int			evt_tx_fail_len;
	u_int			evt_tx_fail_begin;
	u_int			evt_tx_fail_alloc;
	u_int			evt_tx_fail_send;
	u_int			evt_other_ok;
	u_int			evt_other_fail;
	u_int			tx_mgmt_auth;
	u_int			tx_mgmt_assoc;
	u_int			tx_mgmt_probe;
	u_int			tx_data;
	u_int			tx_evt_fail;
	/*
	 * Access-point observability: soft beacons produced by the driver's own
	 * timer, and the per-client station notifications the daemon needs for
	 * its userspace station table.  All read-only counters.
	 */
	u_int			bcn_sent;
	u_int			bcn_fail;
	u_int			sta_add_evt;
	u_int			sta_remove_evt;
	/*
	 * A-MPDU driver-side contract (tunnel version 4).  net80211 owns the
	 * ADDBA state machine; these hooks are the driver side of the contract
	 * documented in sys/net80211/DATAPATH_TRANSMIT.md ("the driver must
	 * implement A-MPDU packet queuing, submission and retransmission ...
	 * methods that the driver can override to control the A-MPDU transmit
	 * negotiation flow").  The counters come in pairs so a gate can prove
	 * the contract was reached, not just compiled.
	 */
	int			(*default_ampdu_enable)(struct ieee80211_node *,
				    struct ieee80211_tx_ampdu *);
	int			(*default_addba_request)(struct ieee80211_node *,
				    struct ieee80211_tx_ampdu *, int, int, int);
	int			(*default_addba_response)(struct ieee80211_node *,
				    struct ieee80211_tx_ampdu *, int, int, int);
	void			(*default_addba_response_timeout)(
				    struct ieee80211_node *,
				    struct ieee80211_tx_ampdu *);
	void			(*default_addba_stop)(struct ieee80211_node *,
				    struct ieee80211_tx_ampdu *);
	int			(*default_ampdu_rx_start)(struct ieee80211_node *,
				    struct ieee80211_rx_ampdu *, int, int, int);
	void			(*default_ampdu_rx_stop)(struct ieee80211_node *,
				    struct ieee80211_rx_ampdu *);
	u_int			ampdu_tx_req;
	u_int			ampdu_tx_resp_ok;
	u_int			ampdu_tx_nak;
	u_int			ampdu_tx_timeout;
	u_int			ampdu_tx_stop;
	u_int			ampdu_rx_start;
	u_int			ampdu_rx_stop;
	u_int			ampdu_marked;	/* TX frames carrying M_AMPDU_MPDU */
	u_int			ba_cmd;		/* BA_START commands received */
	u_int			ba_cmd_hit;	/* ... that reached a node */
	u_int			ba_cmd_busy;	/* ... for an already-requested TID */
	u_int			beacon_tpl;	/* beacon template events emitted */
	u_int			ap_run;		/* APCFG events emitted */
	u_int			ap_stop;	/* AP_STOP events emitted */
	STAILQ_HEAD(, uwifi_ba_req) baq;
	struct task		ba_task;
	/*
	 * Receive-side observability: which MPDUs the daemon actually handed
	 * to net80211, by class, plus how many were addressed to this AP as a
	 * unicast destination.  An AP that never sees a client's AUTH while
	 * the client reports "auth timeout" is either not receiving unicast
	 * at all (radio/RX-filter question) or receiving it and dropping it in
	 * the bridge (kernel question); these counters separate the two.
	 */
	u_int			rx_mgmt_auth;
	u_int			rx_mgmt_assoc;
	u_int			rx_mgmt_probe;
	u_int			rx_other;
	u_int			rx_data;
	u_int			rx_short;
	u_int			rx_uni_ap;
	u_int			rx_stack;
	/*
	 * How long a frame waited between net80211 handing it over and its
	 * completion arriving back from the daemon.  One tick is 1 ms, so the
	 * buckets answer "is the round trip a millisecond or five" - the
	 * question a throughput wall asks of the tunnel.  Read-only, and the
	 * reader differences two snapshots.
	 */
	u_int			tx_age[UWIFI_TX_AGE_BUCKETS];
	u_int			tx_age_128_511;
	u_int			tx_age_512_up;
	int			detaching;
	STAILQ_HEAD(, uwifi_rx)	rxq;
	struct task		rx_task;
	STAILQ_HEAD(, uwifi_txdone) txdoneq;
	struct task		txdone_task;
	struct timeout_task	tx_reap_task;
};

static struct uwifi_softc uwifi_sc;

/*
 * hw.uwifi.debug: 0 = silent, 1 = data frames (length/frame-control/key
 * state/channel), 2 = also auth/assoc management frames.  Used by the board
 * bring-up to see exactly what net80211 hands the radio.
 */
static int uwifi_debug;
/*
 * Diagnostic A/B knob: drop the IEs net80211 adds on its own (the 802.11d
 * country element and the ATHEROS/HT-compatibility vendor elements) from
 * this AP's beacons.  The Linux/mac80211 AP that the same clients associate
 * with carries none of them, and a client that refuses to send AUTH to the
 * FreeBSD AP's beacon is the open question (2026-12-01).  Set it after
 * kldload and before the vap is created.  Not a product decision.
 */
static int uwifi_plain_beacon;
/*
 * Diagnostic A/B knob: stop advertising CCK short preamble (and use long
 * preamble for our own 11b frames).  The Linux/mac80211 AP that the clients
 * join does not advertise the bit; this AP does, so the clients put their
 * AUTH on the air with a short preamble while their probes go out with the
 * long one.  Set with `kenv hw.uwifi.no_shpreamble=1` before kldload.
 */
static int uwifi_no_shpreamble;
SYSCTL_NODE(_hw, OID_AUTO, uwifi, CTLFLAG_RW, 0, "if_uwifi bridge");
SYSCTL_INT(_hw_uwifi, OID_AUTO, plain_beacon, CTLFLAG_RWTUN,
    &uwifi_plain_beacon, 0,
    "Drop net80211 country/vendor IEs from beacons (diagnostic A/B)");
SYSCTL_INT(_hw_uwifi, OID_AUTO, debug, CTLFLAG_RWTUN, &uwifi_debug, 0,
    "if_uwifi TX trace level (0=off)");
SYSCTL_INT(_hw_uwifi, OID_AUTO, ntx, CTLFLAG_RD, &uwifi_sc.ntx, 0,
    "TX entries currently in flight");
SYSCTL_UINT(_hw_uwifi, OID_AUTO, txq_full, CTLFLAG_RD, &uwifi_sc.txq_full, 0,
    "TX rejected because the in-flight queue was full");
SYSCTL_UINT(_hw_uwifi, OID_AUTO, txdone_ok, CTLFLAG_RD, &uwifi_sc.txdone_ok,
    0, "TX completions matched to a queue entry");
SYSCTL_UINT(_hw_uwifi, OID_AUTO, txdone_miss, CTLFLAG_RD,
    &uwifi_sc.txdone_miss, 0, "TX completions with no matching queue entry");
SYSCTL_UINT(_hw_uwifi, OID_AUTO, tx_reaped, CTLFLAG_RD, &uwifi_sc.tx_reaped,
    0, "TX entries completed by the lost-completion reaper");
SYSCTL_UINT(_hw_uwifi, OID_AUTO, tx_reaped_mgmt, CTLFLAG_RD,
    &uwifi_sc.tx_reaped_mgmt, 0, "reaped management TX entries");
SYSCTL_UINT(_hw_uwifi, OID_AUTO, tx_reaped_data, CTLFLAG_RD,
    &uwifi_sc.tx_reaped_data, 0, "reaped data TX entries");
SYSCTL_UINT(_hw_uwifi, OID_AUTO, evt_tx_ok, CTLFLAG_RD, &uwifi_sc.evt_tx_ok,
    0, "TX events handed to the netlink writer");
SYSCTL_UINT(_hw_uwifi, OID_AUTO, evt_tx_fail_len, CTLFLAG_RD,
    &uwifi_sc.evt_tx_fail_len, 0, "TX events dropped for an invalid length");
SYSCTL_UINT(_hw_uwifi, OID_AUTO, evt_tx_fail_begin, CTLFLAG_RD,
    &uwifi_sc.evt_tx_fail_begin, 0, "TX events dropped setting up the writer");
SYSCTL_UINT(_hw_uwifi, OID_AUTO, evt_tx_fail_alloc, CTLFLAG_RD,
    &uwifi_sc.evt_tx_fail_alloc, 0, "TX events dropped allocating the frame copy");
SYSCTL_UINT(_hw_uwifi, OID_AUTO, evt_tx_fail_send, CTLFLAG_RD,
    &uwifi_sc.evt_tx_fail_send, 0, "TX events dropped by the netlink group send");
SYSCTL_UINT(_hw_uwifi, OID_AUTO, evt_other_ok, CTLFLAG_RD,
    &uwifi_sc.evt_other_ok, 0, "non-TX events handed to the netlink writer");
SYSCTL_UINT(_hw_uwifi, OID_AUTO, evt_other_fail, CTLFLAG_RD,
    &uwifi_sc.evt_other_fail, 0, "non-TX events dropped before the netlink send");
SYSCTL_UINT(_hw_uwifi, OID_AUTO, tx_mgmt_auth, CTLFLAG_RD,
    &uwifi_sc.tx_mgmt_auth, 0, "AUTH frames handed to the driver");
SYSCTL_UINT(_hw_uwifi, OID_AUTO, tx_mgmt_assoc, CTLFLAG_RD,
    &uwifi_sc.tx_mgmt_assoc, 0, "ASSOC/REASSOC request frames handed to the driver");
SYSCTL_UINT(_hw_uwifi, OID_AUTO, tx_mgmt_probe, CTLFLAG_RD,
    &uwifi_sc.tx_mgmt_probe, 0, "probe request frames handed to the driver");
SYSCTL_UINT(_hw_uwifi, OID_AUTO, rx_mgmt_auth, CTLFLAG_RD,
    &uwifi_sc.rx_mgmt_auth, 0, "AUTH frames received from the daemon");
SYSCTL_UINT(_hw_uwifi, OID_AUTO, rx_mgmt_assoc, CTLFLAG_RD,
    &uwifi_sc.rx_mgmt_assoc, 0, "ASSOC/REASSOC request frames received");
SYSCTL_UINT(_hw_uwifi, OID_AUTO, rx_mgmt_probe, CTLFLAG_RD,
    &uwifi_sc.rx_mgmt_probe, 0, "probe request frames received");
SYSCTL_UINT(_hw_uwifi, OID_AUTO, rx_other, CTLFLAG_RD,
    &uwifi_sc.rx_other, 0, "other received MPDUs (beacons, responses)");
SYSCTL_UINT(_hw_uwifi, OID_AUTO, rx_data, CTLFLAG_RD,
    &uwifi_sc.rx_data, 0, "data frames received");
SYSCTL_UINT(_hw_uwifi, OID_AUTO, rx_short, CTLFLAG_RD,
    &uwifi_sc.rx_short, 0, "received MPDUs shorter than a 3-address header");
SYSCTL_UINT(_hw_uwifi, OID_AUTO, rx_uni_ap, CTLFLAG_RD,
    &uwifi_sc.rx_uni_ap, 0, "received MPDUs unicast to this AP's address");
SYSCTL_UINT(_hw_uwifi, OID_AUTO, rx_stack, CTLFLAG_RD,
    &uwifi_sc.rx_stack, 0, "received MPDUs handed to net80211");
SYSCTL_UINT(_hw_uwifi, OID_AUTO, tx_age_0_1ms, CTLFLAG_RD,
    &uwifi_sc.tx_age[0], 0, "TX frames completed within 1 ms");
SYSCTL_UINT(_hw_uwifi, OID_AUTO, tx_age_2_3ms, CTLFLAG_RD,
    &uwifi_sc.tx_age[1], 0, "TX frames completed within 2-3 ms");
SYSCTL_UINT(_hw_uwifi, OID_AUTO, tx_age_4_7ms, CTLFLAG_RD,
    &uwifi_sc.tx_age[2], 0, "TX frames completed within 4-7 ms");
SYSCTL_UINT(_hw_uwifi, OID_AUTO, tx_age_8_15ms, CTLFLAG_RD,
    &uwifi_sc.tx_age[3], 0, "TX frames completed within 8-15 ms");
SYSCTL_UINT(_hw_uwifi, OID_AUTO, tx_age_16_31ms, CTLFLAG_RD,
    &uwifi_sc.tx_age[4], 0, "TX frames completed within 16-31 ms");
SYSCTL_UINT(_hw_uwifi, OID_AUTO, tx_age_32_63ms, CTLFLAG_RD,
    &uwifi_sc.tx_age[5], 0, "TX frames completed within 32-63 ms");
SYSCTL_UINT(_hw_uwifi, OID_AUTO, tx_age_64_127ms, CTLFLAG_RD,
    &uwifi_sc.tx_age[6], 0, "TX frames completed within 64-127 ms");
SYSCTL_UINT(_hw_uwifi, OID_AUTO, tx_age_128ms_up, CTLFLAG_RD,
    &uwifi_sc.tx_age[7], 0, "TX frames completed after 128 ms or more");
SYSCTL_UINT(_hw_uwifi, OID_AUTO, tx_age_128_511ms, CTLFLAG_RD,
    &uwifi_sc.tx_age_128_511, 0,
    "TX frames completed 128-511 ms after hand-off");
SYSCTL_UINT(_hw_uwifi, OID_AUTO, tx_age_512ms_up, CTLFLAG_RD,
    &uwifi_sc.tx_age_512_up, 0,
    "TX frames completed 512 ms or more after hand-off");
SYSCTL_UINT(_hw_uwifi, OID_AUTO, tx_data, CTLFLAG_RD, &uwifi_sc.tx_data, 0,
    "data frames handed to the driver");
SYSCTL_UINT(_hw_uwifi, OID_AUTO, tx_evt_fail, CTLFLAG_RD,
    &uwifi_sc.tx_evt_fail, 0, "frames refused because the TX event could not be sent");
SYSCTL_UINT(_hw_uwifi, OID_AUTO, bcn_sent, CTLFLAG_RD, &uwifi_sc.bcn_sent, 0,
    "soft beacon frames handed to the tunnel timer");
SYSCTL_UINT(_hw_uwifi, OID_AUTO, bcn_fail, CTLFLAG_RD, &uwifi_sc.bcn_fail, 0,
    "soft beacon frames that could not be built or queued");
SYSCTL_UINT(_hw_uwifi, OID_AUTO, sta_add_evt, CTLFLAG_RD,
    &uwifi_sc.sta_add_evt, 0, "per-client STA_ADD events emitted");
SYSCTL_UINT(_hw_uwifi, OID_AUTO, sta_remove_evt, CTLFLAG_RD,
    &uwifi_sc.sta_remove_evt, 0, "per-client STA_REMOVE events emitted");
/*
 * hw.uwifi.ampdu_min_pps: the A-MPDU start threshold, in packets per second
 * per access category, that the driver-side contract uses before asking
 * net80211 for a session.  net80211's own default (iv_ampdu_mintraffic) is
 * 64 pps for BE; an AP whose queue cannot exceed that cannot start a session
 * through the output path at all, which is exactly the state the AP-mode
 * capture shows (49 fps, no ADDBA request from the AP).  Zero keeps
 * net80211's default; a positive value lowers the bar to that value for
 * every AC (diagnostic; not a product knob).
 */
static int uwifi_ampdu_min_pps;
SYSCTL_INT(_hw_uwifi, OID_AUTO, ampdu_min_pps, CTLFLAG_RWTUN,
    &uwifi_ampdu_min_pps, 0,
    "driver-side A-MPDU start threshold in pps (0 = net80211 default)");
SYSCTL_UINT(_hw_uwifi, OID_AUTO, ampdu_tx_req, CTLFLAG_RD,
    &uwifi_sc.ampdu_tx_req, 0, "net80211 started a TX BA negotiation");
SYSCTL_UINT(_hw_uwifi, OID_AUTO, ampdu_tx_resp_ok, CTLFLAG_RD,
    &uwifi_sc.ampdu_tx_resp_ok, 0, "peer accepted a TX BA session");
SYSCTL_UINT(_hw_uwifi, OID_AUTO, ampdu_tx_nak, CTLFLAG_RD,
    &uwifi_sc.ampdu_tx_nak, 0, "peer refused a TX BA session");
SYSCTL_UINT(_hw_uwifi, OID_AUTO, ampdu_tx_timeout, CTLFLAG_RD,
    &uwifi_sc.ampdu_tx_timeout, 0, "TX BA negotiation timed out");
SYSCTL_UINT(_hw_uwifi, OID_AUTO, ampdu_tx_stop, CTLFLAG_RD,
    &uwifi_sc.ampdu_tx_stop, 0, "TX BA session torn down");
SYSCTL_UINT(_hw_uwifi, OID_AUTO, ampdu_rx_start, CTLFLAG_RD,
    &uwifi_sc.ampdu_rx_start, 0, "receive-side BA session started");
SYSCTL_UINT(_hw_uwifi, OID_AUTO, ampdu_rx_stop, CTLFLAG_RD,
    &uwifi_sc.ampdu_rx_stop, 0, "receive-side BA session stopped");
SYSCTL_UINT(_hw_uwifi, OID_AUTO, ampdu_marked, CTLFLAG_RD,
    &uwifi_sc.ampdu_marked, 0,
    "TX frames net80211 marked as part of an A-MPDU");
SYSCTL_UINT(_hw_uwifi, OID_AUTO, ba_cmd, CTLFLAG_RD, &uwifi_sc.ba_cmd, 0,
    "BA_START commands received from the daemon");
SYSCTL_UINT(_hw_uwifi, OID_AUTO, ba_cmd_hit, CTLFLAG_RD,
    &uwifi_sc.ba_cmd_hit, 0, "BA_START commands that reached a station");
SYSCTL_UINT(_hw_uwifi, OID_AUTO, ba_cmd_busy, CTLFLAG_RD,
    &uwifi_sc.ba_cmd_busy, 0,
    "BA_START commands for a TID already negotiating or running");
SYSCTL_UINT(_hw_uwifi, OID_AUTO, beacon_tpl, CTLFLAG_RD,
    &uwifi_sc.beacon_tpl, 0, "beacon template events emitted");
SYSCTL_UINT(_hw_uwifi, OID_AUTO, ap_run, CTLFLAG_RD, &uwifi_sc.ap_run, 0,
    "APCFG events emitted");
SYSCTL_UINT(_hw_uwifi, OID_AUTO, ap_stop, CTLFLAG_RD, &uwifi_sc.ap_stop, 0,
    "AP_STOP events emitted");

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
static void uwifi_txdone_task(void *, int);
static void uwifi_tx_reap(void *, int);
static void uwifi_beacon_task(void *, int);
static void uwifi_update_beacon(struct ieee80211vap *, int);
static void uwifi_newassoc(struct ieee80211_node *, int);
static void uwifi_node_free(struct ieee80211_node *);
static void uwifi_tx_trace(struct uwifi_softc *, struct ieee80211_node *,
    struct mbuf *, int);
static void uwifi_evt_ba(struct uwifi_softc *, uint8_t, const uint8_t[6],
    uint8_t, uint16_t, uint16_t);
static void uwifi_evt_apcfg(struct uwifi_softc *, struct ieee80211vap *);
static void uwifi_evt_ap_stop(struct uwifi_softc *);
static void uwifi_evt_beacon(struct uwifi_softc *, struct mbuf *);
static void uwifi_evt_ba_stop_all(struct uwifi_softc *,
    struct ieee80211_node *);
static void uwifi_ba_task(void *, int);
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
		/*
		 * nlmsg_abort() only rewinds the writer; flush an empty writer
		 * to release the buffer it allocated.  The old code leaked it.
		 */
		nlmsg_abort(nw);
		(void)nlmsg_flush(nw);
		return (NULL);
	}
	ghdr = nlmsg_reserve_data_raw(nw, GENL_HDRLEN);
	if (ghdr == NULL) {
		nlmsg_abort(nw);
		(void)nlmsg_flush(nw);
		return (NULL);
	}
	ghdr->cmd = cmd;
	ghdr->version = UWIFI_GENL_VERSION;
	ghdr->reserved = 0;
	return (nw);
}

static bool
uwifi_evt_end(struct nl_writer *nw)
{
	bool ok;

	if (!nlmsg_end(nw)) {
		/* Release the writer buffer; the message never completed. */
		nlmsg_abort(nw);
		(void)nlmsg_flush(nw);
		return (false);
	}
	/*
	 * The generic-netlink group send is vnet-scoped, and this driver's
	 * events can be generated from net80211 taskqueue contexts that carry
	 * no curvnet.  The pseudo device lives in the default vnet.
	 */
	CURVNET_SET(vnet0);
	ok = nlmsg_flush(nw);
	CURVNET_RESTORE();
	return (ok);
}

/*
 * Count one non-TX event.  These events do not carry a frame, so a loss is
 * only observable: no retry is added here (the callers' behaviour must stay
 * unchanged until the counters say where the loss happens).
 */
static void
uwifi_evt_note(struct uwifi_softc *sc, bool ok)
{
	if (ok)
		atomic_add_int(&sc->evt_other_ok, 1);
	else
		atomic_add_int(&sc->evt_other_fail, 1);
}

/*
 * Queue a TX event.  Returns false when the event did not reach the netlink
 * writer, so the caller can drop the txq entry and report ENOBUFS instead of
 * pretending the frame went out.  The frame itself was already handed over by
 * net80211, so the counters stay useful even when the send fails.
 */
static bool
uwifi_evt_tx(struct uwifi_softc *sc, struct mbuf *m, uint64_t cookie,
    uint32_t flags, uint16_t rate, uint16_t seq, uint8_t tid)
{
	struct nl_writer nw;
	struct nl_writer *w;
	uint32_t len = m->m_pkthdr.len;
	uint32_t payload;
	uint8_t *buf;

	if (len > UWIFI_FRAME_MAX || len == 0) {
		atomic_add_int(&sc->evt_tx_fail_len, 1);
		return (false);
	}
	payload = 16 + len;	/* frame + cookie + flags + rate + seq + tid */
	w = uwifi_evt_begin(sc, UWIFI_EVT_TX, &nw,
	    payload + 6 * (NLA_HDRLEN + 8));
	if (w == NULL) {
		atomic_add_int(&sc->evt_tx_fail_begin, 1);
		return (false);
	}
	buf = malloc(len, M_TEMP, M_NOWAIT);
	if (buf == NULL) {
		nlmsg_abort(w);
		(void)nlmsg_flush(w);
		atomic_add_int(&sc->evt_tx_fail_alloc, 1);
		return (false);
	}
	m_copydata(m, 0, len, buf);
	nlattr_add(w, UWIFI_ATTR_FRAME, len, buf);
	nlattr_add_u64(w, UWIFI_ATTR_COOKIE, cookie);
	nlattr_add_u32(w, UWIFI_ATTR_FLAGS, flags);
	nlattr_add_u16(w, UWIFI_ATTR_RATE, rate);
	nlattr_add_u16(w, UWIFI_ATTR_SEQ, seq);
	nlattr_add_u8(w, UWIFI_ATTR_TID, tid);
	free(buf, M_TEMP);
	if (!uwifi_evt_end(w)) {
		atomic_add_int(&sc->evt_tx_fail_send, 1);
		return (false);
	}
	atomic_add_int(&sc->evt_tx_ok, 1);
	return (true);
}

static void
uwifi_evt_simple(struct uwifi_softc *sc, uint8_t cmd)
{
	struct nl_writer nw;
	struct nl_writer *w;
	bool ok = false;

	w = uwifi_evt_begin(sc, cmd, &nw, 0);
	if (w != NULL)
		ok = uwifi_evt_end(w);
	uwifi_evt_note(sc, ok);
}

static void
uwifi_evt_channel(struct uwifi_softc *sc, uint8_t cmd, uint32_t freq,
    uint32_t dwell)
{
	struct nl_writer nw;
	struct nl_writer *w;
	bool ok = false;

	w = uwifi_evt_begin(sc, cmd, &nw, 8 + 2 * (NLA_HDRLEN + 8));
	if (w == NULL) {
		uwifi_evt_note(sc, false);
		return;
	}
	nlattr_add_u32(w, UWIFI_ATTR_FREQ, freq);
	if (dwell != 0)
		nlattr_add_u32(w, UWIFI_ATTR_DWELL, dwell);
	ok = uwifi_evt_end(w);
	uwifi_evt_note(sc, ok);
}

static void
uwifi_evt_vif(struct uwifi_softc *sc, uint8_t cmd, uint8_t type,
    const uint8_t mac[6])
{
	struct nl_writer nw;
	struct nl_writer *w;
	bool ok = false;

	w = uwifi_evt_begin(sc, cmd, &nw, 8 + 2 * (NLA_HDRLEN + 8));
	if (w == NULL) {
		uwifi_evt_note(sc, false);
		return;
	}
	nlattr_add_u8(w, UWIFI_ATTR_VIF_TYPE, type);
	if (cmd == UWIFI_EVT_VIF_ADD)
		nlattr_add(w, UWIFI_ATTR_MAC, 6, mac);
	ok = uwifi_evt_end(w);
	uwifi_evt_note(sc, ok);
}

static void
uwifi_evt_bss(struct uwifi_softc *sc, struct ieee80211vap *vap)
{
	struct nl_writer nw;
	struct nl_writer *w;
	struct ieee80211_node *ni = vap->iv_bss;
	bool ok = false;

	if (ni == NULL) {
		uwifi_evt_note(sc, false);
		return;
	}
	w = uwifi_evt_begin(sc, UWIFI_EVT_BSS, &nw, 16 + 2 * (NLA_HDRLEN + 8));
	if (w == NULL) {
		uwifi_evt_note(sc, false);
		return;
	}
	nlattr_add(w, UWIFI_ATTR_BSSID, 6, ni->ni_bssid);
	nlattr_add_u8(w, UWIFI_ATTR_STATE, (uint8_t)vap->iv_state);
	nlattr_add_u16(w, UWIFI_ATTR_AID,
	    (uint16_t)(ni->ni_associd & 0x3fff));
	nlattr_add_u8(w, UWIFI_ATTR_VIF_ID, 0);
	nlattr_add_u16(w, UWIFI_ATTR_SEQ, 0);
	ok = uwifi_evt_end(w);
	uwifi_evt_note(sc, ok);
}

/*
 * The station's negotiated legacy rate set, in the mac80211 supp_rates
 * bitmask form the userspace driver consumes: 2.4 GHz order, bit 0 = 1 Mbit/s
 * through bit 11 = 54 Mbit/s.  net80211 stores rates in 500 kbit/s units with
 * the basic flag in the top bit; an unnamed rate is skipped, never guessed.
 */
static uint16_t
uwifi_rates_to_mask(const struct ieee80211_rateset *rs)
{
	uint16_t mask = 0;
	int i;

	for (i = 0; i < rs->rs_nrates; i++) {
		switch (rs->rs_rates[i] & IEEE80211_RATE_VAL) {
		case 2:		mask |= 1U << 0; break;	/* 1 Mbit/s */
		case 4:		mask |= 1U << 1; break;	/* 2 */
		case 11:	mask |= 1U << 2; break;	/* 5.5 */
		case 22:	mask |= 1U << 3; break;	/* 11 */
		case 12:	mask |= 1U << 4; break;	/* 6 */
		case 18:	mask |= 1U << 5; break;	/* 9 */
		case 24:	mask |= 1U << 6; break;	/* 12 */
		case 36:	mask |= 1U << 7; break;	/* 18 */
		case 48:	mask |= 1U << 8; break;	/* 24 */
		case 72:	mask |= 1U << 9; break;	/* 36 */
		case 96:	mask |= 1U << 10; break;	/* 48 */
		case 108:	mask |= 1U << 11; break;	/* 54 */
		default:	break;
		}
	}
	return (mask);
}

/* Negotiated HT MCS set as a bitmask: bit n = MCS n (0..31). */
static uint32_t
uwifi_ht_mcs_mask(const struct ieee80211_htrateset *htrs)
{
	uint32_t mask = 0;
	int i;

	for (i = 0; i < htrs->rs_nrates; i++) {
		uint8_t mcs = htrs->rs_rates[i] & IEEE80211_RATE_VAL;

		if (mcs < 32)
			mask |= 1U << mcs;
	}
	return (mask);
}

/*
 * Tell the userspace HAL about a station.  For STA_ADD this carries the whole
 * negotiated capability set: without it the driver builds its firmware
 * rate-adaptation table from an empty station and every data frame falls back
 * to the basic rate (measured: board->AP TCP at 1 Mbit/s, 2026-12-01).
 */
static void
uwifi_evt_sta(struct uwifi_softc *sc, uint8_t cmd, struct ieee80211_node *ni)
{
	struct nl_writer nw;
	struct nl_writer *w;
	uint16_t rates, htcap = 0;
	uint32_t mcs = 0;
	uint8_t htparam = 0;
	bool ht = false;
	bool ok = false;

	if (ni == NULL) {
		uwifi_evt_note(sc, false);
		return;
	}
	rates = uwifi_rates_to_mask(&ni->ni_rates);
	if ((ni->ni_flags & IEEE80211_NODE_HT) != 0 &&
	    ni->ni_htrates.rs_nrates > 0) {
		htcap = ni->ni_htcap;
		htparam = ni->ni_htparam;
		mcs = uwifi_ht_mcs_mask(&ni->ni_htrates);
		/* No usable MCS: report the station as legacy, never as HT. */
		ht = (mcs != 0);
	}
	w = uwifi_evt_begin(sc, cmd, &nw, 96);
	if (w == NULL) {
		uwifi_evt_note(sc, false);
		return;
	}
	nlattr_add(w, UWIFI_ATTR_MAC, 6, ni->ni_macaddr);
	nlattr_add_u16(w, UWIFI_ATTR_AID,
	    (uint16_t)(ni->ni_associd & 0x3fff));
	nlattr_add_u16(w, UWIFI_ATTR_STA_RATES, rates);
	nlattr_add_u16(w, UWIFI_ATTR_HT_CAP, ht ? htcap : 0);
	nlattr_add_u32(w, UWIFI_ATTR_HT_MCS, ht ? mcs : 0);
	nlattr_add_u8(w, UWIFI_ATTR_HT_PARAM, ht ? htparam : 0);
	nlattr_add_u16(w, UWIFI_ATTR_RATE, 0);
	ok = uwifi_evt_end(w);
	uwifi_evt_note(sc, ok);
	if (ok) {
		if (cmd == UWIFI_EVT_STA_ADD)
			atomic_add_int(&sc->sta_add_evt, 1);
		else if (cmd == UWIFI_EVT_STA_REMOVE)
			atomic_add_int(&sc->sta_remove_evt, 1);
	}
}

/* ------------------------------------------------------------------ */
/* version 4 events: the A-MPDU contract, the AP's real configuration   */
/* and the beacon template                                             */
/* ------------------------------------------------------------------ */

/*
 * A block-ack transition.  net80211 owns the ADDBA state machine and the
 * driver only mirrors it, so this is the driver-side half of the contract in
 * sys/net80211/DATAPATH_TRANSMIT.md: START/OPERATIONAL/NAK/STOP for the
 * transmit side and RX_START/RX_STOP for the receive side.  `bufsiz` is the
 * negotiated window (what mac80211 reports to a driver as ssn/buf_size), the
 * status is net80211's IEEE80211_STATUS_* value; both are informational for
 * the userspace driver, which cannot change either.
 */
static void
uwifi_evt_ba(struct uwifi_softc *sc, uint8_t op, const uint8_t mac[6],
    uint8_t tid, uint16_t status, uint16_t bufsiz)
{
	struct nl_writer nw;
	struct nl_writer *w;
	bool ok = false;

	w = uwifi_evt_begin(sc, UWIFI_EVT_BA, &nw, 32 + 5 * (NLA_HDRLEN + 8));
	if (w == NULL) {
		uwifi_evt_note(sc, false);
		return;
	}
	nlattr_add(w, UWIFI_ATTR_MAC, 6, mac);
	nlattr_add_u8(w, UWIFI_ATTR_TID, tid);
	nlattr_add_u8(w, UWIFI_ATTR_BA_OP, op);
	nlattr_add_u16(w, UWIFI_ATTR_BA_STATUS, status);
	nlattr_add_u16(w, UWIFI_ATTR_BA_BUFSIZ, bufsiz);
	ok = uwifi_evt_end(w);
	uwifi_evt_note(sc, ok);
}

/*
 * Tell the daemon a peer is gone.  net80211 frees the node without walking
 * its aggregation state, so a session that was running would stay latched in
 * the userspace driver's per-station record and keep AGG_EN on for a peer
 * that no longer exists.  The receive side is reported too: the mirror is
 * symmetric.
 */
static void
uwifi_evt_ba_stop_all(struct uwifi_softc *sc, struct ieee80211_node *ni)
{
	int tid;

	for (tid = 0; tid < WME_NUM_TID; tid++) {
		struct ieee80211_tx_ampdu *tap = &ni->ni_tx_ampdu[tid];

		if (IEEE80211_AMPDU_RUNNING(tap) ||
		    IEEE80211_AMPDU_REQUESTED(tap))
			uwifi_evt_ba(sc, UWIFI_BA_OP_STOP, ni->ni_macaddr,
			    (uint8_t)tid, 0, 0);
	}
}

/*
 * The access point's real configuration, exactly what mac80211 hands a driver
 * through bss_info_changed() + conf_tx() when an AP goes live.  Before
 * version 4 the bridge replayed hard-coded WMM/DTIM/interval values from a
 * test knob; this event carries what the authenticator actually configured.
 * It is emitted when the AP reaches RUN and again whenever net80211's WME
 * parameters change (uwifi_wme_update), which is mac80211's conf_tx timing.
 */
static void
uwifi_evt_apcfg(struct uwifi_softc *sc, struct ieee80211vap *vap)
{
	struct nl_writer nw;
	struct nl_writer *w;
	struct ieee80211com *ic = vap->iv_ic;
	struct ieee80211_node *ni = vap->iv_bss;
	struct uwifi_edca edca[WME_NUM_AC];
	uint8_t ssid[32];
	uint8_t ssid_len;
	unsigned int ac;
	bool ok = false;

	if (ni == NULL)
		return;
	ssid_len = ni->ni_esslen;
	if (ssid_len > sizeof(ssid))
		ssid_len = sizeof(ssid);
	if (ssid_len != 0)
		memcpy(ssid, ni->ni_essid, ssid_len);
	for (ac = 0; ac < WME_NUM_AC; ac++) {
		const struct wmeParams *p =
		    &ic->ic_wme.wme_bssChanParams.cap_wmeParams[ac];

		memset(&edca[ac], 0, sizeof(edca[ac]));
		/* net80211 stores log2(cw); mac80211's queue params are linear */
		edca[ac].cw_min = (uint16_t)((1u << p->wmep_logcwmin) - 1u);
		edca[ac].cw_max = (uint16_t)((1u << p->wmep_logcwmax) - 1u);
		edca[ac].aifs = p->wmep_aifsn;
		/* both sides count TXOP in 32 us units */
		edca[ac].txop = p->wmep_txopLimit;
	}
	w = uwifi_evt_begin(sc, UWIFI_EVT_APCFG, &nw,
	    96 + 2 * (NLA_HDRLEN + 32) + 8 * (NLA_HDRLEN + 8));
	if (w == NULL) {
		uwifi_evt_note(sc, false);
		return;
	}
	if (ssid_len != 0)
		nlattr_add(w, UWIFI_ATTR_SSID, ssid_len, ssid);
	nlattr_add(w, UWIFI_ATTR_BSSID, 6, ni->ni_bssid);
	nlattr_add_u16(w, UWIFI_ATTR_INTVAL, ni->ni_intval);
	nlattr_add_u8(w, UWIFI_ATTR_DTIM, vap->iv_dtim_period);
	nlattr_add_u32(w, UWIFI_ATTR_HT_FLAGS, vap->iv_flags_ht);
	nlattr_add(w, UWIFI_ATTR_EDCA, sizeof(edca), edca);
	ok = uwifi_evt_end(w);
	if (ok)
		atomic_add_int(&sc->ap_run, 1);
	uwifi_evt_note(sc, ok);
}

static void
uwifi_evt_ap_stop(struct uwifi_softc *sc)
{
	struct nl_writer nw;
	struct nl_writer *w;
	bool ok = false;

	w = uwifi_evt_begin(sc, UWIFI_EVT_AP_STOP, &nw, 0);
	if (w != NULL)
		ok = uwifi_evt_end(w);
	if (ok)
		atomic_add_int(&sc->ap_stop, 1);
	uwifi_evt_note(sc, ok);
}

/* First octet of each element, walking from the beacon's fixed fields. */
static uint16_t
uwifi_tim_offset(struct mbuf *m)
{
	int off, end;

	if (m->m_pkthdr.len < 36)
		return (0);
	off = 36;			/* 24 hdr + 12 fixed fields */
	end = m->m_pkthdr.len;
	while (off + 2 <= end) {
		uint8_t ie[2];

		m_copydata(m, off, 2, ie);
		if (ie[0] == 5)		/* IEEE80211_ELEMID_TIM */
			return ((uint16_t)off);
		if (ie[1] == 0 && ie[0] == 0)	/* padding to the frame end */
			break;
		off += 2 + ie[1];
	}
	return (0);
}

/*
 * The beacon template net80211 built.  The frame's timestamp field is zeroed
 * by net80211 ("set by hardware/driver") and the userspace driver wants the
 * template, not a particular beacon period's stamp, so the copy handed over
 * keeps the zero.  Sent only when the template content changed, not once per
 * beacon period: the timer holds the current template in uvp->bcn_mbuf and
 * ieee80211_beacon_update() rewrites the dynamic IEs (TIM, CSA, ...) in place.
 */
static void
uwifi_evt_beacon(struct uwifi_softc *sc, struct mbuf *m)
{
	struct nl_writer nw;
	struct nl_writer *w;
	uint32_t len = m->m_pkthdr.len;
	uint8_t *buf;
	bool ok = false;

	if (len == 0 || len > UWIFI_FRAME_MAX)
		return;
	w = uwifi_evt_begin(sc, UWIFI_EVT_BEACON, &nw,
	    24 + len + 2 * (NLA_HDRLEN + 8));
	if (w == NULL) {
		uwifi_evt_note(sc, false);
		return;
	}
	buf = malloc(len, M_TEMP, M_NOWAIT);
	if (buf == NULL) {
		nlmsg_abort(w);
		(void)nlmsg_flush(w);
		uwifi_evt_note(sc, false);
		return;
	}
	m_copydata(m, 0, len, buf);
	memset(buf + 24, 0, 8);		/* the timestamp belongs to the air */
	nlattr_add(w, UWIFI_ATTR_FRAME, len, buf);
	nlattr_add_u16(w, UWIFI_ATTR_TIM_OFFSET, uwifi_tim_offset(m));
	free(buf, M_TEMP);
	ok = uwifi_evt_end(w);
	if (ok)
		atomic_add_int(&sc->beacon_tpl, 1);
	uwifi_evt_note(sc, ok);
}

/* ------------------------------------------------------------------ */
/* the A-MPDU driver-side contract: net80211 owns the state machine,   */
/* these hooks mirror it to the userspace driver and count it          */
/* ------------------------------------------------------------------ */

/*
 * net80211 asks this before it starts a session (ieee80211_output.c) and
 * lets the driver override the policy.  The default policy is a per-AC
 * traffic threshold: BE needs 64 pps.  An AP queue that cannot exceed that
 * rate can therefore never start a session through the output path, which is
 * precisely what the AP-mode capture shows (49 fps, no ADDBA request from the
 * AP).  hw.uwifi.ampdu_min_pps lowers the bar for the driver's own request
 * without touching net80211's policy: it is a diagnostic override, 0 keeps
 * the platform default.
 */
static int
uwifi_ampdu_enable(struct ieee80211_node *ni, struct ieee80211_tx_ampdu *tap)
{
	struct uwifi_softc *sc = ni->ni_ic->ic_softc;

	if (uwifi_ampdu_min_pps > 0 &&
	    tap->txa_avgpps >= (u_int)uwifi_ampdu_min_pps)
		return (1);
	if (sc->default_ampdu_enable == NULL)
		return (0);
	return (sc->default_ampdu_enable(ni, tap));
}

/*
 * The ADDBA request is about to leave: this is mac80211's
 * drv_ampdu_action(IEEE80211_AMPDU_TX_START) moment, the point a driver learns
 * a session is being negotiated.  The state block is set up first (the default
 * hook), then the userspace mirror is told.
 */
static int
uwifi_addba_request(struct ieee80211_node *ni, struct ieee80211_tx_ampdu *tap,
    int dialogtoken, int baparamset, int batimeout)
{
	struct uwifi_softc *sc = ni->ni_ic->ic_softc;
	int ret = 1;

	if (sc->default_addba_request != NULL)
		ret = sc->default_addba_request(ni, tap, dialogtoken,
		    baparamset, batimeout);
	if (ret != 0) {
		atomic_add_int(&sc->ampdu_tx_req, 1);
		uwifi_evt_ba(sc, UWIFI_BA_OP_START, ni->ni_macaddr,
		    (uint8_t)(tap->txa_tid & 0xf), 0,
		    (uint16_t)tap->txa_wnd);
	}
	return (ret);
}

/*
 * The peer answered.  mac80211 turns this into
 * drv_ampdu_action(IEEE80211_AMPDU_TX_OPERATIONAL) when the status is
 * success; a refusal is what makes a driver back off, and net80211's own
 * backoff (txa_attempts / txa_nextrequest) already does that for us.
 */
static int
uwifi_addba_response(struct ieee80211_node *ni, struct ieee80211_tx_ampdu *tap,
    int status, int baparamset, int batimeout)
{
	struct uwifi_softc *sc = ni->ni_ic->ic_softc;
	int ret = 1;

	if (sc->default_addba_response != NULL)
		ret = sc->default_addba_response(ni, tap, status, baparamset,
		    batimeout);
	if (status == IEEE80211_STATUS_SUCCESS) {
		atomic_add_int(&sc->ampdu_tx_resp_ok, 1);
		uwifi_evt_ba(sc, UWIFI_BA_OP_OPERATIONAL, ni->ni_macaddr,
		    (uint8_t)(tap->txa_tid & 0xf), (uint16_t)status,
		    (uint16_t)tap->txa_wnd);
	} else {
		atomic_add_int(&sc->ampdu_tx_nak, 1);
		uwifi_evt_ba(sc, UWIFI_BA_OP_NAK, ni->ni_macaddr,
		    (uint8_t)(tap->txa_tid & 0xf), (uint16_t)status, 0);
	}
	return (ret);
}

static void
uwifi_addba_response_timeout(struct ieee80211_node *ni,
    struct ieee80211_tx_ampdu *tap)
{
	struct uwifi_softc *sc = ni->ni_ic->ic_softc;

	atomic_add_int(&sc->ampdu_tx_timeout, 1);
	uwifi_evt_ba(sc, UWIFI_BA_OP_NAK, ni->ni_macaddr,
	    (uint8_t)(tap->txa_tid & 0xf),
	    (uint16_t)IEEE80211_STATUS_UNSPECIFIED, 0);
	if (sc->default_addba_response_timeout != NULL)
		sc->default_addba_response_timeout(ni, tap);
}

static void
uwifi_addba_stop(struct ieee80211_node *ni, struct ieee80211_tx_ampdu *tap)
{
	struct uwifi_softc *sc = ni->ni_ic->ic_softc;

	atomic_add_int(&sc->ampdu_tx_stop, 1);
	uwifi_evt_ba(sc, UWIFI_BA_OP_STOP, ni->ni_macaddr,
	    (uint8_t)(tap->txa_tid & 0xf), 0, 0);
	if (sc->default_addba_stop != NULL)
		sc->default_addba_stop(ni, tap);
}

/*
 * The receive side.  The peer's ADDBA request names the TID in its parameter
 * set (bits 2..5); the stop hook carries no parameter set, so its event's TID
 * is 0 and exists only to keep a gate honest about the transition count.
 */
static int
uwifi_ampdu_rx_start(struct ieee80211_node *ni, struct ieee80211_rx_ampdu *rap,
    int baparamset, int batimeout, int baseqctl)
{
	struct uwifi_softc *sc = ni->ni_ic->ic_softc;
	int ret = 1;

	(void)batimeout;
	(void)baseqctl;
	atomic_add_int(&sc->ampdu_rx_start, 1);
	uwifi_evt_ba(sc, UWIFI_BA_OP_RX_START, ni->ni_macaddr,
	    (uint8_t)((baparamset >> 2) & 0x0f), 0, (uint16_t)rap->rxa_wnd);
	if (sc->default_ampdu_rx_start != NULL)
		ret = sc->default_ampdu_rx_start(ni, rap, baparamset, batimeout,
		    baseqctl);
	return (ret);
}

static void
uwifi_ampdu_rx_stop(struct ieee80211_node *ni, struct ieee80211_rx_ampdu *rap)
{
	struct uwifi_softc *sc = ni->ni_ic->ic_softc;

	atomic_add_int(&sc->ampdu_rx_stop, 1);
	uwifi_evt_ba(sc, UWIFI_BA_OP_RX_STOP, ni->ni_macaddr, 0, 0, 0);
	if (sc->default_ampdu_rx_stop != NULL)
		sc->default_ampdu_rx_stop(ni, rap);
}

/* ------------------------------------------------------------------ */
/* BA_START command: the driver-initiated session start                */
/* ------------------------------------------------------------------ */

struct uwifi_ba_req {
	uint8_t			mac[6];
	uint8_t			tid;
	STAILQ_ENTRY(uwifi_ba_req) next;
};

/*
 * Runs on the net80211 state taskqueue (ic_tq), like the receive path: the
 * ADDBA request it may send goes through the output path and touches node
 * state, so it must serialise with the state machine rather than run on the
 * netlink taskqueue.
 */
static void
uwifi_ba_task(void *arg, int pending)
{
	struct uwifi_softc *sc = arg;
	struct ieee80211com *ic = &sc->ic;
	struct uwifi_ba_req *req;
	struct ieee80211_node *ni;
	struct ieee80211_tx_ampdu *tap;
	struct ieee80211vap *vap;

	(void)pending;
	for (;;) {
		mtx_lock(&sc->sc_mtx);
		req = STAILQ_FIRST(&sc->baq);
		if (req != NULL)
			STAILQ_REMOVE_HEAD(&sc->baq, next);
		mtx_unlock(&sc->sc_mtx);
		if (req == NULL)
			break;
		ni = NULL;
		IEEE80211_LOCK(ic);
		/* One port, one vap in practice; walk them so the station role
		 * (peer = iv_bss, not in ic_sta) works the same way. */
		ni = ieee80211_find_node(&ic->ic_sta, req->mac);
		if (ni == NULL) {
			TAILQ_FOREACH(vap, &ic->ic_vaps, iv_next) {
				if (vap->iv_bss != NULL &&
				    IEEE80211_ADDR_EQ(vap->iv_bss->ni_macaddr,
				    req->mac)) {
					ni = vap->iv_bss;
					break;
				}
			}
		}
		if (ni == NULL) {
			IEEE80211_UNLOCK(ic);
			free(req, M_TEMP);
			continue;
		}
		atomic_add_int(&sc->ba_cmd_hit, 1);
		tap = &ni->ni_tx_ampdu[req->tid];
		if (IEEE80211_AMPDU_REQUESTED(tap)) {
			/*
			 * Already negotiating or running: answer with the
			 * current state instead of sending a second ADDBA
			 * request.  A gate can then see a repeated request
			 * without a second exchange on the air.
			 */
			atomic_add_int(&sc->ba_cmd_busy, 1);
			if (IEEE80211_AMPDU_RUNNING(tap))
				uwifi_evt_ba(sc, UWIFI_BA_OP_OPERATIONAL,
				    ni->ni_macaddr, req->tid, 0,
				    (uint16_t)tap->txa_wnd);
		} else if (ieee80211_ampdu_request(ni, tap) == 0) {
			/* the request could not be set up; net80211 backs off */
			atomic_add_int(&sc->ampdu_tx_nak, 1);
			uwifi_evt_ba(sc, UWIFI_BA_OP_NAK, ni->ni_macaddr,
			    req->tid, (uint16_t)IEEE80211_STATUS_UNSPECIFIED,
			    0);
		}
		IEEE80211_UNLOCK(ic);
		free(req, M_TEMP);
	}
}

/*
 * The removal event needs no capability set: the daemon looks the station up
 * by MAC in the table the STA_ADD built and tears it down there.  Emitting it
 * from the node-free path keeps the userspace table in step with net80211
 * even when the station times out instead of deauthenticating.
 */
static void
uwifi_evt_sta_mac(struct uwifi_softc *sc, uint8_t cmd, const uint8_t mac[6])
{
	struct nl_writer nw;
	struct nl_writer *w;
	bool ok;

	if (mac == NULL) {
		uwifi_evt_note(sc, false);
		return;
	}
	w = uwifi_evt_begin(sc, cmd, &nw, 16 + 2 * (NLA_HDRLEN + 8));
	if (w == NULL) {
		uwifi_evt_note(sc, false);
		return;
	}
	nlattr_add(w, UWIFI_ATTR_MAC, 6, mac);
	ok = uwifi_evt_end(w);
	uwifi_evt_note(sc, ok);
	if (ok && cmd == UWIFI_EVT_STA_REMOVE)
		atomic_add_int(&sc->sta_remove_evt, 1);
}

/* ------------------------------------------------------------------ */
/* transmit                                                            */
/* ------------------------------------------------------------------ */

static void
uwifi_tx_trace(struct uwifi_softc *sc, struct ieee80211_node *ni,
    struct mbuf *m, int raw)
{
	const uint8_t *p;
	struct ieee80211vap *vap;
	uint8_t fc0, fc1, stype;
	uint32_t freq = 0;
	int keydef = -1, keyix = -1, deftxkey = -1;

	if (uwifi_debug == 0 || m->m_pkthdr.len < 24)
		return;
	p = mtod(m, const uint8_t *);
	fc0 = p[0];
	fc1 = p[1];
	if (sc->ic.ic_curchan != NULL)
		freq = sc->ic.ic_curchan->ic_freq;
	if ((fc0 & IEEE80211_FC0_TYPE_MASK) == IEEE80211_FC0_TYPE_DATA) {
		if (uwifi_debug < 1)
			return;
		vap = (ni != NULL) ? ni->ni_vap : NULL;
		if (ni != NULL) {
			keydef = !IEEE80211_KEY_UNDEFINED(&ni->ni_ucastkey);
			keyix = ni->ni_ucastkey.wk_keyix;
		}
		if (vap != NULL)
			deftxkey = vap->iv_def_txkey;
		printf("uwifi: tx data len=%d fc1=0x%02x prot=%d "
		    "ucastkey=%d keyix=%d deftxkey=%d freq=%u ni=%p "
		    "bssid=%s raw=%d\n",
		    m->m_pkthdr.len, fc1, (fc1 & IEEE80211_FC1_PROTECTED) != 0,
		    keydef, keyix, deftxkey, freq, (void *)ni,
		    ni != NULL ? ether_sprintf(ni->ni_bssid) : "-", raw);
		return;
	}
	if (uwifi_debug < 2 ||
	    (fc0 & IEEE80211_FC0_TYPE_MASK) != IEEE80211_FC0_TYPE_MGT)
		return;
	stype = fc0 & IEEE80211_FC0_SUBTYPE_MASK;
	if (stype != IEEE80211_FC0_SUBTYPE_AUTH &&
	    stype != IEEE80211_FC0_SUBTYPE_ASSOC_REQ &&
	    stype != IEEE80211_FC0_SUBTYPE_REASSOC_REQ &&
	    stype != IEEE80211_FC0_SUBTYPE_DEAUTH &&
	    stype != IEEE80211_FC0_SUBTYPE_DISASSOC)
		return;
	printf("uwifi: tx mgmt stype=0x%02x len=%d freq=%u ni=%p raw=%d\n",
	    stype, m->m_pkthdr.len, freq, (void *)ni, raw);
}

/*
 * Count what net80211 is handing the driver.  This is the "before the bridge"
 * side of the loss accounting: tx_mgmt_auth == 0 on a failed join means the
 * AUTH never left net80211; tx_mgmt_auth > 0 and the daemon saw no AUTH
 * isolates the loss to the netlink writer or the receiver.
 */
static void
uwifi_tx_count_frame(struct uwifi_softc *sc, struct mbuf *m)
{
	const uint8_t *p;
	uint8_t fc0, stype;

	if (m->m_len < 1)
		return;
	p = mtod(m, const uint8_t *);
	fc0 = p[0];
	if ((fc0 & IEEE80211_FC0_TYPE_MASK) == IEEE80211_FC0_TYPE_MGT) {
		stype = fc0 & IEEE80211_FC0_SUBTYPE_MASK;
		if (stype == IEEE80211_FC0_SUBTYPE_AUTH)
			atomic_add_int(&sc->tx_mgmt_auth, 1);
		else if (stype == IEEE80211_FC0_SUBTYPE_ASSOC_REQ ||
		    stype == IEEE80211_FC0_SUBTYPE_REASSOC_REQ)
			atomic_add_int(&sc->tx_mgmt_assoc, 1);
		else if (stype == IEEE80211_FC0_SUBTYPE_PROBE_REQ)
			atomic_add_int(&sc->tx_mgmt_probe, 1);
	} else if ((fc0 & IEEE80211_FC0_TYPE_MASK) ==
	    IEEE80211_FC0_TYPE_DATA)
		atomic_add_int(&sc->tx_data, 1);
}

/*
 * The QoS traffic id the frame belongs to, read from the 802.11 header.  The
 * tunnel carries it so the userspace driver can select the same per-TID
 * transmit queue mac80211's ieee80211_get_txq() would have selected; deriving
 * it from the driver's own view of the AC is what left every AP data frame on
 * the voice queue (a freshly allocated skb carries priority 0 = AC_VO).
 */
static uint8_t
uwifi_tid_from_frame(struct mbuf *m)
{
	struct ieee80211_frame wh;
	size_t hlen;
	uint8_t qos[2];

	if (m->m_pkthdr.len < (int)sizeof(wh))
		return (0);
	m_copydata(m, 0, sizeof(wh), &wh);
	if ((wh.i_fc[0] & IEEE80211_FC0_TYPE_MASK) != IEEE80211_FC0_TYPE_DATA)
		return (0);
	if ((wh.i_fc[0] & IEEE80211_FC0_SUBTYPE_QOS_DATA) == 0)
		return (0);
	hlen = sizeof(wh);
	if ((wh.i_fc[1] & IEEE80211_FC1_DIR_MASK) == IEEE80211_FC1_DIR_DSTODS)
		hlen += IEEE80211_ADDR_LEN;
	if (m->m_pkthdr.len < (int)(hlen + 2))
		return (0);
	m_copydata(m, (int)hlen, 2, qos);
	return ((uint8_t)(qos[0] & 0x0f));
}

static int
uwifi_tx_start(struct uwifi_softc *sc, struct ieee80211_node *ni,
    struct mbuf *m, int raw, uint16_t rate_hint)
{
	struct uwifi_tx *tx;
	uint16_t rate = 0;
	uint16_t seq = 0;
	uint32_t flags = 0;
	uint8_t tid;
	bool ok;

	if (m->m_pkthdr.len < 24 || m->m_pkthdr.len > UWIFI_FRAME_MAX)
		return (EMSGSIZE);
	/*
	 * Refuse before queueing: the old code inserted the entry first and
	 * then returned ENETDOWN when the daemon was gone, leaking the mbuf,
	 * the node reference and a txq slot.
	 */
	if (!sc->daemon_up || !sc->radio_up || sc->genl_family == 0)
		return (ENETDOWN);
	uwifi_tx_count_frame(sc, m);
	uwifi_tx_trace(sc, ni, m, raw);
	mtx_lock(&sc->sc_mtx);
	if (sc->ntx >= UWIFI_TXQ_MAX) {
		sc->txq_full++;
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
	tx->birth = ticks;
	TAILQ_INSERT_TAIL(&sc->txq, tx, next);
	sc->ntx++;
	mtx_unlock(&sc->sc_mtx);

	if (ni != NULL) {
		rate = (uint16_t)ni->ni_txrate.dot11rate;
		if (ni->ni_macaddr[0] & 0x01)
			flags |= UWIFI_TX_F_NOACK;
	}
	/*
	 * A raw transmit (ic_raw_xmit) carries its own rate request - the
	 * management/action frames net80211 builds and the BPF inject path
	 * both fill it in - and that request is the frame's, not the node's
	 * running rate: honour it, exactly as a mac80211 driver reads
	 * info->control.rates[0].
	 */
	if (rate_hint != 0)
		rate = rate_hint;
	if (raw)
		flags |= UWIFI_TX_F_RAW;
	if (m->m_pkthdr.len >= 24 && (m->m_data[0] & 0x0c) == 0)
		flags |= UWIFI_TX_F_MGMT;
	/*
	 * net80211 marks a frame it means to send as part of an A-MPDU with
	 * M_AMPDU_MPDU (ieee80211_output.c, once the BA session is RUNNING).
	 * That mark is the platform's per-frame aggregation truth and the only
	 * thing the driver-side descriptor's AGG_EN may be built from; losing
	 * it in the tunnel is why every AP data frame went out as a single
	 * MPDU with AGG_EN clear.
	 */
	if ((m->m_flags & M_AMPDU_MPDU) != 0) {
		flags |= UWIFI_TX_F_AMPDU;
		atomic_add_int(&sc->ampdu_marked, 1);
	}
	if ((m->m_flags & M_TXCB) != 0 || raw)
		flags |= UWIFI_TX_F_RAW;
	tid = uwifi_tid_from_frame(m);
	ok = uwifi_evt_tx(sc, m, tx->cookie, flags, rate, seq, tid);
	if (!ok) {
		/*
		 * The event never reached the writer.  Undo the queue entry and
		 * report the failure to net80211: a frame it believes was sent
		 * (and whose completion never arrives) is exactly the silent
		 * A-class stall.  m/ni stay owned by the caller on error, per
		 * the net80211 transmit contract (see uwifi_transmit()).
		 */
		mtx_lock(&sc->sc_mtx);
		TAILQ_REMOVE(&sc->txq, tx, next);
		sc->ntx--;
		mtx_unlock(&sc->sc_mtx);
		free(tx, M_TEMP);
		atomic_add_int(&sc->tx_evt_fail, 1);
		return (ENOBUFS);
	}
	return (0);
}

static int
uwifi_transmit(struct ieee80211com *ic, struct mbuf *m)
{
	struct uwifi_softc *sc = ic->ic_softc;
	struct ieee80211_node *ni;
	struct ieee80211_frame *wh;
	struct ieee80211_key *k;
	int error;

	/*
	 * ic_transmit() ownership: when this function returns an error,
	 * ieee80211_parent_xmitpkt() reads the node reference back from
	 * m->m_pkthdr.rcvif and frees both the node and the mbuf.  The driver
	 * must therefore leave rcvif untouched and free neither of them on
	 * the error paths (rtwn(4) does the same).  Freeing them here dropped
	 * an extra reference on every failed transmit, which freed nodes that
	 * were still installed as a vap's iv_bss.
	 */
	ni = (struct ieee80211_node *)m->m_pkthdr.rcvif;
	/*
	 * net80211 sets IEEE80211_FC1_PROTECTED in ieee80211_output() but the
	 * actual privacy encapsulation (CCMP header, PN, MIC and the software
	 * encryption) is the driver's job in this net80211 API: the frame
	 * handed to ic_transmit is still plaintext.  if_uwifi never called
	 * this, so the AP saw a "protected" frame carrying a plaintext
	 * LLC/IP payload, dropped it after the CCMP check, and every data
	 * frame (DHCP DISCOVER included) silently vanished - while management
	 * and EAPOL frames, which are never protected, worked.
	 * rtwn(4)/if_rtwn_tx.c has the same pattern.
	 */
	wh = mtod(m, struct ieee80211_frame *);
	if ((wh->i_fc[1] & IEEE80211_FC1_PROTECTED) != 0) {
		k = ni != NULL ? ieee80211_crypto_encap(ni, m) : NULL;
		if (k == NULL)
			return (ENOBUFS);	/* caller frees ni + m */
	}
	error = uwifi_tx_start(sc, ni, m, 0, 0);
	if (error != 0)
		return (error);			/* caller frees ni + m */
	/*
	 * Success: the driver owns the mbuf and the node reference from here;
	 * uwifi_tx_complete()/the reaper release both.
	 */
	m->m_pkthdr.rcvif = NULL;
	return (0);
}

static int
uwifi_raw_xmit(struct ieee80211_node *ni, struct mbuf *m,
    const struct ieee80211_bpf_params *params)
{
	struct uwifi_softc *sc;
	struct ieee80211_key *k;
	int error;

	if (ni == NULL) {
		m_freem(m);
		return (EINVAL);
	}
	sc = ni->ni_ic->ic_softc;
	/*
	 * Same driver-side privacy encapsulation as uwifi_transmit(), for the
	 * raw path: net80211 asks for it through IEEE80211_BPF_CRYPTO (the
	 * same check if_rtwn_tx.c makes).
	 */
	if (params != NULL && (params->ibp_flags & IEEE80211_BPF_CRYPTO) != 0) {
		k = ieee80211_crypto_encap(ni, m);
		if (k == NULL) {
			m_freem(m);		/* caller frees ni */
			return (ENOBUFS);
		}
	}
	error = uwifi_tx_start(sc, ni, m, 1,
	    params != NULL ? params->ibp_rate0 : 0);
	if (error != 0) {
		/*
		 * ic_raw_xmit() ownership: on error ieee80211_raw_output()
		 * frees the node reference, the driver only frees the mbuf
		 * (rtwn(4)/if_rtwn_tx.c does the same).  The old code freed
		 * the node here too, so every failed probe or management
		 * frame released one reference too many.
		 */
		if ((m->m_flags & M_TXCB) != 0)
			ieee80211_process_callback(ni, m, 1);
		m_freem(m);
	}
	return (error);
}

/* ------------------------------------------------------------------ */
/* TX completion (daemon -> kernel)                                    */
/* ------------------------------------------------------------------ */

/*
 * Lost TX completions must not wedge the data path.  Every completed frame
 * is removed from txq by uwifi_tx_complete(); a completion the daemon never
 * sends (HAL/driver status report dropped, daemon bookkeeping miss) used to
 * leave its entry - mbuf, node reference and txq slot - pinned forever.
 * After UWIFI_TXQ_MAX such entries uwifi_tx_start() refused *every* frame
 * with ENOBUFS, management frames included, and the net80211 join then sat
 * in AUTH without ever getting its AUTH frame onto the air.
 *
 * The kernel mbuf/node reference here is only used for the completion
 * callback: the daemon copied the frame before this point, so completing a
 * stale entry (with an error status) is safe even if the radio is still
 * transmitting it.
 */
#define	UWIFI_TX_LIFETIME	(2 * hz)

static void
uwifi_tx_reap(void *arg, int pending)
{
	struct uwifi_softc *sc = arg;
	struct uwifi_tx *tx, *txn;
	TAILQ_HEAD(, uwifi_tx) reap = TAILQ_HEAD_INITIALIZER(reap);
	int now = ticks;

	(void)pending;
	mtx_lock(&sc->sc_mtx);
	if (sc->detaching) {
		mtx_unlock(&sc->sc_mtx);
		return;
	}
	TAILQ_FOREACH_SAFE(tx, &sc->txq, next, txn) {
		if (now - tx->birth < UWIFI_TX_LIFETIME)
			continue;
		TAILQ_REMOVE(&sc->txq, tx, next);
		sc->ntx--;
		sc->tx_reaped++;
		if (tx->m->m_len >= 1 &&
		    (mtod(tx->m, const uint8_t *)[0] & 0x0c) == 0)
			sc->tx_reaped_mgmt++;
		else
			sc->tx_reaped_data++;
		TAILQ_INSERT_TAIL(&reap, tx, next);
	}
	mtx_unlock(&sc->sc_mtx);
	while ((tx = TAILQ_FIRST(&reap)) != NULL) {
		TAILQ_REMOVE(&reap, tx, next);
		ieee80211_tx_complete(tx->ni, tx->m, 0);
		free(tx, M_TEMP);
	}
	taskqueue_enqueue_timeout(sc->ic.ic_tq, &sc->tx_reap_task, hz);
}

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
	if (tx == NULL) {
		sc->txdone_miss++;
		return;
	}
	sc->txdone_ok++;
	{
		int age = (int)(ticks - tx->birth);
		unsigned int b;

		if (age < 0)
			age = 0;
		if (age <= 1)
			b = 0;
		else if (age <= 3)
			b = 1;
		else if (age <= 7)
			b = 2;
		else if (age <= 15)
			b = 3;
		else if (age <= 31)
			b = 4;
		else if (age <= 63)
			b = 5;
		else if (age <= 127)
			b = 6;
		else {
			b = 7;
			if (age <= 511)
				atomic_add_int(&sc->tx_age_128_511, 1);
			else
				atomic_add_int(&sc->tx_age_512_up, 1);
		}
		atomic_add_int(&sc->tx_age[b], 1);
	}
	(void)acked;
	ieee80211_tx_complete(tx->ni, tx->m, rc > 0 ? rc : 0);
	free(tx, M_TEMP);
}

/*
 * Queue a TX completion for the net80211 taskqueue.  The generic-netlink
 * command handler is the wrong context for ieee80211_tx_complete(): it is
 * not serialised with the state machine, scan or input.  Allocation is
 * M_NOWAIT (netlink context); on the unlikely failure complete inline, which
 * is no worse than the previous behaviour.
 */
static void
uwifi_txdone_enqueue(struct uwifi_softc *sc, uint64_t cookie, int acked,
    int rc)
{
	struct uwifi_txdone *td;

	td = malloc(sizeof(*td), M_TEMP, M_NOWAIT);
	if (td == NULL) {
		uwifi_tx_complete(sc, cookie, acked, rc);
		return;
	}
	td->cookie = cookie;
	td->acked = acked;
	td->rc = rc;
	mtx_lock(&sc->sc_mtx);
	STAILQ_INSERT_TAIL(&sc->txdoneq, td, next);
	mtx_unlock(&sc->sc_mtx);
	ieee80211_runtask(&sc->ic, &sc->txdone_task);
}

static void
uwifi_txdone_task(void *arg, int pending)
{
	struct uwifi_softc *sc = arg;
	struct uwifi_txdone *td;

	(void)pending;
	for (;;) {
		mtx_lock(&sc->sc_mtx);
		td = STAILQ_FIRST(&sc->txdoneq);
		if (td != NULL)
			STAILQ_REMOVE_HEAD(&sc->txdoneq, next);
		mtx_unlock(&sc->sc_mtx);
		if (td == NULL)
			break;
		uwifi_tx_complete(sc, td->cookie, td->acked, td->rc);
		free(td, M_TEMP);
	}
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
	struct ieee80211_rx_stats rxs;
	struct ieee80211_node *ni;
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
		/*
		 * Resolve the sender's node before handing the frame up.  The
		 * all-vaps path always uses the vap's bss node, which is right
		 * for the station role but wrong for an access point: hostap
		 * would answer every client AUTH/ASSOC as "not authenticated"
		 * (the frame arrives on the bss node) and the CCMP receive
		 * path would look the key up on the wrong node.  Real drivers
		 * resolve the node per frame and fall back to the all-vaps
		 * delivery only when the node is unknown (scan, probe, first
		 * association).
		 */
		/*
		 * Classify before delivery: the counters say whether the AUTH
		 * reached the kernel at all, independent of what net80211 then
		 * does with it.
		 */
		if (rx->m->m_len >= 24) {
			const uint8_t *f = mtod(rx->m, const uint8_t *);

			if ((f[4] & 0x01) == 0 &&
			    IEEE80211_ADDR_EQ(f + 4, sc->ic.ic_macaddr))
				atomic_add_int(&sc->rx_uni_ap, 1);
			if ((f[0] & 0x0c) == 0x00) {
				switch (f[0] & 0xf0) {
				case 0xb0:
					atomic_add_int(&sc->rx_mgmt_auth, 1);
					break;
				case 0x00:
				case 0x20:
					atomic_add_int(&sc->rx_mgmt_assoc, 1);
					break;
				case 0x40:
					atomic_add_int(&sc->rx_mgmt_probe, 1);
					break;
				default:
					atomic_add_int(&sc->rx_other, 1);
					break;
				}
			} else if ((f[0] & 0x0c) == 0x08) {
				atomic_add_int(&sc->rx_data, 1);
			} else {
				atomic_add_int(&sc->rx_other, 1);
			}
		} else {
			atomic_add_int(&sc->rx_short, 1);
		}
		/*
		 * Monitor receive path: every frame carries the timestamp and
		 * antenna signal the tap will show.  The channel field is
		 * filled by net80211 from ic_curchan when the frame is handed
		 * to the monitor vap, so the announce side only has to fill
		 * the fields that are per frame.
		 */
		if (ieee80211_radiotap_active(&sc->ic)) {
			sc->sc_rxtap.wr_flags = 0;
			sc->sc_rxtap.wr_dbm_antsignal = rx->rssi;
		}
		ni = NULL;
		if (rx->m->m_len >= sizeof(struct ieee80211_frame_min))
			ni = ieee80211_find_rxnode(&sc->ic,
			    mtod(rx->m, const struct ieee80211_frame_min *));
		if (ni != NULL) {
			bzero(&rxs, sizeof(rxs));
			rxs.r_flags = IEEE80211_R_NF | IEEE80211_R_RSSI;
			rxs.c_nf = rx->nf;
			rxs.c_rssi = rx->rssi;
			if (ieee80211_add_rx_params(rx->m, &rxs) != 0)
				(void)ieee80211_input_mimo(ni, rx->m);
			else
				m_freem(rx->m);
			ieee80211_free_node(ni);
		} else {
			(void)ieee80211_input_all(&sc->ic, rx->m, rx->rssi,
			    rx->nf);
		}
		atomic_add_int(&sc->rx_stack, 1);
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
		/*
		 * The userspace radio is considered up from this point: START
		 * was queued before net80211 starts the scan/join state
		 * machine, so no frame is accepted while the HAL has not been
		 * told to start.  This keeps the TX queue from filling with
		 * frames whose completion can never arrive.
		 */
		sc->radio_up = 1;
		ieee80211_start_all(ic);
	} else if (ic->ic_nrunning == 0) {
		sc->radio_up = 0;
		uwifi_evt_simple(sc, UWIFI_EVT_STOP);
	}
}

/*
 * The radio is a dual-band part: the HAL carries the 2.4 GHz and the 5 GHz
 * channel plans and the driver programs both, so advertise both bands to
 * net80211 and let its scan/join walk them.
 *
 * The 5 GHz list is the non-DFS subset.  A DFS channel needs radar detection
 * and CSA handling that this bridge does not have yet, so those channels are
 * left out rather than advertised half-done.  The width stays 20 MHz: the
 * interface's HT capabilities carry no 40 MHz bit.
 */
static void
uwifi_getradiocaps(struct ieee80211com *ic, int maxchans, int *nchans,
    struct ieee80211_channel chans[])
{
	static const uint8_t chan_5ghz[] =
	    { 36, 40, 44, 48, 149, 153, 157, 161, 165 };
	uint8_t bands[IEEE80211_MODE_BYTES];

	*nchans = 0;
	memset(bands, 0, sizeof(bands));
	setbit(bands, IEEE80211_MODE_11B);
	setbit(bands, IEEE80211_MODE_11G);
	setbit(bands, IEEE80211_MODE_11NG);
	ieee80211_add_channels_default_2ghz(chans, maxchans, nchans, bands, 0);

	setbit(bands, IEEE80211_MODE_11A);
	setbit(bands, IEEE80211_MODE_11NA);
	ieee80211_add_channel_list_5ghz(chans, maxchans, nchans, chan_5ghz,
	    nitems(chan_5ghz), bands, 0);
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
	struct uwifi_vap *uvp;
	struct ieee80211vap *vap;
	uint8_t myaddr[IEEE80211_ADDR_LEN] = { 0 };

	if (opmode != IEEE80211_M_STA && opmode != IEEE80211_M_MONITOR &&
	    opmode != IEEE80211_M_HOSTAP)
		return (NULL);
	uvp = malloc(sizeof(*uvp), M_80211_VAP, M_WAITOK | M_ZERO);
	vap = &uvp->vap;
	if (ieee80211_vap_setup(ic, vap, name, unit, opmode,
	    flags | IEEE80211_CLONE_NOBEACONS, bssid) != 0) {
		free(uvp, M_80211_VAP);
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
	/*
	 * Access-point mode: net80211 does not transmit beacons for any driver
	 * (it only builds them), so the vap owns a soft-beacon timer.  The
	 * timer runs on the net80211 taskqueue so it serialises with the state
	 * machine and the receive path.  The HAL assigns one firmware mac-id
	 * per station, so the AID space stops at the driver's mac-id limit
	 * (rtw88 RTW_MAX_MAC_ID_NUM is 32; one client is the design point).
	 */
	if (opmode == IEEE80211_M_HOSTAP) {
		if (uwifi_plain_beacon) {
			vap->iv_flags &= ~(IEEE80211_F_DOTH |
			    IEEE80211_F_ATHEROS);
			vap->iv_flags_ext &= ~IEEE80211_FEXT_DOTD;
			vap->iv_flags_ht &= ~IEEE80211_FHT_HTCOMPAT;
		}
		TIMEOUT_TASK_INIT(ic->ic_tq, &uvp->bcn_task, 0,
		    uwifi_beacon_task, vap);
		vap->iv_update_beacon = uwifi_update_beacon;
		vap->iv_max_aid = 31;
	}
	ieee80211_vap_attach(vap, ieee80211_media_change,
	    ieee80211_media_status, myaddr);
	if (opmode == IEEE80211_M_MONITOR)
		printf("uwifi: monitor vap %s (receive filter)\n",
		    name != NULL ? name : "monitor");
	uwifi_evt_vif(sc, UWIFI_EVT_VIF_ADD, (uint8_t)opmode, myaddr);
	return (vap);
}

/*
 * Mark the beacon dirty.  The timer rebuilds the frame from the current vap
 * state on every tick, so the only thing to do here is to remember that the
 * cached template may be stale (TIM bitmap, RSN IE from the authenticator,
 * CSA/quiet elements all reach the driver through this hook).
 */
static void
uwifi_update_beacon(struct ieee80211vap *vap, int item)
{
	struct uwifi_softc *sc = vap->iv_ic->ic_softc;
	struct uwifi_vap *uvp = (struct uwifi_vap *)vap;

	(void)item;
	mtx_lock(&sc->sc_mtx);
	uvp->bcn_dirty = 1;
	mtx_unlock(&sc->sc_mtx);
}

static void
uwifi_vap_delete(struct ieee80211vap *vap)
{
	struct uwifi_softc *sc = vap->iv_ic->ic_softc;
	struct uwifi_vap *uvp = (struct uwifi_vap *)vap;

	if (vap->iv_opmode == IEEE80211_M_HOSTAP) {
		mtx_lock(&sc->sc_mtx);
		uvp->bcn_running = 0;
		mtx_unlock(&sc->sc_mtx);
		taskqueue_cancel_timeout(vap->iv_ic->ic_tq, &uvp->bcn_task,
		    NULL);
		taskqueue_drain_timeout(vap->iv_ic->ic_tq, &uvp->bcn_task);
		if (uvp->bcn_mbuf != NULL) {
			m_freem(uvp->bcn_mbuf);
			uvp->bcn_mbuf = NULL;
		}
	}
	uwifi_evt_simple(sc, UWIFI_EVT_VIF_REMOVE);
	ieee80211_vap_detach(vap);
	free(uvp, M_80211_VAP);
}

/*
 * The net80211 WME update task (vap_update_wme) calls the com's wme_update
 * when the vap has no per-vap handler; net80211 provides no default, every
 * driver must supply one.  The virtual radio has no hardware WME registers:
 * the HAL's rtw88 owns the EDCA configuration, so this is a no-op.
 */
/*
 * net80211 calls this when the WME/EDCA parameters change - for an access
 * point that is hostapd configuring the queues, which mac80211 reports to a
 * driver as conf_tx().  Emit the vif configuration again so the userspace
 * driver programs the same EDCA the beacon advertises.
 */
static int
uwifi_wme_update(struct ieee80211com *ic)
{
	struct uwifi_softc *sc = ic->ic_softc;
	struct ieee80211vap *vap;

	TAILQ_FOREACH(vap, &ic->ic_vaps, iv_next) {
		if (vap->iv_opmode == IEEE80211_M_HOSTAP &&
		    ((struct uwifi_vap *)vap)->ap_running)
			uwifi_evt_apcfg(sc, vap);
	}
	return (0);
}

/* ------------------------------------------------------------------ */
/* access point: soft beacons and per-client station events            */
/* ------------------------------------------------------------------ */

/*
 * The frame's timestamp field.  ieee80211_beacon_alloc() zeroes it ("set by
 * hardware/driver", net80211) because every real driver has a TSF; this radio
 * has no beacon offload, so the kernel fills it from the monotonic clock
 * before the frame is handed to the tunnel.  Without it clients see TSF=0 and
 * some power-save/TSF-sync paths behave badly.
 */
static void
uwifi_beacon_tsf(struct mbuf *m)
{
	struct timeval tv;
	uint8_t tsf[8];

	microuptime(&tv);
	le64enc(tsf, (uint64_t)tv.tv_sec * 1000000 + (uint64_t)tv.tv_usec);
	m_copyback(m, 24, sizeof(tsf), tsf);
}

static int
uwifi_beacon_ticks(struct ieee80211vap *vap)
{
	int intval = 100;		/* TU; hostapd default beacon interval */

	if (vap->iv_bss != NULL && vap->iv_bss->ni_intval != 0)
		intval = vap->iv_bss->ni_intval;
	/* one TU is 1024 us, hz is ticks per second */
	intval = (hz * intval * 1024) / 1000000;
	return (intval > 0 ? intval : 1);
}

/* FNV-1a over the template's *content*, to tell "the template changed" from
 * "another beacon period went by".  The hash starts past the 802.11 header and
 * the timestamp (offset 32 = the frame body from the beacon-interval field),
 * because the header carries the per-frame sequence number and the timestamp
 * is per-period: hashing them makes every beacon look like a template change
 * and turns the event into a per-period BSS_CHANGED_BEACON (measured on the
 * first v4 boot: 785 template events, 796 bss_changed calls). */
static uint32_t
uwifi_beacon_fp(struct mbuf *m)
{
	uint32_t h = 2166136261u;
	uint8_t buf[128];
	int off, end, n, i;

	end = m->m_pkthdr.len;
	for (off = 32; off < end; off += n) {
		n = end - off;
		if (n > (int)sizeof(buf))
			n = (int)sizeof(buf);
		m_copydata(m, off, n, buf);
		for (i = 0; i < n; i++) {
			h ^= buf[i];
			h *= 16777619u;
		}
	}
	return (h);
}

/*
 * One beacon period.  Runs on the net80211 taskqueue (ic_tq), serialised with
 * the state machine and the receive path.  The frame is rebuilt from the live
 * vap state (TIM bitmap, RSN/WPA IE installed by the authenticator, CSA and
 * quiet elements) and leaves through the ordinary transmit tunnel, so the
 * userspace radio treats it exactly like any other management frame.
 */
static void
uwifi_beacon_task(void *arg, int pending)
{
	struct ieee80211vap *vap = arg;
	struct uwifi_vap *uvp = (struct uwifi_vap *)vap;
	struct ieee80211com *ic = vap->iv_ic;
	struct uwifi_softc *sc = ic->ic_softc;
	struct mbuf *m, *copy;
	uint32_t fp;
	int running, dirty;

	(void)pending;
	mtx_lock(&sc->sc_mtx);
	running = uvp->bcn_running;
	dirty = uvp->bcn_dirty;
	uvp->bcn_dirty = 0;
	mtx_unlock(&sc->sc_mtx);
	if (!running || vap->iv_state != IEEE80211_S_RUN ||
	    vap->iv_bss == NULL)
		return;
	if (vap->iv_bss->ni_chan == NULL ||
	    vap->iv_bss->ni_chan == IEEE80211_CHAN_ANYC)
		goto rearm;
	if (dirty && uvp->bcn_mbuf != NULL) {
		m_freem(uvp->bcn_mbuf);
		uvp->bcn_mbuf = NULL;
	}
	if (uvp->bcn_mbuf == NULL) {
		uvp->bcn_mbuf = ieee80211_beacon_alloc(vap->iv_bss);
		if (uvp->bcn_mbuf == NULL) {
			atomic_add_int(&sc->bcn_fail, 1);
			goto rearm;
		}
		(void)ieee80211_beacon_update(vap->iv_bss, uvp->bcn_mbuf, 0);
	} else if (ieee80211_beacon_update(vap->iv_bss, uvp->bcn_mbuf, 0) != 0) {
		/* dynamic part outgrew the template: rebuild it */
		m_freem(uvp->bcn_mbuf);
		uvp->bcn_mbuf = ieee80211_beacon_alloc(vap->iv_bss);
		if (uvp->bcn_mbuf == NULL) {
			atomic_add_int(&sc->bcn_fail, 1);
			goto rearm;
		}
		(void)ieee80211_beacon_update(vap->iv_bss, uvp->bcn_mbuf, 0);
	}
	/*
	 * Hand the driver the template, not every period's frame.  The
	 * reserved-page path downloads the beacon once and keeps it; what it
	 * needs to know is when the content changed (a client entering power
	 * save rewrites the TIM, a key change rewrites the RSN element).
	 */
	fp = uwifi_beacon_fp(uvp->bcn_mbuf);
	if (!uvp->bcn_fp_valid || fp != uvp->bcn_fp) {
		uvp->bcn_fp = fp;
		uvp->bcn_fp_valid = 1;
		uwifi_evt_beacon(sc, uvp->bcn_mbuf);
	}
	m = uvp->bcn_mbuf;
	copy = m_copym(m, 0, M_COPYALL, M_NOWAIT);
	if (copy == NULL) {
		atomic_add_int(&sc->bcn_fail, 1);
		goto rearm;
	}
	uwifi_beacon_tsf(copy);
	if (uwifi_tx_start(sc, NULL, copy, 1, 0) != 0) {
		atomic_add_int(&sc->bcn_fail, 1);
		/* on error the caller keeps ownership of the mbuf */
		m_freem(copy);
	} else {
		atomic_add_int(&sc->bcn_sent, 1);
	}
rearm:
	mtx_lock(&sc->sc_mtx);
	running = uvp->bcn_running;
	mtx_unlock(&sc->sc_mtx);
	if (running)
		taskqueue_enqueue_timeout(ic->ic_tq, &uvp->bcn_task,
		    uwifi_beacon_ticks(vap));
}

/*
 * A client associated.  net80211 hands the driver the fully negotiated node
 * (AID, rate set, HT capabilities); the daemon turns that into a userspace
 * station record so the HAL can program the firmware rate table and per-peer
 * transmit state.
 */
static void
uwifi_newassoc(struct ieee80211_node *ni, int isnew)
{
	struct ieee80211vap *vap = ni->ni_vap;
	struct uwifi_softc *sc;

	if (vap == NULL || vap->iv_opmode != IEEE80211_M_HOSTAP)
		return;
	if (!isnew || ni == vap->iv_bss)
		return;
	sc = vap->iv_ic->ic_softc;
	uwifi_evt_sta(sc, UWIFI_EVT_STA_ADD, ni);
}

/*
 * A node is being freed.  For access-point client nodes this is the end of
 * the userspace station's life (deauth, disassoc or inactivity timeout); the
 * event carries the MAC only, the daemon finds the record it built at
 * association.  Runs in any context: the netlink writer allocates without
 * sleeping (the same contract the TX path relies on).
 */
static void
uwifi_node_free(struct ieee80211_node *ni)
{
	struct ieee80211vap *vap = ni->ni_vap;
	struct uwifi_softc *sc = ni->ni_ic->ic_softc;
	void (*freefn)(struct ieee80211_node *);

	if (vap != NULL && vap->iv_opmode == IEEE80211_M_HOSTAP &&
	    ni != vap->iv_bss &&
	    (ni->ni_associd != 0 ||
	     (ni->ni_flags & IEEE80211_NODE_ASSOCID) != 0)) {
		uwifi_evt_sta_mac(sc, UWIFI_EVT_STA_REMOVE, ni->ni_macaddr);
		/* net80211 frees the node without stopping its BA sessions; the
		 * userspace mirror must not keep aggregation latched for a peer
		 * that is gone. */
		uwifi_evt_ba_stop_all(sc, ni);
	}
	freefn = sc->default_node_free;
	if (freefn != NULL && freefn != uwifi_node_free)
		freefn(ni);
}

static int
uwifi_newstate(struct ieee80211vap *vap, enum ieee80211_state nstate, int arg)
{
	struct uwifi_softc *sc = vap->iv_ic->ic_softc;
	struct uwifi_vap *uvp = (struct uwifi_vap *)vap;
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
			/*
			 * A monitor vap has no association state to program:
			 * its "RUN" is the driver's receive-filter transition,
			 * and telling the bridge BSS_CHANGED_ASSOC would make
			 * the station path install a BSSID/ASSOC state for the
			 * anchor port.
			 */
			if (vap->iv_opmode != IEEE80211_M_MONITOR)
				uwifi_evt_bss(sc, vap);
			break;
		case IEEE80211_S_RUN:
			if (uwifi_no_shpreamble)
				vap->iv_flags &= ~IEEE80211_F_SHPREAMBLE;
			if (vap->iv_opmode != IEEE80211_M_MONITOR)
				uwifi_evt_bss(sc, vap);
			if (vap->iv_opmode == IEEE80211_M_HOSTAP) {
				/*
				 * The access point is up: start the soft-beacon
				 * timer.  This replaces the bss-node station
				 * notification the station mode sends, because
				 * in hostap the bss node is the AP itself.
				 */
				mtx_lock(&sc->sc_mtx);
				uvp->bcn_running = 1;
				mtx_unlock(&sc->sc_mtx);
				/*
				 * The AP's real configuration: same moment
				 * mac80211 calls start_ap()/bss_info_changed()
				 * and conf_tx().  The bridge used to replay
				 * hard-coded values from a knob; this is the
				 * authenticator's own configuration.
				 */
				uvp->ap_running = 1;
				uwifi_evt_apcfg(sc, vap);
				taskqueue_enqueue_timeout(vap->iv_ic->ic_tq,
				    &uvp->bcn_task, 1);
			} else if (vap->iv_opmode == IEEE80211_M_STA &&
			    vap->iv_bss != NULL) {
				uwifi_evt_sta(sc, UWIFI_EVT_STA_ADD,
				    vap->iv_bss);
			}
			break;
		case IEEE80211_S_INIT:
		case IEEE80211_S_SCAN:
			if (vap->iv_opmode == IEEE80211_M_HOSTAP) {
				mtx_lock(&sc->sc_mtx);
				uvp->bcn_running = 0;
				mtx_unlock(&sc->sc_mtx);
				if (uvp->ap_running) {
					uvp->ap_running = 0;
					uwifi_evt_ap_stop(sc);
				}
			}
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
	struct genlmsghdr *ghdr;
	struct nlattr *a;

	(void)npt;
	/*
	 * The generic-netlink core does not compare a command's protocol
	 * version with the family's (it only stores the family version and
	 * reports it), so the tunnel enforces its own contract here: a
	 * half-version daemon must not attach and then run with missing
	 * semantics (version 4 added the A-MPDU and AP-configuration
	 * attributes; a version 3 daemon would silently drop all of them).
	 */
	ghdr = (struct genlmsghdr *)((char *)hdr + NLMSG_HDRLEN);
	if (ghdr->version != UWIFI_GENL_VERSION) {
		printf("uwifi: daemon speaks protocol %u, kernel expects %u; "
		    "refusing attach\n", (unsigned)ghdr->version,
		    (unsigned)UWIFI_GENL_VERSION);
		return (EPROTO);
	}
	if (!sc->daemon_up)
		printf("uwifi: daemon attached (protocol %u)\n",
		    (unsigned)ghdr->version);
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
		if (sc->running) {
			uwifi_evt_simple(sc, UWIFI_EVT_START);
			sc->radio_up = 1;
		}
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
	sc->radio_up = 0;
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
	uwifi_txdone_enqueue(sc, cookie, acked, rc);
	return (0);
}

/*
 * BA_START: the driver-side session request.  net80211's own start path is
 * traffic-gated per AC (64 pps for BE) and an AP queue whose throughput is
 * held down by that very lack of aggregation never crosses it; the driver
 * knows a queue has frames and asks here, which is what mac80211's
 * ieee80211_start_tx_ba_session() does for a driver-initiated start.  The
 * request is handled on the net80211 taskqueue (see uwifi_ba_task).
 */
static int
uwifi_genl_ba_start(struct nlmsghdr *hdr, struct nl_pstate *npt)
{
	struct uwifi_softc *sc = &uwifi_sc;
	struct uwifi_ba_req *req;
	struct nlattr *a;
	uint8_t tid;

	(void)npt;
	a = uwifi_attr_find(hdr, UWIFI_ATTR_MAC);
	if (a == NULL || NLA_DATA_LEN(a) < 6)
		return (EINVAL);
	req = malloc(sizeof(*req), M_TEMP, M_NOWAIT);
	if (req == NULL)
		return (ENOMEM);
	memset(req, 0, sizeof(*req));
	memcpy(req->mac, NLA_DATA(a), 6);
	a = uwifi_attr_find(hdr, UWIFI_ATTR_TID);
	if (a == NULL || NLA_DATA_LEN(a) < 1) {
		free(req, M_TEMP);
		return (EINVAL);
	}
	tid = *(uint8_t *)NLA_DATA(a);
	if (tid >= WME_NUM_TID) {
		free(req, M_TEMP);
		return (EINVAL);
	}
	req->tid = tid;
	atomic_add_int(&sc->ba_cmd, 1);
	mtx_lock(&sc->sc_mtx);
	STAILQ_INSERT_TAIL(&sc->baq, req, next);
	mtx_unlock(&sc->sc_mtx);
	ieee80211_runtask(&sc->ic, &sc->ba_task);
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
	{ .cmd_num = UWIFI_CMD_BA_START, .cmd_name = "ba_start",
	  .cmd_cb = uwifi_genl_ba_start },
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
	STAILQ_INIT(&sc->txdoneq);
	STAILQ_INIT(&sc->baq);
	TASK_INIT(&sc->rx_task, 0, uwifi_rx_task, sc);
	TASK_INIT(&sc->txdone_task, 0, uwifi_txdone_task, sc);
	TASK_INIT(&sc->ba_task, 0, uwifi_ba_task, sc);

	error = uwifi_genl_register(sc);
	if (error != 0) {
		printf("uwifi: netlink family registration failed\n");
		return (error);
	}

	ic->ic_name = "uwifi0";
	ic->ic_softc = sc;
	ic->ic_phytype = IEEE80211_T_OFDM;
	ic->ic_opmode = IEEE80211_M_STA;
	{
		char *env;

		env = kern_getenv("hw.uwifi.no_shpreamble");
		if (env != NULL) {
			if (env[0] == '1')
				uwifi_no_shpreamble = 1;
			freeenv(env);
		}
	}
	ic->ic_caps = IEEE80211_C_STA | IEEE80211_C_MONITOR |
	    IEEE80211_C_HOSTAP |
	    IEEE80211_C_WPA | IEEE80211_C_WME | IEEE80211_C_SHPREAMBLE |
	    IEEE80211_C_SHSLOT | IEEE80211_C_TXPMGT;
	if (uwifi_no_shpreamble)
		ic->ic_caps &= ~IEEE80211_C_SHPREAMBLE;
	/*
	 * The HT capabilities are the driver's declaration of what the radio
	 * and the driver can do.  net80211 derives the per-vap A-MPDU TX policy
	 * from them (`ieee80211_ht.c: if (vap->iv_htcaps &
	 * IEEE80211_HTC_AMPDU) vap->iv_flags_ht |= IEEE80211_FHT_AMPDU_TX`),
	 * and the transmit path only marks a frame as part of an A-MPDU when
	 * that vap flag is set (`ieee80211_output.c: do_ampdu`).  Without
	 * IEEE80211_HTC_AMPDU the access point comes up with `-ampdutx`, so no
	 * AP data frame is ever handed down as an A-MPDU (measured 2026-12-02:
	 * `ampdu_marked=0` with a running BA session).
	 *
	 * Declaring it is not enabled by default yet: the first image that did
	 * (2026-12-02 17:05, module 284651b3) brought the AP's data path down -
	 * ping 0/20, board-shell unresponsive for 2x120 s, iperf invalid - while
	 * the platform started marking frames (`ampdu_tx=21`).  The failure mode
	 * is not diagnosed yet: with the bit declared the access point associates
	 * and completes WPA2, then loses every unicast data frame (measured: the
	 * air shows the AP's frames ACKed by the peer's radio while ping stays
	 * 0/20, and the peer never sends a BlockAck, so the aggregated transmit
	 * path is what fails).  A-MPDU TX is not required for the throughput gate -
	 * a fixed MCS single MPDU already carries far more than 10 Mbit/s - so the
	 * bit stays undeclared until the aggregation path is understood.  The
	 * measurement record lives outside this source tree.
	 */
	ic->ic_htcaps = IEEE80211_HTCAP_SHORTGI20 |
	    IEEE80211_HTCAP_MAXAMSDU_3839 | IEEE80211_HTC_HT;
	ic->ic_txstream = 1;
	ic->ic_rxstream = 1;
	ic->ic_wme.wme_update = uwifi_wme_update;
	uwifi_getradiocaps(ic, IEEE80211_CHAN_MAX, &ic->ic_nchans,
	    ic->ic_channels);
	ieee80211_ifattach(ic);
	/*
	 * Monitor support: attach the radiotap headers before any vap can be
	 * created.  Without this a monitor vap's first frame hits
	 * ieee80211_radiotap_rx() with ic_rh == NULL and net80211 KASSERTs.
	 */
	ieee80211_radiotap_attach(ic,
	    &sc->sc_txtap.wt_ihdr, sizeof(sc->sc_txtap),
	    UWIFI_TX_RADIOTAP_PRESENT,
	    &sc->sc_rxtap.wr_ihdr, sizeof(sc->sc_rxtap),
	    UWIFI_RX_RADIOTAP_PRESENT);
	/*
	 * ieee80211_ifattach installs net80211's own default channel-list
	 * callback over whatever the driver set before it.  Keep ours so a
	 * later re-query (the channel-list ioctl, a regdomain change) still
	 * reports both bands; the array filled above is what ifattach itself
	 * reads.  The ordering matches the other drivers (for example rtwn).
	 */
	ic->ic_getradiocaps = uwifi_getradiocaps;
	/*
	 * The A-MPDU driver-side contract.  ieee80211_ifattach() installed
	 * net80211's defaults (ieee80211_ampdu_enable / addba_* in
	 * ieee80211_ht.c); keep them and wrap them so the userspace driver is
	 * told about every transition - the same points at which mac80211
	 * calls drv_ampdu_action().  Overriding instead of wrapping would throw
	 * away net80211's own timers, retries and backoff.
	 */
	sc->default_ampdu_enable = ic->ic_ampdu_enable;
	ic->ic_ampdu_enable = uwifi_ampdu_enable;
	sc->default_addba_request = ic->ic_addba_request;
	ic->ic_addba_request = uwifi_addba_request;
	sc->default_addba_response = ic->ic_addba_response;
	ic->ic_addba_response = uwifi_addba_response;
	sc->default_addba_response_timeout = ic->ic_addba_response_timeout;
	ic->ic_addba_response_timeout = uwifi_addba_response_timeout;
	sc->default_addba_stop = ic->ic_addba_stop;
	ic->ic_addba_stop = uwifi_addba_stop;
	sc->default_ampdu_rx_start = ic->ic_ampdu_rx_start;
	ic->ic_ampdu_rx_start = uwifi_ampdu_rx_start;
	sc->default_ampdu_rx_stop = ic->ic_ampdu_rx_stop;
	ic->ic_ampdu_rx_stop = uwifi_ampdu_rx_stop;
	TIMEOUT_TASK_INIT(ic->ic_tq, &sc->tx_reap_task, 0, uwifi_tx_reap, sc);
	taskqueue_enqueue_timeout(ic->ic_tq, &sc->tx_reap_task, hz);
	ic->ic_raw_xmit = uwifi_raw_xmit;
	ic->ic_transmit = uwifi_transmit;
	ic->ic_parent = uwifi_parent;
	ic->ic_set_channel = uwifi_set_channel;
	ic->ic_scan_start = uwifi_scan_start;
	ic->ic_scan_end = uwifi_scan_end;
	ic->ic_vap_create = uwifi_vap_create;
	ic->ic_vap_delete = uwifi_vap_delete;
	/*
	 * Per-client station notifications for the access-point role.  The
	 * node-free hook is wrapped (net80211 installed its own in
	 * ieee80211_ifattach), the association hook is only meaningful for
	 * hostap: the station role's peer is the bss node, which the state
	 * machine already reports.
	 */
	sc->default_node_free = ic->ic_node_free;
	ic->ic_node_free = uwifi_node_free;
	ic->ic_newassoc = uwifi_newassoc;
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
	struct uwifi_txdone *td;

	ieee80211_draintask(&sc->ic, &sc->rx_task);
	ieee80211_draintask(&sc->ic, &sc->txdone_task);
	ieee80211_draintask(&sc->ic, &sc->ba_task);
	mtx_lock(&sc->sc_mtx);
	sc->detaching = 1;
	mtx_unlock(&sc->sc_mtx);
	taskqueue_cancel_timeout(sc->ic.ic_tq, &sc->tx_reap_task, NULL);
	taskqueue_drain_timeout(sc->ic.ic_tq, &sc->tx_reap_task);
	ieee80211_radiotap_detach(&sc->ic);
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
	while ((td = STAILQ_FIRST(&sc->txdoneq)) != NULL) {
		STAILQ_REMOVE_HEAD(&sc->txdoneq, next);
		free(td, M_TEMP);
	}
	{
		struct uwifi_ba_req *br;

		while ((br = STAILQ_FIRST(&sc->baq)) != NULL) {
			STAILQ_REMOVE_HEAD(&sc->baq, next);
			free(br, M_TEMP);
		}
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
MODULE_VERSION(uwifi, 2);
MODULE_DEPEND(uwifi, wlan, 1, 1, 1);
MODULE_DEPEND(uwifi, netlink, 1, 1, 1);
