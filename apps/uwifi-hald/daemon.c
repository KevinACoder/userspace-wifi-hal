/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * uwifi-hald daemon mode: the FreeBSD product path.
 *
 * The kernel if_uwifi net80211 driver tunnels MPDUs over the "uwifi" generic
 * netlink family; this process owns the selected radio through the userspace
 * HAL (rtw88 + libusb) and implements lkpi80211_bridge_ops on top of that
 * tunnel.  net80211 keeps scan, association, rate control and the WPA2 state
 * machine; the HAL only carries MPDUs and reports what the radio did.
 */
#include <errno.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <linux/skbuff.h>
#include <linux/usb.h>

#include "fw_registry.h"
#include "ulog.h"
#include "linuxkpi_impl.h"
#include "linuxkpi_80211.h"

#include "main.h"
#include "usb.h"
#include "lkpi_txlat.h"
#include "uwifi_genl_bridge.h"

#include "uwifi/chip.h"
#include "uwifi/usb_libusb.h"

static volatile sig_atomic_t g_stop;
static volatile sig_atomic_t g_stats;

static void
daemon_signal(int sig)
{
	(void)sig;
	g_stop = 1;
}

/*
 * SIGUSR1 only raises a flag: the bridge counters are printed from the main
 * loop, where calling into stdio is safe (a signal handler may interrupt a
 * HAL/USB callback, and the counters are read with atomics).
 */
static void
daemon_stats_signal(int sig)
{
	(void)sig;
	g_stats = 1;
}

/* ------------------------------------------------------------------ */
/* daemon entry                                                        */
/* ------------------------------------------------------------------ */

int
uwifi_daemon_run(const char *fw_dir, const char *chip_name)
{
	struct uwifi_libusb *usb = NULL;
	const struct uwifi_chip *chip = NULL;
	struct usb_interface *intf = NULL;
	struct ieee80211_hw *hw = NULL;
	char err[256];

	if (uwifi_chip_open(chip_name, &usb, &chip, err, sizeof(err)) != 0) {
		fprintf(stderr, "usb: %s\n", err);
		return (1);
	}
	signal(SIGINT, daemon_signal);
	signal(SIGTERM, daemon_signal);
	signal(SIGUSR1, daemon_stats_signal);
	uwifi_genl_bridge_register();
	if (uwifi_chip_probe(chip, fw_dir, &usb, &intf, &hw, err,
	    sizeof(err)) != 0) {
		fprintf(stderr, "radio: %s\n", err);
		if (usb != NULL)
			uwifi_libusb_close(usb);
		return (1);
	}
	/*
	 * Port diagnostics (off unless the environment asks for them):
	 * UWIFI_HAL_VERBOSE prints the station/rate setup at association,
	 * UWIFI_FIX_RATE pins data frames to one descriptor rate for A/B.
	 */
	{
		const char *verbose = getenv("UWIFI_HAL_VERBOSE");
		const char *fix = getenv("UWIFI_FIX_RATE");
		const char *fixscope = getenv("UWIFI_FIX_RATE_SCOPE");
		const char *rlog = getenv("UWIFI_TX_RATE_LOG");
		const char *legacy = getenv("UWIFI_RA_LEGACY");
		const char *nosgi = getenv("UWIFI_NO_SGI");
		const char *h2clog = getenv("UWIFI_H2C_LOG");
		const char *txdump = getenv("UWIFI_TX_DESC_DUMP");
		const char *txdumpall = getenv("UWIFI_TX_DESC_DUMP_ALL");
		const char *txovr = getenv("UWIFI_TX_DESC_OVERRIDE");
		const char *noampdu = getenv("UWIFI_TX_NO_AMPDU");

		/*
		 * A value, not the mere presence: a harness that spells out
		 * "=0" must not turn the verbose path on.  It did once, and
		 * the extra per-frame logging was slow enough to time the
		 * radio's register traffic out.
		 */
		rtw_debug_verbose = (verbose != NULL && verbose[0] != '0');
		/* Diagnostic (off by default): print the descriptor rate/rate_id/
		 * mac_id of the first N data frames.  A negative value prints every
		 * data frame (a runaway log). */
		if (rlog != NULL) {
			rtw_tx_rate_log = atoi(rlog);
			fprintf(stderr, "debug: tx_rate_log=%d\n", rtw_tx_rate_log);
		}
		if (legacy != NULL && legacy[0] == '1') {
			rtw_debug_ra_legacy = 1;
			fprintf(stderr, "debug: ra_legacy=1\n");
		}
		if (nosgi != NULL && nosgi[0] == '1') {
			rtw_debug_no_sgi = 1;
			fprintf(stderr, "debug: no_sgi=1\n");
		}
		if (h2clog != NULL && h2clog[0] == '1') {
			rtw_h2c_log = 1;
			fprintf(stderr, "debug: h2c_log=1\n");
		}
		if (fix != NULL) {
			unsigned long rate = strtoul(fix, NULL, 0);

			rtw_set_fix_rate_debug((struct rtw_dev *)hw->priv,
			    (u8)rate);
			fprintf(stderr, "debug: fix_rate=%lu verbose=%d\n",
			    rate, rtw_debug_verbose);
		} else if (rtw_debug_verbose) {
			fprintf(stderr, "debug: verbose on\n");
		}
		if (fixscope != NULL) {
			rtw_fix_rate_unicast_only =
			    (strcmp(fixscope, "unicast") == 0);
			fprintf(stderr, "debug: fix_rate_scope=%s\n",
			    fixscope);
		}
		if (txdump != NULL) {
			rtw_tx_desc_dump = atoi(txdump);
			fprintf(stderr, "debug: tx_desc_dump=%d\n",
			    rtw_tx_desc_dump);
		}
		if (txdumpall != NULL) {
			rtw_tx_desc_dump_all = (txdumpall[0] == '1');
			fprintf(stderr, "debug: tx_desc_dump_all=%d\n",
			    rtw_tx_desc_dump_all);
		}
		if (txovr != NULL) {
			rtw_tx_desc_parse_override(txovr);
			fprintf(stderr, "debug: tx_desc_override=%s\n", txovr);
		}
		if (noampdu != NULL && noampdu[0] == '1') {
			rtw_tx_no_ampdu = 1;
			fprintf(stderr, "debug: tx_no_ampdu=1\n");
		}
	}
	/*
	 * The transmit-timeline diagnostic (UWIFI_TX_LAT=1): five timestamps
	 * per frame, printed on SIGUSR1.  Off by default; it costs one branch
	 * per mark and a clock read per stamp when on.
	 */
	{
		const char *lat = getenv("UWIFI_TX_LAT");
		const char *batch = getenv("UWIFI_USB_TX_BATCH");
		const char *agg = getenv("UWIFI_USB_TX_AGG");
		const char *probe = getenv("UWIFI_TX_PROBE");

		if (lat != NULL && lat[0] == '1') {
			lkpi_txlat_enable(1);
			lkpi_txlat_reset();
			fprintf(stderr, "debug: tx_lat=1\n");
		}
		/* Per-frame timestamps along the transmit entry, printed with the
		 * ops census (SIGUSR1).  A count, not a switch: the ring keeps the
		 * last N frames of a window.  Off by default. */
		if (probe != NULL && probe[0] != '\0') {
			lkpi80211_tx_probe_config(probe);
			fprintf(stderr, "debug: tx_probe=%s\n", probe);
		}
		/* Coalescing window for the transmit URB (microseconds): lets one
		 * transfer carry several frames instead of one.  Off by default. */
		if (batch != NULL) {
			rtw_usb_tx_batch_us = atoi(batch);
			fprintf(stderr, "debug: tx_batch_us=%d\n",
			    rtw_usb_tx_batch_us);
		}
		/* Frames per transmit URB: 1 takes the unvalidated aggregated
		 * layout out of the air path. */
		if (agg != NULL) {
			rtw_usb_tx_agg_max = atoi(agg);
			fprintf(stderr, "debug: tx_agg_max=%d\n",
			    rtw_usb_tx_agg_max);
		}
		{
			const char *eps = getenv("UWIFI_TX_EP_SPLIT");

			if (eps != NULL) {
				lkpi80211_tx_ep_split = atoi(eps);
				fprintf(stderr, "debug: tx_ep_split=%d\n",
				    lkpi80211_tx_ep_split);
			}
		}
		{
			const char *rxa = getenv("UWIFI_RX_AGG_SIZE");
			const char *rxt = getenv("UWIFI_RX_AGG_TO");

			if (rxa != NULL) {
				rtw_usb_rx_agg_size = atoi(rxa);
				fprintf(stderr, "debug: rx_agg_size=%d\n",
				    rtw_usb_rx_agg_size);
			}
			if (rxt != NULL) {
				rtw_usb_rx_agg_to = atoi(rxt);
				fprintf(stderr, "debug: rx_agg_to=%d\n",
				    rtw_usb_rx_agg_to);
			}
		}
	}
	fprintf(stderr, "uwifi-hald: radio ready, entering the bridge loop\n");
	while (!g_stop) {
		if (g_stats) {
			g_stats = 0;
			uwifi_genl_bridge_dump_stats();
			/* the downward-entry-point table the contract gate
			 * compares against docs/CONTRACT-MATRIX.md */
			lkpi80211_ops_census_dump();
			rtw_debug_dump_stats((struct rtw_dev *)hw->priv);
			lkpi_txlat_print();
			lkpi_txlat_reset();
		}
		uwifi_genl_bridge_poll(100);
	}
	uwifi_genl_bridge_dump_stats();
	uwifi_genl_bridge_stop();
	uwifi_libusb_close(usb);
	return (0);
}
