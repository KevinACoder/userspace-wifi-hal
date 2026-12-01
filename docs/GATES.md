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
