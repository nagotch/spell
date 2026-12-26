#!/usr/bin/env python3
"""ホバーが、文書のどこかにエラーがあっても関数の署名を返すこと。

型エラー・未定義変数・引数の不一致・構文エラーが別の行にあっても、
正常な文書と同じ署名（と #[doc]）が返る。以前は型エラーが 1 件でもあると
型検査が longjmp で打ち切られ、文書全体でホバーが無応答になっていた。
"""
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from lsp_client import LspClient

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
    (8, 0, "def bump(rw a: [int]) -> void"),   # 呼び出し
    (1, 4, "def bump(rw a: [int]) -> void"),   # 定義名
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
            assert value.startswith(signature), (name, line, col, value)
        doc = client.hover(URI, 8, 0)["contents"]["value"]
        assert "配列へ 1 を足す" in doc, (name, doc)

print("lsp hover: %d documents passed" % len(ERRORS))
