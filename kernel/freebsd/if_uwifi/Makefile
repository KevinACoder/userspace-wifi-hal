# SPDX-License-Identifier: BSD-3-Clause
#
# Out-of-tree build of the if_uwifi net80211 bridge as a kernel module.
#
# The module source is first-party BSD-3-Clause and lives in this repository;
# it is built with the pinned FreeBSD source/config through sys/conf's
# LOCAL_MODULES mechanism:
#
#   MFS_MODULES=if_uwifi
#   MFS_MODULES_DIR=<repo>/userspace-wifi-hal/kernel/freebsd
#
# and staged into /boot/modules.  It must be built from the same FreeBSD
# source pin and kernel configuration as the kernel it loads into; see
# README.md.

KMOD=	if_uwifi
SRCS=	if_uwifi.c
CFLAGS+=	-I${.CURDIR}/../../../include

.include <bsd.kmod.mk>
