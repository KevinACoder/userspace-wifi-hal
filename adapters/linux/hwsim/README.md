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

Status: implemented; bring-up in progress.  On the RK3568 lab kernel the app
creates the `mac80211_hwsim` radio with the chip MAC, the kernel's `iw scan`
reaches the medium and the HAL driver TX path (9 probe requests on 2.4 GHz),
but the driver's TX completion is not observed yet and the RX URBs still time
out; the scan therefore returns no BSS.  See the private run evidence for the
current state.  The Linux radio gate in `docs/GATES.md` is the acceptance
criterion.
