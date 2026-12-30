#!/usr/bin/env python3
"""後で代入する名前の先読みを、LSP でも未定義として診断する。"""
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from lsp_client import LspClient

BAD = '''neg = [1, 3]
for i in 0..=2:
    if i > ne.len:
        break
    ne = neg[0]
    print(ne)
'''
GOOD = BAD.replace("ne.len", "neg.len")


with LspClient(["utf-8"]) as client:
    diagnostics = client.open_and_check("file:///tmp/spell-lsp-use-before-bind.sp", BAD)
    errors = [d for d in diagnostics if d.get("severity") == 1]
    assert len(errors) == 1, diagnostics
    assert "`ne`は定義されていません ヒント: 定義は 5 行目" in errors[0]["message"], errors
    assert errors[0]["range"] == {"start": {"line": 2, "character": 11},
                                  "end": {"line": 2, "character": 13}}, errors

    diagnostics = client.open_and_check("file:///tmp/spell-lsp-use-before-bind-ok.sp", GOOD)
    assert not [d for d in diagnostics if d.get("severity") == 1], diagnostics

print("use-before-bind lsp: passed")
