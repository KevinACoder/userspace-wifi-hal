/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * uwifi_genl.h -- the kernel<->userspace frame tunnel of the FreeBSD
 * if_uwifi bridge.
 *
 * One generic-netlink family carries everything between the kernel
 * net80211 driver (if_uwifi) and the userspace HAL daemon:
 *
 *   kernel -> user (multicast group "events"):
 *       TX          an MPDU the net80211 wants on air (cookie, rate, TID,
 *                   flags - the flags carry whether net80211 marked the frame
 *                   as part of an A-MPDU)
 *       SCAN_START  a software scan begins
 *       SCAN_CHAN   tune to a scan channel (freq, dwell)
 *       SCAN_END    the scan window closed
 *       SET_CHANNEL tune to the operating channel
 *       VIF_ADD     a vap was created (type, mac)
 *       VIF_REMOVE
 *       START       the driver should start the HAL
 *       STOP
 *       BSS         association state/bssid/aid changed
 *       STA_ADD/REMOVE  a station was associated/removed; STA_ADD also
 *                       carries the negotiated rate/HT capability set
 *                       (version 3).  STA_REMOVE carries the MAC only: the
 *                       daemon tears down the station record it built at
 *                       association.  In the access-point role both are per
 *                       client; in the station role STA_ADD is the peer AP.
 *       BA          a block-ack session transition.  net80211 owns the ADDBA
 *                   state machine (it sends the requests, answers the peer's
 *                   and runs the timeouts); the driver only mirrors the state
 *                   so its transmit path knows which TIDs are aggregated.
 *                   This event is that mirror: START (negotiation began),
 *                   OPERATIONAL (peer accepted), NAK (peer refused),
 *                   STOP (session torn down), RX_START/RX_STOP (our receive
 *                   side).  Version 4.
 *       APCFG       the access point reached RUN: the real ssid/bssid/beacon
 *                   interval/DTIM/HT flags/EDCA the authenticator configured.
 *                   This is what used to be replayed from hard-coded values.
 *                   Version 4.
 *       AP_STOP     the access point left RUN (vap down, channel change, ...).
 *                   Version 4.
 *       BEACON      the beacon template net80211 built (whole MPDU, TSF field
 *                   zeroed) and the TIM element's offset inside it, so the
 *                   driver's reserved-page path can download the same frame
 *                   the air carries.  Sent when the template is (re)built or
 *                   became dirty, not once per beacon.  Version 4.
 *
 *   user -> kernel (commands):
 *       ATTACH      the daemon is up and owns the radio (mac)
 *       DETACH
 *       RX          a received MPDU (frame, freq, rssi)
 *       TX_DONE     a transmitted frame completed (cookie, acked, rc)
 *       BA_START    the driver wants a TX block-ack session for (peer, tid).
 *                   net80211 starts sessions by itself only above a per-AC
 *                   traffic threshold; the driver knows when its own queue
 *                   wants one, exactly like mac80211's driver-initiated
 *                   start.  The kernel turns this into the ADDBA request
 *                   (ieee80211_ampdu_request) and reports the outcome through
 *                   the BA event.  Version 4.
 *
 * All integers are little-endian on the wire (netlink attributes are
 * native-endian; both sides are arm64 here).
 *
 * The net80211 enum values carried in UWIFI_ATTR_VIF_TYPE / UWIFI_ATTR_STATE
 * are part of this contract: the kernel sends its own enum values and the
 * userspace side maps them through the UWIFI_VIF_* constants below.
 *
 * Version history:
 *   3  per-station negotiated capabilities on STA_ADD (rates/HT/MCS/AMPDU)
 *   4  A-MPDU driver-side contract: TX_F_AMPDU, TX_ATTR_TID, BA events,
 *      BA_START command, APCFG/AP_STOP, BEACON template
 */
#ifndef UWIFI_GENL_H
#define UWIFI_GENL_H

#define UWIFI_GENL_NAME		"uwifi"
#define UWIFI_GENL_VERSION	4
#define UWIFI_GENL_MCGRP	"events"

enum uwifi_genl_cmd {
	UWIFI_CMD_UNSPEC,
	UWIFI_CMD_ATTACH,
	UWIFI_CMD_DETACH,
	UWIFI_CMD_RX,
	UWIFI_CMD_TX_DONE,
	UWIFI_CMD_BA_START,	/* (mac[6], tid) -> ADDBA request */
	__UWIFI_CMD_MAX,
};
#define UWIFI_CMD_MAX	(__UWIFI_CMD_MAX - 1)

enum uwifi_genl_evt {
	UWIFI_EVT_UNSPEC,
	UWIFI_EVT_TX,
	UWIFI_EVT_SCAN_START,
	UWIFI_EVT_SCAN_CHAN,
	UWIFI_EVT_SCAN_END,
	UWIFI_EVT_SET_CHANNEL,
	UWIFI_EVT_VIF_ADD,
	UWIFI_EVT_VIF_REMOVE,
	UWIFI_EVT_START,
	UWIFI_EVT_STOP,
	UWIFI_EVT_BSS,
	UWIFI_EVT_STA_ADD,
	UWIFI_EVT_STA_REMOVE,
	UWIFI_EVT_BA,		/* (mac[6], tid, ba_op, status, bufsiz) */
	UWIFI_EVT_APCFG,	/* (ssid, bssid, intval, dtim, ht_flags, edca) */
	UWIFI_EVT_AP_STOP,	/* () */
	UWIFI_EVT_BEACON,	/* (frame, tim_offset) */
	__UWIFI_EVT_MAX,
};
#define UWIFI_EVT_MAX	(__UWIFI_EVT_MAX - 1)

/*
 * net80211 operation modes carried in UWIFI_ATTR_VIF_TYPE.  The values match
 * the kernel's enum ieee80211_opmode; if_uwifi has a compile-time assertion
 * for that, and the userspace side must not invent its own numbers.
 */
enum uwifi_vif_type {
	UWIFI_VIF_IBSS		= 0,
	UWIFI_VIF_STA		= 1,
	UWIFI_VIF_HOSTAP	= 4,
	UWIFI_VIF_MONITOR	= 5,
	UWIFI_VIF_MBSS		= 6,
};

/*
 * Block-ack transition carried in UWIFI_ATTR_BA_OP.  The values are this
 * contract's own: the userspace side maps them onto mac80211's
 * ieee80211_ampdu_mlme_action the same way mac80211's own ADDBA machine
 * drives a driver's ampdu_action().
 */
enum uwifi_ba_op {
	UWIFI_BA_OP_START	= 1,	/* negotiation began (ADDBA request out) */
	UWIFI_BA_OP_OPERATIONAL	= 2,	/* peer accepted: aggregation is live */
	UWIFI_BA_OP_NAK		= 3,	/* peer refused or the timer expired */
	UWIFI_BA_OP_STOP	= 4,	/* session torn down */
	UWIFI_BA_OP_RX_START	= 5,	/* our receive side started aggregation */
	UWIFI_BA_OP_RX_STOP	= 6,
};

enum uwifi_genl_attr {
	UWIFI_ATTR_UNSPEC,
	UWIFI_ATTR_MAC,		/* 6 bytes */
	UWIFI_ATTR_FRAME,	/* the MPDU, no FCS */
	UWIFI_ATTR_COOKIE,	/* u64 */
	UWIFI_ATTR_FREQ,	/* u32 MHz */
	UWIFI_ATTR_RSSI,	/* s8 dBm */
	UWIFI_ATTR_RATE,	/* u16 0.5 Mbit/s (net80211 ni_txrate.dot11rate) */
	UWIFI_ATTR_ACKED,	/* u8 */
	UWIFI_ATTR_RC,		/* s8 */
	UWIFI_ATTR_FLAGS,	/* u32 */
	UWIFI_ATTR_VIF_ID,	/* u8 */
	UWIFI_ATTR_VIF_TYPE,	/* u8 enum uwifi_vif_type */
	UWIFI_ATTR_BSSID,	/* 6 bytes */
	UWIFI_ATTR_STATE,	/* u8 IEEE80211_S_* */
	UWIFI_ATTR_AID,		/* u16 association id */
	UWIFI_ATTR_DWELL,	/* u32 TU */
	UWIFI_ATTR_SEQ,		/* u16 */
	UWIFI_ATTR_NCHANS,	/* u8 */
	/*
	 * Station capability set, carried on STA_ADD (version 3).  The kernel
	 * net80211 node owns the negotiated rates and HT capabilities; the
	 * userspace HAL's driver records them exactly as mac80211 would, so the
	 * firmware rate-adaptation table is built from the real peer rather
	 * than from an empty station.
	 */
	UWIFI_ATTR_STA_RATES,	/* u16 mac80211 supp_rates bitmask, 2.4 GHz */
	UWIFI_ATTR_HT_CAP,	/* u16 IEEE80211_HT_CAP_* (ni_htcap) */
	UWIFI_ATTR_HT_MCS,	/* u32 MCS rx_mask, bit n = MCS n */
	UWIFI_ATTR_HT_PARAM,	/* u8 ni_htparam: bits0-1 max A-MPDU exp,
				 * bits2-4 MPDU density */
	/* version 4 */
	UWIFI_ATTR_TID,		/* u8 QoS traffic id (0 for non-QoS) */
	UWIFI_ATTR_BA_OP,	/* u8 enum uwifi_ba_op */
	UWIFI_ATTR_BA_STATUS,	/* u16 IEEE80211_STATUS_* */
	UWIFI_ATTR_BA_BUFSIZ,	/* u16 negotiated buffer size */
	UWIFI_ATTR_SSID,	/* up to 32 bytes (APCFG) */
	UWIFI_ATTR_INTVAL,	/* u16 beacon interval in TU (APCFG) */
	UWIFI_ATTR_DTIM,	/* u8 DTIM period (APCFG) */
	UWIFI_ATTR_HT_FLAGS,	/* u32 net80211 iv_flags_ht (APCFG) */
	UWIFI_ATTR_EDCA,	/* 4 x struct uwifi_edca (APCFG) */
	UWIFI_ATTR_TIM_OFFSET,	/* u16 TIM element offset (BEACON) */
	__UWIFI_ATTR_MAX,
};
#define UWIFI_ATTR_MAX	(__UWIFI_ATTR_MAX - 1)

/*
 * One access category's EDCA parameters, in the same units mac80211's
 * struct ieee80211_tx_queue_params carries.  net80211 stores log2 of the
 * contention window; if_uwifi converts to linear for the tunnel so the two
 * sides speak mac80211's units (the conversion is the kernel's, where the
 * net80211 value lives).
 */
struct uwifi_edca {
	uint16_t	txop;		/* TXOP in 32 us units, 0 = none */
	uint16_t	cw_min;		/* linear */
	uint16_t	cw_max;		/* linear */
	uint8_t		aifs;		/* AIFSN */
	uint8_t		pad;
};

/* TX flags carried in UWIFI_ATTR_FLAGS */
#define UWIFI_TX_F_NOACK	0x0001	/* no ack expected (broadcast/mgmt scan) */
#define UWIFI_TX_F_RAW		0x0002	/* ic_raw_xmit, expect a report */
#define UWIFI_TX_F_MGMT		0x0004	/* management frame */
#define UWIFI_TX_F_AMPDU	0x0008	/* net80211 marked the MPDU as part of
					 * an A-MPDU (m_flags M_AMPDU_MPDU) */

#endif /* UWIFI_GENL_H */