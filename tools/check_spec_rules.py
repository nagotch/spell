#!/usr/bin/env python3
"""Verify that every rule ID declared in docs/reference.html is covered by at least one test."""
import pathlib
import re
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent
REF = ROOT / "docs" / "reference.html"
TEST_DIRS = [ROOT / "tests" / "cases", ROOT / "tests" / "tools"]

DECL_RE = re.compile(r'data-rule="(R-[A-Z0-9-]+)"')
TEST_RE = re.compile(r'\brule:\s*(R-[A-Z0-9-]+)\b')

declared = []
seen = set()
dups = []
for m in DECL_RE.finditer(REF.read_text(encoding="utf-8")):
    rid = m.group(1)
    if rid in seen:
        dups.append(rid)
    seen.add(rid)
    declared.append(rid)

if dups:
    print("FAIL: duplicate rule IDs in docs/reference.html:", ", ".join(dups))
    sys.exit(1)

covered = set()
unknown = []
for d in TEST_DIRS:
    for path in sorted(d.rglob("*")):
        if not path.is_file() or path.suffix not in (".test", ".py", ".sp"):
            continue
        text = path.read_text(encoding="utf-8", errors="replace")
        for m in TEST_RE.finditer(text):
            rid = m.group(1)
            covered.add(rid)
            if rid not in seen:
                unknown.append(f"{path.relative_to(ROOT)}:{rid}")

missing = [rid for rid in declared if rid not in covered]

if unknown:
    print("FAIL: tests reference unknown rule IDs:", ", ".join(unknown))
    sys.exit(1)

if missing:
    print("FAIL: uncovered rule IDs in docs/reference.html:", ", ".join(missing))
    sys.exit(1)

print(f"OK: {len(declared)} / {len(declared)} spec rules covered by tests.")
