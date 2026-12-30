#!/usr/bin/env python3
"""インレイヒント。

`rw` で渡る実引数には既定で `rw` を、推論型は設定で有効にしたときだけ出す。
編集の解析で作った結果から fork せずに答える。
"""
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from lsp_client import LspClient, col_units

URI = "file:///tmp/spell-lsp-inlay.sp"

SOURCE = """\
class Counter:
    n: int
    def __init__(self, rw base: [int]):
        base.append(0)
        self.n = base.len
    def fill(self, rw out: [int], k: int):
        out.append(self.n + k)

def bump(rw a: [int], v: int, rw d: Dict<str, int>):
    a[0] += v
    d["x"] = v

def generic(rw a, b):
    a.append(b)

def ident(x):
    return x

def main():
    seen = [0] * 3
    d = Dict<str, int>()
    bump(seen, ident(1),
         d)  # 次の行の引数
    bump(seen[0:2], 1, d) /* 区切りの後のコメント */
    c = Counter(seen)
    c.fill(seen, 3)
    print("😀日本語"); c.fill(seen, (1 + 2))
    generic(seen, 1)
    total := seen.sum
    x: int = 3
    p, q = 1, "s"
    for i, v in seen.enum:
        total += i * v + x + p
    print([y * y for y in seen].sum, q, total)
    _skip = 1
    print(ident("a"))
"""

# `rw` だけ（既定）
RW = """\
class Counter:
    n: int
    def __init__(self, rw base: [int]):
        base.append(0)
        self.n = base.len
    def fill(self, rw out: [int], k: int):
        out.append(self.n + k)

def bump(rw a: [int], v: int, rw d: Dict<str, int>):
    a[0] += v
    d["x"] = v

def generic(rw a, b):
    a.append(b)

def ident(x):
    return x

def main():
    seen = [0] * 3
    d = Dict<str, int>()
    bump(‹rw›seen, ident(1),
         ‹rw›d)  # 次の行の引数
    bump(‹rw›seen[0:2], 1, ‹rw›d) /* 区切りの後のコメント */
    c = Counter(‹rw›seen)
    c.fill(‹rw›seen, 3)
    print("😀日本語"); c.fill(‹rw›seen, (1 + 2))
    generic(‹rw›seen, 1)
    total := seen.sum
    x: int = 3
    p, q = 1, "s"
    for i, v in seen.enum:
        total += i * v + x + p
    print([y * y for y in seen].sum, q, total)
    _skip = 1
    print(ident("a"))
"""

TYPES = """\
class Counter:
    n: int
    def __init__(self, rw base: [int]):
        base.append(0)
        self.n = base.len
    def fill(self, rw out: [int], k: int):
        out.append(self.n + k)

def bump(rw a: [int], v: int, rw d: Dict<str, int>):
    a[0] += v
    d["x"] = v

def generic(rw a, b):
    a.append(b)

def ident(x):
    return x

def main():
    seen‹: [int]› = [0] * 3
    d‹: Dict<str, int>› = Dict<str, int>()
    bump(‹rw›seen, ident(1),
         ‹rw›d)  # 次の行の引数
    bump(‹rw›seen[0:2], 1, ‹rw›d) /* 区切りの後のコメント */
    c‹: Counter› = Counter(‹rw›seen)
    c.fill(‹rw›seen, 3)
    print("😀日本語"); c.fill(‹rw›seen, (1 + 2))
    generic(‹rw›seen, 1)
    total‹: int› := seen.sum
    x: int = 3
    p‹: int›, q‹: str› = 1, "s"
    for i‹: int›, v‹: int› in seen.enum:
        total += i * v + x + p
    print([y * y for y‹: int› in seen].sum, q, total)
    _skip = 1
    print(ident("a"))
"""


def request(client, uri, first=0, last=10000):
    reply = client.request("textDocument/inlayHint", {
        "textDocument": {"uri": uri},
        "range": {"start": {"line": first, "character": 0}, "end": {"line": last, "character": 0}}})
    return reply["result"]


def render(source, hints, encoding):
    """ヒントを本文の該当位置へ ‹ラベル› として差し込む。"""
    lines = source.split("\n")
    for h in sorted(hints, key=lambda h: (h["position"]["line"], h["position"]["character"]),
                    reverse=True):
        line, column = h["position"]["line"], h["position"]["character"]
        text = lines[line]
        cut = next(i for i in range(len(text) + 1) if col_units(text[:i], encoding) == column)
        lines[line] = text[:cut] + "‹" + h["label"] + "›" + text[cut:]
    return "\n".join(lines)


for encoding in ("utf-8", "utf-16"):
    with LspClient([encoding]) as client:
        assert client.init["result"]["capabilities"]["inlayHintProvider"] is True
        assert client.open_and_check(URI, SOURCE) == []
        faults = client.child_faults()
        hints = request(client, URI)
        assert render(SOURCE, hints, encoding) == RW, render(SOURCE, hints, encoding)
        for h in hints:
            assert h["kind"] == 2 and h["paddingRight"] is True, h
        # 範囲の外のヒントは返さない
        only = request(client, URI, 24, 26)
        assert {h["position"]["line"] for h in only} == {24, 25}, only

        client.notify("workspace/didChangeConfiguration",
                      {"settings": {"spell": {"inlayHints": {"types": True}}}})
        hints = request(client, URI)
        assert render(SOURCE, hints, encoding) == TYPES, render(SOURCE, hints, encoding)
        client.notify("workspace/didChangeConfiguration",
                      {"settings": {"inlayHints": {"types": False, "rwArguments": False}}})
        assert request(client, URI) == []
        assert client.child_faults() == faults, "キャッシュがあるのに fork しています"

# initializationOptions でも切り替えられ、対応クライアントには設定の変更で再要求を促す
with LspClient(["utf-8"], options={"inlayHints": {"types": True, "rwArguments": False}},
               capabilities={"workspace": {"inlayHint": {"refreshSupport": True}}}) as client:
    source = "def f(rw a: [int]):\n    a[0] = 1\nxs = [0]\nf(xs)\n"
    assert client.open_and_check(URI, source) == []
    assert render(source, request(client, URI), "utf-8") == \
        "def f(rw a: [int]):\n    a[0] = 1\nxs‹: [int]› = [0]\nf(xs)\n"
    client.notify("workspace/didChangeConfiguration",
                  {"settings": {"inlayHints": {"rwArguments": True}}})
    assert len(request(client, URI)) == 2
    assert [n["method"] for n in client.notifications if "id" in n] == ["workspace/inlayHint/refresh"]

    # 型エラーがあっても、解決できた呼び出しには印が出る
    broken = source + "y: int = \"oops\"\n"
    client.change(URI, broken, 2)
    assert client.wait_diagnostics(URI)["diagnostics"]
    assert any(h["label"] == "rw" for h in request(client, URI))

    # 編集すると新しい本文の結果になる。開いていない文書には null
    client.change(URI, "print(1)\n", 3)
    assert request(client, URI) == []
    assert request(client, "file:///tmp/none.sp") is None

print("lsp inlay: passed")
