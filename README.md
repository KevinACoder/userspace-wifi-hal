# userspace-wifi-hal

A userspace USB Wi-Fi HAL for SoftMAC chips, with the wireless stack and the
network stack kept in the kernel.

The HAL owns the chip and the air: firmware download, efuse, PHY/MAC
initialisation, TX/RX descriptors, hardware ACK/retry, and the USB transport.
The kernel stack owns the 802.11 control plane: scan, authentication,
association, the 4-way handshake, power save, rate control and crypto.

Two stack adapters share one HAL:

- **Linux** — `mac80211_hwsim` generic-netlink medium in front of the kernel
  `mac80211`.  This is the development and reference path; the kernel stack is
  GPL, so the adapter lives in its own GPL directory and is never built for the
  product.
- **FreeBSD** — a small `if_uwifi` net80211 bridge plus a generic-netlink frame
  tunnel.  net80211, `wpa_supplicant`, DHCP and the TCP/IP stack stay native
  and unmodified.  This is the product path and contains no GPL code and no
  LinuxKPI.

Target hardware for the first port: Realtek RTL8821CU (`0bda:c820`), 1T1R
802.11ac, USB 2.0.  The chip knowledge comes from the dual-licensed Linux
`rtw88` driver; the userspace OS layer is first-party BSD-3.

## Status

This repository is at the bring-up stage.  The seam definitions and host
contract tests are in place; the HAL import, the POSIX port and the two stack
adapters are being developed.  See `docs/GATES.md` for the acceptance gates;
nothing in this repository is claimed working until its gate has evidence.

## Build

```sh
make host                  # host contract tests (no hardware)
make bsd-only              # host tests + licence + public-language gates
make check-license         # GPL is allowed only under adapters/linux/
make check-public-language # no internal stage codes, private paths or lab data
```

The Linux and FreeBSD HAL builds are added as the port lands
(`make linux-aarch64`, `make linux-hwsim`, `make freebsd-aarch64`).

## Layout

```
components/uwifi-port/     public seam headers (os, usb, stack)
components/uwifi-hal/      chip HAL: rtw88 import, LinuxKPI-compatible OS layer,
                           POSIX port, HAL/stack glue
adapters/linux/hwsim/      GPL-2.0 development-only mac80211_hwsim medium
adapters/freebsd/genl/     userspace side of the if_uwifi frame tunnel
adapters/freebsd/if_uwifi/ net80211 kernel bridge (BSD-3)
apps/uwifi-hald/           HAL + adapter daemon
tests/host/                host contract tests
docs/                      architecture, gates, patch policy, board notes
firmware/                  RTL8821C firmware notice and manifest
```

## License

First-party code is BSD-3-Clause.  `adapters/linux/hwsim/` is GPL-2.0 and is a
development-only directory: it is excluded from the BSD-only target and from
every FreeBSD/product build.  Imported `rtw88` is dual `GPL-2.0 OR
BSD-3-Clause`; this project uses the BSD-3 option.  The imported LinuxKPI
compatibility layer is BSD-3-Clause (one skbuff-pool header carries an
Apache-2.0 lineage notice).  See `LICENSES.md` and `PROVENANCE.md`.
