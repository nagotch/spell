#!/usr/bin/env python3
"""spell のテストランナー。

使い方:
    tests/run.py                  全ケースを通常モードと ALIGN モードで実行
                                  （error はコード生成の前に止まるので通常モードだけ）
    tests/run.py dict s118        名前（file:case）にいずれかを含むものだけ
    tests/run.py --failed         前回失敗した分だけ
    tests/run.py --mode align -j 4
    tests/run.py --backend llvm   LLVM バックエンド（--backend=llvm）で実行する。
                                  未対応の構文は SKIP。asm-* / nasm の検査と
                                  asm-only の付いたケースは対象外

ケースファイル（tests/cases/*.test）の書式:

    === 名前
    # コメント
    --- run            最初のセクションが種類。本文は spell のソース
    print(1)
    --- out            以降は入力と期待値
    1
    （空行。ケースは必ず空行で終える）

本文は次の `--- ` / `=== ` 行の直前まで（各行の改行を含む）。見出しに
`noeol` を付けると末尾の改行を除き、`esc` を付けると \\n \\t \\r \\0 \\xHH \\\\ を
バイトへ戻す。

種類:
    run            コンパイルに成功し、実行して終了コードが一致すること
                   （`--- exit N` が無ければ 0）
    compile        コンパイルに成功すること（生成物の検査用）
    error          コンパイラが終了コード 1 で失敗すること（message が必須）
    runtime-error  実行が終了コード 1 になること（message が必須）
    script         本文を bash で実行し、終了コード 0 になること。--backend llvm では
                   $SPELL が --backend=llvm を足し、SPELL_TEST_BACKEND=llvm になる
    run / compile などは `file=パス`（tests/ からの相対）で本文の代わりに
    ファイルを読める。

入力と条件:
    stdin, args（1行1引数）, exit N, flags（コンパイラの追加引数）,
    env NAME=値（コンパイラの環境変数）, ulimit-v KB

検査:
    out, err           標準出力・標準エラーの完全一致
    out-has, err-has   各行を grep の基本正規表現として、どれも一致すること
    message            各行の文字列が標準エラーに含まれること
    message-grep       各行を grep の基本正規表現として一致すること
    err-awk            標準エラーに対する awk プログラム（終了コード 0）
    asm-has, asm-lacks 生成アセンブリに各行が一致する / しないこと
    asm-count N        一致する行数が N であること
    asm-awk            生成アセンブリに対する awk プログラム（終了コード 0）
    nasm [extern=名前] [got=名前]  nasm2gas.py で変換できること
    asm-only                     LLVM で SKIP する理由を本文に書く（script にも書ける）

asm-* の見出しには `ere`（拡張正規表現）`fixed`（固定文字列）と、検査範囲を
ラベル1つの本体に絞る `in=ラベルの正規表現`（`block` も付けると `.` で始まるラベルでも
打ち切る）を指定できる。

message などの中の {prelude-line:正規表現} は src/prelude.sp で一致する行の
番号に置き換わる（{prelude-line+1:...} はその次の行）。
"""

import argparse
import difflib
import os
import re
import shlex
import shutil
import subprocess
import sys
import tempfile
import time
from concurrent.futures import ThreadPoolExecutor, as_completed
from pathlib import Path

TESTS = Path(__file__).resolve().parent
ROOT = TESTS.parent
CASES = TESTS / "cases"
LAST_FAILED = TESTS / ".last-failed"
TIMEOUT = 180
# LLVM バックエンドが対応していない構文を示す標準エラーの印
LLVM_UNSUPPORTED = "LLVM バックエンド未対応:"

KINDS = {"run", "compile", "error", "runtime-error", "script"}
SECTIONS = {
    "stdin", "args", "exit", "flags", "env", "ulimit-v", "out", "err", "out-has",
    "err-has", "message", "message-grep", "err-awk", "asm-has", "asm-lacks",
    "asm-count", "asm-awk", "nasm", "asm-only",
}
# 種類ごとに書いても検査されないセクション。黙って通さず誤りにする
UNUSED = {
    "compile": {"stdin", "args", "exit", "ulimit-v", "out", "err", "out-has", "err-has",
                "message", "message-grep", "err-awk"},
    "error": {"stdin", "args", "exit", "ulimit-v", "asm-has", "asm-lacks", "asm-count",
              "asm-awk", "nasm"},
    "script": SECTIONS - {"asm-only"},
}
# 行を足して書けるセクション以外は1ケースに1回だけ
REPEATABLE = {"message", "message-grep", "env", "flags", "asm-has", "asm-lacks",
              "asm-count", "asm-awk"}


class CaseError(Exception):
    pass


class Section:
    def __init__(self, name, args, where):
        self.name, self.args, self.where = name, args, where
        self.lines = []

    def data(self):
        text = "".join(line + "\n" for line in self.lines).encode()
        if "noeol" in self.args:
            text = text[:-1]
        if "esc" in self.args:
            text = unescape(text, self.where)
        return text

    def items(self):
        return [line for line in self.data().decode().split("\n") if line]


class Case:
    def __init__(self, name, path, line):
        self.name, self.path, self.line = name, path, line
        self.sections = []

    @property
    def ident(self):
        return f"{self.path.stem}:{self.name}"

    @property
    def kind(self):
        return self.sections[0].name

    def all(self, name):
        return [s for s in self.sections[1:] if s.name == name]

    def one(self, name):
        found = self.all(name)
        return found[0] if found else None

    def source(self):
        head = self.sections[0]
        for arg in head.args:
            if arg.startswith("file="):
                return (TESTS / arg[5:]).read_bytes()
        return head.data()


def unescape(data, where):
    table = {b"n": b"\n", b"t": b"\t", b"r": b"\r", b"0": b"\0", b"\\": b"\\"}

    def replace(m):
        code = m.group(1)
        if code.startswith(b"x") and len(code) == 3:
            return bytes([int(code[1:], 16)])
        if code not in table:
            raise CaseError(f"{where}: 不明なエスケープ {m.group(0)!r}")
        return table[code]

    return re.sub(rb"\\(x[0-9a-fA-F]{2}|.)", replace, data, flags=re.S)


def parse_file(path):
    cases = []
    case = None
    lines = path.read_bytes().decode().split("\n")
    if lines and lines[-1] == "":
        lines.pop()

    def finish():
        if case is None:
            return
        where = f"{path.name}:{case.line}"
        if not case.sections:
            raise CaseError(f"{where}: ケース {case.name} に本文がありません")
        last = case.sections[-1]
        if not last.lines or last.lines[-1] != "":
            raise CaseError(f"{where}: ケース {case.name} は空行で終えてください")
        last.lines.pop()
        validate(case)
        cases.append(case)

    for number, line in enumerate(lines, 1):
        where = f"{path.name}:{number}"
        if line.startswith("=== "):
            finish()
            case = Case(line[4:], path, number)
            if not re.fullmatch(r"[^\s:]+", case.name):
                raise CaseError(f"{where}: ケース名に空白と : は使えません")
        elif line.startswith("--- "):
            if case is None:
                raise CaseError(f"{where}: === より前にセクションがあります")
            name, *args = line[4:].split()
            allowed = SECTIONS if case.sections else KINDS
            if name not in allowed:
                raise CaseError(f"{where}: 不明なセクション {name}")
            case.sections.append(Section(name, args, where))
        elif case is None or not case.sections:
            if line and not line.startswith("#"):
                raise CaseError(f"{where}: コメントでもセクションでもない行です")
        else:
            case.sections[-1].lines.append(line)
    finish()
    return cases


def validate(case):
    where = f"{case.path.name}:{case.line} {case.name}"
    seen = set()
    for section in case.sections[1:]:
        if section.name in UNUSED.get(case.kind, ()):
            raise CaseError(f"{where}: {case.kind} では {section.name} を検査できません")
        if section.name in seen and section.name not in REPEATABLE:
            raise CaseError(f"{where}: {section.name} が重複しています")
        seen.add(section.name)
        if section.name in ("exit", "ulimit-v") and len(section.args) != 1:
            raise CaseError(f"{where}: {section.name} には数を1つ指定してください")
        if section.name == "asm-count" and sum(a.isdigit() for a in section.args) != 1:
            raise CaseError(f"{where}: asm-count には行数を1つ指定してください")
    for section in case.sections:
        for arg in section.args:
            ok = arg in ("noeol", "esc")
            if section is case.sections[0]:
                ok = ok or arg.startswith("file=")
            elif section.name in ("exit", "ulimit-v"):
                ok = arg.isdigit()
            elif section.name == "env":
                ok = "=" in arg
            elif section.name == "flags":
                ok = arg.startswith("-")
            elif section.name == "nasm":
                ok = arg.startswith(("extern=", "got="))
            elif section.name in ("asm-has", "asm-lacks", "asm-count", "asm-awk"):
                ok = ok or arg in ("ere", "fixed", "block") or arg.startswith("in=") \
                    or (section.name == "asm-count" and arg.isdigit())
            if not ok:
                raise CaseError(f"{where}: {section.name} の指定が不明です: {arg}")
    messages = case.all("message") + case.all("message-grep")
    if case.kind in ("error", "runtime-error") and not any(s.items() for s in messages):
        raise CaseError(f"{where}: {case.kind} には message が必要です")
    for section in case.all("asm-has") + case.all("asm-lacks") + case.all("out-has") \
            + case.all("err-has") + case.all("asm-only") + messages:
        if not section.items():
            raise CaseError(f"{where}: {section.name} が空です")


def load_cases():
    cases, seen = [], {}
    for path in sorted(CASES.glob("*.test")):
        for case in parse_file(path):
            if case.name in seen:
                raise CaseError(f"ケース名が重複しています: {case.name}"
                                f"（{seen[case.name]} と {path.name}:{case.line}）")
            seen[case.name] = f"{path.name}:{case.line}"
            cases.append(case)
    return cases


class Failure(Exception):
    pass


class Skip(Exception):
    pass


class Context:
    def __init__(self, case, mode, work, spell, funcs, script_spell):
        self.case, self.mode, self.work = case, mode, work
        self.spell, self.funcs = spell, funcs
        # script に $SPELL として渡すもの（llvm では --backend=llvm を足すラッパー）
        self.script_spell = script_spell
        home = work / "home"
        home.mkdir()
        self.env = {k: v for k, v in os.environ.items()
                    if k not in ("SPELL_ASSERT_CALL_ALIGN", "SPELL_TEST_BACKEND",
                                 "XDG_CACHE_HOME")}
        # spell の実行モードは $HOME/.cache/spell に書く。利用者の実キャッシュを
        # 触らないよう、ケースごとの一時ディレクトリを HOME にする
        self.env["HOME"] = str(home)
        if mode == "align":
            self.env["SPELL_ASSERT_CALL_ALIGN"] = "1"

    def run(self, argv, stdin=b"", env=None):
        try:
            return subprocess.run([str(a) for a in argv], cwd=self.work, input=stdin,
                                  capture_output=True, env=env or self.env, timeout=TIMEOUT)
        except subprocess.TimeoutExpired:
            raise Failure(f"{TIMEOUT} 秒で終わりませんでした: {argv[0]}")


def status(code):
    return 128 - code if code < 0 else code


def text(data):
    return data.decode("utf-8", "backslashreplace")


def expand(line):
    def line_number(m):
        sources = [ROOT / "src" / "prelude.sp"] + sorted((ROOT / "src" / "std").glob("*.sp"))
        found = []
        for src_path in sources:
            for i, s in enumerate(src_path.read_text().split("\n"), 1):
                if re.search(m.group(2), s):
                    found.append(i)
        if len(found) != 1:
            raise Failure(f"prelude.sp / std/*.sp で {m.group(2)!r} に一致する行が {len(found)} 個です")
        return str(found[0] + int(m.group(1) or 0))

    return re.sub(r"\{prelude-line(\+\d+)?:(.*?)\}", line_number, line)


def grep(ctx, pattern, data, mode=None):
    """一致した行数を返す。"""
    argv = ["grep", "-c"]
    if mode:
        argv.append(mode)
    result = ctx.run(argv + ["-e", pattern], data)
    if result.returncode not in (0, 1):
        raise Failure(f"grep に失敗しました: {pattern}\n{text(result.stderr)}")
    return int(result.stdout)


def awk(ctx, program, data, label):
    (ctx.work / "check.awk").write_bytes(program)
    (ctx.work / "check.in").write_bytes(data)
    result = ctx.run(["awk", "-f", "check.awk", "check.in"])
    if result.returncode != 0:
        raise Failure(f"{label} が失敗しました（終了コード {result.returncode}）\n"
                      f"{text(program)}{text(result.stderr)}")


def asm_region(asm, section):
    label = next((a[3:] for a in section.args if a.startswith("in=")), None)
    if label is None:
        return asm
    first = rb"[A-Za-z_.$]" if "block" in section.args else rb"[A-Za-z_$]"
    other = re.compile(first + rb"[A-Za-z0-9_.$]*:")
    start = re.compile(label.encode() + b":")
    region, inside = [], False
    for line in asm.split(b"\n"):
        if start.match(line):
            inside = True
        elif inside and other.match(line):
            break
        if inside:
            region.append(line + b"\n")
    if not region:
        raise Failure(f"ラベル {label} が生成アセンブリにありません")
    return b"".join(region)


def check_asm(ctx, asm):
    for section in ctx.case.sections[1:]:
        if not section.name.startswith("asm-"):
            continue
        region = asm_region(asm, section)
        mode = "-E" if "ere" in section.args else "-F" if "fixed" in section.args else None
        if section.name == "asm-awk":
            awk(ctx, section.data(), region, section.where)
            continue
        for pattern in section.items():
            count = grep(ctx, pattern, region, mode)
            if section.name == "asm-has" and count == 0:
                raise Failure(f"生成アセンブリに一致がありません: {pattern}")
            if section.name == "asm-lacks" and count != 0:
                raise Failure(f"生成アセンブリに不要な一致があります（{count} 行）: {pattern}")
            if section.name == "asm-count":
                want = int(next(a for a in section.args if a.isdigit()))
                if count != want:
                    raise Failure(f"一致する行数が {count} です（期待 {want}）: {pattern}")


def check_nasm(ctx, section):
    args = dict(a.split("=", 1) for a in section.args)
    asm = (ctx.work / "main.s").read_bytes()
    result = ctx.run([sys.executable, "-B", ROOT / "tools" / "nasm2gas.py", "main.sp"], asm)
    if result.returncode != 0:
        raise Failure(f"nasm2gas.py が失敗しました\n{text(result.stderr)}")
    out = result.stdout
    for key, extra, mode in (("extern", r"^[[:space:]]*call {} wrt [.][.]plt$", "-E"),
                             ("got", "[rel {} wrt ..got]", "-F")):
        name = args.get(key)
        if name and not (grep(ctx, f"^extern {name}$", out)
                         and grep(ctx, extra.format(name), out, mode)):
            raise Failure(f"外部参照 {name}（{key}）がありません")
    if grep(ctx, r"^[[:space:]]*\.(quad|byte|balign|data|bss|text|zero|global|"
                 r"intel_syntax|section)\b", out, "-E"):
        raise Failure("GAS のディレクティブが変換されずに残っています")


def compare(label, want, got):
    if want == got:
        return
    diff = difflib.unified_diff(text(want).splitlines(True), text(got).splitlines(True),
                                f"期待する{label}", f"実際の{label}")
    body = "".join(d if d.endswith("\n") else d + "\n（末尾に改行なし）\n" for d in diff)
    raise Failure(f"{label}が一致しません\n{body or f'{want!r} != {got!r}'}")


def check_streams(ctx, stdout, stderr):
    case = ctx.case
    if case.one("err"):
        compare("標準エラー", case.one("err").data(), stderr)
    if case.one("out"):
        compare("標準出力", case.one("out").data(), stdout)
    for name, data in (("out-has", stdout), ("err-has", stderr), ("message-grep", stderr)):
        for section in case.all(name):
            for pattern in map(expand, section.items()):
                if not grep(ctx, pattern, data):
                    raise Failure(f"{name}: 一致がありません: {pattern}\n実際:\n{text(data)}")
    for section in case.all("message"):
        for part in map(expand, section.items()):
            if part.encode() not in stderr:
                raise Failure(f"期待するメッセージがありません: {part}\n実際:\n{text(stderr)}")
    for section in case.all("err-awk"):
        awk(ctx, section.data(), stderr, section.where)


def has_asm_checks(case):
    return any(s.name.startswith("asm-") or s.name == "nasm" for s in case.sections[1:])


def execute(ctx):
    case = ctx.case
    llvm = ctx.mode == "llvm"
    if llvm:
        if case.one("asm-only"):
            raise Skip(" ".join(case.one("asm-only").items()))
        if case.kind == "compile" and has_asm_checks(case):
            raise Skip("生成アセンブリの検査だけのケース")
    if case.kind == "script":
        env = dict(ctx.env, SPELL=str(ctx.script_spell), TESTS=str(TESTS), ROOT=str(ROOT),
                   PYTHON=sys.executable, PYTHONDONTWRITEBYTECODE="1")
        if llvm:
            env["SPELL_TEST_BACKEND"] = "llvm"
        result = ctx.run(["bash", "-euo", "pipefail", "-c", text(case.sections[0].data())], env=env)
        if result.returncode != 0:
            raise Failure(f"終了コード {result.returncode}\n"
                          f"{text(result.stdout)}{text(result.stderr)}")
        return

    (ctx.work / "main.sp").write_bytes(case.source())
    env = dict(ctx.env)
    for section in case.all("env"):
        env.update(a.split("=", 1) for a in section.args)
    flags = [a for s in case.all("flags") for a in s.args]
    backend = ["--backend=llvm"] if llvm else []
    built = ctx.run([ctx.spell, *backend, *flags, "-S", "-o", "main", "main.sp"], env=env)
    if llvm and built.returncode == 1:
        prefix = "エラー: " + LLVM_UNSUPPORTED
        for line in text(built.stderr).splitlines():
            if line.startswith(prefix):
                raise Skip(line.removeprefix(prefix).strip())
    if case.kind == "error":
        if built.returncode != 1:
            raise Failure(f"コンパイラの終了コードが {built.returncode} です（期待 1）\n"
                          f"{text(built.stderr)}")
        check_streams(ctx, built.stdout, built.stderr)
        return
    if built.returncode != 0:
        raise Failure(f"コンパイルに失敗しました（終了コード {built.returncode}）\n"
                      f"{text(built.stderr)}")
    if not llvm:
        asm = (ctx.work / "main.s").read_bytes()
        check_asm(ctx, asm)
        if case.one("nasm"):
            check_nasm(ctx, case.one("nasm"))
        if case.kind == "compile":
            return
        linked = ctx.run(["cc", "-o", "main", "main.s", ctx.funcs])
    else:
        # spell が -o / 実行モードで使う最適化で .ll を読む（提出はジャッジと同じ -O2、
        # --debug は -O1）。compile ケースもここまでで IR を検証する
        linked = ctx.run(["clang", "-O1" if "--debug" in flags else "-O2", "-march=native", "-Wno-override-module",
                          "-Wno-unused-command-line-argument", "-fuse-ld=lld", "-o", "main",
                          "main.ll", ctx.funcs, "-lm"],
                         env=dict(ctx.env, NIX_ENFORCE_NO_NATIVE="0"))
    if linked.returncode != 0:
        raise Failure(f"リンクに失敗しました\n{text(linked.stderr)}")
    if case.kind == "compile":
        return
    argv = ["./main"]
    if case.one("args"):
        argv += case.one("args").items()
    if case.one("ulimit-v"):
        limit = case.one("ulimit-v").args[0]
        argv = ["bash", "-c", f'ulimit -v {limit} && exec "$@"', "bash", *argv]
    stdin = case.one("stdin").data() if case.one("stdin") else b""
    result = ctx.run(argv, stdin)
    want = 1 if case.kind == "runtime-error" else 0
    if case.one("exit"):
        want = int(case.one("exit").args[0])
    if status(result.returncode) != want:
        raise Failure(f"終了コードが {status(result.returncode)} です（期待 {want}）\n"
                      f"標準出力:\n{text(result.stdout)}\n標準エラー:\n{text(result.stderr)}")
    check_streams(ctx, result.stdout, result.stderr)


def run_case(case, mode, base, spell, funcs, script_spell):
    work = Path(tempfile.mkdtemp(prefix=f"{case.name[:40]}.{mode}.", dir=base))
    try:
        execute(Context(case, mode, work, spell, funcs, script_spell))
    except Skip as skip:
        shutil.rmtree(work, ignore_errors=True)
        return case, mode, None, work, str(skip)
    except Exception as error:  # どんな失敗もケースの失敗として数える
        reason = str(error) if isinstance(error, Failure) else repr(error)
        return case, mode, reason, work, None
    shutil.rmtree(work, ignore_errors=True)
    return case, mode, None, work, None


def report(case, mode, reason, work):
    print(f"\n=== FAIL {case.ident} [{mode}]  ({case.path.relative_to(ROOT)}:{case.line})")
    print(reason.rstrip())
    if case.kind != "script":
        print("--- ソース")
        print(text(case.source()).rstrip())
    print(f"--- 生成物: {work}")
    option = "--backend llvm" if mode == "llvm" else f"--mode {mode}"
    print(f"--- 再実行: tests/run.py {option} {shlex.quote(case.ident)}")


def main():
    parser = argparse.ArgumentParser(description="spell のテストを実行する")
    parser.add_argument("filters", nargs="*", help="名前（file:case）の一部。完全な名前も可")
    parser.add_argument("--failed", action="store_true", help="前回失敗した分だけ実行する")
    parser.add_argument("--mode", choices=("normal", "align", "both"), default="both")
    parser.add_argument("--backend", choices=("asm", "llvm"), default="asm",
                        help="llvm は --mode を使わず、通常の 1 回だけ実行する")
    parser.add_argument("--skip-report", action="store_true",
                        help="SKIP したケースと理由を表示する（--backend llvm 用）")
    parser.add_argument("-j", "--jobs", type=int, default=min(os.cpu_count() or 1, 10))
    parser.add_argument("--list", action="store_true", help="ケース名を表示するだけ")
    parser.add_argument("--no-build", action="store_true")
    options = parser.parse_args()

    try:
        cases = load_cases()
    except CaseError as error:
        sys.exit(f"ケースファイルの誤り: {error}")
    if options.backend == "llvm":
        modes = ["llvm"]  # .last-failed でもアセンブリ版と分けて覚える
    else:
        modes = ["normal", "align"] if options.mode == "both" else [options.mode]

    previous = set()
    if LAST_FAILED.exists():
        previous = {tuple(line.split()) for line in LAST_FAILED.read_text().splitlines()}
    known = {c.ident for c in cases}
    selected = []
    for case in cases:
        # 完全な名前を指定したときは、それを接頭辞に持つ別のケースを含めない
        if options.filters and not any(
                case.ident == f if f in known else f in case.ident for f in options.filters):
            continue
        for mode in modes:
            if mode == "align" and case.kind == "error":
                continue  # ALIGN の検査はコード生成にあり、その前に止まる
            if not options.failed or (mode, case.ident) in previous:
                selected.append((case, mode))
    if options.list:
        print("\n".join(dict.fromkeys(c.ident for c, _ in selected)))
        return 0
    if not selected:
        if options.failed and not options.filters:
            print("前回失敗したケースはありません")
            return 0
        print("実行するケースがありません（error は通常モードでだけ実行します）"
              if modes == ["align"] else "一致するケースがありません", file=sys.stderr)
        return 1

    started = time.monotonic()
    if not options.no_build:
        build = subprocess.run(["make", "-C", str(ROOT / "src"), f"-j{options.jobs}"],
                               capture_output=True, text=True)
        if build.returncode != 0:
            sys.exit(build.stdout + build.stderr)
    spell = Path(os.environ.get("SPELL_BIN") or ROOT / "src" / "spell").resolve()
    base = Path(tempfile.mkdtemp(prefix="spell-test."))
    funcs = base / "funcs.o"
    subprocess.run(["cc", "-c", "-o", str(funcs), str(TESTS / "funcs.c")], check=True)

    script_spell = spell
    if options.backend == "llvm":
        script_spell = base / "spell-llvm"
        script_spell.write_text(f'#!/bin/sh\nexec {shlex.quote(str(spell))} --backend=llvm "$@"\n')
        script_spell.chmod(0o755)

    # 時間のかかる script を先に始めて、末尾に残らないようにする
    selected.sort(key=lambda item: item[0].kind != "script")
    failures, skipped = [], []
    with ThreadPoolExecutor(max(1, options.jobs)) as pool:
        futures = [pool.submit(run_case, c, m, base, spell, funcs, script_spell)
                   for c, m in selected]
        for future in as_completed(futures):
            case, mode, reason, work, skip = future.result()
            if skip is not None:
                skipped.append((case, mode, skip))
            elif reason is not None:
                failures.append((case, mode, reason, work))
                report(case, mode, reason, work)

    ran = {(mode, case.ident) for case, mode in selected}
    failed = {(mode, case.ident) for case, mode, _, _ in failures}
    remaining = {p for p in previous - ran if p[1] in known} | failed
    LAST_FAILED.write_text("".join(f"{m} {i}\n" for m, i in sorted(remaining)))
    if not failures:
        shutil.rmtree(base, ignore_errors=True)

    print()
    if options.skip_report:
        for case, _, why in sorted(skipped, key=lambda item: item[0].ident):
            print(f"SKIP {case.ident}: {why}")
        print()
    for mode in modes:
        total = sum(1 for _, m in selected if m == mode)
        failed_count = sum(1 for m, _ in failed if m == mode)
        skip_count = sum(1 for _, m, _ in skipped if m == mode)
        passed = total - failed_count - skip_count
        if mode == "llvm":
            print(f"{mode}: {passed} passed, {skip_count} skipped, {failed_count} failed "
                  f"（全 {total}）")
        else:
            print(f"{mode}: {passed} / {total} cases passed.")
    print(f"{time.monotonic() - started:.1f} 秒")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
