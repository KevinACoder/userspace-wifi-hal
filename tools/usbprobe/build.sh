#!/bin/sh
# SPDX-License-Identifier: BSD-3-Clause
#
# Build the usbprobe diagnostic for the host or for the two board targets.
#
#   ./build.sh host             native build (libusb-1.0 development package)
#   ./build.sh linux-aarch64    static Linux/arm64 build
#   ./build.sh freebsd-aarch64  static FreeBSD/arm64 build (cross clang + sysroot)
#
# Outputs go to <repo>/build/usbprobe/.  The cross builds take the library
# locations from the environment so the command stays reproducible:
#
#   LINUX_CC, LINUX_LIBUSB_PREFIX   cross compiler and static libusb prefix
#   FREEBSD_CC, FREEBSD_TARGET,
#   FREEBSD_SYSROOT, FREEBSD_LLVM   cross compiler, target triple, sysroot
set -eu

HERE=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
ROOT=$(CDPATH= cd -- "$HERE/../.." && pwd)
OUT=${OUT:-"$ROOT/build/usbprobe"}
SRC="$HERE/usbprobe.c"
mkdir -p "$OUT"

case "${1:-host}" in
host)
	cc -O2 -g -Wall -Wextra -o "$OUT/usbprobe.host" "$SRC" \
	    $(pkg-config --cflags --libs libusb-1.0) -pthread
	BIN="$OUT/usbprobe.host"
	;;
linux-aarch64)
	CC=${LINUX_CC:-aarch64-linux-gnu-gcc}
	PREFIX=${LINUX_LIBUSB_PREFIX:-/tmp/libusb-aarch64}
	[ -f "$PREFIX/lib/libusb-1.0.a" ] || {
		echo "build.sh: static libusb not at $PREFIX/lib/libusb-1.0.a" >&2
		echo "build.sh: set LINUX_LIBUSB_PREFIX to a cross-built libusb prefix" >&2
		exit 2
	}
	$CC -O2 -g -Wall -Wextra -static -I"$PREFIX/include/libusb-1.0" \
	    -o "$OUT/usbprobe.linux" "$SRC" -L"$PREFIX/lib" -lusb-1.0 \
	    -lpthread -lrt
	BIN="$OUT/usbprobe.linux"
	;;
freebsd-aarch64)
	CC=${FREEBSD_CC:-/usr/lib/llvm-20/bin/clang}
	TARGET=${FREEBSD_TARGET:---target=aarch64-unknown-freebsd16.0}
	SYSROOT=${FREEBSD_SYSROOT:-"$ROOT/../freeipc-bsd/work/freebsd-aarch64/install"}
	LLVM=${FREEBSD_LLVM:-/usr/lib/llvm-20/bin}
	[ -f "$SYSROOT/usr/lib/libusb.a" ] || {
		echo "build.sh: no FreeBSD sysroot libusb at $SYSROOT" >&2
		echo "build.sh: set FREEBSD_SYSROOT" >&2
		exit 2
	}
	$CC "$TARGET" --sysroot="$SYSROOT" -O2 -g -Wall -Wextra -static \
	    -fuse-ld=lld -B"$LLVM" -o "$OUT/usbprobe.fbsd" "$SRC" \
	    -L"$SYSROOT/usr/lib" -lusb -lpthread -lrt
	BIN="$OUT/usbprobe.fbsd"
	;;
*)
	echo "usage: $0 host|linux-aarch64|freebsd-aarch64" >&2
	exit 2
	;;
esac

sha256sum "$BIN"
