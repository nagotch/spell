#!/usr/bin/env python3
"""Check that the compiler does not hardcode prelude class names via string comparisons.

Allowed exceptions:
  - src/parse/ (tokenizing/parsing built-in syntax before classes exist)
  - error/diagnostic display strings
  - Pos2/Pos3 type aliases (resolved via alias names in desugar.c/loops.c)
"""
import pathlib
import re
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent
SRC = ROOT / "src"

FORBIDDEN = [
    re.compile(r'memcmp\([^)]*,\s*"(Dict|Set|Deque|Heap|Range|DSU|SegTree|LazySegTree|SegTreeBeats)"\s*,'),
    re.compile(r'class_named\([^)]*,\s*"(Dict|Set|Deque|Heap|Range|DSU|SegTree|LazySegTree|SegTreeBeats|str|int|bool|array)"\s*\)'),
    re.compile(r'name_is\([^)]*,\s*"(Dict|Set|Deque|Heap|Range|DSU|SegTree|LazySegTree|SegTreeBeats)"\s*\)'),
    re.compile(r'find_class\(\s*"(Dict|Set|Deque|Heap|Range|DSU|SegTree|LazySegTree|SegTreeBeats)"\s*,'),
]

hits = []
for path in sorted(SRC.rglob("*.[ch]")):
    rel = path.relative_to(ROOT).as_posix()
    for lineno, line in enumerate(path.read_text(encoding="utf-8").splitlines(), 1):
        stripped = line.strip()
        if stripped.startswith("//") or stripped.startswith("/*") or stripped.startswith("*"):
            continue
        for pat in FORBIDDEN:
            if pat.search(line):
                hits.append(f"{rel}:{lineno}: {stripped}")

if hits:
    print("FAIL: hardcoded prelude class name check found:")
    for h in hits:
        print(" ", h)
    sys.exit(1)

print("OK: no hardcoded prelude class name checks found.")
