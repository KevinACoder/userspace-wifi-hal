/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * FreeBSD base installs the libusb 1.0 API as <libusb.h>, without the
 * upstream <libusb-1.0/> directory.  The POSIX backend includes the upstream
 * path, so this shim resolves it to the target sysroot's header.
 */
#ifndef UWIFI_FREEBSD_LIBUSB_1_0_SHIM_H
#define UWIFI_FREEBSD_LIBUSB_1_0_SHIM_H
#include <libusb.h>
#endif
