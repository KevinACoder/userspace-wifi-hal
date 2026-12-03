#!/bin/sh
# SPDX-License-Identifier: BSD-3-Clause
#
# Check that the OpenBSD kernel sources mirrored in this repository match the
# project openbsd-src tree and that the tree integration is present.
#
#   OBSD_SRC=/path/to/openbsd-src tools/check-openbsd-kernel-sync.sh
#
# The default is ../openbsd-src relative to the repository root.
set -u
cd "$(dirname "$0")/.."

if [ -z "${OBSD_SRC:-}" ]; then
	OBSD_SRC=../openbsd-src
fi
if [ ! -d "$OBSD_SRC/sys/dev" ]; then
	echo "check-openbsd-kernel-sync: OBSD_SRC=$OBSD_SRC is not a tree" >&2
	exit 2
fi
case "$OBSD_SRC" in
/*) ;;
*) OBSD_SRC="$(cd "$OBSD_SRC" && pwd)" ;;
esac

status=0
check_file() {
	if cmp -s "$1" "$2"; then
		echo "ok: $1 == $2"
	else
		echo "DIFF: $1 != $2" >&2
		diff -u "$1" "$2" >&2 || true
		status=1
	fi
}

check_file kernel/openbsd/uwifi/uwifi.c "$OBSD_SRC/sys/dev/uwifi.c"
check_file kernel/openbsd/uwifi/uwifi_cdev.h "$OBSD_SRC/sys/dev/uwifi_cdev.h"
check_file include/uwifi_cdev.h "$OBSD_SRC/sys/dev/uwifi_cdev.h"

grep -q '^pseudo-device[[:space:]]*uwifi' "$OBSD_SRC/sys/arch/arm64/conf/GENERIC" \
	|| { echo "MISSING: arm64 GENERIC pseudo-device uwifi" >&2; status=1; }
grep -q '^file dev/uwifi.c' "$OBSD_SRC/sys/conf/files" \
	|| { echo "MISSING: sys/conf/files dev/uwifi.c" >&2; status=1; }
grep -q 'cdev_uwifi_init' "$OBSD_SRC/sys/arch/arm64/arm64/conf.c" \
	|| { echo "MISSING: cdev_uwifi_init in arm64 conf.c" >&2; status=1; }
grep -q 'cdev_uwifi_init' "$OBSD_SRC/sys/arch/arm64/include/conf.h" \
	|| { echo "MISSING: cdev_uwifi_init in arm64 conf.h" >&2; status=1; }
grep -q 'uwifi' "$OBSD_SRC/etc/MAKEDEV.common" \
	|| { echo "MISSING: MAKEDEV.common uwifi item" >&2; status=1; }

if [ "$status" -eq 0 ]; then
	echo "openbsd-kernel-sync: OK ($OBSD_SRC)"
fi
exit "$status"
