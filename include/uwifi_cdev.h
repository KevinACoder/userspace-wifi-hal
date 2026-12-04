/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * uwifi_cdev.h -- the OpenBSD kernel <-> userspace frame tunnel.
 *
 * One character device (/dev/uwifi) carries one complete message per
 * read(2)/write(2).  The kernel side is the private pseudo-device
 * sys/dev/uwifi.c (net80211 hosted in the kernel); the userspace side is
 * the uwifi-hald cdev adapter.
 *
 * Wire layout: a 16-byte header followed by a fixed payload.  Frames are
 * appended after the fixed payload; the header's len covers header plus
 * payload plus frame.  All integers are little-endian (both sides are
 * arm64 on the RK3568; the encoding is explicit so a future host-side
 * test can run on any byte order).
 *
 * This file is the canonical definition.  The kernel tree carries the
 * same constants in sys/dev/uwifi_cdev.h; tools/check-uwifi-abi.sh
 * compares the two when OBSD_SRC is set.
 */
#ifndef UWIFI_CDEV_H
#define UWIFI_CDEV_H

#ifdef _KERNEL
#include <sys/stdint.h>
#else
#include <stdint.h>
#endif

#define UWIFI_CDEV_DEVICE	"/dev/uwifi"
#define UWIFI_CDEV_MAGIC	0x46495755u	/* "UWIF" little-endian */
#define UWIFI_CDEV_VERSION	2
#define UWIFI_CDEV_MAX_FRAME	2400u		/* legacy MPDU upper bound */
#define UWIFI_CDEV_MAX_MSG	4096u		/* header + payload + frame */

struct uwifi_cdev_hdr {
	uint32_t	magic;
	uint16_t	version;
	uint16_t	type;
	uint32_t	len;		/* total message bytes, header included */
	uint16_t	flags;
	uint16_t	reserved;
};

/* Commands: userspace -> kernel. */
enum uwifi_cdev_cmd {
	UWIFI_CDEV_CMD_UNSPEC	= 0,
	UWIFI_CDEV_CMD_ATTACH	= 1,
	UWIFI_CDEV_CMD_DETACH	= 2,
	UWIFI_CDEV_CMD_RX	= 3,
	UWIFI_CDEV_CMD_TX_DONE	= 4,
	UWIFI_CDEV_CMD_ECHO	= 5,
	__UWIFI_CDEV_CMD_MAX,
};

/* Events: kernel -> userspace.  The 0x80 range keeps the two directions
 * distinguishable in a debug dump of the shared ring. */
enum uwifi_cdev_evt {
	UWIFI_CDEV_EVT_ACK	= 0x80,
	UWIFI_CDEV_EVT_NAK	= 0x81,
	UWIFI_CDEV_EVT_TX	= 0x82,
	UWIFI_CDEV_EVT_SCAN_START = 0x83,
	UWIFI_CDEV_EVT_SCAN_CHAN  = 0x84,
	UWIFI_CDEV_EVT_SCAN_END   = 0x85,
	UWIFI_CDEV_EVT_SET_CHANNEL = 0x86,
	UWIFI_CDEV_EVT_VIF_ADD	= 0x87,
	UWIFI_CDEV_EVT_START	= 0x88,
	UWIFI_CDEV_EVT_STOP	= 0x89,
	UWIFI_CDEV_EVT_BSS	= 0x8a,
	UWIFI_CDEV_EVT_ECHO	= 0x8b,
	/*
	 * Version 2: the peer's negotiated capabilities.  The kernel's
	 * net80211 node owns the rate set and the HT capabilities; the
	 * userspace driver builds its firmware rate-adaptation table from
	 * them.  Without this event the table is built from an empty station
	 * and every data frame falls back to the basic rate.
	 */
	UWIFI_CDEV_EVT_STA_ADD	= 0x8c,
	UWIFI_CDEV_EVT_STA_REMOVE = 0x8d,
};

/* TX flags. */
#define UWIFI_CDEV_TX_F_MGMT	0x0001
#define UWIFI_CDEV_TX_F_NOACK	0x0002

/*
 * Protocol-level station state.  This is not the net80211 enum: OpenBSD's
 * IEEE80211_S_RUN is 4 while the existing userspace bridge expects the
 * FreeBSD mac80211-compatible value 5.  The kernel maps its state to this
 * value; the userspace compat layer passes it through unchanged.
 */
#define UWIFI_CDEV_STATE_RUN	5

/* VIF types: the station value is also the OpenBSD net80211 opmode value. */
#define UWIFI_CDEV_VIF_STA	1

struct uwifi_cdev_attach {
	uint16_t	version;
	uint8_t		mac[6];
	uint16_t	max_msg;
};

struct uwifi_cdev_ack {
	uint16_t	version;
	uint8_t		mac[6];
};

struct uwifi_cdev_nak {
	int32_t		err;		/* negative errno */
	uint16_t	version;
	uint16_t	reserved;
};

/* RX: userspace -> kernel, followed by len bytes of MPDU (no FCS). */
struct uwifi_cdev_rx {
	int8_t		rssi;		/* dBm */
	uint8_t		reserved0;
	uint16_t	freq;		/* MHz */
	uint16_t	len;
	uint16_t	reserved1;
};

/* TX: kernel -> userspace, followed by len bytes of MPDU (no FCS). */
struct uwifi_cdev_tx {
	uint64_t	cookie;
	uint16_t	flags;
	uint16_t	rate;		/* 0.5 Mbit/s units, 0 = auto */
	uint16_t	len;
	uint16_t	tid;
};

struct uwifi_cdev_tx_done {
	uint64_t	cookie;
	uint8_t		acked;
	int8_t		rc;
	uint16_t	reserved;
};

struct uwifi_cdev_chan {
	uint16_t	freq;		/* MHz */
	uint16_t	dwell;		/* ms; 0 for a non-scan tune */
};

struct uwifi_cdev_vif {
	uint8_t		type;		/* UWIFI_CDEV_VIF_* */
	uint8_t		reserved[3];
	uint8_t		mac[6];
	uint16_t	reserved2;
};

struct uwifi_cdev_bss {
	uint8_t		bssid[6];
	uint8_t		state;		/* UWIFI_CDEV_STATE_* or 0/1 */
	uint8_t		reserved;
	uint16_t	aid;
};

/* Station flags carried in struct uwifi_cdev_sta. */
#define UWIFI_CDEV_STA_F_HT	0x0001	/* HT negotiated with the peer */

/*
 * STA_ADD: the peer's negotiated capabilities, mirroring what mac80211 hands
 * a driver through its station record.  `rates` is the legacy set in the
 * encoding the userspace side's rate-adaptation table uses (bit 0 is
 * 1 Mbit/s; bits 0..11 are the 802.11b/g rates); `ht_mcs` is the receive MCS
 * bitmap already intersected with this side's own supported set.  STA_REMOVE
 * carries only the MAC.
 */
struct uwifi_cdev_sta {
	uint8_t		mac[6];
	uint16_t	flags;		/* UWIFI_CDEV_STA_F_* */
	uint16_t	aid;
	uint16_t	rates;		/* mac80211 supp_rates bitmask */
	uint16_t	ht_cap;		/* IEEE80211_HTCAP_* */
	uint8_t		ht_param;	/* bits0-1 A-MPDU exp, 2-4 density */
	uint8_t		reserved;
	uint32_t	ht_mcs;		/* bit n = MCS n */
};

/* ECHO: test-only round trip; the kernel returns the same seq/data. */
struct uwifi_cdev_echo {
	uint32_t	seq;
	uint16_t	len;
	uint16_t	reserved;
};

#define UWIFI_CDEV_HDR_LEN	((uint32_t)sizeof(struct uwifi_cdev_hdr))

#if defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
_Static_assert(sizeof(struct uwifi_cdev_hdr) == 16, "cdev header size");
_Static_assert(sizeof(struct uwifi_cdev_attach) == 10, "attach size");
_Static_assert(sizeof(struct uwifi_cdev_ack) == 8, "ack size");
_Static_assert(sizeof(struct uwifi_cdev_nak) == 8, "nak size");
_Static_assert(sizeof(struct uwifi_cdev_rx) == 8, "rx header size");
_Static_assert(sizeof(struct uwifi_cdev_tx) == 16, "tx header size");
_Static_assert(sizeof(struct uwifi_cdev_tx_done) == 16, "tx_done size");
_Static_assert(sizeof(struct uwifi_cdev_chan) == 4, "chan size");
_Static_assert(sizeof(struct uwifi_cdev_vif) == 12, "vif size");
_Static_assert(sizeof(struct uwifi_cdev_bss) == 10, "bss size");
_Static_assert(sizeof(struct uwifi_cdev_sta) == 20, "sta size");
_Static_assert(sizeof(struct uwifi_cdev_echo) == 8, "echo size");
#endif

#endif /* UWIFI_CDEV_H */