# FreeBSD generic-netlink adapter (userspace side)

The product-side frame tunnel.  The kernel `if_uwifi` bridge exposes a
`uwifi` generic-netlink family; this component resolves the family, queues
outgoing MPDUs from the bridge, injects received MPDUs, and maps the
`uwifi_stack_ops` contract onto those messages.

- Kernel side: `../../kernel/freebsd/if_uwifi/` (loadable module)
- License: BSD-3-Clause
- No LinuxKPI, no TAP device, no userspace wireless stack.
- Header: `include/uwifi_genl.h` (message and attribute definitions, versioned).

## Monitor mode

The kernel reports a monitor vap as `UWIFI_VIF_MONITOR`.  The bridge does not
create a driver monitor interface (the imported driver has no monitor vif
type); it keeps the station anchor port and turns the monitor on through the
HAL's receive-filter seam (`lkpi80211_drv_set_monitor()`), after `START` and on
every subsequent start.  `UWIFI_EVT_SET_CHANNEL` pins the radio, and BSS events
for the monitor vap are ignored.  The stats line carries `mon_rx`, `mon_on` and
`mon_off`; `mon_rx` is the number of frames the bridge received while the
monitor state was selected.  Monitor is a test capability and is not reachable
from a product configuration.

Status: implemented; the userspace side is the product path for the
RTL8821CU userspace HAL.  The bridge and radio gates in `docs/GATES.md` are
its acceptance criteria.
