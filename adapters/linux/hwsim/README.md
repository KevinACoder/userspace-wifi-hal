# Linux mac80211_hwsim adapter

**Development-only directory.  GPL-2.0.  Do not build for a product.**

This adapter turns the HAL into the medium of a kernel `mac80211_hwsim` radio:
it creates a radio with the adapter's MAC, receives the frames the kernel
mac80211 sends, hands them to the HAL through `uwifi_stack_ops`, and injects
received frames back into the kernel.  `iw`, `wpa_supplicant`, DHCP and the
kernel TCP/IP stack then work on the resulting `wlanX` unchanged.

The kernel mac80211 stack and the `mac80211_hwsim` UAPI are GPL-2.0, so this
directory is GPL-2.0 and is isolated from the BSD product path.  The BSD-only
build (`make bsd-only`) and the FreeBSD target never read it.

Status: to be implemented after the HAL and POSIX port land.  The Linux radio
gate in `docs/GATES.md` is its acceptance criterion.
