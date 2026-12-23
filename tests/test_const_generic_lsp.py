#!/usr/bin/env python3
"""step 280: 数値の型パラメータと型の別名を、LSP の診断と意味ハイライトで確かめる。"""
import json
import subprocess
from pathlib import Path

SERVER = Path(__file__).resolve().parents[1] / "src" / "spell-lsp"
URI = "file:///tmp/const-generic.sp"
CLASS, TYPE = 0, 1

VALID = """class Vec<N: 1..=3> {
    x: int;
    if N >= 2 { y: int; }
    def last(self) -> int {
        if N == 1 { return self.x; }
        else { return self.y * N; }
    }
}
type Cell = Pos<2>
def f(c: Cell, v: Vec<2>) -> Pos<2> { return c + {v.last(), 1}; }
print(f({1, 2}, Vec<2>()))
"""
# 誤りが1つあっても、続きの行の誤りまで報告される
BROKEN = """type Loop = [Loop]
def f(a: Loop) -> int { return 0; }
p = {1, 2} + {1, 2, 3}
q: Pos<4> = {1, 2}
r: Pos<3> = {1, 2}
"""


def run(source):
    out = b""
    for ident, (method, params) in enumerate([
            ("initialize", {"capabilities": {}}),
            ("textDocument/didOpen", {"textDocument": {
                "uri": URI, "languageId": "spell", "version": 1, "text": source}}),
            ("textDocument/semanticTokens/full", {"textDocument": {"uri": URI}}),
            ("shutdown", None), ("exit", None)]):
        message = {"jsonrpc": "2.0", "method": method}
        if params is not None:
            message["params"] = params
        if method not in ("textDocument/didOpen", "exit"):
            message["id"] = ident
        body = json.dumps(message).encode()
        out += b"Content-Length: %d\r\n\r\n" % len(body) + body
    data = subprocess.run([SERVER], input=out, stdout=subprocess.PIPE, timeout=60, check=True).stdout
    diagnostics, tokens = [], set()
    while data:
        header, data = data.split(b"\r\n\r\n", 1)
        length = int(header.split(b":")[1])
        message, data = json.loads(data[:length]), data[length:]
        if message.get("method") == "textDocument/publishDiagnostics":
            diagnostics = message["params"]["diagnostics"]
        elif message.get("id") == 2:
            line = char = 0
            lines = source.splitlines()
            raw = message["result"]["data"]
            for i in range(0, len(raw), 5):
                dl, dc, length, kind, _ = raw[i:i + 5]
                line, char = line + dl, dc if dl else char + dc
                tokens.add((line, lines[line][char:char + length], kind))
    return diagnostics, tokens


diagnostics, tokens = run(VALID)
assert diagnostics == [], diagnostics
for expected in [(0, "N", TYPE), (5, "N", TYPE), (8, "Cell", CLASS), (8, "Pos", CLASS),
                 (9, "Cell", CLASS), (9, "Vec", CLASS)]:
    assert expected in tokens, (expected, sorted(tokens))

diagnostics, _ = run(BROKEN)
errors = [(d["range"]["start"]["line"], d["message"]) for d in diagnostics if d["severity"] == 1]
for line, text in [(0, "`Loop`が自分自身を指しています"), (2, "`Pos3`が指定されています"),
                   (3, "2から3までですが、4が指定されています"), (4, "`Pos2`が代入されています")]:
    assert any(at == line and text in message for at, message in errors), (line, text, errors)
print("const generic lsp: diagnostics and semantic tokens passed")
