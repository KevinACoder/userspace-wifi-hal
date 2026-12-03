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
- **OpenBSD** — a fixed `uwifi0` net80211 bridge plus a character-device
  frame tunnel (`/dev/uwifi`).  net80211, the in-kernel WPA2 state machine,
  DHCP and the TCP/IP stack stay native and unmodified; the userspace HAL
  keeps only the chip, firmware and USB transport.  No GPL code, no LinuxKPI,
  no loadable module.

Target hardware: Realtek USB SoftMAC radios driven by the dual-licensed Linux
`rtw88` code; the userspace OS layer is first-party BSD-3.

| Radio | USB ID | Firmware | Notes |
|---|---|---|---|
| RTL8821CU | `0bda:c820` | `rtw8821c_fw.bin` | 1T1R 802.11ac, USB 2.0; may enumerate as a ZeroCD device (`0bda:1a2b`) first |
| RTL8822BU | `0bda:b82c` | `rtw8822b_fw.bin` | 2T2R 802.11ac, USB 2.0; Wi-Fi + Bluetooth combo, the HAL claims only the Wi-Fi interface (2) |

The chip registry (`components/uwifi-hal/port/posix/include/uwifi/chip.h`) is
the only place a radio is added.  The applications select it with `--chip
<name>` or let it auto-detect the attached radio (`--list-chips` prints the
table); the wireless stack adapters and the kernel side are chip-independent.
One radio is used at a time; concurrent multi-radio is not a goal.

## Status

The FreeBSD product path is functional on the RTL8821CU: the kernel bridge is
built from `kernel/freebsd/if_uwifi/` as a loadable module, and cold-boot WPA2
association, DHCP and a ping data path have passed repeated clean boots on
RK3568.  The Linux `mac80211_hwsim` adapter remains the hardware-independent
development path.  See `docs/GATES.md` for the acceptance gates and
`kernel/freebsd/if_uwifi/README.md` for build/load instructions.

The RTL8822BU second radio uses the same registry, adapters and kernel bridge;
only the registry row, the chip's build objects and its firmware are new.

The OpenBSD path is functional on the RTL8822BU: cold-boot WPA2 association,
DHCP and ping 20/20 passed 2/2 on RK3568.  See `adapters/openbsd/README.md`
for the cdev wire contract, build and run instructions, and
`kernel/openbsd/README.md` for the in-tree `uwifi(4)` kernel side, the
integration patch and the source-sync check.

Station support status:

- **RTL8821CU** — first radio.  Station mode is functional on the FreeBSD
  product path and on the Linux development path; the 5 GHz, access-point and
  monitor evidence below is from this radio.
- **RTL8822BU** — second radio.  Station mode was measured on the Linux
  development path and on the FreeBSD product path, 2.4 GHz only, 2/2 cold
  boots each (self-test, WPA2, DHCP, ping 20/20).  The FreeBSD bridge
  advertises one spatial stream, so the radio runs 1SS there.  The HAL handles
  the chip's one-time USB3 persona switch during probe; the imported driver is
  unchanged.  5 GHz, 40/80 MHz, VHT and A-MPDU transmit were not measured for
  this radio and are not claimed.
- **RTL8821CU regression.**  The regression gate for the second-radio change
  is defined in `docs/GATES.md` and has not been run yet.  Until it is, this
  change is not claimed to leave the first radio's behaviour unchanged.

The RTL8821CU radio is dual-band and the FreeBSD path uses both bands.  The
bridge advertises the 2.4 GHz channels and the non-DFS 5 GHz channels
(11a / 11na, 20 MHz); the frame tunnel derives a band and channel number from the
frequency the interface selects, and the station's legacy rate bitmap is
filled for both band index spaces (the 5 GHz band's bitrates start at
6 Mbit/s).  Measured on the board: WPA2 association, DHCP and ping on a
5 GHz channel, and board-to-AP TCP in the same range as the 2.4 GHz band
(18.5-18.9 Mbit/s, see below).  40 MHz, 11ac/VHT, A-MPDU aggregation and the
DFS channels are not advertised yet.

Monitor receive is supported on both paths.  The Linux development path keeps
the kernel `mac80211` monitor interface and its radiotap header, and the HAL
only opens the chip's receive filter to other BSSes and pins the channel.  The
FreeBSD path creates a `net80211` monitor vap on the same wlandev; the bridge
module attaches the radiotap headers and the userspace bridge selects the
monitor receive state on the station anchor port.  Both paths passed the
monitor gate 2/2 cold boots: beacons from the target access point with the
expected SSID and 102.4 ms interval, radiotap channel matching the configured
one, and unicast frames addressed to a second station that the default filter
would drop (see `docs/GATES.md`).  Monitor is a test capability: it is not
reachable from a product configuration, and frame injection, control frames,
frames with a failed FCS, 5 GHz monitor and monitor-plus-station concurrency
are not part of it.

## Throughput

Report-only measurements on the development bench for two radios.  The
RTL8821CU rows use one 1T1R stream at 20 MHz; the RTL8822BU rows use the
radio's own capabilities (2.4 GHz, 20 MHz; 1SS on the FreeBSD bridge).  All
loads are WPA2 and the access point is a separate lab host.  No throughput
gate is defined in `docs/GATES.md`; the numbers are quoted with their
conditions so they can be compared.

| Radio | Path | Direction | Load | Result |
|---|---|---|---|---|
| RTL8821CU | FreeBSD kernel bridge (`net80211` + `if_uwifi` + HAL), 2.4 GHz | board to AP | `iperf3` TCP, 30 s, one stream | **16.7 / 17.2 Mbit/s** (two cold boots, three runs each) |
| RTL8821CU | FreeBSD kernel bridge, 5 GHz | board to AP | `iperf3` TCP, 30 s, one stream | **18.5 / 18.9 Mbit/s** (two cold boots, two runs each, channel 36) |
| RTL8821CU | FreeBSD user-space HAL (frame harness, no kernel bridge) | AP to board | 20 MiB TCP fetch | 18.6 Mbit/s |
| RTL8821CU | Linux user-space HAL (same HAL, hwsim adapter) | AP to board | 20 MiB TCP fetch | 16.8 Mbit/s |
| RTL8821CU | Linux in-kernel `rtw88` (reference only, not part of this HAL) | AP to board | 20 MiB TCP fetch | 43.6 Mbit/s |
| RTL8822BU | FreeBSD kernel bridge, 2.4 GHz | board to AP | `iperf3` TCP, 20 s, one window | **18.1–18.7 Mbit/s** (two cold boots) |
| RTL8822BU | FreeBSD kernel bridge, 2.4 GHz | AP to board | `iperf3` TCP `-R`, 20 s, one window | **23.8–24.5 Mbit/s** (two cold boots) |
| RTL8822BU | Linux user-space HAL (hwsim adapter) | board to AP | `iperf3` TCP, 20 s, one window | **4.2–5.3 Mbit/s** (two cold boots) |
| RTL8822BU | Linux user-space HAL (hwsim adapter) | AP to board | `iperf3` TCP `-R`, 20 s, one window | **31.4–34.8 Mbit/s** (two cold boots) |
| RTL8822BU | Linux in-kernel `rtw88` (reference only, not part of this HAL) | board to AP | `iperf3` TCP, 20 s, one window | **93.9–96.8 Mbit/s** (two cold boots) |
| RTL8822BU | Linux in-kernel `rtw88` (reference only, not part of this HAL) | AP to board | `iperf3` TCP `-R`, 20 s, one window | **74.5–84.2 Mbit/s** (two cold boots) |

How the RTL8821CU rows were measured, same adapter and AP for all of them:

- integrated path: `iperf3 -s` on the AP host, `iperf3 -c <ap-address> -t 30`
  on the board; three runs per cold boot, median of the three, two cold boots.
- 5 GHz row: the same integrated path and load on channel 36, 20 MHz, HT20.
  Two cold boots, but two 30 s runs per boot: the bench 5 GHz access point
  used for this band stopped beaconing after about 70 s of sustained traffic,
  so the third run of each boot was lost (a fixture limit, recorded with its
  serial and kernel logs; the two completed runs per boot spread by 2%).
- user-space rows: a 20 MiB file served over HTTP from the AP host and
  downloaded on the board (wall-clock timed on the board), three runs, median.

How the RTL8822BU rows were measured:

- integrated path: one 20 s `iperf3` window per direction per cold boot, two
  cold boots, 2.4 GHz, WPA2, no debug tracing enabled in the window; the
  board-to-AP and AP-to-board numbers are from the same HAL build.
- the FreeBSD bridge advertises one spatial stream, so the integrated
  RTL8822BU rows are 1SS; the in-kernel reference runs through mac80211's normal
  aggregation and rate control and is not a like-for-like comparison.
- the Linux user-space rows cross the hwsim medium; their transmit direction
  is slower than the FreeBSD bridge's on this design and is quoted as
  measured, not as a capability limit.

The first row is the integrated product path; the user-space rows bound what
this design can reach.  Read them as two questions:

- **FreeBSD against Linux, same userspace design and the same download
  load.** 18.6 against 16.8 Mbit/s on the RTL8821CU: the FreeBSD port is not
  slower, and both are bounded by the same userspace pipeline.  The integrated
  product path measures 16.7-17.2 Mbit/s in the opposite direction, the same
  order of magnitude.  (The rows use different directions, so subtract
  nothing - the comparison is the userspace design, not the direction.)
- **Userspace against the in-kernel driver.** On the RTL8821CU the 2.6x gap
  is the aggregation: the kernel runs A-MPDU (about 0.006 ACK per data frame)
  while the userspace path sends one MPDU per frame with one hardware ACK
  (about 0.53 per frame).  The remaining limit is the USB transfer model: one
  frame per bulk-out transfer, about 0.78 ms per transfer round trip,
  measured with the built-in transmit timeline (`UWIFI_TX_LAT=1`).
  Aggregating several frames into one transfer (`usb_tx_agg_desc_num` is 3 for
  this chip) is the next lever and is not implemented yet.  The RTL8822BU
  integrated numbers land in the same range as the RTL8821CU's (18.1-18.7
  against 16.7-17.2 board to AP), which is consistent with (but does not prove) the
  userspace transmit pipeline being the bound rather than the radio; the in-kernel
  reference is much higher (93.9-96.8) because it is not limited by that
  pipeline.

One change belongs in this record: data frames no longer ask the firmware for a
per-frame transmit status.  Over USB that status arrives as a separate C2H
report whose pace capped the kernel's in-flight window at about 208 frames/s;
riding the driver's ordinary completion path took board-to-AP from 2.4 to
16.7 Mbit/s.  Management frames still request it.  `UWIFI_TX_STATUS_DATA=1`
restores the old behaviour for a measurement arm.

## Console walkthrough

What a healthy session looks like on the board's serial console, and which
lines are worth stopping for.  Addresses, identifiers and file names are
placeholders; the lab's serial/power/TFTP tooling is described in
`docs/BOARD.md` and is not part of this repository.

```
# kernel: the bridge module is loaded and the daemon has attached
uwifi: genl family <id> group <id>
uwifi: uwifi0 attached
uwifi: daemon attached
uwifi0: need multicast update callback

# daemon: firmware, bring-up, ready
firmware: /usr/local/share/uwifi/rtw8821c_fw.bin (<bytes> bytes)
rtw_usb_probe: rc=0
uwifi-hald: radio ready, entering the bridge loop

# net80211 + WPA2 + DHCP
ifconfig wlan0 create wlandev uwifi0
ifconfig wlan0 up
wpa_supplicant -B -i wlan0 -c /etc/wpa_supplicant.conf
ifconfig wlan0
        ...
        status: associated
dhclient wlan0

# data path
ping -c 20 <ap-address>
        20 packets transmitted, 20 packets received, 0.0% packet loss
iperf3 -c <ap-address> -t 30
        [SUM]   0.00-30.00  sec  <bytes>  <rate>  sender
```

Lines that are easy to misread:

| Console line | Meaning | What to do |
|---|---|---|
| `failed to get tx report from firmware` | A frame that asked for a transmit status did not get its C2H report before the 500 ms purge. Only management frames ask now. | An occasional line is benign; a steady stream means the report path is broken. |
| `[usb] xfer timeout type=... submits=... done=... evt_loops=...` | A USB transfer did not complete inside its timeout. The counters separate "the event thread is not receiving completions" from "the event thread itself is stuck". | Correlate with vendor register reads/writes. If it repeats, power-cycle the board before trusting any measurement. |
| `wlan0: link state changed to ...` | net80211's own state machine, not the HAL. | Expected at association and at AP restart. |
| `media: ... DS/1Mbps` in `ifconfig` | net80211's rate-control view, which has no feedback samples through this bridge yet. It is **not** the on-air rate; the firmware's rate adaptation chooses that. | Known limitation; read the on-air rate from the firmware's reports, not from `ifconfig`. |
| `txlat: ...` | Transmit timeline dump. Printed on `SIGUSR1` and only when started with `UWIFI_TX_LAT=1`. | Diagnostic; keep it off for throughput runs. |

Counters live under `hw.uwifi.*` (`sysctl hw.uwifi`).  In a healthy session
`txdone_miss` stays small, `txq_full` does not grow during sustained traffic,
and `tx_reaped` stays at or near zero - it is the lost-completion reaper, a
safety net rather than a normal path.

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
