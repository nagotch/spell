# クラス・value class・enum・関数値

## class（参照）

フィールドは型つきで宣言し、`__init__` で全部代入する。`self` は明示する。継承は無い。

```spell
class Item:
    w: int
    v: int

    def __init__(self, w: int, v: int):
        self.w = w
        self.v = v

    #[property]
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

- 引数の無いメソッドを `obj.m` と呼べるのは `#[property]` を付けた、値を変えないメソッドだけ
- 演算子はダンダーで定義する（`__add__` `__eq__` `__lt__` `__hash__` `__getitem__` `__setitem__` `__iter__` `__bool__` `__str__` など）。
  `__eq__` が無いクラスの `==` は同一性比較
- 総称型は `class Box<T>:`、整数の型引数は `class Mat<R: int, C: int>:`。`private x: int` はクラス外から読めない
- クラスの配列を `* n` で作ると全要素が同じ実体。`[Item(0, 0) for _ in n]` と書く

## value class（値）

代入でコピーされる。`__init__` `__eq__` `__lt__` `__hash__` `__str__` `__read__` がフィールド順で自動生成される
（自分で書けばそちらが優先）。データのまとまりにはこれを使う。

```spell
value class Point:
    x: int
    y: int

n = in
ps: [Point] = in[n]
q = ps[0]
q.x = 100
print(ps.sorted, q, ps[0] == Point(3, 1))
d = Dict<Point, int>()
d[ps[0]] = 1
print(Point(3, 1) in d)
```

```input
2
3 1
1 2
```

```text
1 2 3 1 100 1 true
true
```

## enum と match

```spell
enum Shape: Circle(int) | Rect(int, int) | Empty;

def area(s: Shape) -> int:
    match s:
        case Circle(r):
            return 3 * r * r
        case Rect(w, h):
            return w * h
        case _:
            return 0

print(area(Circle(2)), area(Rect(2, 3)), area(Empty))
```

```text
12 6 0
```

`Option<T>`（`Some(v)` / `None`）は標準の enum で、`Dict.get` や `OrderedMap.get` が返す。

## ラムダ・ローカル関数・memo

ラムダは `x => x + 1`、`(a, b) => a + b`、`_ * 2`、`_1 + _2`。関数型は `fn(int) -> int`。
複数文のラムダは `=>:` と次の行からのインデント本体で書け、呼び出し引数の中にも置ける（末尾の引数に置き、閉じ `)` は文の字下げに揃える。本体の最後に `return` が要る）。
`#[memo]` を付けた関数は自動メモ化（引数はハッシュ可能な型。トップレベルの関数のみ。キャッシュは無効化されないが、`TESTCASE` / `@@` ではケースごとに捨てる）。`def` を省いた `:f(n):` の前にも書ける。`memo def` は廃止した。

```spell
def apply(f: fn(int) -> int, v: int) -> int:
    return f(v)

def solve() -> int:
    base = 100
    def add(v: int) -> int:
        return v + base
    return apply(add, 1) + apply(_ * 2, 5)

#[memo]
def fib(n: int) -> int:
    if n < 2:
        return n
    return fib(n - 1) + fib(n - 2)

print(solve(), fib(50))
```

```text
111 12586269025
```

内側の関数とラムダは、外のローカルを定義時点の値でコピーして捕捉する。
内側の `def` から書き換えるには本体の先頭で `rw 名前`（SKILL.md「変数のスコープと rw」）。ラムダには `rw` を書けない。
