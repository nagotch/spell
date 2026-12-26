#!/usr/bin/env python3
"""prelude.sp と標準ライブラリ（src/std/*.sp）を開いても誤診断が出ないこと。

組み込みの prelude と二重定義になったり、遅延ロードの前提が崩れて
「既に定義されています」「型が定義されていません」が出ていた。
標準モジュールを編集している間も、本当のエラーは本文の位置に出ること、
意味トークンとホバーが動くこと、別の場所に置いた同名ファイルでも
同じであることを確かめる。
"""
import shutil
import sys
import tempfile
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from lsp_client import LspClient

SRC = Path(__file__).resolve().parents[2] / "src"
FILES = [SRC / "prelude.sp"] + sorted((SRC / "std").glob("*.sp"))


def uri_of(path):
    return "file://" + str(path)


with LspClient(["utf-8"], timeout=60) as client:
    # 1. すべて診断 0 件
    for path in FILES:
        diags = client.open_and_check(uri_of(path), path.read_text())
        assert diags == [], (path.name, [(d["range"]["start"], d["message"]) for d in diags][:5])

    # 2. 標準モジュールに本当のエラーを足すと、その位置に出る（既存の誤診断は出ない）
    algo = SRC / "std" / "algo.sp"
    text = algo.read_text()
    lines = text.count("\n")
    broken = text + '\ndef __lsp_probe() -> int:\n    return "s"\n'
    diags = client.open_and_check(uri_of(algo), broken, 2)
    assert len(diags) == 1, diags
    assert diags[0]["severity"] == 1 and diags[0]["range"]["start"]["line"] >= lines, diags

    # 3. 元に戻すと消える
    diags = client.open_and_check(uri_of(algo), text, 3)
    assert diags == [], diags

    # 4. 意味トークンとホバー
    reply = client.request("textDocument/semanticTokens/full",
                           {"textDocument": {"uri": uri_of(algo)}})
    assert len(reply["result"]["data"]) > 0, reply
    lines_of = text.split("\n")
    for number, line in enumerate(lines_of):
        if line.startswith("def first_true"):
            hover = client.hover(uri_of(algo), number, 4)
            assert hover is not None and "first_true" in hover["contents"]["value"], hover
            break
    else:
        raise AssertionError("first_true の定義が見つかりません")

    # 5. 別の場所に置いた std ディレクトリ・prelude.sp でも誤診断が出ない
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        shutil.copytree(SRC / "std", root / "std")
        shutil.copy(SRC / "prelude.sp", root / "prelude.sp")
        for path in [root / "prelude.sp"] + sorted((root / "std").glob("*.sp")):
            diags = client.open_and_check(uri_of(path), path.read_text())
            assert diags == [], (str(path), [(d["range"]["start"], d["message"]) for d in diags][:5])

print("lsp std open: %d files passed" % len(FILES))

# 6. payload の無い enum バリアント（None）は、利用者の文書でも未定義に数えない
with LspClient(["utf-8"]) as client:
    source = ("def first(k: int) -> Option<int>:\n"
              "    if k == 0 { return None; }\n"
              "    return Some(k)\n"
              "r = first(1)\n")
    diags = client.open_and_check("file:///tmp/spell-lsp-none.sp", source)
    assert not [d for d in diags if "定義されていません" in d["message"]], diags
print("lsp none variant passed")
