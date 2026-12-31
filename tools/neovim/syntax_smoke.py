#!/usr/bin/env python3
"""syntax/spell.vim の文字列ハイライトをヘッドレス NeoVim で確認する。

各行の `S` の列だけが spellString / spellEscape になることを照合する。
nvim が無い環境では何もせず成功する。
"""
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

SYNTAX = Path(__file__).resolve().parent / "syntax" / "spell.vim"

# (ソース行, 文字列色になる列を S にしたマスク)
CASES = [
    ('a = "c" + x', '    SSS    '),
    ("a = 'c' + x", '    SSS    '),
    ("a = '' + x", '    SS    '),
    (r"a = '\'' + x", '    SSSS    '),
    (r'a = "\"" + x', '    SSSS    '),
    (r"a = '\\' + x", '    SSSS    '),
    (r'a = "\\" + x', '    SSSS    '),
    (r"a = '\x41\n' + x", '    SSSSSSSS    '),
    ("""a = '"' + x""", '    SSS    '),
    ('''a = "'" + x''', '    SSS    '),
    ("a = '# /* */' + x", '    SSSSSSSSS    '),
    ("a = 1  # don't", '              '),
    # `#[` は属性で、コメントではない
    ('#[doc("a]b")] x', '      SSSSS    '),
    ("/* it's */ a = 1", '                '),
    ('a = f"v={v}" + x', '    SSSSSSSS    '),
    ("a = f'v={v}' + x", '    SSSSSSSS    '),
    (r"a = f'\{\'}' + x", '    SSSSSSSS    '),
    ("a = f'{d['k']}' + x", '    SSSSSSSSSSS    '),
    ('a = f"{d["k"]}" + x', '    SSSSSSSSSSS    '),
    ("a = f'{f'{v}'}' + x", '    SSSSSSSSSSS    '),
    ("a = f'{'}'}' + x", '    SSSSSSSS    '),
    ("if c == 'a': print('b')", '        SSS        SSS '),
    # 閉じていない引用符は後続の行へ色を漏らさない
    ("a = 'oops", '         '),
    ("b = 1", '     '),
]

DUMP = """
set nomore
syntax on
execute 'source' fnameescape($SPELL_SYNTAX)
let out = []
for l in range(1, line('$'))
  let mask = ''
  for c in range(1, col([l, '$']) - 1)
    let name = synIDattr(synID(l, c, 1), 'name')
    let mask .= name ==# 'spellString' || name ==# 'spellEscape' ? 'S' : ' '
  endfor
  call add(out, mask)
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
        src, script, out = (Path(tmp) / n for n in ("case.txt", "dump.vim", "out.txt"))
        src.write_text("".join(line + "\n" for line, _ in CASES))
        script.write_text(DUMP)
        subprocess.run(
            [nvim, "--headless", "--clean", "-i", "NONE", str(src), "-S", str(script)],
            env={"SPELL_SYNTAX": str(SYNTAX), "SPELL_OUT": str(out), "HOME": tmp},
            check=True, timeout=60,
        )
        masks = out.read_text().split("\n")[:-1]
    assert len(masks) == len(CASES), masks
    failed = 0
    for (line, want), got in zip(CASES, masks):
        if got != want:
            failed += 1
            print(f"NG: {line}\n    期待 |{want}|\n    実際 |{got}|")
    print(f"{len(CASES) - failed} passed, {failed} failed")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
