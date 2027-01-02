#!/usr/bin/env python3
"""補完: ドット後のメソッド・フィールドと、識別子。

本文の印 ‸ の位置で補完し、utf-8 と utf-16 の両方で確かめる。書きかけの本文は
構文として壊れていることが多いので、その形を中心に並べる。
"""
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from lsp_client import LspClient, col_units, mark

URI = "file:///tmp/spell-lsp-completion.sp"
CLASS = '''class P:
    x: int
    _hidden: int
    def __init__(self):
        self.x = 1
        self._hidden = 2
    #[doc("原点からの距離の 2 乗。\\n2 行目")]
    def norm(ro self) -> int:
        return self.x * self.x
    def move(rw self, dx: int):
        self.x += dx
'''

# (名前, 本文, あるべき名前, あってはならない名前)
MEMBERS = [
    ("array", "a = read_ints(3)\na.so‸\n", {"sort", "sorted", "sort_by", "len", "sum", "append"}, {"__add__"}),
    ("str", 's = "abc"\nprint(s.l‸)\n', {"len", "split", "lower"}, {"sorted", "_chars"}),
    ("int", "n = 5\nn.‸\n", {"popcount", "bit", "ctz"}, {"len"}),
    ("range", "n = 5\n(0..n).‸\n", {"to_array", "rev", "step"}, {"sorted"}),
    ("range-to-array", "a = (0..3).rev.to_array\na.‸\n", {"sorted", "sorted_by", "len"}, {"step"}),
    ("class", CLASS + "p = P()\np.‸\n", {"x", "norm", "move"}, {"_hidden", "__init__"}),
    ("inside-class", CLASS + "    def peek(ro self) -> int:\n        return self.‸\n",
     {"x", "_hidden", "norm"}, set()),
    ("deque", "q = Deque<int>()\nq.‸\n", {"push_back", "pop_front", "len"}, {"factory", "_data"}),
    ("dict-value", 'd = Dict<str, [int]>()\nd["a"].‸\n', {"append", "sum"}, {"get"}),
    ("method-chain", 'a = ["a b"]\na.map(s => s.split(" "))[0].‸\n', {"sorted", "append"}, {"split"}),
    ("property-chain", "a = [1, 2]\n(a.sorted.len).‸\n", {"popcount", "ctz"}, {"sorted"}),
    ("for-header", "a = [[1]]\nfor row in a:\n    for x in row.‸\n        print(x)\n", {"sorted"}, set()),
    ("for-header-without-body", "a = [1]\nfor x in a.‸\n", {"sorted"}, set()),
    ("if-header-brace", "a = [1]\nif true {\n    a.‸\n}\n", {"sorted"}, set()),
    ("unclosed-calls", "a = [1]\nb = [a]\nprint(len(b), max(b[0].‸\n", {"sorted"}, set()),
    ("next-line-is-call", "a = [1]\nb = a.‸\nprint(b)\n", {"sorted"}, set()),
    ("lambda", "a = [[1]]\nprint(a.map(x => x.‸))\n", {"sorted"}, set()),
    ("placeholder-lambda", "a = [[1]]\nprint(a.map(_.‸))\n", {"sorted"}, set()),
    ("fstring", 's = "a"\nprint(f"{s.‸\n', {"len", "split"}, set()),
    ("type-error-elsewhere", 'z: int = "x"\ns = "a"\ns.‸\n', {"split"}, set()),
    ("template-function", "def f(v):\n    v.‸\nf([1])\n", {"sorted"}, set()),
    ("uninstantiated-class", "class Box<T>:\n    items: [T]\n    def __init__(self, v: T):\n"
     "        self.items = [v]\n    def f(self):\n        self.items.‸\n", {"sorted"}, set()),
    ("enum", "enum Color: Red | Green\nc = Color.‸\n", {"Red", "Green"}, set()),
]
# 補完しない位置
NOTHING = [
    ("float-literal", "x = 1.‸\n"),
    ("string", 's = "a.‸"\n'),
    ("comment", "a = [1]\n# a.‸\n"),
    ("def-name", "def ab‸\n"),
    ("unknown-receiver", "def f(v):\n    v.‸\n"),
]

IDENTIFIERS = [
    ("locals", '''total = 0
def helper(n: int) -> int:
    return n
def solve(count: int):
    inner = 1
    if inner > 0:
        hidden = 2
    for i in count:
        deep = i
        x = ‸
    after = 3
def other():
    foreign = 1
''', {"total", "helper", "other", "solve", "count", "inner", "i", "deep"},
     {"hidden", "after", "foreign", "x"}),
    ("toplevel", '''total = 0
if total == 0:
    blockvar = 1
for k in 3:
    loopvar = k
squares = [w * w for w in 4]
def f(q: int):
    local = q
result = t‸
later = 2
''', {"total", "squares", "f"}, {"blockvar", "k", "loopvar", "w", "q", "local", "result", "later"}),
    ("comprehension", "data = [1, 2]\nr = [‸ for w in data]\n", {"data", "w"}, set()),
    ("only-bindings", "print(undefined_name)\nknown = 1; print(‸)\n", {"known"}, {"undefined_name"}),
    ("lambda-binding", "f = (v: int) =>:\n    print(‸)\n", {"v"}, set()),
    ("lambda-outside", "print(([1].map(v => v + 1)), ‸)\n", set(), {"v"}),
    ("inline-braces", "def f() {\n    if true { other_block = 1 }\n"
     "    if false { local = 1; print(‸) }\n}\n", {"local"}, {"other_block"}),
    ("brace-blocks", "def g(p: int) {\n    if p > 0 {\n        a1 = 1\n    }\n    b1 = 2\n    ‸\n}\n",
     {"p", "b1", "g"}, {"a1"}),
    ("local-def", "base = 1\ndef run():\n    sq = x => x * x\n    def inner(y: int) -> int:\n"
     "        return y + 1\n    h‸\n", {"base", "sq", "inner", "run"}, {"x", "y"}),
    ("global-defined-later", "def f() -> int:\n    return ‸\nlimit = 10\n", {"limit", "f"}, set()),
    ("classes", "class P:\n    x: int\nenum Color: Red | Blue\ntype Id = int\n‸\n",
     {"P", "Color", "Red", "Blue", "Id"}, {"x"}),
]
ALWAYS = {"print", "max", "gcd", "iota", "read_ints", "Dict", "Deque", "DSU", "for", "def", "rw", "INF"}


def complete(client, source, encoding, version, trigger=None):
    text, line, col = mark(source, encoding)
    client.open(URI, text, version)
    result = client.completion(URI, line, col, trigger)
    assert result["isIncomplete"] is False, result
    items = {item["label"]: item for item in result["items"]}
    assert len(items) == len(result["items"]), "候補が重複しています"
    for item in result["items"]:
        edit = item["textEdit"]["range"]
        assert edit["end"]["line"] == line and edit["end"]["character"] >= col, item
        assert edit["start"]["line"] == line and edit["start"]["character"] <= col, item
    return items


for encoding in ("utf-8", "utf-16"):
    with LspClient([encoding]) as client:
        capability = client.init["result"]["capabilities"]["completionProvider"]
        assert capability["triggerCharacters"] == ["."], capability
        version = 0
        for name, source, present, absent in MEMBERS:
            version += 1
            items = complete(client, source, encoding, version, ".")
            assert present <= set(items), (name, present - set(items), sorted(items))
            assert not absent & set(items), (name, absent & set(items))
        for name, source in NOTHING:
            version += 1
            assert complete(client, source, encoding, version) == {}, name
        for name, source, present, absent in IDENTIFIERS:
            version += 1
            items = complete(client, source, encoding, version)
            present = present | ALWAYS
            assert present <= set(items), (name, present - set(items))
            assert not absent & set(items), (name, absent & set(items))
            assert not [label for label in items if label.startswith("_")], (name, items)

        # 署名と #[doc] の 1 行目、挿入する形
        items = complete(client, CLASS + "p = P()\np.‸\n", encoding, 100, ".")
        assert items["norm"]["detail"] == "def norm(ro self) -> int", items["norm"]
        assert items["norm"]["documentation"]["value"] == "原点からの距離の 2 乗。", items["norm"]
        assert items["norm"]["textEdit"]["newText"] == "norm()", items["norm"]
        assert items["move"]["textEdit"]["newText"] == "move(", items["move"]
        assert items["x"]["detail"] == "x: int" and items["x"]["kind"] == 5, items["x"]
        items = complete(client, 's = "a"\ns.‸\n', encoding, 101, ".")
        assert items["len"]["textEdit"]["newText"] == "len" and items["len"]["kind"] == 10, items["len"]
        assert items["split"]["textEdit"]["newText"] == "split(", items["split"]
        items = complete(client, "a = [1]\na.so‸\n", encoding, 102)
        assert items["sorted"]["detail"] == "def sorted(ro self) -> [T]", items["sorted"]
        assert items["sorted"]["textEdit"]["newText"] == "sorted", items["sorted"]
        assert "昇順" in items["sorted"]["documentation"]["value"], items["sorted"]
        assert items["append"]["textEdit"]["newText"] == "append(", items["append"]
        # 後ろに `(` があれば名前だけを入れる
        items = complete(client, "a = [1]\na.so‸()\n", encoding, 103)
        assert items["sort"]["textEdit"]["newText"] == "sort", items["sort"]
        items = complete(client, "a = [1]\na.so‸rt ()\n", encoding, 106)
        assert items["sort"]["textEdit"] == {"newText": "sort", "range": {
            "start": {"line": 1, "character": 2}, "end": {"line": 1, "character": 6},
        }}, items["sort"]

        # 置き換える範囲の列は encoding の単位（非 BMP 文字より後ろ）
        items = complete(client, 'value = 1\nprint("🎉", val‸)\n', encoding, 104)
        start = col_units('print("🎉", ', encoding)
        assert items["value"]["textEdit"]["range"]["start"] == {"line": 1, "character": start}, items["value"]
        items = complete(client, 'a = [1]\nprint("🎉", a.so‸)\n', encoding, 105, ".")
        start = col_units('print("🎉", a.', encoding)
        assert items["sorted"]["textEdit"]["range"]["start"] == {"line": 1, "character": start}

# 入力途中の本文でも、すべての要求に応答が返りサーバーが生きている
PROGRAM = '''class P:
    x: int
    def __init__(self, x: int):
        self.x = x
def bump(rw a: [int], n: int):
    for i, v in a.enum:
        a[i] = v + n
a = [3, 1, 2]
bump(a, P(2).x)
print(f"{a.sorted[0]}", [w for w in a if w > 0].sum(), "s".len, max(1, 2))
d = Dict<str, int>(); d["k"] = a.map(x => x * 2).sum
'''
cuts = [i for i, ch in enumerate(PROGRAM) if ch in " .([{,:=\n\"<"][::2]
with LspClient(["utf-8"]) as client:
    for version, cut in enumerate(cuts, 1):
        text, line, col = mark(PROGRAM[:cut + 1] + "‸", "utf-8")
        client.open(URI, text, version)
        assert isinstance(client.completion(URI, line, col)["items"], list), cut
        client.signature_help(URI, line, col)
        client.hover(URI, line, max(col - 1, 0))
        client.semantic_tokens(URI)
    assert client.proc.poll() is None

print("lsp completion: %d member, %d identifier cases, %d truncated documents passed"
      % (len(MEMBERS), len(IDENTIFIERS), len(cuts)))
