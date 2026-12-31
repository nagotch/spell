#!/usr/bin/env python3
"""属性 `#[...]`（`#[memo]` など）の付いた定義の言語サーバー対応。

属性の行はコメントではない。同じ行に続く定義も、次の行の定義も、診断・
アウトライン・意味トークン・補完・参照が属性の無い定義と同じように働くことと、
廃止した `memo def` / `memo :f(...)` が案内つきのエラーになることを確かめる。
"""
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from lsp_client import LspClient, mark

URI = "file:///tmp/spell-lsp-attr.sp"
TREE = {"textDocument": {"documentSymbol": {"hierarchicalDocumentSymbolSupport": True}}}
COMMENT = 7  # src/lsp/lsp_internal.h の ST_COMMENT

SOURCE = '''#[memo] def one(a: int) -> int:
    return a
#[memo] :two(b):
    return b
#[memo]
:three(c):
    return c
#[inline]
:four(d):
    return d
#[memo]
: def five(e):
    return e
#[inline] #[memo] def six(f: int) -> int: return f
#[doc("""
]) は説明の一部。# もコメントではない
""")]
#[memo]
:seven(g):
    return g
print(one(1), two(2), three(3), four(4), five(5), six(6), seven(7))  # 本物
'''

NAMES = ["one", "two", "three", "four", "five", "six", "seven"]


def decode(data):
    line = col = 0
    for i in range(0, len(data), 5):
        dline, dcol, length, kind, modifiers = data[i:i + 5]
        col = dcol if dline else col + dcol
        line += dline
        yield line, col, length, kind, modifiers


with LspClient(["utf-8"], capabilities=TREE) as client:
    diagnostics = client.open_and_check(URI, SOURCE)
    assert diagnostics == [], diagnostics

    symbols = client.request("textDocument/documentSymbol",
                             {"textDocument": {"uri": URI}})["result"]
    assert [s["name"] for s in symbols] == NAMES, symbols
    lines = SOURCE.split("\n")
    for symbol in symbols:
        start, end = symbol["selectionRange"]["start"], symbol["selectionRange"]["end"]
        assert lines[start["line"]][start["character"]:end["character"]] == symbol["name"], symbol

    tokens = list(decode(client.semantic_tokens(URI)))
    comments = [lines[line][col:col + length]
                for line, col, length, kind, _ in tokens if kind == COMMENT]
    assert comments == ["# 本物"], comments
    named = {lines[line][col:col + length] for line, col, length, _, _ in tokens}
    assert set(NAMES) <= named, named

# 本体の中の補完には、その定義の引数が出る
for head in ("#[memo] def f(alpha: int) -> int:", "#[memo] :f(alpha):", "#[memo]\n:f(alpha):",
             "#[inline]\n:f(alpha):", "#[memo]\ndef f(alpha):", ":f(alpha):"):
    text, line, col = mark(f"{head}\n    return al‸\nprint(f(1))\n", "utf-8")
    with LspClient(["utf-8"]) as client:
        client.open_and_check(URI, text)
        labels = [item["label"] for item in client.completion(URI, line, col)["items"]]
        assert "alpha" in labels, (head, labels)

# `memo` はキーワードの候補に出さない。変数名としては使える
text, line, col = mark("memo = [0; 3]\nprint(mem‸)\n", "utf-8")
with LspClient(["utf-8"]) as client:
    client.open_and_check(URI, text)
    items = client.completion(URI, line, col)["items"]
    assert [i["kind"] for i in items if i["label"] == "memo"] == [6], items

# 省略形の定義でも、本体の先頭の `rw` が外の変数の参照になる
text, line, col = mark("to‸tal = 0\n#[memo]\n:f(n):\n    rw total\n    total += 1\n    return n\n"
                       "print(f(1), total)\n", "utf-8")
with LspClient(["utf-8"]) as client:
    client.open_and_check(URI, text)
    found = client.request("textDocument/references", {
        "textDocument": {"uri": URI}, "position": {"line": line, "character": col},
        "context": {"includeDeclaration": True}})["result"]
    assert sorted(r["range"]["start"]["line"] for r in found) == [0, 3, 4, 6], found

# 廃止した書き方と、付けられない場所
for source, message in (
        ("memo def f(n):\n    return n\n", "`#[memo] def f(...)`のように"),
        ("memo :f(n):\n    return n\n", "`#[memo] :f(...)`のように"),
        ("class C:\n    x: int\n    #[memo]\n    def f(self):\n        return 1\n",
         "メソッドには付けられません"),
        ("def main():\n    #[memo]\n    def f(n):\n        return n\n",
         "ローカル def や文には付けられません")):
    with LspClient(["utf-8"]) as client:
        diagnostics = client.open_and_check(URI, source)
        errors = [d["message"] for d in diagnostics if d["severity"] == 1]
        assert errors and message in errors[0], (source, diagnostics)

print("OK")
