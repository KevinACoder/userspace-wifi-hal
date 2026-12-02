/* SPDX-License-Identifier: GPL-2.0 */
/*
 * uwifi-hwsim -- the RTL8821CU HAL as a Linux mac80211_hwsim radio.
 *
 * Development-only (GPL-2.0): combines the BSD-3 HAL/port with this Linux
 * adapter.  The kernel's mac80211 stack does scan, association, WPA2 and
 * TCP/IP on the wlanX the hwsim radio creates; every frame crosses the medium
 * to the real chip.
 *
 *   uwifi-hwsim --fw-dir DIR [--name NAME]
 */
#include <errno.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <linux/skbuff.h>
#include <linux/usb.h>
#include <net/mac80211.h>

#include "fw_registry.h"
#include "ulog.h"
#include "linuxkpi_impl.h"
#include "skbuff_pool.h"
#include "linuxkpi_80211.h"
#include "lkpi_txlat.h"
#include "medium.h"

#include "main.h"
#include "usb.h"

struct uwifi_libusb;

struct uwifi_libusb *uwifi_libusb_open(uint16_t vid, uint16_t pid,
    char *err, size_t errlen);
struct usb_interface *uwifi_libusb_interface(struct uwifi_libusb *usb);
void uwifi_libusb_close(struct uwifi_libusb *usb);

extern const struct rtw_chip_info rtw8821c_hw_spec;
/* Port diagnostics (rtw88 main.c/tx.c): the same two hooks the FreeBSD
 * daemon exposes, read from this app's environment.  Off unless set. */
extern bool rtw_debug_verbose;
extern int rtw_tx_rate_log;
extern int rtw_usb_tx_batch_us;
extern int rtw_usb_tx_agg_max;

static struct uwifi_hwsim *g_medium;
static volatile sig_atomic_t g_stop;
static volatile sig_atomic_t g_stats;

static void
on_signal(int sig)
{
	(void)sig;
	g_stop = 1;
}

/* SIGUSR1 asks the medium loop for one `uwifi-stats:` line.  The handler only
 * raises a flag: the numbers are printed from the loop, never from a signal
 * context. */
static void
on_stats_signal(int sig)
{
	(void)sig;
	g_stats = 1;
}

static void
log_sink(ulog_level_t level, const char *line)
{
	static const char *tag[] = {
		[ULOG_ALWAYS_LEVEL] = "always",
		[ULOG_CRITICAL_LEVEL] = "crit",
		[ULOG_ERROR_LEVEL] = "error",
		[ULOG_WARNING_LEVEL] = "warn",
		[ULOG_INFO_LEVEL] = "info",
		[ULOG_DEBUG_LEVEL] = "debug",
	};

	if (line == NULL)
		return;
	fprintf(stderr, "[%s] %s", level < sizeof(tag) / sizeof(tag[0]) ?
	    tag[level] : "log", line);
}

static int
bridge_attach(struct ieee80211_hw *hw)
{
	int rc;

	if (g_medium == NULL)
		return -ENODEV;
	rc = uwifi_hwsim_attach(g_medium, hw, hw->wiphy != NULL ?
	    hw->wiphy->perm_addr : NULL);
	if (rc != 0)
		return rc;
	return lkpi80211_drv_start(hw);
}

static void
bridge_detach(struct ieee80211_hw *hw)
{
	(void)hw;
}

static void
bridge_rx(struct ieee80211_hw *hw, struct ieee80211_rx_status *rs,
    struct sk_buff *skb)
{
	(void)hw;
	uwifi_hwsim_rx(g_medium, rs, skb);
}

static void
bridge_tx_complete(struct ieee80211_hw *hw, struct sk_buff *skb)
{
	(void)hw;
	uwifi_hwsim_tx_complete(g_medium, skb);
}

static void
bridge_scan_complete(struct ieee80211_hw *hw)
{
	(void)hw;
}

static const struct lkpi80211_bridge_ops hwsim_bridge = {
	.attach = bridge_attach,
	.detach = bridge_detach,
	.rx = bridge_rx,
	.tx_complete = bridge_tx_complete,
	.scan_complete = bridge_scan_complete,
};

static uint8_t *
read_file(const char *path, size_t *out_len)
{
	FILE *f;
	long len;
	uint8_t *buf;

	f = fopen(path, "rb");
	if (f == NULL)
		return NULL;
	if (fseek(f, 0, SEEK_END) != 0) {
		fclose(f);
		return NULL;
	}
	len = ftell(f);
	if (len <= 0) {
		fclose(f);
		return NULL;
	}
	rewind(f);
	buf = malloc((size_t)len);
	if (buf == NULL) {
		fclose(f);
		return NULL;
	}
	if (fread(buf, 1, (size_t)len, f) != (size_t)len) {
		free(buf);
		fclose(f);
		return NULL;
	}
	fclose(f);
	*out_len = (size_t)len;
	return buf;
}

static int
load_firmware(const char *dir)
{
	char path[512];
	size_t len = 0;
	uint8_t *buf;
	int rc;

	snprintf(path, sizeof(path), "%s/rtw8821c_fw.bin", dir);
	buf = read_file(path, &len);
	if (buf == NULL) {
		fprintf(stderr, "firmware not found: %s\n", path);
		return -1;
	}
	rc = lkpi_fw_register("rtw88/rtw8821c_fw.bin", buf, len);
	if (rc == 0)
		rc = lkpi_fw_register("rtw8821c_fw.bin", buf, len);
	if (rc != 0) {
		fprintf(stderr, "firmware registry rejected %s (rc=%d)\n",
		    path, rc);
		free(buf);
		return -1;
	}
	fprintf(stderr, "firmware: %s (%zu bytes)\n", path, len);
	return 0;
}

static const uint8_t *
pick_mac(struct ieee80211_hw *hw, struct rtw_dev *rtwdev, uint8_t mac[6])
{
	const uint8_t *addr = hw->wiphy != NULL ? hw->wiphy->perm_addr : NULL;
	int i;

	if (addr != NULL && (addr[0] | addr[1] | addr[2] | addr[3] | addr[4] |
	    addr[5]) != 0) {
		memcpy(mac, addr, 6);
		return mac;
	}
	memcpy(mac, rtwdev->efuse.addr, 6);
	if ((mac[0] | mac[1] | mac[2] | mac[3] | mac[4] | mac[5]) != 0)
		return mac;
	/* Last resort: the wiphy address was not set by the substitute.  A
	 * locally administered address still lets the kernel radio exist for
	 * scan bring-up; the chip's own MAC is used on air. */
	for (i = 0; i < 6; i++)
		mac[i] = (uint8_t)(0x02 + (i == 0 ? 0 : 0));
	return mac;
}

static int
run_hwsim(const char *fw_dir, const char *name)
{
	struct uwifi_libusb *usb;
	struct usb_interface *intf;
	struct ieee80211_hw *hw;
	struct rtw_dev *rtwdev;
	struct usb_device_id id;
	uint8_t mac[6];
	char err[256];
	int rc;
	int i;

	if (load_firmware(fw_dir) != 0)
		return 1;
	g_medium = uwifi_hwsim_open(name, err, sizeof(err));
	if (g_medium == NULL) {
		fprintf(stderr, "hwsim: %s\n", err);
		return 1;
	}
	lkpi80211_bridge_register(&hwsim_bridge, NULL);

	usb = uwifi_libusb_open(0x0bda, 0xc820, err, sizeof(err));
	if (usb == NULL) {
		fprintf(stderr, "usb: %s\n", err);
		return 1;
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
		return 1;
	}
	hw = usb_get_intfdata(intf);
	if (hw == NULL || hw->priv == NULL) {
		fprintf(stderr, "hwsim: driver did not publish hw\n");
		uwifi_libusb_close(usb);
		return 1;
	}
	rtwdev = hw->priv;
	/*
	 * Port diagnostics, matching apps/uwifi-hald/daemon.c so that a board
	 * run can observe the station/rate setup and the descriptor rate the
	 * AP actually asks the chip for (UWIFI_HAL_VERBOSE /
	 * UWIFI_HWSIM_TX_RATE_LOG=<frames>).  Both are off by default.
	 */
	{
		const char *verbose = getenv("UWIFI_HAL_VERBOSE");
		const char *rate_log = getenv("UWIFI_HWSIM_TX_RATE_LOG");
		const char *tx_lat = getenv("UWIFI_TX_LAT");
		const char *tx_batch = getenv("UWIFI_USB_TX_BATCH");
		const char *tx_agg = getenv("UWIFI_USB_TX_AGG");

		if (verbose != NULL)
			rtw_debug_verbose = true;
		if (rate_log != NULL)
			rtw_tx_rate_log = atoi(rate_log);
		if (tx_lat != NULL && atoi(tx_lat) != 0)
			lkpi_txlat_enable(1);
		if (tx_batch != NULL)
			rtw_usb_tx_batch_us = atoi(tx_batch);
		if (tx_agg != NULL)
			rtw_usb_tx_agg_max = atoi(tx_agg);
		fprintf(stderr, "hwsim: verbose=%d tx_rate_log=%d tx_lat=%d "
		    "tx_batch_us=%d tx_agg_max=%d\n", rtw_debug_verbose ? 1 : 0,
		    rtw_tx_rate_log, lkpi_txlat_enabled() ? 1 : 0,
		    rtw_usb_tx_batch_us, rtw_usb_tx_agg_max);
		/* The monitor role is selected by these two; print them so the
		 * boot's evidence names the exact launch configuration. */
		fprintf(stderr, "hwsim: monitor=%d freq=%s\n",
		    getenv("UWIFI_HWSIM_MONITOR") != NULL ? 1 : 0,
		    getenv("UWIFI_HWSIM_FREQ") != NULL ?
		    getenv("UWIFI_HWSIM_FREQ") : "-");
	}
	for (i = 0; i < 100; i++) {
		if (hw->wiphy != NULL &&
		    (hw->wiphy->perm_addr[0] | hw->wiphy->perm_addr[1] |
		     hw->wiphy->perm_addr[2] | hw->wiphy->perm_addr[3] |
		     hw->wiphy->perm_addr[4] | hw->wiphy->perm_addr[5]) != 0)
			break;
		if (rtwdev->efuse.addr[0] | rtwdev->efuse.addr[1] |
		    rtwdev->efuse.addr[2])
			break;
		usleep(100 * 1000);
	}
	pick_mac(hw, rtwdev, mac);

	rc = uwifi_hwsim_start(g_medium, hw, mac);
	if (rc != 0) {
		fprintf(stderr, "hwsim: cannot create radio: %s\n",
		    strerror(-rc));
		uwifi_libusb_close(usb);
		return 1;
	}
	fprintf(stdout, "uwifi-hwsim: HAL ready, kernel wlanX is live; Ctrl-C to stop\n");
	fflush(stdout);

	rc = uwifi_hwsim_run(g_medium, &g_stop, &g_stats);
	fprintf(stderr, "uwifi-hwsim: stopped (rc=%d)\n", rc);
	fflush(NULL);
	_exit(0);
}

static void
usage(const char *argv0)
{
	fprintf(stderr,
	    "usage: %s --fw-dir DIR [--name NAME]\n"
	    "       %s --help\n",
	    argv0, argv0);
}

int
main(int argc, char **argv)
{
	const char *fw_dir = ".";
	const char *name = "uwifi";
	int i;

	for (i = 1; i < argc; i++) {
		if (strcmp(argv[i], "--help") == 0) {
			usage(argv[0]);
			return 0;
		} else if (strcmp(argv[i], "--fw-dir") == 0 && i + 1 < argc) {
			fw_dir = argv[++i];
		} else if (strcmp(argv[i], "--name") == 0 && i + 1 < argc) {
			name = argv[++i];
		} else {
			usage(argv[0]);
			return 2;
		}
	}
	signal(SIGINT, on_signal);
	signal(SIGTERM, on_signal);
	signal(SIGUSR1, on_stats_signal);
	signal(SIGPIPE, SIG_IGN);
	lkpi_log_sink_register(log_sink);
	lkpi_core_init();
	/* The imported pool's compiled default is sized for the original RTOS
	 * device; the rtw88 USB driver plus the hwsim medium need more skbs on
	 * this development build.  Configure the runtime geometry explicitly. */
	(void)lkpi_skb_pool_configure(256, 128, 2048, 1);
	return run_hwsim(fw_dir, name);
}
