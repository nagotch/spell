#!/usr/bin/env python3
"""spell-lsp の手動確認用スモークテスト。

サーバーを起動し、生の JSON-RPC メッセージを流して、診断の
publishDiagnostics が期待どおり返ることを確認する。

使い方: python3 lsp_smoke.py [spell-lsp のパス]
（省略時はリポジトリの src/spell-lsp を使う）
"""
import json
import os
import select
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
SERVER = sys.argv[1] if len(sys.argv) > 1 else os.path.join(HERE, "..", "..", "src", "spell-lsp")
URI = "file:///tmp/spell_lsp_smoke.sp"

proc = subprocess.Popen([SERVER], stdin=subprocess.PIPE, stdout=subprocess.PIPE)
buffer = b""


def send(obj):
    body = json.dumps(obj).encode("utf-8")
    proc.stdin.write(b"Content-Length: %d\r\n\r\n" % len(body) + body)
    proc.stdin.flush()


def read_message(timeout=30):
    global buffer
    deadline = os.times().elapsed + timeout
    while True:
        header, sep, rest = buffer.partition(b"\r\n\r\n")
        if sep:
            length = None
            for line in header.split(b"\r\n"):
                if line.lower().startswith(b"content-length:"):
                    length = int(line.split(b":", 1)[1].strip())
            if length is not None and len(rest) >= length:
                body, buffer = rest[:length], rest[length:]
                return json.loads(body.decode("utf-8"))
        if os.times().elapsed > deadline:
            raise TimeoutError("サーバーから応答がありません")
        ready, _, _ = select.select([proc.stdout], [], [], 1)
        if ready:
            chunk = os.read(proc.stdout.fileno(), 65536)
            if not chunk:
                raise EOFError("サーバーが終了しました")
            buffer += chunk


def wait_for(predicate, what):
    while True:
        msg = read_message()
        if predicate(msg):
            return msg
        print("  （読み飛ばし: %s）" % json.dumps(msg, ensure_ascii=False)[:120])


def wait_diagnostics():
    msg = wait_for(lambda m: m.get("method") == "textDocument/publishDiagnostics", "診断")
    return msg["params"]["diagnostics"]


failures = 0


def check(name, cond, detail=""):
    global failures
    if cond:
        print("PASS: %s" % name)
    else:
        failures += 1
        print("FAIL: %s %s" % (name, detail))


OK_PROGRAM = "def main() { return 0; }\n"
TYPE_ERROR_PROGRAM = "def main() {\n    x: int = 1 < 2;\n    return 0;\n}\n"
SYNTAX_ERROR_PROGRAM = "def main() { return (1 + 2; }\n"

# 1. initialize
send({"jsonrpc": "2.0", "id": 1, "method": "initialize",
      "params": {"processId": None, "rootUri": None, "capabilities": {}}})
resp = wait_for(lambda m: m.get("id") == 1, "initialize 応答")
caps = resp.get("result", {}).get("capabilities", {})
check("initialize: textDocumentSync が Full(1)", caps.get("textDocumentSync") == 1, json.dumps(caps))
stp = caps.get("semanticTokensProvider", {})
legend = stp.get("legend", {})
check("initialize: semanticTokensProvider（full のみ）",
      stp.get("full") is True and "delta" not in stp and "range" not in stp,
      json.dumps(stp))
check("initialize: 凡例の tokenTypes が対応表どおり",
      legend.get("tokenTypes") == ["class", "type", "function", "method",
                                   "parameter", "variable", "property", "comment"],
      json.dumps(legend, ensure_ascii=False))
check("initialize: 凡例の tokenModifiers に declaration と selfRef",
      legend.get("tokenModifiers") == ["declaration", "selfRef"],
      json.dumps(legend, ensure_ascii=False))
send({"jsonrpc": "2.0", "method": "initialized", "params": {}})

# 2. didOpen: 正しいプログラム → 診断ゼロ
send({"jsonrpc": "2.0", "method": "textDocument/didOpen",
      "params": {"textDocument": {"uri": URI, "languageId": "spell", "version": 1, "text": OK_PROGRAM}}})
diags = wait_diagnostics()
check("didOpen（正常）: 診断ゼロ", diags == [], json.dumps(diags, ensure_ascii=False))

# 3. didChange: 型エラー → 正しい行・列とメッセージ
send({"jsonrpc": "2.0", "method": "textDocument/didChange",
      "params": {"textDocument": {"uri": URI, "version": 2},
                 "contentChanges": [{"text": TYPE_ERROR_PROGRAM}]}})
diags = wait_diagnostics()
# step 148 以降は未使用変数の警告（severity 2）も併せて出るため、
# この節ではエラー（severity 1）だけを数える
errs = [d for d in diags if d.get("severity") == 1]
check("didChange（型エラー）: 診断1件", len(errs) == 1, json.dumps(diags, ensure_ascii=False))
if len(errs) == 1:
    d = errs[0]
    r = d["range"]
    check("型エラー: 位置は x の場所（line=1, char=4-5）",
          r["start"] == {"line": 1, "character": 4} and r["end"] == {"line": 1, "character": 5},
          json.dumps(r))
    check("型エラー: メッセージに「が代入されています」",
          "が代入されています" in d["message"], d["message"])
    check("型エラー: severity は Error(1)", d.get("severity") == 1)

# 4. didChange: 構文エラー → 診断
send({"jsonrpc": "2.0", "method": "textDocument/didChange",
      "params": {"textDocument": {"uri": URI, "version": 3},
                 "contentChanges": [{"text": SYNTAX_ERROR_PROGRAM}]}})
diags = wait_diagnostics()
check("didChange（構文エラー）: 診断1件", len(diags) == 1, json.dumps(diags, ensure_ascii=False))
if len(diags) == 1:
    check("構文エラー: メッセージに「が必要ですが」",
          "が必要ですが" in diags[0]["message"], diags[0]["message"])

# 5. didChange: 直すと診断が消える
send({"jsonrpc": "2.0", "method": "textDocument/didChange",
      "params": {"textDocument": {"uri": URI, "version": 4},
                 "contentChanges": [{"text": OK_PROGRAM}]}})
diags = wait_diagnostics()
check("didChange（修正後）: 診断ゼロ", diags == [], json.dumps(diags, ensure_ascii=False))

# 5.5 prelude.sp 自身を開く: 組み込み prelude と二重定義にならず診断ゼロ
PRELUDE_PATH = os.path.join(HERE, "..", "..", "src", "prelude.sp")
if os.path.exists(PRELUDE_PATH):
    with open(PRELUDE_PATH, encoding="utf-8") as f:
        prelude_text = f.read()
    PRELUDE_URI = "file:///tmp/prelude.sp"
    send({"jsonrpc": "2.0", "method": "textDocument/didOpen",
          "params": {"textDocument": {"uri": PRELUDE_URI, "languageId": "spell", "version": 1, "text": prelude_text}}})
    diags = wait_diagnostics()
    check("didOpen（prelude.sp 自身）: 診断ゼロ", diags == [], json.dumps(diags, ensure_ascii=False))
    send({"jsonrpc": "2.0", "method": "textDocument/didClose",
          "params": {"textDocument": {"uri": PRELUDE_URI}}})
    diags = wait_diagnostics()
    check("didClose（prelude.sp）: 空の診断", diags == [], json.dumps(diags, ensure_ascii=False))

# 5.6 複数診断（型エラー×3）: 別々の関数の独立した型エラーが全部返る
MULTI_TYPE_PROGRAM = (
    "def fa() -> int {\n"
    "    x: int = 1 < 2;\n"
    "    return 0;\n"
    "}\n"
    "def fb() -> int {\n"
    "    y: str = 42;\n"
    "    return 0;\n"
    "}\n"
    "def fc() -> int {\n"
    "    return \"abc\";\n"
    "}\n"
)
send({"jsonrpc": "2.0", "method": "textDocument/didChange",
      "params": {"textDocument": {"uri": URI, "version": 5},
                 "contentChanges": [{"text": MULTI_TYPE_PROGRAM}]}})
diags = wait_diagnostics()
errs = [d for d in diags if d.get("severity") == 1]
check("didChange（型エラー×3）: 診断3件", len(errs) == 3, json.dumps(diags, ensure_ascii=False))
if len(errs) == 3:
    lines = sorted(d["range"]["start"]["line"] for d in errs)
    check("型エラー×3: 行は 1, 5, 9", lines == [1, 5, 9], json.dumps(lines))
    msgs = [d["message"] for d in errs]
    check("型エラー×3: 代入エラー2件と戻り値エラー1件",
          sum("が代入されています" in m for m in msgs) == 2
          and sum("が返されています" in m for m in msgs) == 1,
          json.dumps(msgs, ensure_ascii=False))
    check("型エラー×3: severity は全て Error(1)", all(d.get("severity") == 1 for d in errs))

# 5.7 複数診断（構文エラー×2＋型エラー）: 文単位リカバリで全部返る
MIXED_ERROR_PROGRAM = (
    "def main() {\n"
    "    a = (1 + 2;\n"
    "    b: int = 1 < 2;\n"
    "    c = 3 + ;\n"
    "    return 0;\n"
    "}\n"
)
send({"jsonrpc": "2.0", "method": "textDocument/didChange",
      "params": {"textDocument": {"uri": URI, "version": 6},
                 "contentChanges": [{"text": MIXED_ERROR_PROGRAM}]}})
diags = wait_diagnostics()
errs = [d for d in diags if d.get("severity") == 1]
check("didChange（構文×2＋型×1）: 診断3件", len(errs) == 3, json.dumps(diags, ensure_ascii=False))
if len(errs) == 3:
    msgs = [d["message"] for d in errs]
    check("構文×2＋型×1: 構文エラー2件と型エラー1件",
          sum("が必要ですが" in m for m in msgs) == 2
          and sum("が代入されています" in m for m in msgs) == 1,
          json.dumps(msgs, ensure_ascii=False))
    lines = sorted(d["range"]["start"]["line"] for d in errs)
    check("構文×2＋型×1: 行は 1, 2, 3", lines == [1, 2, 3], json.dumps(lines))

# 5.8 カスケード抑制: 悪い代入1件の下流利用では追加の診断が出ない。
# 代入先 x は注釈の int として記録されるため、x を使う後続の文は
# そのまま検査が通り、診断は元の1件だけになるのが正しい
CASCADE_PROGRAM = (
    "def main() {\n"
    "    x: int = 1 < 2;\n"
    "    y = x + 1;\n"
    "    z = y * 2;\n"
    "    return z;\n"
    "}\n"
)
send({"jsonrpc": "2.0", "method": "textDocument/didChange",
      "params": {"textDocument": {"uri": URI, "version": 7},
                 "contentChanges": [{"text": CASCADE_PROGRAM}]}})
diags = wait_diagnostics()
check("didChange（カスケード）: 診断1件だけ", len(diags) == 1, json.dumps(diags, ensure_ascii=False))
if len(diags) == 1:
    check("カスケード: 元の代入エラーだけ",
          "が代入されています" in diags[0]["message"], diags[0]["message"])

# 5.9 EOF 位置の診断範囲（step 62）: ファイル末尾を指すエラーは最終行の
# 最後の1文字を指す。本文が改行で終わっていても、エディタの行モデルに
# 存在しない「最終行の次の行」へ出してはいけない
EOF_PAREN_PROGRAM = "def main() {\n    x = (1 + 2"
send({"jsonrpc": "2.0", "method": "textDocument/didChange",
      "params": {"textDocument": {"uri": URI, "version": 8},
                 "contentChanges": [{"text": EOF_PAREN_PROGRAM}]}})
diags = wait_diagnostics()
check("didChange（EOF・未閉じ括弧）: 診断1件", len(diags) == 1, json.dumps(diags, ensure_ascii=False))
if len(diags) == 1:
    r = diags[0]["range"]
    check("EOF・未閉じ括弧: 範囲は最終行の最後の文字（line=1, char=13-14）",
          r["start"] == {"line": 1, "character": 13} and r["end"] == {"line": 1, "character": 14},
          json.dumps(r))
    check("EOF・未閉じ括弧: メッセージに「が必要ですが」",
          "が必要ですが" in diags[0]["message"], diags[0]["message"])

EOF_PAREN_NL_PROGRAM = "def main() {\n    x = (1 + 2\n"
send({"jsonrpc": "2.0", "method": "textDocument/didChange",
      "params": {"textDocument": {"uri": URI, "version": 9},
                 "contentChanges": [{"text": EOF_PAREN_NL_PROGRAM}]}})
diags = wait_diagnostics()
check("didChange（EOF・末尾改行つき）: 診断1件", len(diags) == 1, json.dumps(diags, ensure_ascii=False))
if len(diags) == 1:
    r = diags[0]["range"]
    check("EOF・末尾改行つき: 範囲は改行なしと同じ（line=1, char=13-14）",
          r["start"] == {"line": 1, "character": 13} and r["end"] == {"line": 1, "character": 14},
          json.dumps(r))

EOF_LATE_LINE_PROGRAM = "def main() {\n    a = 1;\n    b\n"
send({"jsonrpc": "2.0", "method": "textDocument/didChange",
      "params": {"textDocument": {"uri": URI, "version": 10},
                 "contentChanges": [{"text": EOF_LATE_LINE_PROGRAM}]}})
diags = wait_diagnostics()
# step 79 以降は、回復後に残った `b` の読み取りが未定義エラーとして
# もう1件出る（1件目が従来の EOF 診断）。step 148 以降は `a` の
# 未使用警告も併せて出るため、エラー（severity 1）だけを数える
errs = [d for d in diags if d.get("severity") == 1]
check("didChange（EOF・後ろの行）: 診断2件", len(errs) == 2, json.dumps(diags, ensure_ascii=False))
if len(errs) == 2:
    r = errs[0]["range"]
    check("EOF・後ろの行: 範囲は b の位置（line=2, char=4-5）",
          r["start"] == {"line": 2, "character": 4} and r["end"] == {"line": 2, "character": 5},
          json.dumps(r))
    check("EOF・後ろの行: メッセージに「数値が必要ですが」",
          "数値が必要ですが" in errs[0]["message"], errs[0]["message"])
    check("EOF・後ろの行: 2件目は未定義変数の診断",
          "変数`b`は定義されていません" in errs[1]["message"], errs[1]["message"])

# 5.10 矢印演算子（step 66）: 正しい矢印は診断なし、dunder を持たない
# クラスへの矢印はキャプチャモードでも位置つき診断になる
ARROW_OK_PROGRAM = (
    "def main() {\n"
    "    q: Deque<int> = Deque(zero_int);\n"
    "    q <- 1;\n"
    "    x <- q;\n"
    "    return x;\n"
    "}\n"
)
send({"jsonrpc": "2.0", "method": "textDocument/didChange",
      "params": {"textDocument": {"uri": URI, "version": 11},
                 "contentChanges": [{"text": ARROW_OK_PROGRAM}]}})
diags = wait_diagnostics()
check("didChange（矢印・正常）: 診断なし", diags == [], json.dumps(diags, ensure_ascii=False))

ARROW_ERR_PROGRAM = (
    "class P { x: int; def __init__(self, x: int) { self.x = x; } }\n"
    "def main() {\n"
    "    p = P(1);\n"
    "    p <- 1;\n"
    "    return 0;\n"
    "}\n"
)
send({"jsonrpc": "2.0", "method": "textDocument/didChange",
      "params": {"textDocument": {"uri": URI, "version": 12},
                 "contentChanges": [{"text": ARROW_ERR_PROGRAM}]}})
diags = wait_diagnostics()
check("didChange（矢印・dunder なし）: 診断1件", len(diags) == 1, json.dumps(diags, ensure_ascii=False))
if len(diags) == 1:
    check("矢印・dunder なし: メッセージに「は使えません」",
          "は使えません" in diags[0]["message"], diags[0]["message"])
    r = diags[0]["range"]
    check("矢印・dunder なし: 範囲は <- の位置（line=3, char=6-8）",
          r["start"] == {"line": 3, "character": 6} and r["end"] == {"line": 3, "character": 8},
          json.dumps(r))
# 5.11 colon 形式（step 67）: インデント形式のプログラムは診断ゼロ
COLON_PROGRAM = (
    "def main():\n"
    "    x = 0\n"
    "    if (x == 0):\n"
    "        x = 42\n"
    "    return x\n"
)
send({"jsonrpc": "2.0", "method": "textDocument/didChange",
      "params": {"textDocument": {"uri": URI, "version": 13},
                 "contentChanges": [{"text": COLON_PROGRAM}]}})
diags = wait_diagnostics()
check("didChange（colon 形式）: 診断ゼロ", diags == [], json.dumps(diags, ensure_ascii=False))

# 5.12 dedent エラー（step 67）: どの段にも合わないインデントは、
# そのトークンの位置に診断が出る
DEDENT_PROGRAM = (
    "def main():\n"
    "    if (1 < 2):\n"
    "        x = 1\n"
    "      y = 2\n"
    "    return 0\n"
)
send({"jsonrpc": "2.0", "method": "textDocument/didChange",
      "params": {"textDocument": {"uri": URI, "version": 14},
                 "contentChanges": [{"text": DEDENT_PROGRAM}]}})
diags = wait_diagnostics()
check("didChange（dedent エラー）: 診断1件", len(diags) == 1, json.dumps(diags, ensure_ascii=False))
if len(diags) == 1:
    r = diags[0]["range"]
    check("dedent エラー: 範囲は y の位置（line=3, char=6-7）",
          r["start"] == {"line": 3, "character": 6} and r["end"] == {"line": 3, "character": 7},
          json.dumps(r))
    check("dedent エラー: メッセージに「インデントが揃っていません」",
          "インデントが揃っていません" in diags[0]["message"], diags[0]["message"])

# 5.13 パイプ else / elif（step 74）: `|` の糖衣を含むプログラムは診断ゼロ
PIPE_PROGRAM = (
    "def main():\n"
    "    x = 2\n"
    "    r = 0\n"
    "    if x == 1:\n"
    "        r = 1\n"
    "    | x == 2:\n"
    "        r = 2\n"
    "    |:\n"
    "        r = 3\n"
    "    return r\n"
)
send({"jsonrpc": "2.0", "method": "textDocument/didChange",
      "params": {"textDocument": {"uri": URI, "version": 15},
                 "contentChanges": [{"text": PIPE_PROGRAM}]}})
diags = wait_diagnostics()
check("didChange（パイプ else / elif）: 診断ゼロ", diags == [], json.dumps(diags, ensure_ascii=False))

# 5.14 構築の簡略化（step 76）: 引数なし構築と型引数つき構築は診断ゼロ、
# クラス要素の引数なし構築は構築位置に診断が出る
CTOR_OK_PROGRAM = (
    "def main() {\n"
    "    q = Deque();\n"
    "    q.push_back(1);\n"
    "    s = Deque<str>();\n"
    "    s.push_back(\"x\");\n"
    "    return q.len + s.len;\n"
    "}\n"
)
send({"jsonrpc": "2.0", "method": "textDocument/didChange",
      "params": {"textDocument": {"uri": URI, "version": 16},
                 "contentChanges": [{"text": CTOR_OK_PROGRAM}]}})
diags = wait_diagnostics()
check("didChange（引数なし構築・型引数）: 診断ゼロ", diags == [], json.dumps(diags, ensure_ascii=False))

# 要素型がゼロ値を作れないクラス（fn フィールドを持つ）には、引数なしの構築でファクトリを促す。
# int だけのフィールドを持つクラスは、今はゼロ値を自動で作れるので対象外
CTOR_ERR_PROGRAM = (
    "class Wrap { f: fn() -> int; def __init__(self, f: fn() -> int) { self.f = f; } }\n"
    "def main() {\n"
    "    q = Deque<Wrap>();\n"
    "    return 0;\n"
    "}\n"
)
send({"jsonrpc": "2.0", "method": "textDocument/didChange",
      "params": {"textDocument": {"uri": URI, "version": 17},
                 "contentChanges": [{"text": CTOR_ERR_PROGRAM}]}})
diags = wait_diagnostics()
errs = [d for d in diags if d.get("severity") == 1]
check("didChange（クラス要素の引数なし構築）: 診断1件", len(errs) == 1, json.dumps(diags, ensure_ascii=False))
if len(errs) == 1:
    check("クラス要素の引数なし構築: メッセージに「ファクトリを渡してください」",
          "ファクトリを渡してください" in errs[0]["message"], errs[0]["message"])
    r = errs[0]["range"]
    check("クラス要素の引数なし構築: 範囲は Deque の位置（line=2, char=8-13）",
          r["start"] == {"line": 2, "character": 8} and r["end"] == {"line": 2, "character": 13},
          json.dumps(r))

# 5.15 Pos と型を引数に渡す構築（step 77）: Pos2 の値・a[p]・型渡しは
# 診断ゼロ、次元の合わない a[p] は添字の位置に診断が出る
POS_OK_PROGRAM = (
    "def main() {\n"
    "    a = [[1, 2], [3, 4]];\n"
    "    p: Pos2 = {0, 1};\n"
    "    q = Deque(Pos2);\n"
    "    q <- p;\n"
    "    return a[p] + q.len;\n"
    "}\n"
)
send({"jsonrpc": "2.0", "method": "textDocument/didChange",
      "params": {"textDocument": {"uri": URI, "version": 18},
                 "contentChanges": [{"text": POS_OK_PROGRAM}]}})
diags = wait_diagnostics()
check("didChange（Pos リテラル・a[p]・型渡し構築）: 診断ゼロ", diags == [], json.dumps(diags, ensure_ascii=False))

POS_ERR_PROGRAM = (
    "def main() {\n"
    "    a = [[1, 2], [3, 4]];\n"
    "    return a[{1, 0, 1}];\n"
    "}\n"
)
send({"jsonrpc": "2.0", "method": "textDocument/didChange",
      "params": {"textDocument": {"uri": URI, "version": 19},
                 "contentChanges": [{"text": POS_ERR_PROGRAM}]}})
diags = wait_diagnostics()
check("didChange（a[p] の次元不一致）: 診断1件", len(diags) == 1, json.dumps(diags, ensure_ascii=False))
if len(diags) == 1:
    check("a[p] の次元不一致: メッセージに「3次元ですが」",
          "3次元ですが" in diags[0]["message"], diags[0]["message"])

# 5.16 未定義変数と __bool__（step 79）: 未定義の読み取りはタイポ候補
# つきの診断に、__bool__ の無いクラスを条件にすると診断が出る
UNDEF_PROGRAM = (
    "def main() {\n"
    "    count = 1;\n"
    "    return cuont;\n"
    "}\n"
)
send({"jsonrpc": "2.0", "method": "textDocument/didChange",
      "params": {"textDocument": {"uri": URI, "version": 20},
                 "contentChanges": [{"text": UNDEF_PROGRAM}]}})
diags = wait_diagnostics()
# step 148 以降は、タイポで読まれなかった `count` 自体の未使用警告も
# 併せて出るため、エラー（severity 1）だけを数える
errs = [d for d in diags if d.get("severity") == 1]
check("didChange（未定義変数）: 診断1件", len(errs) == 1, json.dumps(diags, ensure_ascii=False))
if len(errs) == 1:
    check("未定義変数: メッセージに「変数`cuont`は定義されていません」",
          "変数`cuont`は定義されていません" in errs[0]["message"], errs[0]["message"])
    check("未定義変数: メッセージにタイポ候補「もしかして `count` ですか」",
          "もしかして `count` ですか" in errs[0]["message"], errs[0]["message"])
    r = errs[0]["range"]
    check("未定義変数: 範囲は cuont の位置（line=2, char=11-16）",
          r["start"] == {"line": 2, "character": 11} and r["end"] == {"line": 2, "character": 16},
          json.dumps(r))

BOOL_PROGRAM = (
    "class P { x: int; def __init__(self, x: int) { self.x = x; } }\n"
    "def main() {\n"
    "    p = P(1);\n"
    "    if (p) { return 1; }\n"
    "    return 0;\n"
    "}\n"
)
send({"jsonrpc": "2.0", "method": "textDocument/didChange",
      "params": {"textDocument": {"uri": URI, "version": 21},
                 "contentChanges": [{"text": BOOL_PROGRAM}]}})
diags = wait_diagnostics()
check("didChange（__bool__ の無いクラスの条件）: 診断1件", len(diags) == 1, json.dumps(diags, ensure_ascii=False))
if len(diags) == 1:
    check("__bool__ の無いクラス: メッセージに「条件に使えません」",
          "条件に使えません" in diags[0]["message"], diags[0]["message"])

# 5.17 f-string（step 93）: 正常な f-string は診断ゼロ。式の中の
# 未定義変数は、文字列の中でも元の位置に診断が出る（部分式を実
# ソースの位置でトークン化するため、列がずれない）
FSTRING_OK_PROGRAM = (
    "def main() {\n"
    "    x = 42;\n"
    "    s = f\"v={x} and {x + 1}\";\n"
    "    return s.len;\n"
    "}\n"
)
send({"jsonrpc": "2.0", "method": "textDocument/didChange",
      "params": {"textDocument": {"uri": URI, "version": 22},
                 "contentChanges": [{"text": FSTRING_OK_PROGRAM}]}})
diags = wait_diagnostics()
check("didChange（f-string・正常）: 診断ゼロ", diags == [], json.dumps(diags, ensure_ascii=False))

FSTRING_ERR_PROGRAM = (
    "def main() {\n"
    "    s = f\"ab{zzz}\";\n"
    "    return 0;\n"
    "}\n"
)
send({"jsonrpc": "2.0", "method": "textDocument/didChange",
      "params": {"textDocument": {"uri": URI, "version": 23},
                 "contentChanges": [{"text": FSTRING_ERR_PROGRAM}]}})
diags = wait_diagnostics()
errs = [d for d in diags if d.get("severity") == 1]
check("didChange（f-string・未定義変数）: 診断2件（未定義＋埋め込み不可）",
      len(errs) == 2, json.dumps(diags, ensure_ascii=False))
if len(errs) == 2:
    check("f-string・未定義変数: 1件目に「変数`zzz`は定義されていません」",
          "変数`zzz`は定義されていません" in errs[0]["message"], errs[0]["message"])
    r = errs[0]["range"]
    check("f-string・未定義変数: 範囲は zzz の位置（line=1, char=13-16）",
          r["start"] == {"line": 1, "character": 13} and r["end"] == {"line": 1, "character": 16},
          json.dumps(r))
    check("f-string・未定義変数: 2件目に「f-string に埋め込めません」",
          "f-string に埋め込めません" in errs[1]["message"], errs[1]["message"])

# 5.18 意味ハイライト（step 141）: 色見本プログラムへ
# semanticTokens/full を要求し、デコードした種別が対応表どおりか、
# 日本語コメントを含む行で列がずれないかを確認する
SEM_URI = "file:///tmp/spell_lsp_semantic.sp"
SEM_PROGRAM = (
    "# 色見本プログラム (TODO: 比較用)\n"
    "/* 対応する Python と同じ意味です */\n"
    "\n"
    "class Point:\n"
    "    x: int\n"
    "    y: int\n"
    "    def __init__(self, x: int, y: int):\n"
    "        self.x = x\n"
    "        self.y = y\n"
    "    def __add__(self, o: Point) -> Point:\n"
    "        return Point(self.x + o.x, self.y + o.y)\n"
    "    def len2(self) -> int:\n"
    "        return self.x * self.x + self.y * self.y\n"
    "\n"
    "def judge(n: int) -> str:\n"
    "    if n >= 90:\n"
    "        return \"A\"\n"
    "    elif n >= 50:\n"
    "        return \"B\"\n"
    "    else:\n"
    "        return \"C\"\n"
    "\n"
    "def main():\n"
    "    p = Point(3, 4) + Point(1, 2)\n"
    "    xs = [1, 2, 3, 4, 5]\n"
    "    xs <- 6\n"
    "    total = [v * 2 v@xs if v % 2 == 0].sum()\n"
    "    d = (v: int) -> int => v ** 2\n"
    "    flag = true && !false\n"
    "    msg = f\"p=({p.x},{p.y}) total={total} d={d(3)}\\t!\"\n"
    "    << msg\n"
    "    << judge(72)\n"
    "    ?flag: << 1\n"
    "    i = 0\n"
    "    s = 0\n"
    "    @? i < 5:\n"
    "        i += 1\n"
    "        ?i == 3: ^\n"
    "        s += i\n"
    "    << s\n"
    "    j@1..=3: << j\n"
    "    for k in 2: << k\n"
)
SEM_TYPES = ["class", "type", "function", "method", "parameter", "variable", "property", "comment"]


def decode_sem_tokens(data, text):
    # LSP の相対エンコーディングを (行, 列, 長さ, 種別, 修飾子, 文字列)
    # へ戻す。列は UTF-16 単位（このスモークは utf-8 を提示しない）
    lines = text.split("\n")
    out = []
    line = 0
    char = 0
    for i in range(0, len(data), 5):
        dl, dc, ln, ty, md = data[i:i + 5]
        if dl == 0:
            char += dc
        else:
            line += dl
            char = dc
        # UTF-16 単位の列を Python の文字列インデックスへ変換する
        units = [2 if ord(c) > 0xFFFF else 1 for c in lines[line]]
        start = None
        acc = 0
        for j, u in enumerate(units):
            if acc == char:
                start = j
                break
            acc += u
        s = ""
        if start is not None:
            acc = 0
            j = start
            while acc < ln and j < len(lines[line]):
                s += lines[line][j]
                acc += units[j]
                j += 1
        out.append({"line": line, "char": char, "len": ln,
                    "type": SEM_TYPES[ty], "mods": md, "text": s})
    return out


def sem_find(tokens, line, text, type_=None):
    for t in tokens:
        if t["line"] == line and t["text"] == text and (type_ is None or t["type"] == type_):
            return t
    return None


send({"jsonrpc": "2.0", "method": "textDocument/didOpen",
      "params": {"textDocument": {"uri": SEM_URI, "languageId": "spell", "version": 1, "text": SEM_PROGRAM}}})
diags = wait_diagnostics()
check("意味ハイライト: 色見本は診断ゼロ", diags == [], json.dumps(diags, ensure_ascii=False))
send({"jsonrpc": "2.0", "id": 10, "method": "textDocument/semanticTokens/full",
      "params": {"textDocument": {"uri": SEM_URI}}})
resp = wait_for(lambda m: m.get("id") == 10, "semanticTokens/full 応答")
sem_data = resp.get("result", {}).get("data", [])
check("意味ハイライト: データは5の倍数", len(sem_data) % 5 == 0 and len(sem_data) > 0,
      "len=%d" % len(sem_data))
sem_tokens = decode_sem_tokens(sem_data, SEM_PROGRAM)
t0 = sem_tokens[0] if sem_tokens else {}
check("意味ハイライト: 1行目はコメント全体（日本語でも長さ22＝バイト数でない）",
      t0.get("type") == "comment" and t0.get("line") == 0 and t0.get("char") == 0 and t0.get("len") == 22,
      json.dumps(t0, ensure_ascii=False))
t1 = sem_tokens[1] if len(sem_tokens) > 1 else {}
check("意味ハイライト: 2行目はブロックコメント全体（長さ25）",
      t1.get("type") == "comment" and t1.get("line") == 1 and t1.get("len") == 25,
      json.dumps(t1, ensure_ascii=False))
check("意味ハイライト: クラス定義 Point は class",
      sem_find(sem_tokens, 3, "Point", "class") is not None)
check("意味ハイライト: フィールド x は property、注釈 int は type",
      sem_find(sem_tokens, 4, "x", "property") is not None
      and sem_find(sem_tokens, 4, "int", "type") is not None)
self_tok = sem_find(sem_tokens, 6, "self", "variable")
check("意味ハイライト: self は variable + selfRef(2)",
      self_tok is not None and self_tok["mods"] & 2,
      json.dumps(self_tok, ensure_ascii=False))
check("意味ハイライト: 引数 x は parameter",
      sem_find(sem_tokens, 6, "x", "parameter") is not None)
check("意味ハイライト: self.x の x は property",
      sem_find(sem_tokens, 7, "x", "property") is not None)
add_tok = sem_find(sem_tokens, 9, "__add__", "method")
check("意味ハイライト: メソッド定義 __add__ は method + declaration(1)",
      add_tok is not None and add_tok["mods"] & 1,
      json.dumps(add_tok, ensure_ascii=False))
check("意味ハイライト: 引数注釈の Point は class",
      sem_find(sem_tokens, 9, "Point", "class") is not None)
judge_def = sem_find(sem_tokens, 14, "judge", "function")
judge_call = sem_find(sem_tokens, 31, "judge", "function")
check("意味ハイライト: judge 定義は function + declaration、呼び出しは function",
      judge_def is not None and judge_def["mods"] & 1
      and judge_call is not None and not (judge_call["mods"] & 1),
      json.dumps([judge_def, judge_call], ensure_ascii=False))
check("意味ハイライト: .sum は method（内包表記の融合形でも）",
      sem_find(sem_tokens, 26, "sum", "method") is not None)
check("意味ハイライト: fn の引数 v は parameter",
      sem_find(sem_tokens, 27, "v", "parameter") is not None)
check("意味ハイライト: ローカル変数 total は variable",
      sem_find(sem_tokens, 26, "total", "variable") is not None)
send({"jsonrpc": "2.0", "id": 11, "method": "textDocument/semanticTokens/full",
      "params": {"textDocument": {"uri": "file:///tmp/spell_lsp_never_opened.sp"}}})
resp = wait_for(lambda m: m.get("id") == 11, "semanticTokens/full（未知の文書）応答")
check("意味ハイライト: 開いていない文書は空のデータ",
      resp.get("result", {}).get("data") == [], json.dumps(resp.get("result"), ensure_ascii=False))
send({"jsonrpc": "2.0", "method": "textDocument/didClose",
      "params": {"textDocument": {"uri": SEM_URI}}})
diags = wait_diagnostics()
check("意味ハイライト: didClose で空の診断", diags == [], json.dumps(diags, ensure_ascii=False))

# 5.19 複数行ブロックコメント: 意味トークンは1行に収まる必要がある
# ため、行ごとに分割されて返ること
ML_URI = "file:///tmp/spell_lsp_multiline.sp"
ML_PROGRAM = (
    "def main():\n"
    "    /* one\n"
    "       two\n"
    "       three */\n"
    "    return 0\n"
)
send({"jsonrpc": "2.0", "method": "textDocument/didOpen",
      "params": {"textDocument": {"uri": ML_URI, "languageId": "spell", "version": 1, "text": ML_PROGRAM}}})
diags = wait_diagnostics()
check("複数行コメント: 診断ゼロ", diags == [], json.dumps(diags, ensure_ascii=False))
send({"jsonrpc": "2.0", "id": 12, "method": "textDocument/semanticTokens/full",
      "params": {"textDocument": {"uri": ML_URI}}})
resp = wait_for(lambda m: m.get("id") == 12, "semanticTokens/full（複数行コメント）応答")
ml_tokens = decode_sem_tokens(resp.get("result", {}).get("data", []), ML_PROGRAM)
ml_comments = [(t["line"], t["char"], t["len"]) for t in ml_tokens if t["type"] == "comment"]
check("複数行コメント: 行ごとに3トークンへ分割される",
      ml_comments == [(1, 4, 6), (2, 0, 10), (3, 0, 15)],
      json.dumps(ml_comments))
send({"jsonrpc": "2.0", "method": "textDocument/didClose",
      "params": {"textDocument": {"uri": ML_URI}}})
diags = wait_diagnostics()
check("複数行コメント: didClose で空の診断", diags == [], json.dumps(diags, ensure_ascii=False))

# 5.20 未定義変数の検出（step 144）: 複合代入の対象は読み＋書きであり、
# 束縛にはならない。型検査（step 79）が対象へ型を記録する都合で
# すり抜けていた形を、LSP 側の走査が拾って診断に足す。素の読み取りは
# step 79 と重複しない（同じ位置・同じ文言は1件だけ）
UNDEF_OPASSIGN_PROGRAM = (
    "def main():\n"
    "    x += 1\n"
    "    print(x)\n"
)
send({"jsonrpc": "2.0", "method": "textDocument/didChange",
      "params": {"textDocument": {"uri": URI, "version": 30},
                 "contentChanges": [{"text": UNDEF_OPASSIGN_PROGRAM}]}})
diags = wait_diagnostics()
undef_diags = [d for d in diags if "は定義されていません" in d["message"]]
check("didChange（複合代入のみの未定義変数）: 未定義の診断2件（対象と後続の読み）",
      len(undef_diags) == 2, json.dumps(diags, ensure_ascii=False))
if len(undef_diags) == 2:
    starts = sorted((d["range"]["start"]["line"], d["range"]["start"]["character"]) for d in undef_diags)
    check("複合代入の未定義: 位置は対象（line=1, char=4）と print の引数（line=2, char=10）",
          starts == [(1, 4), (2, 10)], json.dumps(starts))
    check("複合代入の未定義: severity は Error(1)",
          all(d.get("severity") == 1 for d in undef_diags), json.dumps(undef_diags, ensure_ascii=False))

UNDEF_PLAIN_PROGRAM = (
    "def main():\n"
    "    print(x)\n"
)
send({"jsonrpc": "2.0", "method": "textDocument/didChange",
      "params": {"textDocument": {"uri": URI, "version": 31},
                 "contentChanges": [{"text": UNDEF_PLAIN_PROGRAM}]}})
diags = wait_diagnostics()
undef_diags = [d for d in diags if "は定義されていません" in d["message"]]
check("didChange（素の未定義読み）: step 79 と重複せず未定義の診断1件",
      len(undef_diags) == 1, json.dumps(diags, ensure_ascii=False))

UNDEF_MIXED_PROGRAM = (
    "def main():\n"
    "    y: int = 1 < 2\n"
    "    x -= 1\n"
    "    print(y)\n"
)
send({"jsonrpc": "2.0", "method": "textDocument/didChange",
      "params": {"textDocument": {"uri": URI, "version": 32},
                 "contentChanges": [{"text": UNDEF_MIXED_PROGRAM}]}})
diags = wait_diagnostics()
check("didChange（型エラー＋複合代入の未定義）: 診断が併存して2件",
      len(diags) == 2
      and any("は定義されていません" in d["message"] for d in diags)
      and any("が代入されています" in d["message"] for d in diags),
      json.dumps(diags, ensure_ascii=False))

UNDEF_CAPTURE_PROGRAM = (
    "def main():\n"
    "    a = 5\n"
    "    f = () -> int => a\n"
    "    print(f())\n"
)
send({"jsonrpc": "2.0", "method": "textDocument/didChange",
      "params": {"textDocument": {"uri": URI, "version": 33},
                 "contentChanges": [{"text": UNDEF_CAPTURE_PROGRAM}]}})
diags = wait_diagnostics()
check("didChange（捕捉された束縛済み変数）: 診断ゼロ", diags == [], json.dumps(diags, ensure_ascii=False))

# 長い識別子（70文字）でも診断メッセージの名前が切り詰められない
# （名前はトークンの (str, len) をそのまま使う）
LONG_NAME = "a" * 70
UNDEF_LONG_PROGRAM = (
    "def main():\n"
    "    " + LONG_NAME + " += 1\n"
)
send({"jsonrpc": "2.0", "method": "textDocument/didChange",
      "params": {"textDocument": {"uri": URI, "version": 34},
                 "contentChanges": [{"text": UNDEF_LONG_PROGRAM}]}})
diags = wait_diagnostics()
undef_diags = [d for d in diags if "は定義されていません" in d["message"]]
check("didChange（70文字の未定義変数）: 診断1件で名前が全文出る",
      len(undef_diags) == 1 and LONG_NAME in undef_diags[0]["message"],
      json.dumps(diags, ensure_ascii=False))

# 5.21 未使用変数の警告（step 148）: 束縛されたのに読みが一度も無い
# 変数を severity Warning(2) で出す。対象はローカル・グローバル・
# ループ変数で、引数と `_` 始まりの名前は対象外。複合代入の対象や
# 捕捉は読みに数え、書き戻しループ変数の本体での代入は使用とみなす
UNUSED_LOCAL_PROGRAM = (
    "def main():\n"
    "    x = 5\n"
    "    y = 6\n"
    "    print(y)\n"
)
send({"jsonrpc": "2.0", "method": "textDocument/didChange",
      "params": {"textDocument": {"uri": URI, "version": 35},
                 "contentChanges": [{"text": UNUSED_LOCAL_PROGRAM}]}})
diags = wait_diagnostics()
warn_diags = [d for d in diags if "は使われていません" in d["message"]]
check("didChange（未使用ローカル）: 警告1件だけ（使った y には出ない）",
      len(diags) == 1 and len(warn_diags) == 1, json.dumps(diags, ensure_ascii=False))
if len(warn_diags) == 1:
    d = warn_diags[0]
    check("未使用ローカル: severity は Warning(2)", d.get("severity") == 2,
          json.dumps(d, ensure_ascii=False))
    r = d["range"]
    check("未使用ローカル: 位置は最初の束縛（line=1, char=4-5）",
          r["start"] == {"line": 1, "character": 4} and r["end"] == {"line": 1, "character": 5},
          json.dumps(r))

UNUSED_LOOP_GLOBAL_PROGRAM = (
    "g = 5\n"
    "def main():\n"
    "    i@3:\n"
    "        print(1)\n"
    "    print(0)\n"
)
send({"jsonrpc": "2.0", "method": "textDocument/didChange",
      "params": {"textDocument": {"uri": URI, "version": 36},
                 "contentChanges": [{"text": UNUSED_LOOP_GLOBAL_PROGRAM}]}})
diags = wait_diagnostics()
warn_diags = [d for d in diags if "は使われていません" in d["message"]]
starts = sorted((d["range"]["start"]["line"], d["range"]["start"]["character"]) for d in warn_diags)
check("didChange（未使用グローバル＋未使用ループ変数）: 警告2件",
      len(warn_diags) == 2 and starts == [(0, 0), (2, 4)], json.dumps(diags, ensure_ascii=False))
check("未使用グローバル＋ループ変数: severity は全て Warning(2)",
      all(d.get("severity") == 2 for d in warn_diags), json.dumps(warn_diags, ensure_ascii=False))

UNUSED_EXEMPT_PROGRAM = (
    "def f(a: int) -> int:\n"
    "    return 0\n"
    "def main():\n"
    "    _tmp = 5\n"
    "    a = 5\n"
    "    h = () -> int => a\n"
    "    print(f(1) + h())\n"
)
send({"jsonrpc": "2.0", "method": "textDocument/didChange",
      "params": {"textDocument": {"uri": URI, "version": 37},
                 "contentChanges": [{"text": UNUSED_EXEMPT_PROGRAM}]}})
diags = wait_diagnostics()
check("didChange（引数・`_` 始まり・捕捉のみ使用）: 診断ゼロ",
      diags == [], json.dumps(diags, ensure_ascii=False))

UNUSED_READ_FORMS_PROGRAM = (
    "def main():\n"
    "    x = 0\n"
    "    x += 1\n"
    "    a = [1, 2, 3]\n"
    "    v@a:\n"
    "        v = 0\n"
    "    print(a)\n"
)
send({"jsonrpc": "2.0", "method": "textDocument/didChange",
      "params": {"textDocument": {"uri": URI, "version": 38},
                 "contentChanges": [{"text": UNUSED_READ_FORMS_PROGRAM}]}})
diags = wait_diagnostics()
check("didChange（複合代入の対象・書き戻しループ変数）: 診断ゼロ",
      diags == [], json.dumps(diags, ensure_ascii=False))

# 5.22 未使用警告の捕捉の対応づけ（step 148 修正）: ラムダが捕捉する
# のが関数の同名引数の場合、捕捉は引数を指すので、無関係な同名
# グローバルは「使用済み」にならず警告が出る。逆に、グローバルを
# 本当に捕捉している場合は警告は出ない
CAPTURE_PARAM_SHADOW_PROGRAM = (
    "x = 1\n"
    "def f(x: int) -> int:\n"
    "    g = () -> int => x\n"
    "    return g()\n"
    "print(f(2))\n"
)
send({"jsonrpc": "2.0", "method": "textDocument/didChange",
      "params": {"textDocument": {"uri": URI, "version": 39},
                 "contentChanges": [{"text": CAPTURE_PARAM_SHADOW_PROGRAM}]}})
diags = wait_diagnostics()
warn_diags = [d for d in diags if "は使われていません" in d["message"]]
check("didChange（引数に遮られたグローバル）: 未使用警告1件",
      len(diags) == 1 and len(warn_diags) == 1, json.dumps(diags, ensure_ascii=False))
if len(warn_diags) == 1:
    d = warn_diags[0]
    check("引数に遮られたグローバル: severity は Warning(2)", d.get("severity") == 2,
          json.dumps(d, ensure_ascii=False))
    r = d["range"]
    check("引数に遮られたグローバル: 位置はグローバルの束縛（line=0, char=0-1）",
          r["start"] == {"line": 0, "character": 0} and r["end"] == {"line": 0, "character": 1},
          json.dumps(r))

CAPTURE_GLOBAL_PROGRAM = (
    "x = 1\n"
    "def f(a: int) -> int:\n"
    "    g = () -> int => x\n"
    "    return g() + a\n"
    "print(f(2))\n"
)
send({"jsonrpc": "2.0", "method": "textDocument/didChange",
      "params": {"textDocument": {"uri": URI, "version": 40},
                 "contentChanges": [{"text": CAPTURE_GLOBAL_PROGRAM}]}})
diags = wait_diagnostics()
check("didChange（グローバルを本当に捕捉）: 診断ゼロ",
      diags == [], json.dumps(diags, ensure_ascii=False))

# 5.23 print のシャドウ判定（step 151 修正）: クラス print の定義でも
# 型検査と同じくシャドウ扱いになり、名前つき引数の形は組み込みの
# オプションではなく代入式として走査される（対象の qq が束縛として
# 集められ、未使用の警告が出る。関数 print の場合と同じ扱い）
CLASS_PRINT_PROGRAM = (
    "class print { x: int; }\n"
    "def main():\n"
    "    print(qq = 1)\n"
)
send({"jsonrpc": "2.0", "method": "textDocument/didChange",
      "params": {"textDocument": {"uri": URI, "version": 41},
                 "contentChanges": [{"text": CLASS_PRINT_PROGRAM}]}})
diags = wait_diagnostics()
unused_diags = [d for d in diags if "は使われていません" in d["message"] and "`qq`" in d["message"]]
check("didChange（クラス print のシャドウ）: 名前つき引数の対象 qq が未使用警告になる",
      len(unused_diags) == 1, json.dumps(diags, ensure_ascii=False))

# 5.23 トップレベルのブロックと名前への入力（step 193）
for version, program, expected in [
    (42, "x = 9\n{\n    x := 0\n    >> x\n    print(x)\n}\nprint(x)\n", []),
    (43, "x = 9\n{\n    >> x\n}\nprint(x)\n",
     [(2, 7, "外側の変数と同名です")]),
    (44, "{\n    x := 1\n    print(x)\n}\nreturn x\n",
     [(4, 7, "そのブロックの外からは見えません")]),
    (45, "def f() {\n    >> x\n    print(x)\n}\nx = 0\nprint(x)\n",
     [(1, 7, "外側の変数と同名です")]),
]:
    send({"jsonrpc": "2.0", "method": "textDocument/didChange",
          "params": {"textDocument": {"uri": URI, "version": version},
                     "contentChanges": [{"text": program}]}})
    diags = wait_diagnostics()
    errors = [d for d in diags if d.get("severity") == 1]
    check("step 193: ブロックスコープの診断 %d" % version,
          len(errors) == len(expected) and all(
              d["range"]["start"] == {"line": line, "character": char}
              and message in d["message"]
              for d, (line, char, message) in zip(errors, expected)),
          json.dumps(diags, ensure_ascii=False))

# 6. didClose: 空の診断が送られて消える
send({"jsonrpc": "2.0", "method": "textDocument/didClose",
      "params": {"textDocument": {"uri": URI}}})
diags = wait_diagnostics()
check("didClose: 空の診断", diags == [], json.dumps(diags, ensure_ascii=False))

# 7. shutdown / exit
send({"jsonrpc": "2.0", "id": 2, "method": "shutdown", "params": None})
resp = wait_for(lambda m: m.get("id") == 2, "shutdown 応答")
check("shutdown: result は null", resp.get("result") is None and "error" not in resp, json.dumps(resp))
send({"jsonrpc": "2.0", "method": "exit"})
code = proc.wait(timeout=10)
check("exit: 終了コード 0", code == 0, "code=%s" % code)


# 8. 別プロセスでの交渉と utf-8 セッション
class MiniServer:
    """initialize の交渉や utf-8 セッションを試すための使い捨て接続。"""

    def __init__(self):
        self.p = subprocess.Popen([SERVER], stdin=subprocess.PIPE, stdout=subprocess.PIPE)
        self.buf = b""

    def send(self, obj):
        body = json.dumps(obj).encode("utf-8")
        self.p.stdin.write(b"Content-Length: %d\r\n\r\n" % len(body) + body)
        self.p.stdin.flush()

    def read(self):
        while True:
            header, sep, rest = self.buf.partition(b"\r\n\r\n")
            if sep:
                length = None
                for line in header.split(b"\r\n"):
                    if line.lower().startswith(b"content-length:"):
                        length = int(line.split(b":", 1)[1].strip())
                if length is not None and len(rest) >= length:
                    body, self.buf = rest[:length], rest[length:]
                    return json.loads(body.decode("utf-8"))
            chunk = os.read(self.p.stdout.fileno(), 65536)
            if not chunk:
                raise EOFError("サーバーが終了しました")
            self.buf += chunk

    def request(self, obj):
        self.send(obj)
        while True:
            m = self.read()
            if m.get("id") == obj.get("id"):
                return m

    def initialize(self, encs):
        params = {"processId": None, "rootUri": None, "capabilities": {}}
        if encs is not None:
            params["capabilities"] = {"general": {"positionEncodings": encs}}
        resp = self.request({"jsonrpc": "2.0", "id": 1, "method": "initialize", "params": params})
        return resp.get("result", {}).get("capabilities", {})

    def close(self):
        try:
            self.send({"jsonrpc": "2.0", "method": "exit"})
            self.p.wait(timeout=10)
        except Exception:
            self.p.kill()


# 8.1 交渉は提示順: 先に utf-16 があれば utf-16、対応しないものを
# 飛ばして最初の対応可能（utf-8）を選ぶ
s = MiniServer()
caps = s.initialize(["utf-16", "utf-8"])
check("交渉: [utf-16, utf-8] は提示順で utf-16（positionEncoding なし）",
      "positionEncoding" not in caps, json.dumps(caps))
s.close()
s = MiniServer()
caps = s.initialize(["utf-32", "utf-8"])
check("交渉: [utf-32, utf-8] は対応する最初の utf-8",
      caps.get("positionEncoding") == "utf-8", json.dumps(caps))

# 8.2 utf-8 セッション: 列と長さはバイト単位（日本語・絵文字で確認）
U8_URI = "file:///tmp/spell_lsp_utf8.sp"
U8_PROGRAM = (
    "def main():\n"
    "    # コメント🎉\n"
    "    x = 1 /* 複数行\n"
    "       続き */\n"
    "    return x\n"
)
s.send({"jsonrpc": "2.0", "method": "initialized", "params": {}})
s.send({"jsonrpc": "2.0", "method": "textDocument/didOpen",
        "params": {"textDocument": {"uri": U8_URI, "languageId": "spell", "version": 1, "text": U8_PROGRAM}}})
resp = s.request({"jsonrpc": "2.0", "id": 10, "method": "textDocument/semanticTokens/full",
                  "params": {"textDocument": {"uri": U8_URI}}})


def decode_sem_tokens_bytes(data, text):
    # utf-8 セッション用: 列・長さはバイト単位としてデコードする
    lines = [ln.encode("utf-8") for ln in text.split("\n")]
    out = []
    line = 0
    char = 0
    for i in range(0, len(data), 5):
        dl, dc, ln, ty, md = data[i:i + 5]
        if dl == 0:
            char += dc
        else:
            line += dl
            char = dc
        s = lines[line][char:char + ln].decode("utf-8")
        out.append({"line": line, "char": char, "len": ln,
                    "type": SEM_TYPES[ty], "mods": md, "text": s})
    return out


u8_tokens = decode_sem_tokens_bytes(resp.get("result", {}).get("data", []), U8_PROGRAM)
u8_comments = [(t["line"], t["char"], t["len"], t["text"]) for t in u8_tokens if t["type"] == "comment"]
check("utf-8: コメントはバイト単位で分割・長さが返る",
      u8_comments == [(1, 4, 18, "# コメント🎉"), (2, 10, 12, "/* 複数行"), (3, 0, 16, "       続き */")],
      json.dumps(u8_comments, ensure_ascii=False))
check("utf-8: 変数 x の位置もバイト単位（line=2, char=4 / line=4, char=11）",
      sem_find(u8_tokens, 2, "x", "variable") is not None
      and sem_find(u8_tokens, 2, "x", "variable")["char"] == 4
      and sem_find(u8_tokens, 4, "x", "variable") is not None
      and sem_find(u8_tokens, 4, "x", "variable")["char"] == 11,
      json.dumps(u8_tokens, ensure_ascii=False))
s.close()

print("---")
if failures:
    print("%d 件失敗" % failures)
    sys.exit(1)
print("すべて成功")
