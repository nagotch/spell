#!/usr/bin/env python3
"""indent/spell.vim の字下げをヘッドレス NeoVim で確認する。

各ケースの行の次の行を `==` で整え、字下げ幅を照合する。
nvim が無い環境では何もせず成功する。
"""
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

INDENT = Path(__file__).resolve().parent / "indent" / "spell.vim"

# (直前の行, 次の行の字下げ幅)
CASES = [
    ("if c == '#':", 4),
    ('if c == "#":', 4),
    ("if c == 'a:b':", 4),
    (r"if c == '\'#':", 4),
    (r'if c == "\"#":', 4),
    (r"if c == '\\':  # 注", 4),
    ("""if c == '"#':""", 4),
    ('''if c == "'#":''', 4),
    ("if c == 'a':  # 注", 4),
    ('if c == "a":  # 注', 4),
    ("if c == f'#{v}':", 4),
    ("if c == f'{d['#']}':", 4),
    ('if c == f"{d["#"]}":', 4),
    ("if c == f'{f'{v}'}#':", 4),
    (r"if c == f'\{#':", 4),
    ("while s != '{': # {", 4),
    ("s = '#:'", 0),
    ("s = 'a' # 次を開く:", 0),
    ("s = '{'", 0),
    ("# if x:", 0),
    ("if c == '#': print(c)", 0),
    ("#[memo] :fib(n):", 4),
    ("#[memo] def fib(n):", 4),
    ("#[memo]", 0),
    (":fib(n):  # 注", 4),
    ("#[inline] :sq(x): return x  # 注:", 0),
]

RUN = """
set nomore noswapfile
execute 'source' fnameescape($SPELL_INDENT)
setlocal shiftwidth=4 expandtab
let out = []
for line in readfile($SPELL_CASES)
  silent %delete _
  " 直さなければ残る幅 8 から始める
  call setline(1, [line, '        x'])
  normal! 2G==
  call add(out, string(indent(2)))
endfor
call writefile(out, $SPELL_OUT)
qa!
"""


def main():
    nvim = shutil.which("nvim")
    if not nvim:
        print("nvim が無いので省略します")
        return 0
    with tempfile.TemporaryDirectory() as tmp:
        cases, script, out = (Path(tmp) / n for n in ("cases.txt", "run.vim", "out.txt"))
        cases.write_text("".join(line + "\n" for line, _ in CASES))
        script.write_text(RUN)
        subprocess.run(
            [nvim, "--headless", "--clean", "-i", "NONE", "-S", str(script)],
            env={"SPELL_INDENT": str(INDENT), "SPELL_CASES": str(cases),
                 "SPELL_OUT": str(out), "HOME": tmp},
            check=True, timeout=60,
        )
        widths = [int(w) for w in out.read_text().split()]
    assert len(widths) == len(CASES), widths
    failed = 0
    for (line, want), got in zip(CASES, widths):
        if got != want:
            failed += 1
            print(f"NG: {line}  期待 {want} / 実際 {got}")
    print(f"{len(CASES) - failed} passed, {failed} failed")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
