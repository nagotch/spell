#!/usr/bin/env python3
"""Check provably out-of-bounds errors over LSP's publishDiagnostics notification."""
import json
import subprocess
from pathlib import Path

SERVER = Path(__file__).resolve().parents[2] / "src" / "spell-lsp"
CASES = [
    ('def main() { return [1, 2][2]; }', [2]),
    ('def main() { return [7; 0][0]; }', [0]),
    ('def main() { return [1, 2][-3]; }', [-3]),
    ('def main() { print("a\\n"[2]); }', [2]),
    ('def main() { s = "🎉"; return s[-5]; }', [-5]),
    ('def main() { a = [1, 2]; return a[2]; }', [2]),
    ('def main() { s = "abc"; print(s[3]); }', [3]),
    ('def main() { a = [1, 2]; s = 0; for i in a.len { s = s + a[i + 1]; } return s; }', [2]),
    ('def main() { a = [1, 2, 3]; for i in (0..=2).rev { print(a[i + 1]); } }', [3]),
    ('def main() { a = [1, 2, 3]; for i in 0..a.len { print(a[i + 1]); } }', [3]),
    ('def main() { a = [1, 2, 3]; n = 3; for i in 0..n { print(a[i + 1]); } }', [3]),
    ('def main() { a = [1, 2, 3]; for i in 10..20 { print(a[i]); } }', [10]),
    ('def main() { a = [1, 2, 3]; for i in 3 { print(a[i - 6]); } }', [-6]),
    ('def get(a: [int]) { if a.len <= 1 { print(a[1]); } }', [1]),
    ('def get(a: [int]) { if a.len <= 1 { print(a[-2]); } }', [-2]),
    ('def get(a: [int]) { if a.len <= 1 { print(a[0]); } }', []),
    ('def get(a: [int], x: int) -> int { return a[x]; }', []),
    ('def get(dp: [int], i: int) -> int { return dp[i-1]; }', []),
    ('def get(a: [int]) -> int { return a[-1]; }', []),
    ('def get(a: [int]) { for i in a.len { print(a[i + 1]); } }', []),
    ('def main() { print([1, 2][-2], [1, 2][1], "🎉"[-4], "🎉"[3]); }', []),
    ('def main() { a = [1, 2]; for i in a.len { print(a[i - 1]); } }', []),
    ('def main() { a: [int] = []; for i in a.len { print(a[i + 1]); } }', []),
    ('def main() { a = [1, 2]; for i in 0..0 { print(a[i + 10]); } }', []),
    ('def main() { a = [1, 2]; for i in a.len { if i + 1 < a.len { print(a[i + 1]); } } }', []),
    ('def main() { a = [1, 2]; for i in a.len { print(a[i + 1]); break; } }', []),
    ('def main() { a = [1, 2]; for i in a.len { a.append(i); print(a[i + 1]); } }', []),
    ('def main() { a = [1, 2]; for i in 2 { if i == 1 { continue; } print(a[i + 1]); } }', []),
    ('def main() { a = [1, 2]; b = [(a = [1, 2, 3])]; return a[b.len + 1]; }', []),
    ('def main() { a = [1, 2]; b = [(a = [1, 2, 3])]; return a[2] + b.len; }', []),
    ('def main() { a = [1, 2]; for i in 1..3 { print(a[i + 9223372036854775807]); } }', []),
    ('def grow(rw a: [int]) { a.append(3); } def main() { a = [1, 2]; grow(a); print(a[2]); }', []),
    ('def main() { a = [1, 2, 3]; print(a?[3]); }', []),
    ('def main() { print([1, 2][1.0]); }', None),
    ('a = [1, 2, 3, 4, 5, 6, 7, 8, 9, 10]\n<< a[10]\n', [10]),
    ('a = [1, 2, 3]\na[-4] = 9\n', [-4]),
    ('a = [1, 2, 3]\ni = 3\n<< a[i]\n', [3]),
    ('s = "abc"\n<< s[3]\n', [3]),
    ('a = [1, 2]\ns = 0\nfor i in a.len { s = s + a[i + 1] }\n', [2]),
    ('a = [1, 2, 3]\n<< a[2]\n<< a[-3]\n<< a?[3]\n', []),
    ('a = [1, 2]\ndef grow() { rw a; a.append(3) }\ngrow()\n<< a[2]\n', []),
    ('a = [1, 2]\nif a.len > 2 { << a[2] }\n', []),
    ('>>n::1<=n<=1e5\na=[0]*n\n<<a[n]\n', ['']),
    ('>>n::1<=n<=1e5\na=[0; n]\n<<a[n]\n', ['']),
    ('>>n::1<=n<=1e5\na=[0]*n\n<<a[n-1]\n', []),
    ('>>n::1<=n<=1e5\na=[0]*n\ni@0..=n:\n    <<a[i]\n', ['']),
    ('>>n::1<=n<=1e5\na=[0]*n\ni@n..=n:\n    <<a[i]\n', ['']),
    ('>>n::1<=n<=1e5\na=[0]*n\ni@0..n:\n    <<a[i]\n', []),
    ('>>n::1<=n<=1e5\na=[0]*n\ni@n:\n    <<a[i]\n', []),
    # ループ変数に依存しない添え字は、複数文の本体でも診断する
    ('a=[0]*8\ni@3:\n    <<i\n    <<a[8]\n', [8]),
    ('a=[0]*8\ni@3:\n    <<a[8]\n    <<i\n', [8], 2),
    ('a=[0]*8\ni@3:\n    <<i\n    <<a[-9]\n', [-9]),
    ('>>n p[8]\ni@n:\n    <<i\n    p[8]\n', [8]),
    ('>>n p[8]\ni@n:\n    j@n:\n        <<j\n        <<p[8]\n', [8]),
    ('>>n p[8]\nwhile n>0:\n    n-=1\n    <<p[8]\n', [8]),
    ('>>n p[8]\ni@n:\n    <<i\n    p[8]=1\n', [8]),
    ('>>n p[8]\ni@n:\n    <<i\n    p[8]+=1\n', [8]),
    ('>>n p[8]\nk=8\ni@n:\n    <<i\n    <<p[k]\n', [8]),
    # 利用者が報告した再現コード（13 行目の p[8]）
    ('>> n m y p[8]\ng=[[];n]\n@m:\n    >>u- v- c-\n    g[u]<-(v,c)\n    g[v]<-(u,c)\n'
     'ans=INF\ni@1..256:\n    color_ok=[F;8]\n    j@8: ?(i/(2**j))%2:color_ok[j]=T\n'
     '    ?y<[p[i] i@8 if color_ok[i]].sum:^\n    debug([p[i] i@8 if color_ok[i]].sum)\n    p[8]\n'
     '    q=Deque()\n    q<-0\n    dist=[INF;n]\n    dist[0]=0\n    @?q:\n        now<-q\n'
     '        next,color@g[now]:\n            ?dist[next]!=INF:^\n            ?!color_ok[color]:^\n'
     '            dist[next]=dist[now]+1\n            q<-next\n    chmin(ans,dist[-1])\n'
     '<<ans?ans!=INF|-1\n', [8], 12),
    # ループの前後・本体で長さや添え字が変わるなら診断しない
    ('a=[0]*8\ni@3:\n    a.append(i)\n    <<a[8]\n', []),
    ('a=[0]*8\ni@3:\n    ?i==1:\n        a.append(i)\n    <<a[8]\n', []),
    ('a=[0]*8\ni@3:\n    <<a[7]\n    a=[0]*9\n', []),
    ('a=[0]*8\ndef g() { rw a; a.append(1) }\ni@3:\n    g()\n    <<a[8]\n', []),
    ('a=[0]*8\nk=7\ni@9:\n    k+=1\n    <<a[k]\n', []),
    ('a=[0]*8\ni@9:\n    <<i\n    <<a[7]\n    <<a[-8]\n    <<a?[8]\n', []),
    ('>>n p[8]\ni@n:\n    <<i\n    ?p.len>8:\n        <<p[8]\n', []),
    # 二次元の入力: 内側の長さは列数、外側の長さは行数
    ('>>g[3][4]\n<<g[0][4]\n', [4]),
    ('>>g[3][4]\n<<g[0][-5]\n', [-5]),
    ('>>g[3][4]\n<<g[3][0]\n', [3]),
    ('>>g[3][4]\ni@3:\n    <<i\n    <<g[i][4]\n', [4]),
    ('>>n g[3][4]\ni@n:\n    <<i\n    <<g[0][4]\n', [4]),
    ('g=in[3][4]\n<<g[0][4]\n', [4]),
    ('g=in[3][4]\n<<g[3][0]\n', [3]),
    ('>>g[3][4]\n<<g[2][3]\n<<g[-3][-4]\n', []),
    ('>>g[3][4]\ni@3:\n    j@4:\n        <<g[i][j]\n', []),
    ('>>g[3][4]\ng[0]=[1]\n<<g[0][4]\n', []),
    ('>>g[3][4]\ng[0].append(1)\n<<g[0][4]\n', []),
    ('>>g[3][4]\ni@3:\n    g[i]=[0]*5\n    <<g[i][4]\n', []),
    ('>>g[3][4]\ni@3:\n    g[i].append(1)\n    <<g[i][4]\n', []),
]


def frame(method, params=None, ident=None):
    message = {"jsonrpc": "2.0", "method": method}
    if params is not None:
        message["params"] = params
    if ident is not None:
        message["id"] = ident
    body = json.dumps(message).encode()
    return b"Content-Length: %d\r\n\r\n" % len(body) + body


messages = [frame("initialize", {}, 1)]
for number, (source, *_) in enumerate(CASES):
    uri = f"file:///tmp/spell-bounds-{number}.sp"
    messages.append(frame("textDocument/didOpen", {"textDocument": {
        "uri": uri, "languageId": "spell", "version": 1, "text": source}}))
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

for number, (source, expected, *line) in enumerate(CASES):
    diagnostics = published[f"file:///tmp/spell-bounds-{number}.sp"]
    bounds = [d for d in diagnostics if "範囲外" in d["message"]]
    errors = [d for d in diagnostics if d["severity"] == 1]
    if expected is None:
        assert errors and not bounds, (source, diagnostics)
        continue
    assert len(bounds) == len(expected), (source, diagnostics)
    assert len(errors) == len(expected), (source, diagnostics)
    for diagnostic, index in zip(bounds, expected):
        assert diagnostic["severity"] == 1, diagnostic
        if index == '':
            assert "範囲外" in diagnostic["message"], diagnostic
        else:
            assert f"添え字{index}は" in diagnostic["message"], diagnostic
        start = diagnostic["range"]["start"]
        expected_line = source.count("\n") - 1 if source.endswith("\n") else 0
        if line:
            expected_line = line[0]
        assert start["line"] == expected_line and start["character"] > 0, diagnostic

print(f"bounds diagnostics: {len(CASES)} cases passed")
