#!/usr/bin/env python3
"""Check consistency between compiler boundaries, std modules, and docs."""

import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
SRC = ROOT / "src"
DOCS = ROOT / "docs"

SUGAR_NODES = [
    "ND_EXIT_SUGAR",
    "ND_YN_SUGAR",
    "ND_PRINT_SUGAR",
    "ND_POSLIT",
    "ND_RANGE_SUGAR",
    "ND_SIGN_SUGAR",
    "ND_STRLIT",
]

REMOVED_HACKS = [
    "__spell_io_ok",
    "__spell_io_status",
    "__debug_read_",
]


def main() -> int:
    errors: list[str] = []

    # 1. Verify no removed implicit-state / name-swap hacks remain in src/
    for path in sorted(SRC.rglob("*")):
        if not path.is_file() or path.suffix not in {".c", ".h", ".sp"}:
            continue
        text = path.read_text(encoding="utf-8")
        for token in REMOVED_HACKS:
            if token in text:
                errors.append(f"removed hack {token!r} found in {path.relative_to(ROOT)}")

    # 2. Verify no sugar AST nodes leak past desugar.c into typecheck/codegen/complexity
    post_desugar = (
        sorted((SRC / "typecheck").glob("*.c"))
        + sorted((SRC / "codegen").glob("*.c"))
        + [SRC / "complexity.c"]
    )
    for path in post_desugar:
        text = path.read_text(encoding="utf-8")
        for node in SUGAR_NODES:
            if re.search(rf"\b{node}\b", text):
                errors.append(f"sugar node {node} leaked into {path.relative_to(ROOT)}")

    # 3. Verify every std.* import in src/prelude.sp points to an existing src/std/*.sp
    prelude = (SRC / "prelude.sp").read_text(encoding="utf-8")
    for m in re.finditer(r"^from std\.(\w+) import \*$", prelude, re.MULTILINE):
        mod_path = SRC / "std" / f"{m.group(1)}.sp"
        if not mod_path.is_file():
            errors.append(f"missing std module referenced by prelude.sp: {mod_path.relative_to(ROOT)}")

    # 4. Verify docs/reference.html does not claim abolished arrow fallback or >= restriction
    ref = (DOCS / "reference.html").read_text(encoding="utf-8")
    if "左結合の意味に化ける既知の制限がある" in ref:
        errors.append("docs/reference.html still documents resolved >= restriction")
    if "int 同士の矢印は比較" in ref:
        errors.append("docs/reference.html still documents removed int arrow comparison fallback")

    if errors:
        for err in errors:
            print(f"ERROR: {err}", file=sys.stderr)
        return 1
    print("docs & boundary sync check passed.")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
