/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * The chip registry and the single radio-selection path shared by the HAL
 * self-test, the FreeBSD daemon and the Linux hwsim adapter.
 *
 * The table is plain data.  Adding a radio means adding one row plus the
 * chip's build objects and firmware blob; the applications do not change.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "uwifi/chip.h"

#ifndef UWIFI_CHIP_TEST

#include <linux/usb.h>

#include "fw_registry.h"
#include "uwifi/usb_libusb.h"

/* imported rtw88 USB probe; declared here so this module does not have to
 * pull the driver's private header (and its 802.11 types) in */
extern int rtw_usb_probe(struct usb_interface *intf,
    const struct usb_device_id *id);

/*
 * The two chip back ends are defined by the imported rtw88 driver.  They are
 * declared here instead of including the driver's private headers: the table
 * only takes their addresses, and the host table test can build this file
 * with UWIFI_CHIP_TEST and no driver at all.
 */
extern const struct rtw_chip_info rtw8821c_hw_spec;
extern const struct rtw_chip_info rtw8822b_hw_spec;

#define UWIFI_SPEC_8821C	(&rtw8821c_hw_spec)
#define UWIFI_SPEC_8822B	(&rtw8822b_hw_spec)

#else /* UWIFI_CHIP_TEST */

#define UWIFI_SPEC_8821C	((const struct rtw_chip_info *)0)
#define UWIFI_SPEC_8822B	((const struct rtw_chip_info *)0)

#endif /* UWIFI_CHIP_TEST */

/*
 * Selection order matters when more than one supported radio is attached:
 * one radio at a time is the product rule, and 8821CU stays first so the
 * existing single-adapter harness keeps picking the same device.
 */
static const struct uwifi_chip uwifi_chips[] = {
	{
		.name		= "rtl8821cu",
		.usb_vid	= 0x0bda,
		.usb_pid	= 0xc820,
		.hw_spec	= UWIFI_SPEC_8821C,
		.fw_file	= "rtw8821c_fw.bin",
		.fw_name	= "rtw88/rtw8821c_fw.bin",
	},
	{
		.name		= "rtl8822bu",
		.usb_vid	= 0x0bda,
		.usb_pid	= 0xb82c,
		.hw_spec	= UWIFI_SPEC_8822B,
		.fw_file	= "rtw8822b_fw.bin",
		.fw_name	= "rtw88/rtw8822b_fw.bin",
	},
};

const struct uwifi_chip *
uwifi_chip_table(size_t *count)
{
	if (count != NULL)
		*count = sizeof(uwifi_chips) / sizeof(uwifi_chips[0]);
	return (uwifi_chips);
}

const struct uwifi_chip *
uwifi_chip_by_name(const char *name)
{
	size_t i, n;

	if (name == NULL)
		return (NULL);
	n = sizeof(uwifi_chips) / sizeof(uwifi_chips[0]);
	for (i = 0; i < n; i++) {
		if (strcmp(uwifi_chips[i].name, name) == 0)
			return (&uwifi_chips[i]);
	}
	return (NULL);
}

void
uwifi_chip_list(FILE *out)
{
	size_t i, n;
	const struct uwifi_chip *table;

	if (out == NULL)
		return;
	table = uwifi_chip_table(&n);
	for (i = 0; i < n; i++) {
		fprintf(out, "%s %04x:%04x %s\n", table[i].name,
		    table[i].usb_vid, table[i].usb_pid, table[i].fw_file);
	}
}

#ifndef UWIFI_CHIP_TEST

void
uwifi_chip_fill_usb_id(const struct uwifi_chip *chip,
    struct usb_device_id *id)
{
	if (chip == NULL || id == NULL)
		return;
	memset(id, 0, sizeof(*id));
	id->idVendor = chip->usb_vid;
	id->idProduct = chip->usb_pid;
	id->driver_info = (kernel_ulong_t)chip->hw_spec;
}

int
uwifi_chip_load_firmware(const struct uwifi_chip *chip, const char *dir)
{
	char path[512];
	FILE *f;
	long len;
	unsigned char *buf;
	int rc;

	if (chip == NULL || dir == NULL)
		return (-1);
	if (snprintf(path, sizeof(path), "%s/%s", dir, chip->fw_file) >=
	    (int)sizeof(path)) {
		fprintf(stderr, "firmware path too long: %s/%s\n", dir,
		    chip->fw_file);
		return (-1);
	}
	f = fopen(path, "rb");
	if (f == NULL) {
		fprintf(stderr, "firmware not found: %s\n", path);
		return (-1);
	}
	if (fseek(f, 0, SEEK_END) != 0) {
		fclose(f);
		return (-1);
	}
	len = ftell(f);
	if (len <= 0) {
		fclose(f);
		return (-1);
	}
	rewind(f);
	buf = malloc((size_t)len);
	if (buf == NULL || fread(buf, 1, (size_t)len, f) != (size_t)len) {
		fclose(f);
		free(buf);
		return (-1);
	}
	fclose(f);
	rc = lkpi_fw_register(chip->fw_name, buf, (size_t)len);
	if (rc == 0)
		rc = lkpi_fw_register(chip->fw_file, buf, (size_t)len);
	if (rc != 0) {
		fprintf(stderr, "firmware registry rejected %s (rc=%d)\n",
		    path, rc);
		free(buf);
		return (-1);
	}
	fprintf(stderr, "firmware: %s (%ld bytes)\n", path, len);
	return (0);
}

int
uwifi_chip_open(const char *forced, struct uwifi_libusb **usb,
    const struct uwifi_chip **chip, char *err, size_t errlen)
{
	const struct uwifi_chip *table;
	size_t i, n;
	char last[256] = "";

	if (usb == NULL || chip == NULL)
		return (-1);
	*usb = NULL;
	*chip = NULL;
	table = uwifi_chip_table(&n);

	if (forced != NULL && forced[0] != '\0') {
		const struct uwifi_chip *want = uwifi_chip_by_name(forced);

		if (want == NULL) {
			if (err != NULL)
				snprintf(err, errlen, "unknown chip: %s", forced);
			return (-1);
		}
		*usb = uwifi_libusb_open(want->usb_vid, want->usb_pid, err,
		    errlen);
		if (*usb == NULL)
			return (-1);
		*chip = want;
	} else {
		for (i = 0; i < n; i++) {
			char why[256];

			*usb = uwifi_libusb_open(table[i].usb_vid,
			    table[i].usb_pid, why, sizeof(why));
			if (*usb != NULL) {
				*chip = &table[i];
				break;
			}
			snprintf(last, sizeof(last), "%s: %s", table[i].name,
			    why);
		}
		if (*usb == NULL) {
			if (err != NULL)
				snprintf(err, errlen,
				    "no supported radio found (%s)", last);
			return (-1);
		}
	}
	fprintf(stderr, "chip: %s (%04x:%04x) firmware %s\n", (*chip)->name,
	    (*chip)->usb_vid, (*chip)->usb_pid, (*chip)->fw_file);
	return (0);
}

static void
uwifi_chip_sleep_ms(unsigned int ms)
{
	struct timespec ts;

	ts.tv_sec = ms / 1000u;
	ts.tv_nsec = (long)(ms % 1000u) * 1000000L;
	(void)nanosleep(&ts, NULL);
}

int
uwifi_chip_probe(const struct uwifi_chip *chip, const char *fw_dir,
    struct uwifi_libusb **usb, struct usb_interface **intf,
    struct ieee80211_hw **hw, char *err, size_t errlen)
{
	struct usb_device_id id;
	int attempt;
	int rc;

	if (chip == NULL || usb == NULL || intf == NULL || hw == NULL)
		return (-1);
	*hw = NULL;
	*intf = NULL;
	if (uwifi_chip_load_firmware(chip, fw_dir) != 0)
		return (-1);

	for (attempt = 1; attempt <= 3; attempt++) {
		if (*usb == NULL) {
			char why[256];

			*usb = uwifi_libusb_open(chip->usb_vid,
			    chip->usb_pid, why, sizeof(why));
			if (*usb == NULL) {
				if (attempt < 3) {
					uwifi_chip_sleep_ms(1500);
					continue;
				}
				if (err != NULL)
					snprintf(err, errlen, "usb: %s", why);
				return (-1);
			}
		}
		*intf = uwifi_libusb_interface(*usb);
		uwifi_chip_fill_usb_id(chip, &id);
		rc = rtw_usb_probe(*intf, &id);
		fprintf(stderr, "rtw_usb_probe: rc=%d (attempt %d)\n",
		    rc, attempt);
		if (rc != 0) {
			uwifi_libusb_close(*usb);
			*usb = NULL;
			if (err != NULL)
				snprintf(err, errlen,
				    "driver probe failed: rc=%d", rc);
			return (-1);
		}
		*hw = usb_get_intfdata(*intf);
		if (*hw != NULL)
			return (0);
		/*
		 * The driver asked for the USB3 persona: the device
		 * re-enumerates and this probe returned without registering.
		 * Drop the stale handle and probe the new device.
		 */
		fprintf(stderr,
		    "radio: USB mode switch requested, re-enumerating\n");
		uwifi_libusb_close(*usb);
		*usb = NULL;
		*intf = NULL;
		uwifi_chip_sleep_ms(2000);
	}
	if (err != NULL)
		snprintf(err, errlen,
		    "driver did not register the radio after USB mode switch");
	return (-1);
}

#endif /* UWIFI_CHIP_TEST */