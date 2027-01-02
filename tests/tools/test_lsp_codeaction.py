#!/usr/bin/env python3
"""CodeAction（quickfix）。

コンパイラが診断に付けた修正案と、未使用変数の改名を、適用した本文を
もう一度解析して該当の診断が消えることまで確かめる。
"""
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from lsp_client import LspClient, apply_edits

URI = "file:///tmp/spell-lsp-codeaction.sp"


def actions(client, uri, diagnostic, only=None):
    context = {"diagnostics": [diagnostic]}
    if only is not None:
        context["only"] = only
    reply = client.request("textDocument/codeAction", {
        "textDocument": {"uri": uri}, "range": diagnostic["range"], "context": context})
    return reply["result"]


class Session:
    def __init__(self, client, encoding):
        self.client = client
        self.encoding = encoding
        self.version = 0

    def check(self, text):
        self.version += 1
        if self.version == 1:
            self.client.open(URI, text, 1)
        else:
            self.client.change(URI, text, self.version)
        return self.client.wait_diagnostics(URI)["diagnostics"]

    def fix(self, source, fragment, titles, expected=None, clean=True):
        """fragment を含む診断の修正案が titles どおりで、適用すると消えること。

        expected は各案を適用した本文。clean なら適用後に診断が 1 件も残らない。
        """
        results = []
        for index, title in enumerate(titles):
            diagnostics = self.check(source)
            target = next(d for d in diagnostics if fragment in d["message"])
            found = actions(self.client, URI, target)
            assert [a["title"] for a in found] == titles, (source, [a["title"] for a in found])
            action = found[index]
            assert action["kind"] == "quickfix"
            assert action["diagnostics"] == [target]
            fixed = apply_edits(source, action["edit"]["changes"][URI], self.encoding)
            if expected:
                assert fixed == expected[index], (title, fixed)
            after = self.check(fixed)
            assert not any(d["message"] == target["message"] for d in after), (fixed, after)
            if clean:
                assert after == [], (fixed, after)
            results.append(fixed)
        return results

    def none(self, source, fragment):
        diagnostics = self.check(source)
        target = next(d for d in diagnostics if fragment in d["message"])
        assert actions(self.client, URI, target) == [], source


def rw(name):
    return f"`rw {name}` を関数の先頭に追加"


def param(name):
    return f"仮引数を `rw {name}` にする"


def copy(name):
    return f"`{name} := {name}` を挿入（手元のコピーを書き換える）"


OUTER = "は書き換えられません（関数本体の先頭で"
ELEMENT = "の要素は書き換えられません"

for encoding in ("utf-8", "utf-16"):
    with LspClient([encoding]) as client:
        assert client.init["result"]["capabilities"]["codeActionProvider"] == {
            "codeActionKinds": ["quickfix"]}
        s = Session(client, encoding)

        # (1) 外の変数の書き換え: 本体の先頭へ rw を足す
        s.fix("cnt = 0\ndef f():\n    cnt += 1\nf()\nprint(cnt)\n", OUTER, [rw("cnt")],
              ["cnt = 0\ndef f():\n    rw cnt\n    cnt += 1\nf()\nprint(cnt)\n"])
        # 既にある rw の並びへ足す
        s.fix("a = [1]\nb = 0\ndef f():\n    rw b\n    b += 1\n    a.append(b)\nf()\nprint(a, b)\n",
              OUTER, [rw("a")],
              ["a = [1]\nb = 0\ndef f():\n    rw b, a\n    b += 1\n    a.append(b)\nf()\nprint(a, b)\n"])
        # 1 行で書いた本体（`:` と `{}`）は改行して足す
        s.fix("c = 0\ndef f(): c += 1\nf()\nprint(c)\n", OUTER, [rw("c")],
              ["c = 0\ndef f():\n    rw c\n    c += 1\nf()\nprint(c)\n"])
        s.fix("c = 0\ndef f() { c += 1 }\nf()\nprint(c)\n", OUTER, [rw("c")],
              ["c = 0\ndef f() {\n    rw c\n    c += 1 }\nf()\nprint(c)\n"])
        s.fix("c = 0\ndef f() {\n    c += 1\n}\nf()\nprint(c)\n", OUTER, [rw("c")])
        # ローカル def が外のローカルを書き換える。行にはマルチバイト文字
        s.fix('def main():\n    n = 0\n    def inner():\n        print("😀日本"); n += 1\n'
              '    inner()\n    print(n)\n', OUTER, [rw("n")],
              ['def main():\n    n = 0\n    def inner():\n        rw n\n        print("😀日本"); n += 1\n'
               '    inner()\n    print(n)\n'])
        # rw 引数へ外の変数を渡す
        s.fix("g = [1]\ndef bump(rw x: [int]):\n    x[0] += 1\ndef f():\n    bump(g)\nf()\nprint(g)\n",
              OUTER, [rw("g")])
        # 次の行の `if` の中の書き換えでも、関数の先頭へ足す
        s.fix("t = 0\ndef f(x: int):\n    if x > 0:\n        t += x\nf(1)\nprint(t)\n", OUTER, [rw("t")],
              ["t = 0\ndef f(x: int):\n    rw t\n    if x > 0:\n        t += x\nf(1)\nprint(t)\n"])

        # (2) 無印の引数の要素の書き換え: 2 案
        s.fix("def f(a: [int]):\n    a[0] = 2\n    print(a)\nxs = [1]\nf(xs)\n", ELEMENT,
              [param("a"), copy("a")],
              ["def f(rw a: [int]):\n    a[0] = 2\n    print(a)\nxs = [1]\nf(xs)\n",
               "def f(a: [int]):\n    a := a\n    a[0] = 2\n    print(a)\nxs = [1]\nf(xs)\n"])
        s.fix("def f(a: [int], b: int):\n    a.append(b)\n    print(a)\nxs = [1]\nf(xs, 2)\n", ELEMENT,
              [param("a"), copy("a")])
        s.fix("def f(a):\n    a.sort()\n    print(a)\nxs = [2, 1]\nf(xs)\n", ELEMENT,
              [param("a"), copy("a")])
        s.fix("def f(d: Dict<str, int>):\n    d[\"k\"] = 1\n    print(d.len)\nm = Dict<str, int>()\nf(m)\n",
              ELEMENT, [param("d"), copy("d")])
        # ループ変数への代入で書き戻す形
        s.fix("def f(a: [int]):\n    for x in a:\n        x += 1\n    print(a)\nxs = [1]\nf(xs)\n",
              "ループ変数への代入で要素を書き換えられません", [param("a"), copy("a")])
        # ローカル def の引数には rw を付けられないので、コピーの案だけ
        s.fix("def main():\n    def g(a: [int]):\n        a[0] = 1\n        print(a)\n    g([0])\n",
              ELEMENT, [copy("a")])
        # 参照クラスの引数では `:=` はコピーにならないので、rw の案だけ
        box = "class Box:\n    n: int\n    def __init__(self):\n        self.n = 0\n"
        s.fix(box + "def f(b: Box):\n    b.n = 1\nx = Box()\nf(x)\nprint(x.n)\n", ELEMENT,
              [param("b")])
        # ローカル def の参照クラス引数には、出せる案が無い
        s.none(box + "def main():\n    def g(b: Box):\n        b.n = 1\n    g(Box())\n", ELEMENT)
        # value class の引数はコピーになるので、配列と同じ 2 案
        point = "value class P:\n    x: int\n"
        s.fix(point + "def f(p: P):\n    p.x = 1\n    print(p.x)\nq = P(0)\nf(q)\nprint(q.x)\n",
              ELEMENT, [param("p"), copy("p")])

        # (3) 綴りの候補があるときの置換
        s.fix('count = 1\nprint("日本語", cuont)\n', "もしかして", ["`count` に置換"],
              ['count = 1\nprint("日本語", count)\n'])
        s.fix('def total(x: int) -> int:\n    return x\nprint("😀", totall(1))\n', "もしかして",
              ["`total` に置換"], ['def total(x: int) -> int:\n    return x\nprint("😀", total(1))\n'])
        # 候補が無い未定義には案を出さない
        s.none("print(zzzzzz)\n", "定義されていません")

        # (4) 未使用変数を `_name` にする。代入の出現もすべて変える
        s.fix("def f():\n    extra = 1\n    extra = 2\nf()\n", "使われていません",
              ["`extra` を `_extra` に改名（使わない変数）"],
              ["def f():\n    _extra = 1\n    _extra = 2\nf()\n"])
        s.fix("for index in 3:\n    print(1)\n", "使われていません",
              ["`index` を `_index` に改名（使わない変数）"],
              ["for _index in 3:\n    print(1)\n"])
        s.fix("kept, dropped = 1, 2\nprint(kept)\n", "使われていません",
              ["`dropped` を `_dropped` に改名（使わない変数）"],
              ["kept, _dropped = 1, 2\nprint(kept)\n"])
        s.fix("count = 0\ndef f():\n    rw count\n    count = 1\nf()\n", "使われていません",
              ["`count` を `_count` に改名（使わない変数）"],
              ["_count = 0\ndef f():\n    rw _count\n    _count = 1\nf()\n"])
        # 改名先が既に使われていれば出さない
        s.none("_v = 1\nv = 2\nprint(_v)\n", "使われていません")

        # 解析結果から答え、診断にかからない範囲や quickfix 以外の要求には空
        source = "cnt = 0\ndef f():\n    cnt += 1\nf()\nprint(cnt)\n"
        diagnostics = s.check(source)
        faults = client.child_faults()
        assert actions(client, URI, diagnostics[0])
        assert actions(client, URI, diagnostics[0], only=["refactor"]) == []
        assert actions(client, URI, diagnostics[0], only=["quickfix"])
        elsewhere = {"range": {"start": {"line": 4, "character": 0}, "end": {"line": 4, "character": 1}}}
        reply = client.request("textDocument/codeAction", {
            "textDocument": {"uri": URI}, "range": elsewhere["range"], "context": {"diagnostics": []}})
        assert reply["result"] == []
        assert client.child_faults() == faults

print("lsp codeaction: passed")
