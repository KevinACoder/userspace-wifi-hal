/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * uwifi-hald -- HAL + adapter daemon.
 *
 * Bring-up modes:
 *   --daemon      the FreeBSD product mode: run the net80211 bridge loop
 *   --self-test   open the chip, download firmware, read the efuse MAC and
 *                 report a ready HAL.  No wireless stack is involved.
 *   --help
 *
 * The chip is reached through the POSIX libusb backend; the imported rtw88
 * driver runs against the imported LinuxKPI-compatible layer.  The self-test
 * is the first gate in docs/GATES.md.
 */
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <linux/skbuff.h>
#include <linux/usb.h>
#include <net/mac80211.h>

#include "fw_registry.h"
#include "linuxkpi_impl.h"
#include "linuxkpi_80211.h"

#include "main.h"
#include "usb.h"

struct uwifi_libusb;

struct uwifi_libusb *uwifi_libusb_open(uint16_t vid, uint16_t pid,
    char *err, size_t errlen);
struct usb_interface *uwifi_libusb_interface(struct uwifi_libusb *usb);
void uwifi_libusb_close(struct uwifi_libusb *usb);

extern const struct rtw_chip_info rtw8821c_hw_spec;

/* ------------------------------------------------------------------ */
/* logging                                                             */
/* ------------------------------------------------------------------ */

static void
uwifi_sleep_ms(unsigned int ms)
{
	struct timespec ts;

	ts.tv_sec = ms / 1000u;
	ts.tv_nsec = (long)(ms % 1000u) * 1000000L;
	(void)nanosleep(&ts, NULL);
}

#ifdef __FreeBSD__
int uwifi_daemon_run(const char *fw_dir);
#endif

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

/* ------------------------------------------------------------------ */
/* null 802.11 bridge: the self-test needs a registered hw, not MLME    */
/* ------------------------------------------------------------------ */

static int
null_attach(struct ieee80211_hw *hw)
{
	return lkpi80211_drv_start(hw);
}

static void
null_detach(struct ieee80211_hw *hw)
{
	lkpi80211_drv_stop(hw, false);
}

static void
null_rx(struct ieee80211_hw *hw, struct ieee80211_rx_status *rs,
    struct sk_buff *skb)
{
	(void)hw;
	(void)rs;
	kfree_skb(skb);
}

static void
null_tx_complete(struct ieee80211_hw *hw, struct sk_buff *skb)
{
	(void)hw;
	(void)skb;
}

static void
null_scan_complete(struct ieee80211_hw *hw)
{
	(void)hw;
}

static const struct lkpi80211_bridge_ops null_bridge = {
	.attach = null_attach,
	.detach = null_detach,
	.rx = null_rx,
	.tx_complete = null_tx_complete,
	.scan_complete = null_scan_complete,
};

/* ------------------------------------------------------------------ */
/* firmware                                                            */
/* ------------------------------------------------------------------ */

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

/* ------------------------------------------------------------------ */
/* self-test                                                           */
/* ------------------------------------------------------------------ */

static int
self_test(const char *fw_dir)
{
	struct uwifi_libusb *usb;
	struct usb_interface *intf;
	struct ieee80211_hw *hw;
	struct rtw_dev *rtwdev;
	struct usb_device_id id;
	char err[256];
	int rc;
	int i;

	rc = load_firmware(fw_dir);
	if (rc != 0)
		return 1;

	lkpi80211_bridge_register(&null_bridge, NULL);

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
	if (hw == NULL) {
		fprintf(stderr, "self-test: driver did not publish hw\n");
		uwifi_libusb_close(usb);
		return 1;
	}
	rtwdev = hw->priv;

	/* The driver's core init and the asynchronous firmware path run on the
	 * LinuxKPI workqueue; wait for the efuse MAC to appear. */
	for (i = 0; i < 100; i++) {
		if (hw->wiphy != NULL &&
		    (hw->wiphy->perm_addr[0] | hw->wiphy->perm_addr[1] |
		     hw->wiphy->perm_addr[2] | hw->wiphy->perm_addr[3] |
		     hw->wiphy->perm_addr[4] | hw->wiphy->perm_addr[5]) != 0)
			break;
		uwifi_sleep_ms(100);
	}

	printf("self-test: vendor=%04x:%04x\n", 0x0bda, 0xc820);
	printf("self-test: chip id=0x%08x\n",
	    rtwdev->chip != NULL ? rtwdev->chip->id : 0);
	printf("self-test: efuse mac=%02x:%02x:%02x:%02x:%02x:%02x\n",
	    rtwdev->efuse.addr[0], rtwdev->efuse.addr[1],
	    rtwdev->efuse.addr[2], rtwdev->efuse.addr[3],
	    rtwdev->efuse.addr[4], rtwdev->efuse.addr[5]);
	printf("self-test: wiphy perm_addr=%02x:%02x:%02x:%02x:%02x:%02x\n",
	    hw->wiphy->perm_addr[0], hw->wiphy->perm_addr[1],
	    hw->wiphy->perm_addr[2], hw->wiphy->perm_addr[3],
	    hw->wiphy->perm_addr[4], hw->wiphy->perm_addr[5]);
	printf("self-test: fw version=%u\n", rtwdev->fw.version);

	if ((rtwdev->efuse.addr[0] | rtwdev->efuse.addr[1] |
	     rtwdev->efuse.addr[2] | rtwdev->efuse.addr[3] |
	     rtwdev->efuse.addr[4] | rtwdev->efuse.addr[5]) == 0) {
		fprintf(stderr, "self-test: efuse MAC is all zero\n");
		uwifi_libusb_close(usb);
		return 1;
	}
	printf("self-test: HAL ready\n");
	fflush(NULL);
	/* The imported driver's workqueues/watchdog are still live and touch
	 * the chip; a graceful close races them.  For the self-test the
	 * process is the unit of teardown: exit now, let the kernel reclaim
	 * the interface, and leave a clean path for the next repetition. */
	_exit(0);
}

static void
usage(const char *arg0)
{
	fprintf(stderr,
	    "usage: %s --self-test [--fw-dir DIR]\n"
	    "       %s --help\n", arg0, arg0);
}

int
main(int argc, char **argv)
{
	const char *fw_dir = "firmware";
	int self_test_flag = 0;
	int daemon_flag = 0;
	int i;

	for (i = 1; i < argc; i++) {
		if (strcmp(argv[i], "--self-test") == 0)
			self_test_flag = 1;
		else if (strcmp(argv[i], "--daemon") == 0)
			daemon_flag = 1;
		else if (strcmp(argv[i], "--fw-dir") == 0 && i + 1 < argc)
			fw_dir = argv[++i];
		else if (strcmp(argv[i], "--help") == 0) {
			usage(argv[0]);
			return 0;
		} else {
			fprintf(stderr, "unknown argument: %s\n", argv[i]);
			usage(argv[0]);
			return 2;
		}
	}
	if (!self_test_flag && !daemon_flag) {
		usage(argv[0]);
		return 2;
	}

	lkpi_core_init();
	lkpi_log_sink_register(log_sink);
	if (daemon_flag) {
#ifdef __FreeBSD__
		fflush(NULL);
		_exit(uwifi_daemon_run(fw_dir) == 0 ? 0 : 1);
#else
		fprintf(stderr, "daemon mode is only available on FreeBSD\n");
		return (2);
#endif
	}
	{
		int rc = self_test(fw_dir);

		/* The self-test leaves the driver's async URBs armed; a
		 * graceful teardown races them.  The process exit releases the
		 * USB interface, which is all the self-test needs. */
		fflush(NULL);
		_exit(rc == 0 ? 0 : 1);
	}
}
