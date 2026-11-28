# Adapters

An adapter maps the `uwifi_stack_ops` frame tunnel onto one kernel wireless
stack.  One HAL, two adapters; the adapters are first-class members of this
repository, not workspace glue.

| Directory | Platform | Wireless stack | Network stack | License | Role |
|---|---|---|---|---|---|
| `linux/hwsim/` | Linux | kernel mac80211 through `mac80211_hwsim` | kernel | GPL-2.0, development only | development and reference |
| `freebsd/genl/` | FreeBSD | kernel net80211 through `if_uwifi` | kernel | BSD-3-Clause | product: userspace side |
| `freebsd/if_uwifi/` | FreeBSD | kernel net80211 | kernel | BSD-3-Clause | product: kernel bridge |
| `freebsd/userspace-net80211/` | FreeBSD | userspace net80211 port | kernel through TAP | BSD-3-Clause | laboratory fallback only, not a product path |

Rules:

- The Linux adapter directory is the only place GPL-2.0 code may live.  It is
  not read by `make bsd-only` or by any FreeBSD/product target.
- Both product adapters implement the same `uwifi_stack_ops` contract and
  share the host contract vectors in `tests/host/stack_ops/`.
- An adapter has its own README with its stack pin, build command, test status
  and known issues.
