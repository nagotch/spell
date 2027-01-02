#!/usr/bin/env python3
"""ドキュメントサイトのナビゲーション項目の正本と、手書きページへの反映。

ヘッダーと各ページのサイドバー「ドキュメント」の項目は、このファイルの NAV だけで決まる。
手書きページ（docs/*.html のうち grammar.html 以外）はこのスクリプトが書き換え、
lib/ と grammar.html は生成器がここから読む。

ページを足すときは、NAV に1行足してから次を順に実行する。
  python3 tools/docs_layout.py
  python3 tools/gen_lib_docs.py
  python3 tools/gen_grammar_doc.py
  python3 tools/gen_docs_search.py

使い方:
  python3 tools/docs_layout.py           手書きページへ反映
  python3 tools/docs_layout.py --check   手書きページが正本と一致するかだけを検査
"""

import re
import sys
from pathlib import Path

DOCS = Path(__file__).resolve().parents[1] / "docs"
GENERATED = {"grammar.html"}

# (docs/ からの相対パス, 表示名)。この順に並ぶ
NAV = [
    ("index.html", "概要"),
    ("guide.html", "言語ツアー"),
    ("reference.html", "リファレンス"),
    ("cli.html", "実行と提出"),
    ("grammar.html", "文法書"),
    ("lib/index.html", "ライブラリ"),
    ("sugar.html", "糖衣集"),
    ("method-chain.html", "チェーン集"),
    ("editor.html", "エディタ連携"),
]
GITHUB = ("https://github.com/nagotch/spell", "GitHub")
DESIGN_NOTES = ("https://github.com/nagotch/spell/blob/main/docs/language-design.md", "設計メモ")


def anchors(pages, current="", base=""):
    """<a> の並びを返す。

    current は強調するページ、base は書き込む先のディレクトリ（"" か "lib/"）。
    """
    out = []
    for href, label in pages:
        here = ' class="here"' if href == current else ""
        if base and "://" not in href:
            href = href.removeprefix(base) if href.startswith(base) else "../" + href
        out.append(f'<a href="{href}"{here}>{label}</a>')
    return out


def header_links(current="", base=""):
    return [f"    {a}" for a in anchors([*NAV, GITHUB], current, base)]


def side_links(pages, current="", base=""):
    return [f"    <li>{a}</li>" for a in anchors(pages, current, base)]


BLOCKS = [
    ("ヘッダー", re.compile(r'(<header class="mast">.*?<nav>\n).*?(\n  </nav>)', re.S),
     lambda name: header_links(name)),
    ("サイドバー", re.compile(
        r'(<p class="side-h">ドキュメント</p>\n  <ul class="side-list">\n).*?(\n  </ul>)', re.S),
     lambda name: side_links([*NAV, DESIGN_NOTES], name)),
]


def apply(name, source):
    """手書きページ1件のナビゲーションを正本に合わせた内容を返す。"""
    for label, pattern, lines in BLOCKS:
        source, count = pattern.subn(
            lambda m: m[1] + "\n".join(lines(name)) + m[2], source)
        if count != 1:
            raise ValueError(f"docs/{name}: {label}のナビゲーションが{count}か所あります（1か所にします）")
    return source


def main():
    check = "--check" in sys.argv[1:]
    stale = []
    try:
        for path in sorted(DOCS.glob("*.html")):
            if path.name in GENERATED:
                continue
            source = path.read_text(encoding="utf-8")
            wanted = apply(path.name, source)
            if wanted != source:
                stale.append(path.name)
                if not check:
                    path.write_text(wanted, encoding="utf-8")
    except ValueError as error:
        print(error, file=sys.stderr)
        return 1
    if check and stale:
        print("ナビゲーションが正本と一致しません: python3 tools/docs_layout.py")
        for name in stale:
            print(f"  docs/{name}")
        return 1
    if check:
        print("ナビゲーションの一致検査: 手書きページは正本と一致しています")
    else:
        print(f"ナビゲーションを反映: {len(stale)} ページを更新")
    return 0


if __name__ == "__main__":
    sys.exit(main())
