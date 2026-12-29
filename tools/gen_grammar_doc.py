#!/usr/bin/env python3
"""docs/grammar.ebnf（正本）から docs/grammar.html を生成する。

使い方:
  python3 tools/gen_grammar_doc.py           生成
  python3 tools/gen_grammar_doc.py --check   生成物が正本と一致するかだけを検査

grammar.ebnf の書き方との約束:
  - 先頭のコメントがページの表題と前書きになる
  - `(* ===... N. 題 ...=== *)` が章、`(* ---- N.M 題 ---- *)` が節になる。
    同じコメントの残りは地の文として出す
  - それ以外は、コメントも含めて書いたままの並びで色分けする
  - 規則名の参照は定義へのリンクになる。定義の無い名前と二重定義はエラー
章や節を足したあとは、tools/gen_docs_search.py で検索インデックスも更新する。
"""

import argparse
import html
import re
import sys
import textwrap
from pathlib import Path

DOCS = Path(__file__).resolve().parents[1] / "docs"
SOURCE = DOCS / "grammar.ebnf"
OUTPUT = DOCS / "grammar.html"

TOKEN = re.compile(r"""
    (?P<comment>\(\*.*?\*\))
  | (?P<string>"[^"\n]*"|'[^'\n]*')
  | (?P<special>\?[^?]*\?)
  | (?P<name>[A-Za-z_]\w*)
  | (?P<space>\s+)
  | (?P<punct>[=|;\[\]{}()\-])
""", re.X | re.S)

TAG = r"\[(?:LINE|OFFSIDE|CTX|LOOKAHEAD|SEMANTIC|ORDER|QUIRK|LIMIT)(?=[\]:])[^\]\n]*\]"
# コメントや地の文では、普通の語と紛れない名前（`_` を含むか全部大文字）だけをリンクする
MARK = re.compile(rf"(?P<tag>{TAG})|(?P<name>(?<![A-Za-z0-9_])[A-Za-z_]\w*)", re.A)


def esc(text):
    return html.escape(text, quote=False)


def tokenize(source):
    position = 0
    while position < len(source):
        match = TOKEN.match(source, position)
        if not match:
            line = source.count("\n", 0, position) + 1
            raise ValueError(f"{SOURCE.name}:{line}: 読めない文字 {source[position]!r}")
        yield match.lastgroup, match[0], position
        position = match.end()


def parse(source):
    """(表題, 前書き, ブロックの列, 規則名の列) を返す。

    ブロックは ("heading", 段, 番号, 題, 地の文) か ("code", [(種類, 字句)])。
    種類は TOKEN の群の名前に、定義の左辺を表す "def" を足したもの。
    """
    tokens = list(tokenize(source))
    if not tokens or tokens[0][0] != "comment":
        raise ValueError(f"{SOURCE.name}: 先頭に表題のコメントがありません")
    body = tokens[0][1][2:-2].strip().strip("=").strip()
    title, _, lede = body.partition("\n")

    rules, references = [], {}
    blocks, code = [], []
    in_rule = False

    def flush():
        while code and code[0][0] == "space":
            code.pop(0)
        while code and code[-1][0] == "space":
            code.pop()
        if code:
            blocks.append(("code", code.copy()))
            code.clear()

    for index, (kind, text, position) in enumerate(tokens[1:], 1):
        line = source.count("\n", 0, position) + 1
        if kind == "comment" and not in_rule:
            inner = text[2:-2].strip()
            if inner.startswith("=" * 10):
                match = re.match(r"=+\s*\n\s*(\d+)\.\s*(.+?)\n\s*=+(.*)", inner, re.S)
                if not match:
                    raise ValueError(f"{SOURCE.name}:{line}: 章見出しを読めません")
                flush()
                prose = re.sub(r"\n\s*={10,}\s*$", "", match[3])
                blocks.append(("heading", 2, match[1], match[2].strip(), prose))
                continue
            if inner.startswith("----"):
                first, _, prose = inner.partition("\n")
                match = re.match(r"-+\s*(\d+\.\d+)\s+(.+?)\s*(?:-{3,})?$", first)
                if not match:
                    raise ValueError(f"{SOURCE.name}:{line}: 節見出しを読めません")
                flush()
                blocks.append(("heading", 3, match[1], match[2], prose))
                continue
        if kind == "name":
            if not in_rule:
                following = next((t for t in tokens[index + 1:] if t[0] != "space"), None)
                if not following or following[1] != "=":
                    raise ValueError(f"{SOURCE.name}:{line}: `{text}` の後に `=` がありません")
                if text in rules:
                    raise ValueError(f"{SOURCE.name}:{line}: `{text}` が二重に定義されています")
                rules.append(text)
                in_rule = True
                kind = "def"
            else:
                references.setdefault(text, line)
        elif kind == "punct" and text == ";":
            in_rule = False
        code.append((kind, text))
    flush()
    if in_rule:
        raise ValueError(f"{SOURCE.name}: `{rules[-1]}` が `;` で終わっていません")
    undefined = [f"{SOURCE.name}:{line}: `{name}` の定義がありません"
                 for name, line in references.items() if name not in rules]
    if undefined:
        raise ValueError("\n".join(undefined))
    return title.strip(), lede, blocks, rules


def link(name):
    return f'<a class="gr-ref" href="#rule-{name}">{name}</a>'


def mark(text, rules):
    """コメントや地の文の中の、注記タグと規則名に印を付ける。"""
    parts, end = [], 0
    for match in MARK.finditer(text):
        word = match[0]
        if match["tag"]:
            replacement = f'<span class="gr-tag">{esc(word)}</span>'
        elif word in rules and ("_" in word or word.isupper()):
            replacement = link(word)
        else:
            continue
        parts += [esc(text[end:match.start()]), replacement]
        end = match.end()
    parts.append(esc(text[end:]))
    return "".join(parts)


def inline(text, rules):
    pieces = re.split(r"`([^`\n]+)`", text)
    return "".join(f"<code>{mark(piece, rules)}</code>" if i % 2 else mark(piece, rules)
                   for i, piece in enumerate(pieces))


def join_lines(lines):
    """折り返した行をつなぐ。日本語の前後には空白を入れない。"""
    text = lines[0]
    for line in lines[1:]:
        text += (" " if text[-1].isascii() and line[0].isascii() else "") + line
    return text


def render_prose(prose, rules):
    """字下げの無い段落は <p>、字下げを含む段落は整形したまま出す。"""
    text = textwrap.dedent(prose.strip("\n").rstrip())
    out = []
    for block in re.split(r"\n\s*\n", text):
        lines = block.strip("\n").split("\n")
        if not block.strip():
            continue
        if any(line.startswith(" ") for line in lines):
            out.append(f'<pre class="plain gr">{mark(textwrap.dedent(block), rules)}</pre>')
        else:
            out.append(f"<p>{inline(join_lines(lines), rules)}</p>")
    return out


def render_code(tokens, rules):
    out = []
    for kind, text in tokens:
        if kind == "def":
            out.append(f'<a class="gr-def" id="rule-{text}" href="#rule-{text}">{text}</a>')
        elif kind == "name":
            out.append(link(text))
        elif kind == "string":
            out.append(f'<span class="gr-str">{esc(text)}</span>')
        elif kind == "special":
            out.append(f'<span class="gr-special">{mark(text, rules)}</span>')
        elif kind == "comment":
            out.append(f'<span class="gr-comment">{mark(text, rules)}</span>')
        else:
            out.append(esc(text))
    return f'<pre class="plain gr">{"".join(out)}</pre>'


def anchor(number):
    chapter, _, section = number.partition(".")
    return f"s{int(chapter):02}" + (f"-{section}" if section else "")


PAGES = [("index.html", "概要"), ("guide.html", "言語ツアー"),
         ("reference.html", "リファレンス"), ("grammar.html", "文法書"),
         ("lib/index.html", "ライブラリ"), ("sugar.html", "糖衣集"),
         ("method-chain.html", "チェーン集"), ("editor.html", "エディタ連携")]


def page_links(indent, wrap):
    lines = []
    for href, label in PAGES:
        here = ' class="here"' if href == OUTPUT.name else ""
        lines.append(indent + wrap.format(f'<a href="{href}"{here}>{label}</a>'))
    return lines


def render(source):
    title, lede, blocks, rules = parse(source)
    defined = set(rules)
    main, side = [], []
    for block in blocks:
        if block[0] == "code":
            main.append(render_code(block[1], defined))
            continue
        _, level, number, heading, prose = block
        ident = anchor(number)
        label = (f'<span class="no">{int(number):02}</span>{inline(heading, defined)}'
                 if level == 2 else f"{number} {inline(heading, defined)}")
        main.append(f'<h{level} id="{ident}">{label}</h{level}>')
        sub = ' class="gr-sub"' if level == 3 else ""
        text = heading if level == 2 else f"{number} {heading}"
        side.append(f'    <li><a href="#{ident}"{sub}>{esc(text.replace("`", ""))}</a></li>')
        main += render_prose(prose, defined)
    main.append('<h2 id="rules">規則一覧</h2>')
    main.append(f"<p>全 {len(rules)} 規則です。名前を選ぶと定義へ移動します。</p>")
    main.append('<ul class="gr-index">')
    main += [f"  <li>{link(name)}</li>" for name in sorted(rules, key=str.lower)]
    main.append("</ul>")
    side.append('    <li><a href="#rules">規則一覧</a></li>')

    parts = [
        "<!DOCTYPE html>",
        f"<!-- 生成物です。直接編集せず、{SOURCE.name} を直して tools/gen_grammar_doc.py を実行してください -->",
        '<html lang="ja">',
        "<head>",
        '<meta charset="utf-8">',
        '<meta name="viewport" content="width=device-width, initial-scale=1">',
        "<title>文法書 — spell</title>",
        '<meta name="description" content="spell の字句規則と構文の EBNF 文法書です。規則名から定義へ移動できます。">',
        '<link rel="preconnect" href="https://fonts.googleapis.com">',
        '<link rel="preconnect" href="https://fonts.gstatic.com" crossorigin>',
        '<link href="https://fonts.googleapis.com/css2?family=Shippori+Mincho+B1:wght@600;800&family=Zen+Kaku+Gothic+New:wght@400;500;700&family=IBM+Plex+Mono:wght@400;600&family=BIZ+UDGothic&display=swap" rel="stylesheet">',
        '<link rel="stylesheet" href="style.css">',
        '<script defer src="search.js"></script>',
        "</head>",
        "<body>",
        '<div class="wrap">',
        "",
        '<header class="mast">',
        '  <a class="brand" href="index.html">spell<span class="dot">.</span></a>',
        "  <nav>",
        *page_links("    ", "{}"),
        '    <a href="https://github.com/nagotch/spell">GitHub</a>',
        "  </nav>",
        "</header>",
        "",
        '<div class="layout gr-layout">',
        '<aside class="side">',
        '  <p class="side-h">このページ</p>',
        '  <ul class="side-list">',
        *side,
        "  </ul>",
        '  <p class="side-h">ドキュメント</p>',
        '  <ul class="side-list">',
        *page_links("    ", "<li>{}</li>"),
        '    <li><a href="https://github.com/nagotch/spell/blob/main/docs/language-design.md">設計メモ</a></li>',
        "  </ul>",
        "</aside>",
        '<main class="main">',
        "",
        f'<h1 class="page" id="search-文法書">{esc(title)}</h1>',
        f'<p class="lede">元のファイルは <a href="{SOURCE.name}">{SOURCE.name}</a> です。'
        "下線の付いた規則名を選ぶと、その定義へ移動します。</p>",
        *render_prose(lede, defined),
        *main,
        "",
        "</main>",
        "</div>",
        "",
        "<footer>",
        '  <span>spell — <a href="https://github.com/nagotch/spell">github.com/nagotch/spell</a></span>',
        '  <span>ドキュメントは <a href="https://creativecommons.org/licenses/by/4.0/deed.ja">CC BY 4.0</a> で公開しています</span>',
        "</footer>",
        "",
        "</div>",
        "</body>",
        "</html>",
    ]
    return "\n".join(parts) + "\n"


def main():
    parser = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    parser.add_argument("--check", action="store_true")
    args = parser.parse_args()
    try:
        content = render(SOURCE.read_text(encoding="utf-8"))
    except ValueError as error:
        print(error, file=sys.stderr)
        return 1
    if args.check:
        if not OUTPUT.exists() or OUTPUT.read_text(encoding="utf-8") != content:
            print(f"docs/{OUTPUT.name} が docs/{SOURCE.name} と一致しません: "
                  "python3 tools/gen_grammar_doc.py")
            return 1
        print(f"生成物の一致検査: docs/{OUTPUT.name} は正本と一致しています")
        return 0
    OUTPUT.write_text(content, encoding="utf-8")
    print(f"生成: docs/{OUTPUT.name}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
