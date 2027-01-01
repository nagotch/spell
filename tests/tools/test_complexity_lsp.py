#!/usr/bin/env python3
"""Exercise complexity hovers over JSON-RPC, including edits and encodings."""
import json
import subprocess
from pathlib import Path

SERVER = Path(__file__).resolve().parents[2] / "src" / "spell-lsp"
URI = "file:///tmp/complexity-hover.sp"
SOURCE = '''def cost(n: int):
    for i in n:
        0
label = "🎉"; cost(3)
class Runner246:
    def work(self, n: int):
        for i in n:
            0
runner = Runner246()
runner.work(2)
def uncertain(n: int):
    n := n
    while n > 0:
        if n == 2:
            continue
        n -= 1
#[doc("""
説明の1行目
説明の2行目
""")]
def documented(x: int) -> int:
    return x

class Documented:
    #[doc("Quotes: \\"example\\".")]
    def value(ro self) -> int:
        return 1
    #[doc("""
        メソッドの説明

        if ready:
            run()
        例の後の説明
    """)]
    def example(ro self) -> int:
        return 2

print(documented(Documented().value()))
print(Documented().example())
n = read_int()
items = [n, 0].sorted
print("ab".find("b"))
def conditional(w: int, W: int):
    for j in w..=W:
        0
#[memo]
def fib(n: int):
    if n < 2: return n
    return fib(n - 1) + fib(n - 2)
'''


def run(encoding):
    messages = []

    def send(method, params=None, ident=None):
        message = {"jsonrpc": "2.0", "method": method}
        if params is not None:
            message["params"] = params
        if ident is not None:
            message["id"] = ident
        body = json.dumps(message).encode()
        messages.append(b"Content-Length: %d\r\n\r\n" % len(body) + body)

    def hover(ident, line, char):
        send("textDocument/hover", {"textDocument": {"uri": URI},
             "position": {"line": line, "character": char}}, ident)

    send("initialize", {"capabilities": {"general": {"positionEncodings": [encoding]}}}, 1)
    send("textDocument/didOpen", {"textDocument": {
        "uri": URI, "languageId": "spell", "version": 1, "text": SOURCE}})
    hover(2, 0, 5)  # definition
    prefix = SOURCE.splitlines()[3].split("cost")[0]
    char = len(prefix.encode("utf-8")) if encoding == "utf-8" else len(prefix.encode("utf-16-le")) // 2
    hover(3, 3, char + 1)  # resolved call after a non-BMP character
    hover(4, 0, 9)  # parameter, not a function
    hover(10, 5, 9)  # method definition
    hover(11, 9, 8)  # resolved method call
    hover(12, 10, 5)  # preserve the unknown reason

    def hover_word(ident, prefix, word):
        row, text = next((i, text) for i, text in enumerate(SOURCE.splitlines())
                         if text.startswith(prefix))
        hover(ident, row, text.index(word))

    hover_word(13, "def documented", "documented")
    hover_word(14, "print(documented", "documented")
    hover_word(15, "    def value", "value")
    hover_word(16, "print(documented", "value")
    hover_word(17, "n = read_int", "read_int")
    hover_word(18, "items = ", "sorted")
    hover_word(19, 'print("ab"', "find")
    hover_word(20, "    def example", "example")
    hover_word(21, "print(Documented().example", "example")
    hover_word(23, "def fib", "fib")
    hover_word(22, "def conditional", "conditional")
    changed = SOURCE.replace("    for i in n:\n        0", "    for i in n:\n        for j in n:\n            0", 1)
    send("textDocument/didChange", {"textDocument": {"uri": URI, "version": 2},
                                   "contentChanges": [{"text": changed}]})
    hover(5, 0, 5)
    send("textDocument/didChange", {"textDocument": {"uri": URI, "version": 3},
                                   "contentChanges": [{"text": "def broken(:\n"}]})
    hover(6, 0, 5)
    send("textDocument/didChange", {"textDocument": {"uri": URI, "version": 4},
                                   "contentChanges": [{"text": SOURCE}]})
    hover(7, 0, 5)
    send("textDocument/didClose", {"textDocument": {"uri": URI}})
    hover(8, 0, 5)
    send("shutdown", ident=9)
    send("exit")
    result = subprocess.run([str(SERVER)], input=b"".join(messages), stdout=subprocess.PIPE,
                            stderr=subprocess.PIPE, timeout=60, check=True)
    replies = {}
    wire = result.stdout
    while wire:
        header, wire = wire.split(b"\r\n\r\n", 1)
        length = int(header.split(b":", 1)[1])
        message = json.loads(wire[:length])
        wire = wire[length:]
        if "id" in message:
            replies[message["id"]] = message["result"]
    assert replies[1]["capabilities"]["hoverProvider"] is True
    for ident in (2, 3, 7, 10, 11):
        assert "最悪 O(n)" in replies[ident]["contents"]["value"], replies[ident]
    # ホバーの 1 行要約にも未推定の箇所が出る。
    assert replies[12]["contents"]["value"].splitlines()[-1] == "計算量: 未推定（13行 while の回数）/ それ以外 O(1)"
    assert "while の反復上限が不明" not in replies[12]["contents"]["value"]
    assert "最悪 O(n^2)" in replies[5]["contents"]["value"], replies[5]
    for ident in (13, 14):
        value = replies[ident]["contents"]["value"]
        assert value.startswith("```spell\ndef documented(x: int) -> int\n```"), value
        assert "説明の1行目\n説明の2行目" in value, value
    for ident in (15, 16):
        value = replies[ident]["contents"]["value"]
        assert value.startswith("```spell\ndef Documented.value(ro self: Documented) -> int\n```"), value
        assert 'Quotes: "example".' in value, value
    for ident in (20, 21):
        value = replies[ident]["contents"]["value"]
        assert value.startswith("```spell\ndef Documented.example(ro self: Documented) -> int\n```"), value
        assert "\nメソッドの説明\n\nif ready:\n    run()\n例の後の説明\n\n" in value, value
    for ident, signature, doc in (
        (17, "def read_int() -> int", "標準入力から空白を読み飛ばして整数を1個読む。"),
        (18, "sorted(", "要素を昇順に並べた新しい配列を返す。"),
        (19, "def str.find(", "部分文字列 t が最初に現れるバイト位置を返す。"),
    ):
        value = replies[ident]["contents"]["value"]
        assert signature in value and doc in value, value
    assert "計算量: 期待 O(n)" in replies[23]["contents"]["value"]
    assert replies[22]["contents"]["value"].splitlines()[-1] == "計算量: 仮定付き O(W)（仮定あり）"
    assert "範囲の下端" not in replies[22]["contents"]["value"]
    assert replies[4]["contents"]["value"] == "```spell\nn: int\n```", replies[4]
    for ident in (6, 8):
        assert replies[ident] is None, replies[ident]


for encoding in ("utf-16", "utf-8"):
    run(encoding)
print("complexity hover: definitions, calls, edits, errors, utf-16/utf-8 passed")
