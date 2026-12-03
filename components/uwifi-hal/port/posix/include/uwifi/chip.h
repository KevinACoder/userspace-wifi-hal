/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * Chip registry: the USB identity, imported driver descriptor and firmware
 * names of every radio this HAL can drive.
 *
 * The table is the single place a second chip is added.  The HAL self-test,
 * the FreeBSD daemon and the Linux hwsim adapter all select the radio through
 * this module, so none of them carries a chip name of its own.
 */
#ifndef UWIFI_CHIP_H
#define UWIFI_CHIP_H

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

struct uwifi_libusb;	/* POSIX libusb backend, uwifi/usb_libusb.h */
struct usb_device_id;	/* LinuxKPI USB match record */
struct usb_interface;	/* LinuxKPI USB interface */
struct ieee80211_hw;	/* driver's 802.11 hardware record */
struct rtw_chip_info;	/* imported rtw88 chip descriptor */

struct uwifi_chip {
	const char			*name;		/* CLI name */
	uint16_t			 usb_vid;
	uint16_t			 usb_pid;
	const struct rtw_chip_info	*hw_spec;	/* rtw88 chip back end */
	const char			*fw_file;	/* basename in the fw dir */
	const char			*fw_name;	/* driver's request path */
};

/* The registry, in selection order (first present radio wins). */
const struct uwifi_chip *uwifi_chip_table(size_t *count);

/* NULL when the name is not in the registry. */
const struct uwifi_chip *uwifi_chip_by_name(const char *name);

/* One line per supported radio, for --list-chips. */
void uwifi_chip_list(FILE *out);

/*
 * Find and open the radio.  With a non-NULL `forced` name only that chip is
 * tried; otherwise the registry order decides.  On success returns 0 and
 * fills `usb`/`chip`; on failure returns -1 and writes a human-readable
 * reason to `err`.
 */
int uwifi_chip_open(const char *forced, struct uwifi_libusb **usb,
    const struct uwifi_chip **chip, char *err, size_t errlen);

/* Read `<dir>/<fw_file>` and register it under both names the driver uses. */
int uwifi_chip_load_firmware(const struct uwifi_chip *chip, const char *dir);

/* Fill the usb_device_id the imported driver's probe expects. */
void uwifi_chip_fill_usb_id(const struct uwifi_chip *chip,
    struct usb_device_id *id);

/*
 * Load the chip's firmware and probe the radio.
 *
 * The rtw88 USB core may answer a probe on a USB-2 link with "switch to USB3
 * mode": the device re-enumerates and the probe returns successfully without
 * registering a hardware record.  The port must then drop the stale handle,
 * wait for the new device and probe again; this helper does that loop and
 * returns only when the driver has published its hw (or the attempts are
 * exhausted).  `usb` is an already-open handle from uwifi_chip_open(); it is
 * replaced when a re-enumeration is needed.
 */
int uwifi_chip_probe(const struct uwifi_chip *chip, const char *fw_dir,
    struct uwifi_libusb **usb, struct usb_interface **intf,
    struct ieee80211_hw **hw, char *err, size_t errlen);

#endif /* UWIFI_CHIP_H */