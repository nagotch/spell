#!/usr/bin/env python3
"""C 形式 for（for (init; cond; update)）の LSP 対応。

- 正しい文書は診断が空で、ヘッダの変数（init の束縛・cond・update の参照）が
  セマンティックトークンの variable として付く。
- ループの外で init の変数を読むと「定義されていません」、else を付けると
  C 形式 for の else エラーになる。
- ヘッダの途中までしか書かれていない文書でもサーバーは落ちず、
  セマンティックトークンに応答し続ける。
"""
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from lsp_client import LspClient

GOOD = '''def main():
    n = 5
    total = 0
    for (i, j = 0, n - 1; i < j; i, j = i + 1, j - 1):
        total += i * j
        if total > 100:
            !
    for (k = 1; k < n; k <<= 1):
        total += k
    for (;;):
        total += 1
        if total > 200: !
    print(total)
'''
LEAK = GOOD.replace("print(total)", "print(i)")
ELSE = GOOD.replace("    print(total)\n", "    for (m = 0; m < 2; m++):\n        total += m\n    else:\n        total += 1\n    print(total)\n")
BROKEN = [
    "def main():\n    for (i = 0; i <\n    print(1)\n",
    "def main():\n    for (i = 0; i < 3\n        print(1)\n",
    "def main():\n    for (;\n    print(1)\n",
    "def main():\n    for (a; b):\n        print(1)\n",
    "for (i = 0; i < 3; i++):\n    print(i)\nprint(2)\n",
]


def tokens_of(client, uri, source, legend):
    reply = client.request("textDocument/semanticTokens/full", {"textDocument": {"uri": uri}})
    data = reply["result"]["data"]
    lines = source.split("\n")
    out, line, col = [], 0, 0
    for k in range(0, len(data), 5):
        dl, dc, length, kind, _mods = data[k:k + 5]
        line += dl
        col = dc if dl else col + dc
        out.append((line, col, lines[line][col:col + length], legend[kind]))
    return out


with LspClient(["utf-8"]) as client:
    legend = client.init["result"]["capabilities"]["semanticTokensProvider"]["legend"]["tokenTypes"]

    uri = "file:///tmp/spell-lsp-c-for-good.sp"
    diagnostics = client.open_and_check(uri, GOOD)
    assert diagnostics == [], diagnostics
    tokens = tokens_of(client, uri, GOOD, legend)
    header = [(c, t, k) for (l, c, t, k) in tokens if l == 3]
    # for (i, j = 0, n - 1; i < j; i, j = i + 1, j - 1):
    names = [t for (_c, t, k) in header if k == "variable"]
    assert names == ["i", "j", "n", "i", "j", "i", "j", "i", "j"], header
    update = [(c, t, k) for (l, c, t, k) in tokens if l == 7]
    assert [t for (_c, t, k) in update if k == "variable"] == ["k", "k", "n", "k"], update

    uri = "file:///tmp/spell-lsp-c-for-leak.sp"
    diagnostics = client.open_and_check(uri, LEAK)
    messages = [d["message"] for d in diagnostics]
    assert any("`i`は定義されていません" in m for m in messages), messages

    uri = "file:///tmp/spell-lsp-c-for-else.sp"
    diagnostics = client.open_and_check(uri, ELSE)
    messages = [d["message"] for d in diagnostics]
    assert any("C 形式の for には`else`を付けられません" in m for m in messages), messages

    for n, source in enumerate(BROKEN):
        uri = "file:///tmp/spell-lsp-c-for-broken-%d.sp" % n
        diagnostics = client.open_and_check(uri, source)
        reply = client.request("textDocument/semanticTokens/full", {"textDocument": {"uri": uri}})
        assert reply.get("result") is not None, (n, reply)

print("c-for lsp: passed")
