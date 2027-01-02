#!/usr/bin/env python3
"""シグネチャヘルプ: 呼び出しの署名と、いま入力している引数の位置。"""
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from lsp_client import LspClient, mark

URI = "file:///tmp/spell-lsp-signature.sp"

# (名前, 本文, 選ばれる署名, その中の強調する引数)
CASES = [
    ("rw", "def bump(rw a: [int]):\n    a[0] += 1\nx = [1]\nbump(‸\n", "def bump(rw a: [int])", "rw a: [int]"),
    ("ro", "def size(ro a: [int]) -> int:\n    return a.len\nsize(‸\n", "def size(ro a: [int]) -> int", "ro a: [int]"),
    ("second-argument", "def add(a: int, b: int) -> int:\n    return a + b\nprint(add(1, ‸))\n",
     "def add(a: int, b: int) -> int", "b: int"),
    ("method", "q = Deque<int>()\nq.push_back(‸\n", "def Deque.push_back(v: int)", "v: int"),
    ("array-builtin", "a = [1]\na.append(‸\n", "def array.append(v) -> int", "v"),
    ("array-method", "a = [1]\na.map(‸\n", "def array.map(f: fn(T) -> U) -> [U]", "f: fn(T) -> U"),
    ("array-sum", "a = [1]\na.sum(‸\n", "def array.sum(f: fn(T) -> U) -> U", "f: fn(T) -> U"),
    ("array-map-indexed", "a = [1]\na.map((i, x) => ‸\n", "def array.map(f: fn(int, T) -> U) -> [U]",
     "f: fn(int, T) -> U"),
    ("array-filter-indexed", "a = [1]\na.filter((i, x) => i > ‸\n",
     "def array.filter(pred: fn(int, T) -> bool) -> [T]", "pred: fn(int, T) -> bool"),
    ("array-sum-indexed", "a = [1]\na.sum((i, x) => ‸\n", "def array.sum(f: fn(int, T) -> U) -> U",
     "f: fn(int, T) -> U"),
    ("array-any-one-arg", "a = [1]\na.any((x) => ‸\n", "def array.any(pred: fn(T) -> bool) -> bool",
     "pred: fn(T) -> bool"),
    ("variadic", "x = max(1, 2, 3, ‸\n", "max(a, b, ...)", "..."),
    ("named", "print(1, 2, end=‸\n", 'print(x, ..., sep=" ", end="\\n")', 'end="\\n"'),
    ("named-separator", "print(1, sep=‸\n", 'print(x, ..., sep=" ", end="\\n")', 'sep=" "'),
    ("method-chain", "a = [[1]]\na.map(v => v.sorted)[0].append(‸\n", "def array.append(v) -> int", "v"),
    ("constructor", "class P:\n    def __init__(self, x: int, y: str):\n        pass\np = P(1, ‸\n",
     "def P.__init__(x: int, y: str)", "y: str"),
    ("overload", "class A:\n    def f(self, x: int):\n        pass\n    def f(self, x: int, y: int):\n"
     "        pass\na = A()\na.f(1, ‸\n", "def A.f(x: int, y: int)", "y: int"),
    ("lambda", "sq = (x: int, y: int) => x * y\nsq(2, ‸\n", "def sq(x: int, y: int) -> int", "y: int"),
    ("local-def", "def run():\n    def add(rw a: [int], ro b: [int]):\n        a.append(b[0])\n"
     "    xs = [1]\n    add(xs, ‸\n", "def add(rw a: [int], ro b: [int])", "ro b: [int]"),
    ("grouping-inside-call", "def f(a: int, b: int):\n    pass\nf((1 + ‸\n", "def f(a: int, b: int)", "a: int"),
    ("if-header", "def ok(n: int) -> bool:\n    return true\nif ok(‸\n", "def ok(n: int) -> bool", "n: int"),
    ("commas-in-type-arguments", "def f(d: Dict<str, int>, n: int):\n    pass\nf(Dict<str, int>(), ‸\n",
     "def f(d: Dict<str, int>, n: int)", "n: int"),
    ("comma-in-string", 'def f(s: str, n: int):\n    pass\nf("a, b", ‸\n', "def f(s: str, n: int)", "n: int"),
    ("comma-in-interpolation", 'def f(s: str, n: int):\n    pass\nf(f"{max(1, 2)}", ‸\n',
     "def f(s: str, n: int)", "n: int"),
    ("std", "x = gcd(4, ‸\n", "def gcd(a: int, b: int) -> int", "b: int"),
    ("std-iota", "x = iota(‸\n", "def iota(n: int) -> [int]", "n: int"),
    ("std-iota-range", "x = iota(1, ‸\n", "def iota(l: int, r: int) -> [int]", "r: int"),
    ("std-constructor", "q = Heap<int>(‸\n", "Heap<T>(key: fn(T) -> U)", "key: fn(T) -> U"),
    ("no-parameters", "q = Deque<int>(‸\n", "Deque<T>()", None),
    ("class-without-init", "class Q:\n    x: int\np = Q(‸\n", "Q()", None),
    ("closed-inner-call", "def f(a: int, b: int):\n    pass\nf(max(1, 2), ‸)\n", "def f(a: int, b: int)", "b: int"),
]
NOTHING = [
    ("grouping", "x = (1 + ‸\n"),
    ("closed", "def f(a: int):\n    pass\nf(1) ‸\n"),
    ("definition", "def f(‸\n"),
    ("undefined", "nothing_here(‸\n"),
    ("out-of-scope", "def run():\n    f = (n: int) => n + 1\nf(‸\n"),
    ("keyword", "if (‸\n"),
]

for encoding in ("utf-8", "utf-16"):
    with LspClient([encoding], signature_offsets=True) as client:
        capability = client.init["result"]["capabilities"]["signatureHelpProvider"]
        assert capability["triggerCharacters"] == ["(", ","], capability
        version = 0
        for name, source, label, parameter in CASES:
            version += 1
            text, line, col = mark(source, encoding)
            client.open(URI, text, version)
            result = client.signature_help(URI, line, col)
            assert result is not None, (name, "応答がありません")
            signature = result["signatures"][result["activeSignature"]]
            assert signature["label"] == label, (name, result)
            if parameter is None:
                assert signature["parameters"] == [], (name, result)
            else:
                begin, end = signature["parameters"][result["activeParameter"]]["label"]
                assert signature["label"][begin:end] == parameter, (name, result)
        for name, source in NOTHING:
            version += 1
            text, line, col = mark(source, encoding)
            client.open(URI, text, version)
            assert client.signature_help(URI, line, col) is None, name

        # #[doc] を添える
        text, line, col = mark('#[doc("1 を足す")]\ndef inc(n: int) -> int:\n    return n + 1\ninc(‸\n', encoding)
        client.open(URI, text, 100)
        result = client.signature_help(URI, line, col)
        assert result["signatures"][0]["documentation"]["value"] == "1 を足す", result

with LspClient() as client:
    source, line, col = mark('print("🎉", end=‸\n', "utf-16")
    client.open(URI, source)
    result = client.signature_help(URI, line, col)
    assert result["signatures"][0]["parameters"][result["activeParameter"]]["label"] == 'end="\\n"', result

print("lsp signature: %d cases passed" % (len(CASES) + len(NOTHING)))
