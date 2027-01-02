# spell ライブラリリファレンスの情報源。
#
# このファイルが唯一の正本で、tools/gen_lib_docs.py がここから
# docs/lib/ の個別ページ・目次・検索インデックスを生成する。
# docs/lib/*.html は生成物なので直接編集しない（編集すると
# `gen_lib_docs.py --check` と tests の docs-lib-generated が落ちる）。
# 内容の正しさは src/std/*.sp（src/prelude.sp はそれらを import するだけ）と
# src/typecheck/typecheck.c の実装に従う。
#
# ページの形:
#   slug      URL のファイル名（docs/lib/<slug>.html）
#   name      表示名（素テキスト。HTML 側でエスケープされる）
#   kind      クラス / 関数 / 組み込み
#   group     目次・サイドバーのグループ名（GROUPS のいずれか）
#   summary   一行の概要（素テキスト）
#   keywords  検索用の追加キーワード
#   signature シグネチャ（素テキスト。任意）
#   intro     導入の段落（HTML 断片のリスト）
#   sections  ブロックのリスト:
#     ("h2", 見出し) / ("h3", 見出し)
#     ("p", HTML) / ("note", HTML) / ("ul", [HTML, ...])
#     ("table", [見出し...], [[セルHTML...], ...])
#     ("methods", [(シグネチャ, 説明HTML), ...] または
#                 [(シグネチャ, 説明HTML, メソッド名), ...] または
#                 [(シグネチャ, 要約HTML, メソッド名, 細則HTML), ...], 任意で分類)
#       メソッド名を付けた行には id="m-<名前>" が付き、検索対象になる
#       4つ目の細則は行の中に折りたたむ。LSP のホバーには「。」でつないで出る
#       分類 [(見出し, [メソッド名 または (メソッド名, 一覧の表示名), ...],
#       任意で表の後ろのブロック), ...] を付けると、名前の一覧と分類ごとの表になる。
#       全行をちょうど1回ずつ入れる。行の順（LSP の表の順）は変えなくてよい
#     ("example", {"title", "code", "stdout", 任意で "stdin" / "argv" /
#                  "stderr" / "exit"})
#       例は生成時に全てコンパイル・実行され、出力が一致しなければ
#       生成が止まる。表記はコロン形・末尾セミコロンなし。
#   sugar     [("ラベル", "../sugar.html#アンカー"), ...]
#   related   [slug, ...]

GROUPS = [
    "基本の型",
    "コレクション",
    "座標と範囲",
    "数学と探索",
    "組み込み",
    "入力",
    "出力",
    "引数とファイル",
    "文字",
    "初期値ファクトリ",
]

# ライブラリ目次の「目的から引く」。(したいこと, [(表示名, docs/lib/ からのリンク), ...])
PURPOSES = [
    ("入力を読む", [("read_int", "read_int.html"), ("read_ints", "read_ints.html"),
                    ("read_ints2", "read_ints2.html"), ("read_token", "read_token.html"),
                    ("read_line", "read_line.html"), ("read_str", "read_str.html")]),
    ("出力する", [("print", "print.html"), ("yn", "print_yn.html"), ("eprint", "eprint.html"),
                  ("exit", "exit.html")]),
    ("並べ替える", [("sort / sorted_by", "array.html#g-並べ替え")]),
    ("合計・最大・個数を出す", [("sum / min / count", "array.html#g-集約"),
                                ("min", "min.html"), ("max", "max.html")]),
    ("変換して絞り込む", [("map / filter", "array.html#g-変換"),
                          ("find_if / any", "array.html#g-検索と判定")]),
    ("文字列を扱う", [("str", "str.html"), ("chr", "chr.html")]),
    ("数える・対応づける", [("Dict", "dict.html"), ("Set", "set.html")]),
    ("順序を保って引く", [("OrderedSet", "orderedset.html"), ("OrderedMap", "orderedmap.html")]),
    ("先頭・最小から取り出す", [("Deque", "deque.html"), ("Heap", "heap.html")]),
    ("区間の和・最小を求める", [("sum(l..r)", "array.html#m-sum_range"), ("SegTree", "segtree.html"),
                                ("LazySegTree", "lazysegtree.html"), ("SegTreeBeats", "segtreebeats.html")]),
    ("連結成分をまとめる", [("DSU", "dsu.html")]),
    ("二分探索する", [("first_true", "first_true.html")]),
    ("座標を圧縮する", [("compress", "array.html#m-compress"), ("Compress", "compress.html")]),
    ("グリッドと座標", [("Pos2", "pos2.html"), ("Pos3", "pos3.html"), ("DIR4", "dir4.html"),
                        ("transpose", "array.html#m-transpose")]),
    ("余りをとる・分数で計算する", [("mint99", "mint99.html"), ("mint17", "mint17.html"),
                                    ("ModInt", "modint.html"), ("frac", "frac.html")]),
    ("整数の計算と bit 操作", [("int", "int.html"), ("gcd", "gcd.html"),
                               ("ceil_div", "ceil_div.html"), ("abs", "abs.html")]),
    ("繰り返しと連番", [("Range", "range.html"), ("iota", "iota.html")]),
    ("順列を全探索する", [("perms", "perms.html"), ("next_perm", "array.html#m-next_perm"),
                        ("prev_perm", "array.html#m-prev_perm")]),
    ("進数を変換する", [("digits / to_base", "int.html#search-進数変換"),
                        ("from_digits", "array.html#m-from_digits"),
                        ("from_base", "str.html#m-from_base")]),
    ("ファイルと引数", [("args", "args.html"), ("read_file", "read_file.html"),
                        ("write_file", "write_file.html")]),
]

PAGES = [

# ---------------------------------------------------------------- str
{
    "slug": "str",
    "name": "str",
    "kind": "クラス",
    "group": "基本の型",
    "summary": "文字列。文字コードの列を包む組み込みクラス",
    "keywords": ["文字列", "テキスト", "string", "文字"],
    "signature": "class str",
    "intro": [
        "文字列リテラル（<code>\"...\"</code> と <code>'...'</code> の両方が使えます）を作ると、"
        "自動でこのクラスの値になります。中身は文字コードの列（<code>[char]</code>）ですが、内部実装で、"
        "利用者が直接触る公開フィールドはありません。<code>s[i] = v</code> で1文字ずつ書き換えられます"
        "（書き戻しのある <code>for</code> も可。スライスへの代入はできません）。"
        "書き込み前に対象が複製されるため、別名やリテラルなどの共有先には影響しません。",
        "エスケープは <code>\\n</code> <code>\\t</code> <code>\\\\</code> <code>\\\"</code> <code>\\'</code> <code>\\0</code> が"
        "あり、<code>\\n</code>・<code>\\t</code>・<code>\\r</code>（復帰）・<code>\\0</code>・<code>\\\\</code> などに対応します（それ以外の文字をエスケープするとその文字自体になります）。",
    ],
    "sections": [
        ("h2", "メソッドと演算"),
        ("methods", [
            ("len", "文字数（バイト数ではなく文字コードの個数）。プロパティなので <code>s.len</code> と書く", "len"),
            ("s[i]", "i 番目の文字だけからなる長さ1の <code>str</code>。添え字は配列と同じ規則"
             "（許可範囲は -長さ..長さ-1 で、<code>s[-1]</code> は最後の文字）。範囲外と空文字列への添え字はエラー", "getitem"),
            ("s[i] = v", "i 番目の文字を <code>v</code> の先頭の文字で置き換える（<code>__setitem__</code>）", "setitem",
             "負の添え字は末尾から数える。"
             "<code>i</code> の範囲外と <code>v</code> が空文字列の場合は実行時エラー（<code>for</code> の書き戻しは空文字列なら何もしない）。"
             "<code>v</code> が <code>str</code> 以外ならコンパイルエラー。"
             "書き込み前に受け手を複製して付け替えるため、変数に代入した別名やリテラルなどの共有先は変わらない"
             "（ただし <code>__setitem__</code> の直接呼び出しは複製を通らない）。"
             "評価順は右辺 → 対象 → 添え字 → 格納"),
            ("s?[i]", "安全添え字。範囲内かどうかを返し、比較の中では範囲外が比較全体を偽にする"
             "（詳しくは <a href=\"array.html#search-安全添え字\">array</a> の安全添え字の節）", "safeindex"),
            ("s[i:j]", "スライス。i 以上 j 未満の部分文字列（新しい <code>str</code>）。"
             "端は省略でき、負の添え字は末尾から数え、範囲外は端に丸める", "slice"),
            ("s + t", "連結した新しい文字列（<code>__add__</code>）", "add"),
            ("s * n", "<code>n</code> 回繰り返した新しい文字列（<code>__mul__</code>）。<code>n</code> が 0 以下なら空文字列。"
             "<code>n * s</code> の順には書けない", "mul"),
            ("s + n / n + s / s - n / s - t", "文字演算。"
             "<code>s</code> と <code>t</code> が長さ1の文字列のとき、<code>s + n</code>・<code>n + s</code> は文字コードに <code>n</code> を足した（下位1バイトに丸めた）長さ1の文字列、<code>s - n</code> は引いた文字列、<code>s - t</code> は文字コードの差（<code>int</code>）", "charop",
             "長さが1でない文字列には、リテラルでも実行時エラー「エラー: 文字演算には長さ1の文字列が必要です」。"
             "文字列と整数の自動変換ではない"),
            ("s == t / s != t", "中身の比較（<code>__eq__</code> / <code>__ne__</code>）", "eq"),
            ("s < t / s <= t / s > t / s >= t", "辞書順（文字コードの列としての大小）。共通部分が等しければ短い方が小さい"
             "（<code>__lt__</code> / <code>__le__</code> / <code>__gt__</code> / <code>__ge__</code>）", "lt"),
            ("starts_with(t: str) -> bool", "<code>t</code> で始まるかどうか", "starts_with"),
            ("ends_with(t: str) -> bool", "<code>t</code> で終わるかどうか", "ends_with"),
            ("find(t: str) -> int", "<code>t</code> が最初に現れる位置。無ければ <code>-1</code>。空の <code>t</code> は 0", "find"),
            ("contains(t: str) -> bool", "<code>t</code> を含むかどうか", "contains"),
            ("__contains__(t: str) -> bool", "<code>t</code> を部分文字列として含むかどうか"
             "（演算子 <code>t in s</code> の実体。<code>contains</code> と同じ）", "in"),
            ("split(sep: str) -> [str]", "<code>sep</code> で分割した配列。区切りが連続・端にある場合は"
             "空文字列が含まれる。<code>sep</code> が空文字列の場合は分割せず、自分だけからなる配列を返す", "split"),
            ("join(a: [str]) -> str", "自分の文字列を区切りにして <code>[str]</code> の要素をつないだ文字列。"
             "<code>sep.join(a)</code> の形で使う", "join"),
            ("to_int() -> int", "atoi 式の変換。先頭の空白（スペース・タブ・改行など）と符号を読み、"
             "数字が続く間だけ読む。数字以外で止まり、数字が無ければ 0。プロパティ（<code>s.to_int</code> とも書ける）", "to_int"),
            ("from_base(b: int) -> int", "<code>b</code> 進法（2 以上 36 以下）の文字列を整数にする", "from_base",
             "英字は大文字でも小文字でもよく、先頭の <code>-</code> / <code>+</code> を 1 つ受け付ける。"
             "<code>to_int</code> と違い全体を検査し、空文字列（符号だけを含む）、進数外の文字（前後の空白も）、<code>int</code> に収まらない値、範囲外の <code>b</code> は実行時エラー"),
            ("replace(old: str, new: str) -> str", "<code>old</code> の重ならない出現を左から全部 "
             "<code>new</code> に置き換えた新しい文字列。<code>old</code> が空文字列の場合は、"
             "各文字の間と両端に <code>new</code> を挟む（Python と同じ）", "replace"),
            ("count(sub: str) -> int", "<code>sub</code> の重ならない出現回数。空の <code>sub</code> は長さ + 1（Python と同じ）", "count"),
            ("strip() -> str", "前後の空白（スペース・タブ・改行・CR など）を取り除いた新しい文字列。プロパティ（<code>s.strip</code> とも書ける）", "strip"),
            ("upper() -> str", "ASCII の小文字（a-z）だけを大文字に変えた新しい文字列。それ以外の文字はそのまま。プロパティ（<code>s.upper</code> とも書ける）", "upper"),
            ("lower() -> str", "ASCII の大文字（A-Z）だけを小文字に変えた新しい文字列。それ以外の文字はそのまま。プロパティ（<code>s.lower</code> とも書ける）", "lower"),
            ("rev", "逆順にした新しい文字列（プロパティとして <code>s.rev</code> と書く）", "rev"),
        ], [
            ("読み書きと切り出し", ["len", ("getitem", "s[i]"), ("setitem", "s[i] = v"), ("safeindex", "s?[i]"),
                                    ("slice", "s[i:j]")], [
                ("example", {
                    "title": "基本",
                    "code": "s = \"hello\"\n<< s.len\n<< s[0]\n<< s[-1]\n<< s + \" world\"\n<< s == \"hello\"",
                    "stdout": "5\nh\no\nhello world\ntrue\n",
                }),
                ("example", {
                    "title": "添え字による書き換え",
                    "code": "s = \"abba\"\nt = s\ns[0] = \"c\"\n<< s\n<< t",
                    "stdout": "cbba\nabba\n",
                }),
            ]),
            ("連結・比較・文字演算", [("add", "s + t"), ("mul", "s * n"), ("charop", "s - t"),
                                      ("eq", "s == t"), ("lt", "s < t")], [
                ("example", {
                    "title": "繰り返しと文字演算",
                    "code": "<< \"ab\" * 3\n<< \"a\" + 1\n<< 2 + \"a\"\n<< \"d\" - 1\n<< \"d\" - \"a\"\n<< \"ab\" < \"b\"",
                    "stdout": "ababab\nb\nc\nc\n3\ntrue\n",
                }),
            ]),
            ("検索と判定", ["starts_with", "ends_with", "find", "contains", ("in", "t in s"), "count"], [
                ("example", {
                    "title": "検索系のメソッド",
                    "code": "s = \"hello world\"\n<< s.starts_with(\"hello\")\n<< s.ends_with(\"world\")\n<< s.find(\"o\")\n<< s.find(\"zz\")\n<< s.contains(\"lo w\")",
                    "stdout": "true\ntrue\n4\n-1\ntrue\n",
                }),
            ]),
            ("分割と変換", ["split", "join", "to_int", "from_base", "replace", "strip", "upper", "lower", "rev"], [
                ("example", {
                    "title": "split / join / to_int",
                    "code": "<< \"a,b,,c\".split(\",\")\n<< \"-\".join([\"a\", \"b\", \"c\"])\n<< \"  -42abc\".to_int()",
                    "stdout": "a b  c\na-b-c\n-42\n",
                }),
                ("example", {
                    "title": "置換・整形・変換",
                    "code": "<< \"hello world\".replace(\"o\", \"0\")\n<< \"abc\".replace(\"\", \"-\")\n<< \"  hi  \".strip()\n<< \"aXbXc\".count(\"X\")\n<< \"aBc\".upper()\n<< \"AbC\".lower()",
                    "stdout": "hell0 w0rld\n-a-b-c-\nhi\n2\nABC\nabc\n",
                }),
            ]),
        ]),
        ("h2", "条件と反復"),
        ("p", "条件（<code>if</code> / <code>while</code> の条件など）に文字列を書くと、"
              "<code>__bool__</code> により「空でなければ真」で判定されます。"
              "<code>for c in s</code> は1文字ずつの <code>str</code> を返し、ループ変数への代入は"
              "元の文字列へ書き戻されます（代入された文字列の先頭の文字で置き換わり、空文字列なら何もしません）。"),
        ("example", {
            "title": "反復と書き戻し",
            "code": "s = \"abc\"\nfor c in s {\n    c = \"x\"\n}\n<< s",
            "stdout": "xxx\n",
        }),
        ("example", {
            "title": "スライスと反復での書き換え",
            "code": "s = \"hello\"\n<< s[1:3]\n<< s[:2]\nt = \"ABCA\"\nfor c in t:\n    if c != \"A\":\n        c = \".\"\n<< t\n<< \"abc\".rev",
            "stdout": "el\nhe\nA..A\ncba\n",
        }),
        ("p", "<a href=\"array.html#search-zip-並行反復\"><code>zip</code> の並行反復</a>では文字列と配列を混ぜられます。"
              "文字列のループ変数に空でない文字列を代入すると、その先頭の文字を書き戻します。"),
        ("h2", "StrIter — 文字列の反復子"),
        ("p", "<code>s.__iter__()</code> が返す反復子です。直接作るものではありません。"
              "<code>__next__()</code> は1文字の <code>str</code> を返し、"
              "<code>__set_current__(v)</code> が、現在位置の文字を <code>v</code> の先頭の文字で置き換えます"
              "（これが <code>for</code> のループ変数への代入の書き戻しの実体です）。"),
        ("h2", "注意"),
        ("ul", [
            "文字列に <code>__hash__</code> があるため <a href=\"dict.html\">Dict</a> のキーにできます",
            "<code>__str__</code> は自分自身を返します",
            "長さは文字コードの個数です。マルチバイト文字もコード列として数えるため、"
            "見た目の文字数とは一致しないことがあります",
        ]),
    ],
    "sugar": [
        ("スライス x[i:j]（糖衣集 §04）", "../sugar.html#sugar-slice"),
        ("安全添え字 a?[i][j]（糖衣集 §04）", "../sugar.html#sugar-safe-index"),
        ("プロパティの括弧省略（糖衣集 §05）", "../sugar.html#sugar-noparen"),
    ],
    "related": ["chr", "array", "read_token", "read_line"],
},

# ---------------------------------------------------------------- int
{
    "slug": "int",
    "name": "int",
    "kind": "クラス",
    "group": "基本の型",
    "summary": "64ビット符号つき整数",
    "keywords": ["整数", "数値", "integer", "計算", "INT_MAX", "INT_MIN"],
    "signature": "class int",
    "intro": [
        "整数は64ビット符号つきで、コンパイラが直接扱う生の値です（箱詰めされません）。"
        "大きなリテラルもそのまま書け、最大値 <code>INT_MAX</code>（<code>9223372036854775807</code>）と最小値 <code>INT_MIN</code>（<code>-9223372036854775808</code>）が組み込みリテラルとして使えます（再代入不可・定数畳み込み可）。"
        "オーバーフローとゼロ除算は、手元での実行（debug）では位置つきのエラーで停止し、submit モードでは未定義です。"
        "2の補数で巻き戻したいときは <code>+%</code> / <code>-%</code> / <code>*%</code> を使います。"
        "2 進・16 進のリテラル（<code>0b1011</code>、<code>0xff</code>、<code>0xffff_ffff</code>）も書けます（最大は <code>0x7fffffffffffffff</code>）。",
    ],
    "sections": [
        ("h2", "演算"),
        ("methods", [
            ("a + b / a - b / a * b", "加減乗（<code>__add__</code> / <code>__sub__</code> / <code>__mul__</code>）"),
            ("a / b", "床除算（Python 式）。<code>-7 / 2</code> は <code>-4</code>（<code>__div__</code>）", "div"),
            ("a % b", "床除算に合わせた剰余。<code>-7 % 2</code> は <code>1</code>（<code>__mod__</code>）", "mod"),
            ("a == b ほか", "比較（<code>__eq__</code> / <code>__ne__</code> / <code>__lt__</code> / <code>__le__</code>）。"
             "<code>bool</code> との比較もできます。<code>&gt;</code> <code>&gt;=</code> は左右を入れ替えて解決される", "eq"),
            ("__hash__()", "恒等（値そのもの）。<code>Dict</code> のキーに使える", "hash"),
            ("__str__()", "10進表記。負数もそのまま変換できる", "str"),
        ]),
        ("h2", "bit 演算（bit 全探索の道具）"),
        ("p", "整数を 64 ビットの 2 の補数表現のビット列として扱う道具です（負の数も同じ表現で数える）。"
              "<code>popcount</code> と <code>ctz</code> は命令（<code>popcnt</code> / <code>bsf</code>）で実行され、"
              "計算の途中でオーバーフローの検査に掛かることはありません（<code>INT_MIN</code> も扱えます）。"),
        ("methods", [
            ("popcount", "立っている bit の数。プロパティ（<code>x.popcount</code> とも <code>x.popcount()</code> とも書ける）。"
             "<code>0</code> なら 0、<code>-1</code> なら 64。命令 <code>popcnt</code>", "popcount"),
            ("bit(i: int) -> bool", "下から <code>i</code> 番目（0 始まり）の bit が立っているか", "bit",
             "<code>(x &gt;&gt; i &amp; 1) == 1</code> と同じ（シフトの規則に従い、<code>i</code> が負なら実行時エラー（提出モードでは未定義）、64 以上なら符号の bit。"
             "呼び出しにはならず、その式に展開される）"),
            ("ctz", "最下位の立っている bit の位置（0 始まり）。<b>0 のときは 64</b>。プロパティ。"
             "命令 <code>bsf</code>（0 の場合分けは <code>cmovz</code>）", "ctz"),
            ("bools(n: int) -> [bool]", "下位 <code>n</code> 個の bit を 0 番目から並べた長さ <code>n</code> の <code>[bool]</code>。"
             "配列を作る。<code>n</code> が 0 以下なら空配列", "bools"),
            ("bits", "立っている bit の位置を昇順に並べた <code>[int]</code>（プロパティ）。"
             "<code>for i in mask.bits:</code> と書くと配列を作らず、立っている bit だけを回る（下記）", "bits"),
            ("submasks", "<code>x</code> の部分集合（サブマスク）を昇順に並べた <code>[int]</code>（プロパティ）。<b>0 と <code>x</code> 自身を含む</b>。"
             "<code>for sub in mask.submasks:</code> と書くと配列を作らずに回る（下記）", "submasks"),
        ]),
        ("h3", "for i in mask.bits / for sub in mask.submasks"),
        ("p", "<code>for</code> の反復対象を <code>整数.bits</code> / <code>整数.submasks</code> と書くと、配列を作らず、"
              "隠しの変数だけを使うループに展開されます（<code>.enum</code> や範囲と同じ高速経路）。"
              "<code>for i in mask.bits</code> は <code>m = mask; while m != 0 { i = ctz(m); m &amp;= m - 1; 本体 }</code> と同じで、"
              "1 周あたり <code>bsf</code> と数命令です。<code>for sub in mask.submasks</code> は昇順に <code>0</code> から <code>mask</code> 自身まで"
              "（<code>s = (s - mask) &amp; mask</code> で次へ進む）。どちらも反復対象は最初に 1 回だけ評価され、本体でレシーバの変数を書き換えても反復は変わりません。"
              "ループ変数への代入はできません（範囲と同じ）。<code>for</code> の外（代入・引数・内包表記・<code>.rev</code> など）で使うと上の <code>[int]</code> になります。"),
        ("example", {
            "title": "bit 全探索（popcount・ctz・bit）",
            "code": "m = 0b10110\n<< m.popcount\n<< m.ctz\n<< 0.ctz\n<< m.bit(2)\n<< m.bit(0)\n<< m.bools(6)\n<< m.bits\n<< m.submasks",
            "stdout": "3\n1\n64\ntrue\nfalse\nfalse true true false true false\n1 2 4\n0 2 4 6 16 18 20 22\n",
        }),
        ("example", {
            "title": "全部分集合の和（bits）と、サブマスクの列挙（submasks）",
            "code": "a = [3, 1, 4, 1]\nn = 4\nbest = 0\nfor mask in 1 << n:\n    s = 0\n    for i in mask.bits:\n        s += a[i]\n    best = max(best, s if s % 2 == 0 else 0)\n<< best\nfor sub in 0b1011.submasks:\n    print(sub, end=\" \")\nprint(\"\")",
            "stdout": "8\n0 1 2 3 8 9 10 11 \n",
        }),
        ("h2", "進数変換"),
        ("methods", [
            ("digits(b: int) -> [int]", "非負の整数を <code>b</code> 進法（<code>b &gt;= 2</code>）の桁の配列にする", "digits",
             "<b>上位の桁が先頭</b>で、<code>0.digits(b)</code> は <code>[0]</code>。"
             "<code>b &lt; 2</code> と負の整数は実行時エラー"),
            ("digits(b: int, len: int) -> [int]", "長さが <code>len</code> になるまで先頭を 0 で埋める。<code>len</code> は最小の長さで、"
             "桁数が <code>len</code> より多いときは切り捨てずに全桁を返す（<code>len</code> が 0 以下なら <code>digits(b)</code> と同じ）", "digits_len"),
            ("to_base(b: int) -> str", "<code>b</code> 進法（2 以上 36 以下）の文字列にする", "to_base",
             "10 以上の桁は小文字の <code>a</code>-<code>z</code>、負の数は先頭に <code>-</code>、0 は <code>\"0\"</code>。"
             "範囲外の <code>b</code> は実行時エラー。"
             "負の数のリテラルは <code>(-255).to_base(16)</code> のように括弧で囲む"),
        ], [
            ("桁の配列", ["digits", ("digits_len", "digits(b, len)")]),
            ("文字列", ["to_base"]),
        ]),
        ("p", "逆向きは <a href=\"array.html#m-from_digits\">[int].from_digits(b)</a> と "
              "<a href=\"str.html#m-from_base\">str.from_base(b)</a> です。"),
        ("example", {
            "title": "進数変換",
            "code": "<< 13.digits(2)\n<< 5.digits(2, 4)\n<< 5.digits(2, 2)\n<< 0.digits(16)\n<< 255.to_base(16)\n<< (-5).to_base(2)\n<< 13.digits(2).from_digits(2)",
            "stdout": "1 1 0 1\n0 1 0 1\n1 0 1\n0\nff\n-101\n13\n",
        }),
        ("h2", "反復"),
        ("p", "<code>for i in n</code> のように整数を反復対象にすると、<code>__iter__</code> が "
              "<code>RangeIter(0, n, 1, 0)</code> を返し、<code>0</code> から <code>n - 1</code> までを返します。"
              "<code>n</code> が 0 以下なら1回も回りません。糖衣の <code>i@n</code> や <code>@n</code> も同じ実体です。"),
        ("example", {
            "title": "除算と剰余は Python 式",
            "code": "<< 7 / 2\n<< -7 / 2\n<< -7 % 2\n<< 2 + 3 * 4",
            "stdout": "3\n-4\n1\n14\n",
        }),
        ("example", {
            "title": "大きなリテラルと INT_MAX / INT_MIN",
            "code": "<< INT_MAX\n<< INT_MIN\n<< INT_MAX == 9223372036854775807\n<< INT_MIN == -9223372036854775807 - 1",
            "stdout": "9223372036854775807\n-9223372036854775808\ntrue\ntrue\n",
        }),
        ("example", {
            "title": "整数の反復",
            "code": "s = 0\nfor i in 5:\n    s = s + i\n<< s",
            "stdout": "10\n",
        }),
    ],
    "sugar": [
        ("@ 系の繰り返し（糖衣集 §03）", "../sugar.html#sugar-repeat"),
        ("bit 全探索 .bits / .submasks（糖衣集 §03）", "../sugar.html#sugar-bits"),
    ],
    "related": ["bool", "range", "array", "read_int", "chr", "gcd", "ceil_div"],
},

# ---------------------------------------------------------------- bool
{
    "slug": "bool",
    "name": "bool",
    "kind": "クラス",
    "group": "基本の型",
    "summary": "真偽値。true / false と短縮形の T / F",
    "keywords": ["真偽値", "真", "偽", "boolean", "条件"],
    "signature": "class bool",
    "intro": [
        "リテラルは <code>true</code> / <code>false</code> で、短縮形の <code>T</code> / <code>F</code> も同じ意味です"
        "（型注釈の位置の <code>T</code> は型パラメータのままです）。"
        "実体は <code>int</code> と同じ生の値で、真は 1、偽は 0 として扱われます。"
        "比較の結果や、<code>__bool__</code> を持つ値の条件判定の結果がこの型になります。",
    ],
    "sections": [
        ("h2", "メソッド"),
        ("methods", [
            ("__hash__()", "真は 1、偽は 0。<code>Dict</code> のキーに使える", "hash"),
            ("__str__()", "<code>true</code> / <code>false</code>", "str"),
        ]),
        ("h2", "注意"),
        ("ul", [
            "<code>int</code> との比較（<code>1 == true</code> など）はできます",
            "条件にクラス・配列・文字列を書くと、その <code>__bool__</code> で判定されます。"
            "<code>__bool__</code> の無いクラスを条件に使うのはコンパイルエラーです",
        ]),
        ("example", {
            "title": "リテラルと出力",
            "code": "<< true\n<< false\n<< T\n<< F\n<< 1 < 2\nb = 3 == 3\nif b:\n    << \"yes\"",
            "stdout": "true\nfalse\ntrue\nfalse\ntrue\nyes\n",
        }),
    ],
    "related": ["int", "print_yn"],
},

# ---------------------------------------------------------------- array
{
    "slug": "array",
    "name": "array<T>",
    "kind": "クラス",
    "group": "基本の型",
    "summary": "配列。リテラル [1, 2, 3] が作る、要素型 T の列",
    "keywords": ["配列", "リスト", "array", "列"],
    "signature": "class array<T>",
    "intro": [
        "<code>[1, 2, 3]</code>・<code>[fill; n]</code>・<code>[]</code> で作ります。配列は<strong>値</strong>で、"
        "<code>b = a</code> のあとで <code>a</code> を書き換えても <code>b</code> は変わりません。"
        "無印の関数引数は読み取り専用です。",
    ],
    "sections": [
        ("fine", "細則: 生成・コピー・容量", [
            ("ul", [
                "配列リテラル <code>[1, 2, 3]</code>、詰め物つきの生成 <code>[fill; n]</code>、空の <code>[]</code> が作ります。"
                "リテラルは評価のたびに新しい配列が作られます（前に作った配列が上書きされることはありません）",
                "<code>[fill; n]</code> の fill が配列のときは、形（リテラル・変数・呼び出し結果）によらずスロットごとに複製が入るため、"
                "行同士が共有されることはありません",
                "代入・関数の戻り値・リテラルの要素・辞書への格納など、値が束縛されるたびにディープコピーされます"
                "（使いまわし＝エイリアスはありません。通常の参照クラスの要素は実体を共有します）",
                "配列は容量を持ちます。作りたての配列は容量＝要素数です",
            ]),
        ]),
        ("h2", "メソッドと演算"),
        ("methods", [
            ("len", "要素数（プロパティとして <code>a.len</code> と書く）", "len"),
            ("a[i]", "要素の読み書き。添え字の許可範囲は下の「<a href=\"#search-添え字の範囲\">添え字の範囲</a>」参照", "getitem"),
            ("a?[i][j]...", "安全添え字。全段の範囲を検査する読み取り専用の形（下の「<a href=\"#search-安全添え字\">安全添え字</a>」参照）", "safeindex"),
            ("a[i:j]", "スライス。i 以上 j 未満の部分配列（要素をコピーした新しい配列）。"
             "端は省略でき、負の添え字は末尾から数え、範囲外は端に丸める", "slice",
             "j が i 未満なら空。"
             "ステップ <code>a[i:j:k]</code> は無く、代入先にも安全添え字の中にも書けない（コンパイルエラー）"),
            ("append(v) -> int", "末尾に要素を足し、新しい要素数を返す。コンパイラが処理する組み込み操作"
             "（下の「<a href=\"#search-append-と値セマンティクス\">append と値セマンティクス</a>」参照）", "append"),
            ("a + b", "連結した新しい配列（<code>__add__</code>）", "add"),
            ("a += b", "<code>b</code> の要素を <code>a</code> の末尾へ足す。結果は <code>a = a + b</code> と同じで、"
             "ふつうは償却 O(<code>b.len</code>)（下の「<a href=\"#search-配列の-と計算量\">配列の += と計算量</a>」参照）", "iadd"),
            ("a * n", "<code>n</code> 回繰り返した新しい配列（<code>__mul__</code>）。要素が配列なら各繰り返しは独立した複製になる", "mul"),
            ("a == b / a != b", "中身の比較（<code>__eq__</code> / <code>__ne__</code>）", "eq"),
            ("a < b / a <= b / a > b / a >= b", "辞書順の比較（<code>__lt__</code> / <code>__le__</code> / <code>__gt__</code> / <code>__ge__</code>）。"
             "先頭から要素を比べ、共通部分が等しければ短い方が小さい。要素型に <code>__lt__</code> が必要", "lt"),
            ("__hash__() -> int", "要素のハッシュを合成した値。配列は書き換え可能なので、辞書のキーにした後で中身を変えると"
             "そのエントリは引けなくなる", "hash"),
            ("__str__() -> str", "要素を空白区切りで並べた文字列（<code>print</code> などの文字列化に使われる）。"
             "入れ子の配列も平らに並ぶ。ただし <code>print</code> に2次元配列を直接渡したときは1行ずつ出力される", "str"),
            ("pop() -> T", "末尾の要素を取り除いて返す（破壊的）。括弧は省略できない（<code>a.pop</code> はコンパイルエラー）", "pop",
             "<code>rw</code> でない引数（無印引数）の配列には呼べない。"
             "容量は保たれ、<code>a.sum(l..r)</code> のキャッシュも正しく無効化される。"
             "<strong>空の配列では実行時エラー「エラー: 空の配列の pop はできません」</strong>（debug では標準ライブラリ内の位置と呼び出し元の行が付き、submit では位置なしで停止する）"),
            ("sort()", "昇順に並べ替える（インプレース）。<strong>安定ソートではない</strong>"
             "（等しい要素の前後関係は保たれない）。要素型に <code>__lt__</code> が必要", "sort"),
            ("sorted() -> [T]", "並べ替えた新しい配列（元の配列は変わらない）。要素型に <code>__lt__</code> が必要。"
             "プロパティなので括弧を省略して <code>a.sorted</code> とも書ける", "sorted"),
            ("unique() -> [T]", "最初の出現順で重複を除いた新しい配列。元の配列は変わらない。要素型は Dict のキーと同じ条件、平均 O(n)。"
             "プロパティ（<code>a.unique</code> とも書ける）", "unique"),
            ("next_perm() -> bool", "辞書順で次の順列にその場で書き換えて <code>true</code>。"
             "最後の順列（降順）なら昇順に戻して <code>false</code>", "next_perm",
             "重複する要素があっても異なる順列を 1 回ずつ辿り、空と 1 要素は <code>false</code>。"
             "要素型に <code>__lt__</code> が必要。O(n)"),
            ("prev_perm() -> bool", "辞書順で前の順列にその場で書き換えて <code>true</code>。最初の順列（昇順）なら降順に戻して <code>false</code>。O(n)", "prev_perm"),
            ("perms", "昇順に並べた状態から、異なる順列を辞書順にすべて辿る反復対象（プロパティ。<code>for p in a.perms:</code>）。"
             "元の配列は変わらない。詳しくは <a href=\"perms.html\">perms</a>", "perms"),
            ("from_digits(b: int) -> int", "<code>[int]</code> 専用。"
             "<b>上位の桁が先頭</b>の配列を <code>b</code> 進法（<code>b &gt;= 2</code>）の整数にする", "from_digits",
             "空配列は 0。各要素の範囲は調べない（<code>[1, 12].from_digits(10)</code> は 22）。"
             "<code>b &lt; 2</code> は実行時エラー"),
            ("compress() -> [int]", "座標圧縮。各要素を、配列内の異なる値を昇順に並べたときの 0 始まりの順位に置き換えた新しい配列", "compress",
             "元の配列は変わらず、空配列は空。要素型に <code>__lt__</code> と <code>__eq__</code> が必要。"
             "<code>[int]</code> は基数ソートで O(n)（<code>--backend=asm</code> では O(n log n)）、その他は O(n log n)。"
             "Dict は使わない。プロパティ（<code>a.compress</code> とも書ける）。"
             "順位から元の値を引くには <code>a.sorted.unique</code> か <a href=\"compress.html\">Compress</a> を使う"),
            ("cumsum() -> [T]", "先頭から + で累積した新しい配列。空配列は空。要素型に <code>__add__</code> が必要。"
             "プロパティ（<code>a.cumsum</code> とも書ける）", "cumsum"),
            ("scan(f: fn(T, T) -> T) -> [T]", "先頭要素を種に f を左から適用した途中結果の新しい配列。空配列は空", "scan"),
            ("sum() -> T", "全要素を先頭から <code>+</code> で畳み込んだ値。要素型に <code>__add__</code> が必要。"
             "<code>[int]</code>・<code>[inf]</code> の空配列では <code>0</code>（常に定義）。プロパティ（<code>a.sum</code> とも書ける）", "sum"),
            ("sum(f: fn(T) -> U) -> U", "各要素に <code>f</code> を適用した値を先頭から <code>+</code> で足し合わせる。"
             "中間配列は作らない（<code>a.sum(_ * _)</code>、<code>a.sum(_.len)</code>）", "sum_fn",
             "<code>U</code> が <code>int</code>・<code>inf</code> なら空配列は <code>0</code>、それ以外（<code>float</code>・<code>str</code>・<code>mint99</code> など）は <code>sum()</code> と同じく実行時エラー。"
             "<code>int</code> の和は <code>sum()</code> と同じく巻き戻る。"
             "<code>U</code> が <code>bool</code> ならコンパイルエラー（個数は <code>count_if</code>）。"
             "引数が範囲の字面（<code>l..r</code>）か単独のプレースホルダ（<code>_</code> や <code>_2</code>）のときは区間和の範囲と読む"
             "（<code>qs.map(a.sum(_[0].._[1]))</code> の <code>_</code> は外側の <code>map</code> の引数）。"
             "<code>a.filter(p).sum(f)</code> も、<code>p</code> と <code>f</code> が外を書き換えず失敗もしない式なら1つのループにまとめる"),
            ("sum(f: fn(int, T) -> U) -> U", "<code>f(添え字, 要素)</code> の値を足し合わせる（<code>a.sum((i, x) =&gt; i * x)</code>、<code>a.sum(_1 * _2)</code>）。"
             "添え字は 0 始まり", "sum_indexed",
             "空配列・<code>bool</code>・巻き戻りの扱いは <code>sum(f)</code> の 1 引数版と同じ"),
            ("sum(l..r) -> int", "<code>[int]</code> 専用の区間和。半開区間 [l, r) の和を返す。"
             "初回の呼び出しで累積和のキャッシュを作り、以降は O(1)", "sum_range",
             "配列が書き換えられるとキャッシュは自動で無効になり、次回に作り直される。"
             "範囲の扱いはスライスと同じ（負の境界は末尾から数え、範囲外は端に丸め、上限が下限以下なら 0）。"
             "<code>a.sum(l..=r)</code> や Range 値もそのまま渡せる。"
             "<code>[inf]</code> や <code>[str]</code> ではコンパイルエラー。"
             "要素のアドレスを取る（<code>&amp;a[i]</code>）など、キャッシュの無効化を追えない書き換え経路ができた配列では、"
             "以降の区間和は直接計算に切り替わる（値は常に正しく、速度だけが変わる）"),
            ("min() -> T / max() -> T", "最小・最大の要素。要素型に <code>__lt__</code> が必要。"
             "空の配列では実行時エラー（「空の配列の min は取れません」「空の配列の max は取れません」）", "min",
             "debug では標準ライブラリ内の位置と呼び出し元の行が付き、submit では位置なしで停止する。"
             "<code>min_by</code> / <code>max_by</code> も同様。"
             "プロパティ（<code>a.min</code> / <code>a.max</code> とも書ける）"),
            ("any() -> bool / any(pred: fn(T) -> bool) -> bool / any(pred: fn(int, T) -> bool) -> bool", "真とみなせる要素（または <code>pred</code> を満たす要素）が1つ以上あるかを短絡評価で返す。"
             "空配列は <code>false</code>", "any",
             "0引数版は括弧を省略して <code>a.any</code> とも書ける。"
             "<code>pred</code> を 2 引数にすると (添え字, 要素) を受ける"),
            ("all() -> bool / all(pred: fn(T) -> bool) -> bool / all(pred: fn(int, T) -> bool) -> bool", "全要素が真とみなせるか（または <code>pred</code> を満たすか）を短絡評価で返す。"
             "空配列は <code>true</code>", "all",
             "0引数版は括弧を省略して <code>a.all</code> とも書ける。"
             "<code>pred</code> を 2 引数にすると (添え字, 要素) を受ける"),
            ("count(v: T) -> int", "<code>v</code> と等しい要素の個数。等しさは要素型の <code>==</code> で判定する"
             "（<code>__eq__</code> があればそれ、無ければ同一性）", "count"),
            ("__contains__(v: T) -> bool", "<code>v</code> と等しい要素があるかどうか"
             "（演算子 <code>v in a</code> の実体）。等しさは要素型の <code>==</code> で判定する", "in"),
            ("rev", "逆順にした新しい配列（元の配列は変わらない。プロパティとして <code>a.rev</code> と書く）", "rev"),
            ("transpose / rotate_cw / rotate_ccw", "2 次元グリッド（<code>[[T]]</code> と <code>[str]</code>）の転置・時計回り 90 度回転・反時計回り 90 度回転を新しい配列で返す（元は変わらない。"
             "プロパティとして <code>g.rotate_cw</code> と書く）", "transpose",
             "<code>rotate_cw</code> は <code>g.rev.transpose</code>、<code>rotate_ccw</code> は <code>g.transpose.rev</code> と同じ。"
             "空配列は空配列。行の長さがそろっていなければ実行時エラー（「行の長さがそろっていません」。debug では位置つき）。"
             "h×0 のグリッドの転置は <code>[]</code>。O(h·w)"),
            ("sort_by(key: fn(T) -> U)", "キー関数 <code>key</code> の昇順でインプレースに安定ソートする。"
             "<code>key</code> は各要素について先頭から1回だけ評価される。<code>ro</code> の配列には呼べない", "sort_by"),
            ("sorted_by(key: fn(T) -> U) -> [T]", "キー関数 <code>key</code> の昇順で安定ソートした新しい配列", "sorted_by",
             "キー型 <code>U</code> は <code>&lt;</code> が使える型（<code>int</code>・<code>inf</code>・<code>str</code>・配列・タプル・<code>__lt__</code> を持つクラスなど。"
             "<code>bool</code> は不可）。キーの整列は最悪 O(n log n)。"
             "LLVM の <code>int</code> キーは基数ソートで O(n)"),
            ("sort_with(cmp: fn(T, T) -> bool)", "比較関数 <code>cmp(a, b)</code>（<code>a</code> が <code>b</code> より厳密に前なら真。C++ 式）で"
             "インプレースに安定ソートする。<code>ro</code> の配列には呼べない", "sort_with",
             "比較関数は厳密弱順序が前提。呼び出しごとに順序関係が変わる状態付きクロージャなどを渡した場合の並び順は未規定"
             "（添字が範囲外へ出ることはない）"),
            ("sorted_with(cmp: fn(T, T) -> bool) -> [T]", "比較関数 <code>cmp</code> で安定ソートした新しい配列。最悪 O(n log n)", "sorted_with"),
            ("min_by(key: fn(T) -> U) -> T / max_by(key: fn(T) -> U) -> T", "キー関数の値が最小・最大の要素。同点時は先に現れた要素。"
             "<code>key</code> は各要素について1回だけ評価される。空の配列では <code>min()</code> / <code>max()</code> と同じ実行時エラー", "min_by"),
            ("map(f: fn(T) -> U) -> [U] / map(f: fn(int, T) -> U) -> [U]", "各要素へ <code>f</code> を適用した結果を元の順で集めた新しい配列。"
             "<code>f</code> を 2 引数にすると (添え字, 要素) を受ける（<a href=\"#search-添え字を受ける関数\">下記</a>）", "map",
             "要素型は <code>f</code> の戻り型から推論する。<code>void</code> を返す関数は渡せない"),
            ("filter(pred: fn(T) -> bool) -> [T] / filter(pred: fn(int, T) -> bool) -> [T]", "<code>pred</code> を満たす要素だけを元の順で集めた新しい配列。<code>pred</code> を 2 引数にすると (添え字, 要素) を受ける（<a href=\"#search-添え字を受ける関数\">下記</a>）", "filter"),
            ("count_if(pred: fn(T) -> bool) -> int / count_if(pred: fn(int, T) -> bool) -> int", "<code>pred</code> を満たす要素の個数。<code>pred</code> を 2 引数にすると (添え字, 要素) を受ける", "count_if"),
            ("find_if(pred: fn(T) -> bool) -> int", "<code>pred</code> を満たす最初の要素の0始まりの添字（短絡評価）。見つからなければ <code>-1</code>", "find_if"),
        ], [
            ("読み取りと切り出し", ["len", ("getitem", "a[i]"), ("safeindex", "a?[i]"), ("slice", "a[i:j]")], [
                ("example", {
                    "title": "基本と負の添え字",
                    "code": "a = [10, 20, 30]\n<< a.len\n<< a[-1]\n<< a[-3]\na[-1] = 99\n<< a",
                    "stdout": "3\n30\n10\n10 20 99\n",
                }),
                ("example", {
                    "title": "スライス",
                    "code": "a = [10, 20, 30, 40]\n<< a[1:3]\n<< a[-2:]\n<< a[3:2].len",
                    "stdout": "20 30\n30 40\n0\n",
                }),
            ]),
            ("追加と削除", ["append", ("iadd", "a += b"), "pop"], [
                ("warn", "<code>a.pop()</code> は括弧を省略できません。空の配列の <code>pop()</code> は実行時エラーです。"),
                ("example", {
                    "title": "pop と区間和",
                    "code": "a = [1, 2, 3, 4]\nx = a.pop()\n<< x\n<< a\n<< a.sum(1..3)\na[0] = 10\n<< a.sum(0..3)\n<< a.sum(1..=2)",
                    "stdout": "4\n1 2 3\n5\n15\n5\n",
                }),
            ]),
            ("演算子と特殊メソッド", [("add", "a + b"), ("mul", "a * n"), ("eq", "a == b"), ("lt", "a < b"),
                                      ("hash", "__hash__"), ("str", "__str__")], [
                ("p", "条件に配列を書くと「空でなければ真」で判定されます（<code>__bool__</code>）。"
                      "配列には <code>__hash__</code> がありますが、書き換え可能なため、辞書のキーにした後で中身を変えると"
                      "そのエントリは引けなくなります。"),
                ("example", {
                    "title": "連結・繰り返し・逆順",
                    "code": "<< [1, 2] + [3]\n<< [0] * 3\n<< [1, 2, 3].rev",
                    "stdout": "1 2 3\n0 0 0\n3 2 1\n",
                }),
                ("example", {
                    "title": "辞書順の比較",
                    "code": "<< [1, 2] < [1, 3]\n<< [3] > [1, 2]\n<< [1, 2] < [1, 2, 0]\n<< [[2, 1], [1, 5]].sorted()",
                    "stdout": "true\ntrue\ntrue\n1 5\n2 1\n",
                }),
            ]),
            ("集約", ["sum", ("sum_fn", "sum(f)"), ("sum_indexed", "sum((i, x))"), ("sum_range", "sum(l..r)"),
                      ("min", "min / max"), ("min_by", "min_by / max_by"), "count", "count_if",
                      "cumsum", "scan"], [
                ("example", {
                    "title": "sort / sum / min / max / count",
                    "code": "a = [5, 2, 9, 1, 7]\n<< a.sum()\n<< a.min()\n<< a.max()\n<< a.count(2)\na.sort()\n<< a\nb = [3, 1, 2]\n<< b.sorted()\n<< b",
                    "stdout": "24\n1\n9\n1\n1 2 5 7 9\n1 2 3\n3 1 2\n",
                }),
                ("example", {
                    "title": "関数を渡す sum",
                    "code": (
                        "a = [1, 2, 3, 4]\n"
                        "<< a.sum(_ * _)\n"
                        "<< a.filter(_ % 2 == 0).sum(x => x * 10)\n"
                        "<< [\"ab\", \"cde\"].sum(_.len)\n"
                        "def half(x: int) -> float:\n"
                        "    return x / 2.0\n"
                        "<< a.sum(half)\n"
                        "e: [int] = []\n"
                        "<< e.sum(_ * _)"
                    ),
                    "stdout": "30\n60\n5\n5\n0\n",
                }),
            ]),
            ("検索と判定", [("in", "v in a"), "find_if", "any", "all"], [
                ("example", {
                    "title": "any / all（メソッドチェーン・空配列）",
                    "code": (
                        "a = [0, 2, 0]\n"
                        "print(a.any(), a.all())\n"
                        "print([true, false].any(), [true, true].all())\n"
                        "print([\"\", \"hi\"].any(), [\"a\", \"\"].all())\n"
                        "e: [int] = []\n"
                        "print(e.any(), e.all())\n"
                        "print([].any(), [].all())\n"
                        "print(a.any, a.all)\n"
                        "print(a.map(_ + 1).all())\n"
                        "print([1, 2, 5].any(_ > 3), [1, 2, 5].all(_ > 0))"
                    ),
                    "stdout": "true false\ntrue true\ntrue false\nfalse true\nfalse true\ntrue false\ntrue\ntrue true\n",
                }),
            ]),
            ("並べ替え", ["sort", "sorted", "sort_by", "sorted_by", "sort_with", "sorted_with", "rev",
                        "next_perm", "prev_perm"], [
                ("warn", "<code>sort()</code> は安定ソートではありません。"
                         "<code>sort_by</code> / <code>sorted_by</code> / <code>sort_with</code> / <code>sorted_with</code> は安定ソートです。"),
                 ("p", "キーや比較の関数にはプレースホルダ（<code>_.len</code>、<code>_1 &gt; _2</code>）、"
                       "<code>=&gt;</code> ラムダ、名前付き関数を渡せます。<code>min_by</code>・<code>find_if</code>・<code>map</code> なども同じです。"),
                ("example", {
                    "title": "関数を受け取るメソッド",
                    "code": (
                        "w = [\"banana\", \"fig\", \"apple\", \"kiwi\"]\n"
                        "<< w.sorted_by(s => (s.len, s))\n"
                        "<< w.min_by(_.len)\n"
                        "<< w.max_by(_.len)\n"
                        "a = [3, 1, 4, 1, 5]\n"
                        "<< a.sorted_with(_1 > _2)\n"
                        "<< a.filter(_ % 2 == 1).map(_ * 10)\n"
                        "<< a.count_if(_ > 2)\n"
                        "<< a.find_if(_ > 3)\n"
                        "<< a.find_if(_ > 10)"
                    ),
                    "stdout": "fig kiwi apple banana\nfig\nbanana\n5 4 3 1 1\n30 10 10 50\n3\n2\n-1\n",
                }),
            ]),
            ("変換", ["map", "filter", "unique", "compress", ("transpose", "transpose / rotate"),
                     "perms", "from_digits"], [
                ("example", {
                    "title": "unique と座標圧縮",
                    "code": "a = [30, 10, 30, 20]\n<< a.unique\n<< a.compress\n<< a.sorted.unique\n<< a",
                    "stdout": "30 10 20\n2 0 2 1\n10 20 30\n30 10 30 20\n",
                }),
                ("example", {
                    "title": "転置と回転",
                    "code": "g = [[1, 2, 3], [4, 5, 6]]\n<< g.transpose\n<< g.rotate_cw\n<< g.rotate_ccw\ns = [\"ab#\", \"...\"]\nfor r in s.rotate_cw:\n    << r",
                    "stdout": "1 4\n2 5\n3 6\n4 1\n5 2\n6 3\n3 6\n2 5\n1 4\n.a\n.b\n.#\n",
                }),
            ]),
        ]),
        ("h2", "添え字を受ける関数"),
        ("p", "<code>map</code>・<code>filter</code>・<code>count_if</code>・<code>any</code>・<code>all</code>・<code>sum</code> には、"
              "<code>(添え字, 要素)</code> を受ける 2 引数の関数も渡せます。添え字は 0 始まりの <code>int</code> です。"),
        ("warn", "<code>_</code> や <code>_1</code> だけの式は 1 引数なので <code>_1</code> は要素を指します"
                 "（添え字だけを使うなら <code>(i, x) =&gt; i</code> と書きます）。"),
        ("example", {
            "title": "添え字を受ける関数",
            "code": (
                "a = [5, 2, 8, 1, 9]\n"
                "<< a.filter((i, x) => i % 2 == 0)\n"
                "<< a.map(_1 * _2)\n"
                "<< a.count_if((i, x) => x > i)\n"
                "<< a.sum((i, x) => i * x)\n"
                "<< a.filter(_ > 2).map((i, x) => i * 100 + x)"
            ),
            "stdout": "5 8 9\n0 2 16 3 36\n4\n57\n5 108 209\n",
        }),
        ("fine", "細則: 渡せる関数の形と添え字の数え方", [
            ("ul", [
                "要素だけを受ける関数のほかに渡せる形です。2 引数のラムダ <code>(i, x) =&gt; ...</code>、複数文の <code>(i, x) =&gt;:</code>、"
                "関数名や関数型の値が使え、引数の型は推論されます",
                "プレースホルダは番号の最大が引数の個数になり、<code>_1</code> が添え字、<code>_2</code> が要素です",
                "<code>filter</code> の後ろの <code>map</code> などが受ける添え字は、絞り込んだ後の配列での位置です",
                "同じ名前に 1 引数と 2 引数の定義があり、1 引数版が要素を受けられるなら、1 引数版を使います",
            ]),
        ]),
        ("h2", "添え字の範囲"),
        ("p", "<code>a[i]</code> で使える添え字は、長さ <code>n</code> に対して <code>-n</code> から <code>n - 1</code> までです。"
              "<code>a[-1]</code> は最後の要素で、読み書きのどちらでも同じです。"),
        ("warn", "範囲外の添え字はエラーです。何周も回す繰り返しが要る場合は <code>a[i % a.len]</code> と明示的に書き、"
                 "範囲外を値として判定したい場合は<a href=\"#search-安全添え字\">安全添え字</a>を使ってください。"),
        ("fine", "細則: 判定の時点・入れ子・str", [
            ("ul", [
                "負の添え字は末尾から数えます（<code>a[-n]</code> は先頭の要素）",
                "範囲外は、添え字と長さがともに定数ならコンパイル時、それ以外は実行時のエラーです",
                "長さ 0 の配列では全ての添え字が範囲外です",
                "入れ子の配列では段ごとに判定され、座標添え字 <code>a[p]</code> も成分ごとに判定されます",
                "<code>str</code> の添え字も同じ規則です",
            ]),
        ]),
        ("h2", "安全添え字"),
        ("p", "<code>a?[i][j]...</code> は範囲チェックつきの読み取りです。単独で書くと「連鎖の全段とも範囲内か」を表す "
              "<code>bool</code> になります。"),
        ("warn", "比較の直接の被演算子として書くと、どこかの段で範囲外なら比較全体が <code>false</code> になります"
                 "（<code>!=</code> でも <code>false</code>）。"),
        ("example", {
            "title": "安全添え字",
            "code": "a = [10, 20, 30]\n<< a?[1]\n<< a?[3]\n<< a?[1] == 20\n<< a?[5] != 20",
            "stdout": "true\nfalse\ntrue\nfalse\n",
        }),
        ("fine", "細則: 書き方・評価の順序・使えない場所", [
            ("ul", [
                "対象の直後に <code>?</code> を1回だけ置き、後ろに通常の添え字の連鎖を続けます",
                "対象と各添え字はちょうど1回だけ評価され、範囲チェックは浅い段から順に短絡します",
                "対象にできるのは配列と <code>str</code> だけです。<code>Dict</code> や <code>__getitem__</code> を持つクラスには使えません",
                "対象の型が不明ならコンパイルエラーになります。型注釈で型を明示してください",
                "<code>Pos2</code> / <code>Pos3</code> の添え字では、通常の座標添え字と同じ展開の各段を検査します",
                "<code>str</code> の配列では文字列も1段と数え、文字列の長さも検査します。文字列の段の要素は通常の <code>s[i]</code> と同じです",
                "代入先には使えず、連鎖比較の中でも使えません（どちらもコンパイルエラー）",
            ]),
        ]),
        ("h2", "append と値セマンティクス"),
        ("p", "配列は値なので、<code>a.append(v)</code> の効果は <code>a</code> のスロットそのものにだけ及びます。"
              "他の変数が同じ配列を持っていることはなく、引数として渡した先での append も呼び出し元には伝わりません。"),
        ("example", {
            "title": "append と値セマンティクス",
            "code": "a = [1, 2, 3]\nr = a.append(4)\n<< a\n<< r\nb = a\na.append(5)\n<< a.len\n<< b.len\ne: [int] = []\nfor i in 20:\n    e.append(i)\n<< e.len",
            "stdout": "1 2 3 4\n4\n5\n4\n20\n",
        }),
        ("fine", "細則: 組み込み操作・対象にできる場所・容量", [
            ("ul", [
                "<code>append</code> は prelude のメソッドではなく、コンパイラが処理する組み込み操作です"
                "（メソッドでは呼び出し元の変数を付け替えられないため）",
                "対象にできるのは、変数・フィールド・配列の要素など、スロットを持つ場所だけです"
                "（<code>(a + b).append(x)</code> のような一時値への append はエラー）",
                "内部では容量を持ち、容量を超える append では新しいブロックへ移して対象だけが付け替わります",
                "サイズを計算できないかメモリを確保できない場合は<a href=\"#search-大きすぎる配列\">大きすぎる配列</a>のエラーになります",
            ]),
        ]),
        ("h2", "大きすぎる配列"),
        ("p", "配列の生成・繰り返し・コピー・連結・<code>append</code> で要素数やバイト数の計算があふれるか、"
              "メモリを確保できない場合は、実行時エラー「エラー: 配列が大きすぎます（要素数 N）」で停止します。提出モードでも同じです。"),
        ("fine", "細則: 繰り返しとエラー位置", [
            ("p", "文字列の繰り返し <code>s * n</code> も同じエラーで停止します。繰り返しの積が <code>int</code> を超えるときは"
                  "「元の長さ×回数」の形で示します。<code>--debug</code> では行番号が付きます"
                  "（積が <code>int</code> を超える配列の繰り返しでは付かないことがあります）。"),
        ]),
        ("h2", "配列の += と計算量"),
        ("p", "<code>a += b</code> の結果は <code>a = a + b</code> と同じですが、全体を作り直さず末尾へ直接足すので、"
              "ふつうは償却 O(<code>b.len</code>) です。"),
        ("warn", "<code>a = a + b</code> と書いた場合は、常に新しい配列を作ります。"),
        ("example", {
            "title": "配列の += は右辺の要素を末尾へ足す",
            "code": "a = [[1], [2]]\nb = a\na += a\na[0] += [9]\n<< a\n<< b",
            "stdout": "1 9\n2\n1\n2\n1\n2\n",
        }),
        ("fine", "細則: 独立性と、全体を作り直す場合", [
            ("p", "<code>b</code> の要素は <code>a</code> の値とは独立です。<code>a</code> の容量を倍々に広げながら足します"
                  "（要素が配列などの値なら、足す分の深いコピーを含みます）。<code>a</code> には変数、<code>rw</code> 引数、"
                  "<code>g[i]</code>、クラスや value class のフィールド、配列を回るループ変数が書けます。"
                  "<code>a += a</code> のように同じ配列を右辺に書いても、足すのは追記前の要素です。"),
            ("p", "次の場合は全体を作り直すので O(<code>a.len + b.len</code>) です。"),
            ("ul", [
                "右辺の評価が <code>a</code> を書き換えうる（<code>g[0] += f()</code> の <code>f</code> が <code>g</code> を伸ばすなど）",
                "<code>a</code> を反復している最中（反復は追記前の要素を回ります）",
                "<code>Dict</code> の値（<code>d[k] += b</code>）",
                "ループ変数で、本体が反復対象そのものを参照する、<code>return</code> で抜ける、"
                "またはグローバルや引数の配列を回る本体が自作の関数を呼ぶ（途中の値を観測できるため、各反復で要素へ書き戻します）",
            ]),
        ]),
        ("h2", "zip — 並行反復"),
        ("p", "<code>x,y@a,b:</code> と <code>for x, y in zip(a, b):</code> は、同じ位置の要素を束縛し、"
              "いずれかの対象が尽きた時点で終了します。"),
        ("example", {
            "title": "配列を並行に回して書き戻す",
            "code": "a = [1, 2, 3]\nb = [10, 20]\nfor x, y in zip(a, b):\n    x += y\n<< a",
            "stdout": "11 22 3\n",
        }),
        ("fine", "細則: 対象の条件と書き戻し", [
            ("ul", [
                "対象は配列または文字列で、2個以上を指定します。対象の式は左から右へ1回ずつ評価します",
                "各対象につきループ変数を1つ書き、不要な要素には <code>_</code> が使えます",
                "各要素の借用・コピー・書き戻しは個別に反復した場合と同じです。<code>!</code>（<code>break</code>）や "
                "<code>^</code>（<code>continue</code>）の直前にもループ変数への代入を書き戻します",
                "<code>zip</code> は <code>for</code> の反復対象に書く糖衣です。<code>.enum</code> 糖衣と組み合わせることはできません",
            ]),
        ]),
        ("h2", "ArrayIter — 配列の反復子"),
        ("p", "<code>for</code> の対象が変数・フィールド・添え字で辿れる配列のときは、反復子を介さず元の配列そのものを回ります"
              "（借用モード）。ループ変数への代入は元の配列へ書き戻されます。"),
        ("example", {
            "title": "反復と書き戻し（借用モード）",
            "code": "a = [1, 2, 3]\ns = 0\nfor x in a:\n    x = x * 10\n    s = s + x\n<< s\n<< a",
            "stdout": "60\n10 20 30\n",
        }),
        ("fine", "細則: ArrayIter と借用モード", [
            ("ul", [
                "<code>a.__iter__()</code> が返す反復子で、<code>Deque</code> の反復にも使われます",
                "借用モードでは、要素経由の書き換えも元の配列に届き、容量内の <code>append</code> は反復にも増えます",
                "<code>ArrayIter</code> 自体は受け取った時点のスナップショットを回るため、"
                "一時値の配列の反復では書き戻しはスナップショットに効きます",
            ]),
        ]),
    ],
    "sugar": [
        ("安全添え字 a?[i][j]（糖衣集 §04）", "../sugar.html#sugar-safe-index"),
        ("スライス x[i:j]（糖衣集 §04）", "../sugar.html#sugar-slice"),
        (".rev（糖衣集 §04）", "../sugar.html#sugar-rev"),
        ("プロパティの括弧省略（糖衣集 §05）", "../sugar.html#sugar-noparen"),
    ],
    "related": ["str", "deque", "dict", "compress"],
},

# ---------------------------------------------------------------- Dict
{
    "slug": "dict",
    "name": "Dict<K, V>",
    "kind": "クラス",
    "group": "コレクション",
    "summary": "辞書。無いキーは読むと既定値、書くと登録",
    "keywords": ["辞書", "連想配列", "マップ", "dictionary", "map", "ハッシュ", "defaultdict", "get"],
    "signature": "value class Dict<K, V>",
    "intro": [
        "<code>Dict&lt;str, int&gt;()</code> や <code>d: Dict&lt;str, int&gt; = Dict()</code> で作ります。"
        "無いキーの既定値は値の型のゼロ値（<code>0</code>、偽、空文字列、空配列など）です。"
        "変えたいときだけ <code>Dict(() =&gt; INF)</code> のようにファクトリを渡します。",
        "読み取り <code>d[k]</code> は、キーが無ければ既定値を返すだけで、登録しません。"
        "登録するのは書き込み先として使ったときだけです（<code>d[k] = v</code>、<code>d[k] += 1</code>、"
        "<code>d[k] &lt;- v</code>、<code>d[k][j] = v</code>、<code>d[k].x = v</code>、"
        "<code>d[k].sort()</code> のような値を書き換えるメソッド）。",
        "例外は、値が参照クラス（利用者定義の "
        "<code>class</code> など）か、それを含むタプル・値クラスの場合です。返した実体への変更が失われないように、"
        "<strong>読み取りでも登録します</strong>。この添え字は無印引数からは使えません。無印引数からは <code>get(k)</code> で登録済みの値を調べます。",
        "クラスのゼロ値は、コンストラクタの引数をゼロ値にして構築したものです。"
        "関数型などゼロ値を作れない型では、ファクトリが必須です。",
    ],
    "sections": [
        ("h2", "メソッドと演算"),
        ("methods", [
            ("d[k]", "読み取り。キーが無ければ既定値を返し、登録しない（値が参照クラスなら登録する）", "getitem"),
            ("d[k] = v", "書き込み。上書きしてもキーの挿入位置は変わらない（<code>__setitem__</code>）", "setitem"),
            ("get(key: K) -> Option<V>", "キーがあれば <code>Some(値)</code>、無ければ <code>None</code>。登録しない", "get"),
            ("has(key: K) -> bool", "キーの有無", "has"),
            ("__contains__(key: K) -> bool", "キーの有無（演算子 <code>k in d</code> の実体。<code>has</code> と同じ）", "in"),
            ("remove(key: K) -> bool", "キーを削除する。キーがあったときに真を返す（無ければ何もせず偽）", "remove"),
            ("erase(key: K) -> bool", "<code>remove</code> の別名", "erase"),
            ("keys() -> [K]", "挿入順のキー配列のコピー。プロパティ（<code>d.keys</code> とも書ける）", "keys"),
            ("len", "エントリ数（プロパティとして <code>d.len</code> と書く）", "len"),
        ]),
        ("h2", "キーに使える型"),
        ("p", "キーに使えるのは <code>__hash__</code> と <code>__eq__</code> を持つ型で、等しいキーは等しいハッシュを返す必要があります。"
              "<code>int</code> / <code>bool</code> / <code>str</code> / 配列 / <code>Pos2</code> / <code>Pos3</code> などが使えます。"
              "提出モードでは、キーの位置を決めるときに実行ごとの乱数を混ぜ、整数のキーを狙って衝突させる入力を防ぎます"
              "（<code>__hash__</code> の値と反復の順序は変わりません。文字列・配列・タプルの <code>__hash__</code> 自体が衝突する入力は防げません）。"
              "<code>Dict</code> 自身には <code>__hash__</code> が無いため、辞書をキーにはできません。"
              "また <code>__str__</code> も無いため、辞書そのものを出力することはできません。"),
        ("h2", "反復"),
        ("p", "<code>for k in d</code> はキーを挿入順に列挙します。反復は開始時点のキー並びのスナップショットに対するもので、"
              "反復中に増えたキーは列挙されません。反復子（DictIter）には書き戻しが無いため、"
              "ループ変数への代入はコンパイルエラーになります。条件に辞書を書くと「空でなければ真」で判定されます。"),
        ("example", {
            "title": "数え上げ",
            "code": "cnt = Dict<int, int>()\na = [1, 2, 2, 3, 3, 3]\nfor v in a:\n    cnt[v] += 1\n<< cnt[1]\n<< cnt[2]\n<< cnt[3]\n<< cnt[9]\n<< 9 in cnt\n<< cnt.len",
            "stdout": "1\n2\n3\n0\nfalse\n3\n",
        }),
        ("example", {
            "title": "has / keys / 反復",
            "code": "d: Dict<str, int> = Dict()\nd[\"a\"] = 5\n<< d.has(\"a\")\n<< d.has(\"zzz\")\n<< d.keys()\nfor k in d:\n    << k",
            "stdout": "true\nfalse\na\na\n",
        }),
        ("example", {
            "title": "remove / erase",
            "code": "d = Dict<int, int>()\nd[1] = 10\nd[2] = 20\n<< d.remove(1)\n<< d.remove(1)\n<< d.erase(2)\n<< d.len",
            "stdout": "true\nfalse\ntrue\n0\n",
        }),
        ("example", {
            "title": "get で有無と値を同時に調べる",
            "code": "def show(d: Dict<str, int>, k: str):\n    match d.get(k):\n        case Some(v):\n            print(k, v)\n        case None:\n            print(k, \"なし\")\nd = Dict<str, int>()\nd[\"a\"] = 1\nshow(d, \"a\")\nshow(d, \"b\")\n<< d.len",
            "stdout": "a 1\nb なし\n1\n",
        }),
        ("example", {
            "title": "既定値を変える",
            "code": "dist: Dict<str, inf> = Dict(() => INF)\n<< dist[\"x\"]\n<< dist.len",
            "stdout": "inf\n0\n",
        }),
    ],
    "related": ["pos2", "array", "set", "deque", "orderedmap", "option"],
},

# ---------------------------------------------------------------- Set
{
    "slug": "set",
    "name": "Set<T>",
    "kind": "クラス",
    "group": "コレクション",
    "summary": "重複しない要素の集合",
    "keywords": ["集合", "set", "ハッシュ"],
    "signature": "value class Set<T>",
    "intro": [
        "<code>Set&lt;int&gt;()</code> は空集合を作り、<code>Set([1, 2, 1])</code> は配列から要素型を推論します。"
        "<code>Set()</code> は期待型があればそれを使い、型が決まらなければ <code>int</code> になります。型注釈の <code>Set</code> は <code>Set&lt;int&gt;</code> の省略形です。"
        "波括弧は <code>Pos2</code> / <code>Pos3</code> のリテラルで、集合リテラルはありません。",
        "<code>Set</code> は <code>value class</code>（値セマンティクス）です。代入や配列要素への格納・繰り返し（<code>[Set&lt;int&gt;()] * n</code>）ではディープコピーされ、一方への変更は他方へ伝わりません。無印の関数引数は読み取り専用です。書き換えるには、引数を <code>rw</code> にするか手元にコピーします。",
    ],
    "sections": [
        ("h2", "メソッドと演算"),
        ("methods", [
            ("add(x: T)", "要素を追加する。既存の要素なら変化しない", "add"),
            ("remove(x: T) -> bool", "要素を削除する。要素があったときに真を返す", "remove"),
            ("erase(x: T) -> bool", "remove の別名", "erase"),
            ("x in s / x not in s", "所属を調べる", "in"),
            ("len", "要素数（s.len）", "len"),
            ("union(other: Set<T>) -> Set<T>", "和集合を新しく作る", "union"),
            ("intersection(other: Set<T>) -> Set<T>", "積集合を新しく作る", "intersection"),
            ("diff(other: Set<T>) -> Set<T>", "差集合を新しく作る", "diff"),
        ]),
        ("p", "要素には <a href=\"dict.html\">Dict</a> のキーと同じく <code>__hash__</code> と <code>__eq__</code> が必要です。等しい要素は等しいハッシュを返す必要があります。"),
        ("p", "条件では空でなければ真です。<code>x@s:</code> による反復は挿入順で、開始時点のスナップショットを使います。反復中に追加した要素はその反復には現れません。"),
        ("example", {"title": "構築と集合演算", "code": "a = Set([1, 2, 1])\nb = Set([2, 3])\na.add(4)\n<< a.len\n<< 2 in a\n<< a.intersection(b).len\nx@a:\n    << x", "stdout": "3\ntrue\n1\n1\n2\n4\n"}),
    ],
    "related": ["dict", "array", "pos2", "orderedset"],
},

# ---------------------------------------------------------------- OrderedSet
{
    "slug": "orderedset",
    "name": "OrderedSet<T>",
    "kind": "クラス",
    "group": "コレクション",
    "summary": "重複しない要素を昇順に保持する集合。順位の問い合わせができる",
    "keywords": ["順序付き集合", "ordered set", "lower_bound", "upper_bound", "kth", "k番目", "平衡二分木", "multiset"],
    "signature": "value class OrderedSet<T>",
    "intro": [
        "重複しない要素を昇順に保つ集合です。要素の追加・削除・所属判定に加えて、最小・最大、"
        "<code>lower_bound</code> / <code>upper_bound</code>（0 始まりの順位）、k 番目の要素を取り出せます。"
        "要素型には <code>__lt__</code> と <code>__eq__</code> が必要です。"
        "内部はソート済みブロック配列（B-Tree 相当の1段分割）です。",
        "構築は <code>OrderedSet&lt;int&gt;()</code>（空）と <code>OrderedSet(a)</code>（配列 <code>a</code> の要素を追加して作る）の2通りです。",
        "<code>OrderedSet</code> は <code>value class</code>（値セマンティクス）です。"
        "代入（<code>t = s</code>）ではディープコピーされて独立になり、一方への変更は他方へ伝わりません。"
        "無印の関数引数は読み取り専用で、関数内で書き換えるには <code>rw</code>、複製せず読むだけなら <code>ro</code> を使います。"
        "等価比較（<code>==</code> / <code>!=</code>）・<code>__hash__</code>・<code>__str__</code> は内容（昇順の要素列）に基づき、内部のブロック分割には依存しません。",
    ],
    "sections": [
        ("h2", "メソッドと演算"),
        ("methods", [
            ("OrderedSet<T>() / OrderedSet(a: [T])", "空の集合を作る / 配列の要素を追加して作る", "init"),
            ("add(x: T) -> bool", "要素を追加する。新規追加なら <code>true</code>、既にあれば <code>false</code>", "add"),
            ("remove(x: T) -> bool", "要素を削除する。削除できたら <code>true</code>", "remove"),
            ("erase(x: T) -> bool", "<code>remove</code> の別名", "erase"),
            ("has(x: T) -> bool", "所属を調べる", "has"),
            ("x in s", "所属を調べる（<code>__contains__</code>。<code>has</code> と同じ）", "in"),
            ("min() -> T / max() -> T", "最小・最大の要素。空の集合では添え字範囲外の実行時エラー", "min"),
            ("lower_bound(x: T) -> int", "<code>x</code> 以上の最初の要素の 0 始まりの順位（無ければ要素数）", "lower_bound"),
            ("upper_bound(x: T) -> int", "<code>x</code> より大きい最初の要素の 0 始まりの順位（無ければ要素数）", "upper_bound"),
            ("kth(k: int) -> T", "0 始まりで <code>k</code> 番目に小さい要素。範囲外は添え字範囲外の実行時エラー", "kth"),
            ("to_array() -> [T]", "昇順の配列のコピー", "to_array"),
            ("len", "要素数（プロパティとして <code>s.len</code> と書く）", "len"),
        ]),
        ("h2", "注意"),
        ("ul", [
            "<code>for x in s</code> は昇順に回り、反復は開始時点のスナップショットです。条件に書くと「空でなければ真」で判定されます",
        ]),
        ("example", {
            "title": "追加・順位・反復",
            "code": "s = OrderedSet([5, 1, 3])\n<< s.add(3)\n<< s.add(4)\n<< s.len\n<< s.min()\n<< s.max()\n<< s.lower_bound(3)\n<< s.upper_bound(3)\n<< s.kth(2)\n<< s.to_array()\n<< 4 in s\n<< s.remove(1)\nx@s:\n    << x",
            "stdout": "false\ntrue\n4\n1\n5\n1\n2\n4\n1 3 4 5\ntrue\ntrue\n3\n4\n5\n",
        }),
        ("example", {
            "title": "値クラスなので代入先と独立",
            "code": "s = OrderedSet([1, 2])\nt = s\nt.add(100)\n<< s.len\n<< t.len\n<< s == OrderedSet([2, 1])",
            "stdout": "2\n3\ntrue\n",
        }),
    ],
    "related": ["orderedmap", "set", "dict", "array"],
},

# ---------------------------------------------------------------- OrderedMap
{
    "slug": "orderedmap",
    "name": "OrderedMap<K, V>",
    "kind": "クラス",
    "group": "コレクション",
    "summary": "キーを昇順に保持する辞書（defaultdict 式）",
    "keywords": ["順序付き辞書", "ordered map", "ソート済み", "defaultdict", "map"],
    "signature": "value class OrderedMap<K, V>",
    "intro": [
        "キーを昇順に保つ辞書です。キー型には <code>__lt__</code> と <code>__eq__</code> が必要で、"
        "構築には既定値ファクトリ（<code>fn() -&gt; V</code>）を渡します（<code>OrderedMap&lt;str, int&gt;(() =&gt; 0)</code> など）。"
        "内部は <a href=\"orderedset.html\">OrderedSet</a> と同じソート済みブロック配列です。",
        "<code>OrderedMap</code> は <code>value class</code>（値セマンティクス）です。"
        "代入ではディープコピーされて独立になり、関数内で書き換えるには <code>rw</code>、複製せず読むだけなら <code>ro</code> を使います。"
        "<a href=\"dict.html\">Dict</a> と同じく、読み取り <code>m[k]</code> は通常、未登録ならファクトリの値を返すだけで<strong>登録しません</strong>（書き込み時に登録します）。"
        "そのため無印引数（読み取り専用）からも <code>m[k]</code> で読めます。"
        "ただし値が参照クラスおよびそれを含む対象の値型のときは、<code>Dict</code> と同じく添字読み取り時に登録・共有します。"
        "登録せずにキーの有無と値を同時に調べるには <code>get(k) -&gt; Option&lt;V&gt;</code> を使ってください。"
        "等価比較（<code>==</code> / <code>!=</code>）と <code>__hash__</code> は内容（昇順のキーと値の組）に基づき、内部のブロック分割やファクトリには依存しません。",
    ],
    "sections": [
        ("h2", "メソッドと演算"),
        ("methods", [
            ("OrderedMap<K, V>(factory: fn() -> V)", "既定値ファクトリを渡して空の辞書を作る", "init"),
            ("m[k]", "読み取り。通常は未登録ならファクトリの値を返すだけで登録しない（書き込み時に登録。値が参照クラス等のときは読み取りでも登録・共有する）", "getitem"),
            ("m[k] = v", "書き込み（<code>__setitem__</code>）", "setitem"),
            ("get(key: K) -> Option<V>", "キーがあれば <code>Some(値)</code>、無ければ <code>None</code> を返す（登録しない）", "get"),
            ("remove(key: K) -> bool", "キーを削除する。削除できたら <code>true</code>", "remove"),
            ("erase(key: K) -> bool", "<code>remove</code> の別名", "erase"),
            ("has(key: K) -> bool", "キーの有無（登録しない）", "has"),
            ("key in m", "キーの有無（<code>__contains__</code>。<code>has</code> と同じ）", "in"),
            ("keys() -> [K]", "昇順のキー配列のコピー", "keys"),
            ("min_key() -> K / max_key() -> K", "最小・最大のキー。空の辞書では添え字範囲外の実行時エラー", "min_key"),
            ("len", "エントリ数（プロパティとして <code>m.len</code> と書く）", "len"),
        ]),
        ("h2", "注意"),
        ("ul", [
            "<code>for k in m</code> はキーを昇順に回り、反復は開始時点のスナップショットです",
        ]),
        ("example", {
            "title": "昇順のキーと読み取りでは登録されないこと",
            "code": "m = OrderedMap<str, int>(() => 0)\nm[\"b\"] += 2\nm[\"a\"] += 1\n<< m.len\n<< m.keys()\n<< m.min_key()\n<< m.max_key()\n<< m.has(\"c\")\n<< m[\"c\"]\n<< m.has(\"c\")\nmatch m.get(\"a\"):\n    case Some(v):\n        << v\n    case None:\n        << -1\n<< m.remove(\"a\")",
            "stdout": "2\na b\na\nb\nfalse\n0\nfalse\n1\ntrue\n",
        }),
        ("example", {
            "title": "値クラスなので代入先と独立",
            "code": "m = OrderedMap<str, int>(() => 0)\nm[\"a\"] = 1\nn = m\nn[\"a\"] = 9\n<< m[\"a\"]\n<< n[\"a\"]",
            "stdout": "1\n9\n",
        }),
    ],
    "related": ["orderedset", "dict", "set", "option"],
},

# ---------------------------------------------------------------- Deque
{
    "slug": "deque",
    "name": "Deque<T>",
    "kind": "クラス",
    "group": "コレクション",
    "summary": "両端キュー。Queue としても Stack としても使える",
    "keywords": ["両端キュー", "キュー", "スタック", "queue", "stack", "BFS", "幅優先探索"],
    "signature": "value class Deque<T>",
    "intro": [
        "円環バッファで実装された両端キューです。両端の出し入れは、容量の倍増を除いて定数時間です。"
        "構築は、引数なしの <code>q = Deque()</code>（要素型は <code>int</code>）、"
        "型引数つきの <code>q = Deque&lt;str&gt;()</code>、注釈つきの <code>q: Deque&lt;str&gt; = Deque()</code>、"
        "ファクトリを渡す <code>q: Deque&lt;int&gt; = Deque(zero_int)</code>、型を引数として渡す "
        "<code>q = Deque(Pos2)</code> や <code>q = Deque([int])</code> の各形で書けます。",
        "ファクトリを省略すると、バッファの埋め草には要素型のゼロ値を使います。"
        "<code>int</code> / <code>inf</code> は 0、<code>bool</code> は偽、<code>str</code> は空文字列、<code>Pos2</code> / <code>Pos3</code> は原点、配列は新しい空配列です。"
        "タプルは各要素のゼロ値から作り、クラスはコンストラクタの引数をゼロ値で補って構築します。"
        "型を引数として渡す形も同じ規則でファクトリを補います。関数型など、ゼロ値を合成できない要素型ではファクトリを明示してください。",
        "出し入れの実体はダンダー <code>__push_back__</code> / <code>__push_front__</code> / "
        "<code>__pop_back__</code> / <code>__pop_front__</code> で、公開メソッドはその薄いラッパーです。"
        "矢印演算子でも出し入れできます。内部フィールド <code>buf</code> / <code>head</code> / <code>n</code> は <code>private</code> です。",
    ],
    "sections": [
        ("h2", "メソッドと演算"),
        ("methods", [
            ("push_back(v: T)", "末尾へ追加する（戻り値なし）", "push_back"),
            ("push_front(v: T)", "先頭へ追加する（戻り値なし）", "push_front"),
            ("pop_back() -> T", "末尾を取り出して返す", "pop_back"),
            ("pop_front() -> T", "先頭を取り出して返す", "pop_front"),
            ("front() -> T", "先頭を覗く（取り出さない）。プロパティ（<code>q.front</code> とも書ける）", "front"),
            ("back() -> T", "末尾を覗く（取り出さない）。プロパティ（<code>q.back</code> とも書ける）", "back"),
            ("len", "要素数（プロパティとして <code>q.len</code> と書く）", "len"),
            ("q[i]", "論理位置の読み取り（0 が先頭）。<code>q[i] = v</code> などの書き込みは <code>__at__</code> を通る", "getitem"),
            ("to_array() -> [T]", "先頭から末尾の順の通常配列のコピー。プロパティ（<code>q.to_array</code> とも書ける）", "to_array"),
        ]),
        ("h2", "注意"),
        ("ul", [
            "<strong>空のときに <code>pop_front</code> / <code>pop_back</code> / <code>front</code> / <code>back</code> "
            "を呼ぶのは契約違反です</strong>（デバッグ実行では位置つきで停止、提出モードでは未定義）。呼ぶ前に <code>len</code> を確認してください",
            "反復と <code>to_array()</code> は開始時点のスナップショットに対するものです",
            "条件に書くと「空でなければ真」で判定されるため、<code>while q:</code> で空になるまで回せます",
        ]),
        ("example", {
            "title": "キューとして使う（矢印演算子）",
            "code": "q: Deque<int> = Deque(zero_int)\nq <- 1\nq <- 2\nq.push_front(0)\n<< q.len\n<< q.front()\n<< q.back()\nx <- q\n<< x\n30 -> q\nq -> y\n<< y\n<< q.to_array()",
            "stdout": "3\n0\n2\n0\n2\n30 1\n",
        }),
        ("example", {
            "title": "スタックとして使う",
            "code": "s = Deque()\ns.push_back(1)\ns.push_back(2)\n<< s.pop_back()\n<< s.pop_back()\n<< s.len",
            "stdout": "2\n1\n0\n",
        }),
        ("example", {
            "title": "空になるまで回す",
            "code": "q = Deque()\nq.push_back(1)\nq.push_back(2)\nq.push_back(3)\nn = 0\nwhile q:\n    q.pop_front()\n    n = n + 1\n<< n",
            "stdout": "3\n",
        }),
    ],
    "sugar": [
        ("矢印演算子 <- / ->（糖衣集 §04）", "../sugar.html#sugar-arrow"),
    ],
    "related": ["array", "pos2", "zero_int"],
},

# ---------------------------------------------------------------- SegTree
{
    "slug": "segtree",
    "name": "SegTree<T>",
    "kind": "クラス",
    "group": "コレクション",
    "summary": "セグメント木。点更新と区間への二項演算がどちらも O(log n)",
    "keywords": ["セグメント木", "区間和", "区間最小", "区間最大", "RMQ", "gcd", "segment tree"],
    "signature": "class SegTree<T>",
    "intro": [
        "セグメント木です。区間への二項演算 <code>op</code> とその単位元 <code>e</code> を持ち、"
        "1点の更新と、半開区間 <code>[l, r)</code> への演算（積）をどちらも O(log n) で行います。"
        "演算は要素型では決められない（同じ <code>int</code> でも和・最小・最大・gcd と変わる）ため、"
        "コンストラクタで関数値として受け取ります（AtCoder Library と同じ方式）。",
        "構築は <code>t = SegTree(n, e, op)</code>（長さ <code>n</code>、全要素 <code>e</code>）と、"
        "<code>t = SegTree(a, e, op)</code>（配列 <code>a</code> から構築）の2通りです。"
        "<code>op</code> には名前付き関数、<code>fn</code> 型変数、またはラムダ（<code>_1 + _2</code> や <code>min(_1, _2)</code> など）を渡せます。",
        "二項演算を保持するフィールド <code>op</code> は <code>private</code> です。"
        "通常の <code>class</code>（参照クラス）なので、代入した変数は同じ木を指します。",
    ],
    "sections": [
        ("h2", "メソッドと演算"),
        ("methods", [
            ("SegTree(n: int, e: T, op: fn(T, T) -> T)", "長さ <code>n</code>、全要素 <code>e</code> で構築する", "init"),
            ("SegTree(a: [T], e: T, op: fn(T, T) -> T)", "配列 <code>a</code> の内容で構築する", "init_array"),
            ("set(i: int, x: T)", "位置 <code>i</code> の要素を <code>x</code> に置き換える", "set"),
            ("get(i: int) -> T", "位置 <code>i</code> の要素を返す", "get"),
            ("t[i]", "<code>get(i)</code> と同じ。O(1)（<code>__getitem__</code>）", "getitem"),
            ("t[i] = x", "<code>set(i, x)</code> と同じ。O(log n)（<code>__setitem__</code>）", "setitem"),
            ("prod(l: int, r: int) -> T", "半開区間 <code>[l, r)</code> の積 <code>op(a[l], ..., a[r-1])</code>。空区間は <code>e</code>", "prod"),
            ("all_prod() -> T", "全区間の積。プロパティ（<code>t.all_prod</code> とも書ける）", "all_prod"),
            ("max_right(l: int, pred: fn(T) -> bool) -> int", "<code>pred(t.prod(l, r))</code> が真になる最大の <code>r</code>。木の上の二分探索で O(log n)", "max_right"),
            ("min_left(r: int, pred: fn(T) -> bool) -> int", "<code>pred(t.prod(l, r))</code> が真になる最小の <code>l</code>。O(log n)", "min_left"),
            ("len", "要素数（プロパティとして <code>t.len</code> と書く）", "len"),
        ]),
        ("h2", "注意"),
        ("ul", [
            "<code>max_right</code> / <code>min_left</code> は <code>pred(e)</code> が真で、区間を伸ばすと真から偽へ一度だけ変わることが前提です",
            "<strong>添字・区間の範囲外アクセスは未定義です</strong>（他のコンテナと同様、検査はしません）。"
            "<code>0 &lt;= l &lt;= r &lt;= len</code> の範囲で使ってください",
            "<strong>負の添字は使えません</strong>。<code>t[-1]</code> は配列と違って末尾の要素ではなく、"
            "<code>get</code> / <code>set</code> と同じく内部の節点を指します（エラーにならないことがあります）。末尾は <code>t[t.len - 1]</code> です",
            "<code>t[i] += x</code>、<code>t[i]++</code>、<code>chmin(t[i], x)</code>、<code>t[i] &lt;-&gt; t[j]</code> は読み出して変更し、"
            "<code>set</code> で書き戻すので、親の節点も更新されます。読み取り専用の場所（<code>ro self</code> のフィールドや <code>ro</code> 引数の配列の中）では書き込めません",
            "<code>op</code> は結合法則を満たし、<code>e</code> がその単位元であることが前提です"
            "（<code>op(e, x) == op(x, e) == x</code>）。交換法則は不要で、左から右への順序が保たれます",
            "要素型 <code>T</code> が配列の場合、要素は値セマンティクスで複製されます",
            "区間 min/max では、<code>int</code> 配列 <code>a</code> に対して <code>SegTree(a, INT_MAX, (x, y) =&gt; min(x, y))</code>（<code>SegTree&lt;int&gt;</code>、変換・分岐なし）と <code>SegTree(a, INF, (x, y) =&gt; min(x, y))</code>（<code>SegTree&lt;inf&gt;</code>、構築時に <code>[int]</code> を一時クランプ変換）のどちらも型注釈なしで書けます（<code>min(_1, _2)</code> のようなプレースホルダ形でも同様です）",
        ]),
        ("example", {
            "title": "区間和",
            "code": "def add(a: int, b: int) -> int:\n    return a + b\nt = SegTree([3, 1, 4, 1, 5, 9, 2, 6], 0, add)\n<< t.prod(0, 8)\n<< t.prod(2, 5)\nt.set(4, 10)\n<< t.prod(2, 5)\n<< t.all_prod()\n<< t.get(7)",
            "stdout": "31\n10\n15\n36\n6\n",
        }),
        ("example", {
            "title": "添字で読み書きする",
            "code": "t = SegTree([3, 1, 4, 1, 5], 0, _1 + _2)\n<< t[2]\nt[2] = 10\n<< t.all_prod\nt[0] += 5\nt[1]++\n<< t.prod(0, 2)\n<< chmin(t[4], 2)\n<< t.all_prod",
            "stdout": "4\n20\n10\ntrue\n23\n",
        }),
        ("example", {
            "title": "区間 min（INT_MAX と INF）",
            "code": "a = [5, 2, 8, 1, 9, 3]\nt_int = SegTree(a, INT_MAX, (x, y) => min(x, y))\nt_inf = SegTree(a, INF, min(_1, _2))\n<< t_int.prod(0, 6)\n<< t_int.prod(0, 3)\n<< t_inf.prod(3, 6)\n<< t_inf.prod(2, 2)",
            "stdout": "1\n2\n1\ninf\n",
        }),
        ("example", {
            "title": "区間 min",
            "code": "t = SegTree(6, 1000000000, min(_1, _2))\nt.set(0, 5)\nt.set(1, 2)\nt.set(2, 8)\nt.set(3, 1)\nt.set(4, 9)\nt.set(5, 3)\n<< t.prod(0, 6)\n<< t.prod(0, 3)\n<< t.prod(3, 6)",
            "stdout": "1\n2\n1\n",
        }),
        ("example", {
            "title": "区間 gcd",
            "code": "t = SegTree([12, 18, 30, 7], 0, gcd)\n<< t.all_prod()\n<< t.prod(0, 3)\n<< t.prod(3, 4)",
            "stdout": "1\n6\n7\n",
        }),
        ("example", {
            "title": "木の上の二分探索",
            "code": "t = SegTree([3, 1, 4, 1, 5], 0, _1 + _2)\n<< t.max_right(0, _ <= 8)\n<< t.min_left(5, _ <= 6)",
            "stdout": "3\n3\n",
        }),
    ],
    "related": ["lazysegtree", "array"],
},

# ---------------------------------------------------------------- LazySegTree
{
    "slug": "lazysegtree",
    "name": "LazySegTree<T, F>",
    "kind": "クラス",
    "group": "コレクション",
    "summary": "遅延セグメント木。区間への作用の適用と区間の積がどちらも O(log n)",
    "keywords": ["遅延セグメント木", "遅延評価", "区間加算", "区間代入", "lazy segment tree"],
    "signature": "class LazySegTree<T, F>",
    "intro": [
        "遅延評価つきのセグメント木です。<code>SegTree</code> の演算 <code>op</code> / 単位元 <code>e</code> に加えて、"
        "区間への作用（型 <code>F</code>）を扱い、区間への作用の適用と区間の積をどちらも O(log n) で行います。",
        "作用まわりは、作用の単位元 <code>idf</code>、作用を要素へ適用する <code>mapping</code>、"
        "作用同士の合成 <code>composition</code> の3つをコンストラクタへ直接渡します。"
        "構築は <code>t = LazySegTree(n, e, op, idf, mapping, composition)</code>、または長さ <code>n</code> の代わりに配列を渡します。",
        "<code>composition(f, g)</code> は「<code>g</code> を適用した後に <code>f</code> を適用する」合成を返します"
        "（AtCoder Library と同じ規約）。<code>op</code> / <code>mapping</code> / <code>composition</code> には、"
        "名前付き関数か <code>fn</code> 型の注釈つき変数へ入れたラムダを渡してください。",
        "通常の <code>class</code>（参照クラス）で、代入した変数は同じ木を指します。"
        "<code>get</code> と <code>prod</code> は遅延作用を子に伝播するため、引数経由で呼ぶには <code>rw</code> が必要です。",
    ],
    "sections": [
        ("h2", "メソッドと演算"),
        ("methods", [
            ("LazySegTree(n: int, e: T, op: fn(T, T) -> T, idf: F, mapping: fn(F, T) -> T, composition: fn(F, F) -> F)", "長さ <code>n</code>、全要素 <code>e</code> で構築する", "init"),
            ("LazySegTree(a: [T], e: T, op: fn(T, T) -> T, idf: F, mapping: fn(F, T) -> T, composition: fn(F, F) -> F)", "配列 <code>a</code> の内容で構築する", "init_array"),
            ("set(i: int, x: T)", "位置 <code>i</code> の要素を <code>x</code> に置き換える（積まれた作用は押し下げてから置く）", "set"),
            ("get(i: int) -> T", "位置 <code>i</code> の要素を返す", "get"),
            ("prod(l: int, r: int) -> T", "半開区間 <code>[l, r)</code> の積。空区間は <code>e</code>", "prod"),
            ("all_prod() -> T", "全区間の積。プロパティ（<code>t.all_prod</code> とも書ける）", "all_prod"),
            ("apply(i: int, f: F)", "位置 <code>i</code> の1点へ作用 <code>f</code> を適用する", "apply"),
            ("apply(l: int, r: int, f: F)", "半開区間 <code>[l, r)</code> へ作用 <code>f</code> を適用する", "apply_range"),
            ("len", "要素数（プロパティとして <code>t.len</code> と書く）", "len"),
        ]),
        ("h2", "注意"),
        ("ul", [
            "<strong>添字・区間の範囲外アクセスは未定義です</strong>（検査はしません）",
            "<code>mapping(f, x)</code> は、作用後のノード値が作用前のノード値 <code>x</code> だけから決まるものでなければなりません。"
            "例えば区間代入で区間和を取りたい場合は、要素を (合計, 長さ) の組で持ち、<code>mapping</code> が長さを使える形にします"
            "（下の「区間代入＋区間和」の例）",
            "<code>mapping(idf, x) == x</code>、<code>composition(idf, f) == f</code>、"
            "<code>composition(f, idf) == f</code>、<code>composition</code> の結合則、そして作用と演算の整合性 "
            "<code>mapping(f, op(x, y)) == op(mapping(f, x), mapping(f, y))</code> の成立が前提で、"
            "遅延の押し下げはこの前提のもとで無条件に行われます",
        ]),
        ("example", {
            "title": "区間 add＋区間和",
            "code": "def add(a: int, b: int) -> int:\n    return a + b\ndef psum(a: Pos2, b: Pos2) -> Pos2:\n    return Pos2(a.x + b.x, a.y + b.y)\ndef psum_map(f: int, x: Pos2) -> Pos2:\n    return Pos2(x.x + f * x.y, x.y)\na: [Pos2] = [Pos2(1, 1), Pos2(2, 1), Pos2(3, 1), Pos2(4, 1), Pos2(5, 1)]\nt = LazySegTree(a, Pos2(0, 0), psum, 0, psum_map, add)\n<< t.prod(0, 5).x\nt.apply(1, 4, 10)\n<< t.prod(0, 5).x\n<< t.prod(1, 4).x\n<< t.get(2).x\nt.apply(2, 100)\n<< t.all_prod().x",
            "stdout": "15\n45\n39\n13\n145\n",
        }),
        ("example", {
            "title": "区間 add＋区間 max",
            "code": "def imax(a: int, b: int) -> int:\n    if a > b:\n        return a\n    return b\ndef add_map(f: int, x: int) -> int:\n    return x + f\ndef add(a: int, b: int) -> int:\n    return a + b\nt = LazySegTree([3, 1, 4, 1, 5], -1000000000, imax, 0, add_map, add)\n<< t.all_prod()\nt.apply(0, 3, 10)\n<< t.all_prod()\n<< t.prod(3, 5)\n<< t.get(1)",
            "stdout": "5\n14\n5\n11\n",
        }),
        ("example", {
            "title": "区間代入＋区間和",
            "code": "def psum(a: Pos2, b: Pos2) -> Pos2:\n    return Pos2(a.x + b.x, a.y + b.y)\ndef asg_map(f: int, x: Pos2) -> Pos2:\n    if f < 0:\n        return x\n    return Pos2(f * x.y, x.y)\ndef asg_comp(f: int, g: int) -> int:\n    if f < 0:\n        return g\n    return f\na: [Pos2] = [Pos2(1, 1), Pos2(2, 1), Pos2(3, 1), Pos2(4, 1)]\nt = LazySegTree(a, Pos2(0, 0), psum, -1, asg_map, asg_comp)\nt.apply(0, 4, 7)\n<< t.all_prod().x\nt.apply(1, 3, 2)\n<< t.prod(0, 4).x\n<< t.get(0).x\n<< t.get(1).x",
            "stdout": "28\n18\n7\n2\n",
        }),
        ("p", "代入の例では、作用 <code>F</code> を「代入する値そのもの」とし、単位元を <code>-1</code> で表しています"
              "（代入する値は 0 以上だけ、という約束のもと）。<code>mapping</code> は要素の長さ <code>x.y</code> を使って"
              "区間の合計を計算し直します。"),
    ],
    "related": ["segtree", "segtreebeats", "pos2", "array"],
},

# ---------------------------------------------------------------- SegTreeBeats
{
    "slug": "segtreebeats",
    "name": "SegTreeBeats",
    "kind": "クラス",
    "group": "コレクション",
    "summary": "区間 chmin / chmax / add / assign と区間の和・最小・最大を扱う int 専用のセグメント木（Segment Tree Beats）",
    "keywords": ["Segment Tree Beats", "Ji driver", "区間chmin", "区間chmax", "区間加算", "区間代入", "区間和"],
    "signature": "class SegTreeBeats",
    "intro": [
        "Segment Tree Beats（Ji Driver Segment Tree）です。<code>int</code> の列に対して、区間の各要素を "
        "<code>min(要素, x)</code> / <code>max(要素, x)</code> にする <code>chmin</code> / <code>chmax</code> と、"
        "区間加算 <code>add</code>、区間代入 <code>assign</code>、区間の <code>sum</code> / <code>min</code> / <code>max</code> を扱います。",
        "<code>chmin</code> / <code>chmax</code> による区間和の変化はノードの要約だけからは決まらないため、"
        "<code>LazySegTree</code> の作用にはできません。必要なのがこの型です。区間加算と区間和だけなら、"
        "<code>LazySegTree</code> や累積和のほうが向きます。",
        "区間は半開区間で、<code>t.chmin(l, r, x)</code> と <code>t.chmin(l..r, x)</code> のどちらでも書けます"
        "（<code>l..=r</code> と範囲を入れた変数も渡せます）。範囲は端だけを見るので、<code>.rev</code> や "
        "<code>.step(k)</code> を付けた範囲も端の間のすべての要素を指します（配列の <code>sum(l..r)</code> と同じです）。",
        "通常の <code>class</code>（参照クラス）です。<code>get</code> / <code>t[i]</code> / <code>len</code> / <code>all_*</code> は "
        "無印の引数から読めますが、<code>sum</code> / <code>min</code> / <code>max</code> は遅延を子へ押し下げるため、"
        "引数経由で呼ぶには更新と同じく <code>rw</code> が必要です。",
    ],
    "sections": [
        ("h2", "メソッドと演算"),
        ("methods", [
            ("SegTreeBeats(n: int)", "長さ <code>n</code>、全要素 <code>0</code> で構築する。<code>n</code> が 0 以下なら長さ 0。O(n)", "init"),
            ("SegTreeBeats(a: [int])", "配列 <code>a</code> の内容で構築する。O(n)", "init_array"),
            ("chmin(l: int, r: int, x: int)", "<code>[l, r)</code> の各要素を <code>min(要素, x)</code> にする。償却 O(log^2 n)", "chmin"),
            ("chmin(r: Range, x: int)", "範囲 <code>r</code> の各要素を <code>min(要素, x)</code> にする", "chmin_range"),
            ("chmax(l: int, r: int, x: int)", "<code>[l, r)</code> の各要素を <code>max(要素, x)</code> にする。償却 O(log^2 n)", "chmax"),
            ("chmax(r: Range, x: int)", "範囲 <code>r</code> の各要素を <code>max(要素, x)</code> にする", "chmax_range"),
            ("add(l: int, r: int, x: int)", "<code>[l, r)</code> の各要素に <code>x</code> を足す。O(log n)", "add"),
            ("add(r: Range, x: int)", "範囲 <code>r</code> の各要素に <code>x</code> を足す", "add_range"),
            ("assign(l: int, r: int, x: int)", "<code>[l, r)</code> の各要素を <code>x</code> にする。O(log n)", "assign"),
            ("assign(r: Range, x: int)", "範囲 <code>r</code> の各要素を <code>x</code> にする", "assign_range"),
            ("sum(l: int, r: int) -> int", "<code>[l, r)</code> の和。空区間は <code>0</code>。O(log n)", "sum"),
            ("sum(r: Range) -> int", "範囲 <code>r</code> の和", "sum_range"),
            ("min(l: int, r: int) -> int", "<code>[l, r)</code> の最小値。空区間は <code>INT_MAX</code>。O(log n)", "min"),
            ("min(r: Range) -> int", "範囲 <code>r</code> の最小値", "min_range"),
            ("max(l: int, r: int) -> int", "<code>[l, r)</code> の最大値。空区間は <code>INT_MIN</code>。O(log n)", "max"),
            ("max(r: Range) -> int", "範囲 <code>r</code> の最大値", "max_range"),
            ("all_sum() -> int", "全要素の和（要素が無ければ 0）。プロパティ（<code>t.all_sum</code> と書ける）。O(1)", "all_sum"),
            ("all_min() -> int", "全要素の最小値（要素が無ければ <code>INT_MAX</code>）。プロパティ。O(1)", "all_min"),
            ("all_max() -> int", "全要素の最大値（要素が無ければ <code>INT_MIN</code>）。プロパティ。O(1)", "all_max"),
            ("get(i: int) -> int", "位置 <code>i</code> の要素を返す。<code>t[i]</code> とも書ける。O(log n)", "get"),
            ("set(i: int, x: int)", "位置 <code>i</code> の要素を <code>x</code> にする。<code>t[i] = x</code> とも書ける（<code>t[i] += x</code> も可）。O(log n)", "set"),
            ("len", "要素数（プロパティとして <code>t.len</code> と書く）", "len"),
        ], [
            ("作成と長さ", [("init", "SegTreeBeats(n)"), ("init_array", "SegTreeBeats(a)"), "len"]),
            ("区間更新", ["chmin", ("chmin_range", "chmin(r)"), "chmax", ("chmax_range", "chmax(r)"),
                          "add", ("add_range", "add(r)"), "assign", ("assign_range", "assign(r)")]),
            ("区間と全体の取得", ["sum", ("sum_range", "sum(r)"), "min", ("min_range", "min(r)"),
                                  "max", ("max_range", "max(r)"), "all_sum", "all_min", "all_max"]),
            ("1 点の読み書き", ["get", "set"]),
        ]),
        ("h2", "注意"),
        ("ul", [
            "区間が添字の範囲からはみ出した部分は無視します。<code>l >= r</code> の区間は空で、更新は何もしません",
            "<strong>1 点の添字 <code>i</code> は <code>0 <= i < len</code> だけ</strong>です。範囲外（負の添字を含む）は実行時エラー"
            "「エラー: SegTreeBeats の添え字が範囲外です」で終了します",
            "要素と <code>chmin</code> / <code>chmax</code> の <code>x</code> には <code>int</code> の全範囲を使えます。"
            "<code>add</code> で要素が <code>int</code> の範囲を超える使い方や、加算の累積が超える使い方は未定義です",
            "和は 2^64 を法として持ちます。問い合わせる区間の本当の和が <code>int</code> に収まれば正しい値を返し、"
            "大きな番兵の値を並べて和を使わない使い方をしても停止しません",
            "<code>chmin</code> / <code>chmax</code> の O(log^2 n) は、操作列全体で均した値です（1 回だけを見ると O(n) になる場合があります）",
        ]),
        ("example", {
            "title": "chmin / chmax / add と区間クエリ",
            "code": "t = SegTreeBeats([1, 5, 3, 7, 2])\nt.chmin(0..4, 4)\nprint(t.sum(0, 5), t.max(0..5))\nt.chmax(0, 5, 3)\nprint(t.sum(0..5), t.min(0, 5))\nt.add(1..=3, 10)\nprint(t.all_sum, t.all_max, t.all_min)\nt.assign(0, 2, 8)\nprint(t[0], t[1], t[2], t.len)",
            "stdout": "14 4\n17 3\n47 14 3\n8 8 13 5\n",
        }),
        ("example", {
            "title": "1 点の読み書きと空区間",
            "code": "t = SegTreeBeats(4)\nt[1] = 5\nt[1] += 2\nt.set(3, -1)\nprint(t.get(1), t.sum(0..4))\nprint(t.sum(2, 2), t.min(2..2) == INT_MAX, t.max(3, 1) == INT_MIN)",
            "stdout": "7 6\n0 true true\n",
        }),
    ],
    "related": ["lazysegtree", "segtree", "range"],
},

# ---------------------------------------------------------------- DSU
{
    "slug": "dsu",
    "name": "DSU",
    "kind": "クラス",
    "group": "コレクション",
    "summary": "素集合データ構造（Union-Find）。集合の併合と所属判定がほぼ定数時間",
    "keywords": ["素集合", "union-find", "ユニオンファインド", "連結成分", "disjoint set", "グループ分け"],
    "signature": "class DSU",
    "intro": [
        "素集合データ構造（Union-Find）です。要素 0..n-1 について「同じ集合に属するか」の判定と"
        "集合同士の併合を、どちらもほぼ定数時間で行います。連結成分の管理が典型的な用途です。",
        "<code>find</code> は経路半減（辿りながら各要素を祖父へ付け替える）で木を浅く保ち、"
        "<code>merge</code> はサイズの大きい集合へ小さい集合を付ける（union by size）ため、"
        "操作の償却計算量はアッカーマン関数の逆関数のオーダーになります。"
        "内部は AtCoder Library と同じく配列1本で、根には要素数の負数を、それ以外には親の添え字を持ちます。",
        "通常の <code>class</code>（参照クラス）なので、代入した変数は同じ集合の状態を共有します。",
    ],
    "sections": [
        ("h2", "メソッドと演算"),
        ("methods", [
            ("DSU(n: int)", "要素 0..n-1、各要素が自分の集合で構築する", "init"),
            ("find(x: int) -> int", "<code>x</code> の属する集合の根を返す。内部状態を書き換える（経路圧縮）", "find"),
            ("merge(x: int, y: int) -> bool", "<code>x</code> と <code>y</code> の集合を併合する。併合して変化があれば <code>true</code>、既に同じ集合なら <code>false</code>（何もしない）", "merge"),
            ("same(x: int, y: int) -> bool", "<code>x</code> と <code>y</code> が同じ集合に属するか", "same"),
            ("size(x: int) -> int", "<code>x</code> の属する集合の要素数", "size"),
            ("groups() -> [[int]]", "全グループを返す。要素を 0..n-1 の順に走査して最初に現れた根の順にグループが並び、各グループ内は要素の昇順", "groups"),
        ]),
        ("h2", "注意"),
        ("ul", [
            "<code>merge</code> の返り値は「変化したら <code>true</code>」です（AtCoder Library の併合判定と同じ向き）",
            "範囲外の要素のうち <code>n</code> 以上や <code>-n</code> 未満は配列の添え字エラー（実行時エラー）になります。"
            "独自の範囲検査はしておらず、<code>-n..-1</code> は配列の負の添え字として末尾から回り込み、エラーになりません",
            "<code>find</code>、<code>same</code>、<code>size</code>、<code>groups</code> は経路圧縮で内部状態を書き換えるため、引数経由で呼ぶには <code>rw</code> が必要です",
        ]),
        ("example", {
            "title": "基本操作",
            "code": "d = DSU(5)\n<< d.merge(0, 1)\n<< d.merge(0, 1)\n<< d.same(0, 1)\n<< d.same(0, 2)\nd.merge(1, 2)\n<< d.size(0)\n<< d.groups()",
            "stdout": "true\nfalse\ntrue\nfalse\n3\n0 1 2\n3\n4\n",
        }),
        ("example", {
            "title": "グループ分け",
            "code": "d = DSU(6)\nd.merge(0, 1)\nd.merge(1, 2)\nd.merge(3, 4)\n<< d.groups().len\nfor g in d.groups():\n    << g",
            "stdout": "3\n0 1 2\n3 4\n5\n",
        }),
    ],
    "related": ["dict", "array"],
},

# ---------------------------------------------------------------- Compress
{
    "slug": "compress",
    "name": "Compress<T>",
    "kind": "クラス",
    "group": "コレクション",
    "summary": "座標圧縮の対応表。値と「昇順に並べた番号」を相互に引く",
    "keywords": ["座標圧縮", "圧縮", "compress", "coordinate compression", "順位", "ランク", "lower_bound"],
    "signature": "value class Compress<T>",
    "intro": [
        "登録した値のうち異なるものを昇順に持ち、値から番号（0 始まりの順位）、番号から値を引きます。"
        "要素型には <code>__lt__</code> と <code>__eq__</code> が必要です（<code>int</code>・<code>inf</code>・<code>str</code>・"
        "<code>float</code>・タプル・比較できる value class など）。<code>value class</code> なので、代入すると独立した複製になります。",
        "配列の値をまとめて番号に置き換えるだけなら、配列の <a href=\"array.html#m-compress\"><code>a.compress</code></a> の方が速く、"
        "表も要りません。<code>Compress</code> は、後から値を引く場合や、複数の配列を同じ番号で扱う場合に使います。",
        "<code>cc = Compress(a)</code> は配列から一度で作り、すぐに引けます。値を少しずつ集めるときは "
        "<code>Compress&lt;int&gt;()</code> で空の表を作り、<code>add</code> / <code>add_all</code> のあとに "
        "<code>build()</code> を呼びます。<strong>値を足してから <code>build()</code> するまでは、問い合わせが実行時エラー</strong>"
        "「エラー: Compress に値を追加したあとは build() が必要です」になります。",
    ],
    "sections": [
        ("h2", "メソッドと演算"),
        ("methods", [
            ("Compress<T>()", "空の表を作る", "init"),
            ("Compress(xs: [T])", "配列 <code>xs</code> の値で作り、すぐに引ける状態にする。<code>[int]</code> は O(n)、その他は O(n log n)", "init_array"),
            ("add(x: T)", "値を登録する。償却 O(1)。問い合わせの前に <code>build()</code> が必要", "add"),
            ("add_all(xs: [T])", "配列の値をすべて登録する。O(|xs|)。問い合わせの前に <code>build()</code> が必要", "add_all"),
            ("build()", "登録した値を昇順に並べて重複を除く。値を足していなければ何もしない。"
             "<code>int</code> は登録数 n に O(n)、その他は O(n log n)", "build"),
            ("id(x: T) -> int", "<code>x</code> 以上の最初の値の番号。登録した値ならその番号で、すべての値より大きければ <code>len</code>。"
             "O(log M)（M は異なる値の個数）", "id"),
            ("lower_bound(x: T) -> int", "<code>id</code> と同じ", "lower_bound"),
            ("upper_bound(x: T) -> int", "<code>x</code> より大きい最初の値の番号。無ければ <code>len</code>。O(log M)", "upper_bound"),
            ("has(x: T) -> bool", "<code>x</code> が登録されているか。O(log M)", "has"),
            ("val(i: int) -> T / cc[i]", "番号 <code>i</code> の値。O(1)。添え字の規則は配列と同じ（負は末尾から。範囲外は実行時エラー）", "val"),
            ("len", "異なる値の個数（プロパティ）", "len"),
            ("vals", "異なる値を昇順に並べた配列（プロパティ）。<strong>コピー</strong>を返すので O(M)。1 個だけ引くなら <code>cc[i]</code>", "vals"),
            ("map(xs: [T]) -> [int]", "<code>xs</code> の各値を <code>id</code> に置き換えた新しい配列。O(|xs| log M)", "map"),
        ]),
        ("h2", "注意"),
        ("ul", [
            "<code>id</code> は登録の有無を調べません。登録していない値には、挿入される位置の番号が返ります。有無は <code>has</code> で調べます",
            "<code>add</code> / <code>add_all</code> / <code>build</code> は表を書き換えるため、引数経由で呼ぶには <code>rw</code> が必要です。問い合わせは <code>ro</code> の引数にも呼べます",
            "<code>build()</code> のあとに値を足すと番号が変わり得ます。番号を配り直してから使ってください",
        ]),
        ("example", {
            "title": "配列から作って引く",
            "code": "a = [100, 5, 100, 20]\ncc = Compress(a)\n<< cc.len\n<< cc.vals\n<< cc.id(20)\n<< cc[2]\n<< cc.has(21)\n<< cc.upper_bound(20)\n<< cc.map(a)",
            "stdout": "3\n5 20 100\n1\n100\nfalse\n2\n2 0 2 1\n",
        }),
        ("example", {
            "title": "値を集めてから確定する",
            "code": "cc = Compress<int>()\ncc.add(50)\ncc.add_all([10, 30, 10])\ncc.build()\n<< cc.vals\ncc.add(20)\ncc.build()\n<< cc.vals\n<< cc.id(30)",
            "stdout": "10 30 50\n10 20 30 50\n2\n",
        }),
        ("example", {
            "title": "2 つの配列を同じ番号で扱う",
            "code": "l = [10, 500, 30]\nr = [40, 900, 500]\ncc = Compress(l + r)\n<< cc.map(l)\n<< cc.map(r)\n<< cc.len",
            "stdout": "0 3 1\n2 4 3\n5\n",
        }),
    ],
    "related": ["array", "orderedset", "dict"],
},

# ---------------------------------------------------------------- Heap
{
    "slug": "heap",
    "name": "Heap<T>",
    "kind": "クラス",
    "group": "コレクション",
    "summary": "優先度付きキュー。既定は最小ヒープで、キー関数で順序を指定できる",
    "keywords": ["優先度付きキュー", "ヒープ", "priority queue", "heap", "Dijkstra", "ダイクストラ", "最小"],
    "signature": "value class Heap<T>",
    "intro": [
        "優先度付きキューです。入れた要素のうち最も小さいものを取り出します。"
        "内部は配列ベースの二分ヒープで、<code>push</code> / <code>pop</code> はどちらも O(log n) です。"
        "順序は要素型の <code>&lt;</code>（<code>__lt__</code>）で決まるため、"
        "<code>int</code> でも、辞書順の <code>Pos2</code> でも、<code>__lt__</code> を持つ自作クラスでも使えます。",
        "構築は型引数つきの <code>h = Heap&lt;Pos2&gt;()</code>、または注釈つきの "
        "<code>h: Heap&lt;int&gt; = Heap()</code> と書きます。"
        "Dijkstra では「（距離, 頂点）」を <code>Pos2</code> に入れて使うのが典型で、"
        "辞書順により距離の小さい順、同距離なら頂点番号の小さい順に取り出せます。",
        "出し入れの実体はダンダー <code>__push_back__</code> / <code>__pop_front__</code> で、"
        "公開メソッドはその薄いラッパーです。矢印演算子でも出し入れできます。",
        "順序を変えるには <code>Heap&lt;T&gt;(key)</code> で構築します。<code>sort_by</code> と同じ書き方で、"
        "<code>key</code> の値が小さい要素から取り出します（<code>Heap&lt;int&gt;(-_)</code> は大きい順）。"
        "キーの型に <code>&lt;</code> があればよく、要素型の <code>__lt__</code> は要りません。"
        "要素型は <code>Heap&lt;T&gt;(key)</code> の型引数か、<code>h: Heap&lt;T&gt; = Heap(key)</code> の注釈で指定します。",
    ],
    "sections": [
        ("h2", "メソッドと演算"),
        ("methods", [
            ("Heap<T>()", "<code>&lt;</code> で最も小さい要素から取り出す Heap を作る", "init"),
            ("Heap<T>(key: fn(T) -> U)", "<code>key</code> の値が最も小さい要素から取り出す Heap を作る", "init_key"),
            ("push(v: T)", "要素を追加する（戻り値なし）", "push"),
            ("pop() -> T", "最も小さい要素を取り出して返す", "pop"),
            ("peek() -> T", "最も小さい要素を覗く（取り出さない）。プロパティ（<code>h.peek</code> とも書ける）", "peek"),
            ("len", "要素数（プロパティとして <code>h.len</code> と書く）", "len"),
        ]),
        ("h2", "注意"),
        ("ul", [
            "<strong>空のときに <code>pop</code> / <code>peek</code> を呼ぶのは契約違反です</strong>"
            "（デバッグ実行では位置つきで停止、提出モードでは未定義）。呼ぶ前に <code>len</code> を確認してください",
            "等しい要素同士の取り出し順は規定されません（安定ではありません）",
            "条件に書くと「空でなければ真」で判定されるため、<code>while h:</code> で空になるまで回せます",
            "<code>key</code> は比較のたびに呼ばれます。重い計算は、値を要素に持たせてください",
            "<code>key</code> つきの Heap は、比較が関数呼び出しになる分だけ遅くなります。速度が必要なら <code>int</code> の符号を反転して入れる方法も使えます",
        ]),
        ("example", {
            "title": "基本操作",
            "code": "h = Heap<int>()\nh.push(5)\nh.push(1)\nh.push(4)\n<< h.len\n<< h.peek()\n<< h.pop()\n<< h.pop()\n<< h.pop()\n<< h.len",
            "stdout": "3\n1\n1\n4\n5\n0\n",
        }),
        ("example", {
            "title": "（距離, 頂点）のペアを Pos2 で",
            "code": "h = Heap<Pos2>()\nh.push(Pos2(10, 2))\nh.push(Pos2(3, 5))\nh.push(Pos2(3, 1))\n<< h.pop()\n<< h.pop()\n<< h.pop()",
            "stdout": "3 1\n3 5\n10 2\n",
        }),
        ("example", {
            "title": "矢印演算子で出し入れ",
            "code": "h = Heap<int>()\nh <- 3\nh <- 1\nh <- 2\nx <- h\n<< x\n<< h.len",
            "stdout": "1\n2\n",
        }),
        ("example", {
            "title": "順序をキーで指定する",
            "code": "h = Heap<int>(-_)\nh.push(1)\nh.push(5)\nh.push(3)\n<< h.pop()\n<< h.pop()\ns = Heap<str>(_.len)\ns.push(\"ccc\")\ns.push(\"a\")\n<< s.pop()",
            "stdout": "5\n3\na\n",
        }),
    ],
    "sugar": [
        ("矢印演算子 <- / ->（糖衣集 §04）", "../sugar.html#sugar-arrow"),
    ],
    "related": ["deque", "pos2"],
},

# ---------------------------------------------------------------- ModInt
{
    "slug": "modint",
    "name": "ModInt<M>",
    "kind": "クラス",
    "group": "基本の型",
    "summary": "任意の定数法 M の剰余クラス（mint99 / mint17 の実体）",
    "keywords": ["剰余", "法", "mod", "modint", "逆元", "素数", "mint99", "mint17"],
    "signature": "value class ModInt<M: int>\nコンストラクタ ModInt<M>(x: int)",
    "intro": [
        "任意の整数定数 <code>M</code> を法とする剰余を表す <code>value class</code> です。"
        "<a href=\"mint99.html\">mint99</a>（<code>type mint99 = ModInt&lt;998244353&gt;</code>）と "
        "<a href=\"mint17.html\">mint17</a>（<code>type mint17 = ModInt&lt;1000000007&gt;</code>）は、この型の別名です。",
        "コンストラクタは引数を 0 以上 <code>M</code> 未満に正規化します。四則演算・<code>==</code> / <code>!=</code>・累乗 <code>**</code> が使え、"
        "右辺に <code>int</code> を渡す混合演算（<code>a + 1</code> など）も書けます（<code>int</code> を左辺に置けるのは <code>mint99</code> / <code>mint17</code> です）。"
        "法の異なる <code>ModInt</code> 同士の演算は型エラーになります。",
        "<code>inv</code> と割り算（および負の指数の累乗）はフェルマーの小定理を使うため、<strong>法 <code>M</code> が素数であること</strong>と、"
        "<strong>逆元を取る値が 0 でないこと</strong>が前提です（0 の逆元・0 除算は実行時エラー <code>エラー: 0 の逆元は存在しません</code>）。"
        "また、乗算や累乗の途中で剰余を取る前に符号付き <code>int</code> で積を計算するため、"
        "<strong><code>(M - 1) * (M - 1)</code> が符号付き 64 ビット整数 <code>int</code> に収まる範囲</strong>（目安として <code>M &lt;= 3037000499</code>）で使ってください。",
    ],
    "sections": [
        ("methods", [
            ("ModInt<M>(x: int)", "コンストラクタ。<code>x</code> を法 <code>M</code> で割った剰余（0 以上 <code>M</code> 未満）に正規化して保持します", "init"),
            ("val() -> int", "保持している値（0 以上 <code>M</code> 未満）を <code>int</code> で返します。プロパティ（<code>x.val</code> とも書ける）", "val"),
            ("inv() -> ModInt<M>", "逆元を返します（フェルマーの小定理。法 <code>M</code> は素数が前提）。値が 0 のときは実行時エラー。プロパティ（<code>x.inv</code> とも書ける）", "inv"),
            ("__add__ / __sub__ / __mul__ / __div__", "四則演算。相手は同じ法の <code>ModInt&lt;M&gt;</code> または <code>int</code>。割り算は逆元との積で、0 で割ると実行時エラー", "ops"),
            ("__pow__(n: int)", "累乗（二分累乗）。負の指数は逆元の累乗になります", "pow"),
            ("__eq__ / __ne__", "等号比較。<code>value class</code> の自動生成により同じ法の <code>ModInt&lt;M&gt;</code> 同士の順序比較・<code>__hash__</code>・<code>__str__</code> も使えます", "eq"),
            ("__bool__()", "値が 0 以外なら真（<code>if</code> などの条件に書ける）", "bool"),
        ]),
        ("example", {
            "title": "任意の素数を法にする",
            "code": "type mint7 = ModInt<7>\na = mint7(3)\nb = mint7(5)\n<< a + b\n<< a * b\n<< a / b\n<< b.inv()\n<< a ** 4\n<< a + 10\n<< ModInt<998244353>(5) == mint99(5)",
            "stdout": "1\n1\n2\n3\n4\n6\ntrue\n",
        }),
    ],
    "related": ["mint99", "mint17", "int"],
},

# ---------------------------------------------------------------- mint99
{
    "slug": "mint99",
    "name": "mint99",
    "kind": "クラス",
    "group": "基本の型",
    "summary": "法 998244353 の剰余クラス（四則・累乗・逆元。int との混合演算は両方向とも可）",
    "keywords": ["剰余", "法", "mod", "modint", "998244353", "逆元", "素数"],
    "signature": "value class（type mint99 = ModInt<998244353>）\nコンストラクタ mint99(x: int)",
    "intro": [
        "法 998244353（素数）で割った剰余を表す値です（<a href=\"modint.html\">ModInt&lt;M&gt;</a> の別名）。コンストラクタは引数を 0 以上 法 未満に"
        "正規化します（負数や法以上の値も渡せます）。四則演算・<code>==</code> / <code>!=</code>・累乗 <code>**</code> が使え、"
        "<code>int</code> との混合演算は <code>m + 1</code> でも <code>1 + m</code> でも書けます。",
        "割り算は逆元との積で、逆元はフェルマーの小定理（a の 法−2 乗）で求めます。"
        "指数が負の累乗も逆元経由で計算します。0 の逆元と 0 での割り算は実行時エラー"
        "（<code>エラー: 0 の逆元は存在しません</code>）になります。",
        "法 1000000007 版は <a href=\"mint17.html\">mint17</a> で、法の違う値同士の演算は型エラーになります。"
        "剰余 <code>%</code> はありません。<code>value class</code> の自動生成により、<code>mint99</code> 同士の順序比較・<code>__hash__</code>・<code>__str__</code> も使えます。"
        "演算は被演算子を書き換えず、常に新しい値を返します。組み合わせ（nCk）などのヘルパは含みません。",
    ],
    "sections": [
        ("methods", [
            ("mint99(x: int)", "コンストラクタ。x を法で割った剰余（0 以上 法 未満）に正規化して保持します", "init"),
            ("val() -> int", "保持している値（0 以上 法 未満）を <code>int</code> で返します。プロパティ（<code>x.val</code> とも書ける）", "val"),
            ("inv() -> mint99", "逆元を返します（フェルマーの小定理）。値が 0 のときは実行時エラーになります。プロパティ（<code>x.inv</code> とも書ける）", "inv"),
            ("__add__ / __sub__ / __mul__ / __div__", "四則演算。相手は <code>mint99</code> と <code>int</code> の両方（<code>int</code> が左でも可）。割り算は逆元との積で、0 で割ると実行時エラー", "ops"),
            ("__pow__(n: int)", "累乗（二分累乗）。負の指数は逆元の累乗になります", "pow"),
            ("__eq__ / __ne__", "等号比較。相手は <code>mint99</code> と <code>int</code> の両方（<code>int</code> は法で割ってから比べます）", "eq"),
            ("__bool__()", "値が 0 以外なら真（<code>if</code> などの条件に書ける）", "bool"),
        ]),
        ("example", {
            "title": "四則と逆元",
            "code": "a = mint99(3)\nb = mint99(5)\n<< a + b\n<< a - b\n<< a * b\n<< a / b\n<< b.inv()\n<< a ** 10\n<< a ** -1",
            "stdout": "8\n998244351\n15\n798595483\n598946612\n59049\n332748118\n",
        }),
        ("example", {
            "title": "int との混合演算（両方向）と正規化",
            "code": "<< mint99(-1)\n<< 1 + mint99(2)\n<< mint99(10) - 15\n<< 3 * mint99(7)\n<< mint99(5) == 998244358\n<< 5 == mint99(5)",
            "stdout": "998244352\n3\n998244348\n21\ntrue\ntrue\n",
        }),
        ("example", {
            "title": "Dict のキーと値、配列の合計",
            "code": "cnt: Dict<mint99, int> = Dict()\ncnt[mint99(5)]++\ncnt[mint99(998244358)]++\n<< cnt.len\n<< cnt[mint99(5)]\nvals: Dict<int, mint99> = Dict()\nvals[7] = vals[7] + 5\n<< vals[7]\n<< [mint99(1), mint99(2), mint99(3)].sum()",
            "stdout": "1\n2\n5\n6\n",
        }),
    ],
    "related": ["modint", "mint17", "int", "zero_mint99", "dict", "segtree"],
},

# ---------------------------------------------------------------- mint17
{
    "slug": "mint17",
    "name": "mint17",
    "kind": "クラス",
    "group": "基本の型",
    "summary": "法 1000000007 の剰余クラス（四則・累乗・逆元。int との混合演算は両方向とも可）",
    "keywords": ["剰余", "法", "mod", "modint", "1000000007", "逆元", "素数"],
    "signature": "value class（type mint17 = ModInt<1000000007>）\nコンストラクタ mint17(x: int)",
    "intro": [
        "法 1000000007（素数）で割った剰余を表す値です（<a href=\"modint.html\">ModInt&lt;M&gt;</a> の別名）。使い方は <a href=\"mint99.html\">mint99</a> と"
        "全く同じで、法だけが違います。コンストラクタは引数を 0 以上 法 未満に正規化し、"
        "四則演算・<code>==</code> / <code>!=</code>・累乗 <code>**</code>（負の指数は逆元経由）が使えます。"
        "<code>int</code> との混合演算は両方向とも書けます。",
        "割り算は逆元との積（フェルマーの小定理）で、0 の逆元と 0 での割り算は実行時エラー"
        "（<code>エラー: 0 の逆元は存在しません</code>）になります。"
        "法の違う <code>mint99</code> の値との演算は型エラーになります。",
    ],
    "sections": [
        ("methods", [
            ("mint17(x: int)", "コンストラクタ。x を法で割った剰余（0 以上 法 未満）に正規化して保持します", "init"),
            ("val() -> int", "保持している値（0 以上 法 未満）を <code>int</code> で返します。プロパティ（<code>x.val</code> とも書ける）", "val"),
            ("inv() -> mint17", "逆元を返します（フェルマーの小定理）。値が 0 のときは実行時エラーになります。プロパティ（<code>x.inv</code> とも書ける）", "inv"),
            ("__add__ / __sub__ / __mul__ / __div__", "四則演算。相手は <code>mint17</code> と <code>int</code> の両方（<code>int</code> が左でも可）。割り算は逆元との積で、0 で割ると実行時エラー", "ops"),
            ("__pow__(n: int)", "累乗（二分累乗）。負の指数は逆元の累乗になります", "pow"),
            ("__eq__ / __ne__", "等号比較。相手は <code>mint17</code> と <code>int</code> の両方（<code>int</code> は法で割ってから比べます）。<code>value class</code> の自動生成により <code>mint17</code> 同士の順序比較・<code>__hash__</code>・<code>__str__</code> も使えます", "eq"),
            ("__bool__()", "値が 0 以外なら真（<code>if</code> などの条件に書ける）", "bool"),
        ]),
        ("example", {
            "title": "四則と逆元",
            "code": "<< mint17(2).inv()\n<< mint17(1) / mint17(2)\n<< mint17(2) ** -1\n<< mint17(-1)\n<< mint17(1000000007)\n<< 2 * mint17(3)",
            "stdout": "500000004\n500000004\n500000004\n1000000006\n0\n6\n",
        }),
    ],
    "related": ["modint", "mint99", "int", "zero_mint17", "dict", "segtree"],
},

# ---------------------------------------------------------------- zero_mint99 / zero_mint17
{
    "slug": "zero_mint99",
    "name": "zero_mint99",
    "kind": "関数",
    "group": "初期値ファクトリ",
    "summary": "mint99 の 0 を返す初期値ファクトリ",
    "keywords": ["初期値", "ファクトリ", "剰余", "既定値"],
    "signature": "def zero_mint99() -> mint99",
    "intro": [
        "呼ぶたびに <code>mint99(0)</code> を返す関数です。<a href=\"dict.html\">Dict</a> などの構築に、"
        "既定値ファクトリとして渡します。",
        "<code>Dict</code> の既定値は引数なしの <code>Dict()</code> で同じ値になるため、渡す必要はありません。",
    ],
    "sections": [
        ("example", {
            "title": "Dict には渡さなくても同じ",
            "code": "d: Dict<int, mint99> = Dict()\nd[7] = d[7] + 5\n<< d[7]\n<< d[8]",
            "stdout": "5\n0\n",
        }),
    ],
    "related": ["mint99", "dict", "zero_mint17"],
},
{
    "slug": "zero_mint17",
    "name": "zero_mint17",
    "kind": "関数",
    "group": "初期値ファクトリ",
    "summary": "mint17 の 0 を返す初期値ファクトリ",
    "keywords": ["初期値", "ファクトリ", "剰余", "既定値"],
    "signature": "def zero_mint17() -> mint17",
    "intro": [
        "呼ぶたびに <code>mint17(0)</code> を返す関数です。<a href=\"dict.html\">Dict</a> などの構築に、"
        "既定値ファクトリとして渡します。",
        "<code>Dict</code> の既定値は引数なしの <code>Dict()</code> で同じ値になるため、渡す必要はありません。",
    ],
    "sections": [
        ("example", {
            "title": "Dict には渡さなくても同じ",
            "code": "d: Dict<int, mint17> = Dict()\nd[7] = d[7] + 5\n<< d[7]\n<< d[8]",
            "stdout": "5\n0\n",
        }),
    ],
    "related": ["mint17", "dict", "zero_mint99"],
},

# ---------------------------------------------------------------- frac
{
    "slug": "frac",
    "name": "frac",
    "kind": "クラス",
    "group": "基本の型",
    "summary": "有理数（分数）。常に既約に正規化。`//` 演算子で作れる。int との混合演算は両方向とも可",
    "keywords": ["有理数", "分数", "rational", "分数演算子", "通分", "約分", "小数"],
    "signature": "value class frac\nコンストラクタ frac(n: int) / frac(n: int, d: int) / frac(f: frac)",
    "intro": [
        "分子と分母（どちらも <code>int</code>）で有理数を表す値です。常に既約に約分し、"
        "分母は正、0 は <code>0/1</code> に正規化して保持します。四則演算・比較・累乗 <code>**</code> が使え、"
        "<code>int</code> との混合演算は <code>f + 1</code> でも <code>1 + f</code> でも書けます。",
        "分数を作る演算子 <code>//</code> もあります。<code>x // y</code> は <code>frac(x) / frac(y)</code> と等価で、"
        "優先順位は <code>*</code> や <code>/</code> と同じ（左結合）です。<code>int / int</code> は従来どおり整数除算のままです。",
        "全ての演算は桁あふれを検査し、あふれたら実行時エラー（<code>エラー: 分数の演算が桁あふれしました</code>）に"
        "なります（黙って回り込みません）。中間値を小さく保つため、加減は分母の gcd で割ってから、"
        "乗算はクロス約分してから計算し、比較は通分して分子だけを比べます。"
        "分母 0 の構築と 0 での割り算は実行時エラーになります。"
        "演算は被演算子を書き換えず、常に新しい値を返します。",
    ],
    "sections": [
        ("methods", [
            ("frac(n: int)", "コンストラクタ。n / 1（整数）として保持します", "init1"),
            ("frac(n: int, d: int)", "コンストラクタ。n / d を約分し、符号を分子側に寄せて保持します。d が 0 のときは実行時エラー（<code>エラー: 分母が0の分数は作れません</code>）", "init2"),
            ("frac(f: frac)", "コンストラクタ。<code>f</code> と同じ値のコピー", "init_copy"),
            ("num() -> int", "正規化済みの分子を返します。プロパティ（<code>f.num</code> とも書ける）", "num"),
            ("den() -> int", "正規化済みの分母（常に正）を返します。プロパティ（<code>f.den</code> とも書ける）", "den"),
            ("inv() -> frac", "逆数を返します。値が 0 のときは実行時エラー（<code>エラー: 0 の逆元は存在しません</code>）。プロパティ（<code>f.inv</code> とも書ける）", "inv"),
            ("decimal(k: int) -> str", "小数表記を文字列で返します。小数第 k 位までを四捨五入します。"
             "k が負なら実行時エラー（<code>エラー: decimal の桁数は0以上でなければなりません</code>）", "decimal"),
            ("__add__ / __sub__ / __mul__ / __div__", "四則演算。相手は <code>frac</code> と <code>int</code> の両方（<code>int</code> が左でも可）。割り算は逆数との積で、0 で割ると実行時エラー。桁あふれも実行時エラー", "ops"),
            ("__pow__(n: int)", "累乗（二分累乗）。負の指数は逆数の累乗になります", "pow"),
            ("__eq__ / __ne__ / __lt__ / __le__", "比較。相手は <code>frac</code> と <code>int</code> の両方。順序比較は通分して分子だけを比べます", "cmp"),
            ("__str__() / __hash__() / __bool__()", "<code>__str__</code> は <code>3/4</code> 形式（分母が 1 なら分子だけ）。"
             "<code>__hash__</code> があるので <code>Dict</code> のキーにできる。<code>__bool__</code> は 0 以外なら真", "str"),
        ]),
        ("example", {
            "title": "四則と累乗",
            "code": "<< frac(1, 2) + frac(1, 3)\n<< frac(2, 4)\n<< frac(1, 2) * frac(2, 3)\n<< frac(1, 2) / frac(3, 4)\n<< frac(2, 3) ** -2\n<< frac(1, 3) < frac(1, 2)",
            "stdout": "5/6\n1/2\n1/3\n2/3\n9/4\ntrue\n",
        }),
        ("example", {
            "title": "`//` 演算子と int との混合演算",
            "code": "<< 1//2 + 1//3\n<< 6//3\n<< 1 + frac(1, 2)\n<< frac(1, 2) + 1\n<< 2 * frac(1, 3)",
            "stdout": "5/6\n2\n3/2\n3/2\n2/3\n",
        }),
        ("example", {
            "title": "decimal と Dict のキー",
            "code": "<< frac(1, 3).decimal(10)\n<< frac(2, 3).decimal(5)\n<< frac(-7, 2).decimal(3)\ncnt: Dict<frac, int> = Dict()\ncnt[frac(1, 2)]++\ncnt[frac(2, 4)]++\n<< cnt.len\n<< cnt[frac(1, 2)]",
            "stdout": "0.3333333333\n0.66667\n-3.500\n1\n2\n",
        }),
    ],
    "related": ["int", "zero_frac", "dict", "mint99"],
},
{
    "slug": "zero_frac",
    "name": "zero_frac",
    "kind": "関数",
    "group": "初期値ファクトリ",
    "summary": "frac の 0 を返す初期値ファクトリ",
    "keywords": ["初期値", "ファクトリ", "有理数", "分数", "既定値"],
    "signature": "def zero_frac() -> frac",
    "intro": [
        "呼ぶたびに <code>frac(0)</code> を返す関数です。<a href=\"dict.html\">Dict</a> などの構築に、"
        "既定値ファクトリとして渡します。",
        "<code>Dict</code> の既定値は引数なしの <code>Dict()</code> で同じ値になるため、渡す必要はありません。",
    ],
    "sections": [
        ("example", {
            "title": "Dict には渡さなくても同じ",
            "code": "d: Dict<int, frac> = Dict()\nd[7] = d[7] + 1//2\n<< d[7]\n<< d[8]",
            "stdout": "1/2\n0\n",
        }),
    ],
    "related": ["frac", "dict", "zero_mint99"],
},

# ---------------------------------------------------------------- Pos2
{
    "slug": "pos2",
    "name": "Pos2",
    "kind": "クラス",
    "group": "座標と範囲",
    "summary": "二次元座標。リテラル {1, 2} が作る",
    "keywords": ["Pos<2>", "Pos<N>", "座標", "二次元", "グリッド", "position", "ベクトル", "距離", "ユークリッド距離", "マンハッタン距離"],
    "signature": "value class Pos<N>\ntype Pos2 = Pos<2>",
    "intro": [
        "グリッド上の座標を表すクラスです。式の位置で <code>{1, 2}</code> と書くとこの型のリテラルになります"
        "（<code>(1, 2)</code> はタプルです）。要素ごとの演算と比較を備え、"
        "<code>__hash__</code> があるため <a href=\"dict.html\">Dict</a> のキーにできます。",
        "次元を型引数に取るクラス <code>Pos&lt;N&gt;</code> の別名で、<code>Pos&lt;2&gt;</code> と同じ型です。"
        "<a href=\"pos3.html\">Pos3</a>（<code>Pos&lt;3&gt;</code>）と混ぜた演算・比較・代入はコンパイルエラーになります。"
        "型引数 <code>N</code> は 2 か 3 だけです。",
    ],
    "sections": [
        ("h2", "フィールド"),
        ("table", ["名前", "型", "内容"],
         [["<code>x</code>", "<code>int</code>", "第0成分"],
          ["<code>y</code>", "<code>int</code>", "第1成分"]]),
        ("h2", "メソッドと演算"),
        ("methods", [
            ("p + q / p - q", "要素ごとの加減（<code>__add__</code> / <code>__sub__</code>）", "add"),
            ("p * n", "<code>int</code> とのスカラー倍（<code>__mul__</code>）", "mul"),
            ("p == q / p != q", "要素ごとの等価性", "eq"),
            ("p < q / p <= q", "辞書順（x、次に y の順で比較）", "lt"),
            ("dist2(o: Pos2) -> int / dist2() -> int", "<code>o</code> との（引数なしは原点との）ユークリッド距離の2乗", "dist2"),
            ("manhattan(o: Pos2) -> int / manhattan() -> int", "<code>o</code> との（引数なしは原点との）マンハッタン距離（成分の差の絶対値の和）", "manhattan"),
            ("p[i]", "成分の読み取り。<code>p[0]</code> が x、<code>p[1]</code> が y。範囲外は検査されない（0 以外の添え字はすべて <code>y</code>）", "getitem"),
            ("__hash__()", "成分からのハッシュ。<code>Dict</code> のキーに使える", "hash"),
            ("__str__()", "空白区切り（<code>\"1 2\"</code> の形）", "str"),
        ]),
        ("h2", "座標添え字 a[p]"),
        ("p", "入れ子配列への添え字としても使えます。<code>a[p]</code> は <code>a[p[0]][p[1]]</code> と同じで、"
              "<strong>第0成分が外側（グリッドでは行）</strong>です。添え字は段ごとに範囲が判定されます（許可範囲は各段の長さに対して -長さ..長さ-1）。"
              "座標はちょうど1回だけ評価され、代入先（<code>a[p] = v</code>）でも使えます。"
              "安全添え字 <code>a?[p]</code> の形もあり、その場合は座標の段も含めて範囲が検査されます。"),
        ("h2", "注意"),
        ("ul", [
            "<code>dist2</code> と <code>manhattan</code> の計算は <code>int</code> の演算そのもので、"
            "範囲を超えても飽和も検査もしません",
            "<code>__bool__</code> は無いため、座標を条件に書くのはコンパイルエラーです",
            "ゼロ値は <a href=\"zero_pos2.html\">zero_pos2()</a> で、"
            "<code>Deque&lt;Pos2&gt;()</code> のような引数なし構築の埋め草にも自動で使われます",
        ]),
        ("example", {
            "title": "演算と辞書のキー",
            "code": "p = {1, 2}\nq = p + {0, 1}\n<< q\n<< q * 2\n<< p[0]\n<< p[1]\n<< p == {1, 2}\nd: Dict<Pos2, int> = Dict()\nd[p] = 7\n<< d[{1, 2}]\n<< d[{3, 3}]",
            "stdout": "1 3\n2 6\n1\n2\ntrue\n7\n0\n",
        }),
        ("example", {
            "title": "座標添え字",
            "code": "g = [[1, 2], [3, 4]]\np = {1, 0}\n<< g[p]\n<< g[{0, 1}]",
            "stdout": "3\n2\n",
        }),
        ("example", {
            "title": "Pos<2> と Pos2 は同じ型",
            "code": "p: Pos2 = Pos<2>(1, 2)\nq: Pos<2> = Pos2(3, 4)\n<< p + q\n<< p == {1, 2}",
            "stdout": "4 6\ntrue\n",
        }),
        ("example", {
            "title": "距離",
            "code": "p = {3, -4}\nq = {0, 1}\n<< p.dist2(q)\n<< p.manhattan(q)\n<< p.dist2()\n<< p.manhattan()",
            "stdout": "34\n8\n25\n7\n",
        }),
    ],
    "sugar": [
        ("座標リテラル {1, 2}（糖衣集 §04）", "../sugar.html#sugar-pos-literal"),
        ("座標添え字 a[p]（糖衣集 §04）", "../sugar.html#sugar-pos-index"),
        ("安全添え字 a?[i][j]（糖衣集 §04）", "../sugar.html#sugar-safe-index"),
    ],
    "related": ["pos3", "dict", "deque", "zero_pos2", "dir4"],
},

# ---------------------------------------------------------------- Pos3
{
    "slug": "pos3",
    "name": "Pos3",
    "kind": "クラス",
    "group": "座標と範囲",
    "summary": "三次元座標。リテラル {1, 2, 3} が作る",
    "keywords": ["Pos<3>", "Pos<N>", "座標", "三次元", "グリッド", "position", "ベクトル", "距離", "ユークリッド距離", "マンハッタン距離"],
    "signature": "value class Pos<N>\ntype Pos3 = Pos<3>",
    "intro": [
        "<a href=\"pos2.html\">Pos2</a> の三次元版です。式の位置で <code>{1, 2, 3}</code> と書くとこの型のリテラルになります。"
        "要素ごとの演算と比較を備え、<code>__hash__</code> があるため <a href=\"dict.html\">Dict</a> のキーにできます。",
        "定義は <a href=\"pos2.html\">Pos2</a> と共通のクラス <code>Pos&lt;N&gt;</code> で、<code>Pos3</code> は <code>Pos&lt;3&gt;</code> の別名です。"
        "次元の違う座標と混ぜた演算・比較・代入はコンパイルエラーになります。",
    ],
    "sections": [
        ("h2", "フィールド"),
        ("table", ["名前", "型", "内容"],
         [["<code>x</code>", "<code>int</code>", "第0成分"],
          ["<code>y</code>", "<code>int</code>", "第1成分"],
          ["<code>z</code>", "<code>int</code>", "第2成分"]]),
        ("h2", "メソッドと演算"),
        ("methods", [
            ("p + q / p - q", "要素ごとの加減（<code>__add__</code> / <code>__sub__</code>）", "add"),
            ("p * n", "<code>int</code> とのスカラー倍（<code>__mul__</code>）", "mul"),
            ("p == q / p != q", "要素ごとの等価性", "eq"),
            ("p < q / p <= q", "辞書順（x、次に y、次に z の順で比較）", "lt"),
            ("dist2(o: Pos3) -> int / dist2() -> int", "<code>o</code> との（引数なしは原点との）ユークリッド距離の2乗", "dist2"),
            ("manhattan(o: Pos3) -> int / manhattan() -> int", "<code>o</code> との（引数なしは原点との）マンハッタン距離（成分の差の絶対値の和）", "manhattan"),
            ("p[i]", "成分の読み取り。<code>p[0]</code> が x、<code>p[2]</code> が z。範囲外は検査されない", "getitem"),
            ("__hash__()", "成分からのハッシュ。<code>Dict</code> のキーに使える", "hash"),
            ("__str__()", "空白区切り（<code>\"1 2 3\"</code> の形）", "str"),
        ]),
        ("h2", "注意"),
        ("ul", [
            "<code>dist2</code> と <code>manhattan</code> の計算は <code>int</code> の演算そのもので、"
            "範囲を超えても飽和も検査もしません",
            "入れ子配列への添え字 <code>a[p]</code> は <code>a[p[0]][p[1]][p[2]]</code> と同じです（第0成分が外側）",
            "<code>__bool__</code> は無いため、座標を条件に書くのはコンパイルエラーです",
            "ゼロ値は <a href=\"zero_pos3.html\">zero_pos3()</a> です",
        ]),
        ("example", {
            "title": "基本",
            "code": "p = {1, 2, 3}\n<< p + {10, 20, 30}\n<< p * 2\n<< p[2]\n<< p.x\n<< p.y\n<< p.z",
            "stdout": "11 22 33\n2 4 6\n3\n1\n2\n3\n",
        }),
        ("example", {
            "title": "距離",
            "code": "p = {1, -2, 3}\nq = {-1, 0, 1}\n<< p.dist2(q)\n<< p.manhattan(q)\n<< p.dist2()\n<< p.manhattan()",
            "stdout": "12\n6\n14\n6\n",
        }),
    ],
    "sugar": [
        ("座標リテラル {1, 2}（糖衣集 §04）", "../sugar.html#sugar-pos-literal"),
        ("座標添え字 a[p]（糖衣集 §04）", "../sugar.html#sugar-pos-index"),
    ],
    "related": ["pos2", "dict", "zero_pos3"],
},

# ---------------------------------------------------------------- Range
{
    "slug": "range",
    "name": "Range",
    "kind": "クラス",
    "group": "座標と範囲",
    "summary": "範囲。a..b / a..=b が作る",
    "keywords": ["範囲", "区間", "range", "繰り返し"],
    "signature": "class Range { lo: int, hi: int, incl: int }",
    "intro": [
        "<code>a..b</code> は終端を含まない範囲、<code>a..=b</code> は終端を含む範囲で、値はこの型になります。"
        "変数に保持できます。範囲は昇順のみで、<code>a..b</code> は <code>a &gt;= b</code> なら空、"
        "<code>a..=b</code> は <code>a &gt; b</code> なら空になります。定数の逆順（<code>5..0</code> など）はコンパイルエラーです。",
    ],
    "sections": [
        ("h2", "フィールドとメソッド"),
        ("methods", [
            ("lo", "開始値（フィールド）", "lo"),
            ("hi", "終端値（フィールド）", "hi"),
            ("incl", "終端を含むなら 1、含まないなら 0（フィールド）", "incl"),
            ("rev", "向きを反転した範囲（プロパティとして <code>r.rev</code> と書く）", "rev"),
            ("step(k)", "正の整数 <code>k</code> おきにたどる範囲を返す", "step",
             "定数の 0 以下はコンパイルエラー、実行時に決まる 0 以下は実行時エラー（<code>エラー: Range.step の幅は正の整数でなければなりません</code>。"
             "debug では標準ライブラリ内の位置と呼び出し元が付く）"),
            ("to_array -> [int]", "範囲の整数を <code>for</code> で回る順に並べた新しい配列を返す", "to_array",
             "空の範囲は空配列。<code>.rev</code> と <code>.step(k)</code> にも従う。"
             "要素数を先に求めて 1 回で確保する。プロパティ（<code>(0..n).to_array</code> と書く）"),
        ]),
        ("h2", "注意"),
        ("ul", [
            "<code>Range</code> に <code>__str__</code> は無いので、そのまま出力はできません",
            "反復子 RangeIter には書き戻し（<code>__set_current__</code>）が無いため、"
            "<code>for</code> のループ変数への代入はコンパイルエラーになります",
        ]),
        ("example", {
            "title": "降順と rev",
            "code": "for i in (0..5).rev:\n    << i\nr = 1..4\nfor i in r.rev:\n    << i\n<< r.lo\n<< r.hi\n<< r.incl",
            "stdout": "4\n3\n2\n1\n0\n3\n2\n1\n1\n4\n0\n",
        }),
        ("example", {
            "title": "終端を含む範囲",
            "code": "for i in 1..=3:\n    << i",
            "stdout": "1\n2\n3\n",
        }),
        ("example", {
            "title": "配列にする",
            "code": "<< (0..5).to_array\n<< (1..=5).rev.to_array\n<< (0..10).step(3).to_array\n<< (-3..2).to_array\nl = 5\nr = 2\n<< (l..r).to_array.len\n<< (0..5).to_array.sorted_by(i => i % 2)",
            "stdout": "0 1 2 3 4\n5 4 3 2 1\n0 3 6 9\n-3 -2 -1 0 1\n0\n0 2 4 1 3\n",
        }),
        ("h2", "RangeIter — 範囲の反復子"),
        ("p", "<code>Range.__iter__()</code> と <code>int.__iter__()</code> が返す反復子です。直接作るものではありません。"
              "昇順範囲・<code>.rev</code>・<code>.step(k)</code> を扱い、境界での桁あふれを避けつつ終了を管理します。"),
    ],
    "sugar": [
        ("@ 系の繰り返し（糖衣集 §03）", "../sugar.html#sugar-repeat"),
        (".rev（糖衣集 §04）", "../sugar.html#sugar-rev"),
    ],
    "related": ["int", "iota", "first_true"],
},

# ---------------------------------------------------------------- iota
{
    "slug": "iota",
    "name": "iota",
    "kind": "関数",
    "group": "座標と範囲",
    "summary": "連番の整数を並べた [int] を作る",
    "keywords": ["連番", "添字", "順列", "iota", "range", "list"],
    "signature": "def iota(n: int) -> [int]\ndef iota(l: int, r: int) -> [int]",
    "intro": [
        "<code>iota(n)</code> は <code>[0, 1, ..., n - 1]</code>、<code>iota(l, r)</code> は "
        "<code>[l, l + 1, ..., r - 1]</code> を新しい配列で返します。<code>n &lt;= 0</code>、<code>l &gt;= r</code> なら空配列です。",
        "要素数を先に求めて 1 回で確保します。降順や飛び飛びの連番は <code>(0..n).rev.to_array</code>、"
        "<code>(0..n).step(k).to_array</code> のように <a href=\"range.html#m-to_array\">Range の to_array</a> を使います。"
        "配列が要らず回すだけなら <code>for i in n:</code> / <code>for i in l..r:</code> にします。",
    ],
    "sections": [
        ("example", {
            "title": "連番を作る",
            "code": "<< iota(5)\n<< iota(2, 6)\n<< iota(-3, 2)\n<< iota(0).len\n<< iota(5, 2).len",
            "stdout": "0 1 2 3 4\n2 3 4 5\n-3 -2 -1 0 1\n0\n0\n",
        }),
        ("example", {
            "title": "添字を値の順に並べる",
            "code": "a = [30, 10, 20]\nfor i in iota(a.len).sorted_by(i => a[i]):\n    << i a[i]",
            "stdout": "1 10\n2 20\n0 30\n",
        }),
    ],
    "related": ["range", "array"],
},

# ---------------------------------------------------------------- perms
{
    "slug": "perms",
    "name": "perms",
    "kind": "関数",
    "group": "数学と探索",
    "summary": "順列を辞書順にすべて辿る",
    "keywords": ["順列", "全探索", "permutation", "next_permutation", "next_perm", "prev_perm", "並べ替え"],
    "signature": "def perms(n: int) -> Permutations<int>",
    "intro": [
        "<code>perms(n)</code> は <code>0</code> から <code>n - 1</code> までの順列を辞書順にすべて辿る反復対象です。"
        "<code>n == 0</code> なら空の順列を 1 回、<code>n &lt; 0</code> なら何も返しません。",
        "配列の要素を並べるときは <code>a.perms</code> を使います。昇順に並べた状態から始め、<b>同じ並びは 1 回だけ</b>返します。"
        "元の配列は変わりません。",
    ],
    "sections": [
        ("p", "順列は 1 つずつ作り、全体の配列は作りません。渡される <code>p</code> は毎回独立した <code>[T]</code> なので、"
              "ループの中で書き換えたり保存したりしても次の周回に影響しません（<code>p</code> 自体への代入はできません）。"),
        ("example", {
            "title": "順列の全探索",
            "code": "for p in perms(3):\n    << p\nfor p in [2, 1, 1].perms:\n    << p",
            "stdout": "0 1 2\n0 2 1\n1 0 2\n1 2 0\n2 0 1\n2 1 0\n1 1 2\n1 2 1\n2 1 1\n",
        }),
        ("h2", "next_perm / prev_perm"),
        ("p", "配列をその場で次（前）の順列に書き換えます。全体を辿るときは、昇順に並べてから "
              "<code>false</code> が返るまで繰り返します。<code>perms</code> と違って周回ごとの複製が無いため、いちばん高速です。"),
        ("example", {
            "title": "その場で次の順列へ",
            "code": "a = [1, 3, 2]\n<< a.next_perm()\n<< a\n<< a.prev_perm()\n<< a\nb = [3, 2, 1]\n<< b.next_perm()\n<< b",
            "stdout": "true\n2 1 3\ntrue\n1 3 2\nfalse\n1 2 3\n",
        }),
        ("h2", "Permutations / PermutationIter"),
        ("p", "<code>perms</code> と <code>a.perms</code> が返す <code>Permutations&lt;T&gt;</code> は開始の並びを持つ値で、"
              "<code>for</code> のたびに反復子 <code>PermutationIter&lt;T&gt;</code> を作ります。変数に入れて何度でも辿れます。どちらも直接作るものではありません。"),
    ],
    "sugar": [
        ("@ 系の繰り返し（糖衣集 §03）", "../sugar.html#sugar-repeat"),
    ],
    "related": ["array", "iota", "int"],
},

# ---------------------------------------------------------------- FileData
{
    "slug": "filedata",
    "name": "FileData",
    "kind": "クラス",
    "group": "引数とファイル",
    "summary": "read_file の結果。ok と text を持つ",
    "keywords": ["ファイル", "読み込み結果", "file"],
    "signature": "class FileData { ok: bool, text: str }",
    "intro": [
        "<a href=\"read_file.html\">read_file</a> が返す結果の型です。直接構築するものではありません。",
    ],
    "sections": [
        ("h2", "フィールド"),
        ("table", ["名前", "型", "内容"],
         [["<code>ok</code>", "<code>bool</code>", "開けて最後まで読めたときだけ真。空のファイルは真で <code>text</code> は空"],
          ["<code>text</code>", "<code>str</code>", "ファイル全体の内容。読めなかったときは空"]]),
        ("example", {
            "title": "読み書きの結果を見る",
            "code": "ok = write_file(\"memo.txt\", \"abc\")\nf = read_file(\"memo.txt\")\n<< ok\n<< f.ok\n<< f.text\ng = read_file(\"nope.txt\")\n<< g.ok\n<< g.text.len",
            "stdout": "true\ntrue\nabc\nfalse\n0\n",
        }),
    ],
    "related": ["read_file", "write_file"],
},

# ---------------------------------------------------------------- print
{
    "slug": "print",
    "name": "print",
    "kind": "組み込み",
    "group": "組み込み",
    "summary": "値を文字列化して改行つきで標準出力へ出す",
    "keywords": ["出力", "表示", "print", "標準出力"],
    "signature": 'print(x, ..., sep=" ", end="\\n")',
    "intro": [
        "提出用に値を文字列化して標準出力へ出す組み込みです。複数の値を渡すと、<code>sep</code>（既定は空白1文字）でつなぎます。"
        "最後に <code>end</code>（既定は改行）を出します。",
        "文字列化の規則: 文字列はそのまま、数値は10進、<code>bool</code> は <code>true</code> / <code>false</code>、"
        "1次元配列は要素を空白区切り、2次元配列は1行ずつ改行区切り、クラスは <code>__str__</code> の結果です。"
        "<code>__str__</code> の無い型（<code>Range</code>、<code>Dict</code> など）はエラーになります。"
        "構造を見ながら確認したいときは <code>debug(...)</code> を使います。",
    ],
    "sections": [
        ("example", {
            "title": "いろいろな値の出力",
            "code": "print(42)\nprint(\"abc\")\nprint([1, 2, 3])\nprint(1 < 2)\nx = {3, 4}\nprint(x)",
            "stdout": "42\nabc\n1 2 3\ntrue\n3 4\n",
        }),
    ],
    "sugar": [
        ("<< 式（糖衣集 §01）", "../sugar.html#sugar-print"),
    ],
    "related": ["eprint", "print_int", "print_str", "print_yn"],
},

# ---------------------------------------------------------------- eprint
{
    "slug": "eprint",
    "name": "eprint",
    "kind": "組み込み",
    "group": "組み込み",
    "summary": "print と同じ文字列化で、標準エラー出力へ出す",
    "keywords": ["出力", "標準エラー", "stderr", "警告"],
    "signature": "eprint(x)",
    "intro": [
        "コンパイラ組み込みです。<a href=\"print.html\">print</a> と同じ文字列化で、標準エラー出力へ改行つきで出します。"
        "引数は1つだけです。",
    ],
    "sections": [
        ("example", {
            "title": "標準出力と標準エラーは分かれる",
            "code": "eprint(\"warn\")\n<< \"out\"",
            "stdout": "out\n",
            "stderr": "warn\n",
        }),
    ],
    "related": ["print"],
},

# ---------------------------------------------------------------- exit
{
    "slug": "exit",
    "name": "exit",
    "kind": "組み込み",
    "group": "組み込み",
    "summary": "その場でプログラムを終了する",
    "keywords": ["終了", "終了コード", "exit", "打ち切り"],
    "signature": "exit(code: int)",
    "intro": [
        "コンパイラ組み込みです。引数のコードでその場で終了し、以降の文は実行されません。"
        "戻らないため、戻り値の型はありません。引数は <code>int</code> が1つで、省略すると <code>exit(0)</code> と同じです。",
    ],
    "sections": [
        ("example", {
            "title": "途中で終了する",
            "code": "<< \"before\"\nexit(3)\n<< \"after\"",
            "stdout": "before\n",
            "exit": 3,
        }),
    ],
    "related": ["print"],
},

# ---------------------------------------------------------------- min
{
    "slug": "min",
    "name": "min",
    "kind": "組み込み",
    "group": "組み込み",
    "summary": "引数のうち最も小さい値を返す（可変引数）",
    "keywords": ["最小", "最小値", "min", "比較"],
    "signature": "min(a, b, ...)",
    "intro": [
        "prelude の関数ではなく、コンパイラが直接書き換える組み込みです。引数は1個以上で、個数に上限はありません。"
        "実行時に配列は作らないため、ループの中で呼んでもメモリ確保は発生しません。",
        "すべての引数が同じ型で、その型の順序（<code>__lt__</code>）で最も小さいものを返します。"
        "<code>int</code> のほか、<code>str</code>（辞書式）や <code>Pos2</code> / <code>Pos3</code>（成分の辞書式）など、"
        "<code>__lt__</code> を持つ型に使えます。配列メソッドの <code>min()</code> と意味論は同じです。",
        "引数は左から右へ、ちょうど1回ずつ評価されます。型の揃わない引数を混ぜるとコンパイルエラーになります。"
        "同名のユーザー定義関数があれば、そちらが優先されます。",
    ],
    "sections": [
        ("example", {
            "title": "基本",
            "code": "<< min(3, 5)\n<< min(4, 2, 8, 1)\n<< min(\"b\", \"a\", \"c\")",
            "stdout": "3\n1\na\n",
        }),
        ("example", {
            "title": "1個だけでもよい",
            "code": "<< min(7)",
            "stdout": "7\n",
        }),
    ],
    "related": ["max", "abs", "array"],
},

# ---------------------------------------------------------------- max
{
    "slug": "max",
    "name": "max",
    "kind": "組み込み",
    "group": "組み込み",
    "summary": "引数のうち最も大きい値を返す（可変引数）",
    "keywords": ["最大", "最大値", "max", "比較"],
    "signature": "max(a, b, ...)",
    "intro": [
        "prelude の関数ではなく、コンパイラが直接書き換える組み込みです。引数は1個以上で、個数に上限はありません。"
        "実行時に配列は作らないため、ループの中で呼んでもメモリ確保は発生しません。",
        "すべての引数が同じ型で、その型の順序（<code>__lt__</code>）で最も大きいものを返します。"
        "<code>int</code> のほか、<code>str</code>（辞書式）や <code>Pos2</code> / <code>Pos3</code>（成分の辞書式）など、"
        "<code>__lt__</code> を持つ型に使えます。配列メソッドの <code>max()</code> と意味論は同じです。",
        "引数は左から右へ、ちょうど1回ずつ評価されます。型の揃わない引数を混ぜるとコンパイルエラーになります。"
        "同名のユーザー定義関数があれば、そちらが優先されます。",
    ],
    "sections": [
        ("example", {
            "title": "基本",
            "code": "<< max(3, 5)\n<< max(4, 2, 8, 1)\n<< max(\"b\", \"a\", \"c\")",
            "stdout": "5\n8\nc\n",
        }),
    ],
    "related": ["min", "abs", "array"],
},

# ---------------------------------------------------------------- abs
{
    "slug": "abs",
    "name": "abs",
    "kind": "関数",
    "group": "組み込み",
    "summary": "int・inf の絶対値を返す",
    "keywords": ["絶対値", "abs", "数値"],
    "signature": "def abs(x: int) -> int\ndef abs(x: inf) -> inf",
    "intro": [
        "標準ライブラリの関数です。<code>int</code> と <code>inf</code> の絶対値を返します（<code>abs(-INF)</code> は <code>INF</code>）。",
        "最も小さい <code>int</code>（-9223372036854775808）の絶対値は <code>int</code> の範囲に収まらないため未定義です"
        "（そのままオーバーフローします）。",
    ],
    "sections": [
        ("example", {
            "title": "基本",
            "code": "<< abs(-5)\n<< abs(5)\n<< abs(0)\n<< abs(3 - 10)",
            "stdout": "5\n5\n0\n7\n",
        }),
    ],
    "related": ["min", "max", "int"],
},

# ---------------------------------------------------------------- chr
{
    "slug": "chr",
    "name": "chr",
    "kind": "関数",
    "group": "文字",
    "summary": "文字コードから長さ1の文字列を作る",
    "keywords": ["文字コード", "文字", "character", "コード"],
    "signature": "def chr(n: int) -> str",
    "intro": [
        "文字コード（<code>int</code>）から長さ1の <code>str</code> を作ります。"
        "<code>s[i]</code> で1文字を取り出す操作の逆向きです。",
        "定数が 0〜255 の範囲外ならコンパイルエラーです。実行時の値が範囲外なら下位1バイトになります"
        "（300 なら文字コード 44 の文字になります）。",
    ],
    "sections": [
        ("example", {
            "title": "基本",
            "code": "<< chr(65)\n<< chr(97) + chr(98)\n<< \"A\" == chr(65)",
            "stdout": "A\nab\ntrue\n",
        }),
    ],
    "related": ["str", "int"],
},

# ---------------------------------------------------------------- args
{
    "slug": "args",
    "name": "args",
    "kind": "関数",
    "group": "引数とファイル",
    "summary": "コマンドライン引数全体を [str] で返す",
    "keywords": ["コマンドライン引数", "引数", "argv"],
    "signature": "def args() -> [str]",
    "intro": [
        "コマンドライン引数全体を返します。<code>[0]</code> はプログラム名（起動されたときの文字列そのまま）で、"
        "C の <code>argv</code> / Python の <code>sys.argv</code> と同じ並びです。",
    ],
    "sections": [
        ("example", {
            "title": "引数を受け取る",
            "code": "a = args()\n<< a.len\n<< a[1]",
            "argv": ["xyz"],
            "stdout": "2\nxyz\n",
        }),
    ],
    "related": ["read_file", "exit"],
},

# ---------------------------------------------------------------- read_file
{
    "slug": "read_file",
    "name": "read_file",
    "kind": "関数",
    "group": "引数とファイル",
    "summary": "ファイル全体を読んで FileData で返す",
    "keywords": ["ファイル", "読み込み", "file", "読む"],
    "signature": "def read_file(path: str) -> FileData",
    "intro": [
        "ファイル全体を読み、結果を <a href=\"filedata.html\">FileData</a> で返します。"
        "開けて最後まで読めたときだけ <code>ok</code> が真になります。空のファイルは <code>ok</code> が真で "
        "<code>text</code> は空です。読めなかったときは <code>ok</code> が偽で <code>text</code> は空です。",
    ],
    "sections": [
        ("example", {
            "title": "書いてから読む",
            "code": "ok = write_file(\"memo.txt\", \"abc\")\nf = read_file(\"memo.txt\")\n<< ok\n<< f.ok\n<< f.text\ng = read_file(\"nope.txt\")\n<< g.ok\n<< g.text.len",
            "stdout": "true\ntrue\nabc\nfalse\n0\n",
        }),
    ],
    "related": ["filedata", "write_file", "read_str"],
},

# ---------------------------------------------------------------- write_file
{
    "slug": "write_file",
    "name": "write_file",
    "kind": "関数",
    "group": "引数とファイル",
    "summary": "ファイル全体を書き出す。成功したら真",
    "keywords": ["ファイル", "書き込み", "file", "書く"],
    "signature": "def write_file(path: str, text: str) -> bool",
    "intro": [
        "文字列をファイルへ丸ごと書き出します。既存のファイルは置き換えられます。"
        "全部書けて閉じられたら真、失敗したら偽を返します。",
    ],
    "sections": [
        ("example", {
            "title": "書いて読み戻す",
            "code": "ok = write_file(\"memo.txt\", \"abc\")\n<< ok\nf = read_file(\"memo.txt\")\n<< f.text",
            "stdout": "true\nabc\n",
        }),
    ],
    "related": ["filedata", "read_file"],
},

# ---------------------------------------------------------------- read_int
{
    "slug": "read_int",
    "name": "read_int",
    "kind": "関数",
    "group": "入力",
    "summary": "標準入力から整数を1つ読む。in の実体",
    "keywords": ["入力", "整数", "読む", "標準入力", "input"],
    "signature": "def read_int() -> int",
    "intro": [
        "式 <code>in</code> の実体です。先行する空白（スペース・タブ・改行・CR）を読み飛ばし、"
        "符号（<code>-</code>）と数字を読みます。数字でない文字に当たると、そこで止まります（その文字は消費されます）。"
        "数字が無ければ 0 を返します。入力が尽きた後の読み取りは不定です。",
        "入力文の末尾に <code>where(...)</code> または <code>::</code> を付けて、読み取った整数に制約を記入できます。",
    ],
    "sections": [
        ("example", {
            "title": "空白は読み飛ばされる",
            "code": "a = read_int()\nb = read_int()\n<< a + b",
            "stdin": "  10   20\n",
            "stdout": "30\n",
        }),
        ("example", {
            "title": "in と同じもの",
            "code": "a = read_int()\nb = in\n<< a\n<< b",
            "stdin": "42\n-7\n",
            "stdout": "42\n-7\n",
        }),
    ],
    "sugar": [
        ("入力制約 where(...) と ::（糖衣集 §02）", "../sugar.html#sugar-input-constraint"),
        (">> 対象, 対象, ...（糖衣集 §02）", "../sugar.html#sugar-input"),
    ],
    "related": ["read_ints", "read_ints2", "read_token", "int"],
},

# ---------------------------------------------------------------- read_ints
{
    "slug": "read_ints",
    "name": "read_ints",
    "kind": "関数",
    "group": "入力",
    "summary": "整数を n 個読んで [int] にする。整数の in[n] の実体",
    "keywords": ["入力", "整数", "複数", "読む", "標準入力"],
    "signature": "def read_ints(n: int) -> [int]",
    "intro": [
        "整数を読むときの <code>in[n]</code> の実体です。<a href=\"read_int.html\">read_int</a> を n 回繰り返したものと同じです。",
        "個数形 <code>&gt;&gt; a[n] where(all(0 &lt;= v &lt; n for v in a))</code> は、入力配列の全要素に範囲を指定します。",
        "<code>where(0 &lt;= a[i] &lt; n)</code> のように、添字で指定した整数要素にも制約を付けられます。",
    ],
    "sections": [
        ("example", {
            "title": "基本",
            "code": "a = read_ints(4)\n<< a\n<< a.sum()",
            "stdin": "1 2 3 4\n",
            "stdout": "1 2 3 4\n10\n",
        }),
        ("example", {
            "title": "個数形の糖衣で書く",
            "code": ">> n, a[n]\n<< a",
            "stdin": "3\n10 20 30\n",
            "stdout": "10 20 30\n",
        }),
    ],
    "sugar": [
        ("入力制約 where(...) と ::（糖衣集 §02）", "../sugar.html#sugar-input-constraint"),
        (">> 名前[個数]（個数形）（糖衣集 §02）", "../sugar.html#sugar-input-count"),
    ],
    "related": ["read_int", "read_ints2", "read_ints_dec"],
},

# ---------------------------------------------------------------- read_ints2
{
    "slug": "read_ints2",
    "name": "read_ints2",
    "kind": "関数",
    "group": "入力",
    "summary": "整数を h 行 × w 列で読んで [[int]] にする。整数の in[h][w] の実体",
    "keywords": ["入力", "整数", "二次元", "グリッド", "読む"],
    "signature": "def read_ints2(h: int, w: int) -> [[int]]",
    "intro": [
        "整数を読むときの <code>in[h][w]</code> の実体です。各行は独立した配列で、行同士が共有されることはありません。"
        "行の並びは入力の並びのまま（第0成分が行）です。",
    ],
    "sections": [
        ("example", {
            "title": "基本",
            "code": "g = read_ints2(2, 3)\n<< g[0]\n<< g[1]\n<< g",
            "stdin": "1 2 3\n4 5 6\n",
            "stdout": "1 2 3\n4 5 6\n1 2 3\n4 5 6\n",
        }),
    ],
    "sugar": [
        (">> 名前[個数][個数]（個数形）（糖衣集 §02）", "../sugar.html#sugar-input-count"),
    ],
    "related": ["read_ints", "array", "pos2"],
},

# ---------------------------------------------------------------- read_ints_dec
{
    "slug": "read_ints_dec",
    "name": "read_ints_dec",
    "kind": "関数",
    "group": "入力",
    "summary": "整数を n 個読み、各要素から 1 引く",
    "keywords": ["入力", "整数", "1引く", "0始まり", "読む"],
    "signature": "def read_ints_dec(n: int) -> [int]",
    "intro": [
        "糖衣 <code>対象- = in[n]</code> の実体です。1始まりの番号を 0 始まりの添え字へ直すための形で、"
        "<a href=\"read_ints.html\">read_ints</a> で読んだ各要素から 1 を引きます。",
        "入力文 <code>&gt;&gt; a-[n] where(all(0 &lt;= v &lt; n for v in a))</code> では、各要素から 1 を引いた後の値に制約を適用します。",
    ],
    "sections": [
        ("example", {
            "title": "基本",
            "code": "a = read_ints_dec(3)\n<< a",
            "stdin": "1 2 3\n",
            "stdout": "0 1 2\n",
        }),
        ("example", {
            "title": "糖衣で書く",
            "code": "a- = in[3]\n<< a",
            "stdin": "1 2 3\n",
            "stdout": "0 1 2\n",
        }),
    ],
    "sugar": [
        ("入力制約 where(...) と ::（糖衣集 §02）", "../sugar.html#sugar-input-constraint"),
        ("対象- = in[n]（糖衣集 §02）", "../sugar.html#sugar-input-dec"),
    ],
    "related": ["read_ints"],
},

# ---------------------------------------------------------------- read_token
{
    "slug": "read_token",
    "name": "read_token",
    "kind": "関数",
    "group": "入力",
    "summary": "空白区切りのトークンを1つ読む。in<str> の実体",
    "keywords": ["入力", "トークン", "文字列", "読む", "標準入力"],
    "signature": "def read_token() -> str",
    "intro": [
        "式 <code>in&lt;str&gt;</code>（別名 <code>in_str</code>）の実体です。期待型が <code>str</code> の <code>in</code> も同じです。先行する空白（スペース・タブ・改行・CR）を読み飛ばし、"
        "空白に当たるまでの並びを1つのトークンとして読みます。",
    ],
    "sections": [
        ("example", {
            "title": "基本",
            "code": "s = read_token()\nt = in<str>\n<< s\n<< t",
            "stdin": "foo bar\n",
            "stdout": "foo\nbar\n",
        }),
    ],
    "sugar": [
        (">>> 対象, 対象, ...（糖衣集 §02）", "../sugar.html#sugar-input-str"),
    ],
    "related": ["read_tokens", "read_line", "read_int", "str"],
},

# ---------------------------------------------------------------- read_tokens
{
    "slug": "read_tokens",
    "name": "read_tokens",
    "kind": "関数",
    "group": "入力",
    "summary": "トークンを n 個読んで [str] にする。in<str>[n] の実体",
    "keywords": ["入力", "トークン", "文字列", "複数", "読む"],
    "signature": "def read_tokens(n: int) -> [str]",
    "intro": [
        "式 <code>in&lt;str&gt;[n]</code>（別名 <code>in_str[n]</code>）の実体です。<a href=\"read_token.html\">read_token</a> を n 回繰り返したものと同じです。"
        "<code>n</code> が 0 なら空の配列を返します。",
    ],
    "sections": [
        ("example", {
            "title": "基本",
            "code": "t = read_tokens(3)\n<< t\n<< t.len",
            "stdin": "a b c\n",
            "stdout": "a b c\n3\n",
        }),
        ("example", {
            "title": "個数形の糖衣で書く",
            "code": ">>> s[2]\n<< s",
            "stdin": "x y\n",
            "stdout": "x y\n",
        }),
    ],
    "sugar": [
        (">>> 対象（個数形）（糖衣集 §02）", "../sugar.html#sugar-input-count"),
    ],
    "related": ["read_token", "read_ints"],
},

# ---------------------------------------------------------------- read_line
{
    "slug": "read_line",
    "name": "read_line",
    "kind": "関数",
    "group": "入力",
    "summary": "1行をそのまま読む。in_line の実体",
    "keywords": ["入力", "1行", "行", "読む", "標準入力"],
    "signature": "def read_line() -> str",
    "intro": [
        "式 <code>in_line</code> の実体です。現在の位置から行末までをそのまま読みます（行末の改行は含みません）。"
        "先行する空白は読み飛ばしません。"
        "<a href=\"read_int.html\">read_int</a> は数字の直後の区切り文字を1つ消費するため、"
        "整数を読んだ直後の <code>read_line</code> は次の行から始まります。",
    ],
    "sections": [
        ("example", {
            "title": "基本",
            "code": "l = read_line()\nm = in_line\n<< l\n<< m",
            "stdin": "hello world\nnext\n",
            "stdout": "hello world\nnext\n",
        }),
        ("example", {
            "title": "整数を読んだ直後",
            "code": "n = read_int()\nl = read_line()\n<< n\n<< l",
            "stdin": "42\nhello\n",
            "stdout": "42\nhello\n",
        }),
    ],
    "related": ["read_token", "read_str", "str"],
},

# ---------------------------------------------------------------- read_str
{
    "slug": "read_str",
    "name": "read_str",
    "kind": "関数",
    "group": "入力",
    "summary": "標準入力の残りを全部読む",
    "keywords": ["入力", "全部", "残り", "読む", "標準入力"],
    "signature": "def read_str() -> str",
    "intro": [
        "現在の位置から標準入力の終わりまでを、改行も含めて全部読みます。"
        "入力全体を文字列として処理したいときに使います。",
    ],
    "sections": [
        ("example", {
            "title": "残りを全部読む",
            "code": "s = read_str()\nprint_str(s)\n<< s.len",
            "stdin": "ab\ncd\n",
            "stdout": "ab\ncd\n6\n",
        }),
    ],
    "related": ["read_line", "read_file", "str"],
},

# ---------------------------------------------------------------- print_int
{
    "slug": "print_int",
    "name": "print_int",
    "kind": "関数",
    "group": "出力",
    "summary": "整数を標準出力へ出す（改行は付かない）",
    "keywords": ["出力", "整数", "表示", "print"],
    "signature": "def print_int(n: int)",
    "intro": [
        "整数を10進で標準出力へ出します。<strong>改行は付きません</strong>。"
        "もとは prelude 内部の出力補助です。利用者向けの入出力には <a href=\"print.html\">print</a> と <code>in</code> を使ってください。"
        "改行つきで出すには <code>print(x)</code>、改行なしで出すには <code>print(x, end=&quot;&quot;)</code> が使えます。"
        "<code>print_int(x)</code> の後に改行を出すときは <code>print(&quot;&quot;)</code> を続けます。",
    ],
    "sections": [
        ("example", {
            "title": "改行は自分で付ける（通常は print を使う）",
            "code": "print_int(42)\nprint(\"\")\nprint(0 - 7, end=\"\")\nprint(\"\")",
            "stdout": "42\n-7\n",
        }),
    ],
    "related": ["print", "print_str", "int"],
},

# ---------------------------------------------------------------- print_str
{
    "slug": "print_str",
    "name": "print_str",
    "kind": "関数",
    "group": "出力",
    "summary": "文字列をそのまま標準出力へ出す（改行は付かない）",
    "keywords": ["出力", "文字列", "表示", "print"],
    "signature": "def print_str(s: str)",
    "intro": [
        "文字列の文字コードをそのまま標準出力へ書きます。<strong>改行は付きません</strong>。"
        "<code>print</code> の実体（<code>__println</code>）が、文字列化した結果を出すのに使っている補助です。"
        "改行つきで出したいときは <a href=\"print.html\">print</a> を使ってください。",
    ],
    "sections": [
        ("example", {
            "title": "つなげて書く",
            "code": "print_str(\"ab\")\nprint_str(\"cd\")\nputchar(10)",
            "stdout": "abcd\n",
        }),
    ],
    "related": ["print", "print_int", "read_str", "str"],
},

# ---------------------------------------------------------------- print_yn
{
    "slug": "print_yn",
    "name": "print_yn",
    "kind": "関数",
    "group": "出力",
    "summary": "真なら Yes、偽なら No を1行出す。yn の実体",
    "keywords": ["出力", "Yes", "No", "真偽"],
    "signature": "def print_yn(b: bool)",
    "intro": [
        "糖衣 <code>yn 式</code> の実体です。真なら <code>Yes</code>、偽なら <code>No</code> を、改行つきで出します。",
    ],
    "sections": [
        ("example", {
            "title": "基本",
            "code": "print_yn(1 < 2)\nprint_yn(1 > 2)\nyn 3 == 3",
            "stdout": "Yes\nNo\nYes\n",
        }),
    ],
    "sugar": [
        ("yn 式（糖衣集 §01）", "../sugar.html#sugar-yn"),
    ],
    "related": ["print", "bool"],
},

# ---------------------------------------------------------------- zero_int
{
    "slug": "zero_int",
    "name": "zero_int",
    "kind": "関数",
    "group": "初期値ファクトリ",
    "summary": "0 を返す初期値ファクトリ",
    "keywords": ["初期値", "ファクトリ", "0", "既定値"],
    "signature": "def zero_int() -> int",
    "intro": [
        "呼ぶたびに 0 を返す関数です。<a href=\"dict.html\">Dict</a> / "
        "<a href=\"deque.html\">Deque</a> の構築に、既定値ファクトリとして渡します。",
        "<code>Dict</code> の既定値は引数なしの <code>Dict()</code> で同じ値になるため、渡す必要はありません。",
    ],
    "sections": [
        ("example", {
            "title": "Dict には渡さなくても同じ",
            "code": "d: Dict<str, int> = Dict()\n<< d[\"missing\"]",
            "stdout": "0\n",
        }),
    ],
    "related": ["dict", "deque", "zero_bool", "zero_str"],
},

# ---------------------------------------------------------------- zero_bool
{
    "slug": "zero_bool",
    "name": "zero_bool",
    "kind": "関数",
    "group": "初期値ファクトリ",
    "summary": "偽を返す初期値ファクトリ",
    "keywords": ["初期値", "ファクトリ", "偽", "false", "既定値"],
    "signature": "def zero_bool() -> bool",
    "intro": [
        "呼ぶたびに偽を返す関数です。<a href=\"dict.html\">Dict</a> などの構築に、既定値ファクトリとして渡します。",
        "<code>Dict</code> の既定値は引数なしの <code>Dict()</code> で同じ値になるため、渡す必要はありません。",
    ],
    "sections": [
        ("example", {
            "title": "Dict には渡さなくても同じ",
            "code": "d: Dict<str, bool> = Dict()\n<< d[\"x\"]",
            "stdout": "false\n",
        }),
    ],
    "related": ["dict", "zero_int", "bool"],
},

# ---------------------------------------------------------------- zero_str
{
    "slug": "zero_str",
    "name": "zero_str",
    "kind": "関数",
    "group": "初期値ファクトリ",
    "summary": "空文字列を返す初期値ファクトリ",
    "keywords": ["初期値", "ファクトリ", "空文字列", "既定値"],
    "signature": "def zero_str() -> str",
    "intro": [
        "呼ぶたびに空文字列を返す関数です。<a href=\"dict.html\">Dict</a> などの構築に、既定値ファクトリとして渡します。",
        "<code>Dict</code> の既定値は引数なしの <code>Dict()</code> で同じ値になるため、渡す必要はありません。",
    ],
    "sections": [
        ("example", {
            "title": "Dict には渡さなくても同じ",
            "code": "d: Dict<str, str> = Dict()\n<< d[\"x\"].len",
            "stdout": "0\n",
        }),
    ],
    "related": ["dict", "zero_int", "str"],
},

# ---------------------------------------------------------------- zero_pos2
{
    "slug": "zero_pos2",
    "name": "zero_pos2",
    "kind": "関数",
    "group": "初期値ファクトリ",
    "summary": "原点 (0, 0) を返す初期値ファクトリ",
    "keywords": ["初期値", "ファクトリ", "座標", "原点", "既定値"],
    "signature": "def zero_pos2() -> Pos2",
    "intro": [
        "呼ぶたびに原点 <code>(0, 0)</code> を返す関数です。<a href=\"dict.html\">Dict</a> などの構築に、"
        "既定値ファクトリとして渡します。<code>Deque&lt;Pos2&gt;()</code> のような引数なし構築の埋め草にも自動で使われます。",
        "<code>Dict</code> の既定値は引数なしの <code>Dict()</code> で同じ値になるため、渡す必要はありません。",
    ],
    "sections": [
        ("example", {
            "title": "Dict には渡さなくても同じ",
            "code": "d: Dict<str, Pos2> = Dict()\n<< d[\"x\"]",
            "stdout": "0 0\n",
        }),
    ],
    "related": ["pos2", "dict", "zero_pos3"],
},

# ---------------------------------------------------------------- zero_pos3
{
    "slug": "zero_pos3",
    "name": "zero_pos3",
    "kind": "関数",
    "group": "初期値ファクトリ",
    "summary": "原点 (0, 0, 0) を返す初期値ファクトリ",
    "keywords": ["初期値", "ファクトリ", "座標", "原点", "既定値"],
    "signature": "def zero_pos3() -> Pos3",
    "intro": [
        "呼ぶたびに原点 <code>(0, 0, 0)</code> を返す関数です。<a href=\"dict.html\">Dict</a> などの構築に、"
        "既定値ファクトリとして渡します。",
        "<code>Dict</code> の既定値は引数なしの <code>Dict()</code> で同じ値になるため、渡す必要はありません。",
    ],
    "sections": [
        ("example", {
            "title": "Dict には渡さなくても同じ",
            "code": "d: Dict<str, Pos3> = Dict()\n<< d[\"x\"]",
            "stdout": "0 0 0\n",
        }),
    ],
    "related": ["pos3", "dict", "zero_pos2"],
},

# ---------------------------------------------------------------- zero_array
{
    "slug": "zero_array",
    "name": "zero_array",
    "kind": "関数",
    "group": "初期値ファクトリ",
    "summary": "空配列を返す補助関数",
    "keywords": ["初期値", "空配列", "補助", "既定値"],
    "signature": "def zero_array()",
    "intro": [
        "呼ぶたびに新しい空配列を返す補助関数です。主な用途は、型を引数に渡す構築"
        "（<code>Deque([int])</code> など）で要素型が配列のときに、ゼロ値ファクトリとして自動で使われることです。"
        "戻り値の要素型は「不明」で、どの配列型とも緩く一致します。直接使う場合は、"
        "代入先の注釈で要素型を決めてください。",
    ],
    "sections": [
        ("example", {
            "title": "型を引数に渡す構築での使われ方",
            "code": "q = Deque([int])\nq.push_back([1, 2])\n<< q.front()",
            "stdout": "1 2\n",
        }),
        ("example", {
            "title": "直接使う",
            "code": "a = zero_array()\n<< a.len",
            "stdout": "0\n",
        }),
    ],
    "related": ["array", "deque", "zero_int"],
},

# ---------------------------------------------------------------- Option
{
    "slug": "option",
    "name": "Option<T>",
    "kind": "列挙型",
    "group": "基本の型",
    "summary": "値があるかないかを表す列挙型。Some(値) と None",
    "keywords": ["オプション", "option", "Some", "None", "enum", "match", "get"],
    "signature": "enum Option<T>: Some(T) | None",
    "intro": [
        "<code>Some(値)</code> と <code>None</code> の2つのバリアントを持つ標準の列挙型です。"
        "spell には <code>null</code> が無いため、「無い」かもしれない値はこの型で表します。"
        "標準ライブラリでは <a href=\"dict.html\">Dict</a> の <code>get(key)</code> がこの型を返します。",
        "値の取り出しは <code>match</code> で行い、<code>case Some(v):</code> で中身を束縛し、<code>case None:</code> でないときを書きます。"
        "どのバリアントも書かれていない <code>match</code> は「網羅的ではありません」のコンパイルエラーです（<code>case _:</code> で残りをまとめられます）。",
        "自作の列挙型の書き方（<code>enum 名前: A | B(T, ...)</code>）と <code>match</code> は"
        "<a href=\"../reference.html#enum-match\">リファレンス §07</a> にあります。",
    ],
    "sections": [
        ("example", {
            "title": "探索結果を Option で返す",
            "code": "def first_even(a: [int]) -> Option<int>:\n    for x in a:\n        if x % 2 == 0:\n            return Some(x)\n    return None\ndef show(o: Option<int>):\n    match o:\n        case Some(v):\n            print(\"found\", v)\n        case None:\n            print(\"none\")\nshow(first_even([1, 3, 4]))\nshow(first_even([1, 3]))",
            "stdout": "found 4\nnone\n",
        }),
        ("example", {
            "title": "Dict.get の戻り値",
            "code": "d = Dict<str, int>()\nd[\"a\"] = 1\nmatch d.get(\"a\"):\n    case Some(v):\n        << v\n    case None:\n        << \"なし\"\nmatch d.get(\"b\"):\n    case Some(v):\n        << v\n    case None:\n        << \"なし\"",
            "stdout": "1\nなし\n",
        }),
    ],
    "related": ["dict"],
},

# ---------------------------------------------------------------- gcd / lcm
{
    "slug": "gcd",
    "name": "gcd / lcm",
    "kind": "関数",
    "group": "数学と探索",
    "summary": "最大公約数と最小公倍数",
    "keywords": ["最大公約数", "最小公倍数", "gcd", "lcm", "約数", "倍数"],
    "signature": "def gcd(a: int, b: int) -> int\ndef lcm(a: int, b: int) -> int",
    "intro": [
        "<code>gcd</code> は最大公約数を、<code>lcm</code> は最小公倍数を返します。負の引数も受け付け、結果は非負です。"
        "片方が 0 のとき <code>gcd</code> はもう片方の絶対値を返し、<code>gcd(0, 0)</code> は 0 です。"
        "<code>lcm</code> は片方でも 0 なら 0 を返します。",
        "<code>lcm</code> は最大公約数で割ってから掛けることで、中間積の桁あふれを避けます。"
        "数学上の結果が <code>int</code> の範囲外なら未定義です。",
        "<code>gcd</code> は <a href=\"segtree.html\">SegTree</a> の演算としてそのまま渡せます。",
    ],
    "sections": [
        ("example", {
            "title": "負数・ゼロ・大きい整数",
            "code": "<< gcd(-18, 24)\n<< gcd(0, 0)\n<< lcm(-18, 24)\n<< lcm(18, 0)\n<< lcm(4000000000, -6000000000)",
            "stdout": "6\n0\n72\n0\n12000000000\n",
        }),
    ],
    "related": ["ceil_div", "segtree", "int"],
},

# ---------------------------------------------------------------- ceil_div
{
    "slug": "ceil_div",
    "name": "ceil_div",
    "kind": "関数",
    "group": "数学と探索",
    "summary": "切り上げ除算。商を正の無限大方向に丸める",
    "keywords": ["切り上げ", "除算", "天井", "ceil", "割り算"],
    "signature": "def ceil_div(a: int, b: int) -> int",
    "intro": [
        "<code>a</code> を <code>b</code> で割った商を、正の無限大方向に丸めて返します。"
        "通常の <code>a / b</code> は床除算（負の無限大方向）なので、切り上げが要る場面ではこちらを使います。"
        "<code>b</code> は 0 以外にしてください（0 での除算は <code>int</code> の除算と同じエラーです）。",
    ],
    "sections": [
        ("example", {
            "title": "正負の組み合わせ",
            "code": "<< ceil_div(7, 2)\n<< ceil_div(6, 3)\n<< ceil_div(-7, 2)\n<< ceil_div(7, -2)",
            "stdout": "4\n2\n-3\n-3\n",
        }),
    ],
    "related": ["gcd", "int"],
},

# ---------------------------------------------------------------- first_true / last_true
{
    "slug": "first_true",
    "name": "first_true / last_true",
    "kind": "関数",
    "group": "数学と探索",
    "summary": "整数の範囲上の二分探索。述語が真になる最小・最大の整数を返す",
    "keywords": ["二分探索", "binary search", "first_true", "last_true", "単調", "lower_bound"],
    "signature": "def first_true(r: Range, pred: fn(int) -> bool) -> int\ndef last_true(r: Range, pred: fn(int) -> bool) -> int",
    "intro": [
        "範囲 <code>l..r</code>（半開区間 [l, r)）または <code>l..=r</code>（閉区間 [l, r]）の上で述語 <code>pred</code> を二分探索し、"
        "真になる最小（<code>first_true</code>）・最大（<code>last_true</code>）の整数を返します。"
        "<code>Range</code> 型の変数も渡せます。",
        "<code>first_true</code> は <code>false ... false, true ... true</code>、"
        "<code>last_true</code> は <code>true ... true, false ... false</code> の単調性を前提とします。"
        "どちらも昇順の範囲として扱い、空の範囲（<code>l..r</code> で <code>l &gt;= r</code>、<code>l..=r</code> で <code>l &gt; r</code>）では"
        "<code>pred</code> を呼ばずに番兵値を返します。",
    ],
    "sections": [
        ("table", ["関数", "見つかったとき", "範囲内に真が無い（空範囲を含む）とき"], [
            ["<code>first_true(l..r, pred)</code>", "<code>pred(x)</code> が真になる最小の <code>x</code>（<code>l &lt;= x &lt; r</code>）", "<code>r</code>"],
            ["<code>first_true(l..=r, pred)</code>", "<code>pred(x)</code> が真になる最小の <code>x</code>（<code>l &lt;= x &lt;= r</code>）", "<code>r + 1</code>"],
            ["<code>last_true(l..r, pred)</code> / <code>last_true(l..=r, pred)</code>", "<code>pred(x)</code> が真になる最大の <code>x</code>", "<code>l - 1</code>"],
        ]),
        ("p", "中点計算はビット演算で行い、負の範囲や <code>10**18</code> 級の範囲でも桁あふれしません"
              "（ただし <code>r == 2^63 - 1</code> で全偽の <code>r + 1</code>、<code>l == -2^63</code> で全偽の <code>l - 1</code> は 64 ビット整数の端で回り込みます）。"),
        ("example", {
            "title": "配列の境界と平方根",
            "code": "a = [1, 3, 3, 5, 8]\n<< first_true(0..a.len, i => a[i] >= 3)\n<< first_true(0..a.len, i => a[i] >= 99)\n<< last_true(0..=10, _ * _ <= 50)\n<< last_true(1..=10, _ * _ <= 0)",
            "stdout": "1\n5\n7\n0\n",
        }),
    ],
    "related": ["range", "array"],
},

# ---------------------------------------------------------------- DIR4 / DIR8
{
    "slug": "dir4",
    "name": "DIR4 / DIR8",
    "kind": "定数",
    "group": "座標と範囲",
    "summary": "グリッド移動の方向定数。上下左右の4方向と、斜めを含む8方向",
    "keywords": ["方向", "グリッド", "4方向", "8方向", "隣接", "DIR4", "DIR8", "dx", "dy"],
    "signature": "DIR4: [Pos2]\nDIR8: [Pos2]",
    "intro": [
        "グリッド走査のための、移動方向を集めた <code>[Pos2]</code> の定数です。第0成分が行方向（下が +）、"
        "第1成分が列方向（右が +）で、どちらも <code>{1, 0}</code> から反時計回り（画面上の見た目）に並びます。",
        "<code>DIR4</code> は上下左右の4方向 <code>[{1, 0}, {0, 1}, {-1, 0}, {0, -1}]</code>、"
        "<code>DIR8</code> は斜めを含む8方向 "
        "<code>[{1, 0}, {1, 1}, {0, 1}, {-1, 1}, {-1, 0}, {-1, -1}, {0, -1}, {1, -1}]</code> です。",
        "配列は値セマンティクスなので、<code>d = DIR4</code> で束縛したコピーを書き換えても定数そのものは汚れません。"
        "予約語ではないため、同じ型のグローバル変数で上書きしたり、ローカル変数で影にしたりもできます。",
        "定数そのものへの添え字代入は、通常のグローバル変数と同じく、自分のプログラム内では効きます。",
    ],
    "sections": [
        ("example", {
            "title": "セル (1, 1) の4隣接",
            "code": "y = 1\nx = 1\nfor d in DIR4 {\n    << y + d[0] x + d[1]\n}",
            "stdout": "2 1\n1 2\n0 1\n1 0\n",
        }),
    ],
    "related": ["pos2", "array"],
},

# ---------------------------------------------------------------- zero_inf
{
    "slug": "zero_inf",
    "name": "zero_inf",
    "kind": "関数",
    "group": "初期値ファクトリ",
    "summary": "inf 型の 0 を返す初期値ファクトリ",
    "keywords": ["初期値", "ファクトリ", "inf", "既定値"],
    "signature": "def zero_inf() -> inf",
    "intro": [
        "呼ぶたびに <code>inf</code> 型の 0 を返す関数です。<a href=\"dict.html\">Dict</a> / "
        "<a href=\"deque.html\">Deque</a> の構築に、既定値ファクトリとして渡します。"
        "<code>Dict&lt;K, inf&gt;()</code> の既定値は引数なしでも同じ 0 になります。",
    ],
    "sections": [
        ("example", {
            "title": "Dict の既定値",
            "code": "d: Dict<int, inf> = Dict(zero_inf)\n<< d[1]\n<< zero_inf()",
            "stdout": "0\n0\n",
        }),
    ],
    "related": ["dict", "deque", "zero_int", "zero_float"],
},

# ---------------------------------------------------------------- zero_float
{
    "slug": "zero_float",
    "name": "zero_float",
    "kind": "関数",
    "group": "初期値ファクトリ",
    "summary": "float 型の 0.0 を返す初期値ファクトリ",
    "keywords": ["初期値", "ファクトリ", "float", "浮動小数点", "既定値"],
    "signature": "def zero_float() -> float",
    "intro": [
        "呼ぶたびに <code>float</code> 型の 0.0 を返す関数です。<a href=\"dict.html\">Dict</a> / "
        "<a href=\"deque.html\">Deque</a> の構築に、既定値ファクトリとして渡します。"
        "<code>Dict&lt;K, float&gt;()</code> の既定値は引数なしでも同じ値になります。",
    ],
    "sections": [
        ("example", {
            "title": "Dict の既定値",
            "code": "e: Dict<int, float> = Dict(zero_float)\n<< e[1]\n<< e.len",
            "stdout": "0\n0\n",
        }),
    ],
    "related": ["dict", "deque", "zero_int", "zero_inf"],
},
]


# 各ページから言語仕様へ戻るリンク。slug → (reference.html の id, 表示名)
_COLLECTIONS = ("s11", "§11 コレクション")
_INPUT = ("search-入力", "§13 入力")
_OUTPUT = ("search-出力", "§13 出力")
_FILES = ("search-コマンドライン引数とファイル", "§13 コマンドライン引数とファイル")
_ORDERED = ("search-orderedset-orderedmap-昇順に保つ集合と辞書", "§11 OrderedSet / OrderedMap")
_RANGES = ("search-segtree-lazysegtree-dsu", "§11 SegTree / LazySegTree / SegTreeBeats / DSU")
_MODINT = ("search-mint99-mint17-frac-剰余と有理数", "§11 剰余と有理数")
_POS = ("search-pos2-pos3-座標", "§11 座標")
_MIN_MAX = ("min-max-abs", "§05 min / max / abs")

REFERENCE = {
    "int": ("search-int", "§09 int"),
    "bool": ("search-bool", "§09 bool"),
    "str": ("search-str", "§09 str"),
    "chr": ("search-str", "§09 str"),
    "array": ("search-配列-t", "§09 配列"),
    "range": ("search-range", "§10 Range"),
    "iota": ("search-連番の配列-to_array-iota", "§10 連番の配列"),
    "first_true": ("search-二分探索-first_true-last_true", "§10 二分探索"),
    "dict": ("search-dict-k-v-辞書", "§11 Dict"),
    "deque": ("search-deque-t-両端キュー", "§11 Deque"),
    "set": ("search-set-t-集合", "§11 Set"),
    "orderedset": _ORDERED,
    "orderedmap": _ORDERED,
    "heap": ("search-heap-t-優先度付きキュー", "§11 Heap"),
    "segtree": _RANGES,
    "lazysegtree": _RANGES,
    "dsu": _RANGES,
    "segtreebeats": _RANGES,
    "perms": ("search-順列の全列挙-perms-next_perm", "§10 順列の全列挙"),
    "compress": ("search-compress", "§11 座標圧縮"),
    "modint": _MODINT,
    "mint99": _MODINT,
    "mint17": _MODINT,
    "frac": _MODINT,
    "filedata": ("search-filedata-read_file-の結果", "§11 FileData"),
    "pos2": _POS,
    "pos3": _POS,
    "dir4": ("search-dir4-dir8-方向定数", "§11 方向定数"),
    "option": ("enum-match", "§07 enum と match"),
    "gcd": ("gcd-lcm", "§05 gcd と lcm"),
    "ceil_div": ("ceil-div", "§05 ceil_div"),
    "min": _MIN_MAX,
    "max": _MIN_MAX,
    "abs": _MIN_MAX,
    "print": _OUTPUT,
    "eprint": _OUTPUT,
    "print_int": _OUTPUT,
    "print_str": _OUTPUT,
    "print_yn": _INPUT,
    "read_int": _INPUT,
    "read_ints": _INPUT,
    "read_ints2": _INPUT,
    "read_ints_dec": _INPUT,
    "read_token": _INPUT,
    "read_str": _INPUT,
    "read_tokens": _INPUT,
    "read_line": _INPUT,
    "args": _FILES,
    "read_file": _FILES,
    "write_file": _FILES,
    "exit": _FILES,
    "zero_int": _COLLECTIONS,
    "zero_bool": _COLLECTIONS,
    "zero_str": _COLLECTIONS,
    "zero_float": ("search-float", "§09 float"),
    "zero_inf": ("search-inf", "§09 inf"),
    "zero_pos2": _POS,
    "zero_pos3": _POS,
    "zero_mint99": _MODINT,
    "zero_mint17": _MODINT,
    "zero_frac": _MODINT,
}
