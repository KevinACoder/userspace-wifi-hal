# Licenses

## First-party

- All code in this repository not listed below: BSD-3-Clause
  (`LICENSE`).

## Imported / external

| Component | License | Where |
|---|---|---|
| Linux `rtw88` driver | `GPL-2.0 OR BSD-3-Clause`; this project uses BSD-3-Clause | `components/uwifi-hal/drivers/rtw88/` |
| LinuxKPI-compatible driver layer | BSD-3-Clause; `skbuff_pool.h` has an Apache-2.0 lineage notice | `components/uwifi-hal/linuxkpi/` |
| FreeBSD net80211 | BSD-2-Clause | external kernel dependency of the FreeBSD adapter |
| FreeBSD netlink / generic netlink | BSD-2-Clause | external kernel dependency of the FreeBSD adapter |
| RTL8821C firmware | Realtek binary redistribution notice | `firmware/` |
| RTL8822B firmware | Realtek binary redistribution notice | `firmware/` |
| Linux `mac80211_hwsim` adapter | GPL-2.0; **development-only directory** | `adapters/linux/hwsim/` |
| Linux kernel mac80211 | GPL-2.0 | development bench only; never shipped in a product image |

## Rules

- Product targets (the FreeBSD adapter, the HAL, the daemon and the FreeBSD
  image) contain no GPL, AGPL or LGPL code.
- `adapters/linux/` is the only directory allowed to contain GPL-2.0 code.  It
  is excluded from `make bsd-only` and from the FreeBSD/product build.
- BSD and MIT notices are preserved.  Apache-2.0 components keep their NOTICE.
- Every third-party component has a row in `PROVENANCE.md` before it enters an
  image.
- GPL reference implementations are read-only and are not imported.
