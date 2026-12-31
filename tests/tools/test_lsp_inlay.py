#!/usr/bin/env python3
"""インレイヒント。

`rw` で渡る実引数の `rw` と推論型（束縛・注釈の無い引数・戻り値）を既定で出し、
どちらも設定で消せる。編集の解析で作った結果から fork せずに答える。
"""
import re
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

# 推論型を切ったときは `rw` だけ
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

def generic(rw a‹: [int]›, b‹: int›):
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


# 定義の引数と戻り値。‹› は注釈の無い場所にだけ入る
SIGNATURES = """\
:short(n‹: int›)‹-> int›:
    return n

def f(a‹: int›,b‹: [int]›,c‹: str›)‹-> bool›:
    return a + b[0] > c.len

def rec(n‹: int›)‹-> int›:
    if n == 0:
        return 0
    return rec(n - 1) + 1

def written(a: int, b‹: int›) -> int:
    return a + b

# 型の割れる位置は出さず、そろう位置だけを出す
def pair(a, k‹: int›)‹-> int›:
    print(a)
    return k

def same(x):
    return x

def never(x):
    return x

def nothing(rw a‹: [int]›, n‹: int›):
    a[0] = n

def generic<T>(x: T, y‹: int›)‹-> int›:
    print(x)
    return y

def two(p‹: int›,
        q‹: str›  # 日本語😀
        )‹-> str›:
    return q * p

memo def fib(n‹: int›)‹-> int›:
    if n < 2:
        return n
    return fib(n - 1) + fib(n - 2)

class Box<T>:
    v: T
    def __init__(self, v: T):
        self.v = v
    def add(self, k‹: int›)‹-> int›:
        return k + 1
    def get(self):
        return self.v

class P:
    n: int
    def __init__(self, n‹: int›):
        self.n = n
    def get(self)‹-> int›:
        return self.n

def outer(k‹: int›)‹-> int›:
    def inner(j‹: int›, s‹: int›)‹-> int›:
        return s + j
    return inner(k, 2)

def main()‹-> int›:
    seen‹: [int]› = [0]
    nothing(‹rw›seen, 1)
    print(f(1, [2], "s"), rec(3), written(1, 2), pair(1, 2), pair("s", 3))
    print(same(1), same("s"), generic("s", 1), two(1, "x"), short(1), fib(5))
    print(Box<int>(1).add(1), Box<str>("s").add(2), Box<int>(1).get(), Box<str>("s").get())
    print(P(1).get(), outer(2))
    u‹: [int]› = seen.map(y‹: int› => y + 1)
    v‹: int› = seen.map((z‹: int›) => z * 2).sum
    g‹: fn(int, int) -> int› = (p: int, q‹: int›) => p + q
    h‹: fn(int) -> int› = x‹: int› => x + 1
    print(u, v, g(1, 2), h(1))
    return 0
"""

# 束縛の形ごと
BINDINGS = """\
enum Shape:
    | Circle(int)
    | Square(int, int)

def area(s‹: Shape›)‹-> int›:
    match s:
        case Circle(r‹: int›):
            return r * r
        case Square(w‹: int›, h‹: int›):
            return w * h

a‹: int›=10
b‹: int› := a
>> n‹: int› m‹: int›
>> xs[n]‹: [int]›
>> zs-[n]‹: [int]› one-‹: int›
>> hh‹: int› ww‹: int› grid[hh][ww]‹: [[int]]›
>>> word‹: str› words[m]‹: [str]›
p‹: int›, q‹: str› = 1, "s"
pairs‹: [(int, str)]› = [(1, "a")]
for i‹: int›, s‹: str› in pairs:
    print(i, s)
for pair‹: (int, str)› in pairs:
    print(pair)
for x‹: int› in xs:
    print(x)
j‹: int›@n:
    print(j)
k‹: int›@m:
    print(k)
t‹: int›, y‹: int›@xs.enum:
    print(t, y)
print([c * 2 for c‹: int› in xs])
big: int = 3
m2: float = 1.5
msg‹: str› = "😀日本語"; after‹: int›=1
print(msg, after)
print(a, b, zs, one, grid, word, words, p, q, big, m2, area(Circle(2)))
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
        assert render(SOURCE, hints, encoding) == TYPES, render(SOURCE, hints, encoding)
        for h in hints:
            if h["label"] == "rw":
                assert h["kind"] == 2 and h["paddingRight"] is True, h
            else:
                assert h["kind"] == 1, h
        # 範囲の外のヒントは返さない
        only = request(client, URI, 24, 26)
        assert {h["position"]["line"] for h in only} == {24, 25}, only

        client.notify("workspace/didChangeConfiguration",
                      {"settings": {"spell": {"inlayHints": {"types": False}}}})
        hints = request(client, URI)
        assert render(SOURCE, hints, encoding) == RW, render(SOURCE, hints, encoding)
        client.notify("workspace/didChangeConfiguration",
                      {"settings": {"inlayHints": {"types": False, "rwArguments": False}}})
        assert request(client, URI) == []
        assert client.child_faults() == faults, "キャッシュがあるのに fork しています"

# 定義の引数・戻り値と束縛の形。型を消した本文を渡して、同じ位置に戻ることを見る
def plain(marked):
    return re.sub("‹[^›]*›", "", marked)


for encoding in ("utf-8", "utf-16"):
    with LspClient([encoding]) as client:
        for index, expected in enumerate((SIGNATURES, BINDINGS)):
            uri = f"file:///tmp/spell-lsp-inlay-{index}.sp"
            source = plain(expected)
            errors = [d for d in client.open_and_check(uri, source) if d["severity"] == 1]
            assert errors == [], errors
            hints = request(client, uri)
            assert render(source, hints, encoding) == expected, render(source, hints, encoding)
            for h in hints:
                label = h["label"]
                assert h.get("paddingLeft", False) == label.startswith("->"), h
                line = source.split("\n")[h["position"]["line"]]
                if label == ": int" and line.startswith("a=10"):
                    assert h["paddingRight"] is True, h

# initializationOptions でも切り替えられ、対応クライアントには設定の変更で再要求を促す
with LspClient(["utf-8"], options={"inlayHints": {"rwArguments": False}},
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
