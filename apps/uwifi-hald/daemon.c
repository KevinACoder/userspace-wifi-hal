/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * uwifi-hald daemon mode: the FreeBSD product path.
 *
 * The kernel if_uwifi net80211 driver tunnels MPDUs over the "uwifi" generic
 * netlink family; this process owns the real RTL8821CU through the userspace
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

struct uwifi_libusb;
struct uwifi_libusb *uwifi_libusb_open(uint16_t vid, uint16_t pid,
    char *err, size_t errlen);
struct usb_interface *uwifi_libusb_interface(struct uwifi_libusb *usb);
void uwifi_libusb_close(struct uwifi_libusb *usb);

extern const struct rtw_chip_info rtw8821c_hw_spec;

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

static int
load_fw(const char *dir)
{
	char path[512];
	FILE *f;
	long len;
	uint8_t *buf;
	int rc;

	snprintf(path, sizeof(path), "%s/rtw8821c_fw.bin", dir);
	f = fopen(path, "rb");
	if (f == NULL) {
		fprintf(stderr, "firmware not found: %s\n", path);
		return (-1);
	}
	fseek(f, 0, SEEK_END);
	len = ftell(f);
	rewind(f);
	if (len <= 0) {
		fclose(f);
		return (-1);
	}
	buf = malloc((size_t)len);
	if (buf == NULL || fread(buf, 1, (size_t)len, f) != (size_t)len) {
		fclose(f);
		free(buf);
		return (-1);
	}
	fclose(f);
	rc = lkpi_fw_register("rtw88/rtw8821c_fw.bin", buf, (size_t)len);
	if (rc == 0)
		rc = lkpi_fw_register("rtw8821c_fw.bin", buf, (size_t)len);
	if (rc != 0)
		free(buf);
	else
		fprintf(stderr, "firmware: %s (%ld bytes)\n", path, len);
	return (rc);
}

int
uwifi_daemon_run(const char *fw_dir)
{
	struct uwifi_libusb *usb;
	struct usb_interface *intf;
	struct ieee80211_hw *hw;
	struct usb_device_id id;
	char err[256];
	int rc;

	if (load_fw(fw_dir) != 0)
		return (1);
	signal(SIGINT, daemon_signal);
	signal(SIGTERM, daemon_signal);
	signal(SIGUSR1, daemon_stats_signal);
	uwifi_genl_bridge_register();
	usb = uwifi_libusb_open(0x0bda, 0xc820, err, sizeof(err));
	if (usb == NULL) {
		fprintf(stderr, "usb: %s\n", err);
		return (1);
	}
	intf = uwifi_libusb_interface(usb);
	memset(&id, 0, sizeof(id));
	id.idVendor = 0x0bda;
	id.idProduct = 0xc820;
	id.driver_info = (kernel_ulong_t)&rtw8821c_hw_spec;
	rc = rtw_usb_probe(intf, &id);
	fprintf(stderr, "rtw_usb_probe: rc=%d\n", rc);
	if (rc != 0) {
		uwifi_libusb_close(usb);
		return (1);
	}
	hw = usb_get_intfdata(intf);
	if (hw == NULL) {
		fprintf(stderr, "uwifi-hald: driver did not publish hw\n");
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

		rtw_debug_verbose = (verbose != NULL);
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

		if (lat != NULL && lat[0] == '1') {
			lkpi_txlat_enable(1);
			lkpi_txlat_reset();
			fprintf(stderr, "debug: tx_lat=1\n");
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
		}
		uwifi_genl_bridge_poll(100);
	}
	uwifi_genl_bridge_dump_stats();
	uwifi_genl_bridge_stop();
	uwifi_libusb_close(usb);
	return (0);
}
