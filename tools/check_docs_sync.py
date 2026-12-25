#!/usr/bin/env python3
"""Check consistency between compiler boundaries, std modules, and docs.

境界の検査（1〜3）に加えて、ドキュメントが実装とずれていないかを検査する。

  4. 廃止した記述が docs/*.html・docs/lib/*.html・skill に残っていない
  5. std/*.sp の公開 API が lib ページと reference §16 に載っている（逆向きも）
  6. キーワード数・型パラメータ上限・value class の別などの事実が一致する
  7. 実行時エラーの文言がどれかのドキュメントに載っている
  8. #[doc] が無い公開 API の一覧（警告のみ。失敗にはしない）

docs/lib/*.html が lib_docs_data.py と一致するかは gen_lib_docs.py --check、
手書きページのコード例の実行は check_doc_examples.py が検査する。
"""

import html
import re
import sys
from pathlib import Path

sys.dont_write_bytecode = True  # tools/__pycache__ を作らない
ROOT = Path(__file__).resolve().parents[1]
SRC = ROOT / "src"
DOCS = ROOT / "docs"
sys.path.insert(0, str(ROOT / "tools"))

from lib_docs_data import PAGES  # noqa: E402

SUGAR_NODES = [
    "ND_EXIT_SUGAR",
    "ND_YN_SUGAR",
    "ND_PRINT_SUGAR",
    "ND_POSLIT",
    "ND_RANGE_SUGAR",
    "ND_SIGN_SUGAR",
    "ND_STRLIT",
]

REMOVED_HACKS = [
    "__spell_io_ok",
    "__spell_io_status",
    "__debug_read_",
]

# 廃止した・誤りと分かった記述。HTML / Markdown のソースに対する正規表現で探す。
# language-design.md と *-memo.md は設計の記録なので対象にしない。
DEPRECATED = [
    (r"左結合の意味に化ける既知の制限がある", "解消済みの >= の制限"),
    (r"int 同士の矢印は比較", "廃止した int 同士の矢印比較"),
    (r"（両辺 int）", "廃止した int 同士の矢印比較（a &lt; -b）"),
    (r"両辺が <code>int</code> のときの <code>&lt;-</code>", "廃止した int 同士の矢印比較"),
    (r"出力すると平らに", "2次元配列の print は1行ずつ"),
    (r"添字式が2回評価", "複合代入の添字式は1回だけ評価される"),
    (r"prelude 側の位置", "標準ライブラリ内の位置は実体の std/*.sp の名前で出る"),
    (r"最大4つ", "型パラメータの上限は 16（spell.h の MAX_TPARAMS）"),
    (r"__dict_is_prime", "存在しない関数"),
    (r"オーバーフローは2の補数で巻き戻る", "debug では停止、提出では未定義（巻き戻りは +% -% *%）"),
    (r"（step \d+", "開発ステップ番号が漏れている"),
    (r"prelude\.sp</a> が正本", "正本は src/std/*.sp（prelude.sp は import だけ）"),
    (r"配列と <code>str</code> に <code>&lt;</code> 系はない", "配列・str・タプルは辞書順の < 系を持つ"),
    (r"<code>&lt;</code> 系の順序比較はない", "配列は辞書順の < 系を持つ"),
    (r"の16語です", "キーワードは 19 語（tokenize.c の keywords[]）"),
    (r"文字列を改行つきで出す（prelude", "print_str は改行を付けない"),
]

# 実装側にあるが、ドキュメントに行を置かない内部用の公開メソッド。
# 利用側から呼ぶものではない（lib の Dict ページなどに注記がある）。
# 改名して private にできれば、ここから消せる。
INTERNAL_METHODS = {
    "Dict": {"mixed_hash", "find_slot", "insert_entry", "grow_table"},
    "OrderedSet": {"find_bucket", "find_in_bucket", "split_bucket"},
    "OrderedMap": {"find_bucket", "find_in_bucket", "split_bucket", "insert_at"},
    "Deque": {"grow"},
    "array": {"sort_intro", "sort_heap", "sort_sift"},
    "LazySegTree": {"push", "apply_node", "set_rec", "get_rec", "prod_rec", "apply_rec"},
}

# lib のページと std のクラスの対応（名前から決まらないもの）。
PAGE_CLASSES = {
    "array": ["array", "__array_ext"],
    "pos2": ["Pos"],
    "pos3": ["Pos"],
    "mint99": ["ModInt"],
    "mint17": ["ModInt"],
    "str": ["str", "StrIter"],
    "range": ["Range", "RangeIter"],
    "int": ["int"],
}

# std には無いが、ドキュメントに書いてよい名前（コンパイラ組み込み）。
BUILTIN_NAMES = {"print", "eprint", "exit", "min", "max", "debug", "append", "len", "putchar", "getchar", "INF"}

# value class が自動生成するダンダー（std のソースには書かれない）。
AUTO_DUNDERS = {"__init__", "__eq__", "__ne__", "__lt__", "__le__", "__gt__", "__ge__", "__hash__", "__str__", "__read__"}

# 「エラー: 」の接頭辞が付かない実行時エラー（B-07 の判断待ちで、現状のまま）。
NO_PREFIX_ERRORS = {"Range.step の幅は正の整数でなければなりません"}


def read(path):
    return path.read_text(encoding="utf-8")


def plain_text(source):
    return html.unescape(re.sub(r"<[^>]+>", "", source))


def doc_sources():
    """検査対象のドキュメント（相対パス, ソース）。設計メモは含めない。"""
    paths = sorted(DOCS.glob("*.html")) + sorted((DOCS / "lib").glob("*.html"))
    paths += sorted((ROOT / ".claude" / "skills").rglob("*.md"))
    return [(p.relative_to(ROOT), read(p)) for p in paths]


# ---------------------------------------------------------------- std の解析

def parse_std():
    """src/std/*.sp から、クラス・トップレベルの名前・#[doc] の有無を集める。"""
    classes = {}
    top = {"def": set(), "const": set(), "type": set(), "enum": set()}
    missing_doc = []
    for path in sorted((SRC / "std").glob("*.sp")):
        lines = read(path).split("\n")
        current = None
        for i, line in enumerate(lines):
            m = re.match(r"^(value )?class (\w+)", line)
            if m:
                current = m.group(2)
                classes[current] = {"value": bool(m.group(1)), "methods": set(),
                                    "fields": set(), "file": path.name}
                continue
            if line.startswith("}"):
                current = None
            m = re.match(r"^(\s*)def (\w+)", line)
            if m:
                name = m.group(2)
                owner = None if not m.group(1) else current
                if owner:
                    classes[owner]["methods"].add(name)
                elif not m.group(1):
                    top["def"].add(name)
                documented = False
                j = i - 1
                while j >= 0 and re.match(r"^\s*(#|\"\"\"|$)|.*\"\"\"\)\]$", lines[j]) and i - j < 12:
                    if lines[j].lstrip().startswith("#[doc") or lines[j].rstrip().endswith('""")]'):
                        documented = True
                    if not lines[j].strip():
                        break
                    j -= 1
                if not name.startswith("_") and not (owner or "").startswith("_") \
                        and not (owner or "").endswith("Iter"):
                    missing_doc.append(None if documented else f"{path.name}:{i + 1} {(owner + '.') if owner else ''}{name}")
                continue
            m = re.match(r"^\s+(?:public |private )?(\w+): ", line)
            if m and current and not line.lstrip().startswith("#"):
                classes[current]["fields"].add(m.group(1))
            m = re.match(r"^type (\w+) =", line)
            if m:
                top["type"].add(m.group(1))
            m = re.match(r"^enum (\w+)", line)
            if m:
                top["enum"].add(m.group(1))
            m = re.match(r"^([A-Za-z]\w*)\s*(?::[^=]+)?=", line)
            if m:
                top["const"].add(m.group(1))
    return classes, top, [x for x in missing_doc if x]


def page_classes(page, classes):
    """lib のページに対応する std のクラス名。"""
    if page["slug"] in PAGE_CLASSES:
        return [c for c in PAGE_CLASSES[page["slug"]] if c in classes]
    base = re.match(r"\w+", page["name"]).group(0)
    return [base] if base in classes else []


def method_rows(page):
    for block in page.get("sections", []):
        if block[0] == "methods":
            for entry in block[1]:
                yield entry[0], (entry[2] if len(entry) > 2 else None)


def page_names(page):
    """ページが説明している名前（slug・name の語・signature の語）。"""
    names = {page["slug"], page["slug"].lower()}
    names |= set(re.findall(r"\w+", page["name"]))
    names |= set(re.findall(r"\w+", page.get("signature", "")))
    return names


# ---------------------------------------------------------------- 各検査

def check_boundaries(errors):
    # 1. Verify no removed implicit-state / name-swap hacks remain in src/
    for path in sorted(SRC.rglob("*")):
        if not path.is_file() or path.suffix not in {".c", ".h", ".sp"}:
            continue
        text = read(path)
        for token in REMOVED_HACKS:
            if token in text:
                errors.append(f"removed hack {token!r} found in {path.relative_to(ROOT)}")

    # 2. Verify no sugar AST nodes leak past desugar.c into typecheck/codegen/complexity
    post_desugar = (
        sorted((SRC / "typecheck").glob("*.c"))
        + sorted((SRC / "codegen").glob("*.c"))
        + [SRC / "complexity.c"]
    )
    for path in post_desugar:
        text = read(path)
        for node in SUGAR_NODES:
            if re.search(rf"\b{node}\b", text):
                errors.append(f"sugar node {node} leaked into {path.relative_to(ROOT)}")

    # 3. Verify every std.* import in src/prelude.sp points to an existing src/std/*.sp
    prelude = read(SRC / "prelude.sp")
    for m in re.finditer(r"^from std\.(\w+) import \*$", prelude, re.MULTILINE):
        mod_path = SRC / "std" / f"{m.group(1)}.sp"
        if not mod_path.is_file():
            errors.append(f"missing std module referenced by prelude.sp: {mod_path.relative_to(ROOT)}")


def check_deprecated(errors, sources):
    # 4. 廃止した記述が残っていない（reference だけでなく手書きページ・lib・skill 全部）
    for rel, source in sources:
        for pattern, reason in DEPRECATED:
            if re.search(pattern, source):
                errors.append(f"{rel}: 古い記述が残っています「{pattern}」（{reason}）")


def check_api_coverage(errors, sources, classes, top):
    # 5. std の公開 API が lib ページと reference §16 に載っている
    refs = dict((str(rel), src) for rel, src in sources)
    pages = PAGES

    # (a) 公開クラスに lib のページがある
    covered_classes = set()
    for page in pages:
        covered_classes.update(page_classes(page, classes))
    for name, info in sorted(classes.items()):
        if name.startswith("_") or name.endswith("Iter"):
            continue
        if name not in covered_classes:
            errors.append(f"std の公開クラス {name}（{info['file']}）に lib のページがありません")

    # (b) 公開メソッドがページのメソッド表にある
    for page in pages:
        owners = page_classes(page, classes)
        rows = list(method_rows(page))
        sigs = " ".join(sig for sig, _ in rows)
        for owner in owners:
            internal = INTERNAL_METHODS.get(owner, set())
            for method in sorted(classes[owner]["methods"]):
                if method.startswith("_") or method in internal:
                    continue
                if owner.endswith("Iter"):
                    continue
                if not re.search(rf"(?<!\w){re.escape(method)}(?!\w)", sigs):
                    errors.append(f"lib/{page['slug']}.html のメソッド表に {owner}.{method} がありません")

    # (c) 公開のトップレベルの名前に説明がある
    page_name_union = set()
    for page in pages:
        page_name_union |= page_names(page)
    for kind in ("def", "const", "enum", "type"):
        for name in sorted(top[kind]):
            if name.startswith("_"):
                continue
            if name not in page_name_union and name.lower() not in page_name_union:
                errors.append(f"std の公開 {kind} {name} に lib のページがありません")

    # (d) 逆向き: ドキュメントに書かれた名前が std に実在する
    known = set(classes) | top["def"] | top["const"] | top["enum"] | top["type"] | BUILTIN_NAMES
    for page in pages:
        owners = page_classes(page, classes)
        if not owners:
            continue
        allowed = set(BUILTIN_NAMES) | set(re.findall(r"\w+", page["name"])) | {page["slug"]}
        for owner in owners:
            allowed |= classes[owner]["methods"] | classes[owner]["fields"] | {owner}
        for sig, _ in method_rows(page):
            for part in sig.split(" / "):
                part = part.strip()
                m = re.match(r"([A-Za-z_]\w*)(?:<[^>]*>)?(?:\(|$)", part)
                if m and len(m.group(1)) == 1 and not part.startswith(m.group(1) + "("):
                    continue  # a / b のような式中の変数名
                if m and m.group(1) in AUTO_DUNDERS and any(classes[o]["value"] for o in owners):
                    continue
                if m and m.group(1) not in allowed:
                    errors.append(f"lib/{page['slug']}.html のメソッド表の {m.group(1)} が std にありません")
    ref = refs.get("docs/reference.html", "")
    m = re.search(r'<h2 id="s16">.*?</main>', ref, re.S)
    if not m:
        errors.append("docs/reference.html に §16（id=s16）が見つかりません")
        return
    section = m.group(0)
    for row in re.findall(r"<tr><td>(.*?)</td>", section, re.S):
        for code in re.findall(r"<code>(.*?)</code>", row):
            name = re.match(r"[A-Za-z_]\w*", html.unescape(code))
            if name and name.group(0) not in known:
                errors.append(f"reference §16 の {name.group(0)} が std にありません")
    # §16 に載っているべき公開名
    section_text = html.unescape(section)
    for name in sorted(set(classes) | top["def"] | top["const"] | top["enum"]):
        if name.startswith("_") or name.endswith("Iter"):
            continue
        if name in ("ModInt",):
            continue
        if not re.search(rf"(?<![\w]){re.escape(name)}(?![\w])", section_text):
            errors.append(f"reference §16 に {name} がありません")


def check_facts(errors, sources, classes):
    refs = dict((str(rel), src) for rel, src in sources)
    ref = refs.get("docs/reference.html", "")

    # 6a. キーワード（tokenize.c の keywords[]）と reference §14 の列挙・語数
    tokenize = read(SRC / "parse" / "tokenize.c")
    m = re.search(r"char\* keywords\[\] = \{(.*?)\};", tokenize, re.S)
    keywords = re.findall(r'"(\w+)"', m.group(1)) if m else []
    m = re.search(r'<h3 id="search-キーワード">.*?の(\d+)語です', ref, re.S)
    if not keywords or not m:
        errors.append("キーワード一覧（tokenize.c / reference §14）を読み取れません")
    else:
        listed = re.findall(r"<code>(\w+)</code>", m.group(0).split("</h3>", 1)[1])
        if int(m.group(1)) != len(keywords):
            errors.append(f"reference §14 のキーワード数 {m.group(1)} は tokenize.c の {len(keywords)} と違います")
        if set(listed) != set(keywords):
            diff = sorted(set(keywords) ^ set(listed))
            errors.append(f"reference §14 のキーワードの列挙が tokenize.c と違います: {diff}")

    # 6b. 型パラメータ・引数の上限（spell.h）
    header = read(SRC / "spell.h")
    for macro, pattern, label in (("MAX_TPARAMS", r"型と数値を合わせて(\d+)個まで", "型パラメータ"),
                                  ("MAX_PARAMS", r"関数は引数(\d+)個まで", "関数の引数")):
        m = re.search(rf"#define {macro}\s+(\d+)", header)
        found = re.findall(pattern, ref)
        if not m or not found:
            errors.append(f"{label}の上限（spell.h の {macro} / reference）を読み取れません")
        elif any(int(n) != int(m.group(1)) for n in found):
            errors.append(f"reference の{label}の上限 {sorted(set(found))} は spell.h の {macro} = {m.group(1)} と違います")

    # 6c. lib ページの signature の value class / class が std の宣言と同じ
    for page in PAGES:
        owners = page_classes(page, classes)
        signature = page.get("signature", "")
        if not owners or page["kind"] != "クラス" or not signature:
            continue
        declared_value = classes[owners[0]]["value"]
        says_value = "value class" in signature
        if declared_value != says_value:
            errors.append(f"lib/{page['slug']}.html の signature の value class の有無が std の {owners[0]} と違います")

    # 6d. spell-lsp の配置手順に std/ が含まれる
    editor = refs.get("docs/editor.html", "")
    if "prelude.sp" in editor and not re.search(r"cp -r src/std", editor):
        errors.append("docs/editor.html: prelude.sp と一緒に src/std/ も配置する手順が必要です（driver.c は <exe_dir>/std/ を読む）")


def check_error_messages(errors, sources):
    # 7. 実行時エラーの文言がドキュメントに載っている
    corpus = " ".join(re.sub(r"\s+", " ", plain_text(src)) for _, src in sources)
    messages = []
    for path in sorted((SRC / "std").glob("*.sp")):
        for lineno, line in enumerate(read(path).split("\n"), 1):
            for text in re.findall(r'eprint\("([^"{]*)"\)', line):
                messages.append((f"{path.relative_to(ROOT)}:{lineno}", text))
    runtime = read(SRC / "codegen" / "asm_runtime_error.c")
    for text in re.findall(r'"(エラー: [^"]*)"', runtime):
        messages.append(("src/codegen/asm_runtime_error.c", text))
    for where, text in messages:
        if text in NO_PREFIX_ERRORS:
            body = text
        elif not text.startswith("エラー: "):
            errors.append(f"{where}: 実行時エラー「{text}」に「エラー: 」の接頭辞がありません")
            continue
        else:
            body = text[len("エラー: "):]
        if body not in corpus:
            errors.append(f"{where}: 実行時エラー「{text}」がどのドキュメントにも載っていません")


def report_missing_docs(missing):
    # 8. #[doc] が無い公開 API（警告のみ）
    if missing:
        print(f"note: #[doc] が無い公開 API が {len(missing)} 件あります（LSP のホバーに説明が出ません）:")
        for item in missing:
            print(f"  {item}")


def main() -> int:
    errors: list[str] = []
    sources = doc_sources()
    classes, top, missing_doc = parse_std()

    check_boundaries(errors)
    check_deprecated(errors, sources)
    check_api_coverage(errors, sources, classes, top)
    check_facts(errors, sources, classes)
    check_error_messages(errors, sources)

    if errors:
        for err in errors:
            print(f"ERROR: {err}", file=sys.stderr)
        return 1
    print("docs & boundary sync check passed.")
    internal = {f"{owner}.{name}" for owner, names in INTERNAL_METHODS.items() for name in names}
    report_missing_docs([m for m in missing_doc if m.split(" ", 1)[1] not in internal])
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
