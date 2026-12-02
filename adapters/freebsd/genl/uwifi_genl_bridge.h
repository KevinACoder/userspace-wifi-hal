/* SPDX-License-Identifier: BSD-3-Clause */
/* The FreeBSD net80211<->HAL bridge: implements lkpi80211_bridge_ops on top
 * of the uwifi generic-netlink tunnel. */
#ifndef UWIFI_GENL_BRIDGE_H
#define UWIFI_GENL_BRIDGE_H

#include <stdint.h>

/*
 * Bridge-side counters.  They are split by direction so a lost AUTH can be
 * attributed without a debugger: tx_ev/auth count what the userspace bridge
 * actually received from the kernel, txdone/txdone_miss what came back from
 * the HAL, and rx_ev/scan_* what went the other way.
 */
struct uwifi_bridge_stats {
	uint64_t	tx_ev;
	uint64_t	tx_auth;
	uint64_t	tx_assoc;
	uint64_t	tx_probe;
	uint64_t	tx_data;
	uint64_t	tx_other_mgmt;
	uint64_t	tx_bad;
	uint64_t	tx_alloc_fail;
	uint64_t	drain_budget_hit;
	uint64_t	tx_to_driver;
	uint64_t	txdone;
	uint64_t	txdone_miss;
	uint64_t	rx_ev;
	uint64_t	rx_mgmt_auth;
	uint64_t	rx_mgmt_assoc;
	uint64_t	rx_mgmt_probe;
	uint64_t	rx_mgmt_other;
	uint64_t	rx_data;
	uint64_t	rx_short;
	uint64_t	rx_uni_ap;
	uint64_t	rx_uni_mgmt;
	uint64_t	mon_rx;
	uint64_t	mon_on;
	uint64_t	mon_off;
	uint64_t	scan_start;
	uint64_t	scan_end;
	uint64_t	set_channel;
	uint64_t	set_chan_bad;
	uint64_t	vif_add;
	uint64_t	start;
	uint64_t	bss;
	uint64_t	sta_add;
	uint64_t	sta_remove;
	uint64_t	sta_table_full;
	uint64_t	sta_remove_miss;
	/* version 4: the A-MPDU contract and the AP configuration events */
	uint64_t	ampdu_tx;	/* TX frames marked as part of an A-MPDU */
	uint64_t	ba_start;
	uint64_t	ba_operational;
	uint64_t	ba_nak;
	uint64_t	ba_stop;
	uint64_t	ba_rx_start;
	uint64_t	ba_rx_stop;
	uint64_t	ba_stop_cb;	/* driver-side stop acknowledgements */
	uint64_t	ba_no_sta;	/* BA event for a station not in the table */
	uint64_t	ba_unknown;
	uint64_t	apcfg;
	uint64_t	ap_stop;
	uint64_t	beacon_tpl;
};

int uwifi_genl_bridge_register(void);
int uwifi_genl_bridge_start(void);
int uwifi_genl_bridge_poll(int timeout_ms);
void uwifi_genl_bridge_stop(void);

/* Print one "bridge-stats: ..." line (client receive counters included). */
void uwifi_genl_bridge_dump_stats(void);

#endif
