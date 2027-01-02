#!/usr/bin/env python3
"""使われない返り値の警告（severity 2）。

効果の無い式文にだけ出ること、副作用のある呼び出しや結果を使う文には
出ないこと、修正案を適用すると警告が消えてエラーが出ないことを確かめる。
"""
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from lsp_client import LspClient, apply_edits, col_units

URI = "file:///tmp/spell-lsp-unused-return.sp"
MARKS = ("返り値が使われていません", "値が使われていません", "呼び出されていません",
         "どこにも残りません")


def method(name):
    return f"非破壊メソッド`{name}`の返り値が使われていません"


def member(name):
    return f"メソッド`{name}`の返り値が使われていません"


def function(name):
    return f"関数`{name}`の返り値が使われていません"


VALUE = "式の値が使われていません"

HEAD = """\
g = 0
#[memo] def fib(n: int) -> int:
    if n < 2:
        return n
    return fib(n - 1) + fib(n - 2)
def double(x: int) -> int:
    return x * 2
def total(ro a: [int]) -> int:
    s = 0
    for x in a:
        s += x
    return s
def built(n: int) -> [int]:
    r: [int] = []
    for i in n:
        r.append(n - i)
    r.sort()
    return r
def swapped(n: int) -> int:
    b = [n, n + 1]
    b[0]<->b[1]
    return b[0]
def shout(x: int) -> int:
    print(x)
    return x
def count_up() -> int:
    rw g
    g += 1
    return g
def fill(rw a: [int]) -> int:
    a[0] = 9
    return 1
def forward(rw a: [int]) -> int:
    return fill(a)
def swap_first(rw a: [int]) -> int:
    a[0]<->a[1]
    return 1
def relax(rw a: [int]) -> bool:
    return chmin(a[0], 0)
def store(rw d: Dict<int, [int]>) -> int:
    d[1][0] = 3
    return 1
def clear(rw grid: [[int]]) -> int:
    for row in grid:
        row[0] = 0
    return 1
def leave(x: int) -> int:
    if x > 100:
        exit(1)
    return x
class Node:
    val: int
    def __init__(self, val: int):
        self.val = val
    def bump(self) -> int:
        self.val += 1
        return self.val
    def peek(self) -> int:
        return self.val
value class Grid:
    data: [int]
    def __at__(self, i: int) -> rw int:
        return self.data[i]
    def put(self, i: int, v: int) -> int:
        self[i] = v
        return v
def add(x: int, y: int) -> int:
    return x + y
a = [3, 1, 2]
s = "abc"
x = 1
y = 2
d = Dict<int, [int]>()
d[1] = [2, 1]
st = Set<int>()
q = Deque<int>()
h = Heap<int>()
u = DSU(3)
seg = SegTree([1, 2, 3], 0, (p, v) => p + v)
node = Node(1)
grid = Grid([1, 2])
"""

# (文, 警告の文言)
WARN = [
    ("a.sorted", method("sorted")),
    ("a.sorted.rev", method("rev")),
    ("a.rev", method("rev")),
    ("a.unique", method("unique")),
    ("a.cumsum", method("cumsum")),
    ("a.map(_ * 2)", method("map")),
    ("a.filter(_ > 1)", method("filter")),
    ("a.sorted_by(v => -v)", method("sorted_by")),
    ("s.upper", method("upper")),
    ("s.lower", method("lower")),
    ("s.split(\" \")", method("split")),
    ("s[0:2]", VALUE),
    ("a.len", member("len")),
    ("a.min", member("min")),
    ("a.sum(0..2)", member("sum")),
    ("iota(3)", function("iota")),
    ("iota(x, y)", function("iota")),
    ("(0..x).to_array", member("to_array")),
    ("(0..x).rev.to_array", member("to_array")),
    ("a.sum(_ * 2)", member("sum")),
    ("a.count(1)", member("count")),
    ("d[1].sorted", method("sorted")),
    ("d[1].len", member("len")),
    ("d[1]", VALUE),
    ("double(x)", function("double")),
    ("total(a)", function("total")),
    ("built(3)", function("built")),
    ("swapped(3)", function("swapped")),
    ("node.peek()", member("peek")),
    ("node.val", VALUE),
    ("h.len", member("len")),
    ("seg.prod(0, 2)", member("prod")),
    ("a + [1]", VALUE),
    ("x + 1", VALUE),
    ("x == 3", VALUE),
    ("0 < x < 3", VALUE),
    ("x if x > 0 else y", VALUE),
    ("x", VALUE),
    ("a[0]", VALUE),
    ("[v * 2 for v in a]", VALUE),
    ("f\"{x}\"", VALUE),
    ("a.sorted.sort()", "一時的な値を書き換えているため、`sort`の結果はどこにも残りません"),
    ("double", "関数`double`は呼び出されていません"),
]

# 副作用があるか、結果を使うか、結果を明示して捨てる文
QUIET = [
    "a.pop()", "a.sort()", "a.append(1)", "a <- 4", "a.sort_by(v => -v)", "a[0]<->a[1]",
    "d.remove(1)", "d.erase(1)", "d[1].pop()", "d[1].append(3)", "d[1].sort()", "d[2] += [1]",
    "st.add(1)", "st.remove(1)", "q.push_back(1)", "q.pop_front()", "h.push(1)", "h.pop()",
    "u.merge(0, 1)", "u.same(0, 1)", "chmin(x, y)", "chmax(x, y)",
    "shout(x)", "count_up()", "fill(a)", "forward(a)", "swap_first(a)", "relax(a)", "store(d)",
    "gr = [[1]]\nclear(gr)", "leave(x)", "node.bump()", "grid.put(0, 5)", "fib(10)", "add(1, 2)",
    "a.map(v => shout(v))", "a.map(v => count_up())", "[a.pop() for _i in 1]",
    "a.sorted.pop()", "_ = a.sorted", "b = a.sorted\nprint(b)", "print(a.sorted)",
    "_ = iota(3)", "b = (0..3).to_array\nprint(b)", "print(iota(1, 3))",
    "print(double(x), x + 1)", "if a.sorted == a:\n    print(1)", "while x < 0:\n    x += 1",
    "\"コメント代わりの文字列\"", "in", "eprint(\"e\")", "debug(a)", "exit(0)",
]

# (本文, 適用できる修正案の題, 適用後の文)
FIXES = [
    ("a = [2, 1]\na.sorted\nprint(a)\n",
     ["`a = ` を付けて結果を代入する", "`_ = ` を付けて明示的に捨てる"],
     ["a = [2, 1]\na = a.sorted\nprint(a)\n", "a = [2, 1]\n_ = a.sorted\nprint(a)\n"]),
    ("s = \"é🎉\"; s.upper\nprint(s)\n",
     ["`s = ` を付けて結果を代入する", "`_ = ` を付けて明示的に捨てる"],
     ["s = \"é🎉\"; s = s.upper\nprint(s)\n", "s = \"é🎉\"; _ = s.upper\nprint(s)\n"]),
    # 型が違う結果は代入の案を出さない
    ("a = [2, 1]\na.len\nprint(a)\n", ["`_ = ` を付けて明示的に捨てる"],
     ["a = [2, 1]\n_ = a.len\nprint(a)\n"]),
    # 無印の引数へは代入できない
    ("def f(a: [int]):\n    a.sorted\nf([1])\n", ["`_ = ` を付けて明示的に捨てる"],
     ["def f(a: [int]):\n    _ = a.sorted\nf([1])\n"]),
    # `_` の型が合わなければ `_ =` の案は出さない
    ("a = [2, 1]\n_ = a.len\na.sorted\nprint(a)\n", ["`a = ` を付けて結果を代入する"],
     ["a = [2, 1]\n_ = a.len\na = a.sorted\nprint(a)\n"]),
    ("def f():\n    print(1)\nf\n", ["`()` を付けて呼び出す"], ["def f():\n    print(1)\nf()\n"]),
]


def unused(diagnostics):
    return [d for d in diagnostics if any(mark in d["message"] for mark in MARKS)]


class Session:
    def __init__(self, client):
        self.client = client
        self.version = 0

    def check(self, text):
        self.version += 1
        if self.version == 1:
            self.client.open(URI, text, 1)
        else:
            self.client.change(URI, text, self.version)
        return self.client.wait_diagnostics(URI)["diagnostics"]


for encoding in ("utf-8", "utf-16"):
    with LspClient([encoding]) as client:
        session = Session(client)

        # 効果の無い文は 1 つずつ警告し、範囲は文の全体
        source = HEAD + "".join(f"s = \"日本🎉\"; {statement}\n" for statement, _ in WARN)
        diagnostics = session.check(source)
        assert not [d for d in diagnostics if d["severity"] == 1], diagnostics
        found = unused(diagnostics)
        first = HEAD.count("\n")
        got = {d["range"]["start"]["line"] - first: d for d in found}
        for number, (statement, message) in enumerate(WARN):
            d = got.pop(number, None)
            assert d is not None, (statement, "警告がありません")
            assert d["severity"] == 2 and d["message"] == message, (statement, d)
            before = "s = \"日本🎉\"; "
            assert d["range"]["start"]["character"] == col_units(before, encoding), (statement, d)
            assert d["range"]["end"] == {"line": first + number,
                                         "character": col_units(before + statement, encoding)}, (statement, d)
        assert not got, got

        for statement in QUIET:
            diagnostics = session.check(HEAD + statement + "\n")
            assert not [d for d in diagnostics if d["severity"] == 1], (statement, diagnostics)
            assert unused(diagnostics) == [], (statement, unused(diagnostics))

        # 局所 def、実体化する関数、捨てた結果を使う末尾の式
        for source, messages in [
            ("def main():\n    def twice(v: int) -> int:\n        return v * 2\n    twice(1)\n",
             [function("twice")]),
            ("def main():\n    c = 0\n    def tick() -> int:\n        rw c\n        c += 1\n"
             "        return c\n    tick()\n    print(c)\n", []),
            ("def use(v):\n    v.sorted\nuse([1])\nuse([\"a\"])\n", [method("sorted")]),
            # 実体化の片方で効果があれば警告しない
            ("class P:\n    def get(ro self) -> int:\n        print(1)\n        return 1\n"
             "class Q:\n    def get(ro self) -> int:\n        return 1\n"
             "def use(v):\n    v.get()\nuse(P())\nuse(Q())\n", []),
            ("def f(x: int) -> int:\n    x + 1\n    return x\nprint(f(1))\n", [VALUE]),
        ]:
            diagnostics = session.check(source)
            assert not [d for d in diagnostics if d["severity"] == 1], (source, diagnostics)
            assert [d["message"] for d in unused(diagnostics)] == messages, (source, diagnostics)

        # エラーのある文には重ねない
        diagnostics = session.check("def f() -> int:\n    return 1\nf() + zz\nf()\n")
        assert [d["range"]["start"]["line"] for d in unused(diagnostics)] == [3], diagnostics

        # 型エラーのある関数は効果が分からないので、呼び出しを警告しない
        diagnostics = session.check(
            "def f(a: [int]) -> int:\n    a.append(1)\n    return 1\n"
            "def g() -> int:\n    return 2\nf([1])\ng()\n")
        assert [d["range"]["start"]["line"] for d in unused(diagnostics)] == [6], diagnostics

        for source, titles, expected in FIXES:
            for index, title in enumerate(titles):
                diagnostics = session.check(source)
                [target] = unused(diagnostics)
                reply = client.request("textDocument/codeAction", {
                    "textDocument": {"uri": URI}, "range": target["range"],
                    "context": {"diagnostics": [target]}})
                actions = reply["result"]
                assert [a["title"] for a in actions] == titles, (source, actions)
                fixed = apply_edits(source, actions[index]["edit"]["changes"][URI], encoding)
                assert fixed == expected[index], (title, fixed)
                after = session.check(fixed)
                assert not unused(after) and not [d for d in after if d["severity"] == 1], (fixed, after)

print("lsp unused return: passed")
