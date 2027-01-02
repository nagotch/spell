# 文字列・コレクション・数値型

正本は `src/std/*.sp` と `docs/lib/<名前>.html`。`Dict` `Set` `OrderedSet` `OrderedMap` `Deque` `Heap` は値（代入でディープコピー）。
関数に書き換えさせるには `rw`、読むだけなら `ro` を付ける。

## 文字列

文字型は無く、`s[i]` は長さ 1 の `str`。`'a'` と `"a"` は同じ。

```spell
s = "hello"
print(s.len, s[0], s[-1], s[1:3], s.rev, s * 2)
print(s.find("l"), "ll" in s, s.count("l"), s.starts_with("he"), s.ends_with("lo"))
print(s.upper, s.upper.lower, "  x ".strip, s.replace("l", "L"))
print("a,b,,c".split(",").len, "-".join(["x", "y"]))
print("b a".split(" ").sorted.map(_.upper))
print(s[0] - "a", "a" + 2, s[0] - "\0", chr(104))
print("12".to_int + 1, f"{s}:{12}")
s[0] = "J"
print(s)
parts: [str] = []
for c in s:
    parts <- c
print("".join(parts))
```

```text
5 h o el olleh hellohello
2 true 2 true true
HELLO hello x heLLo
4 x-y
A B
7 c 104 h
13 hello:12
Jello
Jello
```

- **`"a" + 2` は文字コードの加算で `"c"`**。数の連結は `f"a{x}"`
- `split(sep)` は `sep` が必須。`s += c` は毎回新しい文字列を作るので、長い文字列は `[str]` に積んで `"".join(...)`

## Dict

defaultdict 式。無いキーの既定値は値型のゼロ値で、変えたいときだけ `Dict(() => INF)`。
**読み取り `d[k]` はキーを登録しない**（書き込み先にしたときだけ登録。値が参照クラスなら読み取りでも登録）。

```spell
cnt = Dict<str, int>()
for w in ["b", "a", "b"]:
    cnt[w] += 1
for k in cnt:
    print(k, cnt[k])
print(cnt["z"], cnt.len, "z" in cnt, cnt.keys)

match cnt.get("a"):
    case Some(v):
        print("a is", v)
    case None:
        print("no a")

adj: Dict<int, [int]> = Dict()
adj[1] <- 2
adj[1].append(3)
adj[1][0] += 10
print(adj[1], adj[9].len, adj.len)

m = {"x": 1, "y": 2}
print(m.remove("x"), m.len)

dist: Dict<str, inf> = Dict(() => INF)
print(dist["s"])
```

```text
b 2
a 1
0 2 false b a
a is 1
12 3 0 1
true 1
inf
```

反復は挿入順。`__str__` は無いので `print` できない（`debug` は可）。キーは `int` `str` `bool` 配列 タプル `Pos2` と
`__hash__` / `__eq__` を持つ型。

## Set

```spell
seen = Set<int>()
seen.add(3)
seen.add(3)
a = Set([1, 2, 3])
b = Set([3, 4])
print(seen.len, 3 in seen, 9 not in seen)
print(a.union(b).len, a.intersection(b).len, a.diff(b).len)
print(seen.remove(3), seen.len)
sets = [Set<int>()] * 2
sets[0].add(1)
print(sets[1].len)
```

```text
1 true true
4 1 2
true 0
0
```

集合リテラルは無い（`{1, 2}` は座標 `Pos2`）。反復は挿入順。

## OrderedSet・OrderedMap（昇順）

```spell
s = OrderedSet<int>()
for x in [5, 1, 4]:
    s.add(x)
print(s.min(), s.max(), s.kth(1), s.lower_bound(4), s.upper_bound(4))
print(s.to_array(), s.remove(4), s.len)

m = OrderedMap<int, int>(zero_int)
m[3] += 1
m[1] += 5
print(m.keys(), m.min_key(), m.max_key(), 3 in m)
```

```text
1 5 4 1 2
1 4 5 true 2
1 3 1 3 true
```

- `lower_bound` / `upper_bound` は**順位**（0 始まり）を返す
- `OrderedSet` / `OrderedMap` は `value class`（値。代入でディープコピー、関数内で書き換えるには `rw`）。`OrderedMap` は既定値ファクトリが必要で、`Dict` と同じく通常は読み取り `m[k]` でキーを登録しない（書き込み時に登録。値が参照クラスなら読み取りでも登録）。`get(k)` で `Option<V>` が取れる

## Deque・Heap

```spell
q = Deque()
q <- 1
q <- 2
0 -> q
print(q.len, q[0], q.front, q.back)
x <- q
q -> y
print(x, y, q.len)

h = Heap<(int, int)>()
h <- (5, 1)
h.push((2, 7))
print(h.peek)
while h:
    d, v = h.pop()
    print(d, v)

big = Heap<int>(-_)
for v in [1, 5, 3]:
    big.push(v)
print(big.pop())
```

```text
3 0 0 2
0 2 1
(2, 7)
2 7
5 1
5
```

- `q <- x` は後ろへ追加、`x <- q` は前から取る、`x -> q` は前へ追加、`q -> x` は後ろから取る
- `Deque` の要素型が `int` 以外なら `Deque<str>()`
- `Heap<T>()` は最小ヒープ。順序を変えるときは `Heap<T>(key)`（key が小さい順）
- 空の `pop` / `front` / `peek` は契約違反。`while q:` で回す

## SegTree・LazySegTree・SegTreeBeats・DSU

```spell
def imax(a: int, b: int) -> int:
    return max(a, b)

def add_map(f: int, x: int) -> int:
    return x + f

def add(a: int, b: int) -> int:
    return a + b

st = SegTree([3, 1, 4, 1, 5], 0, _1 + _2)
st.set(0, 10)
print(st.prod(0, 3), st.all_prod, st.get(4), st.max_right(0, _ <= 15), st.min_left(5, _ <= 6))

lz = LazySegTree([3, 1, 4, 1, 5], -1000000000, imax, 0, add_map, add)
lz.apply(0, 2, 10)
print(lz.prod(0, 5), lz.prod(2, 4))

sb = SegTreeBeats([3, 1, 4, 1, 5])
sb.chmin(0..4, 2)
sb.chmax(0, 5, 2)
sb.add(1..=3, 10)
sb.assign(4, 5, 0)
print(sb.sum(0, 5), sb.min(0..5), sb.max(0, 5), sb.all_sum, sb[1])

uf = DSU(4)
print(uf.merge(0, 1), uf.merge(1, 0))
print(uf.same(0, 1), uf.size(0), uf.groups().len)
```

```text
15 21 5 3 3
13 4
38 0 12 38 12
true false
true 2 3
```

- `SegTree(n または配列, 単位元, 演算)`。区間は半開 `[l, r)`。`st[i]` / `st[i] = x` は `get` / `set` と同じで、
  `st[i] += x` や `chmin(st[i], x)` も書ける。**`st[-1]` は末尾ではない**（負の添字は使えない）
- `LazySegTree(n または配列, 単位元, 演算, 作用の単位元, mapping(f, x), composition(f, g))`。
  `composition` は g の後に f。区間和を取る区間加算は、要素を `Pos2(和, 長さ)` にする
- `SegTreeBeats(n または配列)` は `int` 専用。区間 `chmin` / `chmax` / `add` / `assign` と区間の `sum` / `min` / `max`。
  区間は `(l, r)` でも `l..r` でも渡せる。空区間の `min` は `INT_MAX`、`max` は `INT_MIN`。`chmin` / `chmax` が要らなければ
  `LazySegTree` や累積和でよい。引数経由の `sum` / `min` / `max` と更新には `rw` が要る
- `DSU.merge` は併合して変化があれば true
- これらは `class`（参照）

## 剰余・分数

```spell
m = mint99(3)
print(m - 4, m ** 10, m / 2 * 2, m.val + 1)
print(1 // 3 + 1 // 6, gcd(12, 18), lcm(4, 6), ceil_div(7, 2), abs(-3), min(3, 1, 2))
```

```text
998244352 59049 3 4
1/2 6 12 4 3 1
```

`mint99` は法 998244353、`mint17` は 1000000007。`%` は無い。整数の値は `val` で取り出す。

## 座標 Pos2 / Pos3

```spell
p = {1, 2}
g = ["..#", "...", "#.."]
for dv in DIR4:
    np = p + dv
    if g?[np] == ".":
        print(np)
print(p.x, p.y, g[p], p.manhattan({0, 0}), p.dist2)
```

```text
2 2
1 1
1 2 . 3 5
```

`x` が行、`y` が列。`g[p]` は `g[p.x][p.y]`。`DIR4` / `DIR8` が方向。
