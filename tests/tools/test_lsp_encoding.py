#!/usr/bin/env python3
"""診断の列が交渉した positionEncoding（UTF-8 / UTF-16）に従うこと。

非 ASCII 文字（日本語＝3バイト・BMP、絵文字＝4バイト・BMP 外）を含む行で、
エラー・Warning・未定義変数・ファイル末尾の各診断の開始列を、
本文から計算した期待値と照合する。
"""
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from lsp_client import LspClient, col_units

URI = "file:///tmp/spell-lsp-encoding.sp"
# (本文, メッセージの断片, 診断の直前までの文字列, 診断の対象文字列)
CASES = [
    ('s = "日本語テキスト"; x: int = "a"\n', "の型は`int`ですが", 's = "日本語テキスト"; ', "x"),
    ('s = "🎉🎉"; x: int = "a"\n', "の型は`int`ですが", 's = "🎉🎉"; ', "x"),
    ('s = "日本語"; zq = 1\nprint(s)\n', "`zq`は使われていません", 's = "日本語"; ', "zq"),
    ('s = "🎉"; zq = 1\nprint(s)\n', "`zq`は使われていません", 's = "🎉"; ', "zq"),
    ('s = "日本語"; w += 1\nprint(s)\n', "`w`は定義されていません", 's = "日本語"; ', "w"),
    ('s = "日本語"; y = (\n', "ファイルの末尾", 's = "日本語"; y = ', "("),
    ('x = 1\ns = "日本語"; t: int = "🎉"\nprint(x, s, t)\n', "の型は`int`ですが", 's = "日本語"; ', "t"),
]
ENCODINGS = [
    (["utf-8", "utf-16"], "utf-8"),
    (["utf-8"], "utf-8"),
    (["utf-16", "utf-8"], "utf-16"),
    (["utf-16"], "utf-16"),
    (None, "utf-16"),  # 交渉しなければ LSP 標準の UTF-16
]

for offered, expected_encoding in ENCODINGS:
    with LspClient(offered) as client:
        negotiated = client.init["result"]["capabilities"].get("positionEncoding", "utf-16")
        assert negotiated == expected_encoding, (offered, negotiated)
        for number, (source, fragment, before, target) in enumerate(CASES):
            diags = client.open_and_check(URI, source, number + 1)
            hits = [d for d in diags if fragment in d["message"]]
            assert hits, (offered, source, diags)
            rng = hits[0]["range"]
            line = source[:source.index(before)].count("\n") if before in source else 0
            line_text = source.split("\n")[line]
            prefix = line_text[:line_text.index(before) + len(before)]
            assert rng["start"]["line"] == line, (offered, source, rng)
            want_start = col_units(prefix, expected_encoding)
            assert rng["start"]["character"] == want_start, \
                (offered, source, "start", rng, want_start)
            if "ファイルの末尾" not in fragment:
                want_end = want_start + col_units(target, expected_encoding)
                assert rng["end"]["line"] == line, (offered, source, rng)
                assert rng["end"]["character"] == want_end, \
                    (offered, source, "end", rng, want_end)

print("lsp encoding: %d cases x %d encodings passed" % (len(CASES), len(ENCODINGS)))
