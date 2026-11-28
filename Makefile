# SPDX-License-Identifier: BSD-3-Clause
#
# userspace-wifi-hal top-level build.
#
#   make host              host contract tests (no hardware)
#   make bsd-only          host tests + licence and public-language gates
#   make check-license     licence firewall (GPL only in adapters/linux)
#   make check-public-language  internal-code / private-path gate
#   make linux-aarch64     HAL + POSIX port for Linux aarch64 (needs sources)
#   make linux-hwsim       Linux development build including the hwsim adapter
#   make freebsd-aarch64   static FreeBSD build (no hwsim, no GPL)
#
# Build outputs go to build/ and are not committed.

CC		?= cc
CFLAGS		?= -std=c11 -O2 -g -Wall -Wextra -Werror
CPPFLAGS	?= -Icomponents/uwifi-port/include
HOST_DIR	:= build/host
STACK_OPS_TEST	:= $(HOST_DIR)/test_stack_ops

.PHONY: all host bsd-only check-license check-public-language clean \
	linux-aarch64 linux-hwsim freebsd-aarch64

all: host

host: $(STACK_OPS_TEST)
	@echo "== stack_ops contract vectors =="
	@$(STACK_OPS_TEST)

$(STACK_OPS_TEST): tests/host/stack_ops/test_stack_ops.c \
		components/uwifi-port/include/uwifi/types.h \
		components/uwifi-port/include/uwifi/stack.h
	@mkdir -p $(HOST_DIR)
	$(CC) $(CPPFLAGS) $(CFLAGS) -o $@ $<

bsd-only: host check-license check-public-language

check-license:
	@sh tools/check-license.sh

check-public-language:
	@python3 tools/check-public-language.py

clean:
	rm -rf build

linux-aarch64:
	@echo "HAL sources are imported in the next phase; see docs/ARCHITECTURE.md" >&2
	@exit 1

linux-hwsim:
	@echo "HAL sources are imported in the next phase; see docs/ARCHITECTURE.md" >&2
	@exit 1

freebsd-aarch64:
	@echo "FreeBSD adapter lands after the Linux radio gate; see docs/ARCHITECTURE.md" >&2
	@exit 1
