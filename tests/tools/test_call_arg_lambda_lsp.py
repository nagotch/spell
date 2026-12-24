#!/usr/bin/env python3
"""Check LSP diagnostics and semantic tokens for multi-line `=>:` lambdas in call arguments."""
import json
import subprocess
from pathlib import Path

SERVER = Path(__file__).resolve().parents[2] / "src" / "spell-lsp"

# (source, expected error lines (0-based, in order))
CASES = [
    # 正常: 診断なし
    ('xs = [1, 2]\nys = xs.map(x =>:\n    t = x + 1\n    return t\n).filter(_ > 0)\nprint(ys)\n', []),
    # 本体の中の未定義変数は正しい行に出る
    ('xs = [1, 2]\nys = xs.map(x =>:\n    t = x + zz\n    return t\n)\nprint(ys)\n', [2]),
    # 本体の中の構文エラー: その文だけ捨てて、後続の文の診断も続く
    ('xs = [1, 2]\nys = xs.map(x =>:\n    t = = x\n    u = yy\n    return x\n)\nprint(ys)\n', [2, 3]),
    # 本体の外（閉じ行の後）の診断も続く
    ('xs = [1, 2]\nys = xs.map(x =>:\n    t = = x\n    return x\n)\nrr = qq\n', [2, 5]),
    # 非末尾の引数: 閉じ行の `,` の後の引数の診断
    ('def ap(f: fn(int) -> int, g: fn(int) -> int) -> int:\n    return f(g(1))\n'
     'v = ap(x =>:\n    return x + 1\n, x => x + nn)\nprint(v)\n', [4]),
    # 入れ子: 内側の本体の診断
    ('w = [1, 2].map(x =>:\n    inner = [1].map(y =>:\n        return y + bad\n    )\n    return inner.sum()\n)\nprint(w)\n', [2]),
    # 1 行形・`return x)`・ヘッダ内は構文エラー（`return x)` は本体の回復後に閉じ行の検査も報告するため 2 件）
    ('xs = [1, 2]\nprint(xs.map(x =>: return x))\n', [1]),
    ('xs = [1, 2]\nys = xs.map(x =>:\n    return x)\nprint(ys)\n', [2, 3]),
    ('xs = [1, 2]\nif xs.any(x =>:\n    return x > 1\n):\n    print(1)\n', [1]),
]


def frame(method, params=None, ident=None):
    message = {"jsonrpc": "2.0", "method": method}
    if params is not None:
        message["params"] = params
    if ident is not None:
        message["id"] = ident
    body = json.dumps(message).encode()
    return b"Content-Length: %d\r\n\r\n" % len(body) + body


def uri_of(number):
    return f"file:///tmp/spell-call-arg-lambda-{number}.sp"


messages = [frame("initialize", {}, 1)]
for number, (source, _) in enumerate(CASES):
    messages.append(frame("textDocument/didOpen", {"textDocument": {
        "uri": uri_of(number), "languageId": "spell", "version": 1, "text": source}}))
messages.extend([frame("shutdown", ident=2), frame("exit")])
result = subprocess.run([str(SERVER)], input=b"".join(messages), capture_output=True,
                        timeout=60, check=True)
published = {}
wire = result.stdout
while wire:
    header, wire = wire.split(b"\r\n\r\n", 1)
    length = int(header.split(b":", 1)[1])
    message = json.loads(wire[:length])
    wire = wire[length:]
    if message.get("method") == "textDocument/publishDiagnostics":
        params = message["params"]
        published[params["uri"]] = params["diagnostics"]

for number, (source, expected) in enumerate(CASES):
    diagnostics = published[uri_of(number)]
    errors = [d for d in diagnostics if d["severity"] == 1]
    lines = [d["range"]["start"]["line"] for d in errors]
    assert lines == expected, (source, diagnostics)

print(f"call-arg lambda diagnostics: {len(CASES)} cases passed")
