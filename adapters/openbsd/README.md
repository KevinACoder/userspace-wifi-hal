# OpenBSD character-device adapter (userspace side)

The frame tunnel for the OpenBSD kernel net80211 bridge.  The kernel side
exposes `/dev/uwifi`; this adapter turns that byte stream into the same events
the FreeBSD generic-netlink bridge consumes, so `uwifi_genl_bridge.c` and
`apps/uwifi-hald/daemon.c` run unchanged.  There is no second bridge: the
transport is replaced, the bridge state machine is shared.

- Kernel side: `/dev/uwifi` (character device, one reader/writer).
- Wire contract: `include/uwifi_cdev.h` (shared with the kernel; 16-byte
  little-endian header, fixed payload, frame bytes after it).
- License: BSD-3-Clause.  No LinuxKPI, no TAP device, no userspace wireless
  stack.

## Files

| File | Role |
|---|---|
| `uwifi_cdev_client.h` | transport API, decoded event/stat structures, exported wire codec and stream-reassembly helpers |
| `uwifi_cdev_client.c` | opens `/dev/uwifi`, reader thread, message reassembly, 256-slot event ring, command encoder, ATTACH handshake |
| `uwifi_cdev_compat.c` | implements the `uwifi_genl_*` symbols the bridge calls, on top of the client; translates character-device events to `enum uwifi_genl_evt` |
| `../../tools/uwifi-cdev-echo.c` | transport self-test: ATTACH plus 1000 ECHO round trips |
| `../../tests/host/cdev_codec/test_cdev_codec.c` | hardware-independent wire-codec contract test |

## Wire messages

Userspace to kernel:

| Command | Payload | Notes |
|---|---|---|
| `UWIFI_CDEV_CMD_ATTACH` | `struct uwifi_cdev_attach` (version, MAC, `max_msg`) | waits up to 5 s for ACK/NAK |
| `UWIFI_CDEV_CMD_DETACH` | none | best effort on shutdown |
| `UWIFI_CDEV_CMD_RX` | `struct uwifi_cdev_rx` (RSSI, frequency, length) + MPDU | receive path |
| `UWIFI_CDEV_CMD_TX_DONE` | `struct uwifi_cdev_tx_done` (cookie, acked, rc) | transmit completion |
| `UWIFI_CDEV_CMD_ECHO` | `struct uwifi_cdev_echo` (seq, length) + data | self-test only |

The initial tunnel protocol has no block-ack command, so the bridge's
`uwifi_genl_ba_start()` is accepted and not written to the device.

Kernel to userspace, and the shape the bridge sees:

| `/dev/uwifi` event | `struct uwifi_genl_event` | Fields |
|---|---|---|
| `UWIFI_CDEV_EVT_TX` | `UWIFI_EVT_TX` | frame/frame_len, cookie, rate, tid; TX flags translated to `UWIFI_TX_F_MGMT` / `UWIFI_TX_F_NOACK` |
| `UWIFI_CDEV_EVT_SCAN_START` | `UWIFI_EVT_SCAN_START` | none |
| `UWIFI_CDEV_EVT_SCAN_CHAN` | `UWIFI_EVT_SCAN_CHAN` | freq, dwell |
| `UWIFI_CDEV_EVT_SCAN_END` | `UWIFI_EVT_SCAN_END` | none |
| `UWIFI_CDEV_EVT_SET_CHANNEL` | `UWIFI_EVT_SET_CHANNEL` | freq |
| `UWIFI_CDEV_EVT_VIF_ADD` | `UWIFI_EVT_VIF_ADD` | vif_type (translated), mac |
| `UWIFI_CDEV_EVT_START` | `UWIFI_EVT_START` | none |
| `UWIFI_CDEV_EVT_STOP` | `UWIFI_EVT_STOP` | none |
| `UWIFI_CDEV_EVT_BSS` | `UWIFI_EVT_BSS` | bssid, state, aid |
| `UWIFI_CDEV_EVT_STA_ADD` | `UWIFI_EVT_STA_ADD` | mac, aid, flags, legacy rate bitmask, HT capabilities/MCS/A-MPDU parameter (wire v2) |
| `UWIFI_CDEV_EVT_STA_REMOVE` | `UWIFI_EVT_STA_REMOVE` | the peer's MAC (wire v2) |
| `UWIFI_CDEV_EVT_ECHO` | `UWIFI_EVT_UNSPEC` | frame/frame_len, cookie = sequence; no bridge consumer, self-test only |
| `UWIFI_CDEV_EVT_ACK` / `NAK` | consumed by ATTACH | version/mac, or error/version; never forwarded |

`BSS.state` is the protocol-level value (`UWIFI_CDEV_STATE_RUN` is the
mac80211-compatible 5), so it passes through unchanged.  The VIF type is the
OpenBSD net80211 opmode on the wire, translated to `enum uwifi_vif_type`:
opmode 1 (station) is identical on both sides, 0/3 (IBSS/AHDEMO) become
`UWIFI_VIF_IBSS`, 6 (hostap) becomes `UWIFI_VIF_HOSTAP`, 8 (monitor) becomes
`UWIFI_VIF_MONITOR`; the mac80211-style values 4 and 5 are accepted as
aliases for hostap and monitor.  A type the adapter does not expose is counted in
`skipped` and dropped; the framing continues.

Version 2 carries the peer's negotiated capabilities (`STA_ADD` /
`STA_REMOVE`): the kernel's net80211 node owns the rate set and the HT
capabilities, and the userspace driver builds its firmware rate-adaptation
table from the event, exactly as it does on the FreeBSD path.  The remaining
FreeBSD generation is not produced by the OpenBSD kernel side (`BA`, `APCFG`,
`AP_STOP`, `BEACON` - no aggregation, no access point); the bridge handles
their absence through its existing `default` case.  The version appears in
both the header and the ATTACH handshake, so a mixed kernel/daemon pair is
refused instead of misread.

## Reassembly and counters

`read(2)` is a byte stream.  The reader thread appends each read to a bounded
reassembly buffer (two maximum-size messages), parses every complete message
and queues it in a 256-slot ring; `uwifi_cdev_recv()` waits on a
`CLOCK_MONOTONIC` condition variable and hands one decoded event to the
caller.  An event's `frame` pointer stays valid until the next receive call.

The bridge's `SIGUSR1` statistics path prints `bridge-stats:` as before; the
compatibility layer adds one line with the transport-specific counters:

```
cdev-stats: attach_ack= attach_nak= short_reads= short_writes=
partial_msgs= ring_drops= encode_err= write_err= tx_done=
```

`partial_msgs` counts reads that ended in the middle of a message (normal
under load); `ring_drops` means the 256-slot ring was full, which is the only
place the transport can lose an event.  The generic fields (`ev_recv`,
`parse_err`, `recv_err`, `skipped`, batches) are copied into the bridge's own
`bridge-stats:` line.

## Build notes

The top-level Makefile owns the source lists:

- `OPENBSD_SRCS` — HAL, `apps/uwifi-hald/main.c`, `daemon.c`, the shared
  `adapters/freebsd/genl/uwifi_genl_bridge.c`, this adapter and the OpenBSD
  CMSIS timer backend.  Built by `make openbsd`.
- `OPENBSD_ECHO_SRCS` — only `uwifi_cdev_client.c` and
  `tools/uwifi-cdev-echo.c`.  The self-test does not link the HAL or libusb.

OpenBSD has no `librt`; the link line is `-lpthread -lm`.  On the board the
native `cc` (clang) and the ports `libusb1` are enough.  With
`-D_POSIX_C_SOURCE=200809L`, include `<sys/endian.h>` for the
`htole16`/`le16toh` family, as the client does.

Host-side checks that need no device and no HAL:

```sh
# syntax check of the transport and the compatibility layer
cc -std=gnu11 -Wall -Wextra -Werror -Iinclude -Iadapters/openbsd \
    -Iadapters/freebsd/genl -Icomponents/uwifi-port/include -fsyntax-only \
    adapters/openbsd/uwifi_cdev_client.c \
    adapters/openbsd/uwifi_cdev_compat.c tools/uwifi-cdev-echo.c

# wire-codec contract test (golden message, round trips, rejection paths,
# split/coalesced stream reassembly)
cc -std=gnu11 -Wall -Wextra -Werror -Iinclude -Iadapters/openbsd \
    -o build/host/test_cdev_codec tests/host/cdev_codec/test_cdev_codec.c \
    adapters/openbsd/uwifi_cdev_client.c -lpthread
./build/host/test_cdev_codec
```

## Single-open ordering

`/dev/uwifi` is single-open and is normally owned by the daemon.  The echo
self-test and the daemon must never run at the same time:

1. Stop the daemon and wait for it to exit.
2. Run `./build/openbsd/uwifi-cdev-echo` (or pass another device path as the
   first argument).  Success is `ECHO_OK n=1000` and exit status 0.
3. Start the daemon again.

If the daemon still holds the device, `uwifi_cdev_open()` fails with the
kernel's open error (typically `EBUSY`) and the tool exits 1.

## Failure behaviour

A `read(2)` error or EOF marks the tunnel dead: `uwifi_cdev_recv()` returns
`-EIO` from then on and there is no transparent reconnect.  The compatibility
layer terminates the daemon with a nonzero status so a service manager can
restart it cleanly; a half-dead tunnel never keeps running silently.
`uwifi_cdev_close()` marks the stop flag, cancels the reader (it blocks in
`read(2)`, a cancellation point), joins it and only then closes the file
descriptor, so shutdown cannot hang on a device that stopped delivering
bytes.

## Known limitations

- One tunnel per process; ATTACH is not retried automatically.
- Block-ack start is a local no-op; A-MPDU, AP configuration and beacon
  templates are outside the initial protocol.
- Monitor mode depends on the kernel side sending the monitor opmode; the
  bridge code path itself is unchanged from the FreeBSD adapter.