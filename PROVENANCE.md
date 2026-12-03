# Provenance

No row, no image entry.  Pins are recorded facts, not automatic follows; an
update re-runs the affected gates.

## Imported source

| Asset | Source / pin | License | Use | Changes |
|---|---|---|---|---|
| Linux `rtw88` driver | Linux mainline `drivers/net/wireless/realtek/rtw88`, pin `b98a1dfd4661670b9e16d9c74da43e0389ef7e62` (v7.3-rc2) | `GPL-2.0 OR BSD-3-Clause`; this project uses BSD-3-Clause | chip HAL: firmware, efuse, PHY/MAC, USB, TX/RX descriptors | imported verbatim; original SPDX headers preserved; build integration only |
| LinuxKPI-compatible driver layer | first-party freewificam component, pin `fdceccb95dc85c70229709973ffcd150e643c7cd` (freewificam) / `08525a545d613f2cba27fdcbbe4a4e8490d0c6a1` (workspace) | BSD-3-Clause; `skbuff/skbuff_pool.h` carries an Apache-2.0 lineage notice | driver-facing Linux API shapes, mac80211/cfg80211 object model, USB engine backend seam | headers and generic core imported; RTOS/CherryUSB backend not imported; the POSIX port replaces the OSAL |
| RTL8821C firmware | Realtek / linux-firmware; `firmware/rtw8821c_fw.bin`, 139,472 bytes, sha256 `2ef409bc418549fcf294061dd0cae1fc22fd9da79b60524950b25de18732f3f0` | Realtek binary redistribution notice (`firmware/REALTEK-LICENCE.txt`) | firmware download at HAL bring-up | unmodified vendor binary; redistributed with notice; no reverse engineering |
| RTL8822B firmware | Realtek / linux-firmware, commit `9a80a04181713da7f8187ec928c15160137f3262`; `firmware/rtw8822b_fw.bin`, 161,240 bytes, sha256 `a72da690597bfa99d8eb6fc2ab090d18d8ad92ac2befd35db1c9e3662d8d8418` | Realtek binary redistribution notice (`firmware/REALTEK-LICENCE.txt`) | firmware download at HAL bring-up for RTL8822BU | unmodified vendor binary; redistributed with notice; no reverse engineering |

## External dependencies (not vendored)

| Asset | Source / pin | License | Use |
|---|---|---|---|
| FreeBSD net80211 | FreeBSD source tree, pin `61c70dc16a79efcb9db732d37706cd311f555d9a` | BSD-2-Clause | kernel wireless stack for the FreeBSD adapter |
| FreeBSD netlink / generic netlink | same FreeBSD pin | BSD-2-Clause | kernel/user frame tunnel |
| FreeBSD `if_rtwn` | same FreeBSD pin | BSD-2-Clause | attach/scan/transmit template for `if_uwifi`; read as a reference, no code copied |
| Linux `mac80211_hwsim` | development bench kernel | GPL-2.0 | development-only medium for the Linux adapter; never in a product image |
| hwsim medium helpers | the GPL-2.0 userspace Wi-Fi reference's hwsim medium (`genl.c`, `genl.h`, the `mac80211_hwsim` UAPI header; Kismet-derived) and the `linuxkpi_80211` bridge seam | GPL-2.0 | generic-netlink client and hwsim UAPI for the development-only Linux adapter; imported only under `adapters/linux/hwsim/`, excluded from every BSD/product build |

## Read-only references (not imported)

| Reference | License | Use |
|---|---|---|
| GPL userspace Wi-Fi driver reference | GPL-2.0 | behavioral comparison only: USB sequence, hwsim use, station behaviour. No code is copied or linked. |
| GPL register/frame diagnostic tool | GPL-2.0 | behavioral comparison only; not linked and not shipped. |

The project does not distribute a product image containing GPL code.  The
development-only Linux adapter directory carries its own GPL-2.0 license and is
excluded from every BSD-only and product build.
