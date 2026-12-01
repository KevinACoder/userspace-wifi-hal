/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * uwifi_genl.h -- the kernel<->userspace frame tunnel of the FreeBSD
 * if_uwifi bridge.
 *
 * One generic-netlink family carries everything between the kernel
 * net80211 driver (if_uwifi) and the userspace HAL daemon:
 *
 *   kernel -> user (multicast group "events"):
 *       TX          an MPDU the net80211 wants on air (cookie, rate, flags)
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
 *
 *   user -> kernel (commands):
 *       ATTACH      the daemon is up and owns the radio (mac)
 *       DETACH
 *       RX          a received MPDU (frame, freq, rssi)
 *       TX_DONE     a transmitted frame completed (cookie, acked, rc)
 *
 * All integers are little-endian on the wire (netlink attributes are
 * native-endian; both sides are arm64 here).
 *
 * The net80211 enum values carried in UWIFI_ATTR_VIF_TYPE / UWIFI_ATTR_STATE
 * are part of this contract: the kernel sends its own enum values and the
 * userspace side maps them through the UWIFI_VIF_* constants below.
 */
#ifndef UWIFI_GENL_H
#define UWIFI_GENL_H

#define UWIFI_GENL_NAME		"uwifi"
#define UWIFI_GENL_VERSION	3
#define UWIFI_GENL_MCGRP	"events"

enum uwifi_genl_cmd {
	UWIFI_CMD_UNSPEC,
	UWIFI_CMD_ATTACH,
	UWIFI_CMD_DETACH,
	UWIFI_CMD_RX,
	UWIFI_CMD_TX_DONE,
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
	__UWIFI_ATTR_MAX,
};
#define UWIFI_ATTR_MAX	(__UWIFI_ATTR_MAX - 1)

/* TX flags carried in UWIFI_ATTR_FLAGS */
#define UWIFI_TX_F_NOACK	0x0001	/* no ack expected (broadcast/mgmt scan) */
#define UWIFI_TX_F_RAW		0x0002	/* ic_raw_xmit, expect a report */
#define UWIFI_TX_F_MGMT		0x0004	/* management frame */

#endif /* UWIFI_GENL_H */
