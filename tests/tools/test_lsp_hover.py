#!/usr/bin/env python3
"""ホバーが、文書のどこかにエラーがあっても関数の署名を返すこと。

型エラー・未定義変数・引数の不一致・構文エラーが別の行にあっても、
正常な文書と同じ署名（と #[doc]）が返る。以前は型エラーが 1 件でもあると
型検査が longjmp で打ち切られ、文書全体でホバーが無応答になっていた。
"""
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from lsp_client import LspClient, col_units

URI = "file:///tmp/spell-lsp-hover.sp"
BASE = '''#[doc("配列へ 1 を足す")]
def bump(rw a: [int]):
    a.append(1)
def cost(n: int) -> int:
    for i in n:
        0
    return n
xs = [1]
bump(xs)
print(cost(3))
'''
ERRORS = {
    "none": "",
    "type-error": 'zz: int = "oops"\n',
    "undefined": "print(undefined_name)\n",
    "bad-call": 'cost("x")\nbump(1, 2, 3)\n',
    "wrong-method": "xs.nope()\n",
    "syntax-error": "w = [1, 2\n",
    "type-error-in-func": 'def broken(n: int):\n    q: int = "s"\n    print(n.nope)\n',
}
# (行, 列, 期待する署名の先頭)
TARGETS = [
    (8, 0, "def bump(rw a: [int])"),   # 呼び出し
    (1, 4, "def bump(rw a: [int])"),   # 定義名
    (9, 6, "def cost(n: int) -> int"),         # 入れ子の呼び出し
]

with LspClient(["utf-8"]) as client:
    for name, extra in ERRORS.items():
        source = BASE + extra
        diagnostics = client.open_and_check(URI, source)
        if name != "none":
            assert any(d["severity"] == 1 for d in diagnostics), (name, diagnostics)
        for line, col, signature in TARGETS:
            result = client.hover(URI, line, col)
            assert result is not None, (name, line, col, "ホバーが無応答")
            value = result["contents"]["value"]
            assert value.startswith("```spell\n%s\n```" % signature), (name, line, col, value)
        doc = client.hover(URI, 8, 0)["contents"]["value"]
        assert "配列へ 1 を足す" in doc, (name, doc)

# 変数・フィールド・クラス・組み込み・型注釈。印 ‸ の位置でホバーする
RICH = '''type Id = int
class P:
    x: int
    y: int
    def __init__(self, x: int, y: int):
        self.x = x
        self.y = y
    def norm(ro self) -> int:
        return self.x * self.x + self.y * self.y

def twice(v):
    return v + v

def fill(rw out: [int]):
    out.append(1)

# 🎉
a = [3, 1, 2]
fill(a)
p = P(1, 2)
print(p.x, p.norm(), a.sum, a.len, max(1, 2), a.sorted)
print(twice(1), twice("s"))
d = Dict<str, int>()
q = Deque<int>()
q.push_back(d.len)
for i, w in a.enum:
    print(i + w)
n, m = in
z: Id = n + m
print([u * 2 for u in a].sum(), a.map(e => e + 1), z, "max(")
t = a.sum(h => h * 2)
r = iota(t)
v = (0..t).to_array
'''


def block(code):
    return "```spell\n%s\n```" % code


# (目印の前後を含む行の一部, その中で指す語, 期待する先頭, 本文に含むべき語)
CASES = [
    ("a = [3, 1, 2]", "a", block("a: [int]"), []),
    ("out.append(1)", "out", block("rw out: [int]"), []),
    ("out.append(1)", "append", block("def array.append(v) -> int"), ["末尾に要素を足し"]),
    ("fill(a)", "a)", block("a: [int]"), []),
    ("p = P(1, 2)", "p =", block("p: P"), []),
    ("p = P(1, 2)", "P(", "```spell\nclass P\n    x: int\n    y: int\n    def __init__(x: int, y: int)\n    def norm() -> int\n```", []),
    ("self.x = x", "x =", block("x: int"), ["P のフィールド"]),
    ("print(p.x,", "x,", block("x: int"), ["P のフィールド"]),
    ("    y: int", "y", block("y: int"), ["P のフィールド"]),
    ("print(p.x,", "norm", block("def P.norm(ro self: P) -> int"), ["計算量: 最悪 O(1)"]),
    ("print(p.x,", "print", block('print(x, ..., sep=" ", end="\\n")'), ["標準出力"]),
    ("print(p.x,", "max", block("max(a, b, ...)"), ["最も大きい値"]),
    ("print(p.x,", "sum", "```spell\ndef array.sum", ["畳み込んだ値"]),
    ("print(p.x,", "len", "```spell\n", ["要素数"]),
    ("print(p.x,", "sorted", "```spell\ndef array.sorted", ["昇順"]),
    ("def twice(v):", "v)", block("v"), ["型は呼び出しごとに異なります"]),
    ("d = Dict<str, int>()", "d =", block("d: Dict<str, int>"), []),
    ("d = Dict<str, int>()", "Dict", "```spell\nvalue class Dict<K, V>\n```", ["辞書", "`get`"]),
    ("q.push_back(d.len)", "push_back", "```spell\ndef Deque.push_back", ["末尾"]),
    ("for i, w in a.enum:", "i,", block("i: int"), []),
    ("print(i + w)", "w)", block("w: int"), []),
    ("n, m = in", "m =", block("m: int"), []),
    ("z: Id = n + m", "Id", block("type Id = int"), []),
    ("class P:", "P", "```spell\nclass P\n", []),
    ("print([u * 2", "u *", block("u: int"), []),
    ("print([u * 2", "sum", "```spell\ndef array.sum", []),
    ("print([u * 2", "map", "```spell\ndef array.map(ro self: [int], f: fn(int) -> int) -> [int]", []),
    ("print([u * 2", "e =>", block("e: int"), []),
    ("print([u * 2", "e + 1", block("e: int"), []),
    ("t = a.sum(h", "sum", block("def array.sum(ro self: [int], f: fn(int) -> int) -> int"), ["中間配列は作らない"]),
    ("r = iota(t)", "iota", block("def iota(n: int) -> [int]"), ["0 から n - 1"]),
    ("v = (0..t).to_array", "to_array", block("def Range.to_array(ro self: Range) -> [int]"), ["for で回る順"]),
    ("v = (0..t).to_array", "v =", block("v: [int]"), []),
]
# ホバーが無い位置（キーワード、文字列の中）
NOTHING = [("for i, w in a.enum:", "for"), ('z, "max(")', "max(")]


def position(source, anchor, word, encoding):
    for row, line in enumerate(source.split("\n")):
        if anchor in line:
            column = line.index(word, line.index(anchor) if anchor.startswith(word) else 0)
            return row, col_units(line[:column], encoding)
    raise AssertionError(anchor)


for encoding in ("utf-8", "utf-16"):
    with LspClient([encoding]) as client:
        diagnostics = client.open_and_check(URI, RICH)
        assert not [d for d in diagnostics if d["severity"] == 1], diagnostics
        for anchor, word, head, contains in CASES:
            line, col = position(RICH, anchor, word, encoding)
            result = client.hover(URI, line, col)
            assert result is not None, (anchor, word, "ホバーが無応答")
            assert result["contents"]["kind"] == "markdown", result
            value = result["contents"]["value"]
            assert value.startswith(head), (anchor, word, value)
            for text in contains:
                assert text in value, (anchor, word, text, value)
            summary = [line for line in value.splitlines() if line.startswith("計算量: ")]
            if word == "norm":
                assert summary == ["計算量: 最悪 O(1)"] and value.splitlines()[-1] == summary[0], value
            start, end = result["range"]["start"], result["range"]["end"]
            assert start["line"] == end["line"] == line, (anchor, word, result["range"])
            assert start["character"] <= col < end["character"], (anchor, word, col, result["range"])
        for anchor, word in NOTHING:
            line, col = position(RICH, anchor, word, encoding)
            assert client.hover(URI, line, col) is None, (anchor, word)

# 列が encoding の単位であること（非 BMP 文字より後ろ）
for encoding in ("utf-8", "utf-16"):
    source = 'value = 1\nprint("🎉", value)\n'
    with LspClient([encoding]) as client:
        client.open_and_check(URI, source)
        col = col_units('print("🎉", ', encoding)
        result = client.hover(URI, 1, col)
        assert result["contents"]["value"] == block("value: int"), (encoding, result)
        assert result["range"]["start"] == {"line": 1, "character": col}, (encoding, result)
        assert result["range"]["end"] == {"line": 1, "character": col + 5}, (encoding, result)

print("lsp hover: %d documents, %d positions passed" % (len(ERRORS), len(CASES)))
