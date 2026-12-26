# 競プロの定型と糖衣

## 書き方

- 「入力をトップレベルで読む → 解く → `print`」。状態が多いときは関数に分ける
- 添字は `a- = in[n]` で 0 始まりに直す
- 入力の制約は `>> n where(1 <= n <= 200000)` と書くと、手元では検査され、submit では添字の範囲証明に使われる。
  途中の条件は `assert 条件`（手元だけ検査）
- 提出前に `spell --complexity main.sp` で目安を見る

```spell
>> n where(1 <= n <= 100)
>> a-[n] where(all(0 <= v < n for v in a))
assert a.len == n
print(a)
```

```input
3
1 2 3
```

```text
0 1 2
```

## 幅優先探索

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

## ダイクストラ法

距離は `inf`、ヒープは `(距離, 頂点)`。

```spell
n, m = in
adj: [[(int, int)]] = [[] for _ in n]
for u, v, c in in<(int, int, int)>[m]:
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

## 再帰 DFS

状態は引数で `ro` / `rw` を付けて渡すか、関数の先頭で `rw` 宣言する。

```spell
def visit(v: int, ro g: [[int]], rw seen: [bool]):
    seen[v] = true
    for u in g[v]:
        if not seen[u]:
            visit(u, g, seen)

g = [[1], [0], []]
seen = [false] * 3
visit(0, g, seen)
print(seen)
```

```text
true true false
```

## 複数テストケース

`TESTCASE`（糖衣 `@@`）をファイルの先頭に 1 回置くと、以降の文がケースごとに T 回実行される（T は自動で読む）。
`@@` を消したプログラムを T 回、起動し直したように実行するのと同じで、書き方は `@@` のありなしで変わらない。
`@@` 以降で代入した変数は通常のグローバルで、`def` から読め、`rw` で書き換えられる。
ケースの終わりにグローバルは解放されてゼロ値に戻り、`memo def` のキャッシュも捨てられる。

```spell
TESTCASE
n = in
a = in[n]
print(a.max - a.min)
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

- 本体の `<-`（値なし）はそのケースを終えて次へ進む。`<- 値` はエラー。全体を終えるのは `exit(code)`
- `TESTCASE` / `@@` は実行文より前に置く（`import` / `def` / `class` は前でもよい）。実行文の後ろに置くのと、`def main` との併用はコンパイルエラー。
  前計算はケースごとに実行される（T が大きく前計算が重いときは、計算量に注意する）
- `def` から使う変数は `@@` の後ろに書いてよい:

```spell
@@
n = in
g = [[] for _ in n]
for i in 0..n-1:
    g[i].append(i + 1)
def size(v: int) -> int:
    s = 1
    for u in g[v]:
        s += size(u)
    return s
print(size(0))
```

```input
2
3
5
```

```text
3
5
```

## bit 全探索

`0b1011` / `0xff` のリテラルと、`int` の bit の道具がある。`for mask in 1 << n:` で全部分集合を回り、
`for i in mask.bits:`（立っている bit の位置を昇順）と `for sub in mask.submasks:`（サブマスクを昇順、0 と mask 自身を含む）は
配列を作らない高速なループになる（`for` の頭でだけ。ほかの場所では `[int]` を返す）。

```spell
a = [3, 1, 4, 1]
n = 4
best = 0
for mask in 1 << n:
    s = 0
    for i in mask.bits:
        s += a[i]
    if s % 2 == 0:
        best = max(best, s)
print(best)
for sub in 0b1011.submasks:
    print(sub, end=" ")
print("")
m = 0b10110
print(m.popcount, m.ctz, 0.ctz, m.bit(2), m.bools(5))
```

```text
8
0 1 2 3 8 9 10 11 
3 1 64 true false true true false true
```

- `x.popcount`（立っている bit の数）と `x.ctz`（最下位の立っている bit の位置。**0 のときは 64**）は括弧なしのプロパティ。命令（popcnt / bsf）になり、負の数や `INT_MIN` でも安全
- `x.bit(i)` は `i` 番目（0 始まり）が立っているか。`x.bools(n)` は下位 n bit の `[bool]`
- ループ変数 `i` / `sub` へは代入できない。リテラルは `0x7fffffffffffffff` まで（`~0` は `-1`）

## 糖衣と正規形

**新しく書くコードは正規形（右）にする。** 糖衣は既存コードを読むため、または利用者が短い書き方を求めたときに使う。
生成コードを短くする基準は行数で、読みやすさは犠牲にしない。全一覧は `docs/sugar.html`。

| 糖衣 | 正規形 |
|---|---|
| `<< x` / `<< a b` | `print(x)` / `print(a, b)` |
| `>> a, b` / `>>> s` | `a, b = in` / `s = in<str>` |
| `>> a[n]` | `a = in[n]` |
| `i@n:` / `x@a:` / `@n:` | `for i in n:` / `for x in a:` / n 回繰り返す |
| `@:` / `@? c:` | `while true:` / `while c:` |
| `[f(x) x@a]` | `[f(x) for x in a]` |
| `? c:` / `\| c:` / `\|:` | `if c:` / `elif c:` / `else:` |
| `!;` / `^;` / `!!;` | `break` / `continue` / `exit()` |
| `<- v`（文頭） | `return v` |
| `$a` / `&a` | `ro a` / `rw a` |
| `x?c\|y`（`?` の後ろが条件） | `x if c else y` |
| `Y` / `N`（単独の文） | `print("Yes")` / `print("No")` |
| `@@` | `TESTCASE` |

`a[i] <-> a[j]` は交換。`chmin(best, v)` / `chmax(best, v)` は更新したら true。

```spell
>> n, a[n]
best = INF
i@n:
    chmin(best, a[i])
a[0] <-> a[-1]
<< best
<< a
x@a:
    ? x > 2: << x
    |: N
```

```input
3
5 2 9
```

```text
2
9 2 5
9
No
5
```
