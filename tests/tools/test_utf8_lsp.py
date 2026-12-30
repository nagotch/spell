#!/usr/bin/env python3
"""全角文字などの診断が、文字全体を指し、正しい UTF-8 で届くこと。

lsp_client は受信した本文を厳格な UTF-8 として読むので、1 バイトだけを
埋め込んだ壊れた JSON が届くとここで失敗する。
"""
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from lsp_client import LspClient, col_units

URI = "file:///tmp/spell-lsp-utf8.sp"
# (本文, メッセージ, 対象の直前までの文字列, 診断の対象文字列)
CASES = [
    ("x = 1\u3000+ 2\n", "ここでは文字`\u3000`を使えません", "x = 1", "\u3000"),
    ("x = １\n", "ここでは文字`１`を使えません", "x = ", "１"),
    ("x = あ\n", "ここでは文字`あ`を使えません", "x = ", "あ"),
    ("x = 🎉\n", "ここでは文字`🎉`を使えません", "x = ", "🎉"),
    ('s = "日本"; t = １\n', "ここでは文字`１`を使えません", 's = "日本"; t = ', "１"),
    ('print("\\あ")\n', "文字列ではエスケープ`\\あ`は使えません", 'print("', "\\あ"),
]

for encoding in ["utf-8", "utf-16"]:
    with LspClient([encoding]) as client:
        for number, (source, message, before, target) in enumerate(CASES):
            diags = client.open_and_check(URI, source, number + 1)
            assert [d["message"] for d in diags] == [message], (encoding, source, diags)
            rng = diags[0]["range"]
            start = col_units(before, encoding)
            assert rng["start"] == {"line": 0, "character": start}, (encoding, source, rng)
            end = start + col_units(target, encoding)
            assert rng["end"] == {"line": 0, "character": end}, (encoding, source, rng)

# 不正な UTF-8（JSON の \ud800 はサーバー内で不正な 3 バイトになる）でも、
# 行末や終端を越えず、正しい UTF-8 の診断が届く
with LspClient(["utf-16"]) as client:
    diags = client.open_and_check(URI, "x = \ud800\n")
    assert [d["message"] for d in diags] == ["ここでは文字`<0xED>`を使えません"], diags
    assert diags[0]["range"]["start"] == {"line": 0, "character": 4}, diags
    client.change(URI, 's = "\ud800"; t: int = s\n', 2)
    diags = client.wait_diagnostics(URI)["diagnostics"]
    assert diags and all("`" in d["message"] for d in diags), diags

print("utf8 lsp: %d cases passed" % len(CASES))
