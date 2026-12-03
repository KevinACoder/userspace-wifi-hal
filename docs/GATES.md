# Gates

Every gate is pre-registered here before it is run.  A gate changes only by
amending this file before the run, and a gate is never rewritten to match a
result.  `PASS`, `FAIL` and `INCONCLUSIVE` are the only verdicts.

Evidence for every gate: the exact commands, the raw log or serial transcript,
the image/binary sha256, and the environment (kernel/commit/boot id).  A number
without that package is `report-only`, not a pass.

`2/2` means two independent cold boots on the board (power off, power on, boot,
repeat), each producing the gate's evidence.  Process-level repetitions on a
host are not cold boots and are labelled as such.

## Repository gate

- `make host` passes the contract vectors.
- `make bsd-only` passes: host tests, licence firewall, public-language gate.
- The licence firewall rejects GPL outside `adapters/linux/`; the BSD-only
  target does not read the Linux adapter directory.
- The public-language gate rejects internal stage codes, private paths and lab
  data.
- Working tree contains only source and documentation: no images, no logs, no
  build directories, no credentials.

## HAL self-test gate

Platform: RK3568 board running Linux, RTL8821CU attached.

- The HAL enumerates `0bda:c820` (a ZeroCD persona switch is allowed first).
- Firmware for the RTL8821C is located and downloaded; the firmware sha256 is
  recorded.
- The efuse MAC is read and matches the adapter's MAC.
- The HAL finishes PHY/MAC initialisation and reports a ready state.
- The kernel `rtw88` driver is not bound to the device.
- Two process-level repetitions both pass; the evidence includes the HAL log,
  `lsusb` output, firmware sha and board kernel version.

## Linux radio gate

Platform: RK3568 board running Linux with `mac80211_hwsim` in the kernel.

- The HAL plus the hwsim adapter create a kernel `wlan` interface.
- `iw scan` reports the test AP.
- `wpa_supplicant` reaches `wpa_state=COMPLETED` against a WPA2 AP.
- DHCP assigns the interface an address.
- `ping` to the AP's gateway returns 20/20.
- Two process-level repetitions both pass; the evidence includes `iw dev`,
  `iw scan`, the `wpa_supplicant` log, the DHCP lease, the ping output, the
  kernel version and the HAL/adapter sha256.

## FreeBSD bridge gate

Platform: RK3568 board running FreeBSD.

- `sysctl net.wlan.devices` lists the bridge's `uwifi0`.
- `ifconfig wlan0 create wlandev uwifi0` succeeds; the interface is up with the
  configured MAC.
- The userspace daemon receives net80211 scan probes through the frame tunnel
  (non-zero TX-to-user counter).
- An injected beacon from the daemon appears in `ifconfig wlan0 list scan`.
- Two cold boots both pass (2/2); the evidence includes the serial transcript,
  boot id, kernel/dtb/image sha256, `ifconfig`, `sysctl` and the daemon log.

## FreeBSD radio gate

Platform: RK3568 board running FreeBSD.

- WPA2 association through net80211 completes.
- DHCP assigns the interface an address.
- `ping` to the AP's gateway returns 20/20.
- Two cold boots both pass (2/2); same evidence package as the bridge gate plus
  `wpa_supplicant` and DHCP output.

## FreeBSD 5 GHz radio gate

Platform: RK3568 board running FreeBSD, RTL8821CU adapter, access point on a
5 GHz channel.

- `ifconfig wlan0 list chan` lists the 5 GHz channels (11a / 11na, 20 MHz); the
  channels are the non-DFS set, because the bridge does not implement radar
  detection.
- WPA2 association through net80211 completes with the interface on the access
  point's 5 GHz channel: `ifconfig wlan0` shows that channel and its 5 GHz
  frequency, not only the association state.
- DHCP assigns the interface an address.
- `ping` to the AP's gateway returns 20/20.
- Two cold boots both pass (2/2); same evidence package as the FreeBSD radio
  gate, plus the access point's own `iw dev` view of the channel.
- Throughput on this band is reported, not gated.

## Access point gate

Platform: RK3568 board, HAL radio acting as a 2.4 GHz access point (20 MHz, one
client), host machine as the station client.  This is a test capability: the
access-point code path is reachable only from test images and test launch
parameters, never from a product configuration.

- The interface is in access-point mode and the access point daemon reports the
  interface enabled.
- A client associates and `ping` to the board returns 20/20, first with an open
  network and then with WPA2-PSK/CCMP.
- Beacons are visible on the air at a 100 ms interval (100 ± 10 ms measured on a
  monitor interface) with the expected SSID.
- Throughput in the access-point-to-client direction is gated at 10 Mbit/s
  (median of 30 s windows); the client-to-access-point direction is reported.
- A 30 minute soak keeps the client associated, loses at most 1% of pings, and
  shows no kernel panic and no double free in the HAL.
- The station-mode radio gate still passes on the same software build.
- Two cold boots both pass (2/2); the evidence includes the access point
  daemon log, the interface state, the client's link state, a beacon capture
  and the image/binary sha256.

## Monitor gate

Platform: RK3568 board, HAL radio receiving on a fixed channel.  This is a test
capability of the HAL and the two stack adapters; it makes no product promise.

Linux development path:

- The HAL starts with the monitor receive filter and a fixed channel; the
  kernel's monitor interface is created on the radio and is up.
- The register census (when enabled) shows the receive control register's
  accept-all bit set and the receive filter maps open after the monitor
  transition.
- A capture on the monitor interface contains the access point's beacons: the
  expected SSID and BSSID, a 100 ms beacon interval (100 ± 10 ms), and the
  channel in the radiotap header equal to the configured channel.
- The capture also contains unicast frames addressed to a station other than
  the radio itself (an association exchange or data traffic from a second
  station on the same channel), which the default receive filter would drop.
- No kernel panic, no double free in the HAL, no USB transfer timeout.
- Two cold boots both pass (2/2); the evidence includes the HAL log, the
  interface state, the capture, the census line and the binary sha256.

FreeBSD product path:

- The net80211 monitor interface is created on the bridge's wlandev, set to the
  access point's channel and up; the daemon reports the monitor transition and
  the configured channel.
- The same receive-filter census and capture criteria as the Linux path.
- The bridge's receive counters and the kernel's received-frame counters are
  non-zero for the capture window.
- No kernel panic, no daemon death, no USB transfer timeout.
- Two cold boots both pass (2/2); the evidence includes the module and daemon
  hashes, the interface state, the capture, the census line and the image
  sha256.

The station-mode radio gate still passes on the same software build, on both
paths.  Control frames shorter than a three-address header and frames with a
failed FCS are not part of this gate.

## Product reachability gate

Platform: RK3568 board running the FreeBSD product image over the HAL radio.

- A host on the AP side gets an HTTP 200 from the product's `/api/status` over
  the wireless link.
- Throughput is reported, not gated.
- Two cold boots both pass (2/2).

## Stop rules

- Any GPL code in a product target: stop, roll back; the licence gate must
  catch it.
- The Linux radio gate not passing after the declared time box: do not move to
  the FreeBSD radio gate; diagnose the HAL/stack seam first.
- The FreeBSD bridge gate blocked by net80211 locking or panics with no new
  observation after the declared time box: stop and record a decision; the
  product fallback is a chip already supported by the native `rtwn` driver, not
  a userspace wireless stack.
- The access-point daemon cannot be provisioned in a test image: stop; do not
  pull it into a product image to make the gate possible.
- Any access-point code path reachable from a product configuration: stop and
  move it behind a test-only switch.

## Mode-parity and A-MPDU gates (added with tunnel version 4)

Pre-registered before the run that introduced them; thresholds are not to be
changed after a measurement.  Evidence format is the same as every other gate
here (commands, raw log, image/binary sha256, boot id/environment).

- `CONTRACT-1`: for each of the station, access-point and monitor roles, one
  cold boot prints the whole `ops-census:` table and every entry
  `docs/CONTRACT-MATRIX.md` marks as required for that role has a non-zero
  count; no panic, no USB `-110`, daemon alive.  2/2 cold boots per role.
- `AP-10` (A-MPDU contract): the air capture shows an ADDBA request issued by
  the access point and the peer's success response, at least one BlockAck from
  the peer (the access point sent an A-MPDU), `hw.uwifi.ampdu_tx_req` and
  `ampdu_tx_resp_ok` each non-zero and consistent with the bridge counters,
  and at least 90% of the access point's data frames carrying AGG_EN (the
  HAL's `ampdu_en` counter).  2/2.
- `AP-11` (beacon template): `ieee80211_beacon_get_tim` returns the same frame
  net80211 built (content identical except the timestamp field), the driver's
  reserved-page path completes without a NULL template, and beacons are on the
  air at 100 ± 10 ms.  2/2.
- `MON-5G`: the monitor gate's evidence, repeated on channel 36.  2/2.
- Negative: an old-protocol daemon against the new module (and the reverse)
  must fail to attach and print the protocol mismatch.

## Second radio gates (RTL8822BU)

Pre-registered before the second-radio adaptation run.  The gates above stay
as written; this section adds the RTL8822BU (`0bda:b82c`) to the matrix as a
supported model, one radio at a time.  The RTL8821CU path is unchanged and
its gates stay in force.  Scope: station mode, 2.4 GHz only; the access-point,
5 GHz and monitor gates are not part of this set.

- `HAL-2B` (self-test, Linux and FreeBSD): the HAL enumerates the RTL8822BU
  (Wi-Fi interface class 0xff), loads the `rtw8822b` firmware and reports its
  version, reads a non-zero efuse MAC equal to the MAC that the Linux
  in-kernel `rtw88_8822bu` driver reports for the same adapter, and reports
  HAL ready with `rtw_usb_probe rc=0`; on the userspace-HAL platform the
  kernel has no driver bound to the radio.  Two process repetitions per cold
  boot; 2/2 cold boots per platform.
- `RADIO-L-2B` (Linux development path): the HAL plus the hwsim adapter create
  a kernel wlan interface; `iw scan` reports the test access point; WPA2
  reaches COMPLETED; DHCP assigns an address; ping to the access point is
  20/20.  2/2 cold boots.
- `RADIO-B-2B` (FreeBSD product path): `if_uwifi` attach, station vap up,
  WPA2 association, DHCP, ping 20/20, no kernel panic, no HAL double free and
  no USB `-110`.  2/2 cold boots.
- `REG-8821CU` (regression): the RTL8821CU Linux development radio gate and
  the FreeBSD radio gate both pass 2/2 cold boots on the same HAL/daemon
  binaries as the RTL8822BU run.  Adding a registry entry must not change the
  first radio's behaviour.
- Throughput on all three paths is reported, not gated.  No debug tracing
  environment may be enabled during a throughput window.
