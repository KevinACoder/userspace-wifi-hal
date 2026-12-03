/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * Host contract test for the chip registry.  It compiles uwifi_chip.c with
 * UWIFI_CHIP_TEST, so no driver, LinuxKPI or libusb is needed: the table and
 * the name lookup are the surface under test.
 */
#include <stdio.h>
#include <string.h>

#include "uwifi/chip.h"

static int failures;

static void
check(int cond, const char *what)
{
	if (!cond) {
		fprintf(stderr, "chip registry: FAIL: %s\n", what);
		failures++;
	}
}

int
main(void)
{
	const struct uwifi_chip *table, *chip;
	size_t i, j, n;

	table = uwifi_chip_table(&n);
	check(table != NULL, "table is not empty");
	check(n >= 2, "both supported radios are present");

	for (i = 0; i < n; i++) {
		check(table[i].name != NULL && table[i].name[0] != '\0',
		    "chip name is set");
		check(table[i].fw_file != NULL && table[i].fw_file[0] != '\0',
		    "firmware file is set");
		check(table[i].fw_name != NULL && table[i].fw_name[0] != '\0',
		    "firmware request path is set");
		check(strncmp(table[i].fw_name, "rtw88/", 6) == 0,
		    "firmware request path is under rtw88/");
		for (j = i + 1; j < n; j++) {
			check(strcmp(table[i].name, table[j].name) != 0,
			    "chip names are unique");
			check(!(table[i].usb_vid == table[j].usb_vid &&
			    table[i].usb_pid == table[j].usb_pid),
			    "USB identities are unique");
		}
	}

	chip = uwifi_chip_by_name("rtl8821cu");
	check(chip != NULL, "rtl8821cu is registered");
	if (chip != NULL) {
		check(chip->usb_vid == 0x0bda && chip->usb_pid == 0xc820,
		    "rtl8821cu identity");
		check(strcmp(chip->fw_file, "rtw8821c_fw.bin") == 0,
		    "rtl8821cu firmware");
	}

	chip = uwifi_chip_by_name("rtl8822bu");
	check(chip != NULL, "rtl8822bu is registered");
	if (chip != NULL) {
		check(chip->usb_vid == 0x0bda && chip->usb_pid == 0xb82c,
		    "rtl8822bu identity");
		check(strcmp(chip->fw_file, "rtw8822b_fw.bin") == 0,
		    "rtl8822bu firmware");
	}

	check(uwifi_chip_by_name("not-a-radio") == NULL,
	    "unknown name is rejected");
	check(uwifi_chip_by_name(NULL) == NULL, "NULL name is rejected");

	if (failures != 0)
		return (1);
	printf("chip registry: OK (%zu radios)\n", n);
	return (0);
}