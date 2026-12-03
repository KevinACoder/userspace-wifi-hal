# SPDX-License-Identifier: BSD-3-Clause
#
# This driver is built in-tree only: OpenBSD has no loadable kernel modules.
# This Makefile is only a convenience check for the mirrored sources; it does
# not build anything.  The real build is `config GENERIC.MP && make` in an
# openbsd-src tree (see ../README.md).
#
# OBSD_SRC overrides the default ../openbsd-src tree.

check:
	@OBSD_SRC="$(OBSD_SRC)" sh ../../../tools/check-openbsd-kernel-sync.sh

.PHONY: check
