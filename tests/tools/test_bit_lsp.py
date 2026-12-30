#!/usr/bin/env python3
"""bit 全探索の道具（popcount / ctz / bit / bits / submasks）の LSP 対応。

- `x.popcount` / `x.ctz` は型検査が命令の単項演算へ書き換えるが、メンバ名には
  メソッドのセマンティックトークンが付き、ホバーで #[doc] が出る。
- `for i in mask.bits:` / `for sub in mask.submasks:` の展開（確保なしの while）
  のあとも、ループ変数と本体の変数が variable として付き、診断が空になる。
- 2 進・16 進リテラルを含む文書でも診断が空になる。
"""
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from lsp_client import LspClient

GOOD = '''def main():
    a = [1, 2, 4, 8]
    total = 0
    mask = 0b1011
    c = mask.popcount + mask.ctz
    for i in mask.bits:
        total += a[i]
    for sub in mask.submasks:
        total += sub + 0xff
    print(total, c, mask.bit(1))
'''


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
    uri = "file:///tmp/spell-lsp-bit.sp"
    diagnostics = client.open_and_check(uri, GOOD)
    assert diagnostics == [], diagnostics
    tokens = tokens_of(client, uri, GOOD, legend)
    methods = [(l, t) for (l, _c, t, k) in tokens if k == "method"]
    assert (4, "popcount") in methods and (4, "ctz") in methods, methods
    assert (9, "bit") in methods, methods
    loop_vars = [(l, t) for (l, _c, t, k) in tokens if k == "variable" and l in (5, 6, 7, 8)]
    assert (5, "i") in loop_vars and (6, "total") in loop_vars and (6, "i") in loop_vars, loop_vars
    assert (7, "sub") in loop_vars and (8, "sub") in loop_vars, loop_vars

    # ホバー: popcount（4 行目、`mask.popcount` のメンバ名の位置）
    line = GOOD.split("\n")[4]
    for name in ("popcount", "ctz"):
        hover = client.hover(uri, 4, line.index(name) + 1)
        assert hover is not None, (name, "ホバーが無応答")
        value = hover["contents"]["value"]
        assert value.startswith("```spell\ndef int.%s(" % name), (name, value)
        assert "bit" in value or "立って" in value or "位置" in value, (name, value)

print("bit lsp: passed")
