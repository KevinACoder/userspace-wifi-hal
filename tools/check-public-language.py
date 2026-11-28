#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-3-Clause
"""Public-language gate for userspace-wifi-hal.

The public tree must read as a product repository: no internal stage or
milestone codes, no private workspace paths, no lab addresses or credentials,
no internal process vocabulary.  Hardware names are allowed; a small
line-level allowlist covers genuine collisions (GPIO pin names and similar).

Exit codes: 0 clean, 1 findings, 2 usage.
"""
from __future__ import annotations

import re
import sys
from pathlib import Path

HERE = Path(__file__).resolve()
REPO = HERE.parents[1]

SKIP_DIRS = {"build", "work", ".git", "__pycache__", ".pytest_cache"}

# Imported upstream code is not part of the public prose review; its SPDX and
# provenance are checked by tools/check-license.sh and PROVENANCE.md.
IMPORTED_DIRS = (
    REPO / "components/uwifi-hal/drivers",
    REPO / "components/uwifi-hal/linuxkpi",
)
SKIP_SUFFIXES = {
    ".o", ".a", ".so", ".d", ".bin", ".img", ".mfs", ".dtb", ".ufs",
    ".png", ".jpg", ".jpeg", ".webp", ".pdf", ".gz", ".xz", ".zst",
}
TEXT_SUFFIXES = {
    "", ".c", ".h", ".md", ".txt", ".conf", ".sh", ".py", ".json",
    ".mk", ".cfg", ".yml", ".yaml", ".in",
}

# Internal stage/milestone codes (A0, B1, G2, L1, ...).  The lookarounds keep
# hex constants and hardware names such as GPIO3_A0 out of the scan.
CODE_RE = re.compile(
    r"(?<![A-Za-z0-9])(?:A|B|G|H|I|L|M|P|R|S|T|W)[0-9](?![A-Za-z0-9])"
    r"|(?<![A-Za-z0-9])C[0-6](?![A-Za-z0-9])"
    r"|(?<![a-z0-9])a[01](?![a-z0-9])"
)

PRIVATE_RE = re.compile(
    r"(?:\.\./)?runs/"
    r"|(?:\.\./)?skills/"
    r"|referneces/"
    r"|AGENTS\.md"
    r"|project_(?:linux|user|rea)_wcam"
    r"|openipc-builder|webui-rk3568"
    r"|/home/"
    r"|192\.168\."
    r"|COM[0-9]"
    r"|UStone"
)

PROCESS_RE = re.compile(r"handoff|判词|台账|四件套|预注册|轮次|复盘|本轮|下一轮")

ALLOW_LINE = (
    "GPIO3_A0", "GPIO3_A1", "RK_PA0", "RK_PA1", "gpio3_a0", "gpio3_a1",
    "gpio0_A5", "gpio0_A6", "gpio1_A0", "gpio1_A1",
    "local-mac-address", "ethaddr", "gmac",
)


def wanted(path: Path) -> bool:
    if any(part in SKIP_DIRS for part in path.parts):
        return False
    if any(path.is_relative_to(d) for d in IMPORTED_DIRS):
        return False
    if path == HERE:
        return False
    if path.name == "LICENSE" or path.name == "COPYING":
        return False
    if path.name == "REALTEK-LICENCE.txt":
        return False
    if path.suffix.lower() in SKIP_SUFFIXES:
        return False
    return path.suffix.lower() in TEXT_SUFFIXES or path.name in (
        "VERSION", "Makefile")


def allowed(line: str) -> bool:
    return any(a in line for a in ALLOW_LINE)


def main() -> int:
    findings: list[str] = []
    files = sorted(p for p in REPO.rglob("*") if p.is_file() and wanted(p))
    for path in files:
        try:
            lines = path.read_text(encoding="utf-8", errors="replace").splitlines()
        except OSError as exc:
            findings.append(f"{path.relative_to(REPO)}: unreadable: {exc}")
            continue
        for num, line in enumerate(lines, 1):
            if allowed(line):
                continue
            for label, regex in (("internal-code", CODE_RE),
                                 ("private-path", PRIVATE_RE),
                                 ("process-word", PROCESS_RE)):
                m = regex.search(line)
                if m:
                    rel = path.relative_to(REPO)
                    findings.append(
                        f"{rel}:{num}: {label}: {m.group(0)!r}")

    if findings:
        for f in findings:
            print(f)
        print(f"public-language gate: FAIL ({len(findings)} findings)",
              file=sys.stderr)
        return 1
    print("public-language gate: OK")
    return 0


if __name__ == "__main__":
    sys.exit(main())
