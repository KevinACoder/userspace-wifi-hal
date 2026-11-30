# FreeBSD generic-netlink adapter (userspace side)

The product-side frame tunnel.  The kernel `if_uwifi` bridge exposes a
`uwifi` generic-netlink family; this component resolves the family, queues
outgoing MPDUs from the bridge, injects received MPDUs, and maps the
`uwifi_stack_ops` contract onto those messages.

- Kernel side: `../../kernel/freebsd/if_uwifi/` (loadable module)
- License: BSD-3-Clause
- No LinuxKPI, no TAP device, no userspace wireless stack.
- Header: `include/uwifi_genl.h` (message and attribute definitions, versioned).

Status: implemented; the userspace side is the product path for the
RTL8821CU userspace HAL.  The bridge and radio gates in `docs/GATES.md` are
its acceptance criteria.
