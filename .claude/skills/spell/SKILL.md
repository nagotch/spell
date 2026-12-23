---
name: spell
description: spell 言語（拡張子 .sp）のプログラムを書く・直す・読むときに使う。spell は Python に似た見た目のコンパイル言語だが、値セマンティクス・ブロックスコープ・グローバル代入・範囲の向きなどが Python と違うため、.sp を編集する前、競技プログラミングを spell で解く前に必ず読む。
---

# spell の書き方

spell は Python 風の文法を持つ、静的型・ネイティブコンパイルの言語。
優先順位は「実行速度 > 書き心地 > コンパイラの小ささ」。
**Python の知識で推測して書かないこと。** ここに無いメソッドや構文は、
下の「調べ方」で実在を確かめてから使う。

## 実行と調べ方

```sh
nix develop -c make -C src      # コンパイラのビルド（src/spell ができる）
spell main.sp                   # コンパイルしてすぐ実行（debug 有効、制限時間 5 秒）
spell --timeout 2 main.sp < in.txt
spell main.sp -o main           # 実行ファイルと main.s を出力（submit モード）
spell -S -o main main.sp        # main.s だけ出力（提出用アセンブリ）
spell --complexity main.sp      # 計算量と AtCoder 向けの目安を表示
```

`prelude.sp` と後処理器 `asm-post` は実行ファイル相対で読まれるので、`spell` はビルドした場所か
`nix build` の `result/bin` にあるものをそのまま使う。
コンパイルエラーは日本語で、位置つきで最初の 1 件が出る。

調べ方（spell のリポジトリ内のパス）:

- `src/std/*.sp` — 組み込み型・関数の実装。挙動の正本（`src/prelude.sp` はこれらの import のみ）
- `docs/lib/<名前>.html` — 型・関数ごとのリファレンス
- `docs/reference.html` — 言語全体の仕様、`docs/sugar.html` — 糖衣の一覧
- `docs/language-design.md` は設計メモ。書き方を検索するときは対象に含めない

## Python との違い（先に読む）

| Python の書き方 | spell では |
|---|---|
| `len(a)`, `sorted(a)`, `sum(a)` | `a.len`, `a.sorted()`, `a.sum()` |
| `a.pop()`, `a.index(x)`, `a.reverse()` | `a.pop()` は末尾を取り出す。`index` / `reverse` は無く、位置は `a.find_if(_ == x)`、逆順は `a.rev`（コピー） |
| `str(x)`, `int(s)` | `f"{x}"`（または `x.__str__()`）, `s.to_int()` |
| `ord(c)`, `chr(n)` | `c - "\0"`, `chr(n)` |
| `//`（切り捨て） | `/` が床除算。`//` は有理数 `frac` を作る演算子 |
| 浮動小数点数 `1.5`, `float` | `float`（64 ビット）がある |
| `None` | 無い（`-1` や `INF` などで表す） |
| `float("inf")` | `INF`（型は `inf`） |
| `pass` | `:` 形の空のブロックに書ける。`{ }` でもよい |
| `print()` | 引数が 1 個以上必要。空行は `print("")` |
| `b = a` で配列を共有 | **ディープコピー**になる |
| 関数内の代入はローカル | 同名のグローバルがあれば**グローバルを書き換える** |
| `for x in a: x = ...` は a に無影響 | **a の要素へ書き戻る** |
| `range(a, b)` は a >= b で空 | `a..b` は a > b で**降順に回る** |
| `for k, v in d.items():` | `for k in d:` として `d[k]` を読む |
| `if __name__ == ...: main()` | `def main()` は自動で呼ばれる。**自分で呼ばない** |

## 基本構文

ブロックは `:` ＋インデント（以下の例の形）でも `{ }` でも書ける。`;` は省略可。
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
- `!`, `&&`, `||` と `not`, `and`, `or` は同じもの。`!` は強く結ぶが `not` は Python と同じ優先順位（`not a == b` は `!(a == b)`）
- 組み込みの型は `int`（64 ビット、あふれは巻き戻る）、`inf`、`bool`、`str`、`[T]`、タプル `(T, U)`
- 予約語: `def class if elif else while for break continue return in in_str in_line yn fn and or not`。
  `T` / `F` は `true` / `false` の短縮形なので変数名にしない。`INF` もリテラル

### 変数のスコープ

`x = v` は、外側（グローバルを含む）に `x` があればそれを更新し、無ければ
現在のブロックに作る。ブロック内で作った変数は外から見えない。
必ず新しい変数にしたいときは `x := v`（型を付けるなら `x: int = v`）。

```spell
total = 0
def add_wrong():
    total = 100

def add_local():
    total := 5
    print(total)

add_wrong()
add_local()
print(total)
```

```text
5
100
```

```spell-error
if true:
    y = 1
print(y)
```

```text
そのブロックの外からは見えません
```

後で使う変数はブロックの手前で初期化する。再帰する関数の作業変数が
グローバルと同名だと呼び出し間で共有されて壊れるので、`main` か関数の中に
状態を閉じるか、`:=` で宣言する。

## 入出力

| 正規の形 | 意味 |
|---|---|
| `n = in` | 整数 1 個（期待型が無い `in` は整数） |
| `a = in[n]` | 整数 n 個の `[int]` |
| `g = in[h][w]` | h×w の `[[int]]` |
| `a- = in[n]` | 読んで各要素から 1 を引く |
| `n, m = in` | 整数を順に読む |
| `s = in<str>` / `v = in<str>[n]` | 空白区切りのトークン（1 個 / n 個）。`in_str` は別名 |
| `s: str = in` / `a: [(str, int)] = in[n]` | 入れ先の型に従って読む（`float`、タプル、`value class` は宣言順） |
| `for u, v, c in in<(int, int, int)>[m]:` | 型を式の中に書く |
| `line = in_line` | 1 行（改行は含まない） |
| `print(a, b)` | 空白区切りで 1 行 |
| `print(a, b, sep="", end="")` | 区切りと末尾を指定 |
| `yn cond` | `Yes` / `No` を出力 |
| `eprint(x)` / `debug(x)` | 標準エラーへ（`debug` は提出モードで消える） |

型の指定が要る所:

- 期待型は `in` が直接入る場所だけに効く。`in + 1` は整数。`x * in`、`x += in`、`float(in)` のように float と混ざる `in` はコンパイルエラー（`in<float>` と書く）
- 読めない型: 配列を含むタプルや値クラス、`__read__` の無い通常の `class`、`Dict` などのコンテナ
- 自作の型は `self` を取らない `def __read__() -> クラス名` で読み方を定義する

```spell
n, q = in
a = in[n]
grid = in<str>[2]
edges = in<(int, int)>[q]
print(a.sum(), a.max())
print(a)
for row in grid:
    print(row)
for u, v in edges:
    print(u - 1, v - 1)
yn n == 3
```

```input
3 2
5 1 4
.#.
...
1 2
2 3
```

```text
10 5
5 1 4
.#.
...
0 1
1 2
Yes
```

- 配列の `print` は空白区切り。**二次元配列は平らに 1 行になる**ので、行ごとに回して出す
- `[str]` のグリッドを詰めて出すなら行が `str` のまま `print(row)`。`[[str]]` の行は `"".join(row)`
- `print` はタプル、`Pos2`、`__str__` を持つクラスを出せる。`Dict`、`Set`、`Range` は出せない

## 配列

```spell
a = [3, 1, 4]
a.append(1)
a <- 5
print(a.len, a[-1], a[1:3], a.rev)
print(a.sum(), a.min(), a.max(), a.count(1), 4 in a)
print(a.sorted())
print(a.map(_ * 10), a.filter(_ > 2), a.find_if(_ == 4))
a.sort()
print(a, a.unique(), a.cumsum())
a.sort_by(-_)
print(a)
print([x * x for x in a if x % 2 == 1])
print(a.sum(1..3))
for i, x in a.enum:
    if i < 2:
        print(i, x)
for x, y in zip(a, [7, 8]):
    print(x, y)
```

```text
5 5 1 4 5 1 4 1 3
14 1 5 2 true
1 1 3 4 5
30 10 40 10 50 3 4 5 2
1 1 3 4 5 1 3 4 5 1 2 5 9 14
5 4 3 1 1
25 9 1 1
7
0 5
1 4
5 7
4 8
```

- 生成: `[0] * n` または `[0; n]`、`[[0] * w for _ in h]` または `[[0] * w] * h`（**行は独立**）、空は `a: [int] = []`
- `sum` は空配列で 0（`int`）。空の `min` / `max` は実行時エラー
- `sort()` はインプレースで不安定。順序を保つなら `sort_by(key)` / `sort_with(cmp)`（安定）
- `cmp(a, b)` は「a が厳密に前なら true」（C++ 式）。例: `a.sort_with(_1 > _2)`
- 複数キーはタプル: `a.sort_by(p => (p[1], p[0]))`。`[(int, str)]` はそのまま `sort()` できる
- `a.sum(l..r)` は `[int]` の区間和（累積和が自動でキャッシュされる）
- 二分探索は `first_true(0..n, i => a[i] >= v)`（無ければ n）、`last_true(範囲, 述語)`（無ければ下端-1）

## 文字列

文字型は無く、`s[i]` は長さ 1 の `str`。`'a'` と `"a"` は同じ。

```spell
s = "hello"
print(s.len, s[0], s[-1], s[1:3], s.rev, s * 2)
print(s.find("l"), "ll" in s, s.count("l"), s.starts_with("he"))
print(s.upper(), s.replace("l", "L"))
print("a,b,,c".split(",").len, "-".join(["x", "y"]))
print(s[0] - "a", "a" + 2, s[0] - "\0", chr(104))
print("12".to_int() + 1, f"{s}:{12}")
s[0] = "J"
print(s)
parts: [str] = []
for c in s:
    parts <- c
print("".join(parts))
```

```text
5 h o el olleh hellohello
2 true 2 true
HELLO heLLo
4 x-y
7 c 104 h
13 hello:12
Jello
Jello
```

- **`"a" + 2` は文字コードの加算で `"c"`**。数を連結するときは `f"a{x}"` と書く
- `strip()`, `lower()`, `ends_with(t)` もある。`split(sep)` は `sep` が必須
- `s += c` は毎回新しい文字列を作る。長い文字列は `[str]` に積んで `"".join(...)`
- `s[i] = "x"` はその変数（または配列の要素）だけを書き換える。別名や呼び出し元は変わらない

## 辞書・集合

`Dict` は defaultdict 式で、**構築に既定値ファクトリが必須**。
`zero_int` `zero_float` `zero_bool` `zero_str` `zero_array` `zero_pos2` `zero_pos3`
`zero_mint99` `zero_mint17` `zero_frac`、またはラムダ。

```spell
cnt: Dict<str, int> = Dict(zero_int)
for w in ["b", "a", "b"]:
    cnt[w] += 1
for k in cnt:
    print(k, cnt[k])
print(cnt.len, "z" in cnt, cnt.keys())
print(cnt["z"], cnt.len)

adj: Dict<int, [int]> = Dict(zero_array)
adj[1] <- 2
adj[1] <- 3
print(adj[1])

m = {"x": 1, "y": 2}
print(m["x"] + m["y"])

seen = Set<int>()
seen.add(3)
seen.add(3)
a = Set([1, 2, 3])
b = Set([3, 4])
print(seen.len, 3 in seen, 9 not in seen)
print(a.union(b).len, a.intersection(b).len, a.diff(b).len)
for x in a:
    print(x)
```

```text
b 2
a 1
2 false b a
0 3
2 3
3
1 true true
4 1 2
1
2
3
```

- **`d[k]` は読むだけでキーが増える**。有無だけ知りたいときは `k in d`
- 削除は `remove(k)`（`erase` も同じ。消せたら true）。反復は挿入順
- キーは `int` `str` `bool` タプル 配列 `Pos2` と、`__hash__` / `__eq__` を持つクラス
- 集合リテラルは無い（`{1, 2}` は座標 `Pos2`）

## Deque・Heap・座標

```spell
q = Deque()
q <- 1
q <- 2
0 -> q
print(q.len, q[0], q.front(), q.back())
x <- q
q -> y
print(x, y, q.len)

h = Heap<(int, int)>()
h <- (5, 1)
h.push((2, 7))
print(h.peek())
while h:
    d, v = h.pop()
    print(d, v)

p = {1, 2}
g = ["..#", "...", "#.."]
for dv in DIR4:
    np = p + dv
    if g?[np] == ".":
        print(np)
print(p.x, p.y, g[p], p.manhattan({0, 0}))
```

```text
3 0 0 2
0 2 1
(2, 7)
2 7
5 1
2 2
1 1
1 2 . 3
```

- `q <- x` は後ろへ追加（`push_back`）、`x <- q` は前から取る（`pop_front`）、
  `x -> q` は前へ追加、`q -> x` は後ろから取る。`Deque` の要素型が `int` 以外なら `Deque<str>()`
- `Heap` は**最小**ヒープのみ。最大が欲しければ符号を反転する
- 空の `pop` / `front` / `peek` はしてはいけない。`while q:` で回す
- 両辺が `int` の `a <- b` は矢印ではなく `a < -b` の比較
- `Pos2` は `x` が行、`y` が列として使う。`g[p]` は `g[p.x][p.y]`。`DIR4` / `DIR8` が方向
- `g?[np] == "."` は範囲外なら false になる安全添え字（`!=` も範囲外は false）

## セグメント木・DSU・剰余

```spell
def imax(a: int, b: int) -> int:
    return max(a, b)

def add_map(f: int, x: int) -> int:
    return x + f

def add(a: int, b: int) -> int:
    return a + b

st = SegTree([3, 1, 4, 1, 5], 0, add)
st.set(0, 10)
print(st.prod(0, 3), st.all_prod(), st.get(4))

act: Act<int, int> = Act(0, add_map, add)
lz = LazySegTree([3, 1, 4, 1, 5], -1000000000, imax, act)
lz.apply(0, 2, 10)
print(lz.prod(0, 5), lz.prod(2, 4))

uf = DSU(4)
print(uf.union(0, 1), uf.union(1, 0))
print(uf.same(0, 1), uf.size(0), uf.groups().len)

m = mint99(3)
print(m - 4, m ** 10, m / 2 * 2, m.val() + 1)
print(1 // 3 + 1 // 6, gcd(12, 18), lcm(4, 6))
```

```text
15 21 5
13 4
false true
true 2 3
998244352 59049 3 4
1/2 6 12
```

- `SegTree(n または配列, 単位元, 演算)`。区間は半開 `[l, r)`
- `LazySegTree(n または配列, 単位元, 演算, act)`。`Act(作用の単位元, mapping(f, x), composition(f, g))` で
  `composition(f, g)` は g の後に f。区間和を取る区間加算は、要素を `Pos2(和, 長さ)` にする
- **`DSU.union` は「すでに同じ集合なら true」**（ACL と逆）
- `mint99` は法 998244353、`mint17` は 1000000007。大小比較と `%` は無い

## クラス

クラスのインスタンスは**参照**（配列と違いコピーされない）。継承は無い。
フィールドは型つきで宣言し、`__init__` で全部代入する。`self` は明示する。

```spell
class Item:
    w: int
    v: int

    def __init__(self, w: int, v: int):
        self.w = w
        self.v = v

    def ratio(self) -> int:
        return self.v / self.w

    def __lt__(self, o: Item) -> bool:
        return self.w < o.w

    def __str__(self) -> str:
        return f"({self.w},{self.v})"

a = [Item(3, 9), Item(1, 5)]
b = a
b[0].v = 100
print(a[0], a[0].ratio)
a.sort()
print(a[0], a[1], b[0])
```

```text
(3,100) 33
(1,5) (3,100) (3,100)
```

- 引数の無いメソッドは `obj.m` でも呼べる
- 演算子はダンダーで定義する（`__add__` `__eq__` `__lt__` `__hash__` `__getitem__` `__setitem__` `__iter__` `__bool__` など）。
  `__eq__` が無いクラスの `==` は同一性比較
- 総称型は `class Box<T>:`、整数の型引数は `class Mat<R: int, C: int>:`
- `_` で始まる名前は内部用の目印。`private x: int` はクラス外から読めなくなる

## 関数とラムダ

- トップレベル関数の引数は 32 個まで。`__init__` は `self` を除いて **5 個まで**
- 値を返す関数は全経路に `return` が必要。末尾の式は返り値にならない
- 複数の値はタプルで返す: `return (lo, hi)`、受け取りは `lo, hi = f(a)`
- 戻り値の型は推論されるが、再帰する関数には `-> int` などを書く
- ラムダは `x => x + 1`、`(a, b) => a + b`、`_ * 2`、`_1 + _2`。関数型は `fn(int) -> int`
- `memo def f(n):` で自動メモ化（引数はハッシュ可能な型。トップレベルの関数のみ）

```spell
def minmax(a: [int]) -> (int, int):
    return (a.min(), a.max())

memo def paths(h: int, w: int) -> int:
    if h == 0 or w == 0:
        return 1
    return paths(h - 1, w) + paths(h, w - 1)

lo, hi = minmax([3, 1, 2])
print(lo, hi, paths(2, 2))
```

```text
1 3 6
```

## よくある罠

### 配列は値（束縛のたびにディープコピー）

代入、引数、戻り値、配列や辞書への格納はすべてコピー。共有は明示した借用だけ。

```spell
def touch(a: [int]):
    a[0] = 99

def mutate(rw a: [int]):
    a[0] = 99

def total(ro a: [int]) -> int:
    return a.sum()

g = [[0, 0], [0, 0]]
row = g[0]
row[0] = 7
print(g)
touch(g[0])
print(g)
mutate(g[1])
print(g, total(g[1]))
```

```text
0 0 0 0
0 0 0 0
0 0 99 0 99
```

- 関数に書き換えさせる配列は `rw a`（記号形 `&a`）
- 読むだけの大きな配列は `ro a`（記号形 `$a`）でコピーを避ける
- `ro` / `rw` は配列型の引数だけ。クラス（`Dict` `Set` `Deque` なども）は常に参照で、呼び先の変更が見える
- フィールドの配列を `x = obj.a` と取り出して書き換えても `obj.a` は変わらない。`obj.a[i] = v` と書く

### 辞書の値への添字の複合代入は届かない

```spell
d: Dict<str, [int]> = Dict(zero_array)
d["k"] <- 1
d["k"][0] = 7
print(d["k"])
d["k"].append(2)
print(d["k"])
d["k"][0] += 1
print(d["k"])
d["k"][0] = d["k"][0] + 1
print(d["k"])
```

```text
7
7 2
7 2
8 2
```

`d[k][j] = v`、`d[k] <- v`、`d[k].append(v)` は辞書へ届く。`d[k][j] += v` はコピーへの書き込みになって
消えるので、`d[k][j] = d[k][j] + v` と書く。密な表なら辞書ではなく二次元配列にする。

### 参照型を `* n` で並べると同じ実体

```spell
bad = [Set<int>()] * 3
bad[0].add(1)
print(bad[1].len)
good = [Set<int>() for _ in 3]
good[0].add(1)
print(good[1].len)
```

```text
1
0
```

`Set` `Dict` `Deque` `Heap` や自作クラスの配列は内包表記で作る。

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
0 2 0 4
```

作業用に値を変えたいときは別の変数へ入れてから（`y := x`）。範囲や `Dict` の反復で
ループ変数へ代入するとコンパイルエラー。

### 内側の関数とラムダは外のローカルをコピーで捕捉する

```spell
def solve():
    seen = [false] * 3
    def mark(i: int):
        seen[i] = true
    mark(0)
    print(seen)

def visit(v: int, ro g: [[int]], rw seen: [bool]):
    seen[v] = true
    for u in g[v]:
        if not seen[u]:
            visit(u, g, seen)

solve()
g = [[1], [0], []]
seen = [false] * 3
visit(0, g, seen)
print(seen)
```

```text
false false false
true true false
```

内側の `def` やラムダから、外の関数のローカル配列は書き換えられない
（捕捉した時点のコピーが変わるだけ）。状態を書き換える DFS はトップレベルの関数にして
`rw` で渡す（またはグローバル配列にする）。内側の `def` は値を `return` で返す形で使う。
グローバル変数は捕捉されず、そのまま読み書きされる。

### 範囲は逆向きにも回る

```spell
n = 1
for i in 2..n:
    print(i)
for i in 3..0:
    print(i)
for i in n..n:
    print("never")
```

```text
1
2
1
0
```

`for i in 2..n` は n < 2 でも空にならない。下端が上端を超えうるときは `if` で守る。

### 添字

- 有効な添字は `-n` から `n-1`。`a[-1]` は末尾。**`a[i-1]` が i = 0 で末尾を読んでもエラーにならない**
- 範囲外は定数ならコンパイルエラー、実行時はエラー終了。ただし提出モードの未定義動作に頼らない
- 範囲を調べたいときは `a?[i]`（範囲内なら true）、`a?[i][j] == v`（範囲外なら false）
- スライス `a[l:r]` はコピー。範囲外は端に丸まる。ステップ `a[::k]` は無い

### その他

- `def main()` を定義するとトップレベルの文の後で自動実行される。`main()` と書くと再帰して落ちる
- `int` の配列に `INF` は入らない。到達不能を持つ DP は `[INF] * n`（`[inf]`）で作る。`int(x)` で `int` に戻す
- 整数のあふれは黙って巻き戻る。0 除算は異常終了
- 再帰が深すぎるとスタックがあふれる

## 糖衣と正規形

**新しく書くコードは正規形（右）にする。** 糖衣は既存コードを読むため、または
利用者が短い書き方を求めたときに使う。生成コードを短くする基準は行数で、
読みやすさは犠牲にしない。

| 糖衣 | 正規形 |
|---|---|
| `<< x` / `<< a b` | `print(x)` / `print(a, b)` |
| `>> a, b` | `a, b = in` |
| `>>> s` | `s = in_str` |
| `>> a[n]` | `a = in[n]` |
| `i@n:` / `x@a:` / `@n:` | `for i in n:` / `for x in a:` / n 回繰り返す |
| `@:` / `@? c:` | `while true:` / `while c:` |
| `[f(x) x@a]` | `[f(x) for x in a]` |
| `? c:` / `\| c:` / `\|:` | `if c:` / `elif c:` / `else:` |
| `!;` / `^;` / `!!;` | `break` / `continue` / `exit()` |
| `<- v`（文頭） | `return v` |
| `$a` / `&a` | `ro a` / `rw a` |
| `x?c\|y`（`?` の後ろが条件。C の三項演算子とは順序が違う） | `x if c else y` |
| `Y` / `N`（単独の文） | `print("Yes")` / `print("No")` |
| `TESTCASE` の糖衣 `@@` | `TESTCASE` |

`<->` は 2 要素の交換（`a[i] <-> a[j]`。`a[i], a[j] = a[j], a[i]` と同じ）。
`chmin(best, v)` / `chmax(best, v)` は更新したら true を返す。

## 競プロでの書き方

- 定番は「入力をトップレベルで読む → 解く → `print`」。再帰や状態が多いときは関数に分ける
- 添字は `a- = in[n]`（グラフの辺は読んでから `- 1`）で 0 始まりに直す
- 入力の制約は `n = in` の代わりに `>> n where(1 <= n <= 200000)` と書くと、
  手元では検査され、提出モードでは添字の範囲証明に使われる
- 複数テストケースは `TESTCASE` を 1 回置く。以降の文がケースごとに T 回実行される（T は自動で読む）
- 文字列のグリッドは `g = in_str[h]`。書き換えは `g[i][j] = "#"`
- 出力をまとめるときは配列を `print(ans)`（空白区切り）か `print("\n".join(lines))`
- 提出前に `spell --complexity main.sp` で目安を見る

グリッドの幅優先探索:

```spell
h, w = in
g = in_str[h]
dist = [[-1] * w for _ in h]
start = {0, 0}
dist[start] = 0
q = Deque<Pos2>()
q <- start
while q:
    p <- q
    for d in DIR4:
        np = p + d
        if g?[np] == "." and dist[np] == -1:
            dist[np] = dist[p] + 1
            q <- np
print(dist[h - 1][w - 1])
```

```input
3 3
..#
.#.
...
```

```text
4
```

ダイクストラ法（距離は `inf`、ヒープは `(距離, 頂点)`）:

```spell
n, m = in
adj: [[(int, int)]] = [[] for _ in n]
for u, v, c in in[m][3]:
    adj[u - 1] <- (v - 1, c)
dist = [INF] * n
dist[0] = 0
pq = Heap<(int, int)>()
pq <- (0, 0)
while pq:
    d, v = pq.pop()
    if d > dist[v]:
        continue
    for u, c in adj[v]:
        if chmin(dist[u], d + c):
            pq <- (d + c, u)
print(dist)
```

```input
4 3
1 2 5
1 3 1
3 2 2
```

```text
0 3 1 inf
```

複数テストケース:

```spell
TESTCASE
n = in
a = in[n]
print(a.max() - a.min())
```

```input
2
3
4 9 1
1
7
```

```text
8
0
```

## 書き終えたら

1. `spell main.sp < sample.txt` でサンプルを実行し、出力を比べる
2. n = 0, 1 や最大値など端の入力を試す（範囲の向き、空配列の `max`、負の添字）
3. 通らないときは `eprint` / `debug` で途中の値を見る
