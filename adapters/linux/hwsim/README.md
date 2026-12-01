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

Status: **radio gate PASS 2/2** (2026-11-28, RK3568 lab kernel 7.3.0-rc2 +
Alpine initramfs).  The app creates the `mac80211_hwsim` radio with the chip
MAC; the kernel's `iw scan` finds the lab AP; WPA2 associates; the DHCP client gets a lease
from the lab AP; `ping` to the AP is 2/2 in each of two cold boots.  The app's
TX-completion counter and RX-frame counter are nonzero, with no skb-pool
double free and no RX URB errors in the final runs.

Two fixes that made it work:
1. the POSIX backend must run the USB engine asynchronously
   (`lkpi_usb_force_sync_set(false)`) and complete async control URBs through
   the engine's completion, otherwise the driver's URB callbacks never run
   (no TX status, RX URBs time out);
2. the 802.11 receive skb is **borrowed** by the bridge: the substitute's rx
   worker releases it after the bridge callback, so the medium must not free
   it (the earlier free was the double free that poisoned the pool).

The medium is development-only (GPL-2.0) and is excluded from every product
build.

## Diagnostic counters (SIGUSR1)

`kill -USR1 <pid>` makes the medium loop print one line to stderr:

```
uwifi-stats: tx=… mgmt=… data=… bcn=… ctrl=… noack=… pend_add=… pend_done=…
  pend_swept=… pend_drop=… pend_cur=… pend_max=… lkpi_done=… lkpi_scan=…
  inflight=… unacked=… purges=… rx_in=… rx_refused=… rx_drops=…
  rx_frames=… rx_qlen=… pool_used=… pool_high=… heap=…/… fail_hdr=…
  fail_small=… fail_large=… alloc_fail=… double_free=…
```

The split is the point: `tx_*` says what the kernel asked the radio to send,
`pend_add`/`pend_done`/`pend_swept` say whether the driver's completion came
back or the 300 ms sweep had to answer in its place, `purges`/`inflight` say
whether the transport refused the frame, and the `pool_*` fields say whether
the skb pool was the limit.  A ping that keeps working while `pend_swept`
grows is "the frames went out but mac80211 was told they failed"; that is a
different defect from a purged frame.  The line is read by
`runs/20261202-wifi-apmode/apmode_run.py hal_stats()`; it is not a product
interface.
