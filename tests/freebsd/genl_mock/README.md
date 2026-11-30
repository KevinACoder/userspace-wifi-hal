# FreeBSD generic-netlink receiver fixture

A hardware-independent receiver for the `if_uwifi` bridge.  It resolves the
`uwifi` generic-netlink family, joins the `events` group, acknowledges TX
events with `TX_DONE`, closes the software scan on `SCAN_END`, and injects a
fixed beacon on one channel so a station vap can reach the authentication
state.  It never touches the USB HAL: the tests exercise the kernel net80211
driver, the netlink tunnel and the userspace receive path without a radio.

Build (FreeBSD aarch64 cross build, same sysroot as the daemon):

```sh
make -C ../../.. mock-freebsd
```

Two binaries are produced:

- `uwifi-genl-mock-fixed` — the current netlink client (every message of a
  recv batch is parsed);
- `uwifi-genl-mock-legacy` — the same main loop and the same product client,
  linked with `legacy_recv.c`, which keeps the old one-message-per-recv
  parser behind `-DUWIFI_GENL_TEST_LEGACY_RECV`.  The two binaries differ only
  in the receive parser, so an A/B run on the board isolates that change; the
  product client has no test branch.

This is a test fixture, not a product target.  It is built only on request
(`make mock-freebsd`) and is not part of `make all`, `make hal` or
`make freebsd-aarch64`.
