#!/usr/bin/env python3
"""tools/gen_lib_docs.py のコールアウトと細則ブロックの検査。"""

import sys
from pathlib import Path

sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "tools"))

import gen_lib_docs as gen  # noqa: E402

for kind in ("tip", "warn", "danger"):
    assert gen.render_block((kind, "本文")) == f'<p class="{kind}">本文</p>'

example = {"title": "t", "code": "print(1)", "stdout": "1\n"}
methods = ("methods", [("f()", "説明", "f")])
fine = ("fine", "細則: 端の条件", [("p", "中身"), methods, ("example", example)])
rendered = gen.render_block(fine)
assert rendered.startswith('<details class="detail-box">\n<summary>細則: 端の条件</summary>\n<p>中身</p>\n')
assert rendered.endswith("</figure>\n</details>")
assert '<table class="methods">' in rendered and '<tr id="m-f">' in rendered

# 細則の中の例も実行検証の対象になる
assert list(gen.iter_examples({"sections": [fine]})) == [example]

# 細則の中の誤りも生成前に検出する
page = {"slug": "x", "group": gen.GROUPS[0], "name": "x", "kind": "k", "summary": "s",
        "sections": [methods, ("fine", "細則", [methods, ("nope",)])]}
gen.PAGES = [page]
errors = "\n".join(gen.validate_data())
assert "メソッドアンカーが重複しています: f" in errors, errors
assert "未知のブロック種別: 'nope'" in errors, errors
print("OK")
