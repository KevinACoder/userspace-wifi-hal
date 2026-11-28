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
 *       BSS         association state/bssid changed
 *       STA_ADD/REMOVE  a station was associated/removed
 *
 *   user -> kernel (commands):
 *       ATTACH      the daemon is up and owns the radio (mac)
 *       DETACH
 *       RX          a received MPDU (frame, freq, rssi, rate)
 *       TX_DONE     a transmitted frame completed (cookie, acked, rc)
 *       SCAN_DONE   the HAL finished the scan the kernel asked for
 *
 * All integers are little-endian on the wire (netlink attributes are
 * native-endian; both sides are arm64 here).
 */
#ifndef UWIFI_GENL_H
#define UWIFI_GENL_H

#define UWIFI_GENL_NAME		"uwifi"
#define UWIFI_GENL_VERSION	1
#define UWIFI_GENL_MCGRP	"events"

enum uwifi_genl_cmd {
	UWIFI_CMD_UNSPEC,
	UWIFI_CMD_ATTACH,
	UWIFI_CMD_DETACH,
	UWIFI_CMD_RX,
	UWIFI_CMD_TX_DONE,
	UWIFI_CMD_SCAN_DONE,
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

enum uwifi_genl_attr {
	UWIFI_ATTR_UNSPEC,
	UWIFI_ATTR_MAC,		/* 6 bytes */
	UWIFI_ATTR_FRAME,	/* the MPDU, no FCS */
	UWIFI_ATTR_COOKIE,	/* u64 */
	UWIFI_ATTR_FREQ,	/* u32 MHz */
	UWIFI_ATTR_RSSI,	/* s8 dBm */
	UWIFI_ATTR_RATE,	/* u16 0.5 Mbit/s */
	UWIFI_ATTR_ACKED,	/* u8 */
	UWIFI_ATTR_RC,		/* s8 */
	UWIFI_ATTR_FLAGS,	/* u32 */
	UWIFI_ATTR_VIF_ID,	/* u8 */
	UWIFI_ATTR_VIF_TYPE,	/* u8 IEEE80211_M_* */
	UWIFI_ATTR_BSSID,	/* 6 bytes */
	UWIFI_ATTR_STATE,	/* u8 IEEE80211_S_* */
	UWIFI_ATTR_DWELL,	/* u32 TU */
	UWIFI_ATTR_SEQ,		/* u16 */
	UWIFI_ATTR_NCHANS,	/* u8 */
	__UWIFI_ATTR_MAX,
};
#define UWIFI_ATTR_MAX	(__UWIFI_ATTR_MAX - 1)

/* TX flags carried in UWIFI_ATTR_FLAGS */
#define UWIFI_TX_F_NOACK	0x0001	/* no ack expected (broadcast/mgmt scan) */
#define UWIFI_TX_F_RAW		0x0002	/* ic_raw_xmit, expect a report */
#define UWIFI_TX_F_MGMT		0x0004	/* management frame */

#endif /* UWIFI_GENL_H */
