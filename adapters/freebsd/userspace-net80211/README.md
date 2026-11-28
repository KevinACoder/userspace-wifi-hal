# FreeBSD userspace net80211 fallback

**Laboratory fallback only; not a product path.**

If the `if_uwifi` kernel bridge cannot be made correct, this directory can host
a userspace net80211 port plus a TAP delivery adapter.  It is not the product
route: the product needs kernel net80211 semantics, `wpa_supplicant` and
`iw` behaviour, and a TAP path cannot provide them without a second wireless
stack and a supplicant.

Status: intentionally empty.
