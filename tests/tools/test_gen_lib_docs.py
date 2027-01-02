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

# 4つ目の要素は行の中の細則になる。割り算の式は分けず、並べた署名は分ける
rows = [("a / b", "要約", "div", "続き"), ("min() -> T / max() -> T", "説明", "min")]
table = gen.method_table(rows)
assert '要約<details class="row-detail"><summary></summary>続き</details>' in table, table
assert "<code>a / b</code></td>" in table, table
assert "<code>min() -&gt; T</code><br><code>max() -&gt; T</code>" in table, table

# 分類は表示だけを分け、名前の一覧から各行へ飛べる。後ろのブロックも検証の対象になる
grouped = ("methods", rows, [("集約", ["min"], [("example", example)]), ("演算", [("div", "割り算")])])
rendered = gen.render_block(grouped)
assert '<a href="#m-div"><code>割り算</code></a>' in rendered, rendered
assert '<a href="#m-min"><code>min</code></a>' in rendered, rendered
assert rendered.index('<h3 id="g-集約">') < rendered.index('<tr id="m-min">') < rendered.index('<tr id="m-div">')
assert list(gen.iter_examples({"sections": [grouped]})) == [example]

# 分類の漏れ・重複・存在しない名前は生成前に検出する
page["sections"] = [("methods", rows, [("g", ["div", "div", "ghost"])])]
errors = "\n".join(gen.validate_data())
for message in ("同じメソッドが2回あります: div", "表に無いメソッドがあります: ghost",
                "どの分類にも入っていないメソッドがあります: min"):
    assert message in errors, errors
print("OK")
