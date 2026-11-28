#!/bin/sh
# SPDX-License-Identifier: BSD-3-Clause
#
# Licence firewall.
#
# Rules:
#   - every C/header/shell/python/Makefile source has an SPDX line;
#   - GPL-2.0 is allowed only under adapters/linux/ (development-only);
#   - a dual GPL/BSD line is accepted because the project uses the BSD option;
#   - AGPL and LGPL are always rejected;
#   - the GPL-2.0 text in adapters/linux/ is not source and is skipped.
#
# Exit: 0 clean, 1 findings.
set -eu

ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
fail=0

is_source() {
	case "$1" in
	*.c|*.h|*.cc|*.cpp|*.hpp|*.sh|*.py|*/Makefile|Makefile) return 0 ;;
	*) return 1 ;;
	esac
}

is_dev_gpl_dir() {
	case "$1" in
	"$ROOT"/adapters/linux/*) return 0 ;;
	*) return 1 ;;
	esac
}

check_file() {
	file=$1
	rel=${file#"$ROOT"/}

	spdx=$(grep -m1 'SPDX-License-Identifier:' "$file" 2>/dev/null || true)
	if [ -z "$spdx" ]; then
		printf 'license: missing SPDX: %s\n' "$rel" >&2
		fail=1
		return
	fi

	case "$spdx" in
	*AGPL*|*LGPL*)
		printf 'license: AGPL/LGPL is not allowed: %s (%s)\n' "$rel" "$spdx" >&2
		fail=1
		return
		;;
	esac

	case "$spdx" in
	*GPL*)
		if is_dev_gpl_dir "$file"; then
			return
		fi
		case "$spdx" in
		*BSD-3-Clause*)
			# Dual-licensed import; the project uses the BSD option.
			;;
		*)
			printf 'license: GPL outside adapters/linux: %s (%s)\n' \
			    "$rel" "$spdx" >&2
			fail=1
			;;
		esac
		;;
	esac
}

find "$ROOT" -type f \
	! -path "$ROOT/.git/*" \
	! -path "$ROOT/build/*" \
	! -path "$ROOT/work/*" \
	! -name 'LICENSE' \
	! -name 'COPYING' \
	! -name 'REALTEK-LICENCE.txt' \
	| while IFS= read -r f; do
		if is_source "$f"; then
			printf '%s\n' "$f"
		fi
	done > "$ROOT/.license-files.tmp"

while IFS= read -r f; do
	check_file "$f"
done < "$ROOT/.license-files.tmp"

rm -f "$ROOT/.license-files.tmp"

if [ "$fail" -ne 0 ]; then
	printf 'license gate: FAIL\n' >&2
	exit 1
fi
printf 'license gate: OK\n'
