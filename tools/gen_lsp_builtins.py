#!/usr/bin/env python3
"""言語サーバーが使う組み込みの説明表（src/lsp/lsp_builtins.h）を作る。

情報源は docs/lib と同じ tools/lib_docs_data.py。print や a.append のように
コンパイラが直接処理する組み込みは Function も #[doc] も持たないので、
ホバー・補完・シグネチャヘルプはこの表を引く。

使い方:
  python3 tools/gen_lsp_builtins.py          # 生成して書き出す
  python3 tools/gen_lsp_builtins.py --check  # 最新かどうかだけ調べる
"""
import html
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "tools"))
import lib_docs_data  # noqa: E402

OUTPUT = ROOT / "src" / "lsp" / "lsp_builtins.h"

# ページ名が型の別名のもの。メソッドは実体のクラスの持ち物にする
CLASS_OF_PAGE = {"Pos2": "Pos", "Pos3": "Pos", "mint99": "ModInt", "mint17": "ModInt"}


def plain(fragment):
    """docs の HTML 断片を、ホバーで読める markdown にする。"""
    text = re.sub(r"<code>(.*?)</code>", r"`\1`", fragment, flags=re.S)
    text = re.sub(r"<[^<>]+>", "", text)
    return html.unescape(text).strip()


def strip_generics(name):
    return re.sub(r"<.*>", "", name).strip()


def page_names(page):
    """"gcd / lcm" のようにまとめたページは、名前ごとに分ける。"""
    return [strip_generics(n) for n in page["name"].split(" / ")]


def signature_of(page, name):
    """ページの signature から、name の行を選ぶ。"""
    lines = [line for line in page.get("signature", "").split("\n") if line]
    own = [line for line in lines if re.search(r"(^|[ .])%s\b" % re.escape(name), line)]
    return "\n".join(own or lines) or name


def method_names(signature):
    """methods の行の見出し（"min() -> T / max() -> T" など）から名前と署名を取り出す。"""
    out = []
    for part in signature.split(" / "):
        match = re.match(r"^([A-Za-z_]\w*)(<[^()]*>)?(?=\(|$| ->)", part)
        # "a / b" のような演算子の行の被演算子は、メソッド名ではない
        if match and (len(match.group(1)) > 1 or "(" in part):
            out.append((match.group(1), part))
    return out


def entries():
    """(持ち主のクラス名（無ければ空）, 名前, 署名, 説明) を、重複なく返す。"""
    seen = set()
    out = []

    def add(owner, name, signature, doc):
        key = (owner, name, signature)
        if key not in seen:
            seen.add(key)
            out.append((owner, name, signature, doc))

    for page in lib_docs_data.PAGES:
        is_class = page["kind"] == "クラス"
        for name in page_names(page):
            add("", name, signature_of(page, name), page["summary"])
        if not is_class:
            continue
        owner = strip_generics(page["name"])
        owner = CLASS_OF_PAGE.get(owner, owner)
        if owner != strip_generics(page["name"]):
            add("", owner, signature_of(page, owner), page["summary"])
        for section in page["sections"]:
            if section[0] != "methods":
                continue
            for row in section[1]:
                # 4つ目は docs で折りたたむ続きの文。ホバーには1つにつないで出す
                doc = "。".join(row[1:2] + row[3:4])
                for name, signature in method_names(row[0]):
                    if name in (owner, strip_generics(page["name"])):
                        name = "__init__"
                    add(owner, name, signature, plain(doc))
    return out


def c_string(text):
    escaped = text.replace("\\", "\\\\").replace('"', '\\"').replace("\n", "\\n")
    return '"%s"' % escaped


def render():
    lines = [
        "// 生成物。tools/gen_lsp_builtins.py が tools/lib_docs_data.py から作る。直接編集しない",
        "#ifndef LSP_BUILTINS_H",
        "#define LSP_BUILTINS_H",
        "",
        "typedef struct {",
        "    const char* owner; // メソッドを持つクラス名。関数・クラス自体などは \"\"",
        "    const char* name;",
        "    const char* signature;",
        "    const char* doc; // markdown",
        "} LspBuiltin;",
        "",
        "static const LspBuiltin lsp_builtins[] = {",
    ]
    for entry in entries():
        lines.append("    { %s }," % ", ".join(c_string(field) for field in entry))
    lines += [
        "};",
        "",
        "#define LSP_BUILTIN_COUNT ((long)(sizeof(lsp_builtins) / sizeof(lsp_builtins[0])))",
        "",
        "#endif",
        "",
    ]
    return "\n".join(lines)


def main():
    content = render()
    if sys.argv[1:] == ["--check"]:
        current = OUTPUT.read_text(encoding="utf-8") if OUTPUT.exists() else ""
        if current != content:
            print("src/lsp/lsp_builtins.h が古いです。python3 tools/gen_lsp_builtins.py を実行してください")
            return 1
        print("lsp builtins: up to date (%d entries)" % len(entries()))
        return 0
    if sys.argv[1:]:
        print(__doc__)
        return 2
    OUTPUT.write_text(content, encoding="utf-8")
    print("wrote %s (%d entries)" % (OUTPUT.relative_to(ROOT), len(entries())))
    return 0


if __name__ == "__main__":
    sys.exit(main())
