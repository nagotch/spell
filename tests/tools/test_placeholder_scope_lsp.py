#!/usr/bin/env python3
"""Check LSP diagnostics, semantic tokens, and hover for type-directed placeholder lambdas."""
import json
import subprocess
from pathlib import Path

SERVER = Path(__file__).resolve().parents[2] / "src" / "spell-lsp"


def frame(method, params=None, ident=None):
    message = {"jsonrpc": "2.0", "method": method}
    if params is not None:
        message["params"] = params
    if ident is not None:
        message["id"] = ident
    body = json.dumps(message).encode()
    return b"Content-Length: %d\r\n\r\n" % len(body) + body


SRC_OK = (
    "def f(x: int, y: int) -> int:\n"
    "    return x + y\n"
    "\n"
    "def main():\n"
    "    k = 10\n"
    "    xs = [-3, 1, 2]\n"
    "    ys = xs.map(abs(_))\n"
    "    zs = xs.map(f(_, k))\n"
    "    seg = SegTree(xs, 100, min(_1, _2))\n"
    "    print(ys, zs, seg.prod(0, 3))\n"
)

SRC_NESTED = (
    "def main():\n"
    "    xss = [[1, 2]]\n"
    "    print(xss.map(_.map(_ + 1)))\n"
)

SRC_INCOMPLETE = (
    "def main():\n"
    "    xs = [1, 2]\n"
    "    ys = xs.map(abs(_) + bogus)\n"
    "    print(ys)\n"
)

URI_OK = "file:///tmp/spell-placeholder-scope-ok.sp"
URI_NESTED = "file:///tmp/spell-placeholder-scope-nested.sp"
URI_INC = "file:///tmp/spell-placeholder-scope-inc.sp"

messages = [
    frame("initialize", {}, 1),
    frame("textDocument/didOpen", {"textDocument": {
        "uri": URI_OK, "languageId": "spell", "version": 1, "text": SRC_OK}}),
    frame("textDocument/didOpen", {"textDocument": {
        "uri": URI_NESTED, "languageId": "spell", "version": 1, "text": SRC_NESTED}}),
    frame("textDocument/didOpen", {"textDocument": {
        "uri": URI_INC, "languageId": "spell", "version": 1, "text": SRC_INCOMPLETE}}),
    frame("textDocument/semanticTokens/full", {"textDocument": {"uri": URI_OK}}, 10),
    frame("textDocument/semanticTokens/full", {"textDocument": {"uri": URI_INC}}, 11),
    frame("textDocument/hover", {"textDocument": {"uri": URI_OK},
                                 "position": {"line": 6, "character": 17}}, 20),
    frame("textDocument/hover", {"textDocument": {"uri": URI_OK},
                                 "position": {"line": 7, "character": 16}}, 21),
    frame("shutdown", ident=99),
    frame("exit"),
]

result = subprocess.run([str(SERVER)], input=b"".join(messages), capture_output=True,
                        timeout=60, check=True)
published = {}
responses = {}
wire = result.stdout
while wire:
    header, wire = wire.split(b"\r\n\r\n", 1)
    length = int(header.split(b":", 1)[1])
    message = json.loads(wire[:length])
    wire = wire[length:]
    if message.get("method") == "textDocument/publishDiagnostics":
        params = message["params"]
        published[params["uri"]] = params["diagnostics"]
    elif "id" in message:
        responses[message["id"]] = message

assert published[URI_OK] == [], published[URI_OK]
assert any("入れ子" in d["message"] for d in published[URI_NESTED]), published[URI_NESTED]
assert any("bogus" in d["message"] for d in published[URI_INC]), published[URI_INC]
assert not any("`_`" in d["message"] for d in published[URI_INC]), published[URI_INC]

legend = responses[1]["result"]["capabilities"]["semanticTokensProvider"]["legend"]["tokenTypes"]


def decode_tokens(text, data):
    lines = text.splitlines()
    out = []
    line, col = 0, 0
    for i in range(0, len(data), 5):
        dl, dc, ln, tt, _mods = data[i:i + 5]
        line += dl
        col = dc if dl else col + dc
        out.append((line, col, lines[line][col:col + ln], legend[tt]))
    return out


ph_ok = [(l, t, k) for l, _c, t, k in decode_tokens(SRC_OK, responses[10]["result"]["data"])
         if t in ("_", "_1", "_2")]
assert len(ph_ok) == 4 and all(k == "parameter" for _, _, k in ph_ok), ph_ok

ph_inc = [(l, t, k) for l, _c, t, k in decode_tokens(SRC_INCOMPLETE, responses[11]["result"]["data"])
          if t == "_"]
assert len(ph_inc) == 1 and ph_inc[0][2] == "parameter", ph_inc

hover_abs = responses[20]["result"]
hover_f = responses[21]["result"]
assert hover_abs and "abs" in hover_abs["contents"]["value"], hover_abs
assert hover_f and "def f(" in hover_f["contents"]["value"], hover_f

print("placeholder scope lsp: diagnostics, semantic tokens, and hover passed")
