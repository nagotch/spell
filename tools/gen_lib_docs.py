#!/usr/bin/env python3
"""spell ライブラリリファレンスの生成器。

tools/lib_docs_data.py の PAGES を唯一の情報源として、次を生成する。

  docs/lib/<slug>.html      クラス・関数ごとの個別ページ
  docs/lib/index.html       ライブラリ目次（全項目の一覧）
  docs/search-index.json    ドキュメント全体の検索インデックス

生成の前に、データ中の全コード例を実際に src/spell でコンパイル・
実行し、期待出力（標準出力・標準エラー・終了コード）と一致する
ことを確認する。1件でも失敗したら何も書かず、終了コード 1 で終わる。
生成の後には docs/ 全体の内部リンク（ファイルと #アンカー）を検査し、
切れているものがあれば終了コード 1 で終わる。

使い方:
  python3 tools/gen_lib_docs.py           検証 → 生成 → リンク検査
  python3 tools/gen_lib_docs.py --links   リンク検査だけ
  python3 tools/gen_lib_docs.py --check   生成物が正本（lib_docs_data.py）と一致するかだけを検査
                                          （コンパイラ不要。例の実行は行わない）
"""

import html
import re
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.dont_write_bytecode = True  # tools/__pycache__ を作らない
sys.path.insert(0, str(ROOT / "tools"))

from docs_layout import NAV, header_links, side_links  # noqa: E402
from gen_docs_search import build as build_search  # noqa: E402
from gen_docs_search import read_page  # noqa: E402
from lib_docs_data import GROUPS, PAGES, PURPOSES, REFERENCE  # noqa: E402

LIB_DIR = ROOT / "docs" / "lib"
FOOTER = """<footer>
  <span>spell — <a href="https://github.com/nagotch/spell">github.com/nagotch/spell</a></span>
  <span>ドキュメントは <a href="https://creativecommons.org/licenses/by/4.0/deed.ja">CC BY 4.0</a> で公開しています</span>
</footer>"""


def esc(s):
    return html.escape(s, quote=False)


# ---------------------------------------------------------------- データ検証

NAME_RE = re.compile(r"^[a-z0-9_]+$")
# コールアウト（こう書く / 間違えやすい / 提出モードで未定義）。本文は1段落
CALLOUT_KINDS = ("tip", "warn", "danger")
# ("fine", 見出し, [ブロック, ...]) は折りたたむ細則で、中に他のブロックを持つ
BLOCK_KINDS = {"h2", "h3", "p", "note", "ul", "table", "methods", "example", "fine",
               *CALLOUT_KINDS}


def iter_blocks(blocks):
    """細則やメソッド表の分類の中も含めて、全ブロックを出てくる順に返す。"""
    for block in blocks:
        yield block
        if block[0] == "fine":
            yield from iter_blocks(block[2])
        elif block[0] == "methods" and len(block) > 2:
            for group in block[2]:
                yield from iter_blocks(group[2] if len(group) > 2 else [])


def slugify(text):
    """見出しの文字列から id を作る（gen_docs_search と同じ規則）。"""
    return re.sub(r"[^\w-]+", "-", text.lower()).strip("-")


def check_method_groups(slug, rows, groups):
    """分類に、表の全行がちょうど1回ずつ現れることを確かめる。"""
    anchors = [row[2] if len(row) > 2 else None for row in rows]
    if None in anchors:
        return [f"[{slug}] 分類するメソッド表は、全行にメソッドアンカーが要ります"]
    listed = [key if isinstance(key, str) else key[0] for group in groups for key in group[1]]
    errors = []
    for key in sorted(set(listed)):
        if key not in anchors:
            errors.append(f"[{slug}] 分類に表に無いメソッドがあります: {key}")
        elif listed.count(key) > 1:
            errors.append(f"[{slug}] 分類に同じメソッドが2回あります: {key}")
    for key in anchors:
        if key not in listed:
            errors.append(f"[{slug}] どの分類にも入っていないメソッドがあります: {key}")
    return errors


def validate_data():
    """データの形を生成前にまとめて検証する。

    ここで落ちる誤り（slug の重複・不正な文字、存在しない group や
    related、メソッドアンカーの重複など）を放置すると、目次から
    黙って消えるページや、途中まで書かれた生成物が残るため、
    検証と生成の前に必ず通す。
    """
    errors = []
    slugs = set()
    for page in PAGES:
        slug = page.get("slug", "")
        if not NAME_RE.match(slug):
            errors.append(f"slug が不正です: {slug!r}")
        if slug in slugs:
            errors.append(f"slug が重複しています: {slug}")
        slugs.add(slug)
        if page.get("group") not in GROUPS:
            errors.append(f"[{slug}] group が GROUPS にありません: {page.get('group')!r}")
        for key in ("name", "kind", "summary"):
            if not page.get(key):
                errors.append(f"[{slug}] {key} が空です")
        anchors = set()
        for block in iter_blocks(page.get("sections", [])):
            if block[0] not in BLOCK_KINDS:
                errors.append(f"[{slug}] 未知のブロック種別: {block[0]!r}")
                continue
            if block[0] == "methods":
                for entry in block[1]:
                    if len(entry) >= 3:
                        if not NAME_RE.match(entry[2]):
                            errors.append(f"[{slug}] メソッドアンカーが不正です: {entry[2]!r}")
                        if entry[2] in anchors:
                            errors.append(f"[{slug}] メソッドアンカーが重複しています: {entry[2]}")
                        anchors.add(entry[2])
                if len(block) > 2:
                    errors += check_method_groups(slug, block[1], block[2])
            if block[0] == "example":
                ex = block[1]
                if "code" not in ex or "stdout" not in ex:
                    errors.append(f"[{slug}] 例に code / stdout がありません: {ex.get('title')!r}")
        for label, href in page.get("sugar", []):
            if not href.startswith("../"):
                errors.append(f"[{slug}] sugar の href は ../ 始まりにしてください: {href!r}")
    for page in PAGES:
        for rel in page.get("related", []):
            if rel not in slugs:
                errors.append(f"[{page['slug']}] related の参照先がありません: {rel}")
    for slug in REFERENCE:
        if slug not in slugs:
            errors.append(f"REFERENCE のページがありません: {slug}")
    for label, links in PURPOSES:
        for _, href in links:
            target = href.partition("#")[0].removesuffix(".html")
            if target not in slugs:
                errors.append(f"PURPOSES「{label}」の参照先がありません: {href}")
    return errors


# ---------------------------------------------------------------- 例の検証

def iter_examples(page):
    for block in iter_blocks(page.get("sections", [])):
        if block[0] == "example":
            yield block[1]


def run_example(spell, ex):
    with tempfile.TemporaryDirectory() as td:
        td = Path(td)
        (td / "prog.sp").write_text(ex["code"] + "\n", encoding="utf-8")
        r = subprocess.run(
            [str(spell), "-o", "prog", "prog.sp"],
            cwd=td, capture_output=True, text=True)
        if r.returncode != 0:
            return False, "コンパイル失敗: " + r.stderr.strip()
        try:
            r = subprocess.run(
                ["./prog", *ex.get("argv", [])],
                cwd=td, input=ex.get("stdin", ""),
                capture_output=True, text=True, timeout=10)
        except subprocess.TimeoutExpired:
            return False, "実行がタイムアウトしました"
        want_exit = ex.get("exit", 0)
        if r.returncode != want_exit:
            return False, f"終了コードが {r.returncode}（期待 {want_exit}）"
        if r.stdout != ex["stdout"]:
            return False, (f"標準出力が一致しません\n"
                           f"  期待: {ex['stdout']!r}\n  実際: {r.stdout!r}")
        want_err = ex.get("stderr", "")
        if r.stderr != want_err:
            return False, (f"標準エラーが一致しません\n"
                           f"  期待: {want_err!r}\n  実際: {r.stderr!r}")
        return True, ""


def verify_examples():
    subprocess.run(["make", "-C", str(ROOT / "src")],
                   check=True, capture_output=True, text=True)
    spell = ROOT / "src" / "spell"
    total = 0
    failures = []
    for page in PAGES:
        for ex in iter_examples(page):
            total += 1
            ok, msg = run_example(spell, ex)
            if not ok:
                failures.append((page["slug"], ex.get("title", "（無題）"), msg))
    return total, failures


# ---------------------------------------------------------------- HTML 部品

def head(title):
    items = "\n".join(header_links("lib/index.html", "lib/"))
    return f"""<!DOCTYPE html>
<html lang="ja">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
<title>{esc(title)}</title>
<link rel="preconnect" href="https://fonts.googleapis.com">
<link rel="preconnect" href="https://fonts.gstatic.com" crossorigin>
<link href="https://fonts.googleapis.com/css2?family=Shippori+Mincho+B1:wght@600;800&family=Zen+Kaku+Gothic+New:wght@400;500;700&family=IBM+Plex+Mono:wght@400;600&display=swap" rel="stylesheet">
<link rel="stylesheet" href="../style.css">
</head>
<body>
<div class="wrap">

<header class="mast">
  <a class="brand" href="../index.html">spell<span class="dot">.</span></a>
  <nav>
{items}
  </nav>
</header>"""


def side_group(title, items, opened):
    """目次の1グループ。見出しを押すと開閉する（スクリプトが無くても動く）。"""
    state = " open" if opened else ""
    return [f'  <details class="side-group"{state}>',
            f'    <summary class="side-h">{esc(title)}</summary>',
            '    <ul class="side-list">',
            *items,
            '    </ul>',
            '  </details>']


def sidebar(current_slug):
    """今のページがあるグループだけを開いた目次。"""
    parts = ['<aside class="side">']
    for group in GROUPS:
        members = [p for p in PAGES if p["group"] == group]
        if not members:
            continue
        items = []
        for p in members:
            here = ' class="here"' if p["slug"] == current_slug else ""
            items.append(
                f'    <li><a href="{p["slug"]}.html"{here}>{esc(p["name"])}</a></li>')
        parts += side_group(group, items, any(p["slug"] == current_slug for p in members))
    # ライブラリの中なので、ライブラリ目次への項目は並べない
    links = side_links([page for page in NAV if page[0] != "lib/index.html"], base="lib/")
    parts += side_group("ドキュメント", links, False)
    parts.append('</aside>')
    return "\n".join(parts)


def disp(s):
    """表示用に末尾の改行を1つだけ落とす（検証は元の文字列で完全一致を見る）。"""
    return s[:-1] if s.endswith("\n") else s


def render_example(ex):
    out = ['<figure class="code">']
    out.append(f'  <figcaption>例 — {esc(ex["title"])}</figcaption>')
    out.append(f'<pre>{esc(ex["code"])}</pre>')
    out.append('</figure>')
    if "stdin" in ex:
        out.append('<figure class="out">')
        out.append('  <figcaption>入力</figcaption>')
        out.append(f'<pre>{esc(disp(ex["stdin"]))}</pre>')
        out.append('</figure>')
    if ex.get("argv"):
        out.append('<figure class="out">')
        out.append('  <figcaption>コマンドライン引数</figcaption>')
        out.append(f'<pre>{esc(" ".join(ex["argv"]))}</pre>')
        out.append('</figure>')
    out.append('<figure class="out">')
    out.append('  <figcaption>出力</figcaption>')
    out.append(f'<pre>{esc(disp(ex["stdout"]))}</pre>')
    out.append('</figure>')
    if "stderr" in ex:
        out.append('<figure class="out">')
        out.append('  <figcaption>標準エラー出力</figcaption>')
        out.append(f'<pre>{esc(disp(ex["stderr"]))}</pre>')
        out.append('</figure>')
    if ex.get("exit"):
        out.append(f'<p class="note">終了コードは {ex["exit"]} です。</p>')
    return "\n".join(out)


def signature_parts(signature):
    """"min() -> T / max() -> T" のように並べた署名を、1つずつに分ける。"""
    parts = signature.split(" / ")
    # "a / b" は割り算の式なので分けない
    return [signature] if any(len(part) == 1 for part in parts) else parts


def method_table(rows):
    trs = []
    for entry in rows:
        sig, desc = entry[0], entry[1]
        anchor = entry[2] if len(entry) > 2 else None
        idattr = f' id="m-{anchor}"' if anchor else ""
        codes = "<br>".join(f"<code>{esc(part)}</code>" for part in signature_parts(sig))
        # 4つ目があれば、要約の下に折りたたむ。見出し語「細則」は CSS で出す
        if len(entry) > 3:
            desc += f'<details class="row-detail"><summary></summary>{entry[3]}</details>'
        trs.append(f'  <tr{idattr}><td>{codes}</td><td>{desc}</td></tr>')
    return ('<table class="methods">\n  <tr><th>シグネチャ</th><th>内容</th></tr>\n'
            + "\n".join(trs) + '\n</table>')


def chip_label(signature):
    """一覧に並べる短い名前。呼び出しはメソッド名、式はそのまま。"""
    first = signature_parts(signature)[0]
    call = re.match(r"([A-Za-z_]\w*)(?:<[^()]*>)?\(", first)
    return call[1] if call else first


def method_groups(rows, groups):
    """分類ごとの名前の一覧（各行へのリンク）と、分類ごとの表を並べる。"""
    by_anchor = {row[2]: row for row in rows}
    index = ['<nav class="method-index" aria-label="メソッドの一覧">']
    body = []
    for group in groups:
        title, keys = group[0], group[1]
        group_id = f"g-{slugify(title)}"
        links, members = [], []
        for key in keys:
            anchor, label = (key, chip_label(by_anchor[key][0])) if isinstance(key, str) else key
            links.append(f'<a href="#m-{anchor}"><code>{esc(label)}</code></a>')
            members.append(by_anchor[anchor])
        index.append(f'  <p><a class="mi-group" href="#{group_id}">{title}</a>'
                     f' <span>{" ".join(links)}</span></p>')
        body.append(f'<h3 id="{group_id}">{title}</h3>')
        body.append(method_table(members))
        body += [render_block(b) for b in (group[2] if len(group) > 2 else [])]
    index.append('</nav>')
    return "\n".join(index + body)


def render_block(block):
    kind = block[0]
    if kind == "h2":
        return f'<h2>{block[1]}</h2>'
    if kind == "h3":
        return f'<h3>{block[1]}</h3>'
    if kind == "p":
        return f'<p>{block[1]}</p>'
    if kind == "note":
        return f'<p class="note">{block[1]}</p>'
    if kind in CALLOUT_KINDS:
        return f'<p class="{kind}">{block[1]}</p>'
    if kind == "fine":
        inner = "\n".join(render_block(b) for b in block[2])
        return f'<details class="detail-box">\n<summary>{block[1]}</summary>\n{inner}\n</details>'
    if kind == "ul":
        items = "\n".join(f'  <li>{it}</li>' for it in block[1])
        return f'<ul>\n{items}\n</ul>'
    if kind == "table":
        heads, rows = block[1], block[2]
        th = "".join(f'<th>{h}</th>' for h in heads)
        trs = []
        for row in rows:
            tds = "".join(f'<td>{c}</td>' for c in row)
            trs.append(f'  <tr>{tds}</tr>')
        return f'<table>\n  <tr>{th}</tr>\n' + "\n".join(trs) + '\n</table>'
    if kind == "methods":
        return method_groups(block[1], block[2]) if len(block) > 2 else method_table(block[1])
    if kind == "example":
        return render_example(block[1])
    raise ValueError(f"unknown block kind: {kind}")


def render_page(page):
    parts = [head(f'{page["name"]} — spell ライブラリ')]
    parts.append('<div class="layout lib-layout">')
    parts.append(sidebar(page["slug"]))
    parts.append('<main class="main">')
    crumbs = ['<a href="index.html">ライブラリ</a>',
              f'<a href="index.html#search-{slugify(page["group"])}">{esc(page["group"])}</a>']
    if page["kind"] != page["group"]:
        crumbs.append(esc(page["kind"]))
    parts.append(f'<p class="eyebrow">{" — ".join(crumbs)}</p>')
    parts.append(f'<h1 class="page">{esc(page["name"])}</h1>')
    parts.append(f'<p class="lede">{esc(page["summary"])}</p>')
    if page["slug"] in REFERENCE:
        anchor, label = REFERENCE[page["slug"]]
        parts.append(f'<p class="see">言語仕様: <a href="../reference.html#{anchor}">'
                     f'リファレンス {esc(label)}</a></p>')
    if page.get("signature"):
        parts.append('<figure class="code">')
        parts.append('  <figcaption>シグネチャ</figcaption>')
        parts.append(f'<pre>{esc(page["signature"])}</pre>')
        parts.append('</figure>')
    for para in page.get("intro", []):
        parts.append(f'<p>{para}</p>')
    for block in page.get("sections", []):
        parts.append(render_block(block))
    if page.get("sugar"):
        parts.append('<h2>関係する糖衣構文</h2>')
        items = "\n".join(
            f'  <li><a href="{href}">{esc(label)}</a></li>'
            for label, href in page["sugar"])
        parts.append(f'<ul>\n{items}\n</ul>')
    if page.get("related"):
        by_slug = {p["slug"]: p for p in PAGES}
        parts.append('<h2>関連項目</h2>')
        items = "\n".join(
            f'  <li><a href="{s}.html">{esc(by_slug[s]["name"])}</a>'
            f' — {esc(by_slug[s]["summary"])}</li>'
            for s in page["related"])
        parts.append(f'<ul>\n{items}\n</ul>')
    parts.append('</main>')
    parts.append('</div>')
    parts.append(FOOTER)
    parts.append('</div>')
    parts.append('</body>')
    parts.append('</html>')
    return "\n".join(parts) + "\n"


def render_index():
    parts = [head('ライブラリ — spell')]
    parts.append('<div class="layout lib-layout">')
    parts.append(sidebar(None))
    parts.append('<main class="main">')
    parts.append('<p class="eyebrow">ライブラリ</p>')
    parts.append('<h1 class="page">ライブラリ</h1>')
    parts.append('<p class="lede">'
                 '起動時に読み込まれる prelude が用意する型と関数、およびコンパイラ組み込みの'
                 '一覧です。項目ごとに個別ページがあり、使い方と実行確認済みの例を載せています。</p>')
    parts.append('<h2 id="purpose">目的から引く</h2>')
    parts.append('<table class="purpose">\n  <tr><th>したいこと</th><th>見るもの</th></tr>')
    for label, links in PURPOSES:
        anchors = " ".join(f'<a href="{href}"><code>{esc(name)}</code></a>' for name, href in links)
        parts.append(f'  <tr><td>{label}</td><td>{anchors}</td></tr>')
    parts.append('</table>')
    for group in GROUPS:
        members = [p for p in PAGES if p["group"] == group]
        if not members:
            continue
        parts.append(f'<h2 id="search-{slugify(group)}">{esc(group)}</h2>')
        parts.append('<div class="toc lib-toc">')
        for p in members:
            parts.append(f'  <a href="{p["slug"]}.html">')
            parts.append(f'    <span class="tt">{esc(p["name"])}</span>')
            parts.append(f'    <span class="td">{esc(p["summary"])}</span>')
            parts.append('  </a>')
        parts.append('</div>')
    parts.append('<h2>個別ページのないもの</h2>')
    parts.append('<p><code>__println</code> / <code>__eprintln</code>（<code>print</code> / '
                 '<code>eprint</code> の実体）、<code>__count_range</code>（<code>@n</code> の実体）、'
                 '<code>__dict_next_cap</code>（<code>Dict</code> の内部用）は、'
                 '利用側から直接使うものではないため個別ページはありません。'
                 '一覧は<a href="../reference.html#s16">リファレンス §16</a>にあります。</p>')
    parts.append('</main>')
    parts.append('</div>')
    parts.append(FOOTER)
    parts.append('</div>')
    parts.append('</body>')
    parts.append('</html>')
    return "\n".join(parts) + "\n"


# ---------------------------------------------------------------- リンク検査

def check_links():
    docs = ROOT / "docs"
    files = sorted(docs.rglob("*.html"))
    ids = {}
    for f in files:
        ids[f.resolve()] = set(
            re.findall(r"""id=["']([^"']+)["']""", f.read_text(encoding="utf-8")))
    broken = []
    for f in files:
        text = f.read_text(encoding="utf-8")
        refs = re.findall(r"""href=["']([^"']+)["']""", text)
        refs += re.findall(r"""src=["']([^"']+)["']""", text)
        for href in refs:
            if href.startswith(("http://", "https://", "mailto:")):
                continue
            target, _, frag = href.partition("#")
            tpath = (f.parent / target).resolve() if target else f.resolve()
            if target and not tpath.exists():
                broken.append(f"{f.relative_to(ROOT)}: {href}（ファイルが無い）")
            elif frag and tpath in ids and frag not in ids[tpath]:
                broken.append(f"{f.relative_to(ROOT)}: {href}（アンカーが無い）")
    return broken


# ---------------------------------------------------------------- 生成物の一致検査

def check_generated():
    """docs/lib/ の内容が lib_docs_data.py から生成した結果と一致するかを検査する。

    HTML を直接編集した（正本に反映していない）ページ、PAGES に無い手書きの
    孤立ページ、生成し忘れた新しいページを検出する。検索インデックスが
    生成時に HTML へ足すもの（script タグと見出しの id）は read_page で
    同じように足したうえで比べる。
    """
    errors = validate_data()
    if errors:
        return ["データ検証に失敗しました:"] + ["  " + e for e in errors]
    expected = {f'{page["slug"]}.html': render_page(page) for page in PAGES}
    expected["index.html"] = render_index()
    problems = []
    for name, text in sorted(expected.items()):
        path = LIB_DIR / name
        if not path.exists():
            problems.append(f"docs/lib/{name}: ありません（python3 tools/gen_lib_docs.py で生成してください）")
            continue
        wanted, _ = read_page(path, text)
        if path.read_text(encoding="utf-8") != wanted:
            problems.append(
                f"docs/lib/{name}: lib_docs_data.py から生成した内容と違います"
                "（HTML を直接編集していませんか。正本を直して再生成してください）")
    for path in sorted(LIB_DIR.glob("*.html")):
        if path.name not in expected:
            problems.append(
                f"docs/lib/{path.name}: PAGES に無い孤立ページです"
                "（PAGES に追加して再生成するか、削除してください）")
    return problems


# ---------------------------------------------------------------- 本体

def main():
    if "--check" in sys.argv:
        problems = check_generated()
        if problems:
            print("docs/lib が正本と一致しません:")
            print("\n".join("  " + p for p in problems))
            return 1
        print(f"生成物の一致検査: docs/lib の {len(PAGES) + 1} ファイルは正本と一致しています")
        return 0

    if "--links" in sys.argv:
        broken = check_links()
        if broken:
            print("リンク切れ:")
            print("\n".join("  " + b for b in broken))
            return 1
        print("リンク検査: 切れはありません")
        return 0

    errors = validate_data()
    if errors:
        print("データ検証に失敗しました:")
        print("\n".join("  " + e for e in errors))
        print("生成は中止しました。")
        return 1
    print("データ検証: 通過")

    total, failures = verify_examples()
    if failures:
        print(f"例の検証に失敗しました（{len(failures)} / {total} 件）:")
        for slug, title, msg in failures:
            print(f"  [{slug}] {title}: {msg}")
        print("生成は中止しました。")
        return 1
    print(f"例の検証: {total} / {total} 件通過")

    LIB_DIR.mkdir(exist_ok=True)
    for page in PAGES:
        (LIB_DIR / f'{page["slug"]}.html').write_text(
            render_page(page), encoding="utf-8")
    (LIB_DIR / "index.html").write_text(render_index(), encoding="utf-8")
    build_search()
    print(f"生成: 個別ページ {len(PAGES)} 件 + 目次 + 検索インデックス")

    broken = check_links()
    if broken:
        print("リンク切れ:")
        print("\n".join("  " + b for b in broken))
        return 1
    print("リンク検査: 切れはありません")
    return 0


if __name__ == "__main__":
    sys.exit(main())
