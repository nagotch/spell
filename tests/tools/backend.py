"""テストランナーが選んだバックエンド。

`tests/run.py --backend llvm` は script に SPELL_TEST_BACKEND=llvm を渡すので、spell を
直接呼ぶツールはここの値で呼び分ける（指定が無ければ既定のアセンブリ版）。
"""
import os
import re

LLVM = os.environ.get("SPELL_TEST_BACKEND") == "llvm"
# spell に足す引数
FLAGS = ["--backend=llvm"] if LLVM else []
# -S の出力の拡張子
EXT = ".ll" if LLVM else ".s"


def link_command(stem):
    """`spell -S -o <stem>` の出力を実行ファイル <stem> にするコマンド。"""
    if LLVM:
        return ["clang", "-O2", "-Wno-override-module", "-o", stem, stem + EXT, "-lm"]
    return ["cc", "-o", stem, stem + EXT]


def bounds_checks(text, rest=False):
    """-S の出力の main に残った添え字検査の数。rest ならアセンブリ版は main より後の
    利用者コードも数える（LLVM 版は main の本体だけを数える）。"""
    if LLVM:
        main = text.split("\ndefine i32 @main(", 1)[1].split("\n}\n", 1)[0]
        return len(re.findall(r"^\s+call void @spell_index_error\(\)$", main, re.M))
    main = text.split("\nmain:\n", 1)[1]
    end = r"\n__rt_" if rest else r"\n(?=[_a-zA-Z][\w.$]*:)"
    main = re.split(end, main, maxsplit=1)[0]
    return len(re.findall(r"^\s+j\w+ __rt_spell_index_error$", main, re.M))


def without_comments(text):
    """生成物の比較用。LLVM IR の先頭には元ソースがコメントで入る。"""
    if not LLVM:
        return text
    return "\n".join(line for line in text.splitlines() if not line.startswith(";"))
