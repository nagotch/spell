#!/usr/bin/env python3
"""計算量の codeLens。

`def` ごとに最悪計算量の要約を出し、内訳はコマンドで見られる。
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

print("lsp codelens: passed")
