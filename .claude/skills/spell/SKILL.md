---
name: spell
description: spell 言語（拡張子 .sp）のプログラムを書く・直す・読むときに使う。spell は Python に似た見た目のコンパイル言語だが、値セマンティクス・rw 宣言・型付き入力・昇順のみの範囲などが Python と違うため、.sp を編集する前、競技プログラミングを spell で解く前に必ず読む。
---

# spell の書き方

spell は Python 風の文法を持つ、静的型・ネイティブコンパイルの言語。
優先順位は「実行速度 > 書き心地 > コンパイラの小ささ」。null は無い。
**Python の知識や記憶で推測して書かないこと。** ここに無いメソッドや構文は、
「調べ方」で実在を確かめてから使う。

詳細は必要になったら読む:

- [references/collections.md](references/collections.md) — 文字列、Dict、Set、順序つき集合・辞書、Deque、Heap、セグメント木、DSU、剰余・分数、座標
- [references/types.md](references/types.md) — クラス、value class、enum / match、ラムダ、ローカル関数、memo
- [references/contest.md](references/contest.md) — 競プロの定型（BFS、ダイクストラ、複数テストケース、入力制約）と糖衣

## 実行と調べ方

```sh
nix develop -c make -C src      # コンパイラのビルド（src/spell ができる）
spell main.sp                   # コンパイルしてすぐ実行（debug 有効、制限時間 5 秒）
spell --timeout 2 main.sp < in.txt
spell main.sp -o main           # 実行ファイルだけを出力（submit モード。中間ファイルは残らない）
spell --submit -S main.sp       # 小さくした提出用の main.ll を出力（AtCoder にはこれを提出）
spell -S main.sp                # 読める形の main.ll を出力（-S -o main でも main.ll）
spell --backend=asm -S main.sp  # main.s を出力（従来の x86-64 アセンブリ。提出は nasm2gas.py で変換）
spell --complexity main.sp      # 計算量と AtCoder 向けの目安を表示
```

`spell` はビルドした場所（`src/`）か `nix build` の `result/bin` にあるものをそのまま使う
（`prelude.sp`・`std/`・`runtime.ll`・後処理器を実行ファイル相対で読む）。
コンパイルには `clang` と `lld` が要る。`src/spell` を直接使うときは `nix develop` の中で実行する
（`nix build` の `result/bin` は同梱している）。
コンパイルエラーは日本語で、位置つきで最初の 1 件が出る。直し方が書かれていることが多い。

調べ方（spell のリポジトリ内のパス。MCP サーバー `tools/mcp/` でも検索できる）:

- `src/std/*.sp` — 組み込み型・関数の実装。挙動の正本（`src/prelude.sp` はこれらの import のみ）
- `docs/lib/<名前>.html` — 型・関数ごとのリファレンス
- `docs/reference.html` — 言語仕様（文法、スコープ、入出力）、`docs/sugar.html` — 糖衣の一覧、`docs/cli.html` — 実行・提出・計算量の見積もり
- `docs/language-design.md` は設計メモで、未実装や旧仕様を含む。検索対象に含めない

## Python との違い（先に読む）

| Python の書き方 | spell では |
|---|---|
| `len(a)`, `sorted(a)`, `sum(a)` | `a.len`, `a.sorted`, `a.sum`（メソッドチェーンで書く） |
| `a.index(x)`, `a.reverse()` | `a.find_if(_ == x)`, `a.rev`（コピー） |
| `str(x)`, `int(s)` | `f"{x}"`, `s.to_int` |
| `ord(c)`, `chr(n)` | `c - "\0"`, `chr(n)` |
| `//`（切り捨て） | `/` が床除算。`//` は有理数 `frac` を作る演算子 |
| `None` | 無い（`INF`、`-1`、`Option` を使う） |
| `b = a` で配列や辞書を共有 | **ディープコピー**になる |
| 引数の配列を書き換える | 引数に `rw` が必要（無印は読み取り専用） |
| `global x` / `nonlocal x` | 関数の先頭に `rw x` |
| `range(3, 0, -1)` | `(1..=3).rev`。範囲は昇順のみ |
| `for x in a: x = ...` は a に無影響 | **a の要素へ書き戻る** |
| `if __name__ == ...: main()` | `def main()` は自動で呼ばれる。**自分で呼ばない** |

## 基本構文

ブロックは `:` ＋インデントでも `{ }` でも書ける。`;` は省略可。
コメントは `#` と `/* */`。型注釈は任意（クラスのフィールドは必須）。

```spell
def classify(n: int) -> str:
    if n % 15 == 0:
        return "FizzBuzz"
    elif n % 3 == 0:
        return "Fizz"
    elif n % 5 == 0:
        return "Buzz"
    return f"{n}"

for i in 1..=5:
    print(classify(i))

x = 0
while x < 10:
    x += 3
print(x, 0 < x < 20, -7 / 2, -7 % 2, 2 ** 10)
print(x if x > 0 else -x, not x == 12 and true)
```

```text
1
2
Fizz
4
Buzz
12 true -4 1 1024
12 false
```

- `for i in n:` は 0 から n-1（`range(n)` は書かない）。`a..b` は半開、`a..=b` は終端込み
- `break` / `continue`、`for ... else` がある。`while` に `else` は無い。`break 2` で 2 段抜ける
- C 形式 `for (i = 0; i < n; i++):`（括弧の中を `;` で区切る。各部分は省略可）も書ける。`continue` は update を実行してから条件へ戻り、`break` は実行しない。init の新しい変数はループの外へ出ない。`else` は付けられない
- bit 全探索: `for mask in 1 << n:` の中で `for i in mask.bits:`（立っている bit の位置を昇順）・`for sub in mask.submasks:`（サブマスクを昇順、0 と mask 自身を含む）は配列を作らない。`x.popcount` / `x.ctz`（0 は 64）/ `x.bit(i)` / `x.bools(n)`、リテラル `0b1011` / `0xff`。詳細は contest.md
- `!` `&&` `||` と `not` `and` `or` は同じもの。`not` の優先順位は Python と同じ
- 基本の型: `int`（64 ビット）、`inf`、`float`、`bool`、`str`、`[T]`、タプル `(T, U)`
- 識別子に使えない語: `def class if elif else while for break continue return in in_str in_line yn fn`。
  `and` `or` `not`、`T` / `F`（`true` / `false`）、`INF` も変数名にしない
- 整数のあふれと 0 除算は、手元の実行では位置つきで停止し、submit モードでは未定義。
  意図して巻き戻す計算は `+%` `-%` `*%`

### 範囲は昇順のみ

```spell
n = 3
for i in n..0:
    print("never")
for i in (0..n).rev:
    print(i)
for i in (0..7).step(3):
    print(i)
```

```text
2
1
0
0
3
6
```

`a..b` は a >= b なら空。定数の逆順（`3..0`）はコンパイルエラー。

```spell-error
for i in 3..0:
    print(i)
```

```text
降順の範囲
```

### 変数のスコープと rw

- `x = v` は、同じ関数内（外側のブロックを含む）の `x` を更新し、無ければ現在のブロックに作る。
  `if` や `for` の中で初めて作った変数は外から見えない
- `x := v`（型を付けるなら `x: int = v`）は必ず新しい変数
- 関数の外の変数は読める。**書き換えるには関数の先頭で `rw 名前` を宣言する。**
  `rw` が無い `x = v` は手元に新しい変数を作り、`x += 1` や `a[i] = v` はコンパイルエラー

```spell
total = 0
seen = [false] * 3

def shadow():
    total = 100

def update():
    rw total, seen
    total += 1
    seen[0] = true

shadow()
update()
print(total, seen)

def solve(n: int):
    cnt = 0
    def dfs(v: int):
        rw cnt
        cnt += 1
        if v + 1 < n:
            dfs(v + 1)
    dfs(0)
    print(cnt)

solve(3)
```

```text
1 true false false
3
```

`rw` で関数のローカルを借りた内側の関数は、呼び出すことだけができる（返す・渡す・保存はできない）。
トップレベルの文は `rw` なしでグローバルを書き換えられる。

```spell-error
total = 0
def add():
    total += 1
add()
```

```text
外の変数`total`は書き換えられません
```

## 入出力

| 形 | 意味 |
|---|---|
| `n = in` | 整数 1 個（期待型が無い `in` は整数） |
| `a = in[n]` / `g = in[h][w]` | `[int]` / `[[int]]` |
| `a- = in[n]` | 読んで各要素から 1 を引く |
| `n, m = in` | 整数を順に読む |
| `s = in<str>` / `v = in<str>[n]` | 空白区切りのトークン（`in_str` は別名） |
| `s: str = in` / `a: [(str, int)] = in[n]` | 入れ先の型に従って読む |
| `for u, v, c in in<(int, int, int)>[m]:` | 型を式の中に書く |
| `line = in_line` | 1 行（改行は含まない） |
| `print(a, b, sep=" ", end="\n")` | 出力。引数は 1 個以上（空行は `print("")`） |
| `yn cond` | `Yes` / `No` |
| `eprint(x)` | 標準エラーへ 1 個 |
| `debug(a, b)` | 式と値を構造つきで標準エラーへ。submit モードでは文ごと消える |

- 期待型は `in` がそのまま入る場所だけに効く（`in + 1` の `in` は整数）。`float` と混ざる `in` は `in<float>` と書く
- 読める型: `int` `inf` `float` `str`、タプル、`value class`（フィールド順）、`def __read__() -> 型` を持つクラス。
  `Dict` などのコンテナは読めない

```spell
n, q = in
a = in[n]
grid = in<str>[2]
edges = in<(int, int)>[q]
w: float = in
print(a.sum, a.max)
for row in grid:
    print(row)
for u, v in edges:
    print(u - 1, v - 1)
yn n == 3
print(w * 2.0)
```

```input
3 2
5 1 4
.#.
...
1 2
2 3
1.25
```

```text
10 5
.#.
...
0 1
1 2
Yes
2.5
```

`print` は配列を空白区切り、二次元配列を行ごとに出す。`[[str]]` の行を詰めるなら `"".join(row)`。
`print` に渡せないもの（`Dict` `Set` `Range` など）も `debug` なら表示できる。

```spell
g = [[1, 2], [3, 4]]
print(g)
print([1, 2], "x", true, sep=",")
x = 3
debug(x, x * 2)
```

```text
1 2
3 4
1 2,x,true
```

## 配列とメソッドチェーン

処理はメソッドチェーンで書くのが基本（明確で短く、速い）。
値を変えない引数なしメソッドは括弧を省略できる: `len` `rev` `sorted` `unique` `cumsum` `sum` `min` `max` `any` `all`。
配列を変える `sort()` `pop()` などは括弧が必須で、`sort()` は値を返さない（チェーンには `sorted`）。

```spell
a = [3, 1, 4, 1]
a.append(5)
a <- 9
print(a.len, a[-1], a[1:3], a.rev)
print(a.sum, a.min, a.max, a.count(1), 4 in a)
print(a.filter(_ > 1).map(_ * 10).sorted.rev)
print(a.unique.sorted.cumsum)
print(a.map(_ % 2 == 0).any, a.all(_ > 0), a.count_if(_ > 3), a.find_if(_ == 4))
print(a.sorted_by(-_))
print([x * x for x in a if x % 2 == 1].sum)
print(a.sum(1..3))
a.sort()
print(a, a.pop(), a.len)
for i, x in a.enum:
    if i < 2:
        print(i, x)
for x, y in zip(a, [7, 8]):
    print(x, y)
```

```text
6 9 1 4 9 5 1 4 1 3
23 1 9 2 true
90 50 40 30
1 4 8 13 22
true true 3 2
9 5 4 3 1 1
117
5
1 1 3 4 5 9 9 5
0 1
1 1
1 7
1 8
```

- 生成: `[0] * n` / `[0; n]`、連番は `iota(n)` / `iota(l, r)` か `(0..n).rev.to_array`、`[[0] * w for _ in h]` / `[[0] * w] * h`（行は独立）、空は `a: [int] = []`
- `map` `filter` `count_if` `find_if`（無ければ -1）`any(pred)` `all(pred)` `sorted_by` `sorted_with` `min_by` `max_by` は関数を取る。
  `_ * 2`、`_1 + _2`、`x => ...`、関数名のどれでも渡せる。`scan(f)` は累積
- `map` `filter` `count_if` `any` `all` `sum` は (添え字, 要素) を受ける 2 引数の関数も取る（`a.filter((i, x) => i % 2 == 0)`、`a.map(_1 * _2)`）。`_1` だけの式は 1 引数扱いで、要素を指す
- 順列の全探索は `for p in perms(n):` / `for p in a.perms:`（辞書順、重複なし）。その場で進めるなら `a.next_perm()` / `a.prev_perm()`（最後なら false）
- 進数変換は `x.digits(b)` / `x.digits(b, len)` / `ds.from_digits(b)`（上位の桁が先頭）と `x.to_base(b)` / `s.from_base(b)`（2〜36 進）
- `sum` は空配列で 0。空の `min` / `max` は実行時エラー
- 変換して足すなら `a.sum(_ * _)` / `a.sum(f)`（中間配列を作らない。`map(f).sum` より短い）
- `sort()` は不安定。順序を保つなら `sort_by(key)` / `sort_with(cmp)`（`cmp` は「a が厳密に前なら true」）
- 複数キーはタプル: `a.sort_by(p => (p[1], p[0]))`
- `a.sum(l..r)` は `[int]` の区間和（累積和が自動でキャッシュされる）
- 二分探索は `first_true(0..n, i => a[i] >= v)`（無ければ n）、`last_true(範囲, 述語)`（無ければ下端-1）

## 値セマンティクスと借用

配列、`str`、タプル、`value class`（`Dict` `Set` `OrderedSet` `OrderedMap` `Deque` `Heap` を含む）は**値**。
代入、引数、戻り値、格納のたびにディープコピーされる。通常の `class` のインスタンスは参照。

- 無印の引数は読み取り専用（要素の書き換えや `append` はコンパイルエラー）
- `rw a`（記号形 `&a`）— 複製せず借りて、呼び出し元を書き換える
- `ro a`（記号形 `$a`）— 複製せず読み取り専用で借りる。大きな配列や辞書はこれ
- 手元のコピーを変えたいときは `a := a`

```spell
def bump(rw a: [int]):
    a[0] += 1

def total(ro a: [int]) -> int:
    return a.sum

def local_sorted(a: [int]) -> [int]:
    a := a
    a.sort()
    return a

def register(rw d: Dict<str, int>):
    d["k"] = 1

g = [[2, 1], [0, 0]]
row = g[0]
row[0] = 7
print(g[0], row)
bump(g[1])
print(g[1], total(g[1]))
print(local_sorted(g[0]), g[0])
d = Dict<str, int>()
e = d
register(d)
print(d.len, e.len)
```

```text
2 1 7 1
1 0 1
1 2 2 1
1 0
```

## 関数

- 引数は 32 個まで。値を返す関数は全経路に `return` が必要（末尾の式は返り値にならない）
- 複数の値はタプル: `return (lo, hi)` → `lo, hi = f(a)`
- 戻り値の型は推論されるが、再帰する関数には `-> int` などを書く
- 注釈の無い引数を持つ関数は、呼び出しの型ごとに実体化される

## よくある罠

### ループ変数への代入は書き戻る

```spell
a = [1, 2, 3]
for x in a:
    x *= 10
print(a)
g = [[1, 2], [3, 4]]
for r in g:
    r[0] = 0
print(g)
```

```text
10 20 30
0 2
0 4
```

値を作業用に変えたいときは `y := x`。範囲や `Dict` の反復で代入するとコンパイルエラー。

### その他

- `def main()` はトップレベルの文の後で自動実行される。`main()` と書くとスタックあふれで落ちる
- 添字は `-n` から `n-1`。**`a[i-1]` は i = 0 で末尾を読んでエラーにならない**
- 範囲を調べるには `a?[i]`（範囲内なら true）、`a?[i][j] == v`（範囲外なら false。`!=` も false）
- スライス `a[l:r]` はコピー。範囲外は端に丸まる。ステップ `a[::k]` は無い
- `int` の配列に `INF` は入らない。到達不能を持つ DP は `[INF] * n`（`[inf]`）で作る
- ラムダは外のローカルを作成時点のコピーで捕捉し、書き換えられない

## 書き終えたら

1. `spell main.sp < sample.txt` でサンプルと出力を比べる
2. n = 0, 1 や最大値など端の入力を試す（空配列の `max`、負の添字）
3. 通らないときは `debug` で途中の値を見る
