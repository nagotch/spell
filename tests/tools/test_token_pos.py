#!/usr/bin/env python3
"""文字列トークンを指す診断の位置を CLI と LSP の両方で確かめる。"""
import json
import subprocess
import tempfile

import backend
from pathlib import Path

SRC = Path(__file__).resolve().parents[2] / "src"

# (ソース, 行, 開始列, 終了列)。行と列は LSP と同じ 0 始まり
CASES = [
    ('print("a" "b")\n', 0, 10, 13),
    ('x = "a\\n" "b\\tc"\n', 0, 10, 16),
    ('<< [1 "b"]\n', 0, 6, 9),
    ('print(1 "b")\n', 0, 8, 11),
    ("y = 1\nprint(y 'b\\'c')\n", 1, 8, 14),
]


def frame(method, params=None, ident=None):
    message = {"jsonrpc": "2.0", "method": method}
    if params is not None:
        message["params"] = params
    if ident is not None:
        message["id"] = ident
    body = json.dumps(message).encode()
    return b"Content-Length: %d\r\n\r\n" % len(body) + body


with tempfile.TemporaryDirectory() as temporary:
    work = Path(temporary)
    for source, line, start, _ in CASES:
        (work / "main.sp").write_text(source)
        result = subprocess.run([SRC / "spell", *backend.FLAGS, "-S", "-o", "out", "main.sp"], cwd=work,
                                capture_output=True, text=True, timeout=15)
        expected = f"main.sp:{line + 1}:{start + 1}: "
        assert result.returncode == 1 and result.stderr.startswith(expected), (source, result)

messages = [frame("initialize", {}, 1)]
for number, (source, *_) in enumerate(CASES):
    messages.append(frame("textDocument/didOpen", {"textDocument": {
        "uri": f"file:///tmp/spell-token-{number}.sp", "languageId": "spell",
        "version": 1, "text": source}}))
messages += [frame("shutdown", ident=2), frame("exit")]
output = subprocess.run([SRC / "spell-lsp"], input=b"".join(messages),
                        capture_output=True, check=True, timeout=30).stdout

ranges = {}
while output:
    header, output = output.split(b"\r\n\r\n", 1)
    length = int(header.split(b":")[1])
    message = json.loads(output[:length])
    output = output[length:]
    if message.get("method") == "textDocument/publishDiagnostics":
        params = message["params"]
        ranges[params["uri"]] = [d["range"] for d in params["diagnostics"]]

for number, (source, line, start, end) in enumerate(CASES):
    actual = ranges[f"file:///tmp/spell-token-{number}.sp"]
    expected = [{"start": {"line": line, "character": start},
                 "end": {"line": line, "character": end}}]
    # 1件目がエラー（後ろに未使用変数などの警告が付くことがある）
    assert actual[:1] == expected, (source, actual)

print(f"string token positions: {len(CASES)} cases passed")
