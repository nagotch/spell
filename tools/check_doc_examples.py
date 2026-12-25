#!/usr/bin/env python3
"""手書きドキュメントのコード例を実際に実行し、載っている出力と一致するか検査する。

docs/lib/*.html の例は tools/gen_lib_docs.py が生成時に検証する。それ以外の
docs/*.html（reference / sugar / guide / index など）の例は手書きで、
仕様が変わると黙って古くなるため、ここで検査する。

対象は `<figure class="code">` の直後に `<figure class="out">` が続く組。
出力側の figcaption で意味を決める。

  入力 / 入力が「1 2 3」のときの出力   標準入力（caption 中の「 / 」は改行）
  出力 / 標準出力                      標準出力と一致（末尾の改行は無視）
  出力（抜粋）                         標準出力の先頭と一致
  出力（終了コードは N）               標準出力に加えて終了コードも検査
  標準エラー                           標準エラーと一致
  コンパイラの出力 / 実際のエラー表示  コンパイルが失敗し、標準エラーが一致
                                       （コードの figcaption を小文字にしたファイル名で保存）

直後に out が無いコード（説明用の断片）は検査しない。
実行例は明記されていない限り終了コード 0 を期待する。

使い方:
  python3 tools/check_doc_examples.py              全ページ
  python3 tools/check_doc_examples.py docs/guide.html ...
  python3 tools/check_doc_examples.py --spell PATH  コンパイラの場所を指定
"""

import argparse
import html
import os
import re
import subprocess
import sys
import tempfile
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
DOCS = ROOT / "docs"
FIGURE = re.compile(
    r'<figure class="(code|out)">\s*<figcaption>(.*?)</figcaption>\s*<pre>(.*?)</pre>\s*</figure>',
    re.S)
# 実行しないコード（エディタの設定ファイルなど）。figcaption が *.SP でないものは
# 出力の figure が付かないので、ここへ来ることはない。
PROGRAM_ARGS = ["xyz"]
TIMEOUT = 30


def plain(fragment):
    return html.unescape(re.sub(r"<[^>]+>", "", fragment))


def split_pages(path):
    """(行番号, コードの caption, コード, [(出力の caption, 本文)]) を返す。

    out の figure は、コードの直後（間に空白しかない）に続くものだけを組にする。
    間に文章が挟まる単独の out（エラー表示の例など）は検査しない。
    """
    source = path.read_text(encoding="utf-8")
    figures = [(m.group(1), plain(m.group(2)), plain(m.group(3)),
                source[:m.start()].count("\n") + 1, m.start(), m.end())
               for m in FIGURE.finditer(source)]
    i = 0
    while i < len(figures):
        kind, caption, body, line, _, end = figures[i]
        i += 1
        if kind != "code":
            continue
        outs = []
        while (i < len(figures) and figures[i][0] == "out"
               and not source[end:figures[i][4]].strip()):
            outs.append((figures[i][1], figures[i][2]))
            end = figures[i][5]
            i += 1
        if outs:
            yield line, caption, body, outs


def build_case(line, caption, body, outs):
    """出力側の figure から、実行条件と期待値を組み立てる。"""
    case = {"line": line, "title": caption, "code": body, "stdin": "",
            "stdout": None, "stderr": None, "compile_error": None,
            "prefix": False, "exit": 0}
    for out_caption, text in outs:
        m = re.search(r"入力が「(.*?)」のときの出力", out_caption)
        if m:
            case["stdin"] = m.group(1).replace(" / ", "\n") + "\n"
            case["stdout"] = text
        elif out_caption.startswith("入力"):
            case["stdin"] = text + "\n"
        elif out_caption in ("コンパイラの出力", "実際のエラー表示"):
            case["compile_error"] = text
        elif out_caption == "標準エラー":
            case["stderr"] = text
        elif out_caption.startswith("出力") or out_caption == "標準出力":
            case["stdout"] = text
            case["prefix"] = "抜粋" in out_caption
            m = re.search(r"終了コードは (\d+)", out_caption)
            if m:
                case["exit"] = int(m.group(1))
        else:
            raise ValueError(f"出力の見出しを解釈できません: {out_caption}")
    if all(case[key] is None for key in ("stdout", "stderr", "compile_error")):
        raise ValueError("入力に対応する出力がありません")
    return case


def run_case(spell, case):
    """失敗の説明（文字列）か、通ったら None を返す。"""
    with tempfile.TemporaryDirectory() as td:
        td = Path(td)
        home = td / "home"
        home.mkdir()
        env = dict(os.environ, HOME=str(home), PYTHONDONTWRITEBYTECODE="1")
        work = td / "work"
        work.mkdir()
        name = case["title"].lower() if case["compile_error"] is not None else "ex.sp"
        if not name.endswith(".sp"):
            name = "ex.sp"
        (work / name).write_text(case["code"] + "\n", encoding="utf-8")
        if case["compile_error"] is not None:
            command = [str(spell), name, "-S", "-o", "out.s"]
        else:
            command = [str(spell), name, "--", *PROGRAM_ARGS]
        try:
            r = subprocess.run(command, cwd=work, env=env, input=case["stdin"],
                               capture_output=True, text=True, timeout=TIMEOUT)
        except subprocess.TimeoutExpired:
            return "実行がタイムアウトしました"
    if case["compile_error"] is not None:
        if r.returncode != 1:
            return f"コンパイラの終了コードが {r.returncode}（期待 1）"
        want, got = case["compile_error"].rstrip("\n"), r.stderr.rstrip("\n")
        if got != want:
            return f"コンパイラの出力が一致しません\n    期待: {want!r}\n    実際: {got!r}"
        return None
    if case["stdout"] is not None:
        want, got = case["stdout"].rstrip("\n"), r.stdout.rstrip("\n")
        ok = got.startswith(want) if case["prefix"] else got == want
        if not ok:
            return (f"標準出力が一致しません（終了コード {r.returncode}）\n"
                    f"    期待: {want[:300]!r}\n    実際: {got[:300]!r}\n"
                    f"    標準エラー: {r.stderr.strip()[:200]!r}")
    if case["stderr"] is not None:
        want, got = case["stderr"].rstrip("\n"), r.stderr.rstrip("\n")
        if got != want:
            return f"標準エラーが一致しません\n    期待: {want!r}\n    実際: {got!r}"
    if r.returncode != case["exit"]:
        return f"終了コードが {r.returncode}（期待 {case['exit']}）"
    return None


def main():
    parser = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    parser.add_argument("pages", nargs="*", help="検査する HTML（省略時は docs/*.html 全部）")
    parser.add_argument("--spell", default=os.environ.get("SPELL") or str(ROOT / "src" / "spell"))
    parser.add_argument("-j", "--jobs", type=int, default=2)
    args = parser.parse_args()

    spell = Path(args.spell)
    if not spell.is_file():
        print(f"コンパイラが見つかりません: {spell}（make -C src で作ってください）", file=sys.stderr)
        return 2
    pages = [Path(p).resolve() for p in args.pages] or sorted(DOCS.glob("*.html"))

    cases = []
    for path in pages:
        for line, caption, body, outs in split_pages(path):
            try:
                cases.append((path, build_case(line, caption, body, outs)))
            except ValueError as error:
                print(f"{path}:{line}: [{caption}] {error}", file=sys.stderr)
                return 1
    with ThreadPoolExecutor(max_workers=max(1, args.jobs)) as pool:
        results = list(pool.map(lambda pc: run_case(spell, pc[1]), cases))

    failures = [(path, case, why) for (path, case), why in zip(cases, results) if why]
    for path, case, why in failures:
        shown = path.relative_to(ROOT) if path.is_relative_to(ROOT) else path
        print(f"{shown}:{case['line']}: [{case['title']}] {why}")
    if failures:
        print(f"FAIL: 手書きドキュメントの例 {len(failures)} / {len(cases)} 件が一致しません")
        return 1
    print(f"OK: 手書きドキュメントの例 {len(cases)} / {len(cases)} 件が実行結果と一致しました")
    return 0


if __name__ == "__main__":
    sys.exit(main())
