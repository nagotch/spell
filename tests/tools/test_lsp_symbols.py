#!/usr/bin/env python3
"""ドキュメントシンボル（アウトライン）。

型エラーや入力途中の構文エラーがあっても宣言の一覧を返し、範囲が入れ子に
なること、解析の子プロセスを起こさないことを確かめる。
"""
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from lsp_client import LspClient, position_offset

URI = "file:///tmp/spell-lsp-symbols.sp"

SOURCE = '''# 見出し
type Grid = [[int]]
value class P:
    x: int
    y: int = 0
class Stack<T>:
    private data: [T]
    def __init__(self):
        self.data = []
    def put(self, v: T): self.data.append(v)
    if 1 == 1:
        extra: int
enum Shape:
    | Dot(int)
    | Line((int, int), str)
    # コメント
enum E: | A | B
total = 0; other = 1
s = "😀 def fake():"; after = 2
n, m = in
a- = in[n]
w: float = in
for i in 3:
    inner = i
if total == 0:
    pass
total += 1
#[memo] def fib(n: int) -> int:
    rw total
    def local(x):
        return "def fake(" + x
    return n
:col(n):
    return n
def brace(a: int,
          b: int) -> (int, int) {
return (a, b)
}
class B { x: int; def f(self) -> int { return self.x } }
/* def hidden():
   pass */
def broken(
def last():
    y = 1
'''

# (名前, 種類, 開始行, 終了行, 子)
CLASS, METHOD, FIELD, CONSTRUCTOR, ENUM, FUNCTION, VARIABLE = 5, 6, 8, 9, 10, 12, 13
MEMBER, STRUCT, ALIAS = 22, 23, 26
EXPECTED = [
    ("Grid", ALIAS, 1, 1, []),
    ("P", STRUCT, 2, 4, [("x", FIELD, 3, 3, []), ("y", FIELD, 4, 4, [])]),
    ("Stack", CLASS, 5, 11, [
        ("data", FIELD, 6, 6, []), ("__init__", CONSTRUCTOR, 7, 8, []),
        ("put", METHOD, 9, 9, []), ("extra", FIELD, 11, 11, [])]),
    ("Shape", ENUM, 12, 14, [("Dot", MEMBER, 13, 13, []), ("Line", MEMBER, 14, 14, [])]),
    ("E", ENUM, 16, 16, [("A", MEMBER, 16, 16, []), ("B", MEMBER, 16, 16, [])]),
    ("total", VARIABLE, 17, 17, []),
    ("other", VARIABLE, 17, 17, []),
    ("s", VARIABLE, 18, 18, []),
    ("after", VARIABLE, 18, 18, []),
    ("n", VARIABLE, 19, 19, []),
    ("m", VARIABLE, 19, 19, []),
    ("a", VARIABLE, 20, 20, []),
    ("w", VARIABLE, 21, 21, []),
    ("fib", FUNCTION, 27, 31, [("local", FUNCTION, 29, 30, [])]),
    ("col", FUNCTION, 32, 33, []),
    ("brace", FUNCTION, 34, 37, []),
    ("B", CLASS, 38, 38, [("x", FIELD, 38, 38, []), ("f", METHOD, 38, 38, [])]),
    ("broken", FUNCTION, 41, 41, []),
    ("last", FUNCTION, 42, 43, []),
]
TREE = {"textDocument": {"documentSymbol": {"hierarchicalDocumentSymbolSupport": True}}}


def symbols(client, uri=URI):
    return client.request("textDocument/documentSymbol", {"textDocument": {"uri": uri}})["result"]


def shape(found):
    return [(s["name"], s["kind"], s["range"]["start"]["line"], s["range"]["end"]["line"],
             shape(s["children"])) for s in found]


def check_ranges(text, found, encoding, outer):
    """選択範囲が名前を指し、宣言の範囲が外側に収まること。"""
    for symbol in found:
        start, end = (position_offset(text, symbol["range"][k], encoding) for k in ("start", "end"))
        name = [position_offset(text, symbol["selectionRange"][k], encoding)
                for k in ("start", "end")]
        assert outer[0] <= start <= name[0] < name[1] <= end <= outer[1], (symbol["name"], outer)
        assert text[name[0]:name[1]] == symbol["name"], (symbol, text[name[0]:name[1]])
        check_ranges(text, symbol["children"], encoding, (start, end))


for encoding in ("utf-8", "utf-16"):
    with LspClient([encoding], capabilities=TREE) as client:
        assert client.init["result"]["capabilities"]["documentSymbolProvider"] is True
        client.open_and_check(URI, SOURCE)
        faults = client.child_faults()
        found = symbols(client)
        assert shape(found) == EXPECTED, shape(found)
        check_ranges(SOURCE, found, encoding, (0, len(SOURCE)))
        by_name = {s["name"]: s for s in found}
        assert by_name["brace"]["detail"] == "(a: int, b: int) -> (int, int)"
        assert by_name["P"]["children"][1]["detail"] == "int = 0"
        assert client.child_faults() == faults, "アウトラインのために fork しています"

        # 型エラーと構文エラーがあっても返す
        for version, broken in enumerate((
                "def f() -> int:\n    return \"x\"\nprint(f() + nothing)\n",
                "def f():\n    x = (1 +\n"), 2):
            client.change(URI, broken, version)
            assert [s["name"] for s in symbols(client)] == ["f"], broken

        # 入力途中のどの本文でも落ちず、範囲が壊れない
        for stop in range(0, len(SOURCE), 7):
            text = SOURCE[:stop]
            client.change(URI, text, 100 + stop)
            check_ranges(text, symbols(client), encoding, (0, len(text)))

        assert symbols(client, "file:///tmp/not-open.sp") is None

# 階層に対応しないクライアントには平らな一覧
with LspClient(["utf-8"]) as client:
    client.open_and_check(URI, SOURCE)
    found = symbols(client)
    assert all(s["location"]["uri"] == URI for s in found)
    by_name = {s["name"]: s for s in found}
    assert by_name["local"]["containerName"] == "fib"
    assert by_name["__init__"]["containerName"] == "Stack"
    assert "containerName" not in by_name["total"]

print("lsp symbols: passed")
