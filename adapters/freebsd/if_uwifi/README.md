# FreeBSD if_uwifi net80211 bridge

A small kernel driver that presents a virtual net80211 radio and tunnels
MPDUs to a userspace daemon over generic netlink.

- `ieee80211_ifattach` + a single STA vap created through
  `ieee80211_vap_setup`/`ieee80211_vap_attach`.
- `ic_transmit`/`ic_raw_xmit` queue MPDUs for the userspace side;
  `ieee80211_input_all` injects received MPDUs.
- `ic_scan_start`/`ic_scan_curchan`/`ic_scan_end`/`ic_set_channel` drive the
  userspace channel follow.
- `ieee80211_set_software_ciphers(WEP|TKIP|AES_CCM)` keeps crypto in
  net80211; the HAL only sees plaintext MPDUs.
- No LinuxKPI, no TAP device.  The driver is static in the mfs kernel (the
  image has no loader).

The attach/scan/transmit structure follows `if_rtwn` (BSD-2) as a reference;
the bridge itself is first-party BSD-3-Clause.

Status: to be implemented after the Linux radio gate.  The FreeBSD bridge gate
in `docs/GATES.md` is its acceptance criterion.
