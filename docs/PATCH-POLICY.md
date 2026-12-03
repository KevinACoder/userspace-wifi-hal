# Patch and import policy

## Imported units

| Unit | Source | Pin | License | Policy |
|---|---|---|---|---|
| `rtw88` driver | Linux mainline `drivers/net/wireless/realtek/rtw88` | `b98a1dfd4661670b9e16d9c74da43e0389ef7e62` (v7.3-rc2) | `GPL-2.0 OR BSD-3-Clause`, BSD-3 option | verbatim; SPDX headers preserved; no semantic edits |
| LinuxKPI-compatible driver layer | first-party freewificam component | recorded in `PROVENANCE.md` | BSD-3-Clause (one Apache-2.0 lineage header) | imported headers and generic core; RTOS/CherryUSB backend not imported |
| RTL8821C firmware | Realtek / linux-firmware | sha256 in `firmware/README.md` | Realtek binary redistribution notice | redistributed with notice; never reverse-engineered |
| RTL8822B firmware | Realtek / linux-firmware | sha256 in `firmware/README.md` | Realtek binary redistribution notice | redistributed with notice; never reverse-engineered |
| FreeBSD net80211 and netlink | FreeBSD source tree | `61c70dc16a79efcb9db732d37706cd311f555d9a` | BSD-2-Clause | external kernel dependency; not vendored |

## Rules

1. Every imported file keeps its original SPDX line and copyright.  Changes to
   imported files are limited to build integration and must be recorded as a
   patch in `components/uwifi-hal/drivers/rtw88/patches/` together with a
   one-line reason and the exact `git diff` range.
2. The HAL's OS adaptation lives in `components/uwifi-hal/port/posix/` and in
   the LinuxKPI-compatible layer; imported driver code is not rewritten to
   match a host API.
3. A new vendor file, firmware blob or third-party component needs a row in
   `PROVENANCE.md` and `LICENSES.md` before it is built into an image.
4. The development-only Linux adapter (`adapters/linux/`) may contain GPL-2.0
   code.  It is excluded from `make bsd-only`, from the FreeBSD target and from
   every product image.  No GPL code may be copied from it into another
   directory.
5. The GPL userspace reference implementation and the GPL diagnostic tool are
   read-only references.  They are not imported, linked or copied.  Their
   register/frame sequences may be compared during development; the resulting
   code in this repository must be written against the imported BSD-3 units.
6. Pins are recorded, not followed automatically.  Updating a pin means
   re-running the affected gates and recording the new evidence.
7. Public files must pass the public-language gate: functional names only, no
   internal stage codes, private paths, lab addresses or credentials.
