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

The FreeBSD product path is functional on the RTL8821CU: the kernel bridge is
built from `kernel/freebsd/if_uwifi/` as a loadable module, and cold-boot WPA2
association, DHCP and a ping data path have passed repeated clean boots on
RK3568.  The Linux `mac80211_hwsim` adapter remains the hardware-independent
development path.  See `docs/GATES.md` for the acceptance gates and
`kernel/freebsd/if_uwifi/README.md` for build/load instructions.

## Build

```sh
make host                  # host contract tests (no hardware)
make bsd-only              # host tests + licence + public-language gates
make check-license         # GPL is allowed only under adapters/linux/
make check-public-language # no internal stage codes, private paths or lab data
```

The Linux and FreeBSD HAL builds are `make linux-aarch64`,
`make linux-hwsim` and `make freebsd-aarch64`; `make mock-freebsd` builds the
protocol mock used by the hardware-independent tests.

## Layout

```
components/uwifi-port/     public seam headers (os, usb, stack)
components/uwifi-hal/      chip HAL: rtw88 import, LinuxKPI-compatible OS layer,
                           POSIX port, HAL/stack glue
adapters/linux/hwsim/      GPL-2.0 development-only mac80211_hwsim medium
kernel/freebsd/if_uwifi/   net80211 kernel bridge as a loadable module (BSD-3)
include/uwifi_genl.h       kernel/userspace generic-netlink protocol header
adapters/freebsd/genl/     userspace side of the if_uwifi frame tunnel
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
