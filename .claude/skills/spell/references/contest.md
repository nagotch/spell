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

`TESTCASE` を 1 回置くと、以降の文がケースごとに T 回実行される（T は自動で読む）。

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
