#!/usr/bin/env python3
"""添え字を受ける配列の高階メソッド: ホバー・インレイヒント・未使用の返り値。"""
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from lsp_client import LspClient

URI = "file:///tmp/spell-lsp-indexed-hof.sp"
SOURCE = """a = ["ab", "c"]
n = [5, 6]
b = a.map((i, x) => x * i)
c = a.filter((i, x) => i > 0)
d = n.sum((i, x) => i + x)
e = n.sum(x => x)
print(b, c, d, e)
a.map((i, x) => i)
n.filter((i, x) => true)
n.count_if((i, x) => true)
n.sum((i, x) => x)
n.any((i, x) => true)
n.all((i, x) => true)
"""

with LspClient(["utf-16"]) as client:
    diagnostics = client.open_and_check(URI, SOURCE)
    unused = [(d["range"]["start"]["line"], d["message"].split("`")[1]) for d in diagnostics]
    assert unused == [(7, "map"), (8, "filter"), (9, "count_if"), (10, "sum"), (11, "any"), (12, "all")], diagnostics

    lines = SOURCE.split("\n")

    def hover(line, word):
        result = client.hover(URI, line, lines[line].index(word))
        assert result is not None, (line, word)
        return result["contents"]["value"]

    for line, word, signature in [
        (2, "map", "f: fn(int, str) -> str"),
        (3, "filter", "pred: fn(int, str) -> bool"),
        (4, "sum", "f: fn(int, int) -> int"),
        (5, "sum", "f: fn(int) -> int"),
    ]:
        assert signature in hover(line, word), (line, word, hover(line, word))
    assert "i: int" in hover(2, "i, x")
    assert "x: str" in hover(2, "x *")

    hints = client.request("textDocument/inlayHint", {"textDocument": {"uri": URI}, "range": {
        "start": {"line": 0, "character": 0}, "end": {"line": 20, "character": 0}}})["result"]
    labels = [(h["position"]["line"], h["label"] if isinstance(h["label"], str)
               else "".join(part["value"] for part in h["label"])) for h in hints]
    assert [label for line, label in labels if line == 2] == [":[str]", ":int", ":str"], labels
print("ok")
