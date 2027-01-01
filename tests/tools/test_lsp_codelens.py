#!/usr/bin/env python3
"""計算量の codeLens。

`def` ごとに最悪計算量の要約を出し、内訳はコマンドで見られる。
トップレベル実行文のある文書には、ファイル全体の要約も出す。
"""
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from lsp_client import LspClient, position_offset

URI = "file:///tmp/spell-lsp-codelens.sp"

SOURCE = """\
# 😀 日本語の行
class Grid:
    n: int
    def __init__(self, n: int):
        self.n = n

def pairs(n: int) -> int:
    total = 0
    for i in n:
        for j in i:
            total += j
    return total

def sorted_copy(a):
    return a.sorted

def never(a):
    return a

def main():
    def inner(k: int):
        for i in k:
            print(i)
    g = Grid(3)
    inner(g.n)
    n = in
    print(pairs(n), sorted_copy([n]))
"""

UNKNOWN = "計算量は未推定（呼び出しがなく引数の型が決まりません）"


# ファイル全体の lens。(本文, [(行, 列, 見出し)])。行と列は 0 始まり
FILE_CASES = {
    # トップレベル直書きのみ
    "top": (">> n\ni@n:\n    j@n:\n        print(i + j)\n",
            [(0, 0, "全体: 最悪 O(B(stdin) + n^2)")]),
    # def と混在: def の lens に加え、最初のトップレベル文の行に全体
    "mixed": ("# 😀 日本語の行\ndef work(n: int):\n    for i in n:\n        print(i)\n\n"
              ">> n\nfor _ in n:\n    work(n)\n",
              [(1, 4, "最悪 O(n)"), (5, 0, "全体: 最悪 O(B(stdin) + n^2)")]),
    # 定義より前のトップレベル文と、字下げしたブロックの中の文
    "before": ("a()\ndef a():\n    print(1)\n",
               [(0, 0, "全体: 最悪 O(1)"), (1, 4, "最悪 O(1)")]),
    "brace": ("def a():\n    print(1)\n{\n    a()\n}\n",
              [(0, 4, "最悪 O(1)"), (3, 4, "全体: 最悪 O(1)")]),
    # def main だけなら、main の lens が全体を表すので重ねない
    "main only": ("def main():\n    >> n\n    for i in n:\n        print(i)\n",
                  [(0, 4, "最悪 O(B(stdin) + n)")]),
    "main and global": ("LIMIT = 3\ndef main():\n    for i in LIMIT:\n        print(i)\n",
                        [(0, 0, "全体: 最悪 O(1)"), (1, 4, "最悪 O(1)")]),
    # 定義だけのファイルには出さない
    "library": ("import std.ds\ntype V = [int]\nenum E:\n    | A | B\n"
                "value class P:\n    x: int\ndef f(n: int):\n    return n\n",
                [(6, 4, "最悪 O(1)")]),
    "comments only": ("# 何も実行しない\n", []),
    # `@@` の上は 1 ケース分、全体はケース数を掛ける
    "testcase": ("@@\nn = in\nfor i in n:\n    print(i)\n",
                 [(0, 0, "ケースごと: 最悪 O(B(stdin) + n)"),
                  (0, 0, "全体: 最悪 O(B(stdin) + in@1 * n)")]),
    "unknown": ("f = x => x + 1\nprint(f(1))\n",
                [(0, 0, "全体: 未推定（2行 呼び出し先または組み込み操作の費用）/ それ以外 O(1)")]),
    "partial while": (
        ">> n where(1 <= n <= 100000)\n"
        "for i in n:\n    for j in n:\n        0\n"
        "i = 0\nwhile i < n:\n    if i % 2 == 0: continue\n    i += 1\n",
        [(0, 0, "全体: 未推定（6行 while の回数）/ それ以外 O(B(stdin) + n^2)")]),
    "proven while": (
        ">> n where(1 <= n <= 100000)\n"
        "for i in n:\n    for j in n:\n        0\n"
        "i = 0\nwhile i < n:\n    i += 1\n",
        [(0, 0, "全体: 最悪 O(B(stdin) + n^2)")]),
    "callee unknown": (
        "def work(n: int):\n    while n > 0:\n        0\nwork(2)\n",
        [(0, 4, "未推定（2行 while の回数）/ それ以外 O(1)"),
         (3, 0, "全体: 未推定（呼び出し先 work の2行 while の回数）/ それ以外 O(1)")]),
    "assumption": (
        "def work(w: int, W: int):\n    for j in w..=W: print(j)\n"
        ">> w W\nwork(w, W)\n",
        [(0, 4, "仮定付き O(W)（仮定あり）"),
         (2, 0, "全体: 仮定付き O(B(stdin) + W)（仮定あり）")]),
    "hash vs append": (
        "def hash(n: int):\n    d = Dict<int, int>()\n    for i in n: d[i] = i\n"
        "def array(n: int):\n    a: [int] = []\n    for i in n: a <- i\n",
        [(0, 4, "期待 O(n)"), (3, 4, "最悪 O(n)")]),
}


def lenses(client, uri):
    reply = client.request("textDocument/codeLens", {"textDocument": {"uri": uri}})
    return reply["result"]


def named(client_lenses, encoding):
    result = {}
    for lens in client_lenses:
        start = position_offset(SOURCE, lens["range"]["start"], encoding)
        end = position_offset(SOURCE, lens["range"]["end"], encoding)
        name = SOURCE[start:end]
        assert name not in result, f"{name} の lens が 2 つあります"
        result[name] = lens["command"]
    return result


for encoding in ("utf-8", "utf-16"):
    with LspClient([encoding]) as client:
        capabilities = client.init["result"]["capabilities"]
        assert capabilities["codeLensProvider"] == {"resolveProvider": False}
        assert capabilities["executeCommandProvider"] == {"commands": ["spell.showComplexity"]}
        assert client.open_and_check(URI, SOURCE) == []
        faults = client.child_faults()
        found = named(lenses(client, URI), encoding)
        assert set(found) == {"__init__", "pairs", "sorted_copy", "never", "main", "inner"}, found
        assert found["pairs"]["title"] == "最悪 O(n^2)", found["pairs"]
        assert found["__init__"]["title"] == "最悪 O(1)"
        # 汎用関数は型の決まった実体で見積もり、呼ばれないものは理由を出す
        assert found["sorted_copy"]["title"] == "最悪 O(a.len)", found["sorted_copy"]
        assert found["never"]["title"] == UNKNOWN
        assert found["inner"]["title"] == "最悪 O(k)"
        for name, command in found.items():
            assert command["command"] == "spell.showComplexity"
            assert command["arguments"][0] == URI
        uri, line, detail = found["pairs"]["arguments"]
        assert line == 6 and "pairs（7行）  最悪 O(n^2)" in detail, (line, detail)
        assert "n = 入口の整数 n" in detail
        # ローカル def は内部名でなく書いた名前で報告する
        assert "inner（21行）" in found["inner"]["arguments"][2]

        # コマンドを実行すると内訳を showMessage で返す
        reply = client.request("workspace/executeCommand", {
            "command": "spell.showComplexity", "arguments": found["pairs"]["arguments"]})
        assert reply["result"] is None
        shown = [n for n in client.notifications if n.get("method") == "window/showMessage"]
        assert shown[-1]["params"] == {"type": 3, "message": detail}, shown
        reply = client.request("workspace/executeCommand", {"command": "spell.other"})
        assert reply["error"]["code"] == -32602
        assert client.child_faults() == faults, "キャッシュがあるのに fork しています"

        # 型エラーがあっても lens は返る。開いていない文書は空
        client.change(URI, SOURCE + "x: int = \"oops\"\n", 2)
        assert client.wait_diagnostics(URI)["diagnostics"]
        assert any(l["command"]["title"] == "最悪 O(n^2)" for l in lenses(client, URI))
        assert lenses(client, "file:///tmp/none.sp") == []

for encoding in ("utf-8", "utf-16"):
    with LspClient([encoding]) as client:
        for index, (name, (source, expected)) in enumerate(FILE_CASES.items()):
            uri = f"file:///tmp/spell-lsp-codelens-{index}.sp"
            client.open_and_check(uri, source)
            found = lenses(client, uri)
            got = sorted((l["range"]["start"]["line"], l["range"]["start"]["character"],
                          l["command"]["title"]) for l in found)
            assert got == sorted(expected), (name, got)
            for lens in found:
                _, line, detail = lens["command"]["arguments"]
                assert line == lens["range"]["start"]["line"]
                if name == "assumption":
                    assert "（仮定: 範囲の下端が 0 以上）" in detail, detail
                    command = lens["command"]
                    client.request("workspace/executeCommand", {
                        "command": command["command"], "arguments": command["arguments"]})
                    shown = [n for n in client.notifications if n.get("method") == "window/showMessage"]
                    assert shown[-1]["params"]["message"] == detail
                if lens["command"]["title"].startswith("全体"):
                    assert detail.startswith("ファイル全体の計算量"), (name, detail)
                    assert "プログラム全体の" in detail and "時間 (2 sec" in detail, (name, detail)
                    if name == "partial while":
                        assert "既知部分" in detail and "【警告】目安の上限 1e9 回を超過" in detail, detail
        # 内訳には、トップレベルから呼ぶ関数の本体も出る
        uri = "file:///tmp/spell-lsp-codelens-detail.sp"
        source = FILE_CASES["mixed"][0]
        client.open_and_check(uri, source)
        command = next(l["command"] for l in lenses(client, uri)
                       if l["command"]["title"].startswith("全体"))
        detail = command["arguments"][2]
        assert "O(B(stdin) + n^2) プログラム全体の最悪時間計算量" in detail, detail
        assert "呼び出し先 work の本体: 最悪 O(n)" in detail, detail
        client.request("workspace/executeCommand", {
            "command": "spell.showComplexity", "arguments": command["arguments"]})
        shown = [n for n in client.notifications if n.get("method") == "window/showMessage"]
        assert shown[-1]["params"]["message"] == detail

print("lsp codelens: passed")
