#!/bin/sh
# SPDX-License-Identifier: BSD-3-Clause
#
# The OpenBSD kernel tree carries a copy of include/uwifi_cdev.h.  The two
# copies must stay byte-identical; this script compares them when the kernel
# checkout is available.
#
#   OBSD_SRC=/path/to/openbsd-src tools/check-uwifi-abi.sh
#
set -u
cd "$(dirname "$0")/.."

if [ -z "${OBSD_SRC:-}" ]; then
	echo "check-uwifi-abi: set OBSD_SRC to the OpenBSD source tree" >&2
	exit 2
fi
kernel="$OBSD_SRC/sys/dev/uwifi_cdev.h"
if [ ! -f "$kernel" ]; then
	echo "check-uwifi-abi: $kernel not found" >&2
	exit 2
fi
if cmp -s include/uwifi_cdev.h "$kernel"; then
	echo "check-uwifi-abi: OK ($kernel)"
	exit 0
fi
echo "check-uwifi-abi: kernel and userspace headers differ" >&2
diff -u include/uwifi_cdev.h "$kernel" >&2 || true
exit 1
