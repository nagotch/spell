#!/usr/bin/env python3
"""長い表や式を開いても、解析プロセスがスタックを使い切らないこと。"""
import os
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from lsp_client import LspClient

URI = "file:///tmp/spell-lsp-long-input.sp"
CASES = [
    "a = [" + ", ".join(map(str, range(20000))) + "]\nprint(a.len)\n",
    "x = 1\ny = " + " + ".join("x" for _ in range(4000)) + "\nprint(y)\n",
]

env = dict(os.environ, SPELL_LSP_TIMEOUT_MS="60000")
with LspClient(["utf-8"], env=env, timeout=90.0) as client:
    for number, source in enumerate(CASES):
        diags = client.open_and_check(URI, source, number + 1)
        assert diags == [], diags

print("long input lsp: passed")
