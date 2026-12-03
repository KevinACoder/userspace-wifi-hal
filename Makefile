# SPDX-License-Identifier: BSD-3-Clause
#
# userspace-wifi-hal top-level build.
#
#   make host              host contract tests (no hardware)
#   make hal               HAL + self-test daemon for the host (libusb)
#   make bsd-only          host tests + licence and public-language gates
#   make check-license     licence firewall (GPL only in adapters/linux)
#   make check-public-language  internal-code / private-path gate
#   make linux-aarch64     HAL for Linux aarch64 (needs a cross libusb)
#   make linux-hwsim       Linux development build including the hwsim adapter
#   make freebsd-aarch64   static FreeBSD build (no hwsim, no GPL)
#
# Build outputs go to build/ and are not committed.

CC		?= cc
CROSS_COMPILE	?=
CFLAGS		?= -std=c11 -O2 -g -Wall -Wextra -Werror
CPPFLAGS	?= -Icomponents/uwifi-port/include

HOST_DIR	:= build/host
BUILD_DIR	:= build
HAL_DIR		:= $(BUILD_DIR)/hal
STACK_OPS_TEST	:= $(HOST_DIR)/test_stack_ops
CHIP_REGISTRY_TEST := $(HOST_DIR)/test_chip_registry
TIMER_TEST	:= $(HOST_DIR)/test_cmsis_timer
CDEV_CODEC_TEST := $(HOST_DIR)/test_cdev_codec
HAL_BIN		:= $(HAL_DIR)/uwifi-hald
HWSIM_BIN	:= $(BUILD_DIR)/hwsim/uwifi-hwsim

# FreeBSD/arm64 static build (the product path).  The sysroot is the lab's
# installed FreeBSD base; clang/lld are host tools that cross to the target.
FREEBSD_SYSROOT	?= ../freeipc-bsd/work/freebsd-aarch64/install
FREEBSD_LLVM	?= /usr/lib/llvm-20/bin
FREEBSD_TARGET	?= --target=aarch64-unknown-freebsd16.0
FREEBSD_CC	?= $(FREEBSD_LLVM)/clang
FREEBSD_DIR	:= $(BUILD_DIR)/freebsd
FREEBSD_BIN	:= $(FREEBSD_DIR)/uwifi-hald
FREEBSD_SHIM	:= adapters/freebsd/include-shim

LK		:= components/uwifi-hal/linuxkpi
PORT		:= components/uwifi-hal/port/posix
RTW		:= components/uwifi-hal/drivers/rtw88
APPDIR		:= apps/uwifi-hald
HWSIM_DIR	:= adapters/linux/hwsim

USB_CFLAGS	:= $(shell pkg-config --cflags libusb-1.0 2>/dev/null)
USB_LIBS	:= $(shell pkg-config --libs libusb-1.0 2>/dev/null || echo -lusb-1.0)

HAL_CPPFLAGS	:= -I$(LK) -I$(LK)/include -I$(LK)/usb -I$(LK)/skbuff \
		   -I$(PORT)/include -I$(RTW) -I$(APPDIR) $(USB_CFLAGS)
HAL_CFLAGS	:= -std=gnu11 -O2 -g -include errno.h -include stdlib.h \
		   -DLKPI_ABS_PLATFORM_PROVIDED -D_POSIX_C_SOURCE=200809L \
		   -DCONFIG_RTW88_8821C -DCONFIG_RTW88_8822B \
		   -DCONFIG_RTW88_USB -DCONFIG_RTW88_CORE \
		   -DCONFIG_LKPI_SKB_POOL_NUM=256 \
		   -DCONFIG_LKPI_SKB_DATA_POOL_NUM=128 \
		   -DCONFIG_LKPI_SKB_HEAP_HDR_MAX=128 \
		   -DCONFIG_LKPI_SKB_TOMB_MAX=128
HAL_LIBS	:= $(USB_LIBS) -lpthread -lrt -lm

# Imported LinuxKPI core (the RTOS/CherryUSB backend is not built).
LK_SRCS := \
	$(LK)/linuxkpi_core.c \
	$(LK)/linuxkpi_osdep.c \
	$(LK)/linuxkpi_compat.c \
	$(LK)/linuxkpi_80211.c \
	$(LK)/linuxkpi_80211_helpers.c \
	$(LK)/linuxkpi_cfg80211.c \
	$(LK)/linuxkpi_netdev.c \
	$(LK)/linuxkpi_txq.c \
	$(LK)/lkpi_txlat.c \
	$(LK)/linuxkpi_wiphy_work.c \
	$(LK)/linuxkpi_platform_target.c \
	$(LK)/fw_registry.c \
	$(LK)/skbuff/skbuff_pool.c \
	$(LK)/usb/linuxkpi_usb.c

PORT_SRCS := \
	$(PORT)/cmsis2.c \
	$(PORT)/random.c \
	$(PORT)/usb_libusb.c \
	$(PORT)/uwifi_chip.c

# The two USB chip back ends this port builds (8821C/8821CU and 8822B/8822BU).
# The other imported chip back ends stay unbuilt; the core files they need are
# linked only through the registry entries in port/posix/uwifi_chip.c.
RTW_SRCS := \
	$(RTW)/main.c \
	$(RTW)/mac80211.c \
	$(RTW)/util.c \
	$(RTW)/debug.c \
	$(RTW)/tx.c \
	$(RTW)/rx.c \
	$(RTW)/mac.c \
	$(RTW)/phy.c \
	$(RTW)/coex.c \
	$(RTW)/efuse.c \
	$(RTW)/fw.c \
	$(RTW)/ps.c \
	$(RTW)/sec.c \
	$(RTW)/bf.c \
	$(RTW)/sar.c \
	$(RTW)/regd.c \
	$(RTW)/usb.c \
	$(RTW)/rtw8821c.c \
	$(RTW)/rtw8821c_table.c \
	$(RTW)/rtw8821cu.c \
	$(RTW)/rtw8822b.c \
	$(RTW)/rtw8822b_table.c \
	$(RTW)/rtw8822bu.c

HAL_CORE_SRCS := $(LK_SRCS) $(PORT_SRCS) $(RTW_SRCS)
HAL_SRCS := $(HAL_CORE_SRCS) $(APPDIR)/main.c
HAL_OBJS := $(patsubst %.c,$(HAL_DIR)/%.o,$(HAL_SRCS))

# Development-only GPL radio bridge: the merged BSD HAL + this adapter.  It is
# built only by `make linux-hwsim` and never by a product target.
HWSIM_SRCS := $(HAL_CORE_SRCS) \
	$(HWSIM_DIR)/main.c \
	$(HWSIM_DIR)/medium.c \
	$(HWSIM_DIR)/genl.c
HWSIM_OBJS := $(patsubst %.c,$(HAL_DIR)/%.o,$(HWSIM_SRCS))

FREEBSD_SRCS := $(HAL_CORE_SRCS) $(APPDIR)/main.c $(APPDIR)/daemon.c \
	adapters/freebsd/genl/uwifi_genl_client.c \
	adapters/freebsd/genl/uwifi_genl_bridge.c
FREEBSD_OBJS := $(patsubst %.c,$(FREEBSD_DIR)/%.o,$(FREEBSD_SRCS))
FREEBSD_CPPFLAGS := -I$(FREEBSD_SHIM) -Iinclude -Iadapters/freebsd/genl $(HAL_CPPFLAGS)
FREEBSD_CFLAGS := $(HAL_CFLAGS) $(FREEBSD_TARGET) --sysroot=$(FREEBSD_SYSROOT) \
		  -fuse-ld=lld -B$(FREEBSD_LLVM) -static -pthread \
		  -include stdlib.h -include string.h -include stdio.h \
		  -include unistd.h -include time.h
FREEBSD_LIBS := -L$(FREEBSD_SYSROOT)/usr/lib -lusb -lpthread -lrt -lm

# OpenBSD/arm64 native build (the board's clang and the ports libusb).
# There is no librt on OpenBSD; pthread/sem live in libpthread while the
# mutex/condvar core is in libc.
OPENBSD_DIR	:= $(BUILD_DIR)/openbsd
OPENBSD_BIN	:= $(OPENBSD_DIR)/uwifi-hald
OPENBSD_ECHO	:= $(OPENBSD_DIR)/uwifi-cdev-echo
OPENBSD_USB_CFLAGS ?= -I/usr/local/include
OPENBSD_USB_LIBS   ?= -L/usr/local/lib -lusb-1.0
OPENBSD_CPPFLAGS := -Iinclude -Iadapters/freebsd/genl -Iadapters/openbsd \
		    $(HAL_CPPFLAGS) $(OPENBSD_USB_CFLAGS)
OPENBSD_CFLAGS	:= $(HAL_CFLAGS) -D_BSD_SOURCE
OPENBSD_LIBS	:= $(OPENBSD_USB_LIBS) -lpthread -lm
OPENBSD_SRCS	:= $(HAL_CORE_SRCS) $(APPDIR)/main.c $(APPDIR)/daemon.c \
		    adapters/freebsd/genl/uwifi_genl_bridge.c \
		    adapters/openbsd/uwifi_cdev_client.c \
		    adapters/openbsd/uwifi_cdev_compat.c \
		    components/uwifi-hal/port/openbsd/timer_obsd.c
OPENBSD_OBJS	:= $(patsubst %.c,$(OPENBSD_DIR)/%.o,$(OPENBSD_SRCS))
OPENBSD_ECHO_SRCS := adapters/openbsd/uwifi_cdev_client.c tools/uwifi-cdev-echo.c
OPENBSD_ECHO_OBJS := $(patsubst %.c,$(OPENBSD_DIR)/%.o,$(OPENBSD_ECHO_SRCS))
OPENBSD_ECHO_LIBS := -lpthread

# FreeBSD genl mock: hardware-independent receiver for the if_uwifi bridge.
# Both variants link the product client; the legacy variant selects the pre-fix
# one-message-per-recv parser from tests/freebsd/genl_mock/legacy_recv.c via a
# test-only macro.  The product client has no test branch.  This isolates the
# receive-path change for an A/B test on the board without a radio.  Test
# fixture only, never a product target.
MOCK_DIR	:= tests/freebsd/genl_mock
MOCK_FIXED	:= $(FREEBSD_DIR)/genl_mock/uwifi-genl-mock-fixed
MOCK_LEGACY	:= $(FREEBSD_DIR)/genl_mock/uwifi-genl-mock-legacy
MOCK_CPPFLAGS	:= -Iinclude -Iadapters/freebsd/genl -I$(FREEBSD_SHIM)
MOCK_CFLAGS	:= $(HAL_CFLAGS) $(FREEBSD_TARGET) --sysroot=$(FREEBSD_SYSROOT) \
		   -fuse-ld=lld -B$(FREEBSD_LLVM) -static \
		   -include stdlib.h -include string.h -include stdio.h \
		   -include unistd.h -include time.h

.PHONY: all host hal bsd-only check-license check-public-language clean \
	linux-aarch64 linux-hwsim linux-hwsim-aarch64 freebsd-aarch64 \
	openbsd mock-freebsd

all: host

host: $(STACK_OPS_TEST) $(CHIP_REGISTRY_TEST) $(TIMER_TEST) $(CDEV_CODEC_TEST)
	@echo "== stack_ops contract vectors =="
	@$(STACK_OPS_TEST)
	@echo "== chip registry contract test =="
	@$(CHIP_REGISTRY_TEST)
	@echo "== cmsis timer contract test =="
	@$(TIMER_TEST)
	@echo "== cdev wire codec contract test =="
	@$(CDEV_CODEC_TEST)

$(STACK_OPS_TEST): tests/host/stack_ops/test_stack_ops.c \
		components/uwifi-port/include/uwifi/types.h \
		components/uwifi-port/include/uwifi/stack.h
	@mkdir -p $(HOST_DIR)
	$(CC) $(CPPFLAGS) $(CFLAGS) -o $@ $<

# No driver, LinuxKPI or libusb: UWIFI_CHIP_TEST compiles the table and the
# name lookup only, so the registry contract is testable on any host.
$(CHIP_REGISTRY_TEST): tests/host/chip_registry/test_chip_registry.c \
		components/uwifi-hal/port/posix/uwifi_chip.c \
		components/uwifi-hal/port/posix/include/uwifi/chip.h
	@mkdir -p $(HOST_DIR)
	$(CC) $(CPPFLAGS) -DUWIFI_CHIP_TEST \
		-Icomponents/uwifi-hal/port/posix/include $(CFLAGS) \
		-o $@ tests/host/chip_registry/test_chip_registry.c \
		components/uwifi-hal/port/posix/uwifi_chip.c

# The OpenBSD timer backend is plain POSIX, so its contract is testable on
# the development host even though it is only built for OpenBSD.
$(TIMER_TEST): tests/host/cmsis_timer/test_cmsis_timer.c \
		components/uwifi-hal/port/openbsd/timer_obsd.c \
		components/uwifi-hal/port/posix/include/os/cmsis2/cmsis2.h
	@mkdir -p $(HOST_DIR)
	$(CC) -std=gnu11 -O2 -g -Wall -Wextra -Werror \
		-D_POSIX_C_SOURCE=200809L \
		-Icomponents/uwifi-hal/port/posix/include \
		-o $@ tests/host/cmsis_timer/test_cmsis_timer.c \
		components/uwifi-hal/port/openbsd/timer_obsd.c -lpthread

# Hardware independent; -std=gnu11 is required because glibc hides
# <endian.h> htole*/le*toh under the strict -std=c11 of CFLAGS.
$(CDEV_CODEC_TEST): tests/host/cdev_codec/test_cdev_codec.c \
		adapters/openbsd/uwifi_cdev_client.c \
		adapters/openbsd/uwifi_cdev_client.h include/uwifi_cdev.h
	@mkdir -p $(HOST_DIR)
	$(CC) -std=gnu11 -O2 -g -Wall -Wextra -Werror \
		-Iinclude -Iadapters/openbsd -o $@ \
		tests/host/cdev_codec/test_cdev_codec.c \
		adapters/openbsd/uwifi_cdev_client.c -lpthread

hal: $(HAL_BIN)

$(HAL_BIN): $(HAL_OBJS)
	@mkdir -p $(dir $@)
	$(CC) -o $@ $(HAL_OBJS) $(HAL_LIBS)

$(HAL_DIR)/%.o: %.c
	@mkdir -p $(dir $@)
	$(CC) $(HAL_CPPFLAGS) $(HAL_CFLAGS) -c $< -o $@

# The generic-netlink helper talks to the kernel through the system's
# linux/netlink.h; it must not see the LinuxKPI's linux/ shadow headers.
$(HAL_DIR)/$(HWSIM_DIR)/genl.o: $(HWSIM_DIR)/genl.c
	@mkdir -p $(dir $@)
	$(CC) -I$(HWSIM_DIR) $(HAL_CFLAGS) -c $< -o $@

bsd-only: host check-license check-public-language

check-license:
	@sh tools/check-license.sh

check-public-language:
	@python3 tools/check-public-language.py

clean:
	rm -rf build

# Cross targets: the same sources with a cross compiler and a static cross
# libusb supplied by the caller.  Build output goes to build/aarch64/ so the
# host targets in build/ are never mixed with aarch64 objects.
CROSS_CC	?= aarch64-linux-gnu-gcc
CROSS_USB_CFLAGS ?=
CROSS_USB_LIBS	?=
AARCH64_BUILD	:= build/aarch64

linux-aarch64:
	$(MAKE) hal CC='$(CROSS_CC) -static' BUILD_DIR=$(AARCH64_BUILD) \
		USB_CFLAGS='$(CROSS_USB_CFLAGS)' USB_LIBS='$(CROSS_USB_LIBS)'

linux-hwsim-aarch64:
	$(MAKE) linux-hwsim CC='$(CROSS_CC) -static' \
		BUILD_DIR=$(AARCH64_BUILD) \
		USB_CFLAGS='$(CROSS_USB_CFLAGS)' USB_LIBS='$(CROSS_USB_LIBS)'

linux-hwsim: $(HWSIM_BIN)

$(HWSIM_BIN): $(HWSIM_OBJS)
	@mkdir -p $(dir $@)
	$(CC) -o $@ $(HWSIM_OBJS) $(HAL_LIBS)

freebsd-aarch64: $(FREEBSD_BIN)

$(FREEBSD_BIN): $(FREEBSD_OBJS)
	@mkdir -p $(dir $@)
	$(FREEBSD_CC) $(FREEBSD_CFLAGS) -o $@ $(FREEBSD_OBJS) $(FREEBSD_LIBS)

$(FREEBSD_DIR)/%.o: %.c
	@mkdir -p $(dir $@)
	$(FREEBSD_CC) $(FREEBSD_CPPFLAGS) $(FREEBSD_CFLAGS) -c $< -o $@

openbsd: $(OPENBSD_BIN) $(OPENBSD_ECHO)

$(OPENBSD_BIN): $(OPENBSD_OBJS)
	@mkdir -p $(dir $@)
	$(CC) -o $@ $(OPENBSD_OBJS) $(OPENBSD_LIBS)

$(OPENBSD_ECHO): $(OPENBSD_ECHO_OBJS)
	@mkdir -p $(dir $@)
	$(CC) -o $@ $(OPENBSD_ECHO_OBJS) $(OPENBSD_ECHO_LIBS)

$(OPENBSD_DIR)/%.o: %.c
	@mkdir -p $(dir $@)
	$(CC) $(OPENBSD_CPPFLAGS) $(OPENBSD_CFLAGS) -c $< -o $@

# --- hardware-independent receive-path A/B fixture ----------------------
mock-freebsd: $(MOCK_FIXED) $(MOCK_LEGACY)

$(FREEBSD_DIR)/genl_mock/main-fixed.o: $(MOCK_DIR)/main.c \
		adapters/freebsd/genl/uwifi_genl_client.h
	@mkdir -p $(dir $@)
	$(FREEBSD_CC) $(MOCK_CPPFLAGS) $(MOCK_CFLAGS) -c $< -o $@

$(FREEBSD_DIR)/genl_mock/main-legacy.o: $(MOCK_DIR)/main.c \
		adapters/freebsd/genl/uwifi_genl_client.h
	@mkdir -p $(dir $@)
	$(FREEBSD_CC) $(MOCK_CPPFLAGS) $(MOCK_CFLAGS) \
		-DUWIFI_GENL_TEST_LEGACY_RECV=1 -c $< -o $@

$(FREEBSD_DIR)/genl_mock/client-fixed.o: adapters/freebsd/genl/uwifi_genl_client.c \
		adapters/freebsd/genl/uwifi_genl_client_internal.h
	@mkdir -p $(dir $@)
	$(FREEBSD_CC) $(MOCK_CPPFLAGS) $(MOCK_CFLAGS) -c $< -o $@

$(FREEBSD_DIR)/genl_mock/legacy_recv.o: $(MOCK_DIR)/legacy_recv.c \
		adapters/freebsd/genl/uwifi_genl_client_internal.h
	@mkdir -p $(dir $@)
	$(FREEBSD_CC) $(MOCK_CPPFLAGS) $(MOCK_CFLAGS) -c $< -o $@

$(MOCK_FIXED): $(FREEBSD_DIR)/genl_mock/main-fixed.o \
		$(FREEBSD_DIR)/genl_mock/client-fixed.o
	@mkdir -p $(dir $@)
	$(FREEBSD_CC) $(MOCK_CFLAGS) -o $@ $^

$(MOCK_LEGACY): $(FREEBSD_DIR)/genl_mock/main-legacy.o \
		$(FREEBSD_DIR)/genl_mock/client-fixed.o \
		$(FREEBSD_DIR)/genl_mock/legacy_recv.o
	@mkdir -p $(dir $@)
	$(FREEBSD_CC) $(MOCK_CFLAGS) -o $@ $^
