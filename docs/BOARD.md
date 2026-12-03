# Board notes

These notes describe the development bench, not a product configuration.
Serial, power and TFTP tooling are lab-local and are not part of this
repository.

## Hardware

- RK3568-E4AP5G1-ITX (aarch64), USB 2.0 host port, SATA, GMAC.
- RTL8821CU USB adapter (`0bda:c820`), 1T1R 802.11ac.  It may enumerate first
  as a ZeroCD mass-storage device (`0bda:1a2b`); the HAL's USB port performs
  the persona switch.
- RTL8822BU USB adapter (`0bda:b82c`), 2T2R 802.11ac, USB 2.0.  It is a
  Wi-Fi + Bluetooth combo: the Wi-Fi function is interface 2 (class 0xff,
  bulk `0x84` in, bulk `0x05/0x06/0x08` out, interrupt `0x87`), while
  interfaces 0/1 are the Bluetooth side and are never claimed by this HAL.
  This adapter has no ZeroCD persona.
- Attach the RTL8822BU to the XHCI host port on this bench.  The panel's
  EHCI hub path fails port reset for reasons outside the adapter; that is a
  bench fault, not a radio gate, and the HAL does not work around it.
- A separate host runs the test AP and DHCP server.  It is an access point,
  **not** a development host: the HAL is never compiled or run there, and its
  AP configuration is not used as a build target.

## Linux development environment

The board runs a normal Linux userland from SATA (Debian is the reference) with
a lab kernel built from the mainline tree.  Two configurations are used:

```
# in-kernel ground truth (only for the reference station run; not the HAL)
CONFIG_RTW88=y
CONFIG_RTW88_CORE=y
CONFIG_RTW88_USB=y
CONFIG_RTW88_8822BU=y

# userspace HAL: the kernel must not claim the radio
CONFIG_MAC80211=y
CONFIG_CFG80211=y
CONFIG_MAC80211_HWSIM=y
CONFIG_RTW88=n
```

`CONFIG_RTW88=n` is required for the HAL: the chip belongs to the userspace
HAL, and the kernel must not claim it.  Keep SATA, GMAC and USB support.  This
lab kernel is a bench artifact; the product image is not changed.

Userland packages for the bench:

```
libusb-1.0-0-dev  build-essential  pkg-config
wpa_supplicant iw  isc-dhcp-client
```

## Boot sequence

1. Build the lab kernel and stage `Image` plus the board DTB on the lab TFTP
   server (names are lab-local; keep the product images untouched).
2. Power on the board and boot the lab kernel with the SATA root filesystem.
3. Verify:

```sh
uname -a
sysctl -b kern.boot_id
modprobe mac80211_hwsim radios=0
iw dev
lsusb -d 0bda:c820
dmesg | grep -iE 'rtw88|hwsim'
```

4. Confirm the kernel did not bind `rtw88` to the adapter.  If it did, unbind
   it for the session and fix the lab kernel configuration; do not paper over
   it in the HAL.
5. Start the test AP on the separate AP host.  For the WPA2 gate, add a
   WPA2 BSS next to the open BSS without disturbing the open one, and restore
   the AP configuration when the gate is done.

## Running the HAL

The HAL and `uwifi-hald` are built in this repository (see the top-level
`Makefile`) and copied to the board.  The HAL opens the adapter through
libusb; the kernel's `mac80211_hwsim` provides the radio.

Radio selection is a registry table, not a compile-time choice:

```
uwifi-hald --list-chips                     # supported radios and firmware
uwifi-hald --self-test --fw-dir /tmp        # auto-detect the attached radio
uwifi-hald --self-test --fw-dir /tmp --chip rtl8822bu
uwifi-hwsim --fw-dir /tmp [--chip rtl8822bu]
```

Keep the board's serial console as the evidence source; a gate is not passed
until its commands and raw output are captured.

## Power discipline

Power the board off when the bench session stops.  Leaving a board powered on
between sessions hides stale USB/PHY state; the next user assumes a clean
bench.  Serial, power and TFTP commands are lab-local.
