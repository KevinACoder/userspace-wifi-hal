# OpenBSD kernel side — `uwifi(4)` and the `/dev/uwifi` tunnel

OpenBSD already owns net80211, the in-kernel WPA2 state machine and software
crypto, and it has no loadable kernel modules and no `tap(4)`.  The OpenBSD
transport therefore needs a small in-tree pseudo-device, unlike the FreeBSD
loadable module in `kernel/freebsd/if_uwifi/`:

- `sys/dev/uwifi.c` — fixed `uwifi0` net80211 bridge (`uwifiattach()`), the
  `/dev/uwifi` character device and the frame/event tunnel;
- `sys/dev/uwifi_cdev.h` — byte-identical copy of `include/uwifi_cdev.h`
  (wire contract v1);
- `config.patch` — the tree integration edits (GENERIC, `sys/conf/files`,
  arm64 `conf.c`/`conf.h`, cdev major 101, MAKEDEV);
- `uwifi/` — mirror of the two source files, kept byte-identical to the
  OpenBSD tree so this repository is a complete, reviewable copy.

The canonical tree is `openbsd-src` (project repository), commit
`3f98bea1e` on `master`.  It is *not* an out-of-tree module: OpenBSD has no
`kld`/module loader, so the driver is statically built into `GENERIC.MP`.
The board's `/usr/src/sys` and `/root/userspace-wifi-hal` are build copies
only; every change must land in `openbsd-src` and `userspace-wifi-hal`.

## What the kernel does

- Attaches one `uwifi0` at boot (`pseudo-device uwifi` in arm64 GENERIC) and
  one cdev `/dev/uwifi`, major 101.
- TX: net80211 calls `if_start`; management frames come from `ic_mgtq` first,
  data frames are encapsulated and encrypted in software (`ieee80211_encrypt`)
  when `FC1_PROTECTED`, then copied into one 4096-byte tunnel slot.
- RX: the daemon writes a whole MPDU; a non-MPSAFE taskq calls
  `ieee80211_find_rxnode()` + `ieee80211_inputm()` + `if_input()`.
- State: the net80211 state machine is mirrored to userspace as scan/channel/
  BSS/START/STOP events; the userspace side only drives the physical radio.
- The wire contract is in `include/uwifi_cdev.h`; the daemon side lives in
  `adapters/openbsd/`.

## Build into an OpenBSD tree

The kernel must be built from the same OpenBSD tree revision it will run on.
From an `openbsd-src` checkout at `master` (or later, after rebasing the
driver):

```sh
# 1. copy the two new files
cp userspace-wifi-hal/kernel/openbsd/uwifi/uwifi.c \
   openbsd-src/sys/dev/uwifi.c
cp userspace-wifi-hal/kernel/openbsd/uwifi/uwifi_cdev.h \
   openbsd-src/sys/dev/uwifi_cdev.h

# 2. apply the tree integration (skip hunks already applied)
git -C openbsd-src apply userspace-wifi-hal/kernel/openbsd/config.patch

# 3. on the board (or a native OpenBSD build host)
cd /usr/src/sys/arch/arm64/conf
/usr/sbin/config GENERIC.MP
cd ../compile/GENERIC.MP
make -j4
```

The board's `/usr/src/sys` must be synchronised from `openbsd-src` before the
build; a full first build is about 51 minutes on the RK3568, incremental
driver/config builds are about 1–2 minutes.  `-Werror` is on; the driver is
clean under the board's clang.

Install a built kernel by copying it to `/bsd` **and running `sync; sync`
before powering off** (otherwise the board can boot a half-written image):

```sh
cp /usr/obj/sys/arch/arm64/compile/GENERIC.MP/bsd /bsd
sync; sync
shutdown -p now
```

## Boot and device node

`boot-openbsd.sh` stops at the loader `boot>` prompt for this tree; enter
`boot sd8a:/bsd`.  `/dev` is an MFS, so recreate the node after every boot:

```sh
mknod /dev/uwifi c 101 0
chmod 600 /dev/uwifi
chown root:wheel /dev/uwifi
```

The kernel logs `uwifi0: userspace 802.11 bridge, /dev/uwifi` at boot.

## Verification

The OpenBSD round's evidence and runbook are in
`runs/20261203-openbsd-wifi-hal/` (private workspace).  O0/O1, the cdev ECHO
tunnel, WPA2 association, DHCP and ping 20/20 passed 2/2 cold boots; see that
round's `README.md` and `ADR-013` for the exact gates and deviations.

`make check` (or `tools/check-openbsd-kernel-sync.sh` from the repository
root) compares `uwifi/` against an `openbsd-src` checkout and checks the
integration lines.  Run it before committing or handing the tree to the
board.
