#!/usr/bin/env python3
"""コロン抜けを診断し、インデントされた本体とその後の文の解析を続ける。"""
from lsp_client import LspClient

SOURCE = """def main():
    total = 0
    x@[1, 2]
        total += x
        ? x > 1: total += x
    print(total)
"""
MESSAGE = "改行して本体を書くには`:`が必要です"

with LspClient(["utf-8"]) as client:
    uri = "file:///tmp/spell-lsp-missing-colon.sp"
    diagnostics = client.open_and_check(uri, SOURCE)
    assert [d["message"] for d in diagnostics] == [MESSAGE], diagnostics
    assert diagnostics[0]["severity"] == 1, diagnostics
    assert diagnostics[0]["range"]["start"] == {"line": 2, "character": 12}, diagnostics

    # dedent 後の文も解析されるので、その文のエラーは別に診断できる。
    client.change(uri, SOURCE.replace("print(total)", "print(unknown_name)"), 2)
    diagnostics = client.wait_diagnostics(uri)["diagnostics"]
    assert [d["message"] for d in diagnostics].count(MESSAGE) == 1, diagnostics
    assert any("`unknown_name`は定義されていません" in d["message"] for d in diagnostics), diagnostics
    assert {d["range"]["start"]["line"] for d in diagnostics} == {2, 5}, diagnostics

    client.change(uri, SOURCE.replace("x@[1, 2]", "x@[1, 2]:"), 3)
    diagnostics = client.wait_diagnostics(uri)["diagnostics"]
    assert diagnostics == [], diagnostics

print("missing colon lsp: passed")
