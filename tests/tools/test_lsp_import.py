#!/usr/bin/env python3
"""自作モジュールの相対 import を、サーバーの cwd ではなく文書の場所で解決すること。

サーバーを文書とは別のディレクトリで起動し、
同じディレクトリ・サブディレクトリ・日本語や空白を含むパス（URI は
パーセントエンコード）のモジュールを import できること、
解決できない import は import 文の行に出ること、循環 import で
自分自身を二重に読まないことを確かめる。
"""
import sys
import tempfile
from pathlib import Path
from urllib.parse import quote

sys.path.insert(0, str(Path(__file__).resolve().parent))
from lsp_client import LspClient

CASES = {
    "star": ("from mylib import *\nprint(triple(2))\n", []),
    "names": ("from mylib import triple\nprint(triple(2))\n", []),
    "plain": ("import mylib\nprint(triple(2))\n", []),
    "sub": ("from sub.helper import *\nprint(sq(2))\n", []),
}


def uri_of(path):
    return "file://" + quote(str(path))


with tempfile.TemporaryDirectory() as tmp:
    root = Path(tmp)
    other = root / "elsewhere"          # サーバーの起動ディレクトリ（文書とは無関係）
    other.mkdir()
    for project in (root / "proj", root / "日本 語 proj"):
        (project / "sub").mkdir(parents=True)
        (project / "mylib.sp").write_text("def triple(x: int) -> int:\n    return x * 3\n")
        (project / "sub" / "helper.sp").write_text("def sq(x: int) -> int:\n    return x * x\n")
        (project / "main.sp").write_text("def twice(x: int) -> int:\n    return x\n")  # ディスク上の古い版
        (project / "cyc.sp").write_text("from main import *\ndef twice(x: int) -> int:\n    return x * 2\n")

    with LspClient(["utf-8"], cwd=str(other)) as client:
        for project in (root / "proj", root / "日本 語 proj"):
            main = project / "main.sp"
            uri = uri_of(main)
            for name, (source, expected) in CASES.items():
                diags = client.open_and_check(uri, source)
                errors = [d["message"] for d in diags if d["severity"] == 1]
                assert errors == expected, (project.name, name, diags)

            # ホバーもインポート先の関数を引ける
            client.open_and_check(uri, CASES["star"][0])
            hover = client.hover(uri, 1, 6)
            assert hover and hover["contents"]["value"].startswith("```spell\ndef triple(x: int) -> int"), hover

            # 解決できない import は import 文の行に出る（0:0 ではない）
            diags = client.open_and_check(uri, "\nfrom nolib import *\nprint(1)\n")
            assert len(diags) == 1 and "nolib" in diags[0]["message"], diags
            rng = diags[0]["range"]
            assert rng["start"] == {"line": 1, "character": 0}, diags
            assert rng["end"]["line"] == 1 and rng["end"]["character"] > 0, diags

            diags = client.open_and_check(uri, "from mylib import nothere\nprint(1)\n")
            errors = [d for d in diags if d["severity"] == 1]
            assert len(errors) == 1 and "nothere" in errors[0]["message"], diags
            assert errors[0]["range"]["start"] == {"line": 0, "character": 0}, errors
            assert errors[0]["range"]["end"]["character"] > 0, errors

            # 循環 import: 自分自身をディスクから読み直して二重定義にならない
            diags = client.open_and_check(uri, "from cyc import *\ndef main_fn() -> int:\n    return twice(1)\nprint(main_fn())\n")
            assert [d for d in diags if d["severity"] == 1] == [], diags

        # file: 以外の URI は従来どおり（cwd 基準）。落ちずに診断が返る
        diags = client.open_and_check("untitled:Untitled-1", "print(1)\n")
        assert diags == [], diags

    # cwd が文書のディレクトリでも同じ結果になる
    with LspClient(["utf-8"], cwd=str(root / "proj")) as client:
        diags = client.open_and_check(uri_of(root / "proj" / "main.sp"), CASES["sub"][0])
        assert [d for d in diags if d["severity"] == 1] == [], diags

print("lsp import: passed")
