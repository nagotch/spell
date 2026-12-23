#!/bin/bash

cd "$(dirname "$0")"

make -C ../src
SPELL=../src/spell

# バックエンド切替（step 103）: SPELL_BACKEND=c で C バックエンドを
# テストする。既定はアセンブリ。エラーテストは前端で落ちるため
# 両モードで同じ結果になる
BACKEND=${SPELL_BACKEND:-asm}
if [ "$BACKEND" = "c" ]; then
    SRCEXT=c
else
    SRCEXT=s
fi

# spell でコンパイルして実行ファイルを作る（$1 = 出力名、$2 = ソース）
compile_spell() {
    if [ "$BACKEND" = "c" ]; then
        "$SPELL" -C -o "$1.c" "$2" && cc -O2 -o "$1" "$1.c" funcs.o
    else
        "$SPELL" -S -o "$1" "$2" && cc -o "$1" "$1.s" funcs.o
    fi
}

tests=(
    # step 285: フィールドの型が右辺の期待型になる。内包表記・配列
    # リテラル・空配列は [char] のフィールドへ1要素1バイトで入る
    'class C { s: [char]; t: [[char]]; def __init__(self, a: [char]) { self.s = [c for c in a]; self.t = []; } def set(self, a: [char]) { self.s = [c for c in a if c != 98]; } } def main() { a: [char] = [97, 98, 99]; c = C(a); if c.s != a { return 1; } c.set(a); w: [char] = [97, 99]; if c.s != w { return 2; } c.s = [99, 100]; v: [char] = [99, 100]; if c.s != v { return 3; } c.s = [x for x in a]; c.s <- 100; if c.s.len != 4 or c.s[3] != 100 or c.s[1] != 98 { return 4; } c.t = [[97]]; c.t <- [x for x in a]; if c.t[0][0] != 97 or c.t[1] != a { return 5; } return 0; }|0'
    # step 285: 添え字代入と Dict の値も要素型・値の型を期待する
    'def main() { a: [char] = [98, 99]; g: [[char]] = [[97], [97]]; g[0] = [c for c in a]; g[1] = [100]; if g[0] != a or g[1][0] != 100 { return 1; } d: Dict<int, [char]> = {}; d[0] = [c for c in a]; d[1] = [98, 99]; if d[0] != a or d[1] != a { return 2; } e: Dict<int, Set<int>> = {}; e[0] = Set(); e[0].add(1); if e[0].len != 1 { return 3; } return 0; }|0'
    # step 285: inf のフィールドへの int の代入は矢印でも飽和する
    'class C { x: inf; y: inf; def __init__(self) { self.x = 0; self.y = 0; } } def main() { c = C(); c.x = 9223372036854775807; q = Deque(zero_int); q <- 9223372036854775807; q -> c.y; return 0 if c.x == INF and c.y == INF else 1; }|0'
    # step 284: タプル・配列・frac のハッシュは狭い範囲の組が重ならない
    'def main() { s = Set<int>(); a = Set<int>(); f = Set<int>(); for i in 200 { for j in 200 { s.add((i, j).__hash__()); a.add([i, j].__hash__()); f.add(frac(i, 201 + j).__hash__()); } } d: Dict<(int, int), int> = {}; e: Dict<[int], int> = {}; for i in 100 { for j in 100 { d[(i, -j)] = i * 100 + j; e[[i, -j]] = i * 100 + j; } } if d[(99, -98)] != 9998 or e[[99, -98]] != 9998 or (1, [2, 3]).__hash__() != (1, [2, 3]).__hash__() { return 1; } return 0 if s.len == 40000 and a.len == 40000 and f.len > 24000 else 2; }|0'
    # step 283: [char] を期待する内包表記は1要素1バイトの配列になる
    'def shift(a: [char]) -> [char] { return [a[i] + 1 for i in a.len]; } def odd(a: [char]) -> [char] { r: [char] = [c for c in a if c != 98]; return r; } def main() { a: [char] = [97, 98, 99]; b: [char] = [c for c in a]; b[0] = 122; d = shift(a); c = odd(a); n = [x for x in a]; n[0] = 1000; w1: [char] = [97, 98, 99]; w2: [char] = [122, 98, 99]; w3: [char] = [98, 99, 100]; w4: [char] = [97, 99]; w5: [char] = [99, 100]; if a != w1 or b != w2 or d != w3 or c != w4 or shift([x for x in a if x > 97]) != w5 or n[0] != 1000 { return 1; } return 0; }|0'
    # step 282: 括弧なしの sum / min / max は括弧ありと同じ呼び出しになる
    'def main() { a: [int] = []; b = [5, 2, 9]; d: Dict<int, [int]> = Dict(() -> [int] => []); e = ["b", "a"]; if a.sum != 0 or a.filter(_ > 0).sum != 0 or [x for x in a].sum != 0 or d[0].sum != 0 { return 1; } d[0] <- 4; d[0] <- 3; if b.sum != 16 or b.min != 2 or b.max != 9 or d[0].sum != 7 or d[0].max != 4 or e.sum != "ba" or e.min != "a" or [x * 2 for x in b].max != 18 { return 2; } return 0; }|0'
    # step 281: 反復の複製は抜けるときに解放する。所有していない配列を返す
    # 形（フィールド・グローバル・条件式）と、要素の持ち出し
    'g = [[1, 2], [3, 4]]; class C { f: [[int]]; def __init__(self) { self.f = [[5, 6], [7]]; } def get(self) -> [[int]] { return self.f; } } def make(n: int) -> [[int]] { return [[n, n + 1], [n + 2]]; } def first(n: int) -> [int] { for row in make(n) { return row; } return []; } def main() { c = C(); keep: [[int]] = []; last: [int] = []; t = 0; k@300: { for row in g { t += row[0]; } for row in c.get() { keep = [row]; } for row in (c.f if k % 2 == 0 else g) { last = row; } other = [9]; for row in make(k) { row <-> other; t += row[0]; } for x, y in zip(make(k), c.get()) { last = x; keep <- y; } t += first(k)[1] + other[0] + last[0]; for a, b in [([1, k], [2])] { last = a; keep <- b; } } if c.f != [[5, 6], [7]] or g != [[1, 2], [3, 4]] { return 1; } if last != [1, 299] or keep.len != 4 or keep[-1] != [2] { return 2; } return 0 if t == 184800 else 3; }|0'
    # step 280: ジェネリックなクラス内の zip は実体化ごとに別の本体を持つ
    'class Box<T> { a: [T]; def __init__(self, a: [T]) { self.a = a; } def same(self, ro o: [T]) -> bool { for x, y in zip(self.a, o) { if x != y { return false; } } return true; } } def main() { p = Box([mint99(1)]); if !p.same([mint99(1)]) { return 1; } q = Box([1, 2]); if !q.same([1, 2]) or q.same([1, 3]) { return 2; } s = Box(["zebra", "apple"]); if !s.same(["zebra", "apple"]) or s.same(["zebra", "b"]) { return 3; } m = Box([[11, 12], [21]]); if !m.same([[11, 12], [21]]) or m.same([[11], [21]]) { return 4; } return 0; }|0'
    'class W<T> { a: [T]; def __init__(self, a: [T]) { self.a = a; } def last(self) -> [T] { r: [T] = []; r = [v for v in self.a]; for i, v in zip([0, 1], self.a) { r[i] = v; } return r; } } def main() { p = W([1, 2]); q = W(["a"]); if p.last() != [1, 2] or q.last() != ["a"] { return 1; } return 0; }|0'
    # step 278: 範囲ループは cur != end の単純なループになる。向き・両端を
    # 含むか・rev の組み合わせと、int の端で回り込まないこと
    'def num(r: Range) -> int { n = 7; for i in r { n = n * 10 + i; } return n; } def main() { if num(0..3) != 7012 or num(3..0) != 7210 or num(0..=3) != 70123 or num(3..=0) != 73210 or num((0..3).rev) != 7210 or num((3..0).rev) != 7012 or num((0..=3).rev) != 73210 or num(2..2) != 7 or num(2..=2) != 72 or num((2..2).rev) != 7 { return 1; } return 0; }|0'
    'def main() { hi = 9223372036854775807; lo = -hi - 1; n = 0; for i in hi - 2..=hi { n += 1; } for i in lo + 2..=lo { n += 1; } for i in lo..lo + 3 { n += 1; } for i in lo + 3..lo { n += 1; } if n != 12 { return 1; } c = 0; for i in lo..=hi { c += 1; if c == 3 { break; } } for i in hi..=lo { c += 1; if c == 6 { break; } } return c; }|6'
    # step 273: ハッシュ表の位置は上位ビットから取る。上位や下位だけが違う
    # キーと、何度かの拡張をまたいでも引けること
    'def main() { d: Dict<int, int> = Dict(zero_int); h = 65536 * 65536 * 65536; i@3000: { d[i * h] = i; d[i * 65536 * 65536] += i; d[-i - 1] = i; } if d.len != 8999 { return 1; } i@3000: { if i > 0 and (d[i * h] != i or d[i * 65536 * 65536] != i) { return 2; } if d[-i - 1] != i or 7 + i * h in d { return 3; } } return 0; }|0'
    'def main() { s = Set<str>(); i@2000: { s.add(f"{i}"); s.add(f"{i}"); } if s.len != 2000 { return 1; } i@2000: { if f"{i}" not in s or f"{i + 2000}" in s { return 2; } } return 0; }|0'
    # step 273: Deque の位置はビット積で求める。拡張をまたぐ両端の出し入れ
    'def main() { q = Deque(zero_int); i@100: { q <- i; q.push_front(-i - 1); } if q.len != 200 or q.front() != -100 or q.back() != 99 { return 1; } i@200: { if q[i] != i - 100 { return 2; } } i@150: { x = q.pop_front(); q <- x; } if q[0] != 50 or q.back() != 49 { return 3; } i@200: { q.pop_back(); } return q.len; }|0'
    # step 255: 集合の構築、所属確認、参照、反復と集合演算。
    'def main() { s = Set<int>(); if s or s.len != 0 or 8 in s or !(8 not in s) { return 1; } if s.len != 0 { return 2; } s.add(2); s.add(2); s.add(3); if !s or s.len != 2 or 2 not in s or 4 in s { return 3; } t = s; t.add(4); s.add(5); if 4 not in s or 5 not in t or t.len != 4 or s.len != 4 { return 4; } a = [3, 1, 3, 2]; u = Set(a); if u.len != 3 { return 5; } n = 0; x@u: { n = n * 10 + x; u.add(9); } if n != 312 or u.len != 4 { return 6; } return 0; }|0'
    'def main() { a = Set([1, 2, 3]); b = Set([3, 4]); u = a.union(b); i = a.intersection(b); d = a.diff(b); if a.len != 3 or b.len != 2 or u.len != 4 or i.len != 1 or 3 not in i or d.len != 2 or 1 not in d or 2 not in d { return 1; } u.add(8); if 8 in a or 8 in b { return 2; } return 0; }|0'
    'def main() { a = Set(["aa", "bb", "aa"]); b = a; b.add("cc"); if a.len != 3 or "cc" not in a or "bb" not in b { return 1; } p = Set([{1, 2}, {2, 1}, {1, 2}]); q = p; q.add({3, 4}); if p.len != 3 or {1, 2} not in p or {3, 4} not in p or q.len != 3 { return 2; } return 0; }|0'
    'def takes(s: Set<str>) -> int { s.add("x"); return s.len; } def make() -> Set<str> { return Set(); } def main() { s = Set(); s.add(42); if 42 not in s { return 1; } t: Set<str> = Set(); t.add("a"); if "a" not in t or takes(Set()) != 1 { return 2; } u = make(); u.add("b"); if "b" not in u { return 3; } return 0; }|0'
    'def count(s: Set) -> int { return s.len; } def main() { s: Set = Set(); s.add(7); if 7 not in s or count(s) != 1 { return 1; } return 0; }|0'
    # step 253: 符号、優先順位、複合代入、continue と正規形。
    'def main() { if 5/^2 != 3 or 6/^2 != 3 or -3/^2 != -1 or 3/^-2 != -1 or -3/^-2 != 2 or 0/^-2 != 0 { return 1; } if 1 + 5/^2 * 2 != 7 or 12/^5/^2 != 2 { return 2; } a = [7]; a[0] /^= -2; if a[0] != -3 { return 3; } s = 0; for i in 5 { if i == 2 { ^; } s += i; } if s != 8 { return 4; } for x in [-7, -6, -1, 0, 1, 6, 7] { for y in [-3, -2, 1, 2, 3] { if x /^ y != ceil_div(x, y) { return 5; } q = x /^ y; if (q - 1) * y >= x && y > 0 { return 6; } if q * y < x && y > 0 { return 7; } } } return 0; }|0'
    # step 250: 累積結果と値セマンティクス
    'def mx(a: int, b: int) -> int { if a > b { return a; } return b; } def main() { a = [3, -2, 4, -6]; if a.cumsum != [3, 1, 5, -1] { return 1; } if a.cumsum() != [3, 1, 5, -1] { return 2; } if a != [3, -2, 4, -6] { return 3; } if a.scan(mx) != [3, 3, 4, 4] { return 4; } if a.scan(_1 ^ _2) != [3, -3, -7, 3] { return 5; } e: [int] = []; if !(e.cumsum.len == 0 && e.scan(mx).len == 0) { return 6; } if !([7].cumsum == [7] && [7].scan(mx) == [7]) { return 7; } a = a.cumsum; if a != [3, 1, 5, -1] { return 8; } return 0; }|0'
    'def main() { a = ["ab", "c", "d"]; b = a.cumsum; if b != ["ab", "abc", "abcd"] { return 1; } b[0][0] = "X"; if !(a[0] == "ab" && b[1] == "abc") { return 2; } m = [mint99(1), mint99(2), mint99(3)]; n = m.cumsum; if !(n[0] == mint99(1) && n[1] == mint99(3) && n[2] == mint99(6) && m[1] == mint99(2)) { return 3; } return 0; }|0'
    'def main() { a: [int] = []; if a.unique().len != 0 { return 1; } if [7, 7, 7].unique() != [7] { return 2; } if [3, 1, 2].unique() != [3, 1, 2] { return 3; } a = [3, 1, 3, 2, 1]; if a.unique() != [3, 1, 2] { return 4; } if a.unique().sorted() != [1, 2, 3] { return 5; } if a != [3, 1, 3, 2, 1] { return 6; } return 0; }|0'
    'def main() { a = ["bb", "aa", "bb"]; b = a.unique(); b[0][0] = "X"; if !(a[0] == "bb" && b[0] == "Xb" && b[1] == "aa") { return 1; } p = [(1, 2), (2, 1), (1, 2)]; q = p.unique(); if !(q.len == 2 && q[0] == (1, 2) && q[1] == (2, 1)) { return 2; } return 0; }|0'
    # step 244: 強制フォールバック、部分区間、重複、境界長。
    "def main() { a = [99, 8, 3, 8, 1, 7, 2, 6, 4, 5, 0, 9, 3, 8, 1, 77]; a.sort_intro(1, 15, 0); if a != [99, 0, 1, 1, 2, 3, 3, 4, 5, 6, 7, 8, 8, 8, 9, 77] { return 1; } return 0; }|0"
    "def main() { a = [12, 11, 10, 9, 8, 7, 6, 5, 4, 3, 2, 1, 0]; a.sort(); if a != [0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12] { return 1; } b: [int] = []; b.sort(); return b.len; }|0"
    # step 240: 可視性の混在、別インスタンス、ジェネリック、ラムダ、関数型フィールド
    "class Box<T> { private value: T; public _hint: int; extra: int; private op: fn(int) -> int; def __init__(self, v: T) { self.value = v; self._hint = 0; self.extra = 0; self.op = (x: int) => x + 1; } def transfer(self, other: Box<T>) -> int { self.value = other.value; f = () => self.op(self._hint); return f() + other.extra; } } def main() { a = Box(3); b = Box(4); a._hint = 20; b.extra = 21; return a.transfer(b); }|42"
    "class Names { private: int; public: int; _n: int; } def main() { x = Names(); x.private = 12; x.public = 10; x._n = 20; return x.private + x.public + x._n; }|42"
    "def main() { i = 0; while (i < 1000000) i = i + 1; return 0; }|0"
    "def main() { s = 0; for i in 1000000 { s = s + 1; } return 0; }|0"
    "x = 30; y = 12; return x + y;|42"
    "class P { x: int; def one(self) -> int { return 1; } } def main() { return 42; }|42"
    "class B<T> { n: int; def __init__(self) { self.n = 7; } def get(self) -> int { return self.n; } } def main() { b: B<str> = B(); return b.get(); }|7"
    "class G { a: [int]; def __init__(self) { self.a = []; } def get(self) -> int { x = self.a.len; return x; } } def main() { g = G(); return g.get(); }|0"
    "def main() { print(42); }|0"
    # step 225: put を関数名・変数名として使える
    "def put(x: int) -> int { return x + 1; } def main() { put(0); put (1); return put(41); }|42"
    "def main() { put: [int] = [0]; put [0] = 42; put not in [[0]]; return put[0]; }|42"
    "def main() { put := 40; put += 2; return put; }|42"
    "def main() { putchar(65); }|0"
    # step 214: 利用者定義の putchar は文字列出力からも呼ばれる。
    "def putchar(c: int) { if (c == 66) { exit(42); } } def main() { print_str(\"ABC\"); return 1; }|42"
    # step 203: 利用者定義の putchar は整数の print からも呼ばれる。
    "def putchar(c: int) { if (c == 52) { exit(42); } } def main() { print(42); return 1; }|42"
    "def main() -> int { return 3; }|3"
    # step 196: 捕捉なしの自己再帰と、戻り型を推論できる非再帰の定義
    "def main() { def fact(n) -> int { if n <= 1 { return 1; } return n * fact(n - 1); } return fact(5); }|120"
    "def main() { def inc(n) { return n + 1; } return inc(41); }|42"
    # step 193: 宣言の右辺は通常の代入と同じくプレースホルダラムダを読める。
    "def main() { f := _ * 2; return f(21); }|42"
    # step 60: rax 経路の評価順・位置合わせの回帰テスト
    "g = 0; def f() -> int { g = 100; return 1; } def main() { g = 10; r = g + f(); return r; }|11"
    "def main() { x = 5; y = (x = 9) - x; return y; }|0"
    "def main() { x = 5; y = (x = 9) + x; return y; }|18"
    "def one(v: int) -> int { return v; } def two(a: int, b: int) -> int { return a * 10 + b; } def main() { return two(one(1) + one(2), one(3) + one(4) * one(5)); }|53"
    "def one(v: int) -> int { return v; } def main() { s = 0; i = 0; while (i + one(0) < 5) { s = s + one(i); i = i + 1; } return s; }|10"
    "def plus(a: int, b: int) -> int { return a + b; } def inc(v: int) -> int { return v + 1; } def main() { f = plus; g = inc; return f(g(10), 5); }|16"
    "def add2(a: int, b: int) -> int { return a + b; } def main() { base = 100; f = (v: int) -> int => v + base; return f(add2(1, 2)); }|103"
    # step 206: 再代入・借用・捕捉で変わりうる呼び出し先は実行時に読む。
    "def inc(x: int) -> int { return x + 1; } def twice(x: int) -> int { return x * 2; } def main() { f = inc; x = f(10); if x == 11 { f = twice; } return f(21); }|42"
    "def inc(x: int) -> int { return x + 1; } def twice(x: int) -> int { return x * 2; } class Callback { op: fn(int) -> int; def __init__(self, op: fn(int) -> int) { self.op = op; } } def change(c: Callback) { c.op = twice; } def main() { c = Callback(inc); change(c); return c.op(21); }|42"
    "def inc(x: int) -> int { return x + 1; } def twice(x: int) -> int { return x * 2; } class Callback { op: fn(int) -> int; def __init__(self, op: fn(int) -> int) { self.op = op; } } def main() { c = Callback(inc); c.op = twice; return c.op(21); }|42"
    "def inc(x: int) -> int { return x + 1; } def twice(x: int) -> int { return x * 2; } class Callback { op: fn(int) -> int; def __init__(self, op: fn(int) -> int) { self.op = op; } } def main() { c = Callback(inc); d = c; d.op = twice; return c.op(21); }|42"
    "def inc(x: int) -> int { return x + 1; } def twice(x: int) -> int { return x * 2; } class Swap { op: fn(int) -> int; def __init__(self, a: fn(int) -> int, b: fn(int) -> int) { self.op = a; self.op = b; } } def main() { c = Swap(inc, twice); return c.op(21); }|42"
    "def inc(x: int) -> int { return x + 1; } def twice(x: int) -> int { return x * 2; } def change(rw f: fn(int) -> int) { f = twice; } def main() { f = inc; change(f); return f(21); }|42"
    "def main() { base = 39; def add(x: int) -> int { return x + base; } return add(3); }|42"
    "def pair(a: int, b: int) -> (int, int) { return (a, b); } def main() { f = pair; (x, y) = f(40, 2); return x + y; }|42"
    "def rsub(a: int, b: int) -> int { return b - a; } def big_add(x: int) -> int { return x + 5000000000; } def big_sub(x: int) -> int { return 5000000000 - x; } def main() { f = rsub; g = big_add; h = big_sub; return f(3, 10) + (g(35) - 5000000000) + (h(5000000000) ); }|42"
    "def band(a: int, b: int) -> int { return a & b; } def bxor(a: int, b: int) -> int { return a ^ b; } def main() { fa = band; fx = bxor; return fa(63, 42) + fx(7, 7); }|42"
    "def ov(x: int) -> int { return x + 1; } def ov(x: int, y: int) -> int { return x + y; } def sum3(a: int, b: int, c: int) -> int { return a + b + c; } def main() { f: fn(int, int) -> int = ov; g = sum3; return f(10, 2) + g(10, 10, 10); }|42"
    # step 61: 引数の評価順（リーフな前の引数は、後の引数の代入より先に読まれる）
    "def two(a: int, b: int) -> int { return a * 100 + b; } def main() { x = 1; r = two(x, x = 7); return r; }|107"
    # step 61: 単純な __init__ の埋め込み（引数の入れ替え・同じフィールドへの再代入）
    "class P { x: int; y: int; def __init__(self, a: int, b: int) { self.y = b; self.x = a; } } def main() { p = P(3, 4); return p.x * 10 + p.y; }|34"
    "class P { x: int; def __init__(self, a: int) { self.x = 1; self.x = a; } } def main() { p = P(42); return p.x; }|42"
    "class B<T> { v: T; def __init__(self, v: T) { self.v = v; } def get(self) -> int { return self.v; } } def main() { b: B<int> = B(42); return b.get(); }|42"
    # step 61: 埋め込み対象外の __init__ は従来どおり呼ばれる（式の右辺・副作用・条件分岐）
    "class P { x: int; def __init__(self, a: int) { self.x = a + 1; } } def main() { p = P(41); return p.x; }|42"
    "cnt = 0; def bump() -> int { cnt = cnt + 1; return 7; } class P { x: int; def __init__(self) { self.x = bump(); } } def main() { p = P(); q = P(); return cnt * 10 + p.x + q.x; }|34"
    "class P { x: int; y: int; def __init__(self, c: int) { self.x = 1; if (c > 0) { self.y = 2; } else { self.y = 3; } } } def main() { p = P(1); q = P(0); return p.y * 10 + q.y; }|23"
    # step 61: __init__ を普通のメソッドとして明示的に呼ぶこともできる
    "class P { x: int; def __init__(self, a: int) { self.x = a; } } def main() { p = P(1); p.__init__(5); return p.x; }|5"
    # step 76: クラス名と同名の変数は値として扱い、比較式を構築と誤認しない
    "class Pair { x: int; def __init__(self, x: int) { self.x = x; } } def main() { Pair = 5; if (Pair < 10 > 3) { return 42; } return 0; }|42"
    # step 78: レジスタ名と同名のグローバル変数・関数が壊れない
    "si = 40; def main() { return si + 2; }|42"
    "sp = 1; bp = 2; ax = 3; def main() { return sp + bp + ax + 36; }|42"
    "def si() -> int { return 42; } def main() { return si(); }|42"
    "def r8() -> int { return 40; } def main() { f = r8; return f() + 2; }|42"
    # step 83: 呼ばれない実体化メソッドの本体エラーは報告されない
    # （実体化メソッドの遅延検査）
    "class Wrap<T> { v: T; def __init__(self, v: T) { self.v = v; } def broken(self) -> int { return self.v + \"x\"; } def get(self) -> T { return self.v; } } def main() { w = Wrap<int>(3); return w.get(); }|3"
    # step 99: 使われない __init__ オーバーロードの未初期化は誤検出しない
    # （初期化チェックは検査済みの本体だけに効く。step 83 と同じ割り切り）
    "class P<T> { x: int; y: int; def __init__(self, v: T) { self.x = 1; self.y = 2; } def __init__(self, a: [T], v: T) { self.x = 1; } def get(self) -> int { return self.x + self.y; } } def main() { p = P(3); return p.get(); }|3"
    # step 79: 後方で定義されるグローバルを関数から読む（前方参照）
    "def f() -> int { return g; } g = 42; def main() { return f(); }|42"
    "def f() -> int { return g + 1; } def main() { return f(); } g = 41;|42"
    # step 79: 関数名を値として使う形は従来どおり
    "def inc(v: int) -> int { return v + 1; } def apply(f: fn(int) -> int, v: int) -> int { return f(v); } def main() { return apply(inc, 41); }|42"
    # step 79: ユーザー定義クラスの __bool__ で条件分岐する
    "class Box { n: int; def __init__(self, n: int) { self.n = n; } def __bool__(self) -> bool { return self.n > 0; } } def main() { a = Box(0); b = Box(3); if (a) { return 1; } if (b) { return 42; } return 0; }|42"
    # step 79: while の条件に Deque を直接書く（空になるまで）
    "def main() { q = Deque(); q.push_back(1); q.push_back(2); q.push_back(3); n = 0; while q { q.pop_front(); n = n + 1; } return n; }|3"
    # step 80: `@?` は while の糖衣（波括弧形・コロン形とも test_stmt で検証）
    "def main() { n = 5; s = 0; @? n > 0 { s = s + n; n = n - 1; } return s; }|15"
    # step 80: `@?` の条件でもユーザー定義 __bool__ が効く
    "class Box { n: int; def __init__(self, n: int) { self.n = n; } def __bool__(self) -> bool { return self.n > 0; } def dec(self) -> int { self.n = self.n - 1; return self.n; } } def main() { b = Box(3); c = 0; @? b { b.dec(); c = c + 1; } return c; }|3"
    # step 81: 安全添え字 a?[i][j]。単独は bool、比較では範囲外が
    # 比較全体を偽にする。step 78 でエラーだった if の形が通る回帰
    "def main() { a = [10, 20]; r = 0; if a?[0] == 10: r = 42; return r; }|42"
    "def main() { a = [1, 2]; if (a?[2]) { return 1; } if (a?[1]) { return 42; } return 0; }|42"
    "def main() { a = [1]; if (a?[5] != 1) { return 1; } if (a?[0] != 2) { return 42; } return 0; }|42"
    "def main() { a = [[[1, 2], [3, 4]], [[5, 6], [7, 8]]]; if (a?[1][0][1] == 6) { return 42; } return 0; }|42"
    "def main() { a = [[[1, 2], [3, 4]], [[5, 6], [7, 8]]]; if (a?[1][2][0] == 7) { return 1; } if (a?[0][1][5] == 4) { return 1; } return 42; }|42"
    "def main() { a = [1]; if (a?[-1] == 1) { return 1; } return 42; }|42"
    "def main() { s = \"abc\"; if (s?[1]) { return 42; } return 0; }|42"
    "def main() { s = \"abc\"; if (s?[3] == \"x\") { return 1; } if (s?[-1] == \"x\") { return 1; } return 42; }|42"
    "def main() { g = [\"ab\", \"cd\"]; c = g[{0, 1}]; if (g?[{1, 0}] && g?[{0, 1}]) { return 42; } return 0; }|42"
    "def main() { g = [\"ab\", \"cd\"]; if (g?[{0, 2}] == \"x\") { return 1; } if (g?[{2, 0}] == \"x\") { return 1; } return 42; }|42"
    "def main() { a = [5]; if (5 == a?[0] && 6 == a?[1]) { return 1; } return 42; }|42"
    "cnt = 0; def idx() -> int { cnt = cnt + 1; return 5; } def main() { a = [1, 2]; r = 0; if (a?[idx()] == 1) { r = 1; } return cnt * 10 + r; }|10"
    "def main() { a = [10, 20]; if (a?[1] > 15 && a?[1] >= 20) { return 42; } return 0; }|42"
    "def main() { a = [10, 20]; if (a?[5] > 1) { return 1; } if (a?[5] >= 0) { return 1; } return 42; }|42"
    # step 85: スライス。対象と境界は1回だけ評価される
    "cnt = 0; def lo() -> int { cnt = cnt + 1; return 1; } def hi() -> int { cnt = cnt + 10; return 4; } def tgt() -> str { cnt = cnt + 100; return \"abcdef\"; } def main() { s = tgt()[lo():hi()]; if (s == \"bcd\") { return cnt; } return 0; }|111"
    # step 85: 入れ子ループの中のスライス（step 82 の教訓の回帰）
    "def main() { n = 0; i = 0; while (i < 3) { j = 0; while (j < 3) { n = n + \"abcdef\"[i:j + 3].len; j = j + 1; } i = i + 1; } return n; }|27"
    # step 85: 注釈つき引数へのスライスと、期待型で対象の型を採る形
    "def f(s: str) -> str { return s[1:3]; } def main() { if (f(\"hello\") == \"el\") { return 42; } return 0; }|42"
    "def f(a) -> int { r: [int] = a[1:3]; return r.len; } def main() { return f([10, 20, 30, 40]) + 40; }|42"
    # step 85: スライスの評価順は対象→下限→上限（Luna レビューの回帰）
    "log = \"\"; def tgt() -> str { log = log + \"T\"; return \"abcdef\"; } def lo2() -> int { log = log + \"L\"; return 1; } def hi2() -> int { log = log + \"H\"; return 4; } def main() { s = tgt()[lo2():hi2()]; if (log == \"TLH\" && s == \"bcd\") { return 42; } return 0; }|42"
    # step 87: 32ビットに収まらない整数リテラルがアセンブラエラーに
    # ならず使えること（代入・比較・配列要素）
    "def main() { x = 2147483648; if (x == 2147483648) { return 42; } return 0; }|42"
    "def main() { if (9223372036854775807 - 9223372036854775806 == 1) { return 42; } return 0; }|42"
    "def main() { a = [3000000000, 5]; return (a[0] + a[1] - 3000000000) + 37; }|42"
    # step 87: 配列リテラルは評価ごとに新しい配列になる（ループ内での
    # 再評価で前に保持した配列が化けない／関数から返しても化けない）
    "def main() { first = [0]; i = 0; while (i < 2) { a = [i]; if (i == 0) { first = a; } i = i + 1; } return first[0] + 42; }|42"
    "def one(x: int) -> [int] { return [x]; } def main() { a = one(11); b = one(22); return a[0] + 31; }|42"
    # step 87: リテラルの要素に関数呼び出しがあっても正しい（要素の
    # 評価の間、先頭ポインタをスタックに退避する形の回帰。呼び出しの
    # アラインメントは emit_call が実行時に rsp&15 で調整する）
    "def f(x: int) -> int { return x * 2; } def main() { a = [f(1), f(2), f(3)]; return a[0] + a[1] + a[2] + 30; }|42"
    "def f(x: int) -> int { return x + 1; } def main() { b = [[f(1)], [f(2)]]; return b[0][0] + b[1][0] + 37; }|42"
    # step 87: append で要素型が確定し、育てたグリッドでも安全添え字の
    # 範囲チェックと Pos 添え字の深さ判定が効く
    "def main() { rows = []; rows.append([7]); if (rows[0]?[5]) { return 1; } if (rows[0]?[0]) { return 42; } return 0; }|42"
    "def main() { d = []; d.append([0, 0]); d.append([0, 0]); d[{1, 1}] = 42; return d[{1, 1}]; }|42"
    # step 87: 複合代入・++ は代入先の添え字・オブジェクト式を1回だけ
    # 評価する（副作用つき添え字と、呼び出し結果へのフィールド代入）
    "cnt = 0; def idx() -> int { cnt = cnt + 1; return cnt - 1; } def main() { a = [10, 20]; a[idx()] += 5; if (a[0] == 15 && a[1] == 20 && cnt == 1) { return 42; } return 0; }|42"
    "class B { v: int; def __init__(self, v: int) { self.v = v; } } boxes: [B] = []; def mk() -> B { b = B(10); boxes.append(b); return b; } def main() { mk().v += 32; return boxes[0].v; }|42"
    # step 87: 矢印の pop 先（代入先になる側）は従来どおり新しい変数の
    # 定義として扱える（値側の検査を締めても壊れないこと）
    "def main() { q = Deque(int); q <- 42; x <- q; return x; }|42"
    "def main() { q = Deque(int); q <- 7; w = 0; q -> w; return w + 35; }|42"
    # step 88: 異型 `==` をエラーにしても、正当な形は壊れないこと。
    # bool と int の比較（実体が同じ 0/1 の int 値）と、型が分からない
    # 値との比較（緩く通す）
    "def main() { b = 1 == 1; if (b == 1 && 1 == b && b == true) { return 42; } return 0; }|42"
    "def g(x) { return x; } def main() { if (g(1) == 1 && g(1) != 2) { return 42; } return 0; }|42"
    # step 88: ジェネリック本体の [T] と [int] の比較は緩く通り、
    # 実体化された時点で具体型として判定される
    "class Box88<T> { v: [T]; def __init__(self, v: [T]) { self.v = v; } def same(self, y: [int]) -> bool { return self.v == y; } } def main() { b = Box88<int>([1, 2]); if (b.same([1, 2])) { return 42; } return 0; }|42"
    # step 88: 定義なしで呼べる外部関数（署名表にあるもの）は従来
    # どおり呼べる
    "def main() { putchar(65); return ret3() + add(2, 3) + 34; }|42"
    # step 91: オーバーロードは引数の型と個数で解決される。bool と
    # int は別型。prelude 関数にも別署名で追加できる
    "def f(x: int) -> int { return 1; } def f(x: str) -> int { return 2; } def main() { return f(1) * 10 + f(\"a\"); }|12"
    "def f(x: int) -> int { return 1; } def f(x: int, y: int) -> int { return 2; } def main() { return f(1) * 10 + f(1, 2); }|12"
    "def f(x: int) -> int { return 1; } def f(x: bool) -> int { return 2; } def main() { b = 1 < 2; return f(0) * 10 + f(b); }|12"
    "class C { def m(self, x: int) -> int { return 1; } def m(self, x: str) -> int { return 2; } } def main() { c = C(); return c.m(1) * 10 + c.m(\"a\"); }|12"
    "def zero_int(x: str) -> int { return 7; } def main() { return zero_int() + zero_int(\"a\"); }|7"
    # step 91: 引数なしの main が入口になり、同名の別署名は共存できる
    "def main(x: int) -> int { return 1; } def main() { return 42; }|42"
    # step 91: 関数型を引数に取るオーバーロード同士でラベルが衝突
    # しないこと（fn 型の表記には引数の個数も入る）
    "def f(g: fn() -> fn(int) -> str) -> int { return 1; } def f(g: fn(fn() -> int) -> str) -> int { return 2; } def main() { a: fn() -> fn(int) -> str = () -> fn(int) -> str => (x: int) -> str => \"a\"; b: fn(fn() -> int) -> str = (g: fn() -> int) -> str => \"b\"; return f(a) * 10 + f(b); }|12"
    # step 92: 可変引数の min / max と abs。ユーザ定義の同名関数が
    # あればそちらが優先される（print と同じ方針）
    "def main() { return min(3, 5) * 10 + max(3, 5) + 7; }|42"
    "def min(a: int, b: int) -> int { return a - b; } def main() { return min(45, 3); }|42"
    "def main() { return abs(0 - 42); }|42"
    # step 195: 符号・ゼロ・int 最小値と、積より先に割る lcm
    "def main() { if (gcd(18, 24) == 6 && gcd(-18, 24) == 6 && gcd(18, -24) == 6 && gcd(-18, -24) == 6) { return 42; } return 0; }|42"
    "def main() { if (gcd(0, 0) == 0 && gcd(-18, 0) == 18 && gcd(0, -24) == 24) { return 42; } return 0; }|42"
    "def main() { if (lcm(18, 24) == 72 && lcm(-18, 24) == 72 && lcm(18, -24) == 72 && lcm(-18, -24) == 72) { return 42; } return 0; }|42"
    "def main() { if (lcm(0, 0) == 0 && lcm(-18, 0) == 0 && lcm(0, -24) == 0) { return 42; } return 0; }|42"
    "def main() { lo = -9223372036854775807 - 1; if (gcd(lo, -1) == 1 && gcd(lo, 6) == 2 && gcd(6, lo) == 2 && lcm(lo, 0) == 0) { return 42; } return 0; }|42"
    "def main() { if (lcm(4000000000, -6000000000) == 12000000000) { return 42; } return 0; }|42"
    # step 93: f-string。埋め込み・連結・後置（添え字・len）が通常の
    # str と同じに効くこと（出力の照合は io テスト側）
    "def main() { x = 40; s = f\"{x + 2}\"; if (s == \"42\") { return 42; } return 0; }|42"
    "def main() { s = f\"a{1}b{2}c\"; if (s.len == 5 && s[4] == \"c\") { return 42; } return 0; }|42"
    "def main() { s = f\"\{\}\"; if (s == \"{}\") { return 42; } return 0; }|42"
    "def main() { s = f\"{f\"{7}\"};\"; if (s == \"7;\") { return 42; } return 0; }|42"
    # step 93: 入れ子の f-string の式部にある波括弧入りの文字列で、
    # 外側の補間の終端を誤認しないこと
    "def main() { s = f\"{f'{'}'}'}\"; if (s == \"}\") { return 42; } return 0; }|42"
    "def main() { s = f\"{f\"{ '}' }\"}\"; if (s == \"}\") { return 42; } return 0; }|42"
    "def main() { s = f\"\" + f\"x\"; t = 'q'; u = f'{t}'; if (s == \"x\" && u == \"q\") { return 42; } return 0; }|42"
    # step 97: `&` / `*` の正当な利用（ディープコピーしたくないときの
    # 逃げ道）。アドレスは変数に保持でき、算術・比較・戻り値推論でも
    # アドレスとして受け渡せる
    "def inc(p) { *p = *p + 1; } def main() { x = 41; inc(&x); return x; }|42"
    "def main() { x = 1; p = &x; *p = 42; return x; }|42"
    "def f(p) { (*p)[0] = 42; } def main() { a = [1, 2, 3]; f(&a); return a[0]; }|42"
    "def set_first(p, v) { *p = v; } def main() { a = [1, 2, 3]; set_first(&a[0], 42); return a[0]; }|42"
    "def main() { a = [1, 2, 3]; p = &a[0]; p = p + 8; *p = 42; return a[1]; }|42"
    "g = 7; def get() { return &g; } def main() { p = get(); *p = 42; return g; }|42"
    "def main() { a = [1, 2, 3]; if (&a[0] < &a[1] && &a[0] == &a[0]) { return 42; } return 0; }|42"
    "class Pt { x: int; def __init__(self, x: int) { self.x = x; } } def main() { pt = Pt(1); p = &pt.x; *p = 42; return pt.x; }|42"
    # step 97: `>` / `>=` はパース時に `<` / `<=` へ正規化されるため、
    # アドレスの比較もそのまま効く
    "def main() { a = [1, 2, 3]; if (&a[1] > &a[0] && &a[2] >= &a[1]) { return 42; } return 0; }|42"
    # step 104 修正: 利用者が別シグネチャで chr を定義した場合、
    # その呼び出しは利用者側へ解決され、prelude chr の定数範囲
    # チェックは掛からない
    "def chr(s: str) -> int { return 42; } def main() { return chr(\"a\"); }|42"
    # step 138: `!!式` は従来どおり not の二重適用（exit の糖衣は
    # 直後が文の終わりの場合だけ）
    "def main() { b = !!true; if (b) { return 42; } return 0; }|42"
    "def main() { x = true; !!x; return 7; }|7"
    "def main() { if (!!false) { return 1; } return 42; }|42"
    # step 147: 未定義検査はフロー非感応。複合代入の後に通常の束縛が
    # あれば通る（複合代入自体は定義にならないが、定義は別にある）
    "def main() { x += 1; x = 10; return 0; }|0"
    "def main() { x = 1; x += 1; if (x == 2) { return 42; } return 0; }|42"
)

error_tests=(
    # step 285: フィールドへ代入する値の型を検査する
    'class C { n: int; } def main() { c = C(); c.n = "abc"; }|フィールド`n`の型は`int`ですが、`str`が代入されています'
    'class C { n: int; def __init__(self) { self.n = "a"; } } def main() { C(); }|フィールド`n`の型は`int`ですが、`str`が代入されています'
    'class C { s: [char]; } def main() { c = C(); a = [99, 100]; c.s = a; }|フィールド`s`の型は`\[char\]`ですが、`\[int\]`が代入されています'
    'class C { n: int; } def main() { c = C(); c.n += "a"; }|フィールド`n`の型は`int`ですが、`str`が代入されています'
    'class C { n: int; m: int; } def main() { c = C(); c.m, c.n = 1, true; }|フィールド`n`の型は`int`ですが、`bool`が代入されています'
    'class C { b: bool; } def main() { c = C(); q = Deque(zero_int); q <- 1; q -> c.b; }|フィールド`b`の型は`bool`ですが、`int`が代入されています'
    'class C<T> { v: T; def __init__(self, v: T) { self.v = v; } def bad(self) { self.v = 1; } } def main() { c = C("a"); c.bad(); }|フィールド`v`の型は`str`ですが、`int`が代入されています'
    'def main() { for x, y in zip([1], [2], [3]) {} }|同じ個数のループ変数'
    'def main() { x,y@[1].enum,[2] {} }|糖衣を使えません'
    'def main() { for x, y in zip([1], 2) {} }|配列または文字列が必要です'
    "class P { x: int; def __init__(self, x: int) { self.x = x; } } def main() { s = Set<P>(); s.add(P(1)); return 0; }|メソッド\`__hash__\`は定義されていません"
    'def main() { a = 1; b = 2; return a<=>b; }|式には使えません'
    'def main() { a = 1; b = 2; x = (a<->b); }|式には使えません'
    'def main() { a = 1; b = "x"; a<=>b; }|両辺は同じ型'
    'def main() { a = [1]; b = ["x"]; a<->b; }|両辺は同じ型'
    'def main() { a = 1; a<->2; }|書き換え可能な場所'
    'def f(ro a: [int]) { a[0]<=>a[1]; } def main() { f([2, 1]); }|書き換え可能な場所'
    "def main() { return INF /^ 2; }|演算子\`/^\`はint同士にのみ使えます"
    "def main() { return \"a\" /^ 2; }|演算子\`/^\`はint同士にのみ使えます"
    'class NoHash { x: int; } def main() { a: [NoHash] = []; a.unique(); }|クラス`NoHash`にメソッド`__hash__`は定義されていません'
    # step 240: クラス外の読み取り・代入・関数値呼び出しはフィールド名つきで拒否する
    'class Box { private value: int; } def main() { b = Box(); return b.value; }|フィールド`value`はprivate'
    'class Box<T> { private value: T; def __init__(self, v: T) { self.value = v; } } def main() { b = Box(0); b.value = 1; }|フィールド`value`はprivate'
    'class Box { private value: int; } class Other { def read(self, b: Box) -> int { return b.value; } } def main() { return Other().read(Box()); }|フィールド`value`はprivate'
    'def main() { q = Deque(); return q.buf.len; }|フィールド`buf`はprivate'
    'def main() { q = Deque(); q.head = 1; }|フィールド`head`はprivate'
    'def main() { q = Deque(); q.n += 1; }|フィールド`n`はprivate'
    # step 273: prelude の内部フィールド
    'def main() { d: Dict<int, int> = Dict(zero_int); return d.count; }|フィールド`count`はprivate'
    'def main() { h: Heap<int> = Heap(); h._n = 1; }|フィールド`_n`はprivate'
    'def main() { d = DSU(2); return d._n; }|フィールド`_n`はprivate'
    'def main() { return mint99(1)._v; }|フィールド`_v`はprivate'
    'def main() { return mint17(1)._v; }|フィールド`_v`はprivate'
    'def main() { return frac(1)._num; }|フィールド`_num`はprivate'
    'def main() { it = "ab".__iter__(); return it.i; }|フィールド`i`はprivate'
    'def main() { it = (0..3).__iter__(); return it.cur; }|フィールド`cur`はprivate'
    'def add(a: int, b: int) -> int { return a + b; } def main() { s = SegTree(4, 0, add); act: Act<int, int> = Act(0, add, add); t = LazySegTree(4, 0, add, act); return t.lz.len; }|フィールド`lz`はprivate'
    'def main() { t = SegTree([1, 2], 0, _1 + _2); return t.op(1, 2); }|フィールド`op`はprivate'
    'def main() { t = SegTree([1, 2], 0, _1 + _2); t.op = (a: int, b: int) => a * b; }|フィールド`op`はprivate'
    'def main() { return 1 if 1 else 2; }|条件式の条件には bool が必要です'
    "def main() { return 1?1|2; }|条件式の条件には bool が必要です"
    'def main() { return 1 if true else false; }|条件式の分岐の型が一致しません'
    "def main() { return [1]?true|[false]; }|条件式の分岐の型が一致しません"
    'def main() { return ([1], 2) if false else ([1], false); }|条件式の分岐の型が一致しません'
    'def main() { return 1 if true; }|条件式には else が必要です'
    # step 190: 条件付き更新には書き換え可能なスカラーの場所が必要
    "def main() { chmin(3, 2); }|第1引数には代入可能な場所が必要"
    "def f(ro a: [int]) { chmax(a[0], 2); } def main() { f([1]); }|読み取り専用の場所"
    "def main() { a = (1, 2); chmin(a, (0, 1)); }|第1引数には"
    "def main() { a = 1; chmax(a, INF); }|第2引数には"
    "def main() { a = 1; chmin(a); }|引数が2個必要"
    "def main() { exit(1, 2); return 0; }|関数\`exit\`の引数は0個か1個ですが、2個が指定されています"
    "def f() -> str { return 42; } def main() { return 0; }|の戻り値は\`str\`ですが、\`int\`が返されています"
    "def f() { { if (1) { return [1]; } return 42; } } def main() { return 0; }|の戻り値は\`\\[int\\]\`ですが、\`int\`が返されています"
    # step 136 修正: 値なし return と値あり return の混合は順序に
    # よらずエラー（値なしが先だと型だけ確定して無言で通っていた）
    "def f(x) { ?x>3: return; return 5; } def main() { return 0; }|前に値なしで return しているため戻り値はありませんが、\`int\`が返されています"
    "def f(x) { ?x>3: return 5; return; } def main() { return 0; }|の戻り値は\`int\`ですが、値なしで return しています"
    "def f(x) { if (x > 3) { return; } else { return 5; } } def main() { return 0; }|前に値なしで return しているため戻り値はありませんが、\`int\`が返されています"
    "def f(x) { ?x>3: <-; return 5; } def main() { return 0; }|前に値なしで return しているため戻り値はありませんが、\`int\`が返されています"
    "def f(x) { ?x>3: return; <- 5; } def main() { return 0; }|前に値なしで return しているため戻り値はありませんが、\`int\`が返されています"
    # step 140: `-> void` 注釈と暗黙リターン廃止
    "def f() -> void { return 5; } def main() { return 0; }|の戻り値は\`void\`ですが、値が返されています"
    "def f() -> void { <- 5; } def main() { return 0; }|の戻り値は\`void\`ですが、値が返されています"
    $'def main():\n    g = (x: int) -> void =>:\n        return x\n    g(1)\n    return 0\n|の戻り値は`void`ですが、値が返されています'
    "def f(x: void) { return 0; } def main() { return 0; }|型\`void\`は関数の戻り値の位置にのみ書けます"
    "class C { x: void; def __init__(self) { } } def main() { return 0; }|型\`void\`は関数の戻り値の位置にのみ書けます"
    "def main() { x: [void] = []; return 0; }|型\`void\`は関数の戻り値の位置にのみ書けます"
    "def f() -> void { return; } def main() { x = f(); return 0; }|戻り値のない呼び出しは値として使えません"
    "def f() { 42; } def main() { x = f(); return 0; }|戻り値のない呼び出しは値として使えません"
    "def f() -> void { return; } def main() { return f(); }|戻り値のない呼び出しは return できません"
    # step 140 修正ラウンド2: 消費側の型が未確定な位置でも void の
    # 値をエラーにする（型なし引数・配列リテラルの要素・内包表記の
    # 要素・fill 形）。文として捨てられる位置は引き続き合法
    "def f() -> void { return; } def g(x) { return 0; } def main() { g(f()); return 0; }|戻り値のない呼び出しは値として使えません"
    "def f() { return; } def g(x) { return 0; } def main() { g(f()); return 0; }|戻り値のない呼び出しは値として使えません"
    "class C { def m(self, x) { return 0; } } def f() -> void { return; } def main() { c = C(); c.m(f()); return 0; }|戻り値のない呼び出しは値として使えません"
    "class C { x: int; def __init__(self, x) { self.x = x; } } def f() -> void { return; } def main() { c = C(f()); return 0; }|戻り値のない呼び出しは値として使えません"
    "def f() -> void { return; } def main() { a = [f()]; return 0; }|戻り値のない呼び出しは値として使えません"
    "def f() -> void { return; } def main() { a = [f() for i in 0..3]; return 0; }|戻り値のない呼び出しは値として使えません"
    "def f() -> void { return; } def main() { a = [f(); 3]; return 0; }|戻り値のない呼び出しは値として使えません"
    "class I { def __has_next__(self) -> bool { return 1 == 1; } def __next__(self, x: int) -> int { return x; } } class B { def __iter__(self) -> I { return I(); } } def main() { for i in B() { } return 0; }|\`__next__\`は引数を取れません"
    "class Q { a: int; def __init__(self, a: int) { self.a = a; } } def main() { for i in Q(1) { } return 0; }|型の値は反復できません"
    "def main() { a = [1,2,3]; return a.5; }|数値\`5\`が指定されています"
    "def main() { return 1; } /*|コメントを閉じる"
    "def main() { return $; }|数値が必要ですが、\`$\`が見つかりました"
    "def main() { return #; }|数値が必要ですが、ファイルの末尾に達しました"
    "def main() { return (1 + 2; }|\`)\`が必要ですが、\`;\`が見つかりました"
    "def main() { return }; }|数値が必要ですが、\`}\`が見つかりました"
    "def main() { s = \"abc; return 1; }|文字列を閉じる"
    "def main() { s = 'abc; return 1; }|文字列を閉じる"
    "def main() { x: int = 1 < 2; return 0; }|が代入されています"
    "def main() { x = 1; x = 1 < 2; return 0; }|が代入されています"
    "def main() { x: foo = 1; return 0; }|は定義されていません"
    "def main() { (1 + 2): int = 3; return 0; }|型注釈は変数にだけ付けられます"
    "def main() { a, b = 1; return 0; }|個数が一致しません"
    "def main() { s = in_line[3]; return 0; }|に添え字は付けられません"
    "def main() { a = [1, 1 < 2]; return 0; }|が含まれています"
    "def main() { x = 5; return x[0]; }|添え字は使えません"
    "def main() { a = [1, 2]; return a[1 < 2]; }|添え字には\`int\`が必要ですが"
    "def main() { a = [1, 2]; a[0] = 1 < 2; return 0; }|配列の要素は\`int\`ですが"
    "def main() { a = [0; 1 < 2]; return 0; }|長さには\`int\`が必要ですが"
    "def add(x: int, y: int) -> int { return x + y; } def main() { return add(1, 1 < 2); }|引数には\`int\`が必要ですが"
    "def add(x: int, y: int) -> int { return x + y; } def main() { return add(1); }|引数は2個ですが"
    "def f() -> int { return 1 < 2; } def main() { return 0; }|戻り値は\`int\`ですが"
    "def f() { if (1) { return 1; } return 1 < 2; } def main() { return 0; }|戻り値は\`int\`ですが"
    "class P { x: int; x: int; } def main() { return 0; }|フィールド\`x\`は既に定義されています"
    "class P { x: int; } def f(p: P) -> int { return 1; } def main() { return f(0); }|引数には\`P\`が必要ですが"
    "class P { x: int; } def main() { v: P = 1; return 0; }|変数\`v\`の型は\`P\`ですが"
    "def main() { x = 1 y = 2; return 0; }|文の終わりには\`;\`か改行が必要です"
    "class P { x: int y: int; } def main() { return 0; }|フィールドの終わりには\`;\`か改行が必要です"
    "class P { def f() { return 1; } } def main() { return 0; }|最初の引数\`self\`が必要です"
    "class P { x: int; } def f(p: P) { return p.y; } def main() { return 0; }|フィールド\`y\`は定義されていません"
    "def main() { x = 5; return x.foo; }|クラス\`int\`にフィールド\`foo\`は定義されていません"
    "class P { x: int; def __init__(self, x: int) { } } def main() { p = P(1, 2); return 0; }|の\`__init__\`の引数は1個ですが、2個が指定されています"
    "class P { x: int; def __init__(self, x: int) { } } def main() { p = P(1 < 2); return 0; }|の\`__init__\`の引数には\`int\`が必要ですが、\`bool\`が指定されています"
    "def f() { c: bool = getchar(); return 1; } def main() { return 0; }|の型は\`bool\`ですが、\`int\`が代入されています"
    "def main() { x = 5; return x.foo(); }|クラス\`int\`にメソッド\`foo\`は定義されていません"
    "class P { x: int; } def f(p: P) { return p.m(); } def main() { return 0; }|メソッド\`m\`は定義されていません"
    "class P { x: int; def add(self, a: int) -> int { return self.x + a; } } def f(p: P) { return p.add(1, 2); } def main() { return 0; }|メソッド\`add\`の引数は1個ですが、2個が指定されています"
    "class P { x: int; def add(self, a: int) -> int { return self.x + a; } } def f(p: P) { return p.add(1 < 2); } def main() { return 0; }|メソッド\`add\`の引数には\`int\`が必要ですが、\`bool\`が指定されています"
    "def m(a: int, b: int, c: int, d: int, e: int, f: int, g: int) -> int { return a; } def main() { return 0; }|引数は6個までですが、7個が指定されています"
    "def main() { a = [1,2,3]; return a.len(1); }|\`len\`の引数は0個ですが、1個が指定されています"
    "class P { x: int; def add(self, a: int) -> int { return self.x + a; } } def f(p: P) { return p.add; } def main() { return 0; }|メソッド\`add\`には引数が必要ですが、括弧なしで使われています"
    "def main() { a = [1,2,3]; a.len = 5; return 0; }|\`len\`には代入できません"
    "class P { x: int; def get(self) -> int { return self.x; } } def f(p: P) { p.get = 5; return 1; } def main() { return 0; }|メソッド\`get\`には代入できません"
    "class P { x: int; y: int; def __init__(self) { self.x = 1; } } def main() { p = P(); return p.x; }|フィールド\`y\`が初期化されていません"
    "class P { x: int; y: int; def __init__(self, c: int) { self.x = 1; if (c) { self.y = 2; } } } def main() { p = P(1); return p.x; }|フィールド\`y\`が初期化されていません"
    "class P { x: int; y: int; def __init__(self, c: int) { self.x = 1; while (c) { self.y = 2; c = 0; } } } def main() { p = P(1); return p.x; }|フィールド\`y\`が初期化されていません"
    # step 99: ジェネリッククラスでも、実際に使われる __init__ の未初期化は従来どおり診断される
    "class P<T> { x: int; y: int; def __init__(self, v: T) { self.x = 1; } def get(self) -> int { return self.x; } } def main() { p = P(3); return p.get(); }|フィールド\`y\`が初期化されていません"
    "class P { x: int; def __init__(self, x: int) { self.x = x; } } def main() { p = P(1); q = P(2); r = p + q; return 0; }|演算子\`+\`は定義されていません"
    "def main() { return 1 + (1 < 2); }|演算子\`+\`は使えません"
    "def main() { a = [1]; b = a + 1; return 0; }|型の値に演算子\`+\`は使えません"
    "class P { x: int; def __init__(self, x: int) { self.x = x; } } def main() { p = P(1); q = P(2); if (p < q) { return 1; } return 0; }|演算子\`<\`は定義されていません"
    "class P { x: int; def __init__(self, x: int) { self.x = x; } } def main() { p = P(1); return p[0]; }|型の値に添え字は使えません"
    "class Arr { a: [int]; def __init__(self) { self.a = [0; 3]; } def __getitem__(self, i: int) -> int { return self.a[i]; } } def main() { arr = Arr(); arr[0] = 1; return 0; }|\`__setitem__\`は定義されていません"
    "def main() { if ([1] < [2]) { return 1; } return 0; }|型の値に演算子\`<\`は使えません"
    "def main() { a = [1]; b = a - a; return 0; }|型の値に演算子\`-\`は使えません"
    "def main() { s = \"abc\"; s[0] = 65; return 0; }|クラス\`str\`のメソッド\`__setitem__\`の引数には\`str\`が必要ですが、\`int\`が指定されています"
    "class Q { x: int; } def main() { print(Q()); return 0; }|型の値は print できません"
    "def main() { x = int(42); return 0; }|はクラスではありません"
    "def main() { eprint(1, 2); return 0; }|引数は1個ですが、2個が指定されています"
    "class P<T> { a: T; } def main() { p = P(); return 0; }|型引数を推論できません"
    "class P<A, B, C, D, E> { x: int; } def main() { return 0; }|型パラメータは4個までですが、5個が指定されています"
    "class P<A, B> { x: A; y: B; def __init__(self, x: A, y: B) { self.x = x; self.y = y; } } def main() { p: P<int> = P(1, 2); return 0; }|型引数は2個ですが、1個が指定されています"
    "def f(p: P<int, int, int, int, int>) -> int { return 1; } class P<A, B, C, D, E> { x: int; } def main() { return 0; }|型パラメータは4個までですが、5個が指定されています"
    "class B1<T> { v: T; def __init__(self, v: T) { self.v = v; } } class B2<T> { v: T; def __init__(self, v: T) { self.v = v; } } class W<T> { v: B1<T>; def __init__(self, v: B1<T>) { self.v = v; } } def main() { w = W(B2(5)); return 0; }|型引数を推論できません"
    "class P { x: int; def __init__(self, x: int) { self.x = x; } } def main() { d: Dict<P, int> = Dict(zero_int); d[P(1)] = 1; return 0; }|メソッド\`__hash__\`は定義されていません"
    "def main() { d = Dict(zero_int); return 0; }|型引数を推論できません"
    "def main() { g = x => x; return 0; }|ラムダの引数の型が分かりません"
    "def id_str(s: str) -> str { return s; } def main() { f: fn(int) -> int = id_str; return 0; }|fn(int) -> int"
    "def main() { x = 5; return x(1); }|型の値は呼び出せません"
    "def twice(x: int) -> int { return x * 2; } def main() { twice += 1; return 0; }|fn(int) -> int\`型と"
    "def main() { for i in 0..3 { i = 1; } return 0; }|書き戻されないため、代入できません"
    "def main() { x = __spell_argc(1); return 0; }|引数は0個ですが、1個が指定されています"
    "def main() { x = __spell_read_file_chars(\"s\"); return 0; }|ですが、\`str\`が指定されています"
    # step 62: >> の末尾カンマは対象が必要というエラーになる
    "def main() { >> a,; return 0; }|数値が必要ですが、\`;\`が見つかりました"
    # step 65: append の対象はスロットを持つ場所だけ。一時値は書き戻せない
    "def main() { a = [1, 2]; (a + a).append(1); return 0; }|の対象は変数・フィールド・配列の要素でなければなりません"
    # step 67: dedent がどの段にも合わない場合はエラー
    "def main():
    if (1 < 2):
        x = 1
      y = 2
    return 0
|インデントが揃っていません"
    # step 67: dedent が外側の段にも合わないままトップレベルへ
    # 吸収される形もエラー（Luna レビュー指摘）
    "def f():
    x = 1
  y = 2
def main():
    return 0
|インデントが揃っていません"
    # step 67: 空の suite はエラー
    "def main():|の後に文がありません"
    # step 67: suite は頭の行より深くインデントしなければならない
    "def main():
return 0
|インデントされたブロックが必要です"
    # step 67: 空のクラス suite はエラー
    "class P:
def main():
    return 0
|インデントされたブロックが必要です"
    "def f() -> [int] { return [1]; } def main() { f().append(1); return 0; }|の対象は変数・フィールド・配列の要素でなければなりません"
    "def main() { a = [1]; a.append(1, 2); return 0; }|\`append\`の引数は1個ですが、2個が指定されています"
    "def main() { a = [1]; a.append(1 < 2); return 0; }|\`append\`の引数には\`int\`が必要ですが、\`bool\`が指定されています"
    # step 71: 文頭 `<` の出力糖衣は削除された（`<<` は残る）
    "def main() { < \"hi\"; return 0; }|数値が必要ですが、\`<\`が見つかりました"
    # step 66: 矢印は dunder プロトコルへの書き換え。持たない型には使えない
    "class P { x: int; def __init__(self, x: int) { self.x = x; } } def main() { p = P(1); p <- 1; return 0; }|値に演算子\`<-\`は使えません"
    "def main() { d: Dict<str, int> = Dict(zero_int); d <- 1; return 0; }|値に演算子\`<-\`は使えません"
    # Vec は削除済み（2026-11-29）。未定義の型としてエラーになる
    "def main() { v: Vec<int> = Vec(zero_int); return 0; }|型\`Vec\`は定義されていません"
    "def main() { q: Deque<int> = Deque(zero_int); a = 1; a <- q <- 2; return 0; }|矢印演算子は連鎖できません"
    "def main() { q: Deque<int> = Deque(zero_int); q <- 1; (1 + 2) <- q; return 0; }|代入先は変数・フィールド・配列の要素でなければなりません"
    # step 130: 配列への `<-` は append の糖衣。エラーも append と同じ
    "def main() { a = [1]; a <- \"x\"; return 0; }|\`append\`の引数には\`int\`が必要ですが、\`str\`が指定されています"
    "def f() -> [int] { return [1]; } def main() { f() <- 1; return 0; }|の対象は変数・フィールド・配列の要素でなければなりません"
    "def main() { a = [1, 2]; x = 0; x <- a; return 0; }|値に演算子\`<-\`は使えません"
    "def f(ro a: [int]) { a <- 1; } def main() { x = [1]; f(x); return 0; }|読み取り専用の引数\`a\`は書き換えられません"
    # step 70: 真理値リテラルには代入できない
    "def main() { true = 1; return 0; }|\`true\`には代入できません"
    "def main() { T = 0; return 0; }|\`T\`には代入できません"
    # step 73: `?` は文頭の if 糖衣専用で、式の中では使えない
    "def main() { x = true ? 1 : 2; return 0; }|文の終わりには\`;\`か改行が必要ですが"
    # step 76: 構築時の型引数の個数が合わない
    "def main() { q = Deque<int, int>(); return 0; }|型引数は1個ですが、2個が指定されています"
    "class Pair<A, B> { a: A; b: B; def __init__(self, a: A, b: B) { self.a = a; self.b = b; } } def main() { p = Pair<int>(1); return 0; }|型引数は2個ですが、1個が指定されています"
    # step 76: 明示的な型引数が期待型（注釈）と矛盾する
    "def main() { q: Deque<int> = Deque<str>(); return 0; }|と矛盾します"
    # step 77: Pos リテラルの要素は2個か3個だけ
    "def main() { x = (1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17); return 0; }|タプルの要素は16個までですが、17個が指定されています"
    # step 77: a[p] の次元は配列の入れ子の深さと一致しなければならない
    "def main() { a = [[1, 2], [3, 4]]; print(a[{1, 0, 1}]); return 0; }|は3次元ですが、配列の入れ子は2段です"
    "def main() { a = [1, 2]; print(a[{0, 1}]); return 0; }|は2次元ですが、配列の入れ子は1段です"
    # step 77: ゼロ化できない要素型への型渡しは、ファクトリを促すエラー
    "class Wrap { f: fn() -> int; def __init__(self, f: fn() -> int) { self.f = f; } } def main() { q = Deque(Wrap); return 0; }|ゼロ値は自動で作れないため、ファクトリを渡してください"
    # step 192: 既定値が作れない要素型には引き続きファクトリが必要
    "class Wrap { f: fn() -> int; def __init__(self, f: fn() -> int) { self.f = f; } } def main() { q = Deque<Wrap>(); return 0; }|要素型がクラスの場合はファクトリを渡してください"
    "def main() { q = Deque<fn() -> int>(); return 0; }|既定値は自動で作れないため、ファクトリを渡してください"
    # step 78: 条件の直後の `?` は、静かに飲み込まないよう位置つき
    # エラーにする（if / while / elif）。step 81 で安全添え字
    # `a?[0] == 10` が有効な形になったため、ここでは `[` を伴わない
    # `?`（a? == 10）で拒否そのものを固定する
    "def main() { a = [10, 20]; if a? == 10: print(1); return 0; }|条件の直後に\`?\`は書けません"
    "def main() { a = [10, 20]; while a? == 10: print(1); return 0; }|条件の直後に\`?\`は書けません"
    # step 80: `@?` の条件直後の `?` も同じくエラー
    "def main() { a = [10, 20]; @? a? == 10: print(1); return 0; }|条件の直後に\`?\`は書けません"
    "def main() { a = [10, 20]; if a[0] == 1: print(1); elif a? == 10: print(2); return 0; }|条件の直後に\`?\`は書けません"
    # step 79: 未定義変数の読み取りはエラー
    "def main() { return j; }|変数\`j\`は定義されていません"
    "def main() { x = y + 1; return x; }|変数\`y\`は定義されていません"
    # step 147: 未定義変数への複合代入・++/-- もエラー（対象は読まれる
    # ため、複合代入だけでは定義にならない）
    "def main() { x += 1; return 0; }|変数\`x\`は定義されていません"
    "def main() { x -= 1; return 0; }|変数\`x\`は定義されていません"
    "def main() { x *= 2; return 0; }|変数\`x\`は定義されていません"
    "def main() { x++; return 0; }|変数\`x\`は定義されていません"
    "def main() { x--; return 0; }|変数\`x\`は定義されていません"
    "def main() { y = x++; return 0; }|変数\`x\`は定義されていません"
    "x += 1|変数\`x\`は定義されていません"
    "def f() { g += 1; } def main() { return 0; }|変数\`g\`は定義されていません"
    # step 147: 添え字・メンバ対象でも、受け手が未定義ならエラー
    "def main() { a[0] += 1; return 0; }|変数\`a\`は定義されていません"
    "def main() { o.f += 1; return 0; }|変数\`o\`は定義されていません"
    # step 150: `//` は int と frac にだけ使える
    "def main() { return \"a\" // 2; }|演算子\`//\`は使えません"
    "def main() { return [1] // 2; }|演算子\`//\`は使えません"
    "def main() { return INF // 2; }|演算子\`//\`は使えません"
    # step 79: タイポ候補が1つだけ突出していればヒントを出す
    "def main() { count = 1; return cuont; }|もしかして \`count\` ですか"
    # step 79: __bool__ の無いクラスは条件に使えない
    "class P { x: int; def __init__(self, x: int) { self.x = x; } } def main() { p = P(1); if (p) { return 1; } return 0; }|条件に使えません"
    "def main() { p = (1, 2); if (p) { return 1; } return 0; }|条件に使えません"
    "class P { x: int; def __init__(self, x: int) { self.x = x; } } def main() { p = P(1); if (!p) { return 1; } return 0; }|条件に使えません"
    # step 83: 要素型に __lt__ が無い配列の sort は実体化時の型エラー
    "class NoLt { v: int; def __init__(self, v: int) { self.v = v; } def __add__(self, o: NoLt) -> NoLt { return NoLt(self.v + o.v); } def __eq__(self, o: NoLt) -> bool { return self.v == o.v; } def __ne__(self, o: NoLt) -> bool { return !(self == o); } def __hash__(self) -> int { return self.v; } def __str__(self) -> str { return self.v.__str__(); } } def main() { a = [NoLt(2), NoLt(1)]; a.sort(); return 0; }|クラス\`NoLt\`に演算子\`<\`は定義されていません"
    # step 83: 構築された実体化クラスの __init__ 本体は検査される
    # （遅延検査でも構築経由の呼び出しは拾う）
    "class Box<T> { v: T; def __init__(self, v: T) { self.v = v / \"x\"; } } def main() { b = Box<int>(3); return 0; }|演算子\`/\`は使えません"
    # step 83: 要素型に __add__ が無い配列の sum は実体化時の型エラー
    "class NoAdd { v: int; def __init__(self, v: int) { self.v = v; } def __lt__(self, o: NoAdd) -> bool { return self.v < o.v; } def __le__(self, o: NoAdd) -> bool { return self.v <= o.v; } def __eq__(self, o: NoAdd) -> bool { return self.v == o.v; } def __ne__(self, o: NoAdd) -> bool { return !(self == o); } def __hash__(self) -> int { return self.v; } def __str__(self) -> str { return self.v.__str__(); } } def main() { a = [NoAdd(2), NoAdd(1)]; print(a.sum()); return 0; }|クラス\`NoAdd\`に演算子\`+\`は定義されていません"
    # step 81: 安全添え字は読み取り専用。代入・複合代入はエラー
    "def main() { a = [10, 20]; a?[0] = 5; return 0; }|安全添え字には代入できません"
    "def main() { a = [10, 20]; a?[0] += 5; return 0; }|安全添え字には代入できません"
    # step 81: Dict は安全添え字の対象外（長さの契約が無いため）
    "def main() { d: Dict<str, int> = Dict(zero_int); if (d?[\"a\"] == 1) { return 1; } return 0; }|安全添え字は配列と文字列にだけ使えます"
    # step 81: 配列でも文字列でもない値には安全添え字は使えない
    "def main() { x = 5; if (x?[0] == 5) { return 1; } return 0; }|型の値に安全添え字は使えません"
    # step 81: 連鎖比較の中では安全添え字は使えない
    "def main() { a = [1, 2]; if (0 < a?[0] < 3) { return 1; } return 0; }|連鎖比較の中では安全添え字は使えません"
    "def main() { a = [1, 2]; if (0 < 1 < a?[0]) { return 1; } return 0; }|連鎖比較の中では安全添え字は使えません"
    # step 81: Pos の次元と深さの不一致（安全形・通常形とも）
    "def main() { a = [1, 2]; if (a?[{0, 1}] == 1) { return 1; } return 0; }|は2次元ですが、配列の入れ子は1段です"
    "def main() { g = [\"ab\"]; print(g[{0, 1, 2}]); return 0; }|は3次元ですが、配列の入れ子は2段です"
    # step 81: for のヘッダの直後の `?` は入れ子の if として
    # 飲み込まずエラーにする（step 78 の残件）
    "def main() { a = [1, 2]; x@a ? x == 1: print(1); return 0; }|for のヘッダの直後に\`?\`は書けません"
    "def main() { a = [1, 2]; for x in a ? x == 1 { print(1); } return 0; }|for のヘッダの直後に\`?\`は書けません"
    "def main() { a = [1, 2]; @a ? print(1); return 0; }|for のヘッダの直後に\`?\`は書けません"
    # step 81: 安全添え字の反復は bool を回すことになり型エラー
    "def main() { a = [1, 2]; x@a?[0] { print(x); } return 0; }|型の値は反復できません"
    # step 85: スライスは読み取り専用（代入・複合代入・複数代入）
    "def main() { s = \"abc\"; s[0:2] = \"x\"; return 0; }|スライスには代入できません"
    "def main() { a = [1, 2, 3]; a[0:2] += [9]; return 0; }|スライスには代入できません"
    "def main() { a = [1, 2, 3]; a[0:2], x = [9], 5; return 0; }|スライスには代入できません"
    # step 85: 安全添え字の中ではスライスは使えない
    "def main() { a = [1, 2, 3]; if (a?[0:2]) { return 1; } return 0; }|安全添え字の中ではスライスは使えません"
    # step 85: スライスにステップは無い
    "def main() { a = [1, 2, 3]; b = a[0:2:1]; return 0; }|スライスにステップは指定できません"
    # step 85: スライスの対象は配列と文字列だけ
    "def main() { x = 5; y = x[0:1]; return 0; }|スライスは配列と文字列にだけ使えます"
    # step 85: 対象の型が分からない場合はエラー（注釈で明示する）
    "def f(s) { return s[0:2]; } def main() { print(f(\"abc\")); return 0; }|スライスの対象の型が分かりません"
    # step 85: 境界は int でなければならない
    "def main() { s = \"abc\"; t = s[\"a\":2]; return 0; }|スライスの境界には\`int\`が必要です"
    # step 85: スライスの戻り型は要素型で具体化される（Luna レビューの回帰）
    "def main() { a = [1, 2, 3]; b: [str] = a[0:2]; return 0; }|変数\`b\`の型は\`\\[str\\]\`ですが、\`\\[int\\]\`が代入されています"
    # step 85（追加決定）: 長さがリテラルの負数ならコンパイルエラー。
    # 定数式（0 - 2 の形）も含む。変数経由の負数は実行時に 0 に
    # 丸められる（t107 が固定）
    "def main() { a = [5; -2]; return 0; }|長さに負の数は指定できません"
    "def main() { a = [5; 0 - 2]; return 0; }|長さに負の数は指定できません"
    "def main() { a = [5; 9223372036854775807 + 1]; return 0; }|長さに負の数は指定できません"
    # step 85（追加決定）: 個数形の個数がリテラルの負数でもエラー
    "def main() { >> a[-2]; return 0; }|個数に負の数は指定できません"
    "def main() { >> a[2][-1]; return 0; }|個数に負の数は指定できません"
    "def main() { >>> s[-1]; return 0; }|個数に負の数は指定できません"
    # step 131: 入力修飾子 `-` のエラー形。文字列入力には付けられず、
    # 個数形は新しく作る配列の名前だけ、対象の型は int だけ
    "def main() { >>> s-; return 0; }|入力修飾子\`-\`は文字列入力には付けられません"
    "def main() { >>> s-[2]; return 0; }|入力修飾子\`-\`は文字列入力には付けられません"
    "def main() { a = [1]; >> a-[2]; return 0; }|入力修飾子\`-\`の個数形は、新しく作る配列の名前にだけ付けられます"
    "def main() { x: inf = 0; >> x-; return 0; }|入力修飾子\`-\`は\`int\`の対象にだけ付けられます"
    "def main() { s = \"abc\"; >> s-; return 0; }|変数\`s\`の型は\`str\`ですが、\`int\`が代入されています"
    "def main() { a = [0, 0]; >> a[0]-; return 0; }|数値が必要ですが"
    # step 87: 名前の無いパラメータ／パラメータリスト途中の EOF は
    # コンパイラが落ちず位置つきエラーになる
    "def f(x: int, : str) -> bool { return true; } def main() { return 0; }|引数名が必要ですが"
    "def main (|引数名が必要ですが"
    # step 87: append で要素型が確定するため、宣言済みの戻り値型と
    # 違う要素を append して返すと検査で止まる。確定後の型違いの
    # append もエラーになる
    "def ints() -> [int] { a = []; a.append(\"wrong\"); return a; } def main() { return 0; }|戻り値は"
    "def main() { a = []; a.append(1); a.append(\"s\"); return 0; }|append\`の引数には\`int\`が必要です"
    # step 87: 矢印 push の値側でも未定義変数の検査が効く
    "def main() { q = Deque(int); q <- misspelled; return 0; }|変数\`misspelled\`は定義されていません"
    # step 88: 未定義の関数呼び出しはリンクエラーに漏らさず、位置つき
    # のコンパイルエラーにする。typo の候補も出す（step 92 で min は
    # 組み込みになったため、例は minimum に差し替え）
    "def main() { x: int = minimum(3, 5); return x; }|関数\`minimum\`は定義されていません"
    "def main() { x = getchr(); return x; }|関数\`getchr\`は定義されていません ヒント: もしかして \`getchar\` ですか"
    "def main() { nosuchfunc(); return 0; }|関数\`nosuchfunc\`は定義されていません"
    # step 214: prelude と同じ署名の再定義は従来どおりエラー。
    "def print_str(s: str) {} def main() { print_str(\"a\"); }|関数\`print_str(str)\`は既に定義されています"
    # step 88: 外部関数（署名表）も引数の個数と型を照合する
    "def main() { putchar(1, 2); return 0; }|関数\`putchar\`の引数は1個ですが"
    "def main() { fflush(\"x\"); return 0; }|関数\`fflush\`の引数には\`int\`が必要ですが"
    # step 88: 型が分からないレシーバへのメソッド・フィールドは、
    # コンパイラが落ちず位置つきエラーになる
    "def main() { y: int = nosuchfunc().m(); return y; }|関数\`nosuchfunc\`は定義されていません"
    "def f(x) { return x.m(); } def main() { y: int = f(1); return y; }|型が分からない値にメソッド\`m\`は使えません"
    "def f(x) { return x.field; } def main() { y: int = f(1); return y; }|型が分からない値にフィールド\`field\`は使えません"
    # step 88: 型が分からない値と配列リテラルの `==` でコンパイラが
    # 落ちない（未定義関数のエラーが先に出る）
    "def main() { print(nosuchfunc() == [1, 2]); return 0; }|関数\`nosuchfunc\`は定義されていません"
    # step 88: 異型同士の `==` / `!=` は無言で false にならずエラー
    "def main() { b = 1 == \"a\"; return 0; }|\`int\`型と\`str\`型の値に演算子\`==\`は使えません"
    # step 104: str の中身は内部実装（_chars）になり、旧 chars
    # フィールドへのアクセス自体がエラーになる
    "def main() { s = \"abc\"; b = s.chars[0] == \"a\"; return 0; }|フィールド\`chars\`は定義されていません"
    "def main() { b = [1, 2] == 3; return 0; }|型と\`int\`型の値に演算子\`==\`は使えません"
    "def main() { b = 3 != [1, 2]; return 0; }|\`int\`型と\`\[int\]\`型の値に演算子\`!=\`は使えません"
    "def main() { s = \"abc\"; b = s == 1; return 0; }|メソッド\`__eq__\`の引数には\`str\`が必要ですが、\`int\`が指定されています"
    "class A88 { v: int; def __init__(self, v: int) { self.v = v; } } class B88 { v: int; def __init__(self, v: int) { self.v = v; } } def main() { b = A88(1) == B88(1); return 0; }|\`A88\`型と\`B88\`型の値に演算子\`==\`は使えません"
    "class A88 { v: int; def __init__(self, v: int) { self.v = v; } } def main() { b = A88(1) == 1; return 0; }|\`A88\`型と\`int\`型の値に演算子\`==\`は使えません"
    "class A88 { v: int; def __init__(self, v: int) { self.v = v; } } def main() { b = A88(1) != \"x\"; return 0; }|\`A88\`型と\`str\`型の値に演算子\`!=\`は使えません"
    # step 88: 連鎖比較の中でも異型の `==` はエラーになる
    "def main() { b = 1 < 2 == \"a\"; return 0; }|\`bool\`型と\`str\`型の値に演算子\`==\`は使えません"
    # step 90: 型が分からない対象への安全添え字は、範囲チェックなしで
    # 通さず位置つきエラーにする（単独形と比較形の両方）
    "def g(x) { b = x?[0]; return 0; } def main() { return g([1, 2]); }|型が分からない値に安全添え字は使えません"
    "def g(x) { if (x?[0] == 1) { return 1; } return 0; } def main() { return g([1, 2]); }|型が分からない値に安全添え字は使えません"
    # step 90: 未知のエスケープと、不正な `\x` は位置つきエラー
    "def main() { s = \"a\\qb\"; return 0; }|文字列ではエスケープ"
    "def main() { s = \"\\xzz\"; return 0; }|16進数2桁が必要です"
    "def main() { s = \"\\x4\"; return 0; }|16進数2桁が必要です"
    "def main() { s = \"\\x\"; return 0; }|16進数2桁が必要です"
    # step 90: 文字列の繰り返しは str * int の向きだけ。逆向きは
    # 反射演算子の仕組みが無いため異型エラーになる
    "def main() { s = 3 * \"ab\"; return 0; }|\`int\`型と\`str\`型の値に演算子\`\*\`は使えません"
    # step 91: 同じ名前・同じ引数シグネチャの再定義はエラー（関数・
    # メソッド・クラス。戻り値型だけの違いも再定義）
    "def f(x: int) -> int { return 1; } def f(x: int) -> int { return 2; } def main() { return f(1); }|関数\`f(int)\`は既に定義されています"
    "def f(x: int) -> int { return 1; } def f(x: int) -> str { return \"a\"; } def main() { return f(1); }|関数\`f(int)\`は既に定義されています"
    "class C { def m(self, x: int) -> int { return 1; } def m(self, x: int) -> int { return 2; } } def main() { return 0; }|メソッド\`m(int)\`は既に定義されています"
    "class C { x: int; } class C { y: int; } def main() { return 0; }|クラス\`C\`は既に定義されています"
    "def zero_int() -> int { return 5; } def main() { return zero_int(); }|関数\`zero_int()\`は既に定義されています"
    # step 91: 曖昧な呼び出しと、合う候補がない呼び出しはエラー
    "def f(x: int) -> int { return 1; } def f(x: str) -> int { return 2; } def g(v) -> int { return f(v); } def main() { return g(1); }|呼び出しが曖昧です"
    "def f(x: int) -> int { return 1; } def f(x: str) -> int { return 2; } def main() { return f(true); }|合うオーバーロードがありません"
    "def f(x: int) -> int { return 1; } def f(x: str) -> int { return 2; } def main() { g = f; return 0; }|型注釈でシグネチャを指定してください"
    # step 91: ジェネリックの型引数を当てはめると同じ署名になる
    # メソッドの組は、実体化の時点でエラー（アセンブラエラーにしない）
    "class Box<T> { def store(self, v: T) -> int { return 1; } def store(self, v: int) -> int { return 2; } } def main() { b: Box<int> = Box(); return b.store(3); }|型引数を当てはめると同じ引数を持つ定義と重なります"
    # step 91: 定義側の上限（6個）を超える引数の呼び出しは、個数の
    # 合う候補なしとしてエラーになる（配列外アクセスをしない）
    "def f(a: int, b: int, c: int, d: int, e: int, g: int) -> int { return 1; } def f(a: int, b: int, c: int, d: int, e: int, g: str) -> int { return 2; } def main() { return f(1, 2, 3, 4, 5, 6, 7); }|合うオーバーロードがありません"
    # step 92: min / max は1個以上。0個は位置つきエラー
    "def main() { x = min(); return 0; }|関数\`min\`の引数は1個以上ですが"
    "def main() { x = max(); return 0; }|関数\`max\`の引数は1個以上ですが"
    # step 92: 引数の型が揃わなければエラー（配列リテラルの要素型の
    # 統一検査がそのまま効く）。`__lt__` の無い型同士もエラー
    "def main() { x = min(1, \"a\"); return 0; }|配列の要素は\`int\`ですが、\`str\`が含まれています"
    "def main() { b = min(true, false); return 0; }|クラス\`bool\`に演算子\`<\`は定義されていません"
    # step 92: abs は int 用（prelude 関数なので通常の引数照合が効く）
    "def main() { x = abs(\"a\"); return 0; }|関数\`abs\`に合うオーバーロードがありません"
    # step 93: f-string の構造エラーは全て位置つきエラー
    "def main() { s = f\"{}\"; return 0; }|f-string の\`{}\`には式が必要です"
    "def main() { s = f\"a}b\"; return 0; }|対応する\`{\`がありません"
    "def main() { x = 1; s = f'{x'; return 0; }|f-string の\`{\`を閉じる\`}\`がありません"
    "def main() { x = 1; s = f\"{x\"; return 0; }|f-string の\`{\`を閉じる\`}\`がありません"
    "def main() { s = f\"{ {1: 2}[1] }\"; return 0; }|式の中では\`{\`は使えません"
    "def main() { x = 1; s = f\"{x # y}\"; return 0; }|コメントは書けません"
    # step 226: 旧形式は波括弧ごとに新記法を案内する
    "def main() { s = f\"{{\"; return 0; }|\`{{\`は廃止されました。\`\\\\{\`に書き換えてください"
    "def main() { s = f'{1}}}'; return 0; }|\`}}\`は廃止されました。\`\\\\}\`に書き換えてください"
    # step 93: 書式指定は未対応。式の後に残る `:` で検出する
    "def main() { x = 1; s = f\"{x:03d}\"; return 0; }|書式指定（\`:\`以降）は未対応です"
    "def main() { x = 1; s = f\"{x: int}\"; return 0; }|書式指定（\`:\`以降）は未対応です"
    # step 93: 式の後に余分なものがあればエラー
    "def main() { x = 1; y = 2; s = f\"{x y}\"; return 0; }|式の後に"
    # step 93: 埋め込めるのは print と同じく `__str__` を持つ型だけ
    "def g(x) { return f\"{x}\"; } def main() { return 0; }|型が分からない値は f-string に埋め込めません"
    "class P { x: int; def __init__(self, x: int) { self.x = x; } } def main() { p = P(1); s = f\"{p}\"; return 0; }|型の値は f-string に埋め込めません"
    # step 95: 内包表記（for 節は1つだけ、ループ変数への代入は禁止、
    # 反復できない対象は for 文と同じ診断、結果は一時値なので
    # append の対象にはならない）
    "def main() { a = [1, 2]; b = [x for x in a for y in a]; return 0; }|内包表記の\`for\`節は1つだけです"
    "def main() { a = [1, 2]; b = [(x = 5) for x in a]; return 0; }|内包表記の中ではループ変数\`x\`へ代入できません"
    "def main() { a = [1, 2]; b = [x for x in a if (x = 2) == 2]; return 0; }|内包表記の中ではループ変数\`x\`へ代入できません"
    "def main() { a = [1, 2]; b = [x for x a]; return 0; }|内包表記の\`in\`が必要ですが"
    "def main() { p = Pos2(1, 2); b = [v for v in p]; return 0; }|\`Pos2\`型の値は反復できません"
    "def main() { a = [1, 2]; b = [x x@a].append(9); return 0; }|\`append\`の対象は変数・フィールド・配列の要素でなければなりません"
    # step 97: 型が確定していてアドレスでない値への `*` は位置つき
    # エラー（fill の個数に `* h` と書く元の事故の形を含む）
    "def main() { h = 3; w = 2; d = [[-1; w]; * h]; return 0; }|\`*\`にはアドレスが必要ですが、\`int\`が指定されています"
    "def main() { a = [1, 2]; x = *a; return 0; }|\`*\`にはアドレスが必要ですが、\`\[int\]\`が指定されています"
    "def main() { s = \"a\"; x = *s; return 0; }|\`*\`にはアドレスが必要ですが、\`str\`が指定されています"
    "def main() { b = true; x = *b; return 0; }|\`*\`にはアドレスが必要ですが、\`bool\`が指定されています"
    # step 97: 注釈で int と決まった変数はアドレスを入れても int と
    # して扱い、その後の `*` はエラーで一貫させる
    "def main() { y = 3; x: int = &y; return *x; }|\`*\`にはアドレスが必要ですが、\`int\`が指定されています"
    # step 97: `&` の対象が左辺値でない式は位置つきエラー
    # （以前は codegen の内部エラーになっていた）
    "def main() { x = &(1 + 2); return 0; }|\`&\`の対象は変数・要素・フィールドでなければなりません"
    # step 97: アドレス同士の加算はエラー（型不明として通すと `*` の
    # 検査を迂回できてしまう）。int − アドレスはアドレスにならない
    "def main() { x = 1; y = 2; z = &x + &y; return 0; }|\`&int\`型と\`&int\`型の値に演算子\`+\`は使えません"
    "def main() { x = 1; p = &x; return *(3 - p); }|\`*\`にはアドレスが必要ですが、\`int\`が指定されています"
    # step 102: ブロックの中で作った変数はブロックの外では見えない
    "def main() { if (1) { y = 3; } return y; }|変数\`y\`は定義されていません"
    # step 102: ループ変数もループの外では見えない（旧仕様の
    # 「最後の値を保持」は撤回）
    "def main() { s = 0; for i in 3 { s = s + i; } return i; }|変数\`i\`は定義されていません"
    # step 102: for...else の else 側でもループ変数は見えない
    "def main() { for i in 3 { } else { print(i); } return 0; }|変数\`i\`は定義されていません"
    # step 105: 負の指数の定数はコンパイルエラー（実行時の負数は 0）
    "def main() { return 2 ** -1; }|冪乗の指数に負の定数は指定できません"
    # step 105: `__pow__` を持たないクラスに `**` は使えない
    "class P { x: int; def __init__(self, x: int) { self.x = x; } } def main() { p = P(2); q = P(3); r = p ** q; return 0; }|演算子\`\*\*\`は定義されていません"
    # step 104: char は単独の型としては使えない（配列の要素としてのみ）
    "def main() { x: char = 65; return 0; }|型\`char\`は単独では使えません"
    # step 191: 単項 + には文字演算を適用しない
    "def main() { print(+'a'); }|演算子"
    # step 104: chr の定数が範囲外ならコンパイルエラー
    "def main() { print(chr(256)); return 0; }|\`chr\`の引数は0〜255の範囲でなければなりません"
    "def main() { print(chr(-1)); return 0; }|\`chr\`の引数は0〜255の範囲でなければなりません"
    # step 104 修正: 定数の判定は +, -, * の畳み込みでも効く
    "def main() { print(chr(255 + 1)); return 0; }|\`chr\`の引数は0〜255の範囲でなければなりません"
    "def main() { print(chr(1 - 2)); return 0; }|\`chr\`の引数は0〜255の範囲でなければなりません"
    # step 104: [char] と [int] は別の型（暗黙の相互変換はしない）
    "def main() { a: [char] = [65]; b: [int] = a; return 0; }|変数\`b\`の型は\`\[int\]\`ですが、\`\[char\]\`が代入されています"
    # 繰り返し形の期待型伝播: 本物の int 要素は宣言型で埋まらない
    # （空リテラル由来の不明だけが埋まる。fill形と同じ境界）
    "def main() { g: [[Pos3]] = [[0]] * 3; return 0; }|変数\`g\`の型は\`\[\[Pos3\]\]\`ですが、\`\[\[int\]\]\`が代入されています"
    # step 104 修正: char は配列の要素位置の先頭でだけ許される。
    # 深さで判定すると漏れる形（関数型の戻り値・引数注釈・型引数）
    "def main() { x: [fn() -> char] = []; return 0; }|型\`char\`は単独では使えません"
    "def f(x: char) -> int { return 0; } def main() { return 0; }|型\`char\`は単独では使えません"
    "class Box<T> { v: T; def __init__(self, v: T) { self.v = v; } } def main() { x: Box<char> = Box(1); return 0; }|型\`char\`は単独では使えません"
    # step 106: 読み取り専用借用（ro）を通じた書き換えはコンパイルエラー
    "def f(ro a: [int]) { a[0] = 1; } def main() { x = [1]; f(x); return 0; }|読み取り専用の引数\`a\`は書き換えられません"
    "def f(ro a: [[int]]) { a[0][1] = 1; } def main() { x = [[1]]; f(x); return 0; }|読み取り専用の引数\`a\`は書き換えられません"
    "def f(ro ps) { *ps[0] = 99; } def main() { x = 1; ps = [&x]; f(ps); return 0; }|読み取り専用の引数\`ps\`は書き換えられません"
    "def f(ro a: [int]) { a.append(1); } def main() { x = [1]; f(x); return 0; }|読み取り専用の引数\`a\`は書き換えられません"
    "def f(ro a: [int]) { a = [9]; } def main() { x = [1]; f(x); return 0; }|読み取り専用の引数\`a\`は書き換えられません"
    "def f(ro a: [int]) { p = &a; } def main() { x = [1]; f(x); return 0; }|借用引数\`a\`のアドレスは取れません"
    "def f(ro a: [int]) { p = &a[0]; } def main() { x = [1]; f(x); return 0; }|借用引数\`a\`のアドレスは取れません"
    # step 106: ro な値は rw 引数へ渡せない
    "def g(rw a: [int]) { a[0] = 1; } def f(ro a: [int]) { g(a); } def main() { x = [1]; f(x); return 0; }|書き換え借用引数へ渡せません"
    # step 106: ro は配列型の引数だけ（クラス型はエラー）
    "def f(ro s: str) { } def main() { f(\"x\"); return 0; }|借用引数は配列型の引数にだけ付けられます"
    # step 106: ro な値には、self が ro でないメソッドは呼べない
    "def f(ro a: [int]) { a.sort(); } def main() { x = [2, 1]; f(x); return 0; }|読み取り専用でないメソッド\`sort\`は呼べません"
    # step 106: rw 引数を持つ関数は関数値にできない
    "def g(rw a: [int]) { a[0] = 1; } def main() { h = g; return 0; }|関数値として使えません"
    # step 112: inf の未定義演算（定数形）はコンパイルエラー
    "def main() { x = INF + -INF; return 0; }|\`inf\`の未定義演算です"
    "def main() { x = INF - INF; return 0; }|\`inf\`の未定義演算です"
    "def main() { x = INF * 0; return 0; }|\`inf\`の未定義演算です"
    "def main() { x = INF / INF; return 0; }|\`inf\`の未定義演算です"
    "def main() { x = INF % INF; return 0; }|\`inf\`の未定義演算です"
    # step 112: inf が絡む累乗は v1 ではエラー
    "def main() { x = 2 ** INF; return 0; }|\`inf\`型の値に演算子\`\*\*\`は使えません"
    "def main() { x = INF ** 2; return 0; }|\`inf\`型の値に演算子\`\*\*\`は使えません"
    # step 112: inf → int の暗黙変換はしない
    "def main() { x: int = INF; return 0; }|変数\`x\`の型は\`int\`ですが、\`inf\`が代入されています"
    # step 112: INF はリテラルなので代入できない
    "def main() { INF = 5; return 0; }|\`INF\`には代入できません"
    # step 114: 定数添え字＋既知の長さで範囲外はコンパイルエラー
    "def main() { return [1, 2, 3][3]; }|添え字\`3\`は長さ3の範囲外です"
    "def main() { return [1, 2, 3][-4]; }|添え字\`-4\`は長さ3の範囲外です"
    "def main() { return [1, 2, 3][1 + 2]; }|添え字\`3\`は長さ3の範囲外です"
    "def main() { [1, 2, 3][5] = 9; return 0; }|添え字\`5\`は長さ3の範囲外です"
    "def main() { return \"abc\"[3]; }|添え字\`3\`は長さ3の範囲外です"
    "def main() { return \"abc\"[-4]; }|添え字\`-4\`は長さ3の範囲外です"
    "def main() { return [7; 4][4]; }|添え字\`4\`は長さ4の範囲外です"
    "def main() { return [7; 0][0]; }|長さ0の対象に添え字\`0\`は使えません"
    # step 115 / step 272: ループ変数の値域が常に対象の範囲外ならコンパイルエラー
    "def main() { a = [1, 2, 3]; i@10..20: print(a[i]); return 0; }|ループ変数が10のとき、添え字10は長さ3の範囲外です"
    "def main() { a = [1, 2, 3]; i@a.len: print(a[i + 3]); return 0; }|ループ変数が0のとき、添え字3は長さ3の範囲外です"
    "def main() { a = [1, 2, 3]; i@3: print(a[i - 6]); return 0; }|ループ変数が0のとき、添え字-6は長さ3の範囲外です"
    # step 137: 多段 break / continue の深さ検証
    "def main() { for i in 3 { for j in 3 { break 3; } } return 0; }|を超えています"
    "def main() { for i in 3 { ^3; } return 0; }|を超えています"
    "def main() { for i in 3 { break 0; } return 0; }|深さは1以上の整数で指定してください"
    "def main() { for i in 3 { !0; } return 0; }|深さは1以上の整数で指定してください"
    "def main() { break 2; return 0; }|ループの外では\`break\`を使えません"
    $'def apply(f: fn(int) -> int, x: int) -> int:\n    return f(x)\ndef main():\n    for i in 3:\n        f: fn(int) -> int = v =>:\n            break 1\n        y = apply(f, i)\n    return 0\n|ループの外では`break`を使えません'
    # step 146: << の値なし・文キーワードの継続は従来どおりエラー。
    # 識別子と文字列リテラルの並置は、識別子が黙って捨てられていた
    # 既存の primary の挙動を直し、エラーになる
    "def main() { <<; return 0; }|数値が必要ですが"
    "def main() { a = 1; << a return 0; }|改行が必要ですが"
    "def main() { b = 4; print(b \"end\"); return 0; }|文字列が見つかりました"
    # step 151: sep / end オプションの誤りはコンパイルエラー
    "def main() { << 1 sep=1; return 0; }|には\`str\`が必要ですが"
    "def main() { << 1 sep=\"\" sep=\"-\"; return 0; }|が2回指定されています"
    "def main() { << 1 foo=\"\"; return 0; }|使える名前つき引数は\`sep\`と\`end\`だけですが"
    "def main() { print(1, foo=\"\"); return 0; }|使える名前つき引数は\`sep\`と\`end\`だけですが"
    "def main() { print(1, sep=5); return 0; }|には\`str\`が必要ですが"
    "def main() { << 1 sep=\"\" 2; return 0; }|オプションの後に値は書けません"
    "def main() { print(1, sep=\"\", 2); return 0; }|名前つき引数の後に位置引数は書けません"
    # step 152: `in` の右辺に `__contains__` が解決できない型は
    # コンパイルエラー。要素型の不一致と型不明の容器も同様
    "def main() { print(1 in 2); return 0; }|に\`__contains__\`は定義されていません"
    "def main() { print(\"a\" in [1, 2]); return 0; }|メソッド\`__contains__\`の引数には\`int\`が必要ですが"
    "def f(a) -> bool { return 1 in a; } def main() { return 0; }|型が分からない値に演算子\`in\`は使えません"
    "def main() { print(1 in INF); return 0; }|型の値に演算子\`in\`は使えません"
    "class NC { x: int; def __init__(self) { self.x = 1; } } def main() { print(1 in NC()); return 0; }|に\`__contains__\`は定義されていません"
    "class WA { def __contains__(self) -> bool { return true; } } def main() { print(1 in WA()); return 0; }|メソッド\`__contains__\`の引数は1個ですが"
    # step 153: DIR4 は prelude で [Pos2] と宣言済みのため、違う型での
    # 再定義は型エラーになる（同じ型での上書きは利用者側が勝つ）
    "DIR4 = 5; def main() { return DIR4; }|変数\`DIR4\`の型は\`\[Pos2\]\`ですが"
    # step 155: TESTCASE / @@ マーカーの誤用はコンパイルエラー
    "def f() { TESTCASE }|マーカーはトップレベルにだけ書けます"
    "def f() { @@ }|\`@@\`マーカーはトップレベルにだけ書けます"
    "TESTCASE; @@; << 1|マーカーは1回だけ書けます"
    "TESTCASE; <- 42|戻り値は\`void\`ですが、値が返されています"
    "TESTCASE; !|ループの外では\`break\`を使えません"
    # step 156: 分解代入の静的な個数違い・分解できない型は
    # コンパイルエラー。値1個・対象複数の形で分解できない型の場合は
    # 従来の個数エラーになる
    "def main() { a, b = (1, 2, 3); return 0; }|は3個の要素を持ちますが、2個の代入先へは分解できません"
    "def main() { a, b, c = (1, 2); return 0; }|は2個の要素を持ちますが、3個の代入先へは分解できません"
    "def main() { (a, b) = 5; return 0; }|型\`int\`は分解できません"
    "def main() { (a, b) = \"xy\"; return 0; }|型\`str\`は分解できません"
    "def main() { a, b = 5; return 0; }|代入先と値の個数が一致しません（代入先2個、値1個）"
    # step 156 (Luna レビュー裁定): 対象位置の `_` は経路によらず
    # 常に捨て葉で、定義として数えない。後から読むと未定義エラー
    "def main() { _, x = 1, 2; return _; }|変数\`_\`は定義されていません"
    "def main() { p = (1, 2); (a, _) = p; return _; }|変数\`_\`は定義されていません"
    "def main() { xs = [1, 2]; _, x = xs; return _; }|変数\`_\`は定義されていません"
    # step 157: タプルの不変・定数添え字・Pos との型の区別、Dict
    # リテラルの形の誤りはコンパイルエラー
    "def main() { t = (1, 2); t[0] = 9; return 0; }|タプルの要素は書き換えられません"
    "def main() { t = (1, 2); t[0] += 1; return 0; }|タプルの要素は書き換えられません"
    "def main() { t = (1, 2); i = 1; return t[i]; }|タプルの添え字には定数だけが使えます"
    "def main() { t = (1, 2); return t[2]; }|要素番号2はありません"
    "def main() { t = (1, 2); return t[-3]; }|要素番号-3はありません"
    "def main() { x = (1, 2).x; return 0; }|型の値にフィールドは使えません"
    "def main() { if ((1, 2) == {1, 2}) { return 1; } return 0; }|型と\`Pos2\`型の値に演算子\`==\`は使えません"
    "def main() { p = {1, 2}; q = p + (0, 1); return 0; }|\`Pos2\`型と\`(int, int)\`型の値に演算子\`+\`は使えません"
    "def main() { m = {}; return 0; }|空の Dict リテラル"
    "def main() { x = {5}; return 0; }|の形は使えません"
    "def main() { x = {1, 2, 3, 4}; return 0; }|リテラルは要素2個か3個の"
    "def main() { m = {\"a\": 1, \"b\": \"s\"}; return 0; }|Dict の値は全て\`int\`型ですが"
    "def main() { m = {1: \"a\", \"b\": \"c\"}; return 0; }|Dict のキーは全て\`int\`型ですが"
    "def main() { t = (1, 2); return t.foo(); }|型の値にメソッド\`foo\`はありません"
    # step 159: ループ分解と `.enum` の誤りはコンパイルエラー。
    # `.enum` はループ頭・内包表記でのみ使え、値としては取り出せない
    "def main() { a = [1, 2]; for i, x, y in a.enum { print(i); } return 0; }|代入先は2個必要です"
    "def main() { a = [1, 2]; for x, y in a { print(x); } return 0; }|型\`int\`の要素は分解できません"
    "def main() { ps = [(1, 2)]; for a, b, c in ps { print(a); } return 0; }|は2個の要素を持ちますが、3個の代入先へは分解できません"
    "def main() { a = [1, 2]; e = a.enum; return 0; }|ループ頭と内包表記でのみ使えます"
    # step 168: 分解の破棄 `_` は変数を作らないため、本体の `_` は
    # プレースホルダとして読まれる（型が決まらないので案内エラー）
    "def main() { ps = [(1, 2)]; for _, b in ps { print(_); } return 0; }|ラムダの引数の型が分かりません"
    "def main() { a = [1, 2]; xs = [(i = 9) for i, x in a.enum]; return 0; }|内包表記の中ではループ変数\`i\`へ代入できません"
    # step 160: 書き戻し先の無い反復での葉への代入は、単独ループ
    # 変数と同じくコンパイルエラー（`.enum` の添字の葉は除く）
    "def main() { for i, x in (0..3).enum { x = 99; } return 0; }|書き戻されないため、代入できません"
    "def main() { d = {1: 100}; for i, k in d.enum { k = 99; } return 0; }|書き戻されないため、代入できません"
    # step 163: memo def の誤りはコンパイルエラー。ハッシュできない
    # 引数型、メソッドへの付与、注釈なし戻り値が int 以外に推論される形
    "memo def f(d: Dict<int, int>) -> int { return d.len; } def main() { return f({1: 2}); }|ハッシュできないため、キャッシュのキーに使えません"
    # inf は __hash__ が無く Dict のキーに使えないため、memo でも不可
    # （Luna レビュー P2: 以前は memo 側だけ通って内部 Dict で落ちた）
    "memo def f(x: inf) -> int { return 1; } def main() { return f(INF); }|ハッシュできないため、キャッシュのキーに使えません"
    "class C { memo def f(self, n: int) -> int { return n; } } def main() { return 0; }|メソッドには付けられません"
    "memo def f(s: str) { return s + \"!\"; } def main() { print(f(\"hi\")); return 0; }|戻り値の型を注釈してください"
    # step 164: 区間和 sum(l..r) は [int] 専用。対応しない要素型・
    # 範囲でない引数・引数の個数違いは明示エラー
    "def main() { a: [inf] = [1, INF]; print(a.sum(0..2)); return 0; }|範囲付きの\`sum(l..r)\`は\`\\[int\\]\`にだけ使えます"
    "def main() { a = [\"x\", \"y\"]; print(a.sum(0..1)); return 0; }|範囲付きの\`sum(l..r)\`は\`\\[int\\]\`にだけ使えます"
    "def main() { a = [[1], [2]]; print(a.sum(0..1)); return 0; }|範囲付きの\`sum(l..r)\`は\`\\[int\\]\`にだけ使えます"
    "def main() { a = [1, 2]; print(a.sum(1)); return 0; }|の範囲引数には\`l..r\`の形の範囲が必要ですが"
    "def main() { a = [1, 2]; print(a.sum(0, 1)); return 0; }|の引数は0個か範囲1個ですが、2個が指定されています"
    # step 164 Luna レビュー P2: 再帰クラスを型不明で受けても、
    # フィールド経由では子孫の [int] へ届けない（型不明値への
    # フィールドアクセス自体がエラー）
    "class Node { values: [int]; children: [Node]; def __init__(self, v: [int], c: [Node]) { self.values = v; self.children = c; } } def unknown_mut(x) { x.children[0].values[0] = 99; } def main() { root = Node([1, 2], [Node([3, 4], [])]); print(root.children[0].values.sum(0..2)); unknown_mut(root); return 0; }|型が分からない値にフィールド\`children\`は使えません"
    # step 167: 整数リテラルの桁区切り・指数の誤りと溢れ
    "def main() { print(1__000); return 0; }|整数リテラルの\`_\`は数字と数字の間にだけ書けます"
    "def main() { print(1_); return 0; }|整数リテラルの\`_\`は数字と数字の間にだけ書けます"
    "def main() { print(1_e6); return 0; }|整数リテラルの\`_\`は数字と数字の間にだけ書けます"
    "def main() { print(1e_6); return 0; }|整数リテラルの指数は数字で始めてください"
    "def main() { print(1e6_); return 0; }|整数リテラルの\`_\`は数字と数字の間にだけ書けます"
    "def main() { print(1e-3); return 0; }|整数リテラルの指数に符号は書けません"
    "def main() { print(1e19); return 0; }|int の範囲（最大 9223372036854775807）を超えています"
    "def main() { print(9223372036854775808); return 0; }|int の範囲（最大 9223372036854775807）を超えています"
    # step 168: プレースホルダラムダの誤り。型が決まらない位置
    # （step 171 で数値文脈の `f = _ * 2` は int 既定が効くように
    # なったため、非数値の添字アクセスで固定）、引数の個数違い、
    # 束縛済み変数との混在、範囲外の番号
    "def main() { f = _[0]; return f([21]); }|ラムダの引数の型が分かりません"
    "def apply(g: fn(int) -> int, x: int) -> int { return g(x); } def main() { return apply(_1 + _2, 1); }|ラムダの引数は2個ですが、1個が期待されています"
    "def apply(g: fn(int) -> int, x: int) -> int { return g(x); } def main() { _1 = 10; return apply(_1 + _, 1); }|変数\`_1\`とプレースホルダが混ざっています"
    # step 168 Luna レビュー P2: ネストした式（添字・呼び出し引数・
    # f-string 補間）の中の束縛済み名も混在として検出する。外側が
    # ラムダ化されると内側の同名は引数に覆われてしまうため
    "def apply(g: fn(int) -> int, x: int) -> int { return g(x); } def main() { _1 = 10; xs = [100, 200]; return apply(xs[_1] + _, 1); }|変数\`_1\`とプレースホルダが混ざっています"
    "def apply(g: fn(int) -> int, x: int) -> int { return g(x); } def ident(x: int) -> int { return x; } def main() { _1 = 10; return apply(_ + ident(_1), 1); }|変数\`_1\`とプレースホルダが混ざっています"
    "def apply(g: fn(int) -> int, x: int) -> int { return g(x); } def main() { _1 = 100; return apply(f\"{_1}\".len + _, 1); }|変数\`_1\`とプレースホルダが混ざっています"
    "def main() { print(_7 * 2); return 0; }|プレースホルダは\`_\`と\`_1\`から\`_6\`までです"
    # step 169: ビット演算は int 同士だけ。bool・inf・配列と、
    # 負のシフト量の定数はコンパイルエラー
    "def main() { print(true & false); return 0; }|ビット演算は\`int\`同士だけです"
    "def main() { print(INF & 1); return 0; }|ビット演算は\`int\`同士だけです"
    "def main() { print([1] ^ 2); return 0; }|ビット演算は\`int\`同士だけです"
    "def main() { print(~true); return 0; }|\`~\`は\`int\`にだけ使えます"
    "def main() { print(1 << -1); return 0; }|シフト量に負の定数は指定できません"
    # step 169 Luna レビュー P2: 定数畳み込みの変形（減算・~・
    # 複合代入）でも負の定数シフト量はコンパイルエラー
    "def main() { print(1 << (2 - 3)); return 0; }|シフト量に負の定数は指定できません"
    "def main() { print(1 << ~0); return 0; }|シフト量に負の定数は指定できません"
    "def main() { x = 8; x <<= -1; print(x); return 0; }|シフト量に負の定数は指定できません"
    "def main() { x = 8; x >>= ~2; print(x); return 0; }|シフト量に負の定数は指定できません"
    # step 193: トップレベルのブロック境界と入力の移行診断
    "if true { x = 1; } print(x);|そのブロックの外からは見えません"
    "while false { x = 1; } print(x);|そのブロックの外からは見えません"
    "for i in 2 { x = i; } print(x);|そのブロックの外からは見えません"
    "{ x := 1; } print(x);|そのブロックの外からは見えません"
    "{ >> x; } print(x);|そのブロックの外からは見えません"
    "{ >>> words[2]; } print(words);|そのブロックの外からは見えません"
    "{ x = 1; } def main() { return x; }|は定義されていません"
    "x = 0; if true { >> x; }|外側の変数と同名です"
    "s = \"outer\"; { >>> s; }|外側の変数と同名です"
    "def input(x: int) { { >> x-; } }|外側の変数と同名です"
    $'def input():\n    x = 0\n    f = () =>:\n        >> x\n|外側の変数と同名です'
    "def input() { >> x; } x = 0;|外側の変数と同名です"
    "a = [1]; a[0] := 2;|左辺には変数名が必要です"
    # step 196: 定義順、ブロックスコープ、再帰の注釈、ラムダからの移行案内
    "def main() { f = (n: int) => f(n); return 0; }|自己再帰する関数はローカル def で書いてください"
    "def main() { f = (n: int) => g(n); g = (n: int) => f(n); return 0; }|相互再帰はトップレベルの def / memo def で書いてください"
    "def main() { def f(n: int) { return f(n); } return 0; }|値を返す再帰ローカル def には戻り値の型注釈が必要です"
    "def main() { def f() -> int { return g(); } def g() -> int { return 1; } return f(); }|この位置ではまだ定義されていません"
    "def main() { if true { def f() -> int { return 42; } } return f(); }|そのブロックの外からは見えません"
    "def main() { def f() {} def f() {} }|このブロックで既に束縛されています"
    "def main() { memo def f() { return 1; } }|トップレベルの関数にだけ付けられます"
    # step 170: 関数内再帰クロージャ・初期化前捕捉・メソッド値・
    # 戻り経路。いずれも従来は segfault か未定義の戻り値だった
    $'def outer() -> int {\n    f = (n: int) -> int =>:\n        if (n <= 1) { return 1; }\n        return n * f(n - 1)\n    return f(5);\n}\ndef main() { return outer(); }|初期化される前にラムダへ捕捉されています'
    "def outer() -> int { f: fn(int) -> int = (n) => f(n); return f(1); } def main() { return outer(); }|初期化される前にラムダへ捕捉されています"
    $'def outer() -> int {\n    is_even = (n: int) -> int =>:\n        if (n == 0) { return 1; }\n        return is_odd(n - 1)\n    is_odd = (n: int) -> int =>:\n        if (n == 0) { return 0; }\n        return is_even(n - 1)\n    return is_even(4);\n}\ndef main() { return outer(); }|相互再帰はトップレベルの def / memo def で書いてください'
    $'def outer() -> int {\n    f = () -> int =>:\n        return x\n    x = 42;\n    return f();\n}\ndef main() { return outer(); }|まだ初期化されていません'
    $'def outer() -> int:\n    f = (n: int) -> int =>:\n        if n <= 1:\n            return 1\n        return n * f(n - 1)\n    return f(5)\ndef main():\n    return outer()\n|初期化される前にラムダへ捕捉されています'
    "def outer() -> int { f: fn(int) -> int = n => f(n); return f(1); } def main() { return outer(); }|初期化される前にラムダへ捕捉されています"
    $'def outer() -> int:\n    is_even = (n: int) -> int =>:\n        if n == 0:\n            return 1\n        return is_odd(n - 1)\n    is_odd = (n: int) -> int =>:\n        if n == 0:\n            return 0\n        return is_even(n - 1)\n    return is_even(4)\ndef main():\n    return outer()\n|相互再帰はトップレベルの def / memo def で書いてください'
    "def outer() -> int { f = () -> int => x; x = 42; return f(); } def main() { return outer(); }|まだ初期化されていません"
    "def main() { a = [3, 1, 2]; f = a.sort; f(); return 0; }|メソッド\`sort\`を関数値として取り出すことはできません"
    "def main() { a = [3, 1, 2]; f: fn() -> [int] = a.sorted; print(f()); return 0; }|ラムダで包んでください"
    "def main() { s = \"abc\"; f: fn() -> str = s.upper; print(f()); return 0; }|ラムダで包んでください"
    "def main() { s = \"abc\"; f: fn(str, str) -> str = s.replace; print(f(\"a\", \"b\")); return 0; }|メソッド\`replace\`を関数値として取り出すことはできません"
    "def g(x: int) -> int { x + 1; } def main() { return g(41); }|末尾の式は戻り値になりません"
    $'def main():\n    f = (x: int) -> int =>:\n        x + 1\n    print(f(41))\n    return 0\n|末尾の式は戻り値になりません'
    "def g(x: int) -> int { if (x > 0) { return x; } } def main() { return g(-1); }|戻り値\`int\`を返さずに本体の末尾へ落ちる経路があります"
    "def g(x: int) { if (x > 0) { return x; } } def main() { return 0; }|戻り値\`int\`を返さずに本体の末尾へ落ちる経路があります"
    # step 225: 旧出力文の書き換え案内
    'put x, y|`print(...)`に書き換えてください'
    'def main() { put "x"; }|`print(...)`に書き換えてください'
    'def main() { put [1, 2], 3; }|`print(...)`に書き換えてください'
    'def main() { put -1; }|`print(...)`に書き換えてください'
    'def main() { put = 0; put not true; }|`print(...)`に書き換えてください'
    # step 194: 旧ラムダからの書き換え案内
    "f = x -> x + 1|\`->\`を\`=>\`に書き換えてください"
    "f = (x, y) -> x + y|\`->\`を\`=>\`に書き換えてください"
    "f = () -> print(77)|\`->\`を\`=>\`に書き換えてください"
    "f = x => y -> x + y|\`->\`を\`=>\`に書き換えてください"
    "f = (x) -> y => x + y|\`->\`を\`=>\`に書き換えてください"
    "f = fn(x: int) -> int { return x; }|式本体は\`(引数) => 式\`、複数文は\`(引数) =>:\`"
    "a = [1, 2].map(fn(x) { return x + 1; })|式本体は\`(引数) => 式\`、複数文は\`(引数) =>:\`"
    "def main() { f = fn(: int) -> int { return 1; }; return f(0); }|旧形式の\`fn\`ラムダは廃止されました"
    # step 171: `=>` 式ラムダ・`=>:` スイート本体・数値文脈だけの int 既定の誤り
    "def main() { f = (x: int) => y = x; return f(1); }|括弧で囲んでください"
    "def main() { y = 0; f = (x: int) => y += x; return f(1); }|括弧で囲んでください"
    "def main() { f = (&a: [int]) => a.sum(); return f([1]); }|書き換え借用は付けられません"
    "def main() { f = (\$a: [int]) => (a[0] = 1); return f([1]); }|読み取り専用"
    "def main() { f = () -> void => 42; f(); return 0; }|戻り値は\`void\`ですが、\`int\`が返されています"
    "def main() { f = () -> int => print(42); return f(); }|戻り値は\`int\`ですが、戻り値のない式が本体になっています"
    $'def main() -> int:\n    f = (x: int) -> int =>:\n        x + 1\n    return f(41)\n|末尾の式は戻り値になりません'
    $'def apply(g: fn(int) -> int, x: int) -> int:\n    return g(x)\ndef main() -> int:\n    return apply((x) =>:\n        return x * 2\n    , 21)\n|変数へ代入してから渡してください'
    $'def main() -> int:\n    a = [(x: int) =>:\n        return x\n    ]\n    return a[0](1)\n|スイート本体は書けません'
    "def main() { key = p => p[1]; return key((1, 2)); }|int と既定されません"
    "def main() { f = p => p.len; return f([1, 2]); }|int と既定されません"
    "def main() { f = a => a.sum(); return f([1, 2]); }|int と既定されません"
    "def main() { f = x => x; return f(1); }|ラムダの引数の型が分かりません"
    "def main() { f = x => x * 2; f(\"hi\"); return 0; }|int と既定しました"
    "def main() { f = _ * 2; f(\"hi\"); return 0; }|int と既定しました"
    "def main() { f = x => x / \"a\"; return 0; }|int と既定しました"
    "def main() { f = x => x * 2; g: fn(str) -> str = f; return 0; }|int と既定しました"
    $'def outer() -> int:\n    f = (n: int) -> int =>:\n        if n <= 1:\n            return 1\n        return n * f(n - 1)\n    return f(5)\ndef main() -> int:\n    return outer()\n|初期化される前にラムダへ捕捉されています'
    # step 171 レビュー指摘の回帰テスト（P2-4・P3-5・P3-6・P3-7）
    "def main() { a = [1]; f = (x: int) => a <- x; return 0; }|括弧で囲んでください"
    "def main() { q = Deque(); f = (x: int) => x -> q; return 0; }|括弧で囲んでください"
    $'def main() -> int:\n    f = (x: int) => _ + (z =>:\n        return x + z\n    )\n    return 0\n|スイート本体は書けません'
    $'def main() -> int:\n    f = p =>:\n        (a, b), c = p, 1\n        if p == p:\n            return a + b + c\n        return 0\n    return 0\n|ラムダの引数の型が分かりません'
    $'def main() -> int:\n    f = a =>:\n        s = 0\n        for x, y in a:\n            s += x + y\n        if a == a:\n            return s\n        return 0\n    return 0\n|ラムダの引数の型が分かりません'
    "def main() { f = x => +x; f(\"hi\"); return 0; }|int と既定しました"
    "def main() { a: [fn(str) -> str] = [(s: str) => s]; f = x => x * 2; a[0] = f; return 0; }|int と既定しました"
    "def main() { f = x => x * 2; a: [fn(str) -> str] = [f]; return 0; }|int と既定しました"
    "def main() { f = x => x * 2; g = (s: str) => s; a = [g, f]; return 0; }|int と既定しました"
    "def main() { f = x => x * 2; t: (fn(str) -> str, int) = (f, 1); return 0; }|int と既定しました"
    "def foo(f: fn(str) -> str) -> int { return 1; } def foo(n: int) -> int { return n; } def main() { return foo(x => x * 2); }|int と既定しました"
    $'def main() -> int:\n    f = (x) -> Bogus =>:\n        return x\n    return 0\n|型`Bogus`は定義されていません'
    $'def main() -> int:\n    f = () -> Bogus =>:\n        return 1\n    return 0\n|型`Bogus`は定義されていません'
    # step 172: ラムダを受ける prelude API の型エラー
    "def main() { a = [1, 2]; a.sort_by(_ > 0); return 0; }|順序比較（\`<\`）に対応していません"
    "def main() { a = [1, 2]; a.sorted_by(x => [x]); return 0; }|順序比較（\`<\`）に対応していません"
    "def main() { a: [bool] = []; a.sorted(); return 0; }|クラス\`bool\`に演算子\`<\`は定義されていません"
    "class NoLt { x: int; def __init__(self, x: int) { self.x = x; } } def main() { a = [1, 2]; a.min_by(x => NoLt(x)); return 0; }|順序比較（\`<\`）に対応していません"
    "def main() { a = [1, 2]; a.max_by(x => (x, x > 0)); return 0; }|順序比較（\`<\`）に対応していません"
    "def main() { a = [1, 2]; a.map(x => print(x)); return 0; }|値を返す必要があります"
    "def main() { a = [1, 2]; a.sort_by(x => print(x)); return 0; }|値を返す必要があります"
    "def main() { a = [1, 2]; a.sort_with(_1 - _2); return 0; }|戻り値は\`bool\`ですが、\`int\`が返されています"
    "def main() { a = [1, 2]; a.any(_ * 2); return 0; }|戻り値は\`bool\`ですが、\`int\`が返されています"
    "def main() { a = [1, 2]; a.filter(_ + 1); return 0; }|戻り値は\`bool\`ですが、\`int\`が返されています"
    "def main() { return first_true(0..10, _ * 2); }|戻り値は\`bool\`ですが、\`int\`が返されています"
    "def main() { a = [1, 2]; a.map(123); return 0; }|引数には関数が必要ですが、\`int\`が指定されています"
    "def main() { a = [1, 2]; a.map((x, y) => x + y); return 0; }|ラムダの引数は2個ですが、1個が期待されています"
    "def main() { a = [1, 2]; a.map(); return 0; }|引数は1個ですが、0個が指定されています"
    "def main() { a = [\"hi\"]; f = x => x * 2; b = a.map(f); return 0; }|int と既定しました"
    "def id(x) { return x; } def main() { a = [1, 2]; b = a.map(id); return 0; }|型注釈が必要です"
    "def rec_u(x: int) { return rec_u(x); } def main() { a = [1, 2]; b = a.map(rec_u); return 0; }|戻り型が分かりません"
    "def f(ro a: [int]) { a.sort_by(-_); } def main() { f([1, 2]); return 0; }|読み取り専用でないメソッド\`sort_by\`は呼べません"
    "def f(ro a: [int]) { a.sort_with(_1 < _2); } def main() { f([1, 2]); return 0; }|読み取り専用でないメソッド\`sort_with\`は呼べません"
    "def main() { a = [1, 2]; f = a.sort_by; return 0; }|引数が必要ですが、括弧なしで使われています"
    "def main() { a = [1, 2]; f: fn(fn(int) -> int) -> [int] = a.map; return 0; }|関数値として取り出すことはできません"
    "def main() { return first_true(10, _ > 5); }|引数には\`Range\`が必要ですが、\`int\`が指定されています"
    # step 172 レビュー指摘の回帰エラーテスト（P2-2・P2-3・P2-4・P3-5）
    "def main() { a = [3, 1, 2].sorted_with(bad_cmp); return 0; } def bad_cmp(a: int, b: int) { return a - b; }|引数には\`fn(int, int) -> bool\`が必要ですが、\`fn(int, int) -> int\`が指定されています"
    "def main() { a = [3, 1, 2]; a.sort_with(bad_cmp); return 0; } def bad_cmp(a: int, b: int) { return a - b; }|引数には\`fn(int, int) -> bool\`が必要ですが、\`fn(int, int) -> int\`が指定されています"
    "def main() { b = [1, 2, 3].any(ret_str); return 0; } def ret_str(x: int) { return \"hi\"; }|引数には\`fn(int) -> bool\`が必要ですが、\`fn(int) -> str\`が指定されています"
    "def main() { b = [1, 2, 3].all(not_bool); return 0; } def not_bool(x: int) { return x * 2; }|引数には\`fn(int) -> bool\`が必要ですが、\`fn(int) -> int\`が指定されています"
    "def main() { c = [1, 2, 3].count_if(not_bool); return 0; } def not_bool(x: int) { return x * 2; }|引数には\`fn(int) -> bool\`が必要ですが、\`fn(int) -> int\`が指定されています"
    "def main() { i = [1, 2, 3].find_if(not_bool); return 0; } def not_bool(x: int) { return x * 2; }|引数には\`fn(int) -> bool\`が必要ですが、\`fn(int) -> int\`が指定されています"
    "def main() { a = [1, 2, 3].filter(not_bool); return 0; } def not_bool(x: int) { return x * 2; }|引数には\`fn(int) -> bool\`が必要ですが、\`fn(int) -> int\`が指定されています"
    "def main() { return first_true(0..10, not_bool); } def not_bool(x: int) { return x * 2; }|引数には\`fn(int) -> bool\`が必要ですが、\`fn(int) -> int\`が指定されています"
    "def main() { return last_true(0..10, not_bool); } def not_bool(x: int) { return x * 2; }|引数には\`fn(int) -> bool\`が必要ですが、\`fn(int) -> int\`が指定されています"
    "def main() { a = [1, 2, 3].filter(p); return 0; } def p(x: int) { return x * 2; } def p(x: str) { return x.len > 0; }|期待される型\`fn(int) -> bool\`に合うオーバーロードがありません"
    "def neg_u(x) { return -x; } def main() { a = [3, 1, 2].sorted_by(neg_u); return 0; }|型注釈が必要です"
    "def f(x) { return x + 1; } def main() { g = f; h: fn(str) -> int = g; a = [\"a\"].map(h); return 0; }|型注釈が必要です"
    "def f(x) { return x.len; } def main() { a = [\"a\", \"bb\"].map(f); return 0; }|型注釈が必要です"
    "def f(x) { return x + 1; } def main() { a = [\"a\", \"bb\"].sorted_by(f); return 0; }|型注釈が必要です"
    "def p(x) { return x.len > 1; } def main() { a = [\"a\", \"bb\"].filter(p); return 0; }|型注釈が必要です"
    "def f(x) { return x.len; } def main() { g = f; a = [\"a\", \"bb\"].map(g); return 0; }|型注釈が必要です"
    "def p(x) { return x.len > 1; } def main() { g = p; a = [\"a\", \"bb\"].filter(g); return 0; }|型注釈が必要です"
    "def main() { a = []; for i in 0..2 { b = a.map(x => x + 1); a.append(\"hello\"); } return 0; }|\`append\`の引数には\`int\`が必要ですが、\`str\`が指定されています"
    "def main() { a = []; for i in 0..2 { b = a.filter(_ > 0); a.append(\"hello\"); } return 0; }|\`append\`の引数には\`int\`が必要ですが、\`str\`が指定されています"
    "def main() { a = []; a.sort_by(-_); a.append(\"hello\"); return 0; }|\`append\`の引数には\`int\`が必要ですが、\`str\`が指定されています"
    "def main() { a = []; a.sort(); a.append(\"hello\"); return 0; }|\`append\`の引数には\`int\`が必要ですが、\`str\`が指定されています"
    "def main() { a = []; a.sort; a.append(\"hello\"); return 0; }|\`append\`の引数には\`int\`が必要ですが、\`str\`が指定されています"
    "g = []; def main() { b = g.map(x => x + 1); g.append(\"hello\"); return 0; }|\`append\`の引数には\`int\`が必要ですが、\`str\`が指定されています"
    "def main() { a = [[]]; b = a[0].map(x => x + 1); a[0].append(\"hello\"); return 0; }|\`append\`の引数には\`int\`が必要ですが、\`str\`が指定されています"
    "class BadVoid { x: int; def __init__(self, x: int) { self.x = x; } def __lt__(self, o: BadVoid) { print(self.x); } } def main() { a = [1, 2].sorted_by(x => BadVoid(x)); return 0; }|\`__lt__\`は\`bool\`を返す必要があります"
    "class BadInt { x: int; def __init__(self, x: int) { self.x = x; } def __lt__(self, o: BadInt) -> int { return self.x - o.x; } } def main() { a = [3, 1, 2].sorted_by(x => BadInt(x)); return 0; }|\`__lt__\`は\`bool\`を返す必要があります"
    "class BadStr { x: int; def __init__(self, x: int) { self.x = x; } def __lt__(self, o: BadStr) -> str { return \"a\"; } } def main() { a = [1, 2].min_by(x => (x, BadStr(x))); return 0; }|\`__lt__\`は\`bool\`を返す必要があります"
    # step 173: インライン対象タプルを含む関数型を型不明の引数へ渡す形はエラー
    "def mk(x: int) -> (int, int) { return (x, x + 1); } def apply(f, x: int) { return f(x); } def main() { apply(mk, 5); return 0; }|インライン化対象タプルを含む型"
    "def use_p(p: (int, int)) -> int { return p[0] + p[1]; } def apply(f, x: (int, int)) -> int { return f(x); } def main() { print(apply(use_p, (1, 2))); return 0; }|インライン化対象タプルを含む型"
    # step 173 レビュー指摘 P1 回帰テスト（タプル内 TY_FUNC/配列・in/not in・未注釈再帰関数参照・相互再帰・未確定変数参照・型不明格納先）
    "def mk(x: int) -> (int, int) { return (x, x + 1); } def apply(pair) { f = pair[0]; r: (int, int) = f(5); print(r); } def main() { apply((mk, mk, mk)); return 0; }|インライン化対象タプルを含む型"
    "def show(p) { x: int = p[1]; print(x); } def main() { show(([(1, 2)], 1)); return 0; }|インライン化対象タプルを含む型"
    "def mk(x: int) -> (int, int) { return (x, x + 1); } class Box { def __contains__(self, f) -> bool { r: (int, int) = f(5); return r[0] == 5; } } def main() { b = Box(); print(mk in b); return 0; }|インライン化対象タプルを含む型"
    "def mk(x: int) -> (int, int) { return (x, x + 1); } class Box { def __contains__(self, f) -> bool { r: (int, int) = f(5); return r[0] == 5; } } def main() { b = Box(); print(mk not in b); return 0; }|インライン化対象タプルを含む型"
    "def rec(n: int) { if (n > 0) { f = rec; return f(n - 1); } return (1, 2); } def main() { print(rec(3)); return 0; }|戻り型未確定のまま関数値として参照できません"
    "def rec(n: int) { if (n > 0) { g = () => rec; f = g(); return f(n - 1); } return (1, 2); } def main() { print(rec(3)); return 0; }|戻り型未確定のまま関数値として参照できません"
    "def mk(x: int) -> (int, int) { return (x, x + 1); } def a(n: int) { if (n > 0) { f = b(n - 1); r: (int, int) = f(5); print(r); } return mk; } def b(n: int) { return a(n); } def main() { f = a(1); print(f(3)); return 0; }|呼び出し時点で未確定です"
    "def mk(x: int) -> (int, int) { return (x, x + 1); } def apply(x) { f = x; for i in 0..2 { if (i == 1) { r: (int, int) = f(5); print(r); } f = mk; } } def main() { apply(0); return 0; }|型確定前に参照されています"
    "def mk(x: int) -> (int, int) { return (x, x + 1); } def hijack(arr) { arr[0] = mk; f = arr[0]; r: (int, int) = f(5); print(r); } def main() { a = [0]; hijack(a); return 0; }|型不明の格納先へ代入できません"
    # step 281: Pos の次元違いは、書き方（別名・Pos<N>・リテラル）によらず止まる
    "def main() { p = {1, 2} + {1, 2, 3}; return 0; }|\`__add__\`の引数には\`Pos2\`が必要ですが、\`Pos3\`が指定されています"
    "def main() { p = Pos<3>(1, 2, 3) - Pos2(1, 2); return 0; }|\`__sub__\`の引数には\`Pos3\`が必要ですが、\`Pos2\`が指定されています"
    "def main() { return {1, 2} == {1, 2, 3}; }|\`__eq__\`の引数には\`Pos2\`が必要ですが、\`Pos3\`が指定されています"
    "def main() { return {1, 2} < {1, 2, 3}; }|\`__lt__\`の引数には\`Pos2\`が必要ですが、\`Pos3\`が指定されています"
    "def main() { return {1, 2}.dist2({1, 2, 3}); }|\`dist2\`の引数には\`Pos2\`が必要ですが、\`Pos3\`が指定されています"
    "def main() { p: Pos<3> = Pos<2>(1, 2); return 0; }|変数\`p\`の型は\`Pos3\`ですが、\`Pos2\`が代入されています"
    "def main() { p = {1, 2}; p = {1, 2, 3}; return 0; }|変数\`p\`の型は\`Pos2\`ですが、\`Pos3\`が代入されています"
    "def f(p: Pos<3>) { } def main() { f({1, 2}); return 0; }|引数には\`Pos3\`が必要ですが、\`Pos2\`が指定されています"
    "def f() -> Pos3 { return {1, 2}; } def main() { f(); return 0; }|戻り値は\`Pos3\`ですが、\`Pos2\`が返されています"
    "def main() { d: Dict<Pos<2>, int> = Dict(zero_int); d[{1, 2, 3}] = 1; return 0; }|引数には\`Pos2\`が必要ですが、\`Pos3\`が指定されています"
    "def main() { a: [Pos<2>] = [{1, 2, 3}]; return 0; }|変数\`a\`の型は\`\[Pos2\]\`ですが、\`\[Pos3\]\`が代入されています"
    "def main() { p = {1, 2}; return p.z; }|クラス\`Pos2\`にフィールド\`z\`は定義されていません"
    "def main() { p = Pos<2>(1, 2, 3); return 0; }|\`__init__\`の引数は2個ですが、3個が指定されています"
    "def main() { p = Pos3(1, 2); return 0; }|\`__init__\`の引数は3個ですが、2個が指定されています"
    # step 281: 数値の型引数の検査
    "def main() { p: Pos<4> = {1, 2}; return 0; }|型引数\`N\`は2から3までですが、4が指定されています"
    "def main() { p = Pos<1>(1); return 0; }|型引数\`N\`は2から3までですが、1が指定されています"
    "class W<M: int> { p: Pos<M>; } def main() { w = W<5>(); return 0; }|型引数\`N\`は2から3までですが、5が指定されています"
    "def main() { p: Pos<int> = {1, 2}; return 0; }|型引数\`N\`には整数リテラルが必要ですが、名前\`int\`が見つかりました"
    "def main() { q = Deque<3>(); return 0; }|型引数\`T\`には型が必要ですが、数値\`3\`が指定されています"
    "def main() { p = Pos(1, 2); return 0; }|クラス\`Pos\`の型引数を推論できません"
    "class V<N: 3..3> { } def main() { return 0; }|型パラメータ\`N\`の範囲に当てはまる値がありません"
    "class V<N: str> { } def main() { return 0; }|\`int\`か整数の範囲（\`2..=3\`など）が必要です"
    "class V<N: int> { x: N; } def main() { return 0; }|数値の型パラメータ\`N\`は型としては使えません"
    "class V<N: int> { def f(self) { N = 3; } } def main() { return 0; }|数値の型パラメータ\`N\`には代入できません"
    "class V<N: int> { def f(self) { N += 3; } } def main() { return 0; }|数値の型パラメータ\`N\`には代入できません"
    "class V<N: int> { if k == 2 { x: int; } } def main() { return 0; }|使えるのは、数値の型パラメータと整数だけです"
    "class V<T> { if 1 == 2 { x: int; } } def main() { return 0; }|数値の型パラメータを持つクラスにだけ書けます"
    "class V<N: int> { if N == 2 { def f(self) { } } } def main() { V<3>().f(); return 0; }|クラス\`V\`にメソッド\`f\`は定義されていません"
    "class V<N: int> { x: int; if N == 2 { x: str; } } def main() { V<2>(); return 0; }|フィールド\`x\`が重複しています"
    "class A<N: int> { } def f(a: A<2>) { } def main() { f(A<3>()); return 0; }|\`A<2>\`が必要ですが、\`A<3>\`が指定されています"
    # step 281: 型の別名
    "type Pos2 = Pos<3>; def main() { return 0; }|型\`Pos2\`は既に定義されています"
    "class Pos2 { x: int; } def main() { return 0; }|クラス\`Pos2\`は既に定義されています"
    "type A = B; type B = [A]; def main() { return 0; }|型の別名\`A\`が自分自身を指しています"
    "type G = [[int]]; def main() { g = G(3); return 0; }|型の別名\`G\`は\`\[\[int\]\]\`を指すため、構築には使えません"
    "def main() { p: Pos2<2> = {1, 2}; return 0; }|型の別名\`Pos2\`に型引数は付けられません"
)

cc -c -o funcs.o funcs.c

one_test() {
    IFS='|' read -r input expected <<< "${tests[$1]}"
    i=$(printf '%03d' $1)
    printf '%s' "$input" > tmp$i.sp
    compile_spell tmp$i tmp$i.sp
    ./tmp$i > /dev/null
    exit_code=$?
    if [ "$exit_code" != "$expected" ]; then
        echo $i test failed, input $input, expected $expected, result $exit_code. > result$i
    else
        echo $i test passed. > result$i
    fi
    rm tmp$i tmp$i.$SRCEXT tmp$i.sp
}

one_error_test() {
    local test_case="${error_tests[$1]}"
    local input="${test_case%|*}"
    local expected="${test_case##*|}"
    printf '%s' "$input" > etmp.sp
    if [ "$BACKEND" = "c" ]; then
        "$SPELL" -C -o etmp.c etmp.sp 2> etmp.err
    else
        "$SPELL" -S -o etmp etmp.sp 2> etmp.err
    fi
    exit_code=$?
    if [ "$exit_code" = "1" ] && grep -q "$expected" etmp.err; then
        echo "error test passed, input $input" > /dev/null
    else
        echo "erorr test failed, input $input, exit $exit_code."
        fail_count=$((fail_count+1))
    fi
    n=$((n+1))
    rm -rf -f etmp.sp etmp.err etmp.$SRCEXT
}

run_suite() {
    cp $1 suite_all.sp
    compile_spell suite suite_all.sp
    ./suite > suite.out
    exit_code=$?
    if [ "$exit_code" != "0" ] || ! grep -q done suite.out; then
        echo "suite $1 failed"
        cat suite.out
        fail_count=$((fail_count+1))
    fi
    n=$((n+1))
    rm -f suite_all.sp suite suite.$SRCEXT suite.out
}

run_selfcheck() {
    cp test_selfcheck.sp suite_all.sp
    compile_spell suite suite_all.sp
    ./suite > suite.out
    exit_code=$?
    if [ "$exit_code" != "1" ]; then
        echo "selfchek failed"
        cat suite.out
        fail_count=$((fail_count+1))
    fi
    n=$((n+1))
    rm -f suite_all.sp suite suite.$SRCEXT suite.out
}

# 実行時エラーのテスト（step 112）: コンパイルは通り、実行すると
# 終了コード 1 で stderr に断片を含むメッセージを出して終わること
one_runtime_error_test() {
    if [ "$BACKEND" = "c" ]; then
        n=$((n+1))
        return
    fi
    printf '%s' "$1" > rtmp.sp
    compile_spell rtmp_prog rtmp.sp
    ./rtmp_prog > rtmp.out 2> rtmp.err
    exit_code=$?
    if [ "$exit_code" = "1" ] && grep -q "$2" rtmp.err; then
        echo "runtime error test passed" > /dev/null
    else
        echo "runtime error test failed: $1, exit $exit_code"
        fail_count=$((fail_count+1))
    fi
    n=$((n+1))
    rm -rf rtmp.sp rtmp_prog rtmp_prog.$SRCEXT rtmp.out rtmp.err
}

one_io_test() {
    : > io_all.sp
    echo "$1" >> io_all.sp
    compile_spell io_prog io_all.sp
    printf '%b' "$2" | ./io_prog > io_out.txt
    printf '%b' "$3" > io_expected.txt
    if ! cmp -s io_expected.txt io_out.txt; then
        echo "io test failed: $1"
        fail_count=$((fail_count+1))
    fi
    n=$((n+1))
    rm -rf io_all.sp io_prog io_prog.$SRCEXT io_out.txt io_expected.txt
}

n=${#tests[@]}

for i in "${!tests[@]}"; do
    one_test $i &
done
wait

fail_count=0
for i in "${!tests[@]}"; do
    i=$(printf '%03d' $i)
    if grep -q failed result$i; then
        fail_count=$((fail_count+1))
        cat result$i
    fi
    rm result$i
done

for i in "${!error_tests[@]}"; do
    one_error_test $i
done

run_suite test_expr.sp
run_suite test_stmt.sp
run_suite test_func.sp
run_suite test_array.sp
run_suite test_zip.sp
run_suite test_class.sp
run_suite test_str.sp
run_suite test_exchange.sp
run_selfcheck
one_io_test "def main() { print_int(42); putchar(10); return 0; }" "" "42\n"
one_io_test "def main() { print_int(0 - 42); putchar(10); return 0; }" "" "-42\n"
one_io_test "def main() { b = read_int(); r = read_int(); print_int((30 - b) * (30 - r)); putchar(10); return 0; }" "10 20\n" "200\n"
one_io_test "def main() { if (getchar()==-1) { print_int(1); } else { print_int(0); } putchar(10); return 0; }" "" "1\n"
one_io_test "def main() { print(42); return 0; }" "" "42\n"
one_io_test "def main() { print(\"abc\"); return 0; }" "" "abc\n"
one_io_test "def main() { print([1, 2, 3]); return 0; }" "" "1 2 3\n"
one_io_test "def main() { print(1 < 2); return 0; }" "" "true\n"
one_io_test "def main() { print([\"a\", \"b\"]); return 0; }" "" "a b\\n"
one_io_test "def main() { print([1 < 2, 2 < 3]); return 0; }" "" "true true\\n"
one_io_test "def main() { print([\"x\", \"y\"] == [\"x\", \"y\"]); return 0; }" "" "true\\n"
one_io_test "def main() { for x in [1, 2, 3] { print(x); } return 0; }" "" "1\n2\n3\n"
one_io_test "def main() { n = in; print(n); return 0; }" "42\n" "42\n"
one_io_test "def main() { a, b = in; print(a + b); return 0; }" "3 4\n" "7\n"
one_io_test "def main() { a = in[3]; print(a); return 0; }" "1 2 3\n" "1 2 3\n"
one_io_test "def main() { a = in[2][3]; print(a[1][2]); return 0; }" "1 2 3 4 5 6\n" "6\n"
one_io_test "def main() { s = in_str; print(s); return 0; }" "hello world\n" "hello\n"
one_io_test "def main() { s = in_str[2]; print(s[1]); return 0; }" "aa bb\n" "bb\n"
one_io_test "def main() { s = in_line; print(s); return 0; }" "hello world\n" "hello world\n"
# step 107: 一括読み（バッファ＋カーソル）。振る舞いが getchar 実装と
# 一致すること（空白の読み飛ばし・終端1文字の消費・EOF 境界）
one_io_test "def main() { a = read_int(); b = read_int(); c = read_int(); d = read_int(); print(a); print(b); print(c); print(d); return 0; }" "  -12\n\n30  7" "-12\n30\n7\n0\n"
one_io_test "def main() { s = read_token(); t = read_tokens(2); print(s); print(t[0]); print(t[1]); u = read_token(); print(u.len); return 0; }" "aa  bb\tcc" "aa\nbb\ncc\n0\n"
one_io_test "def main() { a = read_line(); b = read_line(); c = read_line(); print(a.len); print(a); print(b); print(c.len); return 0; }" "\nabc\ndef" "0\n\nabc\n3\n"
one_io_test "def main() { a = read_line(); print(a); return 0; }" "a\r\nb\n" "a\r\n"
one_io_test "def main() { n = read_int(); s = read_line(); print(n); print(s); return 0; }" "12\nabc\n" "12\nabc\n"
one_io_test "def main() { n = read_int(); r = read_str(); print(n); print(r.len); print(r); return 0; }" "5\nAB\nCD" "5\n5\nAB\nCD\n"
one_io_test "def main() { r = read_str(); print(r.len); t = read_token(); print(t.len); i = read_int(); print(i); return 0; }" "ab cd" "5\n0\n0\n"
one_io_test "def main() { >>n; >>a[n]; s = 0; for x in a { s = s + x; } print(s); >>>w; print(w); return 0; }" "3\n10 20 30\nword\n" "60\nword\n"
one_io_test "def main() { a = read_ints(3); print(a[0] + a[1] + a[2]); g = read_ints2(1, 2); print(g[0][0] + g[0][1]); d = read_ints_dec(2); print(d[0]); print(d[1]); return 0; }" "1 2 3 4 5 10 20" "6\n9\n9\n19\n"
one_io_test "def main() { print(read_int()); print(read_token().len); print(read_line().len); print(read_str().len); return 0; }" "" "0\n0\n0\n0\n"
one_io_test "def main() { >> x; << x; return 0; }" "9\n" "9\n"
one_io_test "def main() {
    >> x
    << x
    print(x, x)
    yn x == 9
    return 0
}" "9\n" "9\n9 9\nYes\n"
# step 62: >> の複数対象（左から順に in を代入する。空白区切り・改行区切り）
one_io_test "def main() { >> a, b, c, x; print(a + b + c + x); return 0; }" "1 2 3 4\n" "10\n"
one_io_test "def main() { >> a, b, c, x; print(a + b + c + x); return 0; }" "1\n2\n3\n4\n" "10\n"
one_io_test "def main() { arr = [0, 0, 0]; >> arr[0], n; print(arr[0] + n); return 0; }" "40 5\n" "45\n"
one_io_test "class P { v: int; def __init__(self) { self.v = 0; } } def main() { p = P(); >> p.v, n; print(p.v + n); return 0; }" "10 20\n" "30\n"
# step 131: 入力修飾子 `-`（読んだ値から1を引く。v0 由来で正規形は
# `-= 1` への展開）。スカラーは修飾なしと混在でき、座標読み
# （1始まり→0始まり）が1行で書ける。個数形は全要素を読んでから引く
one_io_test "def main() { >> a-; print(a); return 0; }" "10\n" "9\n"
one_io_test "def main() { >> n a- b-; print(n); print(a); print(b); return 0; }" "10 5 7\n" "10\n4\n6\n"
one_io_test "def main() { >> x1- y1- x2- y2-; print(x1); print(y1); print(x2); print(y2); return 0; }" "1 2 3 4\n" "0\n1\n2\n3\n"
one_io_test "def main() { x = 5; >> x-; print(x); return 0; }" "10\n" "9\n"
one_io_test "def main() { >> a-[3]; print(a); return 0; }" "1 2 3\n" "0 1 2\n"
one_io_test "def main() { >> a-[2][3]; print(a); print(a[1][2]); return 0; }" "1 2 3 4 5 6\n" "0 1 2 3 4 5\n5\n"
one_io_test "def main() { >> a-[0]; print(a.len); return 0; }" "" "0\n"
one_io_test "def main() { >> n a-[n] m-; print(a); print(m); return 0; }" "3 10 20 30 99\n" "9 19 29\n98\n"
one_io_test "cnt = 0;
def f() -> int { cnt = cnt + 1; return 3; }
def main() { >> a-[f()]; print(cnt); print(a); return 0; }" "1 2 3\n" "1\n0 1 2\n"
one_io_test "def main() { >> a, b
    print(a + b); return 0; }" "3 4\n" "7\n"
one_io_test "def main() { << \"hi\"; return 0; }" "" "hi\n"
# step 146: << の複数値形。同じ行に式を続けると空白区切りで出力する
# （print(f"{a} {b}") と同じ）。区切りは貪欲な式パースで決まるため、
# `<< a + b` は1つの式のまま。文字列化は f 文字列の埋め込みと同じ
one_io_test "def main() { a = 3; b = 4; << a b; return 0; }" "" "3 4\n"
one_io_test "def main() { a = 3; b = 4; << a + b; return 0; }" "" "7\n"
one_io_test "def main() { s = \"hi\"; << s 5; << 5 s; return 0; }" "" "hi 5\n5 hi\n"
one_io_test "def main() { << [1, 2, 3] true INF; return 0; }" "" "1 2 3 true inf\n"
one_io_test "def main() { a = 3; << a \"ok\"; << a + 1 \"x\" 9; return 0; }" "" "3 ok\n4 x 9\n"
one_io_test "def main() { a = 3; b = true; << a !b; return 0; }" "" "3 false\n"
# step 152: `in` が所属判定の演算子になったため、値の後に「入力の
# in」を続ける形（旧 `<< a in`）は右辺のない形としてエラーになる。
# 入力の in を << の値として使う意図は、先頭に置く形で固定する
one_io_test "def main() { a = 1; << in a; return 0; }" "5" "5 1\n"
# step 151: print / << の sep・end オプション。sep で値をつなぎ、
# end で末尾（既定は改行）を差し替える。print も複数値を取れる
one_io_test "def main() { << 1 2 3 sep=\"\"; return 0; }" "" "123\n"
one_io_test "def main() { << 1 2 3 sep=\"-\"; return 0; }" "" "1-2-3\n"
one_io_test "def main() { << 1 2 end=\"\"; << 3; return 0; }" "" "1 23\n"
one_io_test "def main() { << 1 2 sep=\"\" end=\"\"; << 9; return 0; }" "" "129\n"
one_io_test "def main() { print(1, 2); return 0; }" "" "1 2\n"
one_io_test "def main() { print(1, 2, sep=\"-\", end=\"\"); print(9); return 0; }" "" "1-29\n"
one_io_test "def main() { print(\"x\", end=\"\"); print(9); return 0; }" "" "x9\n"
one_io_test "def main() { sep = 7; << 1 sep; end = 8; << 1 end; return 0; }" "" "1 7\n1 8\n"
one_io_test "def main() { print([1, 2, 3], end=\"\"); << \"|\"; print(INF, frac(1, 2), sep=\"/\"); return 0; }" "" "1 2 3|\ninf/1/2\n"
# step 151 修正: 引数式の評価はソース順（値→sep・end の書かれた順）
# で全て終わってから出力が始まる。各式の評価は1回ずつ
one_io_test "def f() -> int { print(\"f\"); return 1; } def h() -> str { print(\"h\"); return \"-\"; } def main() { print(f(), 2, sep=h()); return 0; }" "" "f\nh\n1-2\n"
one_io_test "def f() -> int { print(\"f\"); return 1; } def h() -> str { print(\"h\"); return \"-\"; } def main() { << f() 2 sep=h(); return 0; }" "" "f\nh\n1-2\n"
one_io_test "def f() -> int { print(\"f\"); return 1; } def h1() -> str { print(\"h1\"); return \"-\"; } def h2() -> str { print(\"h2\"); return \"!\"; } def main() { print(f(), 2, end=h2(), sep=h1()); print(\"\"); return 0; }" "" "f\nh2\nh1\n1-2!\n"
# step 151 修正の既知の差: 値の文字列化（__str__）は引数式の評価の
# 段階で起きるため、その副作用は sep・end の式より先に起きる
# （CPython では変換は出力時。この順序を仕様として固定する）
one_io_test "class V { def __str__(self) -> str { print_str(\"S\"); return \"V\"; } } def h() -> str { print_str(\"H\"); return \"-\"; } def main() { print(V(), 2, sep=h()); return 0; }" "" "SHV-2\n"
one_io_test "n = 0; def cnt() -> int { n = n + 1; return n; } def cs() -> str { n = n + 10; return \"/\"; } def main() { print(cnt(), cnt(), sep=cs(), end=cs()); print(\"\"); print(n); return 0; }" "" "1/2/\n22\n"
# step 151 修正: 利用者定義 print では、名前つき引数の形は従来どおり
# 代入式の位置引数として渡る（後に位置引数が続く形も含む）
one_io_test "def print(s: str) -> void { __println(s); } def print(a: int, b: int) -> void { print_int(a); putchar(32); print_int(b); putchar(10); } def main() { x = 0; print(x = 5, 1); print_int(x); putchar(10); return 0; }" "" "5 1\n5\n"
# step 153: グリッド移動の方向定数 DIR4 / DIR8（prelude のグローバル
# 定数）。第0成分が行方向・第1成分が列方向、(1, 0) から反時計回り（画面上の見た目）
one_io_test "def main() { << DIR4.len DIR8.len; for d in DIR4 { << d[0] d[1]; } return 0; }" "" "4 8\n1 0\n0 1\n-1 0\n0 -1\n"
one_io_test "def main() { for d in DIR8 { << d[0] d[1]; } return 0; }" "" "1 0\n1 1\n0 1\n-1 1\n-1 0\n-1 -1\n0 -1\n1 -1\n"
# 3x3 の各セルから範囲内の隣接セルを数える（DIR4 は 24、DIR8 は 40）
one_io_test "def main() { t4 = 0; t8 = 0; y = 0; while (y < 3) { x = 0; while (x < 3) { for d in DIR4 { ny = y + d[0]; nx = x + d[1]; if (0 <= ny && ny < 3 && 0 <= nx && nx < 3) { t4 = t4 + 1; } } for d in DIR8 { ny = y + d[0]; nx = x + d[1]; if (0 <= ny && ny < 3 && 0 <= nx && nx < 3) { t8 = t8 + 1; } } x = x + 1; } y = y + 1; } << t4 t8; return 0; }" "" "24 40\n"
# 束縛したコピーを書き換えても定数そのものは汚れない（値意味論）
one_io_test "def main() { d = DIR4; d[0] = {9, 9}; d.append({7, 7}); e = DIR8; e[0] = {9, 9}; << DIR4.len DIR4[0][0] DIR4[0][1] DIR8.len DIR8[0][0] DIR8[0][1]; return 0; }" "" "4 1 0 8 1 0\n"
# Pos2 との加算（BFS の now + dir の形）と、同じ型での利用者グローバル
# による上書き（利用者側の初期化が後に走るため利用者側が勝つ）
one_io_test "def main() { p = {2, 3}; for d in DIR4 { q = p + d; << q[0] q[1]; } return 0; }" "" "3 3\n2 4\n1 3\n2 2\n"
one_io_test "DIR4 = [{9, 9}]; def main() { << DIR4.len DIR4[0][0]; return 0; }" "" "1 9\n"

# step 183: ユーザー側の初期化が間接的に DIR4 を読み、参照型の要素を保持する。
one_io_test "def first() -> Pos2 { return DIR4[0]; } p = first(); p.x = 42; def main() { print(DIR4[0].x, DIR8[0].x); }" "" "42 1\n"

if [ "$BACKEND" = "asm" ]; then
    cat > dir183.sp <<'SPEOF'
def unreachable() -> int { return DIR4.len + DIR8.len; }
def main() { return 0; }
SPEOF
    if ! "$SPELL" -S -o dir183 dir183.sp ||
            grep -Eq '\[rip \+ spell_g_DIR[48]\]' dir183.s; then
        echo "step 183: unused direction array initialization was emitted"
        fail_count=$((fail_count+1))
    fi
    n=$((n+1))

    cat > dir183.sp <<'SPEOF'
def len8() -> int { return DIR8.len; }
def main() { f = len8; print(f()); }
SPEOF
    if ! compile_spell dir183 dir183.sp ||
            grep -Eq '\[rip \+ spell_g_DIR4\]' dir183.s ||
            ! out=$(./dir183) || [ "$out" != "8" ]; then
        echo "step 183: direction arrays were not selected independently"
        fail_count=$((fail_count+1))
    fi
    n=$((n+1))
    rm -f dir183.sp dir183.s dir183
fi
# step 154: 文頭の単独の Y / N は Yes / No 出力の糖衣（<< "Yes" /
# << "No" と等価）。直後が文の終わりの場合だけが対象で、それ以外
# の位置では従来どおり変数として扱われる
one_io_test "def main() { Y; return 0; }" "" "Yes\n"
one_io_test "def main() { N; return 0; }" "" "No\n"
one_io_test "def main() { c = 1; if c: Y; if c == 0: N; else: Y; return 0; }" "" "Yes\nYes\n"
one_io_test "def main() { c = 0; if c { Y; } else { N; } return 0; }" "" "No\n"
one_io_test "def main() { Y = 5; << Y; N = 3; << N + 1; << Y * N; return 0; }" "" "5\n4\n15\n"
one_io_test "def main() { print(1, 2); return 0; }" "" "1 2\n"
# step 152: 所属判定 `in` / `not in`。`x in a` は `a.__contains__(x)`
# への展開で、配列（== の線形走査）・文字列（部分文字列）・Dict
# （キーの有無）に効く。利用者クラスの `__contains__` にも効く
one_io_test "def main() { print(3 in [1, 2, 3]); print(9 in [1, 2, 3]); print(\"b\" in [\"a\", \"b\"]); print(frac(1, 2) in [frac(1, 3), frac(2, 4)]); print(3 not in [1, 2, 3]); print(9 not in [1, 2, 3]); return 0; }" "" "true\nfalse\ntrue\ntrue\nfalse\ntrue\n"
one_io_test "def main() { print(\"bc\" in \"abcd\"); print(\"bd\" in \"abcd\"); print(\"\" in \"abc\"); print(\"bd\" not in \"abcd\"); print(\"bc\" not in \"abcd\"); return 0; }" "" "true\nfalse\ntrue\ntrue\nfalse\n"
one_io_test "def main() { d = Dict<str, int>(zero_int); d[\"x\"] = 5; print(\"x\" in d); print(\"y\" in d); print(\"y\" not in d); e = Dict<int, str>(zero_str); e[7] = \"a\"; print(7 in e); print(8 in e); print(8 not in e); return 0; }" "" "true\nfalse\ntrue\ntrue\nfalse\ntrue\n"
one_io_test "class Bag { items: [int]; def __init__(self, items: [int]) { self.items = items; } def __contains__(self, v: int) -> bool { return v * 2 in self.items; } } def main() { b = Bag([2, 4, 6]); print(2 in b); print(5 in b); print(5 not in b); return 0; }" "" "true\nfalse\ntrue\n"
one_io_test "def fro(ro a: [int], v: int) -> bool { return v in a; } def main() { a = [1, 2, 3]; print(fro(a, 2)); print(fro(a, 9)); return 0; }" "" "true\nfalse\n"
# step 152: 評価はメソッド呼び出しの作法どおり「容器→値」の順で
# 各1回（__contains__ への展開のため。この順序を仕様として固定）
one_io_test "n = 0; def cv() -> int { print(\"v\"); n = n + 1; return 2; } def cc() -> [int] { print(\"c\"); n = n + 10; return [1, 2]; } def main() { r = cv() in cc(); print(r); print(n); return 0; }" "" "c\nv\ntrue\n11\n"
# step 152: 連鎖は `==` と同じ段の中で効く（Python と同じく各辺が
# 隣同士の比較になる）。`<` の段とは混ざらない（既存の `==` と
# `<` の関係と同じ）
one_io_test "def main() { print(1 in [1, 2] in [[1, 2], [3]]); print(1 + 1 == 2 in [2]); print(5 not in [1, 2] in [[1, 2]]); return 0; }" "" "true\ntrue\ntrue\n"
one_io_test "def main() { print(INF in [INF, 1]); ia: [inf] = [1, INF]; print(1 in ia); print(5 in ia); print([1, 2] in [[1, 2], [3]]); print(true in [true, false]); return 0; }" "" "true\ntrue\nfalse\ntrue\ntrue\n"
one_io_test "def main() { print(INF); print(-INF); print(5); return 0; }" "" "inf\n-inf\n5\n"
one_io_test "def main() { x: inf = 42; print(f\"v={x} w={INF}\"); return 0; }" "" "v=42 w=inf\n"
one_io_test "def main() { print(INF, 3); return 0; }" "" "inf 3\n"
one_io_test "def main() { print([INF, 1]); return 0; }" "" "inf 1\n"
one_io_test "def main() { s = \"n=\" + INF.__str__(); print(s); return 0; }" "" "n=inf\n"
one_io_test "def main() { x: inf = -INF + (9223372036854775807 + 1); print(x); return 0; }" "" "-inf\n"
one_runtime_error_test "def main() { a: inf = INF; b: inf = a - a; return 0; }" "未定義演算"
one_runtime_error_test "def main() { a: inf = INF; z = 0; print(a * z); return 0; }" "未定義演算"
one_runtime_error_test "def main() { a: inf = INF; print(a / a); return 0; }" "未定義演算"
one_runtime_error_test "def main() { a: inf = INF; print(a % a); return 0; }" "未定義演算"
# step 114 / step 272: 添え字の範囲外（実行時に決まる形）は実行時エラー
one_runtime_error_test "def main() { print(([7] * 0)[0]); }" "範囲外"
one_runtime_error_test "def get(a: [int], i: int) { print(a[i]); } def main() { get([1, 2, 3], 3); return 0; }" "範囲外"
one_runtime_error_test "def get(a: [int], i: int) { print(a[i]); } def main() { get([1, 2, 3], 0 - 4); return 0; }" "範囲外"
one_runtime_error_test "def put(rw a: [int], i: int) { a[i] = 9; } def main() { a = [1, 2, 3]; put(a, 3); return 0; }" "範囲外"
one_runtime_error_test "def put(rw a: [int], i: int) { a[i] = 9; } def main() { a = [1, 2, 3]; put(a, 0 - 4); return 0; }" "範囲外"
one_runtime_error_test "def get(a: [int], i: int) { print(a[i]); } def main() { a: [int] = []; get(a, 0); return 0; }" "範囲外"
one_runtime_error_test "def get(s: str, i: int) { print(s[i]); } def main() { get(\"abc\", 3); return 0; }" "範囲外"
one_runtime_error_test "def get(s: str, i: int) { print(s[i]); } def main() { get(\"\", 0); return 0; }" "範囲外"
# step 145: str への添字代入の範囲外と、空文字列の代入は実行時エラー
one_runtime_error_test "def main() { s = \"abc\"; i = 3; s[i] = \"x\"; return 0; }" "範囲外"
one_runtime_error_test "def main() { s = \"abc\"; s[0] = \"\"; return 0; }" "範囲外"
one_runtime_error_test "def main() { print(mint99(1) / mint99(0)); return 0; }" "逆元は存在しません"
one_runtime_error_test "def main() { print(mint17(0).inv()); return 0; }" "逆元は存在しません"
one_runtime_error_test "def main() { print(mint99(1) / 998244353); return 0; }" "逆元は存在しません"
# step 150: frac の実行時エラー（分母0・0での除算・桁あふれ）
one_runtime_error_test "def main() { print(frac(1, 0)); return 0; }" "分母が0の分数は作れません"
one_runtime_error_test "def main() { print(1//0); return 0; }" "逆元は存在しません"
one_runtime_error_test "def main() { print(frac(1, 2) / frac(0, 1)); return 0; }" "逆元は存在しません"
one_runtime_error_test "def main() { print(frac(0).inv()); return 0; }" "逆元は存在しません"
one_runtime_error_test "def main() { print(frac(9223372036854775807) * frac(2)); return 0; }" "桁あふれ"
one_runtime_error_test "def main() { print(frac(9223372036854775807) + frac(1)); return 0; }" "桁あふれ"
one_runtime_error_test "def main() { print(frac(1, 2).decimal(-1)); return 0; }" "桁数は0以上"
# step 150 修正: 正規形が表現できない int 最小値の形は桁あふれエラー
one_runtime_error_test "def main() { print(frac(0 - 9223372036854775807 - 1, -1)); return 0; }" "桁あふれ"
one_runtime_error_test "def main() { print(frac(1, 0 - 9223372036854775807 - 1)); return 0; }" "桁あふれ"
# step 150: frac と `//` の出力
one_io_test "def main() { print(frac(1, 2) + frac(1, 3)); print(frac(2, 4)); print(frac(-1, 2)); print(1//2//3); print(2 + 1//2); return 0; }" "" "5/6\n1/2\n-1/2\n1/6\n5/2\n"
one_io_test "def main() { print(frac(1, 3).decimal(10)); print(frac(2, 3).decimal(5)); print(frac(-7, 2).decimal(3)); return 0; }" "" "0.3333333333\n0.66667\n-3.500\n"
# step 150 修正: int 最小値が絡む frac の構築と decimal
one_io_test "def main() { m = 0 - 9223372036854775807 - 1; print(frac(m, -2)); print(frac(2, m)); print(frac(m, m)); print(frac(m, 1).decimal(0)); print(frac(m, 3).decimal(5)); return 0; }" "" "4611686018427387904\n-1/4611686018427387904\n1\n-9223372036854775808\n-3074457345618258602.66667\n"
one_io_test "def main() { d: Dict<frac, int> = Dict(zero_int); d[frac(1, 2)] = 5; print(d[frac(2, 4)]); print(7 / 2); return 0; }" "" "5\n3\n"
one_io_test "def main() { yn 1 < 2; yn 1 > 2; return 0; }" "" "Yes\nNo\n"
one_io_test "def main() { a- = in[3]; print(a); return 0; }" "1 2 3\n" "0 1 2\n"
one_io_test "def main() { print_int(0 - 10); putchar(10); print_int(0 - 100); putchar(10); print_int(0 - 1); putchar(10); return 0; }" "" "-10\n-100\n-1\n"
one_io_test "def main() { x = in; print_int(x); putchar(10); return 0; }" "-9223372036854775808\n" "-9223372036854775808\n"
# step 176: 端点、ゼロ、末尾が 0 の負数と、独立した変換結果
one_io_test "def main() { lo = 0 - 9223372036854775807 - 1; hi = 9223372036854775807; z = 0; n = -100; print(f\"{lo} {hi} {z} {n}\"); a = n.__str__(); b = n.__str__(); a[0] = \"1\"; print(a, b); return 0; }" "" "-9223372036854775808 9223372036854775807 0 -100\n1100 -100\n"
# キャッシュ付き配列ヘッダでも文字列の長さと内容が正しい
one_io_test "def main() { a = [5, 7]; n = a.sum(0..2); s = n.__str__(); if (s.len != 2) { return 1; } print_str(s); putchar(10); return 0; }" "" "12\n"
# str([char]) が利用者定義の関数へ解決される場合
one_io_test "def str(a: [char]) -> str { putchar(a[0]); putchar(10); exit(0); } def main() { n = 20; print(n.__str__()); return 0; }" "" "2\n"
# step 203: 符号と端点、引数の一度だけの評価、同じ stdout 内での順序。
one_io_test "def value() -> int { print_str(\"v=\"); return -100; } def main() { putchar(62); print(value()); print(0); print(9223372036854775807); print(0 - 9223372036854775807 - 1); print(\"done\"); return 0; }" "" ">v=-100\n0\n9223372036854775807\n-9223372036854775808\ndone\n"
one_io_test "def str(a: [char]) -> str { putchar(a[0]); putchar(10); exit(0); } def main() { print(20); return 1; }" "" "2\n"
one_io_test "def print(s: str) { __println(s); } def print(n: int) { putchar(n + 1); } def main() { print(64); return 0; }" "" "A"
one_io_test "def print_str(n: int) { putchar(n); } def main() { print(42); return 0; }" "" "42\n"
# step 214: 空文字列と埋め込み NUL を含む出力をバイト単位で確認する。
step214_source='def main() { a: [char] = [65, 0, 255, 10, 66]; putchar(62); print_str(""); print_str(str(a)); print(42); print("end", end="!"); }'
one_io_test "$step214_source" "" ">A\0000\0377\nB42\nend!"
one_io_test 'def print_str(n: int) { putchar(n); } def main() { print_str(65); print_str("B"); }' "" "AB"

# step 117: [int] の print は専用経路（要素ごとの __str__ を
# 経ない）へ振り替える。出力が従来とバイト単位で同一であること
one_io_test "def main() { a: [int] = []; print(a); print([42]); print([1, 2, 3]); return 0; }" "" "\n42\n1 2 3\n"
one_io_test "def main() { print([9223372036854775807, 0 - 9223372036854775807 - 1, 0, 0 - 1]); return 0; }" "" "9223372036854775807 -9223372036854775808 0 -1\n"
one_io_test "def main() { a = [10, -20, 30]; print(a); a.append(40); print(a); return 0; }" "" "10 -20 30\n10 -20 30 40\n"
one_io_test "def main() { print([1, 2], 3); print(3, [1, 2]); return 0; }" "" "1 2 3\n3 1 2\n"
# print の引数は二重評価しない（inf 引数・[int] 引数の変換が次の引数を
# 巻き込まないこと。g の副作用は1回だけ現れる）
one_io_test "def g() -> int { print_int(9); return 7; } def main() { x: inf = INF; print(x, g()); print([1], g()); return 0; }" "" "inf 97\n1 97\n"
# step 117: [int] の print が専用経路へ振り替わっていること（生成
# asm が __print_int_array を呼ぶ）。他の型の print では呼ばれない
one_intprint_test() {
    if [ "$BACKEND" = "c" ]; then
        return
    fi
    printf '%s' "$1" > ipchk.sp
    "$SPELL" -S -o ipchk ipchk.sp
    # 呼び出しはスタック調整の分岐で2行に分かれるため、件数では
    # なく有無（yes = 呼ばれる / no = 呼ばれない）で見る
    got=$(grep -Ec 'call spell_f___print_int_array([[:space:]]|$)' ipchk.s)
    ok=0
    if [ "$2" = "yes" ] && [ "$got" -ge 1 ]; then ok=1; fi
    if [ "$2" = "no" ] && [ "$got" = "0" ]; then ok=1; fi
    if [ "$ok" != "1" ]; then
        echo "intprint test failed: calls=$got want=$2: $1"
        fail_count=$((fail_count+1))
    fi
    n=$((n+1))
    rm -f ipchk.sp ipchk.s
}

one_intprint_test "def main() { a = [1, 2, 3]; print(a); return 0; }" yes
one_intprint_test "def main() { a = [1, 2, 3]; print(a, \"x\"); return 0; }" no
one_io_test "def main() { s = in_str; for x in s { if (x != \"A\") { x = \".\"; } } print(s); return 0; }" "ABCA\n" "A..A\n"
# step 60: 短絡評価と連鎖比較の副作用回数（中間項はちょうど1回だけ評価される）
one_io_test "cnt = 0;
def inc(v: int) -> int { cnt = cnt + 1; return v; }
def main() {
    a = (inc(0) == 1) && (inc(5) == 5);
    print(cnt);
    b = (inc(2) == 2) || (inc(5) == 5);
    print(cnt);
    d = (inc(3) == 3) && (inc(4) == 4);
    print(cnt);
    e = inc(1) < inc(2) < inc(3);
    print(cnt);
    print(a);
    print(b);
    print(d);
    print(e);
    return 0;
}" "" "1\n2\n4\n7\nfalse\ntrue\ntrue\ntrue\n"

# ドライバ層（step 59）のテスト。引数・標準出力・標準エラー・終了コードを
# 別々に照合する。$1=ソース $2=期待する標準出力 $3=期待する標準エラー
# $4=期待する終了コード 残り=プログラムへの引数
one_driver_test() {
    printf '%s' "$1" > drv.sp
    compile_spell drv drv.sp
    local expected_out="$2" expected_err="$3" expected_code="$4"
    shift 4
    ./drv "$@" > drv.out 2> drv.err
    local code=$?
    printf '%b' "$expected_out" > drv.expout
    printf '%b' "$expected_err" > drv.experr
    if [ "$code" != "$expected_code" ] || ! cmp -s drv.expout drv.out || ! cmp -s drv.experr drv.err; then
        echo "driver test failed: $1 (exit $code)"
        fail_count=$((fail_count+1))
    fi
    n=$((n+1))
    rm -f drv.sp drv drv.$SRCEXT drv.out drv.err drv.expout drv.experr drv_data.txt
}

# 到達可能性（step 63）: 生成された asm に、入口から辿れる関数と使う
# ヘルパだけが含まれることを見る。$1=ソース $2=含まれるラベル断片
# $3=含まれてはいけないラベル断片
one_reach_test() {
    printf '%s' "$1" > reach.sp
    # $4 / $5 は C バックエンド用のパターン（省略時は $2 / $3 と同じ）。
    # 生成名の形が違うものだけ呼び出し側で渡す
    local want=$2 reject=$3
    if [ "$BACKEND" = "c" ]; then
        want=${4:-$2}
        reject=${5:-$3}
        "$SPELL" -C -o reach.c reach.sp
        reach_src=reach.c
    else
        "$SPELL" -S -o reach reach.sp
        reach_src=reach.s
    fi
    if ! grep -q "$want" $reach_src || grep -q "$reject" $reach_src; then
        echo "reach test failed: $1 (want: $want, reject: $reject)"
        fail_count=$((fail_count+1))
    fi
    n=$((n+1))
    rm -f reach.sp reach.s reach.c
}

# NASM 変換（AtCoder 提出経路）の回帰ガード: 生成 asm を nasm2gas.py で
# 変換した結果に、GAS 専用ディレクティブが残っていないことを見る。
# step 104 の .data 追加で .quad / .byte / .balign が未変換のまま残り
# AtCoder で CE になった事故の再発防止（nasm 本体は要らない検査）
one_nasm_test() {
    if [ "$BACKEND" = "c" ]; then
        return
    fi
    printf '%s' "$1" > nasmchk.sp
    if ! "$SPELL" -S -o nasmchk nasmchk.sp ||
       ! python3 ../tools/nasm2gas.py nasmchk.sp < nasmchk.s > nasmchk.asm; then
        echo "nasm test failed: compilation or conversion failed: $1"
        fail_count=$((fail_count+1))
    elif [[ -n "$2" ]] &&
         { ! grep -Fxq "extern $2" nasmchk.asm ||
           ! grep -Eq "^[[:space:]]*call $2 wrt [.][.]plt$" nasmchk.asm; }; then
        echo "nasm test failed: missing external call to $2: $1"
        fail_count=$((fail_count+1))
    elif [[ -n "$3" ]] &&
         { ! grep -Fxq "extern $3" nasmchk.asm ||
           ! grep -Fq "[rel $3 wrt ..got]" nasmchk.asm; }; then
        echo "nasm test failed: missing GOT reference to $3: $1"
        fail_count=$((fail_count+1))
    elif grep -Eq '^[[:space:]]*\.(quad|byte|balign|data|bss|text|zero|global|intel_syntax|section)\b' nasmchk.asm; then
        echo "nasm test failed: GAS directive left unconverted: $1"
        fail_count=$((fail_count+1))
    fi
    n=$((n+1))
    rm -f nasmchk.sp nasmchk.s nasmchk.asm
}

one_nasm_test "g = \"global\"; def main() { s = \"hello\"; e = \"\"; t = f\"v={1}\"; print(s + t + e + g); return 0; }"
# step 114: 添え字の範囲確認（スタブへの条件ジャンプを含む形）も
# NASM 変換で壊れないこと
one_nasm_test "def main() { a = [1, 2, 3]; i = 1; print(a[i] + a[-1] + a[2]); return 0; }"
# step 135: 内包表記の集約融合形（蓄積ループ＋空チェックの添え字
# スタブ）も NASM 変換で壊れないこと
one_nasm_test "def main() { a = [1, 2, 3]; print([x * 2 x@a].sum()); print([x x@a].min()); return 0; }"
# step 208: 1バイト置換と汎用経路が同居する生成形。
one_nasm_test 'def main() { print("aba".replace("a", "x"), "aba".replace("ab", "")); }'

# step 207: 整数配列の等値比較から libc を呼び出す。
one_nasm_test 'def main() { print([1, -2] == [1, -2]); }' memcmp

# step 213: 文字列の順序比較から libc を呼び出す。
one_nasm_test 'def main() { print("ab" < "abc"); }' memcmp

# step 214: fwrite の PLT 呼び出しと stdout の GOT 参照。
one_nasm_test "$step214_source" fwrite stdout

# step 209: 単一 int 要素の乗算から生成した充填ループ。
one_nasm_test "def main() { a = [7] * 4; print(a.sum()); }"

# step 217: 数値出力だけの入口と、標準グローバルを使う生成形。
one_nasm_test 'def main() { print(42); }'
one_nasm_test 'def main() { for c in "ab" { print(c); } print(f"max={__frac_max}"); }'

# step 142: debug モードの実行時エラー位置表示。--debug でコンパイル
# したプログラムが、終了コード 1 で「（ファイル名: 行行目）」を含む
# メッセージを出すこと。submit（既定）で位置が出ないことも含めて、
# 既存の one_runtime_error_test 群が従来どおり通るのが submit 側の
# 担保（生成アセンブリのバイト同一性は別途ベンチで確認している）
one_debug_location_test() {
    if [ "$BACKEND" = "c" ]; then
        n=$((n+1))
        return
    fi
    printf '%s' "$1" > dtmp.sp
    "$SPELL" --debug -S -o dtmp dtmp.sp && cc -o dtmp_prog dtmp.s funcs.o
    ./dtmp_prog > dtmp.out 2> dtmp.err
    exit_code=$?
    if [ "$exit_code" = "1" ] && grep -q "$2" dtmp.err; then
        echo "debug location test passed" > /dev/null
    else
        echo "debug location test failed: exit $exit_code"
        cat dtmp.err
        fail_count=$((fail_count+1))
    fi
    n=$((n+1))
    rm -rf dtmp.sp dtmp.s dtmp_prog dtmp.out dtmp.err
}

one_debug_location_test $'def f(a: [int], i: int) -> int {\n    return a[i];\n}\ndef main() {\n    a = [10, 20, 30];\n    print(f(a, 9));\n    return 0;\n}' "（dtmp.sp: 2行目）"
one_debug_location_test $'def main() {\n    a: inf = INF;\n    b: inf = a - a;\n    return 0;\n}' "（dtmp.sp: 3行目）"

# 空の実操作は、確保前と使い切った後の両方で専用エラーになる。
one_debug_empty_test() {
    if [ "$BACKEND" = "c" ]; then n=$((n+1)); return; fi
    printf '%s' "$1" > dtmp.sp
    if "$SPELL" --debug -S -o dtmp dtmp.sp && cc -o dtmp_prog dtmp.s funcs.o; then
        ./dtmp_prog > dtmp.out 2> dtmp.err
        exit_code=$?
    else
        exit_code=0
    fi
    if [ "$exit_code" != 1 ] || ! grep -q "空の $2" dtmp.err || ! grep -q '（prelude.sp: [0-9]*行目）' dtmp.err; then
        echo "debug empty test failed: $1 (exit $exit_code)"
        cat dtmp.err
        fail_count=$((fail_count+1))
    fi
    n=$((n+1))
    rm -f dtmp.sp dtmp.s dtmp_prog dtmp.out dtmp.err
}
for operation in 'h.pop()' 'h.peek()' 'x <- h'; do
    one_debug_empty_test "def main() { h = Heap<int>(); $operation; }" Heap
    one_debug_empty_test "def main() { h = Heap<int>(); h.push(7); h.pop(); $operation; }" Heap
done
for operation in 'q.pop_back()' 'q.pop_front()' 'q.front()' 'q.back()' 'x <- q' 'q -> x'; do
    one_debug_empty_test "def main() { q = Deque<int>(); $operation; }" Deque
    one_debug_empty_test "def main() { q = Deque<int>(); q.push_back(7); q.pop_front(); $operation; }" Deque
done
if [ "$BACKEND" != "c" ]; then
    printf '%s' 'def main() { h = Heap<int>(); h.push(9); h.push(3); q = Deque<int>(); q.push_back(4); q.push_front(2); print(h.peek(), h.pop(), h.pop(), q.front(), q.back(), q.pop_front(), q.pop_back()); }' > dtmp.sp
    if ! "$SPELL" --debug -S -o dtmp dtmp.sp || ! cc -o dtmp_prog dtmp.s funcs.o || ! ./dtmp_prog > dtmp.out 2> dtmp.err || [ "$(cat dtmp.out)" != '3 3 9 2 4 2 4' ]; then
        echo 'debug nonempty containers test failed'
        cat dtmp.err
        fail_count=$((fail_count+1))
    fi
    rm -f dtmp.sp dtmp.s dtmp_prog dtmp.out dtmp.err
fi
n=$((n+1))

# step 142: debug() の振る舞い。debug モードでは stderr へ print と
# 同じ形で出し（引数の副作用も評価される）、submit モードでは文が
# 引数の評価ごと消えること
one_debug_call_test() {
    if [ "$BACKEND" = "c" ]; then
        n=$((n+1))
        return
    fi
    printf '%s' "$1" > dtmp.sp
    "$SPELL" --debug -S -o dtmp dtmp.sp && cc -o dtmp_prog dtmp.s funcs.o
    ./dtmp_prog > dtmp.out 2> dtmp.err
    printf '%b' "$2" > dtmp.err_expected
    printf '%b' "$3" > dtmp.out_expected
    if ! cmp -s dtmp.err_expected dtmp.err || ! cmp -s dtmp.out_expected dtmp.out; then
        echo "debug call test (debug mode) failed: $1"
        fail_count=$((fail_count+1))
    fi
    "$SPELL" -S -o dtmp dtmp.sp && cc -o dtmp_prog dtmp.s funcs.o
    ./dtmp_prog > dtmp.out 2> dtmp.err
    printf '%b' "$4" > dtmp.out_expected
    if [ -s dtmp.err ] || ! cmp -s dtmp.out_expected dtmp.out; then
        echo "debug call test (submit mode) failed: $1"
        fail_count=$((fail_count+1))
    fi
    n=$((n+1))
    rm -rf dtmp.sp dtmp.s dtmp_prog dtmp.out dtmp.err dtmp.out_expected dtmp.err_expected
}

one_debug_call_test "def g() -> int { print(100); return 7; } def main() { debug(1); debug(\"x\"); debug([1, 2]); debug(g()); print(9); return 0; }" "1\nx\n1 2\n7\n" "100\n9\n" "9\n"

# step 179: 未到達の関数と submit の debug 引数に固有のバイト列を
# 出さず、初期化・ラムダ・特殊化メソッド・f-string の参照は残す。
one_str_literal_reach_test() {
    if [ "$BACKEND" = "c" ]; then
        return
    fi
    cat > litreach.sp <<'EOF'
g = "global"
def unused() -> str { return "DEAD179"; }
class Box<T> {
    v: T;
    def __init__(self, v: T) { self.v = v; }
    def text(self) -> str { return "generic"; }
}
def main() {
    f = () -> str => "lambda";
    b = Box(1);
    print(f"{g}/{f()}/{b.text()}");
    debug("DBG179");
}
EOF
    local dead_bytes='.byte 68, 69, 65, 68, 49, 55, 57'
    local debug_bytes='.byte 68, 66, 71, 49, 55, 57'
    printf 'global/lambda/generic\n' > litreach.expected
    printf 'DBG179\n' > litreach.debug_expected
    if "$SPELL" -S -o litreach litreach.sp &&
            ! grep -Fq "$dead_bytes" litreach.s &&
            ! grep -Fq "$debug_bytes" litreach.s &&
            cc -o litreach litreach.s funcs.o &&
            ./litreach > litreach.out 2> litreach.err &&
            cmp -s litreach.expected litreach.out && [ ! -s litreach.err ] &&
            "$SPELL" --debug -S -o litreach litreach.sp &&
            ! grep -Fq "$dead_bytes" litreach.s &&
            cc -o litreach litreach.s funcs.o &&
            ./litreach > litreach.out 2> litreach.err &&
            cmp -s litreach.expected litreach.out &&
            cmp -s litreach.debug_expected litreach.err; then
        :
    else
        echo "string literal reachability test failed"
        fail_count=$((fail_count+1))
    fi
    n=$((n+1))
    rm -f litreach litreach.{sp,s,out,err,expected,debug_expected}
}

one_str_literal_reach_test

# step 199: 比較用の共有リテラルは一時配列や str の構築を必要としない。
if [ "$BACKEND" = "asm" ]; then
    cat > littemp199.sp <<'EOF'
def matches199(s: str) -> bool { return s == "abc"; }
def main() { print(matches199("abc"), matches199("abd")); }
EOF
    if ! compile_spell littemp199 littemp199.sp ||
        ! littemp_output=$(./littemp199) || [ "$littemp_output" != "true false" ] ||
        ! awk '
            /^class[$]str\.__init__[^:]*:$/ { constructor = 1 }
            /^[.]global / { fn = 0 }
            /^spell_f_matches199:$/ { fn = 1; found = 1 }
            fn && $1 == "call" && $2 ~ /^(malloc|__rt_spell_free_array)$/ { temporary = 1 }
            END { exit !(found && !temporary && !constructor) }
        ' littemp199.s; then
        echo "step 199 shared string literal temporary test failed"
        fail_count=$((fail_count+1))
    fi
    n=$((n+1))
    rm -f littemp199 littemp199.{sp,s}
fi

# step 179: 融合 f-string だけが参照する断片とゼロ表記もリンクできる
one_io_test 'def main() { n = 0; print(f"left179:{n}:right179"); }' "" "left179:0:right179\n"

# step 142: debug() の型エラーは submit でも検出されることと、
# --debug と --submit の同時指定がエラーになること
one_debug_flag_test() {
    if [ "$BACKEND" = "c" ]; then
        n=$((n+1))
        return
    fi
    printf '%s' "def main() { debug(1, 2); return 0; }" > dtmp.sp
    "$SPELL" -S -o dtmp dtmp.sp 2> dtmp.err
    if [ "$?" = "0" ] || ! grep -q "引数は1個" dtmp.err; then
        echo "debug flag test failed: submit accepted debug(1, 2)"
        fail_count=$((fail_count+1))
    fi
    printf '%s' "def main() { return 0; }" > dtmp.sp
    if "$SPELL" --debug --submit -S -o dtmp dtmp.sp 2> /dev/null; then
        echo "debug flag test failed: --debug --submit accepted"
        fail_count=$((fail_count+1))
    fi
    n=$((n+1))
    rm -rf dtmp.sp dtmp.s dtmp.err
}

one_debug_flag_test

# step 143: トップレベルのループ変数もループのスコープにする
# （関数内と同じ step 102 の意味論）。同名を違う要素型で再利用
# でき、入れ子では覆い隠しされ、同名グローバルはループ後に
# 元の値で見える。step 193 以降、本体と外側で共有する変数は
# ループの前で束縛する。
one_io_test $'n = 3\na = ["x", "y"]\ni@n:\n    print(i)\ni@a:\n    print(i)\n' "" "0\n1\n2\nx\ny\n"
one_io_test $'a = [1, 2]\nb = ["a", "b", "c"]\ni@a:\n    i@b:\n        print(i)\n    print(i)\n' "" "a\nb\nc\n1\na\nb\nc\n2\n"
one_io_test $'i = 99\na = [1, 2]\ni@a:\n    print(i)\nprint(i)\n' "" "1\n2\n99\n"
one_io_test $'a = [1, 2]\nx = 0\ni@a:\n    x = 5\nprint(x)\n' "" "5\n"
one_io_test $'ps = [{1, 2}, {3, 4}]\np@ps:\n    print(p.x)\nq = ["a"]\np@q:\n    print(p)\n' "" "1\n3\na\n"
one_io_test $'g = [[1, 2], [3, 4]]\ns = 0\nk@100:\n    row@g:\n        s = s + row[0]\nprint(s)\nprint(g[1][1])\n' "" "400\n4\n"

# step 143: ループ後のループ変数と、for...else の else 側からの
# 参照は未定義エラーになること
one_toplevel_loop_error_test() {
    printf '%s' "$1" > dtmp.sp
    if "$SPELL" -S -o dtmp dtmp.sp 2> dtmp.err; then
        echo "toplevel loop error test failed: compiled successfully: $1"
        fail_count=$((fail_count+1))
    elif ! grep -q "は定義されていません" dtmp.err; then
        echo "toplevel loop error test failed: unexpected error: $1"
        cat dtmp.err
        fail_count=$((fail_count+1))
    fi
    n=$((n+1))
    rm -rf dtmp.sp dtmp.s dtmp.err
}

one_toplevel_loop_error_test $'a = [1, 2]\ni@a:\n    print(i)\nprint(i)\n'
one_toplevel_loop_error_test $'a = [1, 2]\ni@a:\n    print(i)\nelse:\n    print(i)\n'

# step 193: 大域の更新、型推論と型注釈による遮蔽、入力と再入力。
one_io_test $'x := 40\nif true:\n    x = x + 2\n    x := x + 1\n    print(x)\n    { x: str = "local"; print(x); }\n    print(x)\nprint(x)\n' "" "43\nlocal\n43\n42\n"
one_io_test $'x = 9\n{\n    x := 0\n    >> x\n    print(x)\n    >> x\n    >>> s\n    print(x, s)\n    >>> s\n    print(s)\n}\nprint(x)\n' "1\n2\nhello\nworld\n" "1\n2 hello\nworld\n9\n"
one_io_test $'x = 9\n{\n    x: int = 0\n    >> x-\n    print(x)\n}\n{ x = in; }\nprint(x)\n' "42\n7\n" "41\n7\n"
one_io_test $'>> x\n>> x\nprint(x)\n{ >> a[2]; print(a); }\n{ >>> a[2]; print(a); }\n' "1\n2\n3 4\nhello world\n" "2\n3 4\nhello world\n"
one_io_test $'def from_later() -> int { { later := later + 1; return later; } }\nlater = 41\nprint(from_later(), later)\n' "" "42 41\n"
one_io_test $'def from_later() -> int { print(later); later: int = later + 1; return later; }\nlater = 41\nprint(from_later(), later)\n' "" "41\n42 41\n"
one_io_test $'def zero() -> int { return 0; }\nf = zero\ndef main() { print(f()); }\n{ a := [42]; f = () => a[0]; a[0] = 99; }\n' "" "42\n"
one_io_test $'for i in 0..6 {\n    a := [i, 10];\n    for j in 0..2 {\n        b := [j, 20];\n        if i < 2 { continue 2; }\n        if i == 4 { break 2; }\n        print(a[0], b[0]);\n    }\n}\n{\n    c := [42];\n    print(c);\n    return 0;\n}\n' "" "2 0\n2 1\n3 0\n3 1\n42\n"

# step 155: TESTCASE / @@ セクション。マーカー以降のトップレベル文が
# ケース本体（合成関数 __spell_testcase）になり、マーカー位置で
# T を読んで T 回呼ばれる。ローカル変数はケースごとにまっさらに
# なり、マーカー前のグローバルへの書き込みはケースをまたいで残る
one_io_test $'TESTCASE\n>> a b\n<< a + b\n' "3\n1 2\n10 20\n5 5\n" "3\n30\n10\n"
one_io_test $'@@\n>> a b\n<< a + b\n' "3\n1 2\n10 20\n5 5\n" "3\n30\n10\n"
one_io_test $'TESTCASE\nx = 0\nx += 1\n<< x\n' "3\n" "1\n1\n1\n"
one_io_test $'g = 0\nTESTCASE\ng = g + 1\n<< g\n' "3\n" "1\n2\n3\n"
one_io_test $'def add(a: int, b: int) -> int:\n    return a + b\n\nTESTCASE\n>> a b\n<< add(a, b)\n' "2\n3 4\n10 1\n" "7\n11\n"
one_io_test $'TESTCASE\n>> a\nif a < 0:\n    << "neg"\n    <-\n<< a * 2\n' "3\n5\n-1\n7\n" "10\nneg\n14\n"
one_io_test $'TESTCASE\n<< 1\n' "0\n" ""
one_io_test $'TESTCASE\n>> a\n<< dbl(a)\n\ndef dbl(x: int) -> int:\n    return x * 2\n' "2\n21\n3\n" "42\n6\n"

# step 156: 分解代入。Pos2 / Pos3 は静的に、配列は実行時に長さを
# 検査して要素を対象へ配る。対象は括弧グループで任意の深さに
# 入れ子にでき、`_` は捨て専用。分解対象の式は1回だけ評価される
one_io_test $'calls = 0\ndef get_edge():\n    calls = calls + 1\n    <- (7, 8, 9)\nedge = [(1, 2, 3), (4, 5, 6)]\nc, u, v = edge[1]\n<< c\n<< u\n<< v\ndef main():\n    c2, u2, v2 = get_edge()\n    << c2\n    << u2\n    << v2\n    << calls\n' "" "4\n5\n6\n7\n8\n9\n1\n"
one_io_test "def main() { a, b = (3, 4); print(a); print(b); p = (5, 6); x, y = p; print(x); print(y); q = (7, 8, 9); i, j, k = q; print(i); print(j); print(k); return 0; }" "" "3\n4\n5\n6\n7\n8\n9\n"
one_io_test "def main() { a, b = [10, 20]; print(a); print(b); arr = [30, 40]; x, y = arr; print(x); print(y); return 0; }" "" "10\n20\n30\n40\n"
one_io_test "def main() { ps = [{1, 2}, {3, 4}]; x, y = ps[1]; print(x); print(y); return 0; }" "" "3\n4\n"
one_io_test "def main() { a, (b, c) = 1, (2, 3); print(a); print(b); print(c); return 0; }" "" "1\n2\n3\n"
one_io_test "def main() { m = [[1, 2], [3, 4]]; (d, e), (f, g) = m; print(d); print(e); print(f); print(g); return 0; }" "" "1\n2\n3\n4\n"
one_io_test "def main() { deep = [[[1, 2], [3, 4]], [[5, 6], [7, 8]]]; ((h, i), (j, k)), _ = deep; print(h); print(i); print(j); print(k); return 0; }" "" "1\n2\n3\n4\n"
one_io_test "def main() { p = (11, 12); (s, t) = p; print(s); print(t); return 0; }" "" "11\n12\n"
one_io_test "def main() { u, _ = (21, 22); print(u); _, _, w = (31, 32, 33); print(w); return 0; }" "" "21\n33\n"
one_io_test "def main() { xs = [7, 8]; xs[0], xs[1] = (9, 10); print(xs[0]); print(xs[1]); return 0; }" "" "9\n10\n"
one_io_test $'ga, gb = (1, 2)\n<< ga\n<< gb\n' "" "1\n2\n"
one_io_test "def main() { m = [[1, 2], [3, 4]]; total = 0; old = [9, 9]; for i in 0..100 { (a, b), (c, d) = m; total = total + a + b + c + d; old, (e, f) = [7, 7], m[i % 2]; total = total + old[0] + e + f; } print(total); return 0; }" "" "2200\n"
one_runtime_error_test "def main() { a = 100; b = 200; a, b = [1, 2, 3]; print(a); return 0; }" "分解代入の個数が一致しません"
one_runtime_error_test "def main() { a, b, c = [1, 2]; return 0; }" "分解代入の個数が一致しません"
one_runtime_error_test "def main() { x, (y, z) = [9, 9], [5]; return 0; }" "分解代入の個数が一致しません"
# step 156 (Luna レビュー裁定): `_` の繰り返しは正常系。単独代入で
# 定義した `_` は通常の変数で、複数代入の捨て葉に上書きされない
one_io_test "def main() { _, _ = 1, 2; p = (7, 8); (a, _) = p; print(a); return 0; }" "" "7\n"
one_io_test "def main() { _ = 5; _, x = 1, 2; print(_); print(x); return 0; }" "" "5\n2\n"

# step 157: タプル型。`(式, ...)` は構造的なタプル、Pos リテラルは
# `{x, y}` へ移行し、`{k: v}` は Dict リテラル。タプルは定数添え字・
# 要素ごとの等価・辞書順・ハッシュ合成を持ち、値セマンティクスで
# 束縛コピーされる
one_io_test "def main() { t = (10, \"hi\", 30); print(t[0]); print(t[1]); print(t[-1]); print(t); u: (int, str) = (1, \"x\"); print(u); print((42,)); return 0; }" "" "10\nhi\n30\n(10, hi, 30)\n(1, x)\n(42,)\n"
one_io_test "def main() { print((1, 2) == (1, 2)); print((1, 2) == (1, 3)); print((1, 2) != (1, 3)); print((1, 2) < (1, 3)); print((2, 1) > (1, 9)); print((1, 2) <= (1, 2)); print((1, 2) >= (1, 3)); return 0; }" "" "true\nfalse\ntrue\ntrue\ntrue\ntrue\nfalse\n"
one_io_test "def main() { edges = [(3, 1), (1, 2), (1, 1), (2, 0)]; edges.sort(); print(edges); return 0; }" "" "(1, 1) (1, 2) (2, 0) (3, 1)\n"
one_io_test "def main() { d: Dict<(int, int), str> = Dict(zero_str); d[(1, 2)] = \"a\"; d[(1, 2)] = \"b\"; d[(2, 1)] = \"c\"; print(d[(1, 2)]); print(d[(2, 1)]); print(d.len); return 0; }" "" "b\nc\n2\n"
one_io_test "def main() { m = {\"x\": 1, \"y\": 2}; print(m[\"x\"] + m[\"y\"]); m2: Dict<str, int> = {}; print(m2.len); m3 = {\"a\": 1, \"a\": 5}; print(m3[\"a\"]); return 0; }" "" "3\n0\n5\n"
one_io_test "def main() { arr = [1, 2]; t1 = (arr, 5); t2 = t1; t2[0][0] = 99; print(t1[0][0]); print(arr[0]); x = t1[0]; x[0] = 7; print(t1[0][0]); print(x[0]); return 0; }" "" "1\n1\n1\n7\n"
one_io_test $'def get() -> (int, str):\n    return (7, "seven")\n\ndef main():\n    n, s = get()\n    print(n)\n    print(s)\n    (a, (b, c)) = (1, (2, 3))\n    print(a)\n    print(b)\n    print(c)\n    return 0\n' "" "7\nseven\n1\n2\n3\n"
one_io_test "def main() { t: [(int, int)] = [(1, 2)]; f: fn() -> (int, int) = () -> (int, int) => (3, 4); d: Dict<str, (int, int)> = Dict(() -> (int, int) => (0, 0)); d[\"k\"] = (5, 6); print(t[0]); print(f()); print(d[\"k\"]); return 0; }" "" "(1, 2)\n(3, 4)\n(5, 6)\n"
one_io_test "def main() { p = {3, 4}; print(p.x); q = p + {1, 1}; print(q); r: Pos2 = {5, 6}; print(r[0] + r[1]); s = {1, 2, 3}; print(s.z); return 0; }" "" "3\n4 5\n11\n3\n"
one_io_test "def main() { ts = [(1, \"a\"), (2, \"b\")]; s = 0; for t in ts { s = s + t[0]; } print(s); print(f\"t={ts[1]}\"); return 0; }" "" "3\nt=(2, b)\n"
one_io_test "def main() { a = [(9, 9); 3]; a[0] = (1, 1); print(a[1]); print(a[0]); big = (1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16); print(big[15]); return 0; }" "" "(9, 9)\n(1, 1)\n16\n"

# step 157 修正 (Luna レビュー P2): 配列の中のタプルも値セマンティクス
# どおり再帰的にコピー・解放されること。コピーの独立性と、unpack・
# 多重代入の付け替えをまたいだ正しさを見る
one_io_test "def main() { a = [(1, [10, 20]), (2, [30])]; b = a; x, ys = b[0]; ys.append(99); p, zs = a[0]; print(zs.len); print(a == b); arr, m = ([(7, 8)], 3); print(arr[0][1] + m); return 0; }" "" "2\ntrue\n11\n"
one_io_test "def main() { a = [[(1, 2)], [(3, 4), (5, 6)]]; b = a; a = []; x, y = b[1][1]; print(x + y); t = ([(10, 20)], 1); u, v = t; print(u[0][0] + v); return 0; }" "" "11\n11\n"
# step 158: 異なるタプル型の配列を2つソートしても実体化シンボルが
# 衝突しないこと（修正前はどちらも array$unknown.sort になって
# アセンブルが重複定義で失敗した。Library Checker 検証で発見）。
# 入れ子タプルの鏡像形と、要素数の違うタプルキー Dict の同居も見る
one_io_test "def main() { a: [(int, int, int)] = [(2, 1, 0), (1, 5, 0)]; b: [(int, int, int, int, int)] = [(2, 1, 0, 0, 0), (1, 5, 0, 0, 0)]; a.sort(); b.sort(); print(a[0][0]); print(b[0][0]); return 0; }" "" "1\n1\n"
one_io_test "def main() { c: [((int, int), int)] = [((2, 1), 0), ((1, 5), 0)]; d: [(int, (int, int))] = [(2, (1, 0)), (1, (5, 0))]; c.sort(); d.sort(); print(c[0][0][0]); print(d[0][0]); e: Dict<(int, int), int> = {(1, 2): 10}; f: Dict<(int, int, int), int> = {(1, 2, 3): 20}; print(e[(1, 2)] + f[(1, 2, 3)]); return 0; }" "" "1\n1\n30\n"
# step 158 追加修正（Luna レビュー）: クラス型ラベルに型種接頭辞
# class$ を付け、型種をまたいでも単射にした。class tuple_0 の
# 解放ヘルパ __rt_spell_free_class$tuple_0 とタプル型の解放ヘルパ
# __rt_spell_free_tuple_0 が衝突しないこと（修正前は重複定義で
# アセンブル失敗）。atuple_0 と配列内タプルのコピー・解放も同様
one_io_test "class tuple_0 { x: int; def __init__(self, x: int) { self.x = x; } } def make() -> (int, int) { return (1, 2); } def main() { i = 0; while (i < 3) { a = tuple_0(i); t = make(); print(a.x + t[0]); i = i + 1; } return 0; }" "" "1\n2\n3\n"
one_io_test "class atuple_0 { x: int; def __init__(self, x: int) { self.x = x; } } def main() { i = 0; while (i < 3) { a = atuple_0(i); ts = [(i, i + 1), (i + 2, i + 3)]; us = ts; print(a.x + us[1][0]); i = i + 1; } return 0; }" "" "2\n4\n6\n"
# 宣言可能な小文字クラス名（tuple / var / addr / void / char /
# unknown のジェネリッククラス）が、タプル sort・配列 sort・
# 関数型の実体化と同居しても衝突しないこと。fn / class は
# キーワード、array / int / str / bool は prelude 定義済みで
# 宣言自体が弾かれる
one_io_test "class tuple<U> { v: U; def __init__(self, v: U) { self.v = v; } def get(self) -> U { return self.v; } } class var<U> { v: U; def __init__(self, v: U) { self.v = v; } def get(self) -> U { return self.v; } } class addr<U> { v: U; def __init__(self, v: U) { self.v = v; } def get(self) -> U { return self.v; } } class void<U> { v: U; def __init__(self, v: U) { self.v = v; } def get(self) -> U { return self.v; } } class char<U> { v: U; def __init__(self, v: U) { self.v = v; } def get(self) -> U { return self.v; } } class unknown<U> { v: U; def __init__(self, v: U) { self.v = v; } def get(self) -> U { return self.v; } } class Box<U> { x: U; def __init__(self, x: U) { self.x = x; } def get(self) -> U { return self.x; } } def main() { print(tuple(1).get() + var(2).get() + addr(3).get() + void(4).get() + char(5).get() + unknown(6).get()); print(Box(tuple(10)).get().get() + Box(var(20)).get().get() + Box(addr(30)).get().get()); a = [(2, \"b\"), (1, \"a\"), (2, \"a\")]; a.sort(); print(a[0][0] + a[1][0] + a[2][0]); b = [3, 1, 2]; b.sort(); print(b[0] + b[1] + b[2]); g: Box<fn(int) -> int> = Box((x: int) -> int => x + 200); print(g.get()(2)); return 0; }" "" "21\n60\n5\n6\n202\n"

# step 159: ループ分解と `.enum`。要素（タプル・Pos2 / Pos3・配列）を
# 本体の先頭で分解代入し、葉はループスコープの新規ローカルになる。
# `.enum` は添字（0始まり）と要素の組を渡す。内包表記でも同じ形が使える
one_io_test $'upd = [(1, 10), (2, 20)]\nidx, val @ upd:\n    << idx val\nfor a, b in upd:\n    << a + b\nedge = [(5, 1, 2), (7, 3, 4)]\nfor c, u, v in edge:\n    << c u v\npts = [{1, 2}, {3, 4}]\nx, y @ pts:\n    << x y\nrows = [[1, 2], [3, 4]]\nfor p, q in rows:\n    << p q\n' "" "1 10\n2 20\n11\n22\n5 1 2\n7 3 4\n1 2\n3 4\n1 2\n3 4\n"
one_io_test $'a = [10, 20, 30]\ni, x @ a.enum:\n    << i x\nfor j, y in a.enum:\n    << j y\np @ a.enum:\n    << p\nedge = [(5, 1, 2), (7, 3, 4)]\ni, (c, u, v) @ edge.enum:\n    << i c u v\ns = "ab"\ni, ch @ s.enum:\n    << i ch\n' "" "0 10\n1 20\n2 30\n0 10\n1 20\n2 30\n(0, 10)\n(1, 20)\n(2, 30)\n0 5 1 2\n1 7 3 4\n0 a\n1 b\n"
one_io_test $'a = [10, 20, 30]\ni, x @ a.enum:\n    if x == 20:\n        ^\n    << i x\nelse:\n    << "done"\n_, y @ a.enum:\n    << y\nx = 99\ni, x @ a.enum:\n    << x\n<< x\n' "" "0 10\n2 30\ndone\n10\n20\n30\n10\n20\n30\n99\n"
one_io_test "def main() { a = [10, 20, 30]; print([i + x for i, x in a.enum]); print([i * x i, x @ a.enum]); edge = [(5, 1, 2), (7, 3, 4)]; print([c + u + v for c, u, v in edge]); print([p for p in a.enum]); print([x for i, x in a.enum if i != 1]); return 0; }" "" "10 21 32\n0 20 60\n8 14\n(0, 10) (1, 20) (2, 30)\n10 30\n"
one_io_test $'class Box {\n    enum: [int];\n    def __init__(self, v: [int]) { self.enum = v; }\n}\nb = Box([7, 8])\nx @ b.enum:\n    << x\nclass Gen {\n    def enum(self) -> [int] { return [3, 4]; }\n}\ng = Gen()\nx @ g.enum:\n    << x\n' "" "7\n8\n3\n4\n"
one_io_test $'grid = [[1, 2], [3, 4]]\ni, row @ grid.enum:\n    row[0] = 99\n<< grid[0][0] grid[1][0]\npairs = [(1, 2), (3, 4)]\nfs = []\na, b @ pairs:\n    fs.append(() -> int => a + b)\n<< fs[0]() fs[1]()\nd = {1: 100, 2: 200}\ni, k @ d.enum:\n    << i k d[k]\n' "" "99 99\n3 7\n0 1 100\n1 2 200\n"
one_runtime_error_test $'rows = [[1, 2], [3]]\na, b @ rows:\n    << a b\n' "分解代入の個数が一致しません"
# step 160: ループ分解の葉は単独ループ変数と同じ借用。要素経由の
# 書き換えは即座に届き、葉への代入（再束縛・複合代入）は本体の
# 末尾と break / continue の直前に再構成して書き戻す。append /
# 矢印で伸ばすだけの形は単独形と同じく書き戻されない
one_io_test $'grid = [[1, 2], [3, 4]]\ni, row @ grid.enum:\n    row[0] = 99\n    << grid[0][0]\n<< grid\ngrid2 = [[1, 2], [3, 4]]\ni, row @ grid2.enum:\n    row = [7, 7]\n    << grid2[0][0]\n    !\n<< grid2\ngrid3 = [[1], [2]]\ni, row @ grid3.enum:\n    row += [5]\n<< grid3\ngrid4 = [[1], [2]]\ni, row @ grid4.enum:\n    row.append(9)\n<< grid4\ngrid5 = [[1], [2]]\ni, row @ grid5.enum:\n    row <- 9\n<< grid5\n' "" "99\n99\n99 2 99 4\n1\n7 7 3 4\n1 5 2 5\n1 2\n1 2\n"
one_io_test $'edge = [(5, 1), (7, 3)]\nc, u @ edge:\n    c += 100\n    u *= 2\n<< edge\npts = [{1, 2}, {3, 4}]\nx, y @ pts:\n    x = 99\n<< pts\nrows = [[1, 2], [3, 4]]\na, b @ rows:\n    a = 99\n<< rows\npairs = [(1, 2), (3, 4)]\n(a, b) @ pairs:\n    a, b = b, a\n<< pairs\n' "" "(105, 2) (107, 6)\n99 2 99 4\n99 2 99 4\n(2, 1) (4, 3)\n"
one_io_test $'data = [(1, ([10, 20], 5)), (2, ([30, 40], 6))]\na, (row, n) @ data:\n    row[0] = 99\n    n = 0\n<< data\ngrid = [[1, 2], [3, 4]]\ni, row @ grid.enum:\n    j, x @ row.enum:\n        x = 99\n<< grid\npairs = [([1], [2]), ([3], [4])]\nrow, row @ pairs:\n    row = [9]\n<< pairs\npairs2 = [(1, 10), (2, 20)]\n_, n @ pairs2:\n    n = 99\n<< pairs2\n' "" "(1, (99 20, 0)) (2, (99 40, 0))\n99 99 99 99\n(1, 9) (3, 9)\n(1, 99) (2, 99)\n"
one_io_test $'a = [1, 2, 3, 4]\ni, x @ a.enum:\n    x = x * 10\n    if i == 1:\n        ^\n    if i == 2:\n        !\n    x = 0\n<< a\nb = [1, 2]\ni, x @ b.enum:\n    x += 100\nelse:\n    << "done"\n<< b\nss = ["abc", "def"]\ni, s @ ss.enum:\n    s = "zz"\n<< ss\ns2 = "abc"\ni, c @ s2.enum:\n    c = "z"\n<< s2\n' "" "0 20 30 4\ndone\n101 102\nzz zz\nzzz\n"
# 内包表記の葉は要素のスナップショットの成分を借りるため、要素
# 経由の書き換えは単独変数形と同じく元の容器へは届かない
one_io_test $'grid = [[1, 2], [3, 4]]\nys = [row[0] = 99 for i, row in grid.enum]\n<< grid\n<< ys\n' "" "1 2 3 4\n99 99\n"
# step 160 Luna レビュー P2: 借用葉を return しても、返却境界で値が
# コピーされるため、元の容器が解放された後に確保を挟んでも
# ダングリングしない（enum 経由・通常分解の両方）
one_io_test $'def pick_enum() -> [int]:\n    grid = [[11, 22], [33, 44]]\n    i, row @ grid.enum:\n        if i == 1:\n            return row\n    return [0]\ndef pick_plain() -> [int]:\n    pairs = [(1, [55, 66]), (2, [77, 88])]\n    n, row @ pairs:\n        if n == 2:\n            return row\n    return [0]\na = pick_enum()\nb = pick_plain()\ns = 0\nk @ 0..100000:\n    tmp = [k, k + 1, k + 2]\n    s += tmp[0]\n<< a\n<< b\n<< s > 0\n' "" "33 44\n77 88\ntrue\n"
# 借用葉のコンテナ保存とラムダ捕捉もスナップショットで、保存後に
# 元の容器を書き換えて確保を挟んでも値は保たれる
one_io_test $'grid = [[1, 2], [3, 4]]\nsaved = []\ni, row @ grid.enum:\n    saved <- row\ngrid[0][0] = 99\ngrid[1] = [7, 7]\ns = 0\nk @ 0..100000:\n    tmp = [k, k + 1, k + 2]\n    s += tmp[0]\n<< saved\n<< s > 0\ngrid2 = [[5, 6], [7, 8]]\nfs = []\ni, row @ grid2.enum:\n    fs.append(() -> int => row[0] + row[1])\ngrid2[0][0] = 100\n<< fs[0]() fs[1]()\n' "" "1 2 3 4\ntrue\n11 15\n"
# step 163: memo def（自動メモ化）。注釈なしの fib（引数・戻り値は
# int 既定）、複数引数、str 引数、タプル引数、引数なし、void、
# 副作用が2回目以降は実行されないこと、配列・str 戻り値が
# 呼び出し側の書き換えで汚れないこと、`memo` を変数名・関数名に
# 使う既存の形が壊れないこと
one_io_test $'memo def fib(n):\n    if n < 2:\n        return n\n    return fib(n - 1) + fib(n - 2)\n<< fib(50)\n<< fib(10)\n' "" "12586269025\n55\n"
one_io_test $'memo def f(a, b):\n    return a * 100 + b\n<< f(1, 2) f(1, 2) f(2, 1)\n' "" "102 102 201\n"
one_io_test $'memo def f(s: str) -> int:\n    return s.len\n<< f("hello") f("hello") f("hi")\n' "" "5 5 2\n"
one_io_test $'memo def f(p: (int, int)) -> int:\n    x, y = p\n    return x * 10 + y\n<< f((1, 2)) f((1, 2))\n' "" "12 12\n"
one_io_test $'calls = 0\nmemo def f() -> int:\n    calls += 1\n    return 42\n<< f() f() calls\n' "" "42 42 1\n"
one_io_test $'calls = 0\nmemo def visit(n) -> void:\n    calls += 1\n    << n\nvisit(3)\nvisit(3)\nvisit(4)\n<< calls\n' "" "3\n4\n2\n"
one_io_test $'memo def f(n) -> [int]:\n    return [n, n + 1]\na = f(5)\na[0] = 99\n<< f(5)\n' "" "5 6\n"
one_io_test $'memo def f(s: str) -> str:\n    return s + "!"\na = f("hi")\na[0] = "X"\n<< f("hi")\n' "" "hi!\n"
one_io_test $'memo = 5\nmemo += 1\n<< memo\ndef memo2(x: int) -> int:\n    return x + 1\n<< memo2(41)\n' "" "6\n42\n"
one_io_test $'def memo(x: int) -> int:\n    return x + 1\n<< memo(41)\n' "" "42\n"
# step 163 Luna レビュー P2: bool 引数（__hash__ はあるが __eq__ が
# 無く、等価はスカラ比較）と mint99・frac の値クラス引数もキーに
# 使えること。合成名（__memo_impl_ 等）と同名の利用者定義があっても
# 衝突しないこと。キャッシュヒット時の探査が1回だけであること
# （副作用のある __hash__ の呼び出し回数で固定: ミスは探査+格納で
# 2回、ヒットは1回）
one_io_test $'memo def f(b: bool) -> int:\n    if b:\n        return 1\n    return 0\n<< f(true) f(false) f(true)\n' "" "1 0 1\n"
one_io_test $'memo def g(x: mint99) -> int:\n    return x.val() * 2\nmemo def h(x: frac) -> int:\n    return x.num()\n<< g(mint99(5)) g(mint99(5)) h(1//2) h(2//4)\n' "" "10 10 1 1\n"
one_io_test $'def __memo_impl_f_0(n: int) -> int:\n    return 99\n__memo_cache_f_1 = 7\nmemo def f(n: int) -> int:\n    return n + 1\n<< f(3) f(3) __memo_impl_f_0(0) __memo_cache_f_1\n' "" "4 4 99 7\n"
one_io_test $'hash_calls = 0\nclass K {\n    x: int;\n    def __init__(self, x: int) { self.x = x; }\n    def __hash__(self) -> int { hash_calls += 1; return self.x; }\n    def __eq__(self, o: K) -> bool { return self.x == o.x; }\n}\nmemo def f(k: K) -> int:\n    return k.x * 10\n<< f(K(1)) hash_calls\n<< f(K(1)) hash_calls\n<< f(K(2)) hash_calls\n' "" "10 2\n10 3\n20 5\n"
# step 159 Luna レビュー P3: 内包表記の反復対象で生まれた同名ローカルの
# 退避が固定長64件だと、65件目以降が名前を失ったまま復元されなかった。
# 65個のループ変数と同名ローカルで、内包表記の後も全て読めることを固定
comp65_leaves=""
comp65_iter=""
comp65_read=""
comp65_out=""
for i in $(seq 0 64); do
    if [ -n "$comp65_leaves" ]; then
        comp65_leaves="$comp65_leaves, "
        comp65_iter="$comp65_iter, "
        comp65_read="$comp65_read "
        comp65_out="$comp65_out "
    fi
    comp65_leaves="${comp65_leaves}a$i"
    comp65_iter="${comp65_iter}(a$i = $((i + 10)))"
    comp65_read="${comp65_read}a$i"
    comp65_out="${comp65_out}$((i + 10))"
done
one_io_test "def f() -> void:
    xs = [0 for $comp65_leaves in [[$comp65_iter]]]
    << $comp65_read
f()" "" "$comp65_out\n"

# step 111: レジスタ割り当てが効いている形の生成アセンブリ確認。
# 熱いループ変数がある関数では、callee-saved の退避（mov [rbp-N], rbx
# など）が main の中に現れるはず
one_regalloc_test() {
    if [ "$BACKEND" = "c" ]; then
        return
    fi
    printf '%s' "$1" > regchk.sp
    "$SPELL" -S -o regchk regchk.sp
    awk '/^main:/{f=1; print; next} f && /^[A-Za-z_.$][A-Za-z0-9_.$]*:/{exit} f' regchk.s > regchk_main.s
    if ! grep -Eq 'mov \[rbp-[0-9]+\], (rbx|r12|r13|r14|r15)' regchk_main.s; then
        echo "regalloc test failed: no callee-saved save in main: $1"
        fail_count=$((fail_count+1))
    fi
    n=$((n+1))
    rm -f regchk.sp regchk.s regchk_main.s
}

one_regalloc_test "def main() { s = 0; i = 0; while (i < 100) { s = s + i; i = i + 1; } return s % 7; }"

# step 113: グローバルのレジスタ昇格の生成アセンブリ確認。
# $1=プログラム $2=入口関数のラベル $3=グローバル名 $4=want(1=昇格するはず)
one_gpromote_test() {
    if [ "$BACKEND" = "c" ]; then
        return
    fi
    printf '%s' "$1" > gpchk.sp
    "$SPELL" -S -o gpchk gpchk.sp
    awk -v lbl="^$2:" '$0 ~ lbl {f=1; print; next} f && /^[A-Za-z_.$][A-Za-z0-9_.$]*:/{exit} f' gpchk.s > gpchk_fn.s
    if grep -Eq "mov (rbx|r12|r13|r14|r15), \[rip \+ spell_g_$3\]" gpchk_fn.s; then
        got=1
    else
        got=0
    fi
    if [ "$got" != "$4" ]; then
        echo "gpromote test failed: $3 promoted=$got want=$4: $1"
        fail_count=$((fail_count+1))
    fi
    n=$((n+1))
    rm -f gpchk.sp gpchk.s gpchk_fn.s
}

# トップレベル形（入口は main）: 熱い配列グローバルが昇格する
one_gpromote_test "g = [1, 2, 3]; s = 0; i@50: j@50: s = s + g[0] + g[1] + g[2] + g[0] + g[1] + g[2]; print(s);" "main" "g" 1
# def main がある形では __spell_init が昇格先になる
one_gpromote_test "g = [1, 2, 3]; s = 0; i@50: j@50: s = s + g[0] + g[1] + g[2] + g[0] + g[1] + g[2]; def main() { print(s); return 0; }" "__spell_init" "g" 1
# 2関数で共有するグローバルは昇格しない
one_gpromote_test "g = [1, 2, 3]; s = 0; i@50: j@50: s = s + g[0] + g[1] + g[2] + g[0] + g[1] + g[2]; def peek() -> int { return g[0]; } print(s + peek());" "main" "g" 0
# append の対象は昇格しない
one_gpromote_test "adj = []; i@50: adj.append(i); s = 0; x@adj: s = s + x; print(s);" "main" "adj" 0
# アドレスを取るグローバルは昇格しない
one_gpromote_test "g = 0; p = &g; i@50: j@50: *p = *p + g; print(g);" "main" "g" 0
# 入口関数が本体から呼ばれるプログラムでは昇格しない
one_gpromote_test "g = [1, 2, 3]; s = 0; i@50: j@50: s = s + g[0] + g[1] + g[2] + g[0] + g[1] + g[2]; def caller() { main(); } def main() { print(s); return 0; }" "__spell_init" "g" 0
# 昇格したグローバルの付け替え（ドロップ対象外のまま、付け替え時の古い値の
# 解放だけがレジスタ経由になる）の意味論: t156 と同じ計算をグローバルで
one_io_test "dp = [100, 0, 0]
i@3:
    ndp = dp
    ndp[1] = dp[1] + dp[0]
    ndp[2] = dp[2] + dp[1]
    dp = ndp
print(dp[0] * 10000 + dp[1] * 100 + dp[2]);" "" "1030300\n"

# step 115: ループ変数の値域証明。証明できる添え字は生成 asm で
# 範囲確認（スタブへの条件ジャンプ）が消え、常に範囲外だと示せる
# 形はコンパイルエラー、一部だけ外れうる形は実行時確認が残る。
# $1=プログラム $2=関数ラベル $3=その関数内の確認ジャンプ数
one_rangeproof_test() {
    if [ "$BACKEND" = "c" ]; then
        return
    fi
    printf '%s' "$1" > rpchk.sp
    n=$((n+1))
    if ! "$SPELL" -S -o rpchk rpchk.sp; then
        echo "rangeproof test failed: compilation failed: $1"
        fail_count=$((fail_count+1))
        rm -f rpchk.sp rpchk.s
        return
    fi
    awk -v lbl="^$2:" '$0 ~ lbl {f=1; print; next} f && /^[A-Za-z_$][A-Za-z0-9_.$]*:/{exit} f' rpchk.s > rpchk_fn.s
    got=$(grep -cE 'j(ae|ge) __rt_spell_index_error' rpchk_fn.s)
    if [ ! -s rpchk_fn.s ] || [ "$got" != "$3" ]; then
        echo "rangeproof test failed: label=$2 jumps=$got want=$3: $1"
        fail_count=$((fail_count+1))
    fi
    rm -f rpchk.sp rpchk.s rpchk_fn.s
}

# カウンタ形: i@a.len の a[i] は確認が消える
one_rangeproof_test "def main() { a = [1, 2, 3]; s = 0; i@a.len: s = s + a[i]; print(s); return 0; }" "main" 0
# 範囲形: i@0..a.len の読み書きとも消える
one_rangeproof_test "def main() { a = [1, 2, 3]; i@0..a.len: a[i] = a[i] + 1; print(a.len); return 0; }" "main" 0
# D の形: 長さ n+1 の配列へ j と j+1（j@n）が届く。末尾の
# ループ外の添え字もコピーした固定長から証明できる
one_rangeproof_test "def main() { n = 5; dp = [9] * (n + 1); ndp = dp; j@n: ndp[j + 1] = dp[j]; print(ndp[n]); return 0; }" "main" 0
# 降順形: i@a.len..0 の a[i] も消える
one_rangeproof_test "def main() { a = [1, 2, 3]; s = 0; i@a.len..0: s = s + a[i]; print(s); return 0; }" "main" 0
# 本体で append すると長さが変わるため証明しない（確認が残る）
one_rangeproof_test "def main() { a = [1, 2, 3]; s = 0; i@a.len: { a.append(i); s = s + a[i]; } print(s); return 0; }" "main" 1
# 本体で短い配列に付け替えると証明しない（確認が残る）
one_rangeproof_test "def main() { a = [1, 2, 3]; s = 0; i@3: { a = [4, 5]; s = s + a[i]; } print(s); return 0; }" "main" 1
# step 252: 累積配列のループ内には境界検査を生成しない。
one_rangeproof_test 'def main() { print([1, 2, 3].cumsum); }' 'class[$]array[$]int[.]cumsum' 0
one_rangeproof_test 'def add(a: int, b: int) -> int { return a + b; } def main() { print([1, 2, 3].scan(add)); }' 'class[$]array[$]int[.]scan' 0
# step 238: i - 1 は正規化のみ。i - a.len は i に正規化できる。
one_rangeproof_test "def main() { a = [1, 2, 3]; s = 0; i@a.len: s = s + a[i - 1]; print(s); return 0; }" "main" 0
one_rangeproof_test 'def main() { a = [11, 22, 33]; for i in 0..a.len { print(a[i - a.len]); } }' main 0
one_rangeproof_test 'def main() { a = [11, 22, 33]; for i in a.len { a.append(44); print(a[i - 1], a[i - a.len]); } }' main 2
one_rangeproof_test 'def main() { a = [11, 22, 33]; for i in a.len { print(a[i - 2]); } }' main 0
one_rangeproof_test 'def main() { print("abc"[-3] == "a", "c" == "abc"[2]); }' main 0
one_rangeproof_test 'def main() { i = -1; print("abc"[i] == "c"); }' main 1
one_io_test 'def main() { print("abc"[-3] == "a", "c" == "abc"[2], "abc"[-1] != "c"); }' '' 'true true false\n'
one_runtime_error_test 'def main() { i = 0; print(""[i] == "c"); }' "範囲外"
one_runtime_error_test 'def main() { i = -4; print("abc"[i] == "c"); }' "範囲外"
one_runtime_error_test 'def main() { i = 3; print("abc"[i] == "c"); }' "範囲外"
one_io_test 'def main() { a: [int] = []; for i in a.len { print(a[i - 1], a[i - a.len]); } print(42); }' '' '42\n'
one_io_test 'def main() { a = [11, 22, 33]; for i in a.len { print(a[i - 1], a[i - a.len]); } }' '' '33 11\n11 22\n22 33\n'
one_io_test 'def main() { a = [11, 22, 33]; for i in a.len { a[i - a.len] = a[i - 1] + 1; } print(a); }' '' '34 35 36\n'
one_io_test 'def main() { a = [11, 22]; for i in a.len { a.append(44); print(a[i - 1], a[i - a.len]); } }' '' '44 11\n11 22\n'
one_runtime_error_test 'def main() { a = [11, 22, 33]; for i in a.len { a = [44]; print(a[i - a.len]); } }' "範囲外"
one_runtime_error_test 'def main() { a = [11, 22, 33]; for i in a.len { a = []; print(a[i - 1]); } }' "範囲外"
one_runtime_error_test 'def shrink(rw a: [int]) { a = [44]; } def main() { a = [11, 22, 33]; for i in a.len { shrink(a); print(a[i - a.len]); } }' "範囲外"
one_runtime_error_test 'def shift() -> int { return -4; } def main() { a = [11, 22, 33]; for i in a.len { print(a[i + shift()]); } }' "範囲外"
one_nasm_test 'def main() { a = [11, 22, 33]; for i in a.len { print(a[i - 1], a[i - a.len]); } print("abc"[-1] == "c"); }'
# 境界の変数を本体で書き換えると証明しない（確認が残る）
one_rangeproof_test "def main() { a = [1, 2, 3]; m = 3; s = 0; i@m: { s = s + a[i]; m = 2; } print(s); return 0; }" "main" 1
# 常に範囲外の形はコンパイルエラー（error_tests 配列の step 115 分）
# 一部だけ外れる形は実行時確認が残り、範囲外で実行時エラー。本体が
# 単文なら端の周の範囲外はコンパイルエラーになる（test_oob_warning.py）
one_runtime_error_test "def main() { a = [1, 2, 3]; i@0..a.len + 1: { x = a[i]; print(x); } return 0; }" "範囲外"
# 値の確認: 負の添え字は正規化されて読める（a[-1] は末尾）
one_io_test "def main() { a = [1, 2, 3]; s = 0; i@a.len: s = s + a[i - 1]; print(s); return 0; }" "" "6\n"
# 値の確認: D の形（j+1 への書き込み）
one_io_test "def main() { n = 5; dp = [7] * (n + 1); ndp = dp; j@n: ndp[j + 1] = dp[j] + 1; print(ndp[5] * 10 + ndp[0]); return 0; }" "" "87\n"
# 値の確認: 降順ループ
one_io_test "def main() { a = [1, 2, 3]; s = 0; i@a.len..0: s = s + a[i]; print(s); return 0; }" "" "6\n"
# 値の確認: 多段添え字（外側は証明、内側は従来どおり）
one_io_test "def main() { g = [[1, 2], [3, 4]]; s = 0; i@g.len: j@g[i].len: s = s + g[i][j]; print(s); return 0; }" "" "10\n"
# 空の範囲のループは本体が動かないため、範囲外の添え字があっても
# コンパイルエラーにしない（実行もされない）
one_io_test "def main() { a = [1, 2, 3]; i@5..5: print(a[i + 100]); print(7); return 0; }" "" "7\n"
# step 115 修正: アドレスが逃げた変数は、利用者呼び出しでポインタ
# 経由に書き換えられうるため、呼び出しのたびに事実を落とす。
# `&a` の後で作った長さの事実が、f(q) を越えて残ると範囲外読みを
# 素通りさせてしまう（修正前は 9 の後にゴミを出して exit 0）
one_runtime_error_test "def f(p) { *p = [9]; } def main() { a = [0]; q = &a; a = [1, 2, 3]; f(q); i@3: print(a[i]); return 0; }" "範囲外"
# 順序違い: 事実の後でアドレスを取る形（従来から正しく落ちる）
one_runtime_error_test "def f(p) { *p = [9]; } def main() { a = [1, 2, 3]; q = &a; f(q); i@3: print(a[i]); return 0; }" "範囲外"
# 呼び出しが2段の場合も同じ
one_runtime_error_test "def f(p) { *p = [9]; } def g(p) { f(p); } def main() { a = [0]; q = &a; a = [1, 2, 3]; g(q); i@3: print(a[i]); return 0; }" "範囲外"
# rw 借用で直接渡す形（従来から正しく落ちる）
one_runtime_error_test "def f(&a: [int]) { a = [9]; } def main() { a = [1, 2, 3]; f(a); i@3: print(a[i]); return 0; }" "範囲外"
# int 版: 値の事実が方向の絞り込みに効く形でも、呼び出しで落とす
one_runtime_error_test "def f(p) { *p = 0 - 5; } def main() { n = 0; q = &n; n = 2; f(q); a = [10, 20]; i@0..n: print(a[i]); return 0; }" "範囲外"
# ループ本体の中の利用者呼び出し: 境界（a.len の原子）がエスケープ
# した変数のものなら安定とみなさず、確認を残す（修正前はゴミ）
one_runtime_error_test "def f(p) { *p = [9]; } def main() { a = [1, 2, 3]; q = &a; s = 0; i@a.len: { f(q); s = s + a[i]; } print(s); return 0; }" "範囲外"
one_rangeproof_test "def f(p) { *p = [9]; } def main() { a = [1, 2, 3]; q = &a; s = 0; i@a.len: { f(q); s = s + a[i]; } print(s); return 0; }" "main" 1
# step 115 修正: append の長さ事実の転送は、文位置でも式位置でも
# 効く（式位置は効果の適用で事実が落ちて転送が働かなかった）
one_rangeproof_test "def main() { a = [0, 0]; a.append(0); s = 0; i@3: s = s + a[i]; print(s); return 0; }" "main" 0
one_rangeproof_test "def main() { a = [0, 0]; x = a.append(0); s = 0; i@3: s = s + a[i]; print(s); return 0; }" "main" 0
one_io_test "def main() { a = [1, 2]; x = a.append(3); s = 0; i@3: s = s + a[i]; print(s); return 0; }" "" "6\n"
# step 115 修正: 要素への append は根の変数の長さを変えない。
# 根の長さを +1 して証明に使うと範囲外読みが素通りする（修正前
# は segfault した）
one_runtime_error_test "def main() { b = [[0]]; b[0].append(9); s = 0; i@2: s = s + b[i][0]; print(s); return 0; }" "範囲外"

# step 259: 分岐と短絡の通過条件、検査後の再アクセス、while の帰納範囲。
step259_branches='def work(a: [int], k: int) {
    ?0<=k<a.len: <<a[k];
    print(a[k] if 0 <= k < a.len else 0);
    if 0 <= k && k < a.len && a[k] == 7 { print(1); }
    if k < 0 || k >= a.len || a[k] == 7 { print(2); }
}
work([],0); work([7],-1); work([7],0); work([7],1);'
one_rangeproof_test "$step259_branches" spell_f_work 0
one_io_test "$step259_branches" '' '0\n2\n0\n2\n7\n7\n1\n2\n0\n2\n'
step259_short='def work(a: [int], k: int) {
    if 0 <= k < a.len && (true || (k = 1) == 1) { print(a[k]); }
    if 0 <= k < a.len && !(false && (k = 1) == 1) { print(a[k]); }
}
work([7],0);'
one_rangeproof_test "$step259_short" spell_f_work 0
one_io_test "$step259_short" '' '7\n7\n'

step259_checked='def work(a: [int], k: int) { print(a[k]); print(a[k]); }
def constant(a: [int]) { print(a[1]); print(a[0], a[-2]); }
work([7],-1); constant([3,4]);'
one_rangeproof_test "$step259_checked" spell_f_work 1
one_rangeproof_test "$step259_checked" spell_f_constant 1
one_io_test "$step259_checked" '' '7\n7\n4\n3 3\n'
one_runtime_error_test 'def work(a: [int], k: int) { print(a[k]); print(a[k]); } work([],0);' "範囲外"
one_runtime_error_test 'def work(a: [int], k: int) { print(a[k]); print(a[k]); } work([7],-2);' "範囲外"

step259_edges='def stop(a: [int], i: int, j: int) {
    while true { if i+j >= a.len { !; } if i+j < 0 { return; } print(a[i+j]); !; }
}
def skip(a: [int], k: int) { for i in 2 { if k < 0 || k >= a.len { ^; } print(a[k]); } }
def early(a: [int], k: int) { if k < 0 || k >= a.len { return; } print(a[k]); }
stop([],0,0); stop([7],0,0); stop([7],9223372036854775807,1);
skip([],0); skip([8],0); early([],0); early([9],0);'
one_rangeproof_test "$step259_edges" spell_f_stop 0
one_rangeproof_test "$step259_edges" spell_f_skip 0
one_rangeproof_test "$step259_edges" spell_f_early 0
one_io_test "$step259_edges" '' '7\n8\n8\n9\n'

step259_affine='def work(n: int) {
    a = [7;11]; m = n+1;
    if 0 <= n && n < 10 { print(a[m]); }
}
def count(a: [int]) { i = 0; while i < a.len { print(a[i]); i++; } }
work(9); work(10); work(9223372036854775807); count([]); count([8]);'
one_rangeproof_test "$step259_affine" spell_f_work 0
one_rangeproof_test "$step259_affine" spell_f_count 0
one_io_test "$step259_affine" '' '7\n8\n'

one_runtime_error_test 'def work(a: [int], k: int, flag: bool) { if flag { print(a[k]); } print(a[k]); } work([],0,false);' "範囲外"
one_runtime_error_test 'def work(a: [int], k: int, flag: bool) { if flag && a[k] == 7 { print(0); } print(a[k]); } work([],0,false);' "範囲外"
one_runtime_error_test 'def work(a: [int], k: int) { if k < a.len || (k = 0) == 0 { print(a[k]); } } work([7],-2);' "範囲外"
one_runtime_error_test 'def work(a: [int], k: int) { if 0 <= k && k < a.len && (k = 1) == 1 { print(a[k]); } } work([7],0);' "範囲外"
one_runtime_error_test 'def work(a: [int], k: int) { if 0 <= k < (k = 1) { print(a[k]); } } work([7],0);' "範囲外"
one_runtime_error_test 'def shrink(rw a: [int]) { a = []; } def work(a: [int], k: int) { print(a[k]); shrink(a); print(a[k]); } work([7],0);' "範囲外"
one_runtime_error_test 'def work(a: [int], k: int) { debug(a[k]); print(a[k]); } work([],0);' "範囲外"
one_runtime_error_test 'def work(a: [int]) { i = 0; while i < a.len { print(a[i]); i = -2; ^; i++; } } work([7]);' "範囲外"
one_runtime_error_test 'def work(a: [int], k: int) { while a.len > 0 { if 0 <= k < a.len { !; } return; } print(a[k]); } work([],0);' "範囲外"

# step 264: 逆順の範囲、途中終了するカウンタ、append の個数、正常復帰。
step264_grid='def scan(h: int) {
    if h < 0 { return; }
    a = [7;h]; lo = 0; hi = h;
    for i in h { if a[i] == 7 { !; } lo++; }
    for i in (0..h).rev { if a[i] == 7 { !; } hi--; }
    for i in lo..hi { print(a[i]); }
}
scan(0); scan(1);'
one_rangeproof_test "$step264_grid" spell_f_scan 0
one_io_test "$step264_grid" '' '7\n'
one_runtime_error_test 'def scan(h: int) { a = [7;h]; for i in (0..h).rev { print(a[i]); } } scan(-1);' "範囲外"
one_runtime_error_test 'def scan(h: int) { if h < 0 { return; } a = ["";h]; for i in (0..h).rev { print(a[i][0]); } } scan(1);' "範囲外"

step264_sum='def jumps(n: int, k: int) {
    if k < 1 { return; }
    a = [7;n]; b = [8;n];
    for i in n {
        for j in 1..=k {
            if i+j >= n { !; }
            if j == 2 { ^; }
            print(a[i+j], b[i+j]);
        }
    }
}
jumps(0,1); jumps(1,9223372036854775807); jumps(3,9223372036854775807);'
one_rangeproof_test "$step264_sum" spell_f_jumps 0
one_io_test "$step264_sum" '' '7 8\n7 8\n'
one_runtime_error_test 'def jumps(n: int, k: int) { a = [7;n]; for i in n { for j in 1..=k { if i+j >= n { !; } print(a[i+j]); } } } jumps(2,-3);' "範囲外"

step264_append='def scan(m: int) {
    a: [(int,int)] = [];
    for t in m { a <- (t,0); }
    a.sort();
    i = 0;
    while i < m {
        j = i;
        while j < m && a[j][0] == a[i][0] { print(a[j][0]); j++; }
        i = j;
    }
}
scan(-1); scan(0); scan(1);'
one_rangeproof_test "$step264_append" spell_f_scan 0
one_io_test "$step264_append" '' '0\n'
one_runtime_error_test 'def scan(m: int) { a: [int] = []; for i in m { if i == 0 { ^; } a <- i; } a.sort(); i = 0; while i < m { print(a[i]); i++; } } scan(1);' "範囲外"
one_runtime_error_test 'def clear(rw a: [int]) { a = []; } def scan(m: int) { a: [int] = []; for i in m { a <- i; } a.sort(); clear(a); i = 0; while i < m { print(a[i]); i++; } } scan(1);' "範囲外"

step264_same='def work(n: int, x: int, y: int) {
    d = DSU(n); a = [7;n];
    if d.same(x,y) { print(a[x],a[y]); }
    else { print(a[y],a[x]); }
}
work(1,-1,-1); work(1,0,0); work(2,-2,1);'
one_rangeproof_test "$step264_same" spell_f_work 0
one_io_test "$step264_same" '' '7 7\n7 7\n7 7\n'
one_runtime_error_test 'def work(n: int, x: int) { d = DSU(n); a = [7;n]; alias = d; alias._ps = [-1,-1]; if d.same(x,x) { print(a[x]); } } work(1,1);' "範囲外"
one_runtime_error_test 'def work(n: int, x: int) { d = DSU(n); a = [7;n]; if d.same(x,x) { print(a[x]); } } work(0,0);' "範囲外"

step264_counts='def work(n: int, s: str) {
    cnt = 0;
    for ch in s { if ch == "1" { cnt++; } }
    a = [0]*(n+1);
    for i in n { a[i+1] = a[i]; }
    for i in 0..=(n-cnt) { x = a[i+cnt]+a[i]; print(x); }
}'
one_rangeproof_test "$step264_counts work(0,\"\");" spell_f_work 2
one_io_test "$step264_counts work(0,\"\"); work(1,\"1\");" '' '0\n0\n'
one_runtime_error_test "$step264_counts work(9223372036854775807,\"\");" "範囲外"
one_runtime_error_test "$step264_counts work(0,\"111\");" "範囲外"

# step 260: 同長配列と文内で通過した範囲、退避済みの更新添え字。
step260_equal='def work(n: int, i: int) {
    a = [8;n]; b = [4;n];
    print(min(a[i], b[i]));
    b[i] = abs(a[i] - b[i]);
    print(b[-1]);
}
work(1,0); work(1,-1); work(2,-2);'
one_rangeproof_test "$step260_equal" spell_f_work 1
one_io_test "$step260_equal" '' '4\n4\n4\n4\n4\n4\n'
one_runtime_error_test 'def work(n: int, i: int) { a = [1;n]; b = [2;n]; print(min(a[i], b[i])); } work(0,0);' "範囲外"
one_runtime_error_test 'def work(n: int, i: int) { a = [1;n]; b = [2;n]; print(min(a[i], b[i])); } work(1,1);' "範囲外"
one_runtime_error_test 'def work(n: int, i: int) { a = [1;n]; b = [2;n]; print(min(a[i], b[i])); } work(1,-2);' "範囲外"
one_runtime_error_test 'def work(n: int, use: bool) { a = [1;n]; b = [2;n]; print(use && a[0] == 1); print(b[0]); } work(0,false);' "範囲外"
one_runtime_error_test 'def work(n: int) { a = [1;n]; n--; b = [2;n]; print(min(a[0], b[0])); } work(1);' "範囲外"
one_runtime_error_test 'def shrink(rw b: [int]) -> int { b = []; return 0; }
def work(n: int, i: int) { a = [1;n]; b = [2;n]; print(a[i] + shrink(b) + b[i]); } work(1,0);' "範囲外"

step260_updates='def work(n: int, i: int, j: int) {
    a = [[2;n];n];
    a[i][j]++;
    return a;
}
print(work(1,-1,0)[0]);'
one_rangeproof_test "$step260_updates" spell_f_work 2
one_io_test "$step260_updates" '' '3\n'
one_runtime_error_test 'def shrink(rw row: [int]) -> int { row = []; return 1; }
def work(n: int, i: int, j: int) { a = [[2;n];n]; a[i][j] += shrink(a[i]); } work(1,0,0);' "範囲外"
one_runtime_error_test 'def work(n: int, i: int) { a = [2;n]; a[i] += (a = []).len; } work(1,0);' "範囲外"
one_io_test 'def grow(rw a: [int]) -> int { a.append(10); return 5; }
def work(n: int, i: int) { a = [2;n]; a[i] += grow(a); print(a); } work(1,-1);' '' '2 7\n'

step260_extreme='def work(n: int, i: int) {
    a = [4;n]; print(chmin(a[i], 2), chmax(a[i], 1), a);
}
work(1,-1);'
one_rangeproof_test "$step260_extreme" spell_f_work 2
one_io_test "$step260_extreme" '' 'true false 2\n'
one_runtime_error_test 'def shrink(rw a: [int]) -> int { a = []; return 0; }
def work(n: int, i: int) { a = [2;n]; print(chmin(a[i], shrink(a))); } work(1,0);' "範囲外"
one_io_test 'def shrink(rw a: [int]) -> int { a = []; return 3; }
def work(n: int, i: int) { a = [2;n]; print(chmin(a[i], shrink(a)), a.len); } work(1,0);' '' 'false 0\n'

# 初回の読みを証明できても、候補が配列を縮める場合は書き戻しを検査する。
step261_extreme='def work() {
    a = [4, 4];
    for i in 2 { chmin(a[i], 2); }
    print(a);
}
work();'
one_rangeproof_test "$step261_extreme" spell_f_work 0
one_io_test "$step261_extreme" '' '2 2\n'
step261_extreme_shrink='def work() {
    a = [4, 4];
    i = 0;
    chmin(a[i], (a = []).len);
} work();'
one_rangeproof_test "$step261_extreme_shrink" spell_f_work 1
one_runtime_error_test "$step261_extreme_shrink" "範囲外"

# Deque の公開ファクトリを利用者関数に差し替えた場合は事実を捨てる。
one_runtime_error_test 'b = [2];
def factory() -> int { b = []; return 0; }
def size() -> int { return 1; }
n = size(); a = [1;n]; b = [2;n]; print(a[0]);
q = Deque(); q.factory = factory; q <- 0;
print(b[0]);' "範囲外"

# step 261: 長さを保つコピー、範囲の開始位置、内包表記、スライスの合流。
step261_fixed='def work(n: int) {
    m = 3; a = [4; m]; print(a[0]);
    for pass in n {
        b = [10, 20, 30];
        for i in m { print(a[i-2], b[i]); }
        a = b;
    }
}
work(0); work(1); work(2);'
one_rangeproof_test "$step261_fixed" spell_f_work 0
one_io_test "$step261_fixed" '' '4\n4\n4 10\n4 20\n4 30\n4\n4 10\n4 20\n4 30\n20 10\n30 20\n10 30\n'

step261_start='def work(n: int) {
    a = [5; n]; b = [8; n]; print(a[1]);
    i@2..n: print(a[i], b[i-2]);
}
work(2); work(3);'
one_rangeproof_test "$step261_start" spell_f_work 1
one_io_test "$step261_start" '' '5\n5\n5 8\n'
one_runtime_error_test 'def work(n: int) { a = [0; n]; print(a[1]); i@2..n: print(a[i]); } work(0);' "範囲外"
one_runtime_error_test 'def work(n: int) { a = [0; n]; print(a[1]); i@2..n: print(a[i]); } work(1);' "範囲外"

step261_comp='def work(n: int) {
    a = read_ints(n);
    b = [a[i] i@n];
    print([b[i] i@a.len if i % 2 == 0].sum());
    print([a[i] i@n if a[i] > 0].len);
}
work(0); work(1); work(2);'
one_rangeproof_test "$step261_comp" spell_f_work 0
one_io_test "$step261_comp" '7 -3 8\n' '0\n0\n7\n1\n-3\n1\n'

step261_slice='def work(n: int) {
    a = [7; n];
    if n > 2 { a = a[:2]; n = 2; }
    for j in n { print(a[j]); }
}
work(-9223372036854775807 - 1); work(0); work(1); work(2); work(3);'
one_rangeproof_test "$step261_slice" spell_f_work 0
one_io_test "$step261_slice" '' '7\n7\n7\n7\n7\n'

one_runtime_error_test $'n=1\na=[7;n]\n?n>8:a=a[:8];n=8\nj@n:print(a[j])\n' "範囲外"
one_runtime_error_test 'def work(n: int) { a = [i i@n if i == 0]; for i in n { print(a[i]); } } work(2);' "範囲外"
one_runtime_error_test 'def work(n: int) { a = [1, 2]; for pass in n { print(a[1]); a = [3]; } } work(2);' "範囲外"
one_runtime_error_test 'def work(n: int) { a = [1, 2]; for pass in n { print(a[1]); a = a[:1]; } } work(2);' "範囲外"
one_runtime_error_test 'def work(n: int) { a = [1, 2]; for pass in n { print(a[1]); a.append(3); a = a[:1]; } } work(2);' "範囲外"
one_runtime_error_test 'def shrink(rw a: [int]) { a = [3]; } def work(n: int) { a = [1, 2]; for pass in n { print(a[1]); shrink(a); } } work(2);' "範囲外"
one_runtime_error_test 'def work(n: int) { a = [1, 2]; for pass in n { print(a[1]); for j in 1 { a = [3]; continue 2; } a = [1, 2]; } } work(2);' "範囲外"
one_runtime_error_test 'a = [1, 2]; def shrink() -> int { a = [3]; return 0; } def main() { a = [1, 2]; print([a[i] i@2 if shrink() == 0].sum()); }' "範囲外"
one_runtime_error_test 'def work(n: int) { a = [1, 2]; b = [i i@n if (a = [3]).len == 1]; for i in n { print(a[i]); } } work(2);' "範囲外"

# step 258: 入力長、符号付き affine 添え字、床剰余、int の min/max。
step258_input='def work(n: int) {
    >>a[n];
    >>>s[n];
    b = read_ints(n);
    for i in n { print(a[i], s[i], b[i]); }
}
work(read_int());'
one_rangeproof_test "$step258_input" spell_f_work 0
one_io_test "$step258_input" '1 7 abc 8\n' '7 abc 8\n'
one_io_test "$step258_input" '0\n' ''
one_io_test "$step258_input" '-1\n' ''
step258_readers='def work(n: int) {
    a = read_ints_dec(n); b = read_tokens(n); c = read_ints2(n, 1);
    for i in n { print(a[i], b[i], c[i].len); }
}
work(read_int());'
one_rangeproof_test "$step258_readers" spell_f_work 0
one_io_test "$step258_readers" '1 8 abc 9\n' '7 abc 1\n'
one_io_test "$step258_readers" '0\n' ''
one_runtime_error_test 'def work(read: fn(int) -> [int], n: int) {
    a = read(n); for i in n { print(a[i]); }
}
work((n: int) => [0], 2);' "範囲外"
one_runtime_error_test '__stdin_buf = [49, 50, 0]; __stdin_len = 2; __stdin_ready = true; __stdin_pos = 1;
a = read_ints(__stdin_pos); for i in __stdin_pos { print(a[i]); }' "範囲外"

step258_affine='def work() {
    a = [10, 20, 30, 40]; n = a.len;
    i@2..n: { print(a[i-1], a[i-2], a[a.len-1-i]); }
    c = [7; 2*n]; i@n: print(c[2*i]);
    i@n: print(a[0-i-1]);
    b = [50]; i@2..b.len: print(b[i-2], b[b.len-1-i]);
    i@2..2: print(a[i-1]);
}
work();'
one_rangeproof_test "$step258_affine" spell_f_work 0
one_io_test "$step258_affine" '' '20 10 20\n30 20 10\n7\n7\n7\n7\n40\n30\n20\n10\n50 50\n'
step258_direction='def work(n: int) {
    a = [7; n];
    if a.len > 0 { i@2..a.len: print(a[i-1], a[i-2], a[a.len-1-i]); }
}
work(0); work(1); work(2); work(3);'
one_rangeproof_test "$step258_direction" spell_f_work 0
one_io_test "$step258_direction" '' '7 7 7\n7 7 7\n'
one_runtime_error_test 'def work(n: int) { a = [0; n]; i@2..n: { print(a[i-2]); } } work(0);' "範囲外"
one_runtime_error_test 'def work(n: int) { c = [0; 2*n]; i@n: { print(c[2*i]); break; } } work(4611686018427387904);' "範囲外"
one_rangeproof_test 'def work(n: int) {
    a = [0; n]; i@a.len: print(a[(i + 9223372036854775807) - 9223372036854775807]);
} work(2);' spell_f_work 1

step258_mod='def work(n: int, sm: int) {
    a = [11; n]; i@a.len: print(a[(0-i-1) % a.len]);
    ok = [42; 200]; sm %= 200; print(ok[sm]);
}
work(1, -1); work(0, -200);'
one_rangeproof_test "$step258_mod" spell_f_work 0
one_io_test "$step258_mod" '' '11\n42\n42\n'
one_rangeproof_test 'def work(n: int) { a = [1; n]; print(a[-1 % a.len]); } work(1);' spell_f_work 1
one_runtime_error_test 'def work(x: int) { d = 3; a = [42]; x %= d; d = 1; print(a[x]); } work(-1);' "範囲外"
one_runtime_error_test 'def work(x: int) { a = [1, 2, 3]; x %= a.len; a = [1]; print(a[x]); } work(-1);' "範囲外"
one_runtime_error_test 'def work(x: int, run: bool) {
    a = [1]; q = run && (x %= 1) == 0; print(a[x]);
} work(1, false);' "範囲外"
one_runtime_error_test 'def shrink(rw a: [int]) { a = []; }
def work(x: int) { a = [1]; x %= a.len; shrink(a); print(a[x]); } work(0);' "範囲外"

step258_clamp='counter = 0;
def next(i: int) -> int { counter = 10*counter + i; return i; }
def work(n: int) {
    a = [99; n];
    if a.len > 0 { print(a[min(max(next(1),next(2),0),a.len-1,max(next(3),0))], counter); }
}
work(0); work(1);'
one_rangeproof_test "$step258_clamp" spell_f_work 0
one_io_test "$step258_clamp" '' '99 123\n'
one_runtime_error_test 'def work(n: int, i: int) { a = [1; n]; print(a[min(max(i,0),a.len-1)]); } work(0, 0);' "範囲外"
one_runtime_error_test 'def work(i: int) { a = [1]; print(a[min(i,a.len-1)]); } work(-2);' "範囲外"
one_runtime_error_test 'def work(i: int) { a = [1]; print(a[max(i,0)]); } work(1);' "範囲外"
one_runtime_error_test 'lo = 0;
def change() -> int { lo = -2; return -2; }
a = [1]; print(a[min(max(change(),lo),a.len-1)]);' "範囲外"

# step 257: 地点の長さ等式、局所の別名、検査済み添え字の再利用。
step257_equal='def work(n: int) -> int {
    a = [1; n]; b = [2; n]; c = a; p = [3; n + 1]; z = a.len; s = 0;
    for i in a.len { j = i; s += b[i] + c[i] + a[j] + p[i + 1]; }
    for i in z { s += a[i]; }
    for i in z..0 { s += c[i]; }
    return s;
}
print(work(read_int()));'
one_rangeproof_test "$step257_equal" spell_f_work 0
one_io_test "$step257_equal" '0\n' '0\n'
one_io_test "$step257_equal" '1\n' '9\n'
one_io_test "$step257_equal" '-1\n' '0\n'
step257_update='def update(n: int, i: int, x: int) -> int {
    a = [2; n]; a[i]++; a[i] += x; return a.sum(0..a.len);
}
print(update(read_int(), read_int(), 3));'
one_rangeproof_test 'def work(n: int) { a = [1; n]; for i in a.len { a[i]++; } print(a); } work(1);' spell_f_work 0
one_io_test 'def work(i: int) {
    a = [1, 2, 3]; print(a.sum(0..a.len)); a[i]++; print(a.sum(0..a.len));
} work(-1);' '' '6\n7\n'
one_rangeproof_test "$step257_update" spell_f_update 1
one_io_test "$step257_update" '1 -1\n' '6\n'
one_io_test "$step257_update" '1 0\n' '6\n'
one_io_test "$step257_update" '3 -3\n' '10\n'
one_io_test "$step257_update" '3 -1\n' '10\n'
one_io_test "$step257_update" '3 2\n' '10\n'
one_runtime_error_test 'def update(n: int, i: int) { a = [2; n]; a[i]++; } update(0, 0);' "範囲外"
one_runtime_error_test 'def update(n: int, i: int) { a = [2; n]; a[i]++; } update(3, -4);' "範囲外"
one_runtime_error_test 'def update(n: int, i: int) { a = [2; n]; a[i] += 1; } update(3, 3);' "範囲外"

one_runtime_error_test 'def work(n: int) { a = [1; n]; b = a; a.append(2); for i in a.len { print(b[i]); } } work(1);' "範囲外"
one_runtime_error_test 'def work(n: int) { a = [1; n]; b = a; b = b[:0]; for i in a.len { print(b[i]); } } work(1);' "範囲外"
one_runtime_error_test 'def work(n: int) { a = [1; n]; n = 0; b = [2; n]; for i in a.len { print(b[i]); } } work(1);' "範囲外"
one_runtime_error_test 'def shrink(rw b: [int]) { b = []; } def work(n: int) { a = [1; n]; b = a; shrink(b); for i in a.len { print(b[i]); } } work(1);' "範囲外"
one_io_test 'def change(rw a: [int], rw i: int) -> int { a.append(10); i = 0; return 5; }
def work(i: int) { a = [1, 2]; j = i; a[j] += change(a, j); print(a, j); }
work(-1);' '' '1 2 7 0\n'
one_rangeproof_test 'def delta() -> int { return 1; } def work(i: int) { a = [1, 2]; a[i] += delta(); } work(-1);' spell_f_work 1
one_io_test 'calls = 0; def idx() -> int { calls++; return -1; }
a = [1, 2]; a[idx()]++; print(a, calls);' '' '1 3 1\n'

one_runtime_error_test 'def work(use: bool) { a = [1]; v = use && a.append(2) > 0; for i in 2 { print(a[i]); } } work(false);' "範囲外"
one_runtime_error_test 'def work(use: bool) { a = [1]; v = a.append(2) if use else 0; for i in 2 { print(a[i]); } } work(false);' "範囲外"
one_runtime_error_test 'def work() { a = [1, 2]; for i in 1 { a = [3]; break; a = [1, 2]; } for j in 2 { print(a[j]); } } work();' "範囲外"
one_runtime_error_test 'def work() { a = [1, 2]; for i in 2 { if i == 1 { for j in 2 { print(a[j]); } } a = [3]; ^; a = [1, 2]; } } work();' "範囲外"
one_runtime_error_test 'def work(n: int) { p = [0; n + 1]; for i in n { print(p[i + 1]); break; } } work(9223372036854775807);' "範囲外"
one_rangeproof_test 'def work(n: int) { a = [0; n]; for i in 0..n + 1 { print(a[i]); } } work(1);' spell_f_work 1

# 式の副作用が追跡枠を超えた場合も、最後の短縮を見落とさない。
step257_touch='def work() { a = [1, 2];'
for ((step257_i=0; step257_i<32; step257_i++)); do
    step257_touch+=" x${step257_i} = 0;"
done
step257_touch+=' v = 0 + ('
for ((step257_i=0; step257_i<32; step257_i++)); do
    step257_touch+="(x${step257_i} = 1) + "
done
step257_touch+='(a = [3]).len); for i in 2 { print(a[i]); } } work();'
one_runtime_error_test "$step257_touch" "範囲外"

one_runtime_error_test 'a = [1, 2];
class Shrinker {
    def __lt__(self, other: Shrinker) -> bool { a = [3]; return true; }
}
x = Shrinker(); y = Shrinker(); a = [1, 2];
for i in 2 { v = min(x, y); print(a[i]); }' "範囲外"

# 長い等式列は途中で打ち切り、添え字の検査を保持する。
step257_alias='def work(n: int) { a = [1; n]; for i in a.len { j0 = i;'
for ((step257_i=1; step257_i<=17; step257_i++)); do
    step257_alias+=" j${step257_i} = j$((step257_i - 1));"
done
step257_alias+=' print(a[j17]); } } work(1);'
one_rangeproof_test "$step257_alias" spell_f_work 1

# step 118: Dict への複合代入の高速経路。単純な右辺では探査1回の
# __probe_update__ が使われ、右辺に呼び出しや対象 Dict への参照が
# ある形・入れ子の Dict では従来の __setitem__ 経路に落ちることを、
# 生成 asm の呼び出し先で確認する
one_dict_opassign_test() {
    if [ "$BACKEND" = "c" ]; then
        return
    fi
    printf '%s' "$1" > dochk.sp
    "$SPELL" -S -o dochk dochk.sp
    if grep -q '__probe_update__' dochk.s; then
        got=1
    else
        got=0
    fi
    if [ "$got" != "$2" ]; then
        echo "dict opassign test failed: probe=$got want=$2: $1"
        fail_count=$((fail_count+1))
    fi
    n=$((n+1))
    rm -f dochk.sp dochk.s
}

one_dict_opassign_test "d: Dict<int, int> = Dict(zero_int); d[1]++; d[2] += 3;" 1
one_dict_opassign_test "d: Dict<int, int> = Dict(zero_int); x = 3; d[1] += x * 2;" 1
one_dict_opassign_test "def f(v: int) -> int { return v; } d: Dict<int, int> = Dict(zero_int); d[1] += f(2);" 0
one_dict_opassign_test "d: Dict<int, int> = Dict(zero_int); d[1] += d[2];" 0
one_dict_opassign_test "def zd() -> Dict<int, int> { return Dict(zero_int); } d: Dict<int, Dict<int, int>> = Dict(zd); d[1][2]++;" 0
# 式の位置での Dict 複合代入の値は新しい値（step 118 で言語の他の
# 複合代入に揃えた。従来は __setitem__ の残り値で不定だった）
one_io_test "d: Dict<int, int> = Dict(zero_int); x = (d[1] += 5); print(x); print(d[1]);" "" "5\n5\n"

# step 119: その場で作られる新鮮なキー（タプルリテラル等）は、キー
# 実体をヒープに作らずフィールド値のまま探査する（__probe_view__）。
# ヒット時は実体化ゼロ、ミス時は実体化して従来の __getitem__ /
# __probe_update__ に落ちる。キー式が変数など新鮮でない形、キー
# クラスが構造条件（__hash__ はフィールド読みと算術だけ、__eq__ は
# フィールド同士の等号の連言、__init__ は自明）を満たさない形では
# 従来経路のままになることを、生成 asm の呼び出し先で確認する
one_dict_keyproj_test() {
    if [ "$BACKEND" = "c" ]; then
        return
    fi
    printf '%s' "$1" > dochk.sp
    "$SPELL" -S -o dochk dochk.sp
    if grep -q '__probe_view__' dochk.s; then
        got=1
    else
        got=0
    fi
    if [ "$got" != "$2" ]; then
        echo "dict key projection test failed: probe_view=$got want=$2: $1"
        fail_count=$((fail_count+1))
    fi
    n=$((n+1))
    rm -f dochk.sp dochk.s
}

one_dict_keyproj_test "d: Dict<Pos2, int> = Dict(zero_int); print(d[{1, 2}]);" 1
one_dict_keyproj_test "d: Dict<Pos2, int> = Dict(zero_int); d[{1, 2}]++;" 1
one_dict_keyproj_test "d: Dict<Pos3, int> = Dict(zero_int); print(d[{1, 2, 3}]);" 1
one_dict_keyproj_test "d: Dict<Pos2, int> = Dict(zero_int); k = {1, 2}; print(d[k]);" 0
one_dict_keyproj_test "d: Dict<str, int> = Dict(zero_int); print(d[\"a\"]);" 0
one_dict_keyproj_test "class K { a: int; def __init__(self, a: int) { self.a = a; } def __hash__(self) -> int { return self.a * 3; } def __eq__(self, o: K) -> bool { return self.a == o.a; } } d: Dict<K, int> = Dict(zero_int); print(d[K(5)]);" 1
one_dict_keyproj_test "def h(v: int) -> int { return v; } class K { a: int; def __init__(self, a: int) { self.a = a; } def __hash__(self) -> int { return h(self.a); } def __eq__(self, o: K) -> bool { return self.a == o.a; } } d: Dict<K, int> = Dict(zero_int); print(d[K(5)]);" 0
# step 119: 射影経路でも意味論は従来と同一（集計・衝突・工場の
# 呼び出し回数（値用＋埋め草用）・keys() の順序と格納キー実体）
one_io_test "def main() { d: Dict<Pos2, int> = Dict(zero_int); i@30 { d[{i % 3, i % 2}]++; } print(d.len); print(d[{0, 0}]); print(d[{2, 1}]); s = 0; for k in d.keys() { s = s * 10 + k.x * 3 + k.y; } print(s); return 0; }" "" "6\n5\n5\n46137\n"
one_io_test "def main() { d: Dict<Pos2, int> = Dict(zero_int); d[{0, 33}] = 1; d[{1, 0}] = 2; d[{2, 0 - 33}] = 3; print(d.len); print(d[{0, 33}]); print(d[{1, 0}]); print(d[{2, 0 - 33}]); return 0; }" "" "3\n1\n2\n3\n"
one_io_test "calls = 0; def fac() -> int { calls++; return 7; } def main() { d: Dict<Pos2, int> = Dict(fac); print(d[{1, 1}]); print(d[{1, 1}]); print(calls); print(d[{2, 2}]); print(calls); return 0; }" "" "7\n7\n2\n7\n4\n"
one_io_test "def main() { d: Dict<Pos3, str> = Dict(zero_str); d[{1, 2, 3}] = \"ab\"; d[{1, 2, 3}] = d[{1, 2, 3}] + \"c\"; print(d[{1, 2, 3}]); print(d.len); return 0; }" "" "abc\n1\n"
one_io_test "def main() { d: Dict<Pos2, [int]> = Dict(zero_array); d[{1, 2}].append(10); d[{1, 2}].append(20); print(d[{1, 2}]); print(d.len); return 0; }" "" "10 20\n1\n"
one_io_test "class K { a: int; b: int; def __init__(self, a: int, b: int) { self.a = a; self.b = b; } def __hash__(self) -> int { h = 7; h = h * 31 - self.a; return h * 31 + self.b; } def __eq__(self, o: K) -> bool { return self.a == o.a && self.b == o.b; } } def main() { d: Dict<K, int> = Dict(zero_int); d[K(1, 2)]++; d[K(1, 2)]++; d[K(3, 4)] += 5; print(d[K(1, 2)]); print(d[K(3, 4)]); print(d.len); return 0; }" "" "2\n5\n2\n"

# step 217: 未到達の関数が参照しても、標準の初期化・領域や
# その初期化専用の解放ヘルパは出さない。利用者の初期化は残す。
if [ "$BACKEND" = "asm" ]; then
    one_reach_test 'g = 42; def unused() -> int { return __char_strs.len + __stdin_buf.len + __frac_max; } def main() { print(g); }' \
        '^spell_g_g:' 'spell_g___\(char_strs\|stdin_\|frac_\)\|__rt_spell_free_array'
    one_reach_test 'def main() { print(f"max={__frac_max}"); }' \
        '^spell_g___frac_max:' 'spell_g___\(char_strs\|stdin_\|frac_min\)\|__rt_spell_free_array'
fi
one_io_test 'def main() { print(f"{__frac_min}:{__frac_max - 1}"); }' "" "-9223372036854775808:9223372036854775806\n"
one_io_test 'n = __char_strs.len; def main() { print(n); for c in "ab" { print(c); } }' "" "0\na\nb\n"
one_io_test 'n = __stdin_buf.len; def main() { print(n); print(read_int()); }' "-42\n" "0\n-42\n"
one_io_test 'def main() { for c in "ab" { print(c); } }' "" "a\nb\n"

# (a) hello 相当では Dict のメソッドも read_file のヘルパも出ない
one_reach_test "def main() { print(42); return 0; }" "__rt_spell_print_int" "__rt_spell_int_to_str\|println"
one_reach_test "def main() { print(42, end=\"!\"); return 0; }" "__rt_spell_int_to_str" "__rt_spell_print_int"
one_reach_test "def main() { print(\"42\"); return 0; }" "__println" "__rt_spell_read_file_chars" "_uprintln"
# (b) read_file を使うと対応するヘルパが出る。Deque は使わないので出ない
one_reach_test "def main() { d = read_file(\"x\"); print(d.ok); return 0; }" "__rt_spell_read_file_chars" "Deque"
# (c) 呼ばれない自作関数は出ず、呼ばれるものは出る
one_reach_test "def alpha() -> int { return 1; } def omega() -> int { return 2; } def main() { return alpha(); }" "alpha" "omega"
# (d) 関数値を保持して後から呼ぶ・クロージャ・Dict のファクトリ関数名渡し
one_io_test "def main() { base = 40; f = (v: int) -> int => v + base; print(f(2)); return 0; }" "" "42\n"
one_io_test "def main() { d: Dict<str, int> = Dict(zero_int); d[\"a\"] = 40; d[\"b\"] = 2; s = 0; for k in d.keys() { s = s + d[k]; } print(s); return 0; }" "" "42\n"

one_driver_test "def main() { a = args(); print(a[1]); print(a[2]); return 0; }" "hello\nworld\n" "" 0 hello world
one_driver_test "def main() { ok = write_file(\"drv_data.txt\", \"roundtrip 59\\n\"); d = read_file(\"drv_data.txt\"); print(ok); print(d.ok); print(d.text); return 0; }" "true\ntrue\nroundtrip 59\n\n" "" 0
one_driver_test "def main() { d = read_file(\"drv_missing.txt\"); print(d.ok); print(d.text.len); return 0; }" "false\n0\n" "" 0
one_driver_test "def main() { print(\"out\"); eprint(\"err\"); eprint(42); return 0; }" "out\n" "err\n42\n" 0
one_driver_test "def main() { print(\"before\"); exit(3); print(\"after\"); return 0; }" "before\n" "" 3
# step 138: exit の引数省略は exit(0)。糖衣 `!!` は exit() と等価で、
# 文の終わり（`;`・改行・`}`）が直後に続く場合だけが対象。出力は
# リダイレクト（パイプ相当）でもフラッシュされて届くこと
one_driver_test "def main() { print(\"before\"); exit(); print(\"after\"); return 0; }" "before\n" "" 0
one_driver_test "def main() { print(\"before\"); !!; print(\"after\"); return 0; }" "before\n" "" 0
one_driver_test "def main() { print(\"before\"); if (true) { !! } print(\"after\"); return 0; }" "before\n" "" 0
one_driver_test "print(1); exit(); print(2);" "1\n" "" 0
one_driver_test "print(1); !!; print(2);" "1\n" "" 0
one_driver_test "def deep() { exit(5); } def main() { print(7); i = 0; while (i < 10) { if (i == 3) { deep(); } i = i + 1; } print(9); return 0; }" "7\n" "" 5
one_driver_test "def main() {
    print(1);
    ? true: !!
    print(2);
    return 0;
}" "1\n" "" 0
one_driver_test "def main() {
    print(1);
    !!
    print(2);
    return 0;
}" "1\n" "" 0
# step 104 修正: __spell_prelude_init は冪等。利用者コードから
# 明示的に呼び直しても、構築済みの1文字キャッシュ（256枠）が
# リセットされず、chr / s[i] がそのまま動き続ける
one_io_test "def main() { c = chr(65); __spell_prelude_init(); print(__char_strs.len); print(c); print(\"hello\"[1]); return 0; }" "" "256\nA\ne\n"
# step 65: append の基本（連結と同じ見た目で、長さが伸びる）
one_io_test "def main() { a = [1, 2, 3]; a.append(4); a.append(5); print(a); print(a.len); return 0; }" "" "1 2 3 4 5\n5\n"
# step 65: ランタイムヘルパが作る配列（read_file の文字コード列）にも
# cap が書かれていて、append で伸ばせること。100回伸ばして中身を確かめる
one_driver_test "def main() { ok = write_file(\"drv_data.txt\", \"ab\"); d = read_file(\"drv_data.txt\"); t = d.text; i = 0; while (i < 100) { t = t + \"c\"; i = i + 1; } print(t.len); print(t[0]); print(t[101]); return 0; }" "102\na\nc\n" "" 0
# step 65: 読み取り失敗時に返る空配列（ヘルパの失敗経路）への append
one_driver_test "def main() { d = read_file(\"drv_missing.txt\"); t = d.text + chr(65); print(t); print(t.len); return 0; }" "A\n1\n" "" 0
# step 88: 入口（main）が無いプログラムでもリンクできること。空の
# main が合成され、終了コード 0 で終わる
one_driver_test "" "" "" 0
one_driver_test "def foo() { return 1; }" "" "" 0
# step 88: メソッド名 main は入口と混同されないこと（トップレベル文の
# 合成関数は main になる）
one_driver_test "class C { def main(self) -> int { return 5; } } print(42);" "42\n" "" 0
# step 91: オーバーロードされた関数は署名つきラベルになり、呼ばれた
# 側だけが出力される
one_reach_test "def f(x: int) -> int { return 1; } def f(x: str) -> int { return 2; } def main() { return f(1); }" 'spell_f_f$1$int:' 'spell_f_f$1$str:' 'spell_f_f_s1_sint' 'spell_f_f_s1_sstr'
# step 91: ユーザーが定義した getchar は外部シンボルではないので、
# 32 ビットへの切り詰め（movsxd）を受けない
one_io_test "def getchar() -> int { return 5000000000; } def main() { print(getchar()); return 0; }" "" "5000000000\n"
# step 66: 矢印で書く BFS と、メソッド形との等価性
one_io_test "def main() {
    rows = [\"S..#\", \"##..\", \"...#\", \"..G.\"];
    dist = [0 - 1; 16];
    q: Deque<int> = Deque(zero_int);
    dist[0] = 0;
    q <- 0;
    dr = [0 - 1, 1, 0, 0];
    dc = [0, 0, 0 - 1, 1];
    while (q.len > 0) {
        cur <- q;
        r = cur / 4;
        c = cur % 4;
        k = 0;
        while (k < 4) {
            nr = r + dr[k];
            nc = c + dc[k];
            if (0 <= nr && nr < 4 && 0 <= nc && nc < 4) {
                if (rows[nr][nc] != \"#\" && dist[nr * 4 + nc] == 0 - 1) {
                    dist[nr * 4 + nc] = dist[cur] + 1;
                    q <- nr * 4 + nc;
                }
            }
            k = k + 1;
        }
    }
    print(dist[14]);
    return 0;
}" "" "5\n"
one_io_test "def main() {
    a: Deque<int> = Deque(zero_int);
    b: Deque<int> = Deque(zero_int);
    i = 0;
    while (i < 10) { a <- i; b.push_back(i); i = i + 1; }
    100 -> a; b.push_front(100);
    a -> u; t = b.pop_back();
    s = 0;
    while (a.len > 0) { x <- a; y = b.pop_front(); s = s + x - y; }
    print(s);
    print(u + t);
    print(a.len + b.len);
    return 0;
}" "" "0\n18\n0\n"
# step 67: `:` ＋インデント形式（suite）。def / if-elif-else / while /
# for / for...else を colon 形式で書いたプログラム
one_io_test "def fib(n: int) -> int:
    if (n < 2):
        return n
    return fib(n - 1) + fib(n - 2)

def main():
    print(fib(10))
    x = 0
    while (x < 3):
        print(x)
        x = x + 1
    for i in 3:
        print(i * 10)
    else:
        print(999)
    if (fib(5) == 5):
        print(1)
    elif (fib(5) == 6):
        print(2)
    else:
        print(3)
    return 0
" "" "55\n0\n1\n2\n0\n10\n20\n999\n1\n"
# step 67: class の colon 形式（フィールド＋メソッド、ジェネリクス）
one_io_test "class Pt:
    x: int
    y: int
    def __init__(self, x: int, y: int):
        self.x = x
        self.y = y
    def sum(self) -> int:
        return self.x + self.y

class Box<T>:
    v: T
    def __init__(self, v: T):
        self.v = v
    def get(self) -> T:
        return self.v

def main():
    p = Pt(3, 4)
    print(p.sum())
    b: Box<int> = Box(42)
    print(b.get())
    return 0
" "" "7\n42\n"
# step 67: 1行形 suite（def と if、class も）
one_io_test "def one(): return 7

class P: v: int; def get(self) -> int { return self.v; }

def main():
    print(one())
    if (one() == 7): print(100)
    if (one() == 9): print(200)
    else: print(300)
    p = P()
    print(p.get())
    return 0
" "" "7\n100\n300\n0\n"
# step 67: 混在（colon の中に {}、{} の中に colon、3段）
one_io_test "def main() {
    a = 0
    if (a == 0):
        b = 0
        while (b < 3) {
            if (b == 1):
                a = a + 10
            else {
                a = a + 1
            }
            b = b + 1
        }
        a = a + 100
    print(a)
    return 0
}" "" "112\n"
# step 67: @ 系の colon 形式（i@n:、@:、@n:）
one_io_test "def main():
    s = 0
    i@4:
        s = s + i
    print(s)
    c = 0
    @:
        c = c + 1
        if (c >= 3): !;
    print(c)
    t = 0
    @3:
        t = t + 2
    print(t)
    return 0
" "" "6\n3\n6\n"
# step 67: コメント行・空行を挟んだ suite と、式の継続行
one_io_test "def main():
    x = 0
    if (x == 0):

        # コメントだけの行
        x = 5

    print(x)
    y = 1 +
        2
    print(y)
    return 0
" "" "5\n3\n"
# step 67: 同一プログラムの {} 形と : 形で出力が一致すること（2本）
one_io_test "def main() { s = 0; for i in 5 { if (i == 2) { s = s + 10; } else { s = s + i; } } print(s); return 0; }" "" "18\n"
one_io_test "def main():
    s = 0
    for i in 5:
        if (i == 2):
            s = s + 10
        else:
            s = s + i
    print(s)
    return 0
" "" "18\n"
one_io_test "class Acc { n: int; def __init__(self) { self.n = 0; } def add(self, v: int) { self.n = self.n + v; } } def main() { a = Acc(); a.add(5); a.add(37); print(a.n); return 0; }" "" "42\n"
one_io_test "class Acc:
    n: int
    def __init__(self):
        self.n = 0
    def add(self, v: int):
        self.n = self.n + v

def main():
    a = Acc()
    a.add(5)
    a.add(37)
    print(a.n)
    return 0
" "" "42\n"
# step 67: トップレベルの colon 文と、注釈つき反復対象（colon 形でも
# 注釈として読める。suite の最初の文が代入でも誤認しない）
one_io_test "n = in
s = 0
for i in n:
    s = s + i
print(s)
for i in x: [int] = [7, 8]:
    print(i)
for i in [1]:
    z = 50
    print(z)
" "3\n" "3\n7\n8\n50\n"
# step 67: for...else の colon 形式（break したら else は動かない）
one_io_test "def main():
    s = 0
    for i in 5:
        if (i == 2):
            !;
        s = s + i
    else:
        s = 999
    print(s)
    return 0
" "" "1\n"
# step 70: 真理値リテラル。4綴りの print、yn、括弧なし条件
one_io_test "def main() { print(true); print(false); print(T); print(F); yn F; yn T; return 0; }" "" "true\nfalse\ntrue\nfalse\nNo\nYes\n"
one_io_test "def main():
    if true: print(1)
    if F: print(2)
    else: print(3)
    while F { print(4); }
    print(5)
    return 0
" "" "1\n3\n5\n"
# step 70: 配列の要素・Dict の値としての真理値リテラル
one_io_test "def main() { a = [true, F, T]; print(a[0]); print(a[1]); print(a.len); d: Dict<str, bool> = Dict(zero_bool); d[\"x\"] = true; print(d[\"x\"]); print(d[\"y\"]); return 0; }" "" "true\nfalse\n3\ntrue\nfalse\n"
# step 72: >>> は文字列トークンの入力（対象 = in_str と同じ）
one_io_test "def main() { >>> s; print(s); print(s.len); print(s[1]); return 0; }" "hello\n" "hello\n5\ne\n"
one_io_test "def main() { >>> s, t; print(s); print(t); return 0; }" "foo bar\n" "foo\nbar\n"
one_io_test "class P { s: str; def __init__(self) { self.s = \"\"; } } def main() { s2 = \"x\"; >>> s2; print(s2); p = P(); >>> p.s; print(p.s); arr = [\"\", \"\"]; >>> arr[1]; print(arr[1]); return 0; }" "baz qux zzz\n" "baz\nqux\nzzz\n"
one_io_test "def main() { >> n; >>> s; print(n); print(s); return 0; }" "42 abc\n" "42\nabc\n"
# step 72: 3重にネストしたジェネリクス注釈（>>> が閉じ括弧3つとして読める）
one_io_test "class Box<T> { v: T; def __init__(self, v: T) { self.v = v; } } def unwrap(b: Box<Box<Box<int>>>) -> int { return b.v.v.v; } def main() { b: Box<Box<Box<int>>> = Box(Box(Box(42))); print(unwrap(b)); return 0; }" "" "42\n"
one_io_test "def empty_inner() -> Deque<int> { v: Deque<int> = Deque(zero_int); return v; }
def empty_mid() -> Deque<Deque<int>> { m: Deque<Deque<int>> = Deque(empty_inner); return m; }
def main():
    for k in d: Dict<str, Deque<Deque<int>>> = Dict(empty_mid):
        print(k)
    print(999)
    return 0
" "" "999\n"
# step 72: 個数形 >> a[n]（未束縛の基底名は個数形、束縛済みは添字形）
one_io_test "def main() { >> n, a[n]; print(a.len); print(a); return 0; }" "3 10 20 30\n" "3\n10 20 30\n"
one_io_test "def main() { >> n; >>> s[n]; print(s); return 0; }" "3 apple banana cherry\n" "apple banana cherry\n"
one_io_test "def main() { a = [0] * 5; >> a[2]; print(a); return 0; }" "7\n" "0 0 7 0 0\n"
one_io_test "def main() { >> n, a[n]; print(a.len); return 0; }" "0\n" "0\n"
one_io_test "def main() { >> n, m, a[n], b[m]; print(a); print(b); return 0; }" "2 1 2 3 4 5 6\n" "2 3\n4\n"
# step 75: 個数形の n 次元化（未束縛の基底名なら角括弧の並びは全て個数）
one_io_test "def main():
    >> h, w, a[h][w]
    print(a.len)
    print(a[0])
    print(a[1])
    print(a[1][2])
    return 0
" "2 3\n1 2 3 4 5 6\n" "2\n1 2 3\n4 5 6\n6\n"
one_io_test "def main():
    >> n, a[n][n]
    print(a[0][0])
    print(a[2][2])
    print(a[0])
    print(a[2])
    return 0
" "3\n1 2 3 4 5 6 7 8 9\n" "1\n9\n1 2 3\n7 8 9\n"
one_io_test "def main():
    >> a[2][3][4]
    print(a.len)
    print(a[0].len)
    print(a[0][0].len)
    s = 0
    for x in a:
        for y in x:
            for z in y:
                s = s + z
    print(s)
    print(a[1][2][3])
    return 0
" "1 2 3 4 5 6 7 8 9 10 11 12 13 14 15 16 17 18 19 20 21 22 23 24\n" "2\n3\n4\n300\n24\n"
# step 75: 小配列は枠ごとに作られる（行同士で共有しない）
one_io_test "def main():
    >> a[2][2]
    a[0][0] = 99
    print(a[0])
    print(a[1])
    return 0
" "1 2 3 4\n" "99 2\n3 4\n"
# step 75: >>> の二次元（文字列）
one_io_test "def main():
    >> h, w
    >>> s[h][w]
    print(s[0])
    print(s[1][1])
    return 0
" "2 2\naa bb cc dd\n" "aa bb\ndd\n"
# step 75: 束縛済みの二次元配列への >> a[1][2] は従来どおり1要素読み
one_io_test "def main() { a = [[0, 0, 0], [0, 0, 0]]; >> a[1][2]; print(a[1][2]); print(a[0]); print(a[1]); return 0; }" "7\n" "7\n0 0 0\n0 0 7\n"
# step 75: 次元 0（何も読まず、空の方向ができるだけ）
one_io_test "def main():
    >> a[0][3]
    print(a.len)
    >> b[3][0]
    print(b.len)
    print(b[0].len)
    print(b[2].len)
    return 0
" "" "0\n3\n0\n0\n"
# step 75: 個数式はそれぞれ1回だけ評価される（副作用つき関数で数える）
one_io_test "def nxt() -> int { print(777); return 2; }
def main() {
    >> a[nxt()][nxt()];
    print(a.len);
    print(a[1][1]);
    return 0;
}
" "1 2 3 4\n" "777\n777\n2\n4\n"
# step 75: 個数式は左から順に評価される（返す個数が違う関数で順序を区別する）
one_io_test "def f() -> int { print(111); return 2; }
def g() -> int { print(222); return 3; }
def main() {
    >> a[f()][g()];
    print(a.len);
    print(a[0].len);
    print(a[1][2]);
    return 0;
}
" "1 2 3 4 5 6\n" "111\n222\n2\n3\n6\n"
# step 75: 角括弧の継続は同じ行だけ（次の行の `[` を個数として飲み込まない）
one_io_test "def main() {
    >> a[2]
    [5]
    print(a.len);
    print(a);
    return 0;
}
" "10 20\n" "2\n10 20\n"
# step 72: 対象は空白区切りでも並べられる（カンマとの混在も可）
one_io_test "def main() { >> x y; print(x + y); return 0; }" "1 2\n" "3\n"
one_io_test "def main() { >>> s t; print(s); print(t); return 0; }" "foo bar\n" "foo\nbar\n"
one_io_test "def main() { >> x, y z; print(x + y + z); return 0; }" "1 2 3\n" "6\n"
one_io_test "def main() { >> n a[n]; print(a); return 0; }" "3 7 8 9\n" "7 8 9\n"
# step 72: 空白区切りの継続は同じ行だけ（次の行の文を飲み込まない）
one_io_test "def main() {
    >> x
    y = 3;
    print(x + y);
    return 0;
}" "10\n" "13\n"
# step 73: 文頭 `?` の if 糖衣（elif / else の連鎖、入力との組み合わせ）
one_io_test "def main():
    x = in
    ? x > 10:
        print(1)
    elif x > 5:
        print(2)
    else:
        print(3)
    ? x == 7 { print(4); }
    return 0
" "7\n" "2\n4\n"
# step 76: 引数なし構築。要素型の既定は int で、push / pop / len /
# 反復まで通常の Deque<int> として動く
one_io_test "def main() {
    q = Deque();
    q.push_back(10);
    q.push_back(20);
    q.push_front(5);
    print(q.len);
    print(q.pop_front());
    print(q.pop_back());
    s = 0;
    for x in q { s = s + x; }
    print(s);
    return 0;
}" "" "3\n5\n20\n10\n"
# step 76: Deque() の引数なし構築。容量の倍増（補ったファクトリが呼ばれる
# 経路）でも中身が保たれる
one_io_test "def main() {
    v = Deque();
    i = 0;
    while (i < 20) { v.push_back(i * 2); i = i + 1; }
    print(v.len);
    print(v[19]);
    x = v.pop_front();
    v.push_front(99);
    print(v[0]);
    print(v[1]);
    return 0;
}" "" "20\n38\n99\n2\n"
# step 201 / 240: 公開操作で円環をまたぎ、添字・スナップショット・倍増を確認する。
one_io_test "def main() {
    q = Deque();
    q.push_front(40);
    q.push_back(10);
    print(q[-8], q[-7], q.back());
    q.push_back(50);
    print(q.to_array(), q.pop_back());
    for i in 7 { q.push_back(60 + 10 * i); }
    print(q.len, q.to_array());
    return 0;
}" "" "40 10 10\n40 10 50 50\n9 40 10 60 70 80 90 100 110 120\n"
# 非 2 冪と長さ 1 でも、配列長を除数にした剰余の汎用経路が動く。
one_io_test "def mod_len(x: int, a: [int]) -> int { return x % a.len; }
def main() {
    print(mod_len(-4, [0; 3]), mod_len(-100, [0; 1]));
}" "" "2 0\n"
# step 201: 配列長を除数にしても、左右はこの順に一度だけ評価する。
one_io_test "def dividend() -> int { print(1); return -5; }
def divisor() -> [int] { print(2); return [0; 4]; }
def main() {
    print(dividend() % divisor().len);
    return 0;
}" "" "1\n2\n3\n"
# step 76: 構築時の型引数（Deque<str> / Deque<bool>）
one_io_test "def main() {
    q = Deque<str>();
    q.push_back(\"aa\");
    q.push_front(\"bb\");
    print(q.pop_front());
    print(q.pop_back());
    print(q.len);
    b = Deque<bool>();
    b.push_back(true);
    b.push_back(F);
    print(b.pop_front());
    print(b.pop_back());
    return 0;
}" "" "bb\naa\n0\ntrue\nfalse\n"
# step 76: 期待型が効く引数なし構築（関数の引数位置と注釈）
one_io_test "def take(q: Deque<str>) -> int {
    q.push_back(\"in\");
    return q.len;
}
def main() {
    print(take(Deque()));
    r: Deque<str> = Deque();
    r.push_back(\"zz\");
    print(r.pop_front());
    v: Deque<str> = Deque();
    v.push_back(\"s1\");
    v.push_back(\"s2\");
    print(v[1]);
    return 0;
}" "" "1\nzz\ns2\n"
# step 76: ユーザー定義ジェネリッククラスでの型引数明示（注釈なし構築）。
# 入れ子の Deque<Deque<int>> も、ファクトリを渡せば従来どおり構築できる
one_io_test "class Pair<A, B> {
    a: A;
    b: B;
    def __init__(self, a: A, b: B) { self.a = a; self.b = b; }
}
class Cell<T> {
    v: T;
    def __init__(self, v: T) { self.v = v; }
    def get(self) -> T { return self.v; }
}
def main() {
    p = Pair<int, str>(42, \"xy\");
    print(p.a);
    print(p.b);
    c = Cell<bool>(F);
    print(c.get());
    w = Deque<Deque<int>>(() -> Deque<int> => Deque(zero_int));
    print(w.len);
    n = Deque<int>();
    n.push_back(7);
    print(n[0]);
    return 0;
}" "" "42\nxy\nfalse\n0\n7\n"
# step 192: 型引数や注釈から配列・タプル・クラスのファクトリを合成する
one_io_test "class Cell {
    v: int;
    def __init__(self, v: int) { self.v = v; }
}
def main() {
    q = Deque<[int]>();
    q.push_back([42]);
    print(q.pop_front());
    print(q.factory().len);
    cells = Deque<Cell>();
    cells.push_back(Cell(7));
    print(cells.pop_back().v);
    print(cells.factory().v);
    pairs: Deque<(int, str)> = Deque();
    pairs.push_back((1, \"a\"));
    print(pairs.pop_front());
    print(pairs.factory());
    return 0;
}" "" "42\n0\n7\n0\n(1, a)\n(0, )\n"
# step 192: 明示ファクトリの呼び出しと戻り値を維持する
one_io_test "calls = 0;
def custom_zero() -> int { calls = calls + 1; return 41; }
def main() {
    q = Deque<int>(custom_zero);
    print(calls);
    q.push_back(5);
    print(calls);
    print(q.pop_front());
    print(q.factory());
    print(calls);
    return 0;
}" "" "0\n1\n5\n41\n2\n"
# step 76: Dict<str, int>(zero_int) を注釈なしで構築できる（型引数の
# 明示は一般機能）。無いキーの読み取りでは初期値が入る（意味論は不変）
one_io_test "def main() {
    d = Dict<str, int>(zero_int);
    d[\"a\"] = 5;
    print(d[\"a\"]);
    print(d[\"missing\"]);
    print(d.len);
    return 0;
}" "" "5\n0\n2\n"
# step 76: ファクトリ形でも、注釈が無ければ要素型の既定 int が効く
one_io_test "def main() {
    q = Deque(zero_int);
    q.push_back(3);
    q.push_back(4);
    print(q.pop_front() + q.pop_front());
    return 0;
}" "" "7\n"
# step 77: Pos リテラルの表示（__str__ は空白区切り）と演算
one_io_test "def main() {
    print({1, 2} + {2, 3});
    print({1, 2, 3} * 2);
    print({5, 5} - {1, 2});
    return 0;
}" "" "3 5\n2 4 6\n4 3\n"
# step 77: a[p] の添字は一度だけ評価される（副作用の回数で固定する）
one_io_test "calls = 0;
def mk() -> Pos2 { calls = calls + 1; return {1, 0}; }
def main() {
    a = [[1, 2], [3, 4]];
    print(a[mk()]);
    print(calls);
    a[mk()] = 99;
    print(calls);
    print(a[1][0]);
    return 0;
}
" "" "3\n1\n2\n99\n"
# step 77: 型を引数に渡す構築（int / str / Pos2）
one_io_test "def main() {
    q = Deque(int);
    q <- 10;
    q <- 20;
    print(q.pop_front());
    s = Deque(str);
    s <- \"hi\";
    print(s.pop_back());
    v = Deque(int);
    v.push_back(7);
    print(v[0]);
    pq = Deque(Pos2);
    pq <- {1, 2};
    pq <- {3, 4};
    print(pq.pop_front());
    print(pq.pop_back());
    z: Deque<Pos2> = Deque();
    z <- {8, 9};
    print(z.pop_front());
    return 0;
}" "" "10\nhi\n7\n1 2\n3 4\n8 9\n"
# step 77: Deque([int]) の要素配列は互いに独立（片方への append が
# 他方へ漏れない）
one_io_test "def main() {
    q = Deque([int]);
    q <- [0, 0];
    q <- [1, 1];
    row = q.pop_front();
    row.append(5);
    print(row);
    print(q.pop_front());
    return 0;
}" "" "0 0 5\n1 1\n"
# step 77: ゼロ化できるユーザークラスへの型渡し（__init__ の引数を
# ゼロで埋めた構築がファクトリになる）
one_io_test "class Cell {
    v: int;
    def __init__(self, v: int) { self.v = v; }
}
def main() {
    q = Deque(Cell);
    q <- Cell(5);
    c = q.pop_front();
    print(c.v);
    n = Deque([[int]]);
    n <- [[1, 2]];
    print(n.pop_front());
    return 0;
}" "" "5\n1 2\n"
# step 77: BFS の実例。グリッドを >> / >>> で読み、dirs の Pos リテラル
# 配列と p + d の加算で隣接セルを列挙し、Deque(Pos2) と
# Dict<Pos2, int> で最短路を出す（利用者の想定イディオムを固定する）
one_io_test "def main() {
    >> h, w
    >>> s[h]
    dirs = [{1, 0}, {0, 1}, {-1, 0}, {0, -1}]
    dist: Dict<Pos2, int> = Dict(zero_int)
    q = Deque(Pos2)
    start = {0, 0}
    goal = {w - 1, h - 1}
    dist[start] = 0
    q <- start
    while q.len > 0:
        p = q.pop_front()
        for d in dirs:
            np = p + d
            if np.x < 0 || np.x >= w || np.y < 0 || np.y >= h: continue
            if s[np.y][np.x] == \"#\": continue
            if dist.has(np): continue
            dist[np] = dist[p] + 1
            q <- np
    print(dist[goal])
    return 0;
}
" "5 5\n.....\n.###.\n.#...\n.###.\n.....\n" "8\n"
# step 78: レジスタ名のグローバル変数を関数内から読み書きする
one_io_test "si = 0
xmm0 = 40
def bump() { si = si + 1; }
def main() {
    bump();
    bump();
    print(si);
    print(xmm0 + 2);
    return 0;
}" "" "2\n42\n"
# step 78: トップレベルの @ ループ変数がレジスタ名（si）でも壊れない
# （利用者が ABC088 D で踏んだ実例の形）
one_io_test "s = [\"ab\", \"cd\"]
si@s:
    print(si)" "" "ab\ncd\n"
# step 78: 条件の直後の `?` はエラーになるが、コロン形・波括弧形の
# 正当な入れ子の `?` は動き続ける
one_io_test "def main() {
    a = [10, 20]
    if a[0] == 10:
        ? a[1] == 20:
            print(1)
        |:
            print(2)
    if a[0] == 10 { ? a[1] == 99 { print(3) } | { print(4) } }
    return 0
}" "" "1\n4\n"
# step 79: while の条件に Deque を直接書く BFS 風ループ（空で止まる）
one_io_test "def main() { q = Deque(); q.push_back(0); seen = [0; 8]; seen[0] = 1; order = \"\"; while q { v = q.pop_front(); order = order + v.__str__(); if (v + 1 < 6 && seen[v + 1] == 0) { seen[v + 1] = 1; q.push_back(v + 1); } if (v + 2 < 6 && seen[v + 2] == 0) { seen[v + 2] = 1; q.push_back(v + 2); } } print(order); return 0; }" "" "012345\n"
# step 80: `@? q:` でも同じ BFS 風ループが書ける（コロン形・矢印ポップ）
one_io_test "
q = Deque()
q.push_back(0)
seen = [0; 8]
seen[0] = 1
order = \"\"
@? q:
    v <- q
    order = order + v.__str__()
    if (v + 1 < 6 && seen[v + 1] == 0) { seen[v + 1] = 1; q.push_back(v + 1); }
    if (v + 2 < 6 && seen[v + 2] == 0) { seen[v + 2] = 1; q.push_back(v + 2); }
print(order)
" "" "012345\n"
# step 79: Deque / str / Dict / 配列の __bool__（空かどうか）
one_io_test "def main() { v = Deque(); if (v) { print(1); } else { print(0); } v.push_back(1); if (v) { print(1); } else { print(0); } s = \"\"; if (s) { print(1); } else { print(0); } s = \"x\"; if (s) { print(1); } else { print(0); } d: Dict<str, int> = Dict(zero_int); if (d) { print(1); } else { print(0); } d[\"a\"] = 1; if (d) { print(1); } else { print(0); } a = [0; 0]; if (a) { print(1); } else { print(0); } a = [7]; if (a) { print(1); } else { print(0); } return 0; }" "" "0\n1\n0\n1\n0\n1\n0\n1\n"
# step 79: && の短絡と ! でも __bool__ が効く（空の間は pop_front を呼ばない）
one_io_test "def main() { q = Deque(); x = 0; if (q && q.pop_front()) { x = 1; } print(x); q.push_back(5); if (q && q.pop_front() == 5) { x = 2; } print(x); if (!q) { print(9); } return 0; }" "" "0\n2\n9\n"
# step 81: 利用者のグリッド BFS の形。隣接マスの判定を安全添え字
# （dist?[np] == -1 の値比較と、s?[np] の単独 bool 形）だけで行い、
# 盤外の隣接は範囲チェックが弾く。最短路は 8。壁つきグリッドでの
# s?[np] == "." の値比較つきの形は、s[i] が1文字 str を返すように
# なる後続 step で追加する
one_io_test "
def main() {
    >> h, w
    >>> s[h]
    row0 = [-1] * w
    dist = [row0]
    i = 1
    while i < h:
        dist.append([-1] * w)
        i += 1
    q = Deque(Pos2)
    start = {0, 0}
    goal = {w - 1, h - 1}
    dist[start] = 0
    q <- start
    dirs = [{1, 0}, {0, 1}, {-1, 0}, {0, -1}]
    while q:
        p <- q
        for d in dirs:
            np = p + d
            if dist?[np] == -1 && s?[np]:
                dist[np] = dist[p] + 1
                q <- np
    print(dist[goal])
    return 0
}
" "5 5
.....
.....
.....
.....
.....
" "8\n"
# step 81: 単独形（bool）と多段の比較、!= で範囲外が偽になること
one_io_test "def main() { a = [[1, 2], [3, 4]]; print(a?[0][1]); print(a?[2][0]); print(a?[1][1] == 4); print(a?[1][2] == 4); print(a?[0][0] != 9); print(a?[9][0] != 9); return 0; }" "" "true\nfalse\ntrue\nfalse\ntrue\nfalse\n"
# step 81: [str] への Pos 安全添え字と、str 対象の安全添え字。
# str の要素の値そのもの（int か str か）は固定せず、範囲チェックの
# bool 形と、範囲外で比較が false になる形だけで確認する
one_io_test "def main() { g = [\"ab\", \"cd\"]; print(g?[{0, 0}]); print(g?[{1, 1}]); print(g?[{1, 2}]); print(g?[{2, 0}]); s = \"xyz\"; print(s?[2]); print(s?[-1]); print(s?[1] == s[1]); print(s?[3] == s[0]); return 0; }" "" "true\ntrue\nfalse\nfalse\ntrue\nfalse\ntrue\nfalse\n"
# step 82: 利用者の書き方そのままの BFS（step 81/84 の持ち越し）。
# dist は [[-1; w]; h] で作り、隣接マスの判定は s?[np] == '.' の
# 値比較つき安全添え字で行う。ゴールは添え字糖衣の成分順
# （a[p] = a[p[0]][p[1]]、第0成分が行）で (h - 1, w - 1)
one_io_test "
def main() {
    >> h, w
    >>> s[h]
    dist = [[-1; w]; h]
    start = {0, 0}
    goal = {h - 1, w - 1}
    dist[start] = 0
    q = Deque(Pos2)
    q <- start
    @? q:
        p <- q
        d@[{1, 0}, {0, 1}, {-1, 0}, {0, -1}]:
            np = p + d
            ? dist?[np] == -1 && s?[np] == '.':
                dist[np] = dist[p] + 1
                q <- np
    print(dist[goal])
    return 0
}
" "3 4\n....\n.##.\n....\n" "5\n"
# step 82: while + for の入れ子の中での比較形の安全添え字の数え上げ。
# 開始セルはいずれも盤内（(0, 3) は0行3列）で、有効な隣接は各2つ
one_io_test "
s = [\"....\", \".##.\", \"....\"]
dist = [[-1; 4]; 3]
starts = [{0, 0}, {0, 3}]
n = 0
si = 0
while si < 2:
    p = starts[si]
    si = si + 1
    d@[{1, 0}, {0, 1}, {-1, 0}, {0, -1}]:
        np = p + d
        ? dist?[np] == -1 && s?[np] == '.':
            n = n + 1
print(n)
" "" "4\n"
# step 85: スライスと文字列メソッド第1弾の出力
one_io_test "def main() { s = \"hello world\"; print(s[0:5]); print(s[6:]); print(s[-5:]); print(s[3:2].len); a = [10, 20, 30, 40]; print(a[1:3]); print(a[-2:]); print(s.find(\"o\")); print(s.find(\"zz\")); print(\"a,b,,c\".split(\",\")); print(\"-\".join([\"a\", \"b\", \"c\"])); print(\"  -42abc\".to_int()); print(\"x\".starts_with(\"\")); print(\"x\".ends_with(\"y\")); return 0; }" "" "hello\nworld\nworld\n0\n20 30\n30 40\n4\n-1\na b  c\na-b-c\n-42\ntrue\nfalse\n"
# step 220: 正規化、評価順、コピーの独立性、直接呼び出しを確認する。
slice_case='order = 0;
def source() -> [int] { order = order * 10 + 1; return [11, 22, 33]; }
def lo() -> int { order = order * 10 + 2; return -2; }
def hi() -> int { order = order * 10 + 3; return 100; }
def main() {
    part = source()[lo():hi()];
    print(order, part[0], part[1]);
    a = [11, 22, 33];
    b = a[:];
    b[0] = 7;
    a[1] = 8;
    b.append(44);
    print(a.len, a[0], b.len, b[1], b[3]);
    e: [int] = [];
    x = e[:];
    y = a[3:1];
    print(x.len, y.len, a[100:].len);
    x.append(9);
    y.append(10);
    print(e.len, x[0], y[0]);
    direct = a.__slice__(-1, 1);
    print(direct[0], direct[1]);
    nested = [[4], [5]];
    ns = nested[:1];
    ns[0][0] = 6;
    print(nested[0][0], ns[0][0]);
}'
one_io_test "$slice_case" "" "123 22 33\n3 11 4 22 44\n0 0 0\n0 9 10\n33 11\n4 6\n"
one_nasm_test "$slice_case" memcpy
one_runtime_error_test 'def main() { a = [1, 2]; print(a.__slice__(1, 3)); }' "添え字が範囲外"
# step 215: 区切り長は実行時に決まり、各要素の内容と空要素の位置も照合する。
split_case='def check(s: str, sep: str, want: [str]) -> bool {
    got = s.split(sep);
    if (got.len != want.len) { return false; }
    for i in got.len { if (got[i] != want[i]) { return false; } }
    return true;
}
def main() {
    print(check(",a,,b,", ",", ["", "a", "", "b", ""]));
    print(check(",", ",", ["", ""]));
    print(check("", ",", [""]));
    print(check("abc", ",", ["abc"]));
    print(check("abc", "", ["abc"]));
    print(check("", "", [""]));
    print(check("aaaaa", "aa", ["", "", "a"]));
    print(check("a::b::", "::", ["a", "b", ""]));
    print(check("a", "::", ["a"]));
    print(check("甲界乙界", "界", ["甲", "乙", ""]));
    nul = str([0]);
    high = str([255]);
    print(check(nul + "a" + nul, nul, ["", "a", ""]));
    print(check(high + "a" + high, high, ["", "a", ""]));
}'
one_io_test "$split_case" "" "true\ntrue\ntrue\ntrue\ntrue\ntrue\ntrue\ntrue\ntrue\ntrue\ntrue\ntrue\n"
one_nasm_test "$split_case"
# step 87: 32ビットに収まらない整数リテラルの値そのもの
one_io_test "def main() { print(2147483648); print(9223372036854775807); print(-2147483649); return 0; }" "" "2147483648\n9223372036854775807\n-2147483649\n"
# step 87: read_int が先行空白（連続・先頭）を読み飛ばす
one_io_test "def main() { a = read_ints(2); print(a[0]); print(a[1]); return 0; }" "12  34\n" "12\n34\n"
one_io_test "def main() { print(in); print(in); return 0; }" " 12 34\n" "12\n34\n"

# step 126: 漏れの回帰ガード。仮想メモリ上限の下で実行し、漏れる
# 形（上限を超えて落ちる）が直っていることを見る。出力も照合する。
# $1=プログラム $2=期待する標準出力 $3=上限 (KB)
one_leak_test() {
    printf '%s' "$1" > leakchk.sp
    compile_spell leakchk leakchk.sp
    out=$( (ulimit -v "$3"; ./leakchk) 2>/dev/null )
    rc=$?
    if [ $rc -ne 0 ] || [ "$out" != "$2" ]; then
        echo "leak test failed: rc=$rc out=$out: $1"
        fail_count=$((fail_count+1))
    fi
    n=$((n+1))
    rm -f leakchk.sp leakchk leakchk.$SRCEXT
}

if [ "$BACKEND" = "asm" ]; then
    one_leak_test 'def exchange_arrays(rw a: [int], rw b: [int]) { a<->b; }
    def main() {
        a = [1; 50000]; b = [2; 50000]; rows = [[3; 50000], [4; 50000]];
        i@300: { a<->b; exchange_arrays(a, b); rows[0]<->rows[1]; rows[0]<->rows[-2]; }
        print(a[0], b[0], rows[0][0], rows[1][0]);
    }' "1 2 3 4" 65536
    one_leak_test 'class Box {
        items: [int];
        def __init__(self, v: int) { self.items = [v; 50000]; }
        def __lt__(self, o: Box) -> bool { return self.items[0] < o.items[0]; }
    }
    def main() {
        i@250: {
            a = Box(1); b = Box(2); a<->b; a<=>b; a.items<->b.items;
            Box(i).items[0]<->b.items[0];
            [i; 50000][0]<->b.items[0];
        }
        print("done");
    }' "done" 65536
fi

# Dict 要素への書き戻し append（126a の漏れ修正＋126b の融合。
# 修正前はピーク約 783 MB で上限に当たる）
one_leak_test "def main() { d = Dict<str, [int]>(() -> [int] => []); i@10000: d[\"k\"].append(i); print(d[\"k\"].len); return 0; }" "10000" 262144
# フィールドの上書きで追い出される旧値（126a）
one_leak_test "class B { f: [int]; def __init__(self) { self.f = []; } } def main() { b = B(); i@500: b.f = [0; 100000]; print(b.f.len); return 0; }" "100000" 262144
# 一時配列からの要素束縛（126a の hoist 切り分け）
one_leak_test "def main() { d = Dict<str, [Pos2]>(() -> [Pos2] => []); i@100000: d[\"k\"].append({i, i}); s = 0; j@500: { p = d[\"k\"][50000]; s = s + p.x; } print(s); return 0; }" "25000000" 262144
# 素の setitem の右辺一時値と追い出される旧値（126a）
one_leak_test "def main() { d = Dict<str, [int]>(() -> [int] => []); d[\"k\"] = [0; 50000]; i@500: d[\"k\"] = d[\"k\"]; print(d[\"k\"].len); return 0; }" "50000" 262144
# トップレベルのループ変数が所有する要素（プロトコル反復で毎回新しい
# 配列が返る形）もループ終了で解放されること（step 143）
one_leak_test "class ArrGen { n: int; i: int; def __init__(self, n: int) { self.n = n; self.i = 0; } def __has_next__(self) -> bool { return self.i < self.n; } def __next__(self) -> [int] { self.i = self.i + 1; return [0; 2000]; } } class ArrColl { def __iter__(self) -> ArrGen { return ArrGen(3); } } c = ArrColl(); s = 0; k@20000: row@c: s = s + row[0]; print(s);" "0" 262144

# step 281: 一時配列・ro 配列・zip を回す for が反復の複製を解放すること
one_leak_test "class G { a: [int]; def __init__(self) { self.a = [1; 1000]; } def get(self) -> [int] { return self.a; } } def main() { g = G(); s = 0; k@100000: { for x in g.get { s += x; break; } } print(s); return 0; }" "100000" 65536
one_leak_test "def f(ro a: [str], ro b: [int]) -> int { s = 0; for x in a { s += x.len; } for y in b { s += y; } for x, y in zip(a, b) { s += y; } return s; } def main() { a = [\"ab\"; 2000]; b = [1; 2000]; s = 0; k@3000: { s += f(a, b); } k@2000000: { for di, dj in [(0, 1), (1, 0)] { s += di + dj; } } print(s); return 0; }" "28000000" 65536

# step 157 修正 (Luna レビュー P2): 配列内タプルのコピー・解放と、
# 比較書き換えの退避一時値の解放。どちらも反復で漏れると上限に当たる
one_leak_test "def main() { s = 0; i@2000: { a = [(i, i + 1); 5000]; s = s + a[4999][1] - a[4999][0]; } print(s); return 0; }" "2000" 262144
one_leak_test "def f(i: int) -> ([int], int) { return ([i; 1000], i); } def main() { s = 0; i@30000: { if (f(i) == f(i)) { s = s + 1; } } print(s); return 0; }" "30000" 262144
# step 158: フィールド配列の要素へ呼び出し結果を格納する形
# （LazySegTree の apply_node）で、追い出される旧値が解放される
# こと。修正前は右辺に呼び出しがあると上書きドロップが付かず、
# 反復ごとに旧タプル（中の配列ごと）が漏れて上限に当たった
one_leak_test "def make(i: int) -> ([int], int) { return ([i; 1000], i); } class Seg { d: [([int], int)]; def __init__(self) { self.d = [([0], 0); 4]; } def step(self, i: int) { self.d[0] = make(i); } } def main() { seg = Seg(); i@50000: seg.step(i); print(seg.d[0][1]); return 0; }" "49999" 262144

# step 126b: Dict append 融合の回帰ガード。融合 ON の生成 asm に
# __probe_update__ が現れること（$3=1 のとき。ゲートで従来形に
# 落ちる形は $3=0）、OFF（環境変数）では現れないこと、ON/OFF で
# 出力が一致し期待どおりであることを見る
one_fusion_test() {
    if [ "$BACKEND" = "c" ]; then
        return
    fi
    printf '%s' "$1" > fusechk.sp
    "$SPELL" -S -o fusechk fusechk.sp
    cc -o fusechk fusechk.s funcs.o
    out_on=$(./fusechk)
    if grep -q "__probe_update__" fusechk.s; then got=1; else got=0; fi
    if [ "$got" != "$3" ]; then
        echo "fusion test failed: probe presence=$got want=$3 (on): $1"
        fail_count=$((fail_count+1))
    fi
    SPELL_DISABLE_DICT_APPEND_FUSION=1 SPELL_DISABLE_DICT_READ_FUSION=1 "$SPELL" -S -o fusechk fusechk.sp
    cc -o fusechk fusechk.s funcs.o
    out_off=$(./fusechk)
    if grep -q "__probe_update__" fusechk.s; then
        echo "fusion test failed: __probe_update__ present with fusion disabled: $1"
        fail_count=$((fail_count+1))
    fi
    if [ "$out_on" != "$2" ] || [ "$out_off" != "$2" ]; then
        echo "fusion test failed: on=$out_on off=$out_off want=$2: $1"
        fail_count=$((fail_count+1))
    fi
    n=$((n+1))
    rm -f fusechk.sp fusechk fusechk.s
}

# 融合が効く形: ミス＋工場つきの基本形
one_fusion_test "def main() { d = Dict<str, [int]>(() -> [int] => [7]); d[\"a\"].append(1); d[\"b\"].append(2); d[\"a\"].append(3); print(d[\"a\"].len); print(d[\"a\"][2]); print(d[\"b\"].len); return 0; }" "3
3
2" 1
# ゲートで従来形に落ちる形: 引数の中の呼び出しが同じキーへ書く。
# 従来形は [0, 2]（スナップショット→公開）で、融合すると
# [1, 2] になってしまう。読みは変数経由にして、probe の有無が
# append 融合だけを反映するようにしてある（step 127 の read
# 融合も __probe_update__ を使うため）
one_fusion_test "g = Dict<str, [int]>(() -> [int] => []); def f() -> int { g[\"k\"] = [1]; return 2; } def main() { g[\"k\"] = [0]; g[\"k\"].append(f()); x = g[\"k\"]; print(x.len); print(x[0]); print(x[1]); return 0; }" "2
0
2" 0
# step 127: Dict getitem の read-through（.len 読みと単一要素読み
# の融合）の回帰ガード。append 融合は両環境で止めて、生成 asm の
# __probe_update__ が read 融合だけを反映するようにする。$3=1 で
# 融合が効くこと、$3=x で有無を見ないこと、OFF
# （SPELL_DISABLE_DICT_READ_FUSION）では現れないこと、ON/OFF で
# 出力が一致し期待どおりであることを見る
one_read_fusion_test() {
    if [ "$BACKEND" = "c" ]; then
        return
    fi
    printf '%s' "$1" > rfusechk.sp
    SPELL_DISABLE_DICT_APPEND_FUSION=1 "$SPELL" -S -o rfusechk rfusechk.sp
    cc -o rfusechk rfusechk.s funcs.o
    out_on=$(./rfusechk)
    if grep -q "__probe_update__" rfusechk.s; then got=1; else got=0; fi
    if [ "$3" != "x" ] && [ "$got" != "$3" ]; then
        echo "read fusion test failed: probe presence=$got want=$3 (on): $1"
        fail_count=$((fail_count+1))
    fi
    SPELL_DISABLE_DICT_APPEND_FUSION=1 SPELL_DISABLE_DICT_READ_FUSION=1 "$SPELL" -S -o rfusechk rfusechk.sp
    cc -o rfusechk rfusechk.s funcs.o
    out_off=$(./rfusechk)
    if grep -q "__probe_update__" rfusechk.s; then
        echo "read fusion test failed: __probe_update__ present with read fusion disabled: $1"
        fail_count=$((fail_count+1))
    fi
    if [ "$out_on" != "$2" ] || [ "$out_off" != "$2" ]; then
        echo "read fusion test failed: on=$out_on off=$out_off want=$2: $1"
        fail_count=$((fail_count+1))
    fi
    n=$((n+1))
    rm -f rfusechk.sp rfusechk rfusechk.s
}

# 融合が効く基本形: .len 読みと要素読み（ミス＋工場を含む）
one_read_fusion_test "def main() { d = Dict<str, [int]>(() -> [int] => [7]); print(d[\"a\"].len); print(d[\"a\"][0]); d[\"a\"] = [10, 20, 30]; print(d[\"a\"].len); print(d[\"a\"][0]); print(d[\"a\"][2]); print(d[\"a\"].len()); return 0; }" "1
7
3
10
30
3" 1
# ミス時の工場と挿入は融合でも従来と同じだけ観測できる（工場の
# 回数は insert_entry の埋め草呼び出し込みで従来と一致する。
# この並びでは値の生成＋埋め草で2回）
one_read_fusion_test "cnt = [0]; def mk() -> [int] { cnt[0] = cnt[0] + 1; return [42]; } def main() { d = Dict<str, [int]>(mk); print(d[\"x\"].len); print(d[\"x\"][0]); print(d[\"x\"].len); print(cnt[0]); print(d.len); return 0; }" "1
42
1
2
1" 1
# クラス要素の読み（格納実体とコピーで同じ参照が返る）
one_read_fusion_test "def main() { d = Dict<str, [Pos2]>(() -> [Pos2] => []); d[\"k\"] = [{1, 2}, {3, 4}]; p = d[\"k\"][1]; print(p.x); print(p.y); print(d[\"k\"][0].x); return 0; }" "3
4
1" 1
# ループ内での繰り返し読み（BFS の tp[t][i] の形）
one_read_fusion_test "def main() { d = Dict<str, [int]>(() -> [int] => []); d[\"k\"] = [5, 6, 7, 8]; s = 0; i@d[\"k\"].len: s += d[\"k\"][i]; print(s); print(d[\"k\"].len); return 0; }" "26
4" 1
# 干渉する添え字は従来形へ落ちる: 添え字の中の呼び出しが同じ
# キーを付け替える。従来形はスナップショット [1, 2, 3] から
# 読むため 1、ゲートなしで融合すると付け替え後の [9, 9, 9]
# から読んで 9 になる
one_read_fusion_test "g = Dict<str, [int]>(() -> [int] => []); def f() -> int { g[\"k\"] = [9, 9, 9]; return 0; } def main() { g[\"k\"] = [1, 2, 3]; print(g[\"k\"][f()]); print(g[\"k\"][0]); return 0; }" "1
9" x
# 要素型が配列なら従来形へ落ちる（格納実体への別名になるため）
one_read_fusion_test "def main() { d = Dict<str, [[int]]>(() -> [[int]] => []); d[\"k\"] = [[1, 2], [3]]; x = d[\"k\"][0]; print(x.len); print(x[1]); print(d[\"k\"].len); return 0; }" "2
2
2" x
# 格納対象は融合しない: 入れ子の要素格納は従来どおり一時コピー
# への格納（結果は失われる）で、読みだけが融合する
one_read_fusion_test "def main() { d = Dict<str, [int]>(() -> [int] => [5, 6]); d[\"k\"][0] = 99; print(d[\"k\"][0]); print(d[\"k\"][1]); return 0; }" "5
6" x
# 融合経路でも範囲チェックが効く
one_runtime_error_test "def main() { d = Dict<str, [int]>(() -> [int] => [1]); print(d[\"k\"][5]); return 0; }" "範囲外"

# step 135: 内包表記の集約融合（sum / len / min / max）。融合 ON
# では prelude の集約メソッド呼び出しが生成コードから消え、OFF
# （SPELL_DISABLE_COMP_FUSION=1）では残ること、出力が両者と
# 期待値で一致することを確認する。第3引数がメソッド名のときは
# class$array$int.<name> の呼び出し有無も見る（"x" で省略）
one_comp_fusion_test() {
    if [ "$BACKEND" = "c" ]; then
        return
    fi
    printf '%s' "$1" > cfusechk.sp
    "$SPELL" -S -o cfusechk cfusechk.sp
    cc -o cfusechk cfusechk.s funcs.o
    out_on=$(./cfusechk)
    if [ "$3" != "x" ] && grep -q "call class\\\$array\\\$int.$3" cfusechk.s; then
        echo "comp fusion test failed: class\$array\$int.$3 called with fusion on: $1"
        fail_count=$((fail_count+1))
    fi
    SPELL_DISABLE_COMP_FUSION=1 "$SPELL" -S -o cfusechk cfusechk.sp
    cc -o cfusechk cfusechk.s funcs.o
    out_off=$(./cfusechk)
    if [ "$3" != "x" ] && ! grep -q "call class\\\$array\\\$int.$3" cfusechk.s; then
        echo "comp fusion test failed: class\$array\$int.$3 not called with fusion off: $1"
        fail_count=$((fail_count+1))
    fi
    if [ "$out_on" != "$2" ] || [ "$out_off" != "$2" ]; then
        echo "comp fusion test failed: on=$out_on off=$out_off want=$2: $1"
        fail_count=$((fail_count+1))
    fi
    n=$((n+1))
    rm -f cfusechk.sp cfusechk cfusechk.s
}

# 融合が効く基本形: int 要素の sum / min / max と len（両綴り）
one_comp_fusion_test "def main() { a = [5, 3, 8, 1]; print([x * 2 x@a].sum()); return 0; }" "34" sum
one_comp_fusion_test "def main() { a = [5, 3, 8, 1]; print([x x@a].min()); print([x x@a].max()); return 0; }" "1
8" min
one_comp_fusion_test "def main() { a = [5, 3, 8, 1]; print([x x@a].max()); return 0; }" "8" max
one_comp_fusion_test "def main() { a = [5, 3, 8, 1]; print([x x@a].len); print([x x@a].len()); print([x x@a if x > 4].len); return 0; }" "4
4
2" x
# 範囲・str・Dict ソース
one_comp_fusion_test "def main() { print([x * x x@1..5].sum()); return 0; }" "30" sum
one_comp_fusion_test "def main() { s = \"hello\"; print([c c@s].len); return 0; }" "5" x
one_comp_fusion_test "def main() { d = Dict<str, int>(zero_int); d[\"a\"] = 1; d[\"b\"] = 2; print([d[k] k@d].sum()); print([k k@d].len); return 0; }" "3
2" sum
# 要素式の副作用は全形で要素ごとに1回ずつ（min/max の退避確認）
one_comp_fusion_test "cnt = [0]; def bump(x: int) -> int { cnt[0] = cnt[0] + 1; return x; } def main() { a = [3, 1, 4]; print([bump(x) x@a].min()); print(cnt[0]); cnt[0] = 0; print([bump(x) x@a].sum()); print(cnt[0]); return 0; }" "1
3
8
3" min
# 入れ子内包（内側も外側も融合する）
one_comp_fusion_test "def main() { a = [[1, 2], [3, 4]]; print([[y y@x].sum() x@a].sum()); print([[y y@x].len x@a].sum()); return 0; }" "10
4" sum
# クラス要素は融合しない（__add__ の従来経路）。出力だけが一致する
one_comp_fusion_test "class V { v: int; def __init__(self, v: int) { self.v = v; } def __add__(self, o: V) -> V { return V(self.v + o.v); } } def main() { a = [V(1), V(2)]; print([x x@a].sum().v); print([x x@a].len); return 0; }" "3
2" x
# 空の内包: len は 0、min / max は実体化版と同じ範囲外エラー
one_comp_fusion_test "def main() { a: [int] = []; print([x x@a].len); return 0; }" "0" x
one_runtime_error_test "def main() { a: [int] = []; print([x x@a].min()); return 0; }" "範囲外"
one_runtime_error_test "def main() { a: [int] = []; print([x x@a].max()); return 0; }" "範囲外"
# 空の sum は 0（step 139。融合形・実体化形の両方）。キルスイッチで
# 止めた場合は従来挙動（範囲外エラー）に完全に戻るため、ON/OFF の
# 一致を前提とする one_comp_fusion_test ではなく io テストで固定する
one_io_test "def main() { a: [int] = []; print([x x@a].sum()); return 0; }" "" "0\n"
one_io_test "def main() { a = [1, 2]; print([x x@a if x > 9].sum()); return 0; }" "" "0\n"
one_io_test "def main() { a: [int] = []; print(a.sum()); print([].sum()); return 0; }" "" "0\n0\n"
one_io_test "def main() { a: [inf] = []; print(a.sum()); return 0; }" "" "0\n"
one_io_test "def main() { d = Dict<str, [int]>(() -> [int] => []); print(d[\"k\"].sum()); return 0; }" "" "0\n"

# step 93: f-string の出力（埋め込み・複数箇所・波括弧エスケープ・
# 入れ子の文字列と f-string・スライス・配列と bool の文字列化）
one_io_test "def main() { x = 42; s = \"ab\"; print(f\"v={x}!\"); print(f\"{x + 1} and {s} and {1 < 2}\"); print(f\"{[1, 2, 3]}\"); print(f\"\{x\} {x}\"); print(f\"{ \"in\" }\"); print(f\"{f\"n{x}\"}\"); print(f'{s[0:1]}'); print(f\"\"); print(f\"end\"); return 0; }" "" "v=42!\n43 and ab and true\n1 2 3\n{x} 42\nin\nn42\na\n\nend\n"


# step 226: 入れ子、単一引用符、既存エスケープとの組み合わせ
one_io_test $'def main() { x = 42; print(f"<{f\'\\{\\n\\\\{x}\\}\'}>"); return 0; }' "" "<{\n\\\\42}>\n"

# step 162: 小型スカラタプルのインライン化。配列要素・ローカル・
# 一時領域はワード列で持ち、関数境界・フィールド・グローバル・
# 捕捉・入れ子では箱詰めへ落とす。既存の未初期化スロットは (0, 0)。
one_io_test "def uninit() -> (int, int) { t = t; t: (int, int) = t; return t; } def main() { print(uninit()); return 0; }" "" "(0, 0)\n"
one_io_test "def main() { a: [(int, int)] = [(2, 1), (1, 5), (3, 0)]; a.sort(); print(a[0]); print(a[1]); print(a[2]); v = a[1]; a[1] = (9, 9); print(v); print(a[1]); b = a; b[0] = (7, 7); print(a[0]); print(b[0]); return 0; }" "" "(1, 5)\n(2, 1)\n(3, 0)\n(2, 1)\n(9, 9)\n(1, 5)\n(7, 7)\n"
one_io_test "def main() { a: [(int, int)] = [(0, 0); 3]; a[2] = (4, 6); print(a[0]); print(a[2]); h = Heap<(int, int)>(); h.push((5, 1)); h.push((3, 2)); h.push((4, 3)); x, y = h.pop(); print(x); print(y); print(h.pop()); return 0; }" "" "(0, 0)\n(4, 6)\n3\n2\n(4, 3)\n"
one_io_test "def main() { a: [(int, int)] = [(1, 2), (3, 4)]; for e in a { print(e); } for p, q in a { print(p + q); } for i, e in a.enum { print(i); print(e); e = (7, 7); } print(a[0]); print(min((2, 1), (1, 9))); print(max((2, 1), (1, 9))); return 0; }" "" "(1, 2)\n(3, 4)\n3\n7\n0\n(1, 2)\n1\n(3, 4)\n(7, 7)\n(1, 9)\n(2, 1)\n"
one_io_test "class Holder { t: (int, int); def __init__(self, t: (int, int)) { self.t = t; } } def ident(t: (int, int)) -> (int, int) { return t; } g: (int, int) = (1, 2); def main() { a: [(int, int)] = [(2, 1), (1, 5)]; h = Holder(a[0]); a[0] = (9, 9); print(h.t); g = a[1]; a[1] = (8, 8); print(g); print(ident(a[0])); d: Dict<(int, int), int> = Dict(zero_int); d[(1, 2)] = 42; print(d[(1, 2)]); e: Dict<int, (int, int)> = Dict(() -> (int, int) => (0, 0)); e[1] = a[0]; a[0] = (6, 6); print(e[1]); nested = ((1, 2), 3); print(nested[0]); x = (10, 20); cap: fn() -> (int, int) = () -> (int, int) => x; x = (30, 40); print(cap()); print(x); return 0; }" "" "(2, 1)\n(1, 5)\n(9, 9)\n42\n(9, 9)\n(1, 2)\n(10, 20)\n(30, 40)\n"
# step 162 Luna レビュー P2 の回帰固定: グローバル初期化・再代入と
# min/max 引数の箱が漏れないこと（実測ではどちらも漏れていなかった。
# 分解代入の右辺に置いた min/max 形だけは実際に漏れていたため
# 修正済みで、その形も含める）。漏れると上限に当たる反復数にする
one_leak_test "g: (int, int) = (1, 2); i@10000000: g = (i, i + 1); print(g[0]);" "9999999" 262144
one_leak_test "def f(i: int) -> (int, int) { return (i, i + 1); } def main() { s = 0; i@5000000: { x = min(f(i), f(i + 1)); s = s + x[0]; } print(s); return 0; }" "12499997500000" 262144
one_leak_test "def f(i: int) -> (int, int) { return (i, i + 1); } s = 0; i@5000000: { x, y = min(f(i), f(i + 1)); s = s + x + y; } print(s);" "25000000000000" 262144
one_io_test "def f(i: int) -> (int, int) { return (i, i + 1); } x, y = min(f(3), f(1)); print(x); print(y);" "" "1\n2\n"
# 複数代入の対象が未初期化のグローバルタプルでも落ちないこと
# （旧値退避が NULL 箱から成分コピーして segfault していた）
one_io_test "x, y = (1, 2), (3, 4); print(x); print(y); x, y = y, x; print(x); print(y); _, y = (5, 6), (7, 8); print(y); x, x = (9, 9), (10, 10); print(x);" "" "(1, 2)\n(3, 4)\n(3, 4)\n(1, 2)\n(7, 8)\n(10, 10)\n"
one_io_test "x, y = ((1, 2), 3); print(x); print(y); (a, b), c = ((4, 5), 6), 7; print(a); print(b); print(c);" "" "(1, 2)\n3\n(4, 5)\n6\n7\n"

# step 164: キャッシュ付き区間和 a.sum(l..r)。半開区間で、範囲の
# 正規化はスライスと同じ規約（負数は末尾から、[0, 長さ] へ丸め、
# 逆転・空は 0）。終端を含む ..= と Range 値の形も使える。
# 引数なし sum() は従来どおり
one_io_test "def main() { a = [1, 2, 3, 4]; print(a.sum(1..3)); print(a.sum()); print(a.sum(0..4)); print(a.sum(-2..4)); print(a.sum(0..99)); print(a.sum(3..1)); print(a.sum(2..2)); print(a.sum(1..=2)); print(a.sum(-2..=-1)); r = 1..3; print(a.sum(r)); print(a.sum(r.rev())); e: [int] = []; print(e.sum(0..0)); print(e.sum(-5..5)); e.append(7); print(e.sum(0..1)); return 0; }" "" "5\n10\n10\n7\n10\n0\n0\n5\n7\n5\n0\n0\n0\n7\n"
# 変更経路ごとの再構築: 要素代入・複合代入・++・append・sort・
# ループ変数の書き戻し・コピーの独立性・分解代入・連結
one_io_test "def main() { a = [1, 2, 3, 4]; print(a.sum(0..4)); a[0] = 10; print(a.sum(0..4)); a[1] += 10; print(a.sum(0..4)); a[2]++; print(a.sum(0..4)); a.append(5); print(a.sum(0..5)); a.sort(); print(a); print(a.sum(0..2)); for x in a { x += 1; } print(a.sum(0..5)); b = a; b[0] = 100; print(a.sum(0..5)); print(b.sum(0..5)); a[0], a[4] = a[4], a[0]; print(a); print(a.sum(0..5)); c = a + [100]; print(c.sum(0..6)); print(a.sum(0..5)); return 0; }" "" "10\n19\n29\n30\n35\n4 4 5 10 12\n8\n40\n40\n135\n13 5 6 11 5\n40\n140\n40\n"
# 借用（rw の書き換え・成長、ro での区間和）・入れ子・フィールド・
# Dict 要素
one_io_test "class Holder { v: [int]; def __init__(self, v: [int]) { self.v = v; } def bump(self) { self.v[0] += 10; } } def rwmut(rw y: [int]) { y[1] = 20; y.append(9); } def rosum(ro y: [int]) -> int { return y.sum(0..y.len); } def main() { a = [1, 2, 3]; print(a.sum(0..3)); rwmut(a); print(a); print(a.sum(0..4)); print(rosum(a)); g = [[1, 2], [3, 4]]; print(g[0].sum(0..2)); g[0][1] = 20; print(g[0].sum(0..2)); g[1].append(5); print(g[1].sum(0..3)); h = Holder([5, 6]); print(h.v.sum(0..2)); h.bump(); print(h.v.sum(0..2)); d: Dict<str, [int]> = Dict(() -> [int] => []); d[\"k\"] = [7, 8]; print(d[\"k\"].sum(0..2)); d[\"k\"].append(9); print(d[\"k\"].sum(0..3)); return 0; }" "" "6\n1 20 3 9\n33\n33\n3\n21\n12\n11\n21\n15\n24\n"
# 要素アドレスの逃避（ポインタ・rw 要素引数）と型不明の引数への
# 逃避では、キャッシュを禁止して直接計算に倒すため古くならない
one_io_test "def setelem(rw x: int) { x = 50; } def unknown_mut(x) { x[0] = 99; } def unknown_mut2(x) { x[0][0] = 99; } def main() { a = [1, 2, 3]; print(a.sum(0..3)); p = &a[0]; *p = 10; print(a.sum(0..3)); b = [1, 2, 3]; print(b.sum(0..3)); setelem(b[1]); print(b.sum(0..3)); c = [1, 2, 3]; print(c.sum(0..3)); unknown_mut(c); print(c); print(c.sum(0..3)); g = [[1, 2], [3, 4]]; print(g[0].sum(0..2)); unknown_mut2(g); print(g[0].sum(0..2)); return 0; }" "" "6\n15\n6\n54\n6\n99 2 3\n104\n3\n101\n"
# 入力で要素を書き換えても再構築されること（Luna レビュー P2 の
# 実測固定）。入力対象は要素代入へ展開されるため、単独・複数対象・
# 入れ子添字・型不明経由のいずれも要素ストアの無効化を通る。
# 個数形は新しい配列を作るのでキャッシュは最初から無い
one_io_test "def unknown_in(x) { >> x[0]; } def main() { a = [1, 2]; print(a.sum(0..2)); >> a[0]; print(a.sum(0..2)); >> a[1], a[0]; print(a.sum(0..2)); g = [[1, 2], [3, 4]]; print(g[0].sum(0..2)); >> g[0][1]; print(g[0].sum(0..2)); >> n, b[n]; print(b.sum(0..3)); unknown_in(a); print(a.sum(0..2)); return 0; }" "9\n8 7\n20\n3 10 20 30\n100\n" "3\n11\n15\n3\n21\n60\n108\n"
# 再帰クラス（子・親ポインタで循環する形）を型不明へ渡しても、
# 子孫の [int] のキャッシュが古くならないこと（Luna レビュー P2 の
# 実測固定）。番兵化記述子は再帰クラスで打ち切られるが、型不明の
# ままではフィールド・メソッド・反復・append 等が使えず、子孫の
# 配列へ届く変更は型付きへ戻した先の要素ストアだけであり、そちらは
# 無効化を通る
one_io_test "class Node { values: [int]; children: [Node]; parent: Node; def __init__(self, values: [int], children: [Node]) { self.values = values; self.children = children; self.parent = self; } } def unknown_pass(x) { return x; } def unknown_stash(x) { t = (x, 1); return t[0]; } def typed_mut(n: Node) { n.children[0].values[0] = 99; } def main() { root = Node([1, 2], [Node([3, 4], [Node([5, 6], [])])]); root.children[0].parent = root; print(root.children[0].values.sum(0..2)); print(root.children[0].children[0].values.sum(0..2)); y = unknown_pass(root); typed_mut(y); print(root.children[0].values.sum(0..2)); typed_mut(unknown_stash(root)); root.children[0].children[0].values[0] = 99; print(root.children[0].children[0].values.sum(0..2)); print(root.parent.children[0].values.sum(0..2)); return 0; }" "" "7\n11\n103\n105\n103\n"
# キャッシュ構築・無効化・配列解放の反復で漏れないこと
one_leak_test "def main() { s = 0; i@2000: { a = [i; 5000]; s = s + a.sum(0..5000); a[0] = 1; s = s + a.sum(0..5000); } print(s); return 0; }" "19988003000" 262144
# 区間和・番兵化・文字列リテラルを含む生成形の NASM 変換ガード
one_nasm_test "def unknown_mut(x) { x[0] = 99; } def main() { a = [1, 2, 3]; s = \"hi\"; print(a.sum(0..3)); unknown_mut(a); print(a.sum(0..3)); print(s); return 0; }"
# step 169: シフト（量チェック・負シフトのエラースタブを含む形）と
# ビット演算・プレースホルダラムダも NASM 変換で壊れないこと
one_nasm_test "def apply(g: fn(int) -> int, x: int) -> int { return g(x); } def main() { n = 3; print(apply(_ << n, 5) + (12 & 10) + ~0); return 0; }"

# step 167: 整数リテラルの指数・桁区切り。範囲記法や e6 という
# 変数名と衝突しないこと、0 の指数は大きくても 0 のままであること
one_io_test "def main() { print(1e6); print(1_000_000); print(12_3e1_0); print(1E3); print(0e999); print(9_223_372_036_854_775_807); e6 = 42; print(e6); s = 0; for i in 1..10 { s += i; } print(s); return 0; }" "" "1000000\n1000000\n1230000000000\n1000\n0\n9223372036854775807\n42\n45\n"

# step 168: プレースホルダラムダ。引数位置・注釈つき束縛・return・
# リテラル要素で期待型から引数型が決まること、捕捉、SegTree /
# LazySegTree への直接渡し、既存の `_`（単独代入の変数・分解の
# 破棄・入力の破棄先・ループ変数）を壊さないこと
one_io_test $'def apply(g: fn(int) -> int, x: int) -> int:\n    return g(x)\ndef apply2(g: fn(int, int) -> int, x: int, y: int) -> int:\n    return g(x, y)\n<< apply(_ * 2, 21)\n<< apply2(_1 + _2, 30, 12)\n<< apply2(_2 - _1, 30, 12)\n<< apply2(_ + _2, 30, 12)\n<< apply(_ * _ + 1, 6)\nf: fn(int) -> int = _ + 1\n<< f(41)\nfs: [fn(int) -> int] = [_ * 2, _ + 3]\n<< fs[0](10) fs[1](10)\npair: (fn(int) -> int, int) = (_ + 1, 9)\n<< pair[0](41) pair[1]\nxs = [10, 20, 30]\n<< apply2(xs[_1] + _2, 1, 2)\n' "" "42\n42\n-18\n42\n37\n42\n20 13\n42 9\n22\n"
one_io_test $'def make_adder(n: int) -> fn(int) -> int:\n    return _ + n\ng = make_adder(40)\n<< g(2)\ndef apply(g: fn(int) -> int, x: int) -> int:\n    return g(x)\ndef outer() -> int:\n    base = 40\n    return apply(_ + base, 2)\n<< outer()\n' "" "42\n42\n"
one_io_test $'seg = SegTree([3, 1, 4, 1, 5], 0, _1 + _2)\n<< seg.prod(0, 5)\nact: Act<int, int> = Act(0, _1 + _2, _1 + _2)\nt = LazySegTree([3, 1, 4, 1, 5], 0, _1 + _2, act)\nt.apply(1, 4, 10)\n<< t.all_prod()\n' "" "14\n34\n"
one_io_test $'>> _\n<< 1\nfor _ in 0..3:\n    << _\nps = [(1, 2), (3, 4)]\nfor _, b in ps:\n    << b\n_ = 5\n<< _ * 2\na, _ = 1, 2\n<< a\n' "99\n" "1\n0\n1\n2\n2\n4\n10\n1\n"

# step 169: ビット演算子。優先順位は Python 準拠、複合代入、
# シフト量64以上の丸め、文頭糖衣（<< 出力・>> 入力・|: else・
# ^ continue・& アドレス）との干渉がないこと
one_io_test $'<< 12 & 10\n<< 12 | 10\n<< 12 ^ 10\n<< 1 << 10\n<< 1024 >> 3\n<< -8 >> 2\n<< ~0\n<< ~5\n<< 1 + 2 << 3\n<< 1 << 2 + 1\n<< 1 | 2 & 3 ^ 4\na = 5\n<< a & 3 == 1\nx = 12\nx &= 10\n<< x\nx |= 3\n<< x\nx ^= 5\n<< x\nx <<= 2\n<< x\nx >>= 3\n<< x\nn = 64\n<< 1 << n\n<< 5 >> n\n<< -5 >> n\n<< 1 << 64\n<< -5 >> 64\ns = 0\ni @ 0..1<<4:\n    s += i\n<< s\n<< 3 << 2\n' "" "8\n14\n6\n1024\n128\n-2\n-1\n-6\n24\n8\n7\ntrue\n8\n11\n14\n56\n7\n0\n0\n-1\n0\n-1\n120\n12\n"
one_io_test $'a = [10, 20, 30]\np = &a[1]\n<< *p\nif 1 | 0:\n    << 1\nelse:\n    << 2\n? 0:\n    << 3\n|:\n    << 4\ni = 0\nwhile i < 5:\n    i += 1\n    ? i == 3:\n        ^\n    << i\nx = 0\n>> x\n<< x >> 1\n' "42\n" "20\n1\n4\n1\n2\n4\n5\n21\n"
one_io_test $'d = {1: 12}\nd[1] &= 10\n<< d[1]\nd[1] <<= 2\n<< d[1]\narr = [12, 7]\narr[0] |= 3\narr[1] >>= 1\n<< arr\nseg = SegTree([1, 2, 4], 0, _1 | _2)\n<< seg.prod(0, 3)\n' "" "8\n32\n15 3\n7\n"
one_runtime_error_test $'x = 0 - 1\n<< 1 << x\n' "シフト量が負です"
one_runtime_error_test $'x = 0 - 1\ny = 8\ny >>= x\n<< y\n' "シフト量が負です"

# step 196: DFS、値コピーと環境の独立性、自己参照の推移的捕捉、void 再帰
one_io_test $'def tree_size(adj: [[int]], root: int) -> int:\n    def dfs(v: int, parent: int) -> int:\n        size = 1\n        for u in adj[v]:\n            if u != parent:\n                size += dfs(u, v)\n        return size\n    return dfs(root, -1)\n\nprint(tree_size([[1, 2], [0, 3], [0], [1]], 0))\n' "" "4\n"
one_io_test $'def make(base: int) -> fn(int) -> int:\n    a = [base]\n    def walk(n: int) -> int:\n        if n == 0:\n            a[0] += 1\n            return a[0]\n        return walk(n - 1)\n    a[0] = 100\n    return walk\n\nfirst = make(10)\nsecond = make(20)\nprint(first(2))\nprint(second(2))\nprint(first(2))\n' "" "11\n21\n12\n"
one_io_test $'def main():\n    base = 40\n    def f(n: int) -> int:\n        if n == 0:\n            return base\n        def step() -> int:\n            return f(n - 1) + 1\n        return step()\n    g = f\n    f = (n: int) => n + 100\n    print(g(2))\n    print(f(2))\n' "" "42\n102\n"
one_io_test $'def main():\n    def visit(n: int):\n        if n == 0:\n            return\n        print(n)\n        visit(n - 1)\n    visit(2)\n' "" "2\n1\n"

# step 170: トップレベル再帰クロージャ（グローバル経由）は維持。
# グローバルは呼び出し時点で読まれ、ローカル捕捉は作成時点の
# コピー。前のクロージャへの再代入（ローカル）も有効
one_io_test $'fact = (n: int) -> int =>:\n    if n <= 1:\n        return 1\n    return n * fact(n - 1)\n<< fact(5)\nx = 1\ng = () -> int => x\nx = 2\n<< g() x\ndef outer() -> int:\n    h = () -> int => 1\n    h = () -> int => h() + 1\n    return h()\n<< outer()\n' "" "120\n2 2\n2\n"
# step 170: 括弧なしメソッドは呼び出し。a.len の値読み、値返し
# メソッドの括弧なし、変更系の文としての呼び出し、読み取り専用
# メソッドのラムダ包み（対象は捕捉時点のコピーで固定）
one_io_test $'def main() -> int:\n    a = [3, 1, 2]\n    f = a.len\n    << f\n    s = "abc"\n    u = s.upper\n    << u\n    b = a.sorted\n    << b\n    << a\n    a.sort\n    << a\n    g: fn() -> [int] = () -> [int] => a.sorted()\n    a.append(0)\n    << g()\n    << a\n    return 0\n' "" "3\nABC\n1 2 3\n3 1 2\n1 2 3\n1 2 3\n1 2 3 0\n"
# step 170: 全経路 return（for-else・while true・if/else）と
# void 関数の末尾式文（捨てる）
one_io_test $'def find(a: [int], v: int) -> int:\n    for x in a:\n        if x == v:\n            return 1\n    else:\n        return 0\ndef pick(x: int) -> int:\n    while true:\n        return x\ndef sign(x: int) -> int:\n    if x > 0:\n        return 1\n    else:\n        return 0 - 1\ndef touch(x: int):\n    x + 1\n<< find([1, 2], 2) find([1, 2], 9) pick(3) sign(0 - 5)\ntouch(41)\n<< 42\n' "" "1 0 3 -1\n42\n"

# step 171: `=>` 式ラムダ（0/1/複数引数、型注釈、ro 借用、戻り型注釈、
# void 呼び出し本体、同名変数の覆い隠し、右結合の入れ子、括弧つき代入式）
one_io_test $'f1 = (x: int) => x * 2\nf2 = (x: int, y: str) => y.len + x\nf3 = () => 42\nf4 = ($a: [int]) => a.sum()\nf5 = (ro a: [int]) => a.sum()\nf6 = (x: int) -> int => x * 3\nf7 = () -> [int] => []\n<< f1(21) f2(2, "abcd") f3() f4([1, 2, 3, 4]) f5([5, 6]) f6(7) f7().len\nx = 100\nsh = x => x + 1\n<< x sh(41)\ncur = x => y => x + y\n<< cur(10)(32) x\ny = 0\nsety = (v: int) => (y = v)\n<< sety(42) y\n' "" "42 6 42 10 11 21 0\n100 42\n42 100\n42 42\n"
# step 171: void 本体の `=>` 式ラムダ（print・ユーザ void 関数・`-> void`）
one_io_test $'def say(n: int) -> void:\n    << n\nf1 = () => print(11)\nf2 = () -> void => print(22)\nf3 = (x: int) => say(x)\ndef run(cb: fn() -> void):\n    cb()\nf1()\nf2()\nf3(33)\nrun(() => print(44))\n' "" "11\n22\n33\n44\n"
# step 171: 期待型のある文脈（引数・注釈束縛・return・配列/タプル要素）
# とジェネリック引数（SegTree / LazySegTree / Dict・明示注釈つき inf/mint99）
one_io_test $'def apply(f: fn(int) -> int, v: int) -> int:\n    return f(v)\ndef make(k: int) -> fn(int) -> int:\n    return x => x + k\n<< apply(x => x * 2, 21)\n<< make(40)(2)\nfs: [fn(int) -> int] = [x => x + 1, x => x * 2]\n<< fs[0](10) fs[1](10)\npair: (fn(int) -> int, fn(int, int) -> int) = (x => x + 1, (x, y) => x * y)\n<< pair[0](41) pair[1](6, 7)\nseg = SegTree([3, 1, 4, 1, 5], 0, (a, b) => a + b)\n<< seg.prod(0, 5)\nseg_inf = SegTree([INF, 3, 1, 5], INF, (a: inf, b: inf) => min(a, b))\n<< seg_inf.prod(0, 4)\nact: Act<int, int> = Act(0, (a, b) => a + b, (a, b) => a + b)\nlseg = LazySegTree([3, 1, 4, 1, 5], 0, (a, b) => a + b, act)\nlseg.apply(1, 4, 10)\n<< lseg.all_prod()\nd: Dict<str, [int]> = Dict(() => [])\nd["a"].append(7)\n<< d["a"][0]\n' "" "42\n42\n11 20\n42 42\n14\n1\n34\n7\n"
# step 171: スイート本体 `=>:`（代入右辺・注釈束縛・return・<-・入れ子末尾・
# void スイート・1行形・if/else 入れ子・トップレベルのローカル変数）
one_io_test $'f = (x: int, y: int) -> int =>:\n    s = 0\n    for i in x..=y:\n        s += i\n    return s\n<< f(1, 10)\ng: fn(int) -> int = x =>:\n    if x > 0:\n        return x\n    return -x\n<< g(-5) g(5)\ndef make(k: int) -> fn(int) -> int:\n    return x =>:\n        t = x * k\n        return t + 1\ndef make2(k: int) -> fn(int) -> int:\n    <- x =>:\n        return x + k\n<< make(4)(10) make2(40)(2)\nh = (x: int) => (y: int) =>:\n    t = x + y\n    return t\n<< h(10)(32)\nv = () -> void =>:\n    << 99\nv()\ns1 = (x: int) =>: return x + 1; << s1(41)\n' "" "55\n5 5\n41 42\n42\n99\n42\n"
# step 171: 数値文脈だけの int 既定（プレースホルダ・`=>` 式・`=>:` スイート・
# ビット演算・連鎖比較・論理演算・部分注釈・入れ子）
one_io_test $'f1 = _ * 2\nf2 = _1 + _2\nf3 = x => x * 2\nf4 = (x, y) => (x & y) | (x ^ y)\nf5 = x => ~x\nf6 = x => 0 <= x < 10\nf7 = (a, b) => a > 0 && b > 0\nf8 = x => !x\nf9 = (x, y) =>:\n    if x > y:\n        return x\n    return y\nf10 = (a: [int], i) => a[i + 1]\n<< f1(21) f2(10, 32) f3(21) f4(12, 10) f5(0)\n<< f6(5) f6(10) f7(1, 2) f8(0) f9(3, 7) f10([10, 20, 30], 1)\n' "" "42 42 42 14 -1\ntrue false true true 7 30\n"
# step 171: `=>`・`=>:`・`$a`・void 式ラムダ・int 既定の NASM 変換ガード
one_nasm_test $'f = (x: int, y: int) -> int =>:\n    s = x + y\n    return s * 2\ng = ($a: [int]) => a.sum()\nh = () -> void => print(7)\nm = _ * 2\n<< f(3, 4) g([1, 2, 3]) m(21)\nh()\n'
# step 171 レビュー指摘の回帰テスト（P1・P2-2・P2-3・P2-4・P3-5(b)・P3-6 単項+・入れ子ラムダ）
one_io_test $'fs: [fn() -> int] = []\nfor i in [10]:\n    for i in [42]:\n        fs.append(() => i)\n<< fs[0]()\ndef pick_arg(q: Deque<int>, f: fn(int) -> int) -> int:\n    return f(41)\nq = Deque()\n<< pick_arg((x: int = 1) -> q, z => z + 1) q.pop_front()\nsay77 = () => print(77)\nsay77()\na = [1]\npush_a = (v: int) => (a <- v)\npush_a(42)\n<< a[1]\ndef run_cb(cb: fn() -> int) -> int:\n    return cb()\ncb = () -> int =>:\n    g = (x: int) -> int =>:\n        return x + 1\n    return g(41)\n<< run_cb(cb)\npos_fn = x => +x\n<< pos_fn(42)\ncurried: fn(int) -> fn(int) -> int = x => y => x + y\n<< curried(10)(32)\n' "" "42\n42 1\n77\n42\n42\n42\n42\n"

# step 216: ro 配列の sorted と文字列要素の独立性（空・単要素・重複）。
one_io_test $'def sorted_copy(ro items: [str]) -> [str]:\n    return items.sorted()\ndef main():\n    empty: [str] = []\n    << sorted_copy(empty).len\n    original = ["ef", "ab", "cd", "ab"]\n    out = sorted_copy(original)\n    << out\n    out[0][0] = "X"\n    original[0][0] = "Y"\n    << original\n    << out\n    single = ["one"]\n    singleton = sorted_copy(single)\n    singleton[0][0] = "d"\n    << single[0] singleton[0]\n' "" "0\nab ab cd ef\nYf ab cd ab\nXb ab cd ef\none dne\n"
one_nasm_test 'def main() { a = ["cd", "ab"]; b = a.sorted(); b[0][0] = "X"; print(a, b); }'

# step 219: 論理長、64ビット比較、検索値の一度だけの評価、利用者定義の等値。
step219_source=$'calls = 0\ndef needle() -> int:\n    calls += 1\n    return -7\ndef count_sevens(ro a: [int]) -> int:\n    return a.count(needle())\nclass Key:\n    def __eq__(self, other: Key) -> bool:\n        calls += 1\n        return true\ndef main():\n    a: [int] = []\n    << count_sevens(a) calls\n    a.append(-7)\n    << count_sevens(a) calls\n    a.append(4294967289)\n    a.append(-7)\n    << count_sevens(a) a.count(0) calls\n    << [Key(), Key(), Key()].count(Key()) calls\n'
one_io_test "$step219_source" "" "0 1\n1 2\n2 0 3\n3 6\n"
one_nasm_test "$step219_source"

# step 172: sort_by / sorted_by（安定性・要素ごと1回評価・各キー型・プレースホルダ/=>/名前付き/オーバーロード）
one_io_test $'def neg(x: int) -> int:\n    return -x\ndef neg_u(x: int):\n    return -x\na = [3, -1, 4, -1, 5, -2]\nb = a.sorted_by(abs)\n<< a\n<< b\na.sort_by(abs)\n<< a\nps: [(int, int)] = []\nfor i in 0..40:\n    ps.append((i % 5, i))\nps.sort_by(_[0])\nok = true\nfor i in 1..40:\n    if ps[i - 1][0] > ps[i][0]:\n        ok = false\n    if ps[i - 1][0] == ps[i][0] && ps[i - 1][1] >= ps[i][1]:\n        ok = false\n<< ok\ng_cnt = 0\ndef cnt_key(x: int) -> int:\n    g_cnt += 1\n    return -x\ne0: [int] = []\ne0.sort_by(cnt_key)\nc0 = g_cnt\ne1 = [42]\ne1.sort_by(cnt_key)\nc1 = g_cnt\ne25 = [i for i in 0..25]\ne25.sort_by(cnt_key)\nc25 = g_cnt\n<< c0 c1 c25 e25[0] e25[24]\nws = ["banana", "fig", "apple", "kiwi", "date"]\n<< ws.sorted_by(s => (s.len, s))\npts = [Pos2(2, 1), Pos2(1, 5), Pos2(1, 3)]\n<< pts.sorted_by(p => p)\nfs = [frac(1, 2), frac(1, 3), frac(3, 4)]\n<< fs.sorted_by(x => x)\ninfs: [inf] = [INF, 3, -INF, 1]\n<< infs.sorted_by(abs)\n<< [3, 1, 2].sorted_by(neg)\n<< [3, 1, 2].sorted_by(neg_u)\n' "" "3 -1 4 -1 5 -2\n-1 -1 -2 3 4 5\n-1 -1 -2 3 4 5\ntrue\n0 1 26 24 0\nfig date kiwi apple banana\n1 3 1 5 2 1\n1/3 1/2 3/4\n1 3 inf -inf\n3 2 1\n3 2 1\n"
# step 172: sort_with / sorted_with（安定性・C++式比較・Dict書き戻し・区間和キャッシュ無効化）
one_io_test $'def gt_cmp(a: int, b: int) -> bool:\n    return a > b\nqs: [(int, int)] = []\nfor i in 0..40:\n    qs.append((i % 5, i))\nqs2 = qs.sorted_with((x, y) => x[0] > y[0])\nok = true\nfor i in 1..40:\n    if qs2[i - 1][0] < qs2[i][0]:\n        ok = false\n    if qs2[i - 1][0] == qs2[i][0] && qs2[i - 1][1] >= qs2[i][1]:\n        ok = false\n<< ok qs[0][0]\nnums = [3, 1, 4, 1, 5]\n<< nums.sorted_with(_1 > _2)\nnums.sort_with(gt_cmp)\n<< nums\ne0: [int] = []\ne0.sort_with(_1 < _2)\nprint(e0.len, [7].sorted_with(_1 > _2)[0])\nd = {"k": [3, 1, 2]}\nd["k"].sort_by(-_)\n<< d["k"]\nd["k"].sort_with(_1 < _2)\n<< d["k"]\na = [3, 1, 2]\ns1 = a.sum(0..2)\na.sort_by(-_)\ns2 = a.sum(0..2)\na.sort_with(_1 < _2)\ns3 = a.sum(0..2)\n<< s1 s2 s3\n' "" "true 0\n5 4 3 1 1\n5 4 3 1 1\n0 7\n3 2 1\n1 2 3\n4 5 3\n"
# step 172: first_true / last_true（半開・閉区間・番兵・空範囲・負数・巨大範囲・INT64境界・Range変数・名前付き関数）
one_io_test $'def ge5(x: int) -> bool:\n    return x >= 5\ndef le5(x: int) -> bool:\n    return x <= 5\n<< first_true(0..10, _ * _ >= 50) first_true(0..=10, _ * _ >= 100)\n<< first_true(0..10, _ * _ >= 100) first_true(0..=10, _ * _ >= 101)\n<< first_true(5..5, _ >= 0) first_true(6..5, _ >= 0) first_true(6..=5, _ >= 0)\n<< first_true(-10..0, _ >= -3) first_true(-10..0, _ >= 0) first_true(-10..=0, _ >= 0)\n<< last_true(0..10, _ * _ <= 50) last_true(0..=10, _ * _ <= 100)\n<< last_true(0..10, _ < 0) last_true(5..10, _ < 5) last_true(5..=10, _ < 5)\n<< last_true(5..5, _ >= 0) last_true(6..5, _ >= 0)\n<< last_true(-10..0, _ <= -7) last_true(-10..0, _ < -10)\n<< first_true(0..10**18, x => x >= 123456789012345)\n<< last_true(-10**18..=10**18, x => x <= -987654321098765)\nM = 9223372036854775807\n<< first_true(0..=M, x => x >= M) last_true(-M..=0, x => x <= -M)\nr = 0..10\n<< first_true(r, ge5) last_true(r, le5)\n' "" "8 10\n10 11\n5 5 6\n-3 0 0\n7 10\n-1 4 4\n4 5\n-7 -11\n123456789012345\n-987654321098765\n9223372036854775807 -9223372036854775807\n5 5\n"
# step 172: min_by / max_by（同点時は先頭優先・単一要素・各キー型・名前付き関数）と空配列の実行時エラー
one_io_test $'def len_key(s: str) -> int:\n    return s.len\nts = [(2, 10), (1, 20), (1, 30), (2, 40)]\nmn = ts.min_by(_[0])\nmx = ts.max_by(_[0])\n<< mn[0] mn[1] mx[0] mx[1]\nprint(["aa", "b", "ccc", "d"].min_by(len_key), ["aa", "b", "ccc", "ddd"].max_by(s => s.len))\nprint([42].min_by(-_), [42].max_by(-_))\n' "" "1 20 2 10\nb ccc\n42 42\n"
one_runtime_error_test $'a: [int] = []\n<< a.min_by(_ * 2)\n' "範囲外"
one_runtime_error_test $'a: [int] = []\n<< a.max_by(_ * 2)\n' "範囲外"
# step 172: any / all / count_if / find_if（短絡評価・-1番兵・空配列・プレースホルダ/=>/名前付き）
one_io_test $'sc = 0\ndef check_gt3(x: int) -> bool:\n    sc += 1\n    return x > 3\ndef check_lt5(x: int) -> bool:\n    sc += 1\n    return x < 5\ndef is_even(x: int) -> bool:\n    return x % 2 == 0\narr = [1, 2, 5, 6, 7]\nr1 = arr.any(check_gt3)\nc1 = sc\nsc = 0\nr2 = arr.all(check_lt5)\nc2 = sc\nsc = 0\nr3 = arr.find_if(check_gt3)\nc3 = sc\n<< r1 c1 r2 c2 r3 c3\n<< arr.any(x => x > 10) arr.all(_ > 0) arr.find_if(_ > 100) arr.count_if(is_even) arr.count_if(_ % 2 == 1)\ne: [int] = []\n<< e.any(_ > 0) e.all(_ > 0) e.count_if(_ > 0) e.find_if(_ > 0)\n' "" "true 3 false 3 2 3\nfalse true -1 2 3\nfalse true 0 -1\n"
# step 172: map / filter（戻り要素型推論・連鎖・期待型[[str]]・[char]・ジェネリッククラス・SegTree合成・スイート変数・状態付きクロージャ・ro引数）
one_io_test $'def dbl_str(x: int) -> str:\n    return f"v={x * 2}"\nclass Box<T> {\n    xs: [T];\n    def __init__(self, xs: [T]) { self.xs = xs; }\n    def mapped(self, f: fn(T) -> int) -> [int] { return self.xs.map(f); }\n    def sorted_desc(self) -> [T] { return self.xs.sorted_with(_1 > _2); }\n    def sorted_by_k(self, k: fn(T) -> int) -> [T] { return self.xs.sorted_by(k); }\n    def filtered(self, p: fn(T) -> bool) -> [T] { return self.xs.filter(p); }\n}\n<< [1, 2, 3, 4, 5].filter(_ % 2 == 0).map(_ * 10)\n<< [1, 2, 3].map(dbl_str)\n<< [1, 2, 3].map(x => (x, x * x)).map(_[1])\nnested: [[str]] = [1, 2].map(x => [])\nnested[0].append("hi")\n<< nested[0][0] nested[1].len\nch: [char] = [67, 65, 66]\nch.sort_with(_1 < _2)\n<< ch.map(_ - 65)\nbox = Box([3, 1, 4, 1, 5])\n<< box.sorted_desc()\n<< box.mapped(_ * 3)\n<< box.sorted_by_k(-_)\n<< box.filtered(_ >= 3)\nseg = SegTree([1, 2, 3, 4].filter(_ % 2 == 1).map(_ * 10), 0, _1 + _2)\n<< seg.prod(0, 2)\nsf = (x: int) -> int =>:\n    if x < 0:\n        return -x\n    return x\n<< [3, -1, 2].map(sf)\ndef test_stateful() -> int:\n    c = 0\n    f = (x: int) =>:\n        c += 1\n        return x + c\n    r = [10, 20, 30].map(f)\n    return c * 10000000 + f(0) * 1000000 + r[0] * 10000 + r[1] * 100 + r[2]\n<< test_stateful()\ndef ro_ok(ro xs: [int]) -> int:\n    b = xs.sorted_by(-_)\n    c = xs.sorted_with(_1 > _2)\n    mn = xs.min_by(-_)\n    mx = xs.max_by(-_)\n    m = xs.map(_ + 1)\n    fl = xs.filter(_ > 1)\n    if xs.any(_ == 3) && xs.all(_ > 0):\n        return b[0] + c[0] + mn + mx + m.sum() + fl.sum() + xs.count_if(_ >= 2) + xs.find_if(_ == 2)\n    return -1\n<< ro_ok([3, 1, 2])\n' "" "20 40\nv=2 v=4 v=6\n1 4 9\nhi 0\n0 1 2\n5 4 3 1 1\n9 3 12 3 15\n5 4 3 1 1\n3 4 5\n40\n3 1 2\n4112233\n28\n"
# step 172: リークガード（反復してもメモリが平坦であること: [int]・(int, int)・[[int]]・[(int, [int])]）
one_leak_test $'def main() -> int:\n    s = 0\n    for i in 0..2000:\n        a = [j % 17 for j in 0..200]\n        b = a.sorted_by(x => (x, -x))\n        c = a.sorted_with(_1 > _2)\n        d = a.filter(_ < 10).map(x => (x, x + 1))\n        a.sort_by(-_)\n        s += b[0] + c[0] + d[0][0] + a[0]\n    << s\n    return 0\n' "64000" 262144
one_leak_test $'def main() -> int:\n    s = 0\n    for i in 0..4000:\n        a = [[k for k in 0..100] for j in 0..100]\n        a.sort_by(-_.len)\n        a.sort_with(_1.len < _2.len)\n        s += a[0][1]\n    << s\n    return 0\n' "4000" 262144
one_leak_test $'def main() -> int:\n    s = 0\n    for i in 0..4000:\n        a = [(j, [k for k in 0..100]) for j in 0..100]\n        a.sort_by(-_[0])\n        a.sort_with(_1[0] < _2[0])\n        s += a[0][0] + a[99][1][2]\n    << s\n    return 0\n' "8000" 262144
# step 172 レビュー指摘の回帰 I/O テスト（P2-1 値独立性・P2-2 前方参照・P2-4 空配列・P3-5 前方参照 __lt__・P3-6 map 期待型伝播）
one_io_test $'def mk_dicts() -> [Dict<str, int>]:\n    return [1, 2].map(x => {})\ndef main() -> int:\n    g = [[1, 2, 3], [4], [5, 6]]\n    g.sort_by(_.len)\n    g[0][0] = 99\n    << g[0][0] g[1].len g[2].len\n    tp = [(3, [10, 20]), (1, [30]), (2, [40, 50, 60])]\n    tp.sort_with(_1[0] < _2[0])\n    tp[0][1][0] = 77\n    << tp[0][0] tp[0][1][0] tp[2][0] tp[2][1].len\n    << [3, 1, 2].sorted_with(fwd_gt)\n    << [1, 2, 3, 4].filter(fwd_even)\n    << [1, 2, 3].filter(fwd_ov)\n    << first_true(0..10, fwd_ge5) last_true(0..10, fwd_le5)\n    << [3, 1, 2].sorted_by(fwd_neg)\n    a = []\n    n = a.len\n    a.append("ok")\n    << n a[0]\n    b = []\n    c = b.map(x => x + 1)\n    b.append(10)\n    << c.len b[0]\n    << [3, 1, 2].sorted_by(x => GoodLt(x))\n    ds: [Dict<str, int>] = [1, 2].map(x => {})\n    ds[0]["k"] = 42\n    ds2 = mk_dicts()\n    ds2[1]["m"] = 7\n    fs: [fn(str) -> int] = [1, 2].map(k => (s => s.len + k))\n    infs: [inf] = [1, 2].map(x => x)\n    << ds[0]["k"] ds2[1]["m"] fs[0]("hi") fs[1]("abc") infs[0] infs[1]\n    return 0\ndef fwd_gt(a: int, b: int):\n    return a > b\ndef fwd_even(x: int):\n    return x % 2 == 0\ndef fwd_ov(x: int):\n    return x > 1\ndef fwd_ov(x: str):\n    return x.len > 1\ndef fwd_ge5(x: int):\n    return x >= 5\ndef fwd_le5(x: int):\n    return x <= 5\ndef fwd_neg(x: int):\n    return -x\nclass GoodLt {\n    x: int;\n    def __init__(self, x: int) { self.x = x; }\n    def __lt__(self, o: GoodLt) { return self.x < o.x; }\n}\n' "" "99 2 3\n1 77 3 2\n3 2 1\n2 4\n2 3\n5 5\n3 2 1\n0 ok\n0 10\n1 2 3\n42 7 3 5 1 2\n"
# step 172: NASM 変換ガード
one_nasm_test $'a = [3, 1, 4, 1, 5]\nb = a.sorted_by(-_)\nc = a.sorted_with(_1 > _2)\na.sort_by(-_)\n<< b[0] c[0] a[0] a.min_by(-_) a.max_by(-_)\n<< a.any(_ > 4) a.all(_ > 0) a.count_if(_ == 1) a.find_if(_ == 4)\n<< a.filter(_ > 2).map(_ * 2)\n<< first_true(0..10, _ * _ >= 50) last_true(0..=10, _ * _ <= 50)\n'

# step 173: タプル非ヒープ化 step 2（関数境界のインライン受け渡し）
# 6引数インラインタプル＋4成分戻り・引数再代入の独立性・5引数メソッド（2/3/4成分、int/inf/bool）・
# 0引数メソッド括弧なし・終了時ドロップ付き3成分戻り（奇数ワード整列）・所有インスタンス解放前のフィールド戻り
one_io_test $'class Box {\n    t: (int, int);\n    def __init__(self, t: (int, int)) { self.t = t; }\n    def get_t(self) -> (int, int) { return self.t; }\n    def take5(self, a: (int, int), b: (int, int, int), c: (int, int, int, int), d: (int, bool), e: (inf, int)) -> (int, int, int, int) {\n        flag = 0;\n        if (d[1]) { flag = 1; }\n        return (a[0] + b[0] + c[0], a[1] + b[1] + c[1], b[2] + c[2] + flag, c[3] + int(e[0]) + e[1]);\n    }\n}\ndef take6(a: (int, int), b: (int, int), c: (int, int), d: (int, int), e: (int, int), f: (int, int)) -> (int, int, int, int) {\n    a = (999, 999);\n    return (a[0] - 999 + b[0] + c[0], d[0] + e[0] + f[0], b[1] + c[1] + d[1], e[1] + f[1]);\n}\ndef ret3_drops(x: int) -> (int, int, int) {\n    tmp = [1, 2, 3, 4, 5];\n    b = Box((x, x + 10));\n    if (x == 1) { return (b.t[0], b.t[1], tmp.sum()); }\n    return (b.get_t()[0], b.get_t()[1], tmp.len);\n}\ndef ret2_field(x: int) -> (int, int) {\n    b = Box((x, x * 2));\n    return b.t;\n}\ndef main() {\n    x = (1, 2);\n    r4 = take6(x, (3, 4), (5, 6), (7, 8), (9, 10), (11, 12));\n    print(x, r4);\n    bx = Box((10, 20));\n    print(bx.get_t);\n    m4 = bx.take5((1, 2), (3, 4, 5), (6, 7, 8, 9), (0, true), (INF, 1));\n    print(m4[0], m4[1], m4[2], m4[3] == 10 + int(INF));\n    print(ret3_drops(1), ret3_drops(2));\n    print(ret2_field(21));\n    return 0;\n}\n' "" "(1, 2) (8, 27, 18, 22)\n(10, 20)\n10 13 14 true\n(1, 11, 15) (2, 12, 5)\n(21, 42)\n"
# step 173: クロージャ捕捉・SegTree・Heap/Deque 矢印演算子・0引数 pop/peek・memo def・&param・未注釈再帰・非インラインタプル
one_io_test $'def make_closure(p: (int, int)) -> fn() -> (int, int) {\n    f: fn() -> (int, int) = () => p;\n    p = (99, 99);\n    return f;\n}\ndef rec_unannot(n: int) {\n    if (n > 0) { return rec_unannot(n - 1); }\n    return (7, 8);\n}\nmemo def fib_pair(p: (int, int)) -> (int, int) {\n    a, b = p;\n    if (a <= 0) { return (0, b); }\n    r = fib_pair((a - 1, b));\n    return (r[0] + 1, r[1] + a);\n}\ndef addr_param(p: (int, int)) -> int {\n    q = &p;\n    return (*q)[0] + (*q)[1];\n}\ndef non_inline(a: (int, str), b: (int, int, int, int, int)) -> (int, str) {\n    return (a[0] + b[4], a[1]);\n}\ndef main() {\n    cf = make_closure((42, 43));\n    print(cf());\n    print(rec_unannot(5));\n    pq = Heap<(int, int)>();\n    pq <- (5, 1);\n    pq <- (2, 3);\n    pq <- (4, 2);\n    print(pq.peek);\n    p1: (int, int) = (0, 0);\n    p1 <- pq;\n    print(p1, pq.pop, pq.pop());\n    dq = Deque<(int, int)>(() => (0, 0));\n    dq <- (1, 10);\n    (2, 20) -> dq;\n    p2: (int, int) = (0, 0);\n    dq -> p2;\n    p3: (int, int) = (0, 0);\n    p3 <- dq;\n    print(p2, p3);\n    print(fib_pair((5, 100)), fib_pair((5, 100)));\n    print(addr_param((13, 29)));\n    seg = SegTree([(1, 2), (3, 4), (5, 6)], (0, 0), (a, b) => (a[0] + b[0], a[1] + b[1]));\n    print(seg.all_prod, seg.prod(0, 2));\n    print(non_inline((10, "ok"), (1, 2, 3, 4, 5)));\n    return 0;\n}\n' "" "(42, 43)\n(7, 8)\n(2, 3)\n(2, 3) (4, 2) (5, 1)\n(1, 10) (2, 20)\n(5, 115) (5, 115)\n42\n(9, 12) (4, 6)\n(15, ok)\n"
# step 173: リークガード（Heap push/pop・3成分ドロップ戻り・グローバル再代入・min 分解・クロージャ）
one_leak_test $'def mk(x: int) -> (int, int) { return (x, x + 1); }\ndef ret3_drops(x: int) -> (int, int, int) { a = [1, 2, 3]; return (x, x + 1, a.len); }\ng: (int, int) = (0, 0);\ndef main() {\n    pq = Heap<(int, int)>();\n    f: fn((int, int), (int, int)) -> (int, int) = (x, y) => (x[0] + y[0], x[1] + y[1]);\n    s = 0;\n    for i in 0..50000 {\n        pq.push((i, i + 1));\n        d, v = pq.pop();\n        r = ret3_drops(d);\n        a, b = min(mk(i), mk(i + 1));\n        g = mk(i);\n        q = f((d, v), (1, 2));\n        s = s + v + r[2] + a + b + g[0] + q[0] + q[1];\n    }\n    print(s);\n    return 0;\n}\n' "7500300000" 65536
# step 173: タプル確保カウンタ回帰ガード（Heap push/pop・通常関数・ラムダ。step 242 で全カテゴリの確保ゼロを確認）
if [ "$BACKEND" = "asm" ]; then
    cat <<'SPEOF' > tcnt173.sp
def add_p(a: (int, int), b: (int, int)) -> (int, int) { return (a[0] + b[0], a[1] + b[1]); }
def main() {
    pq = Heap<(int, int)>();
    f: fn((int, int), (int, int)) -> (int, int) = (x, y) => (x[0] + y[0], x[1] + y[1]);
    s = 0;
    for i in 0..200 {
        pq.push((i, i + 1));
        d, v = pq.pop();
        r = f(add_p((d, v), (1, 2)), (3, 4));
        s = s + r[0] + r[1];
    }
    print(s);
    return 0;
}
SPEOF
    SPELL_COUNT_TUPLE_ALLOCS=1 "$SPELL" -S -o tcnt173 tcnt173.sp && cc -o tcnt173 tcnt173.s funcs.o
    out=$(./tcnt173 2> tcnt173.err)
    if [ "$out" != "42000" ] || [ "$(grep -cE '^spell tuple allocs: [a-z_]+=0$' tcnt173.err)" -ne 11 ]; then
        echo "tuple alloc count test failed: out=$out"
        cat tcnt173.err
        fail_count=$((fail_count+1))
    fi
    n=$((n+1))
    rm -f tcnt173.sp tcnt173.s tcnt173 tcnt173.err
fi
# step 242: 左辺の値を右辺の副作用より先に退避し、同距離では第2成分で比較する。
one_io_test 'g = (0, 0);
def right() -> (int, int) { g = (9, 9); return (0, 1); }
def main() {
    if g < right() { print(g); }
    if (0, 1) <= (0, 1) || (0, 0) < (0, 0) { print(42); }
    q = Heap<(int, int)>();
    p = (-1, 5);
    q.push(p);
    p = (9, 9);
    q.push((-1, -5));
    q.push((0, -9));
    print(q.peek(), q.pop(), q.pop(), q.pop(), p);
    q.push((-2, -3));
    print(q.pop());
}' "" "(9, 9)\n42\n(-1, -5) (-1, -5) (-1, 5) (0, -9) (9, 9)\n(-2, -3)\n"

# step 173: NASM 変換ガード（インラインタプル関数境界・Heap・SegTree・ドロップ付き3成分戻り）
one_nasm_test $'def f3(a: (int, int), b: (int, int, int)) -> (int, int, int) {\n    t = [1, 2];\n    return (a[0] + b[0], a[1] + b[1], b[2] + t.len);\n}\ndef main() {\n    pq = Heap<(int, int)>();\n    pq.push((2, 1));\n    d, v = pq.pop();\n    seg = SegTree([(d, v), (3, 4)], (0, 0), (x, y) => (x[0] + y[0], x[1] + y[1]));\n    r = f3(seg.all_prod, (1, 2, 3));\n    print(r);\n    return 0;\n}\n'
# step 173 レビュー指摘回帰 I/O（P1d 前方参照関数値返し・ラムダ経由・0引数メソッド・注釈付き再帰関数参照・箱入りタプル非誤検知）
one_io_test $'def show_nested(p) {\n    q: (int, int) = p[0];\n    s: str = p[1];\n    print(q, s);\n}\ndef rec_ok(n: int) -> (int, int) {\n    if (n > 0) {\n        f = rec_ok;\n        return f(n - 1);\n    }\n    return (1, 2);\n}\ndef main() {\n    f = get_f();\n    r: (int, int) = f(5);\n    g = () => get_f();\n    f2 = g();\n    c = Box();\n    f3 = c.get_f;\n    print(r, f2(10), f3(20), rec_ok(3));\n    show_nested(((3, 4), "ok"));\n    a = [];\n    n = a.len;\n    a.append((7, 8));\n    print(n, a[0]);\n    return 0;\n}\ndef mk(x: int) -> (int, int) { return (x, x + 1); }\ndef get_f() { return mk; }\nclass Box {\n    def get_f(self) { return mk; }\n}\n' "" "(5, 6) (10, 11) (20, 21) (1, 2)\n(3, 4) ok\n0 (7, 8)\n"
# step 173 レビュー指摘 P2 回帰リークガード（未注釈再帰ローカル・上書き・一時式・相互再帰中継・未注釈前方参照中継 f->g->h）
one_leak_test $'def rec_local(n: int) {\n    if (n > 0) {\n        x = rec_local(n - 1);\n        return x;\n    }\n    return (7, 8);\n}\ndef rec_temp(n: int) {\n    if (n > 0) {\n        return (rec_temp(n - 1)[0] + 1, 8);\n    }\n    return (7, 8);\n}\ndef mut_a(n: int) {\n    if (n > 0) {\n        x = mut_b(n - 1);\n        return x;\n    }\n    return (7, 8);\n}\ndef mut_b(n: int) {\n    y = mut_a(n);\n    return y;\n}\ndef main() {\n    s = 0;\n    for i in 0..100000 {\n        r1 = rec_local(8);\n        r2 = rec_temp(4);\n        r3 = mut_a(6);\n        s = s + r1[0] + r1[1] + r2[0] + r3[0];\n    }\n    print(s);\n    return 0;\n}\n' "3300000" 65536
one_leak_test $'def f(x: int) -> (int, int) { return g(x); }\ndef g(x: int) { return h(x); }\ndef h(x: int) { return (x, x + 1); }\ndef main() {\n    s = 0;\n    for i in 0..1000000 {\n        r = f(i);\n        s = s + r[0];\n    }\n    print(s);\n    return 0;\n}\n' "499999500000" 65536

# step 175: ArrayIter のスナップショット、書き戻し、解放
one_io_test "def main() { a = [[7], [8]]; it = a.__iter__(); a[0][0] = 9; print(it.__next__()[0]); it.__set_current__([11]); print(it.arr[0][0], a[0][0], it.__next__()[0]); }" "" "7\n11 9 8\n"
one_io_test "def make_iter() -> ArrayIter<int> { return ArrayIter([7, 8]); } def main() { it = make_iter(); print(it.__next__(), it.__next__(), it.__has_next__()); }" "" "7 8 false\n"
if [ "$BACKEND" = "asm" ]; then
    one_leak_test "def main() { a = [7; 100000]; s = 0; for i in 2000 { it = a.__iter__(); s += it.__next__(); it.__set_current__(9); } print(s); return 0; }" "14000" 65536
fi
# step 177: 桁境界、最小・最大 int、並び順、バイト列、結果の独立性
one_io_test $'def main() {\n    lo = -9223372036854775807 - 1;\n    hi = 9223372036854775807;\n    a = f"\\{{lo}\\} % {hi}";\n    print(a);\n    b = f"{0}{9}{10}{-99}:{100}:{-1000}";\n    print(b);\n    a[0] = "X";\n    print(a, f"\\{{lo}\\} % {hi}");\n    return 0;\n}\n' "" "{-9223372036854775808} % 9223372036854775807\n0910-99:100:-1000\nX-9223372036854775808} % 9223372036854775807 {-9223372036854775808} % 9223372036854775807\n"
one_io_test $'def main() { s = f"{1}\\0\\xff{2}"; print(s.len, s[1] == "\\0", s[2] == "\\xff", s[3]); return 0; }\n' "" "4 true true 2\n"
# step 177: 共有リテラルとゼロ表記の実行時の内容、および副作用付き補間の連結時点
one_io_test $'shared = "A";\ncalls = 0;\nclass Text {\n    def __str__(self) -> str { calls = calls * 10 + 1; return shared; }\n}\ndef change() -> int {\n    calls = calls * 10 + 2;\n    shared.__setitem__(0, "Z");\n    return 9;\n}\ndef main() {\n    t = Text();\n    print(f"{t}{1}{change()}{shared}", calls);\n    zero = (0).__str__();\n    zero.__setitem__(0, "Q");\n    print(f"A{0}{-12}");\n    return 0;\n}\n' "" "A19Z 12\nZQ-12\n"
one_nasm_test $'def main() {\n    i = 42;\n    print(f"{i} {-i}");\n    return 0;\n}\n'
# step 178: 先行引数の値の保存、引数再代入の独立性、終了時ドロップ付き戻り
one_io_test $'def take(p: (int, int), x: int) -> (int, int) { return (p[0], x); }\ndef adjust(x: int, p: (int, int, int, int)) -> (int, int, int, int) {\n    p = (p[0] + x, p[1], p[2], p[3]);\n    return p;\n}\ndef relay(p: (int, int, int, int)) -> (int, int, int, int) { return adjust(10, p); }\ndef relay_drop(p: (int, int, int, int)) -> (int, int, int, int) {\n    a = [2, 3];\n    return adjust(a.sum(), p);\n}\ndef main() {\n    p = (1, 2);\n    r = take(p, (p = (7, 8))[0]);\n    q = (1, 2, 3, 4);\n    print(r, p);\n    print(relay(q), relay_drop(q), q);\n    return 0;\n}\n' "" "(1, 7) (7, 8)\n(11, 2, 3, 4) (6, 2, 3, 4) (1, 2, 3, 4)\n"

# ラッパーの入口コピー1回と、呼び出し後の戻りレジスタ直返しを確認する
if [ "$BACKEND" = "asm" ]; then
    cat <<'SPEOF' > forward178.sp
def add(p: (int, int)) -> (int, int) { return (p[0] + 1, p[1] + 2); }
def relay(p: (int, int)) -> (int, int) { return add(p); }
def main() { print(relay((1, 2))); }
SPEOF
    if ! "$SPELL" -S -o forward178 forward178.sp || ! awk '
        /^spell_f_relay:$/ { relay = 1 }
        relay && /mov .*\[rsi \+ [08]\]/ { copied++ }
        relay && /lea rcx, \[rbp-/ { extra_copy = 1 }
        relay && /call spell_f_add$/ { called = 1; next }
        called && /mov.*\[rbp-/ { spilled = 1 }
        relay && /^ +ret$/ { found = called; exit }
        END { exit !(found && copied == 2 && !extra_copy && !spilled) }
    ' forward178.s; then
        echo "step 178: tuple forwarding assembly test failed"
        fail_count=$((fail_count+1))
    fi
    n=$((n+1))
    rm -f forward178.sp forward178.s
fi
# step 180: 条件の比較と短絡は左から一度ずつ評価する。値としての比較も確認する
one_io_test $'trace = 0;\ndef mark(x: int) -> int { trace = trace * 10 + x; return x; }\ndef main() {\n    i = -2;\n    while (i < 1 && (i != -1 || mark(1) == 1)) { i = i + 1; }\n    if ((mark(2) < mark(3) && mark(4) <= 4) || mark(9) == 0) {\n        if (mark(5) != 5 && mark(9) == 0) { return 1; }\n    } else { return 2; }\n    a = [10];\n    if (a?[2] != 10 || frac(1, 3) >= frac(1, 2)) { return 3; }\n    print(i, trace, i == 1, i < -2);\n    return 0;\n}\n' "" "1 12345 true false\n"

# step 180: 同じ比較でも条件では cmp/jcc、値では setcc を生成する
if [ "$BACKEND" = "asm" ]; then
    cat > branchchk.sp <<'SPEOF'
def branch_step180(x: int) -> int {
    if (x < 180) { return 7; }
    return 9;
}
def value_step180(x: int) -> bool { return x < 180; }
def main() { print(branch_step180(179), value_step180(179)); return 0; }
SPEOF
    if ! "$SPELL" -S -o branchchk branchchk.sp || ! awk '
        /^spell_f_branch_step180:$/ { fn = "branch" }
        /^spell_f_value_step180:$/ { fn = "value" }
        /^[.]global / { fn = "" }
        fn == "branch" && prev ~ /cmp rax, 180$/ && $1 == "jge" { branch = 1 }
        fn == "value" && prev ~ /cmp rax, 180$/ && $1 == "setl" { value = 1 }
        { prev = $0 }
        END { exit !(branch && value) }
    ' branchchk.s; then
        echo "step 180 branch code generation test failed"
        fail_count=$((fail_count+1))
    fi
    n=$((n+1))
    rm -f branchchk.sp branchchk.s
fi

# step 182: 切り下げ、広いマスク、除数 1 でも左辺を一度ずつ評価することを確認
pow2_divmod_src=$(cat <<'SPEOF'
calls = 0;
def mark(x: int) -> int { calls += 1; return x; }
def pow2_edges(x: int) {
    print(x / 2, x % 2, x / 256, x % 256);
    print(x % 2147483648, x % 4294967296, x % 8589934592);
    print(x / 4611686018427387904, x % 4611686018427387904);
    print(mark(x) / 1, mark(x) % 1, calls);
}
class Custom {
    def __div__(self, n: int) -> int { return n + 10; }
    def __mod__(self, n: int) -> int { return n + 20; }
}
def main() {
    pow2_edges(-257);
    pow2_edges(257);
    low = -9223372036854775807 - 1;
    pow2_edges(low);
    x = 257;
    d = 3;
    c = Custom();
    print(x / -2, x % -2, x / d, x % d, c / 2, c % 2);
}
SPEOF
)
one_io_test "$pow2_divmod_src" "" "-129 1 -2 255\n2147483391 4294967039 8589934335\n-1 4611686018427387647\n-257 0 2\n128 1 1 1\n257 257 257\n0 257\n257 0 4\n-4611686018427387904 0 -36028797018963968 0\n0 0 0\n-2 0\n-9223372036854775808 0 6\n-129 -1 85 2 12 22\n"

if [ "$BACKEND" = "asm" ]; then
    printf '%s\n' "$pow2_divmod_src" > pow2_divmod.sp
    if ! "$SPELL" -S -o pow2_divmod pow2_divmod.sp || ! awk '
        /^spell_f_pow2_edges:$/ { fn = 1; found = 1 }
        /^[.]global / { fn = 0 }
        fn && $1 == "idiv" { slow = 1 }
        END { exit !(found && !slow) }
    ' pow2_divmod.s; then
        echo "step 182 power-of-two divmod code generation test failed"
        fail_count=$((fail_count+1))
    fi
    n=$((n+1))
    rm -f pow2_divmod.sp pow2_divmod.s
fi

# step 174: グローバルの同時代入・引数評価順、箱が必要なアドレス取得、推移的捕捉
one_io_test $'class Box<T> {\n    head: int;\n    value: T;\n    tail: int;\n    def __init__(self, v: T) { self.head = 10; self.value = v; self.tail = 20; }\n    def set(self, v: T) { self.value = v; }\n    def get(self) -> T { return self.value; }\n}\ndef make(p: (int, int), i: int) -> fn() -> fn() -> int {\n    return () => () => p[0] + i;\n}\ndef take(p: (int, int), n: int) -> (int, int) { return (p[0], n); }\ng = (1, 2)\nh = (3, 4)\ng, h = h, g\nprint(g, h)\nprint(take(g, (g = (5, 6))[0]))\nb = Box((1, 2, 3, 4))\nold = b.get()\nb.set((5, 6, 7, 8))\nprint(b.head, old, b.get(), b.tail)\nf = make((40, 99), 2)\nprint(f()())\n' "" "(3, 4) (1, 2)\n(3, 5)\n10 (1, 2, 3, 4) (5, 6, 7, 8) 20\n42\n"
one_io_test $'def forward() -> int { return later[0]; }\nclass B {\n    head: int;\n    value: (int, int);\n    tail: int;\n    def __init__(self) { self.head = 10; self.value = (1, 2); self.tail = 20; }\n}\ndef capture() -> int:\n    t = (4, 5)\n    f = () -> int =>:\n        ptr = &t\n        t = (6, 7)\n        return (*ptr)[0] * 10 + t[0]\n    return f()\nlater = (41, 42)\ng = (1, 2)\np = &g\ng = (3, 4)\nb = B()\nq = &b.value\nb.value = (3, 4)\nprint(forward(), (*p)[0], g[0], (*q)[0], b.value[0], capture())\n' "" "41 1 3 1 3 46\n"

# step 174: トップレベルの SegTree 合成とタプル捕捉の確保カウンタ
if [ "$BACKEND" = "asm" ]; then
    cat <<'SPEOF' > tcnt174.sp
def compose(f: (int, int), g: (int, int)) -> (int, int) {
    return (g[0] * f[0], g[0] * f[1] + g[1]);
}
def make_pair(p: (int, int)) -> fn() -> (int, int) {
    return () => p;
}
def local_field(p: (int, int)) -> (int, int) {
    tree = SegTree(1, p, compose);
    return tree.e;
}
seg = SegTree([(2, 1), (3, 4)], (1, 0), compose)
f = (0, 0)
for i in 10 {
    seg.set(0, (i, i + 1));
    f = seg.prod(0, 2);
}
get = make_pair(f)
print(local_field(get()))
SPEOF
    if ! SPELL_COUNT_TUPLE_ALLOCS=1 "$SPELL" -S -o tcnt174 tcnt174.sp ||
            ! cc -o tcnt174 tcnt174.s funcs.o ||
            ! out=$(./tcnt174 2> tcnt174.err) ||
            [ "$out" != "(27, 34)" ] ||
            ! grep -qx 'spell tuple allocs: boxed_store=0' tcnt174.err ||
            ! grep -qx 'spell tuple allocs: capture_copy=0' tcnt174.err; then
        echo "step 174: tuple allocation test failed"
        fail_count=$((fail_count+1))
    fi
    n=$((n+1))
    rm -f tcnt174.sp tcnt174.s tcnt174 tcnt174.err
fi

# step 184: 負添え字、要素格納後の区間和、バイト読み出し、インラインタプル
one_io_test $'def main() {\n    i = -2;\n    a = [10, 20, 30];\n    print(a[i], a.sum(0..3));\n    a[i] += 5;\n    a[i + 1] = 40;\n    print(a[i], a.sum(0..3));\n    bytes: [char] = [128, 255];\n    bytes[i] = 250;\n    print(bytes[i], bytes[i + 1]);\n    pairs = [(1, 2), (3, 4)];\n    p = pairs[i];\n    pairs[i] = (5, 6);\n    print(p, pairs[i]);\n    return 0;\n}\n' "" "20 60\n25 75\n250 255\n(1, 2) (5, 6)\n"

# 一般式の添え字では配列式から先に一度ずつ評価する
one_io_test $'trace = 0;\ndef base() -> [int] { trace = trace * 10 + 1; return [10, 20]; }\ndef index() -> int { trace = trace * 10 + 2; return -1; }\ndef main() { print(base()[index()], trace); return 0; }\n' "" "20 12\n"

if [ "$BACKEND" = "asm" ]; then
    cat <<'SPEOF' > index184.sp
def read_step184(ro a: [int], i: int) -> int { return a[i]; }
def main() { print(read_step184([10, 20], -1)); return 0; }
SPEOF
    if ! "$SPELL" -S -o index184 index184.sp || ! awk '
        /^spell_f_read_step184:$/ { fn = 1 }
        /^[.]global / { fn = 0 }
        fn && /mov rdi, (r(bx|1[2-5])|\[rbp-[0-9]+\])$/ { direct = 1 }
        fn && /mov rdi, rax$|imul rdi, 8$/ { old = 1 }
        fn && /mov rax, \[rax\+rdi\*8\]$/ { scaled = 1 }
        END { exit !(direct && scaled && !old) }
    ' index184.s; then
        echo "step 184 index code generation test failed"
        fail_count=$((fail_count+1))
    fi
    n=$((n+1))
    rm -f index184.sp index184.s
fi

# step 185: 1バイト比較の両演算・両順序、負添字、評価順と評価回数
if [ "$BACKEND" = "asm" ]; then
    cat <<'SPEOF' > char185.sp
trace = 0
def text() -> str:
    trace = trace * 10 + 1
    return "ab\xff\0"
def index(i: int) -> int:
    trace = trace * 10 + 2
    return i
def main():
    print(text()[index(0)] == "a", "\xff" == text()[index(-2)])
    print(text()[index(-1)] != "b", "\0" != text()[index(-1)])
    print(trace)
SPEOF
    if ! compile_spell char185_prog char185.sp ||
            ! out=$(./char185_prog) ||
            [ "$out" != $'true true\ntrue false\n12121212' ] ||
            [ "$(grep -c 'cmp byte ptr \[rax+rdi\],' char185_prog.s)" -ne 4 ] ||
            grep -qE 'class\$str\.__(getitem|eq|ne)__|spell_f___ensure_char_strs' char185_prog.s; then
        echo "step 185 string comparison fusion test failed"
        fail_count=$((fail_count+1))
    fi
    n=$((n+1))
    rm -f char185.sp char185_prog.s char185_prog
fi

one_runtime_error_test $'def check(s: str, i: int) -> bool { return s[i] == "a"; }\ndef main() { print(check("a", -2)); }\n' "添え字が範囲外"
one_runtime_error_test $'def check(s: str) -> bool { return "a" != s[0]; }\ndef main() { print(check("")); }\n' "添え字が範囲外"
one_debug_location_test $'def check(s: str, i: int) -> bool { return s[i] == "a"; }\ndef main() { print(check("a", 1)); }\n' "prelude.sp: 52行目"

if [ "$BACKEND" = "asm" ]; then
    # 利用者からキャッシュの初期化やエントリーの差し替えを観測できる。
    one_io_test $'def main() { s = "abc"; print(s[0] == "a", __char_strs_ready, __char_strs.len); __char_strs[97] = "x"; print(s[0] == "a", s[0] == "x"); }\n' "" "true true 256\nfalse true\n"
    # 明示メソッド呼び出しはキャッシュやリテラルへの別名を変更できる。
    one_io_test $'def main() { s = "abc"; a = s[0]; a.__setitem__(0, "x"); print(s[0] == "x"); }\n' "" "true\n"
    one_io_test $'def main() { s = "abc"; a = "x"; a._chars[0] = 97; print(s[0] == "x"); }\n' "" "true\n"
    # 利用者定義の添字と比較、および長さ1以外のリテラルは従来の呼び出し。
    one_io_test $'class Fake { def __getitem__(self, i: int) -> str { return "z"; } def __eq__(self, s: str) -> bool { return true; } }\ndef main() { f = Fake(); s = "abc"; print(f[99] == "z", f == "x", s[0] != "", "ab" == s[0]); }\n' "" "true true true false\n"
fi

# step 186: 負の被除数、0回、内側ループと continue をまたぐ外出し
step186_source=$(cat <<'SPEOF'
def sum_step186(v: int, n: int) -> int:
    s = 0
    i = 0
    while i < n:
        s = s + v % 7
        j = 0
        while j < 2:
            s = s + i % 3
            j += 1
            continue
        i += 1
        continue
    return s
def bump_step186(rw v: int):
    v += 1
def main():
    print(sum_step186(-9, 3), sum_step186(-9, 0))
    x = 1
    y = 1
    z = 1
    p = &z
    i = 0
    a = 0
    b = 0
    c = 0
    while i < 3:
        a = a + x % 7
        b = b + y % 7
        c = c + z % 7
        x += 1
        bump_step186(y)
        *p = z + 1
        i += 1
    print(a, b, c)
    d = 0
    while i < 0:
        c += x % d
    print(c)
SPEOF
)
one_io_test "$step186_source" "" "21 0\n6 6 6\n6\n"

if [ "$BACKEND" = "asm" ]; then
    printf '%s\n' "$step186_source" > loop186.sp
    # sum_step186 の二つの剰余はそれぞれ入口で評価し、加算は退避先を読む。
    if ! "$SPELL" -S -o loop186 loop186.sp || ! awk '
        /^spell_f_sum_step186:$/ { fn = 1 }
        /^[.]global / { fn = 0 }
        fn && /idiv rdi$/ { divs++ }
        fn && /add rax, \[rbp-[0-9]+\]$/ && divs { uses++ }
        fn && /[[:space:]]jge / && divs == tests + 1 { tests++ }
        END { exit !(divs == 2 && uses == 2 && tests == 2) }
    ' loop186.s; then
        echo "step 186 loop invariant code generation test failed"
        fail_count=$((fail_count+1))
    fi
    n=$((n+1))
    rm -f loop186.sp loop186.s
fi

# step 187: 受け手と引数を順に一度ずつ評価し、配列のコピー・借用と
# タプルの戻り値を持つ呼び出しは従来どおり扱う。
wrapper187=$(cat <<'SPEOF'
trace = 0;
class Forwarder {
    def value(self, a: int, b: int) -> int { return a * 10 + b; }
    def forward(self, a: int, b: int) -> int { return self.value(a, b); }
    def swapped(self, a: int, b: int) -> int { return self.value(b, a); }
    def change(self, a: [int]) -> int { a[0] = 9; return a[0]; }
    def copy_array(self, a: [int]) -> int { return self.change(a); }
    def update(self, rw a: [int]) { a[0] = 8; }
    def borrow_array(self, rw a: [int]) { self.update(a); }
    def pair(self) -> (int, int) { return (3, 4); }
    def tuple_result(self) -> (int, int) { return self.pair(); }
}
def receiver() -> Forwarder { trace = trace * 10 + 1; return Forwarder(); }
def digit(v: int) -> int { trace = trace * 10 + v; return v; }
def main() {
    print(receiver().forward(digit(2), digit(3)), trace);
    f = Forwarder();
    a = [1];
    print(f.swapped(2, 3), f.copy_array(a), a[0]);
    f.borrow_array(a);
    print(a[0], f.tuple_result());
    q = Deque<int>();
    q.push_back(4);
    q.push_front(3);
    h = Heap<int>();
    h.push(q.pop_back());
    h.push(q.pop_front());
    print(h.pop(), h.pop());
}
SPEOF
)
one_io_test "$wrapper187" "" "23 123\n32 9 1\n8 (3, 4)\n3 4\n"

if [ "$BACKEND" = "asm" ]; then
    printf '%s\n' "$wrapper187" > wrapper187.sp
    if ! "$SPELL" -S -o wrapper187 wrapper187.sp || ! awk '
        /^class[$]Forwarder[.]forward:$/ ||
        /^class[$]Deque[$]int[.](push_back|push_front|pop_back|pop_front):$/ ||
        /^class[$]Heap[$]int[.](push|pop):$/ { wrapper = 1 }
        /call class[$]Forwarder[.]value$/ { direct++ }
        /call class[$]Deque[$]int[.]__push_back__$/ { deque = 1 }
        /call class[$]Heap[$]int[.]__push_back__$/ { heap = 1 }
        /call class[$]Forwarder[.]swapped$/ { swapped = 1 }
        /call class[$]Forwarder[.]copy_array$/ { copy_array = 1 }
        /call class[$]Forwarder[.]borrow_array$/ { borrow_array = 1 }
        /call class[$]Forwarder[.]tuple_result$/ { tuple_result = 1 }
        END {
            exit !(!wrapper && direct == 2 && deque && heap && swapped &&
                   copy_array && borrow_array && tuple_result)
        }
    ' wrapper187.s; then
        echo "step 187 wrapper code generation test failed"
        fail_count=$((fail_count+1))
    fi
    n=$((n+1))
    rm -f wrapper187.sp wrapper187.s
fi

# step 188: 辞書順の各経路と、副作用や途中の代入を伴う比較の従来経路
compare188=$(cat <<'SPEOF'
calls = 0
def probe() -> int:
    calls += 1
    return calls
def compare_step188(a: Pos2, b: Pos2) -> bool:
    if a.x != b.x:
        return a.x < b.x
    return a.y < b.y
def effect_step188() -> bool:
    if probe() != 3:
        return probe() < 3
    return false
def mutate_step188(a: int, b: int) -> bool:
    if a != b:
        a = b + 1
        return a < b
    return false
def main():
    if !compare_step188(Pos2(-5, 9), Pos2(2, 1)): return 1
    if compare_step188(Pos2(2, 1), Pos2(-5, 9)): return 2
    if !compare_step188(Pos2(2, 1), Pos2(2, 9)): return 3
    if compare_step188(Pos2(2, 9), Pos2(2, 1)): return 4
    if !effect_step188(): return 5
    if mutate_step188(1, 2): return 6
    print(calls)
    return 0
SPEOF
)
one_io_test "$compare188" "" "2\n"

if [ "$BACKEND" = "asm" ]; then
    printf '%s\n' "$compare188" > compare188.sp
    if ! "$SPELL" -S -o compare188 compare188.sp || ! awk '
        /^spell_f_compare_step188:$/ { fn = 1 }
        /^[.]global / { fn = 0 }
        fn && $1 == "cmp" { comparisons++ }
        fn && prev == "je" && $1 == "setl" { reused = 1 }
        fn { prev = $1 }
        END { exit !(comparisons == 2 && reused) }
    ' compare188.s; then
        echo "step 188 comparison flag reuse test failed"
        fail_count=$((fail_count+1))
    fi
    n=$((n+1))
    rm -f compare188.sp compare188.s
fi

# step 189: 直接呼び出しと関数値呼び出しで引数レジスタの順を保つ。
one_io_test "def add189(a: int, b: int) -> int { return a + b; } def sub189(a: int, b: int, c: int, d: int, e: int, f: int) -> int { return f - a; } def main() { f = sub189; print(add189(9223372036854775807, 1), f(12, 2, 3, 4, 5, 7)); return 0; }" "" "-9223372036854775808 -5\n"

if [ "$BACKEND" = "asm" ]; then
    cat <<'SPEOF' > leaf189.sp
def add189(a: int, b: int) -> int { return a + b; }
def rw189(rw a: int, b: int) -> int { return a + b; }
def call189(a: int, b: int) -> int { return add189(a, b); }
def main() { x = 17; print(call189(1, 2), rw189(x, 5)); }
SPEOF
    if ! "$SPELL" -S -o leaf189 leaf189.sp ||
        ! "$SPELL" --debug -S -o leaf189_debug leaf189.sp ||
        ! cc -o leaf189 leaf189.s funcs.o ||
        ! leaf_output=$(./leaf189) || [ "$leaf_output" != "3 22" ] ||
        ! awk '
            /^[.]global / { fn = "" }
            /^spell_f_add189:$/ { fn = "add" }
            /^spell_f_rw189:$/ { fn = "rw" }
            /^spell_f_call189:$/ { fn = "call" }
            fn == "add" && /^[[:space:]]/ {
                if (FILENAME == "leaf189.s") {
                    lines++
                    if ($0 ~ /lea rax, \[rdi \+ rsi\]$/) lea = 1
                    if ($0 ~ /ret$/) ret = 1
                } else if ($0 ~ /push rbp$/) debug_frame = 1
            }
            FILENAME == "leaf189.s" && fn == "rw" && /push rbp$/ { rw_frame = 1 }
            FILENAME == "leaf189.s" && fn == "call" && /push rbp$/ { call_frame = 1 }
            END { exit !(lines == 2 && lea && ret && rw_frame && call_frame && debug_frame) }
        ' leaf189.s leaf189_debug.s; then
        echo "step 189 leaf frame code generation test failed"
        fail_count=$((fail_count+1))
    fi
    n=$((n+1))
    rm -f leaf189.sp leaf189.s leaf189_debug.s leaf189
fi

# step 191: 文字演算、コードの境界、従来の文字列連結。
one_io_test $'s = \'cab\'\nprint(\'a\' + 1, 1 + \'a\', \'c\' - 1, s[0] - \'a\', \'a\' - s[0])\nprint(\'a\' + \'b\', "ab" + "cd", "" + "ab", f"n={42}")\n' "" "b b b 2 -2\nab abcd ab n=42\n"
one_io_test "def main() { n = 9223372036854775807; print(chr(255) + 1 == chr(0), chr(0) - 1 == chr(255), chr(255) - chr(0), chr(0) - chr(255), chr(255) + n == chr(254), chr(0) - (-n - 1) == chr(0), 'a' + 256 == 'a'); }" "" "true true 255 -255 true true true\n"
one_io_test $'def offset() -> int { print(1); return 1; }\ndef letter() -> str { print(2); return \'c\'; }\nprint(offset() + letter())\nprint(letter() - offset())\n' "" "1\n2\nd\n2\n1\nb\n"
one_io_test $'s = "ab"\nt = s\ns[0] += 1\ns[1] -= 1\nprint(s, t, chr(97))\n' "" "ba ab a\n"
one_runtime_error_test "def main() { print('ab' + 1); }" "文字演算には長さ1の文字列が必要です"
one_runtime_error_test "def main() { s = 'ab'; print(1 + s); }" "文字演算には長さ1の文字列が必要です"
one_runtime_error_test "def main() { s = 'ab'; print(s - 1); }" "文字演算には長さ1の文字列が必要です"
one_runtime_error_test "def main() { print('ab' - 'a'); }" "文字演算には長さ1の文字列が必要です"
one_runtime_error_test "def main() { print('a' - 'ab'); }" "文字演算には長さ1の文字列が必要です"
one_runtime_error_test "def main() { print('' + 1); }" "文字演算には長さ1の文字列が必要です"
# step 190: リファレンスの例と、両方の分岐での評価順・書き込み先
one_io_test 'best: inf = INF
print(chmin(best, 7), best)
a = [4, 8]
print(chmax(a[0], 6), chmax(a[1], 6), a)' "" "true 7\ntrue false 6 8\n"
one_io_test 'trace = 0
def index() -> int { trace = trace * 10 + 1; return 0; }
def candidate() -> int { trace = trace * 10 + 2; return 3; }
class Box {
    value: int;
    def __init__(self) { self.value = 4; }
    def receiver(self) -> Box { trace = trace * 10 + 3; return self; }
}
def main() {
    a = [[8, 9]];
    print(chmin(a[index()][index()], candidate()), trace, a[0]);
    print(chmin(a[index()][index()], candidate()), trace, a[0]);
    b = Box();
    print(chmax(b.receiver().value, 7), trace, b.value);
    print(chmax(b.receiver().value, 6), trace, b.value);
    x = -INF;
    print(chmax(x, INF), chmin(x, 5), chmin(x, 5), x);
    v = [4, 6];
    print(v.sum(0..2), chmin(v[0], 1), v.sum(0..2));
    print(chmax(v[0], (v = [2, 3])[1]), v);
    y = 10;
    print(chmin(y, y = 5), y);
    ptr = &y;
    print(chmax(*ptr, 7), y);
}' "" "true 112 3 9\nfalse 112112 3 9\ntrue 1121123 7\nfalse 11211233 7\ntrue true false 5\n10 true 7\ntrue 3 3\ntrue 5\ntrue 7\n"
one_io_test 'def chmin(a: int, b: int) -> int { return a + b; } print(chmin(40, 2));' "" "42\n"

# step 197: 入れ子の配列は独立コピー、クラスは参照。分解と負の添え字も確認。
one_io_test 'class Box {
    n: int;
    def __init__(self, n: int) { self.n = n; }
}
def make(x: int) -> ([int], (bool, inf)) {
    return ([x, x + 1], (true, INF));
}
def take(t: (int, (([int], (bool, inf)), Box), (int, int))) {
    return t;
}
def main() {
    b = Box(7);
    child = make(10);
    t = (1, (child, b), (2, 3));
    child[0][0] = 99;
    u = take(t);
    u[1][0][0][1] = 88;
    b.n = 9;
    a = [t; 2];
    a[0][1][0][0][0] = 77;
    _, mid, last = a[0];
    print(child[0], t[1][0][0], u[1][0][0], mid[0][0], a[1][1][0][0]);
    print(t[1][1].n, u[1][1].n, mid[0][1], last);
    v = (make(40), 2);
    print(v[0][0], v[-1]);
}' "" "99 11 10 11 10 88 77 11 10 11\n9 9 (true, inf) (2, 3)\n40 41 2\n"

# 型不明の添え字、関数値、Heap の比較、Dict のハッシュと等値比較。
one_io_test 'def wrap(p: (int, int)) -> ((int, int), int) { return (p, 31); }
def get(x) { return x[0][1] + x[1]; }
def main() {
    q = Heap<((int, int), int)>();
    q.push(wrap((2, 11)));
    q.push(((1, 5), 12));
    q.push(((1, 5), 10));
    print(q.pop(), q.pop(), q.pop());
    f = () => wrap((6, 11));
    print(get(f()));
    d = {((1, 2), 3): 42};
    print(d[((1, 2), 3)]);
}' "" "((1, 5), 10) ((1, 5), 12) ((2, 11), 31)\n42\n42\n"

# 型不明の書き込み後は、現在の成分スロットが指す値を複製する。
one_io_test 'def replace(p, child) {
    p[0] = child;
    return 0;
}
def main() {
    t = ((1, 2), 3);
    replace(t, (6, 7));
    u = t;
    print(t, u);
}' "" "((6, 7), 3) ((6, 7), 3)\n"

# 左からの評価と、後続成分の副作用より前の格納。
one_io_test 'trace = 0
g = (1, 2)
def mark(n: int) -> int {
    trace = trace * 10 + n;
    g = (n, n);
    return n;
}
def main() {
    t = (g, ((mark(3), mark(4)), mark(5)));
    print(t, g, trace);
}' "" "((1, 2), ((3, 4), 5)) (5, 5) 345\n"

if [ "$BACKEND" = "asm" ]; then
    # 入れ子の箱と、その構造コピーに伴う箱の確保を数える。
    cat <<'SPEOF' > tcnt197.sp
def main() {
    s = 0;
    for i in 0..1000 {
        t = ((i, i + 1), 3);
        u = t;
        s += u[0][0] + u[0][1] + u[1];
    }
    print(s);
}
SPEOF
    if ! SPELL_COUNT_TUPLE_ALLOCS=1 "$SPELL" -S -o tcnt197 tcnt197.sp ||
        ! cc -o tcnt197 tcnt197.s funcs.o ||
        ! out=$(./tcnt197 2> tcnt197.err) ||
        [ "$out" != "1003000" ] ||
        ! grep -qx 'spell tuple allocs: literal=1000' tcnt197.err ||
        ! grep -qx 'spell tuple allocs: independent_copy=1000' tcnt197.err ||
        ! grep -qx 'spell tuple allocs: nested_copy=0' tcnt197.err ||
        ! awk -F= '{ total += $2 } END { exit !(total == 2000) }' tcnt197.err; then
        echo "step 197: tuple allocation test failed"
        fail_count=$((fail_count+1))
    fi
    n=$((n+1))
    rm -f tcnt197.sp tcnt197.s tcnt197 tcnt197.err

    # 一時の関数戻りと、複製・上書きされた所有配列を解放する。
    one_leak_test 'def child(n: int) -> ([int], int) { return ([n; 128], n); }
def main() {
    s = 0;
    t = (child(0), 0);
    for i in 0..100000 {
        t = (child(i), i);
        u = t;
        s += u[0][0][0] + u[1];
    }
    print(s);
}' "9999900000" 65536
fi
# step 198: 長さ・容量・NUL と、要素の独自比較を確認する。
one_io_test 'def main() {
    empty: [char] = [];
    other_empty: [char] = [];
    a: [char] = [255, 0, 65];
    b: [char] = [];
    b.append(255);
    b.append(0);
    b.append(65);
    short: [char] = [255, 0];
    print(empty == other_empty, empty == a, a == short, a == b);
    b[2] = 66;
    print(a.__eq__(b), a != b, a == a);
    s = "\xff\0A";
    t = "\xff\0B";
    print(s == "\xff\0A", s == t, s != t);
}' "" "true false false true\nfalse true true\ntrue false true\n"
one_io_test 'calls = 0;
class Parity {
    value: int;
    def __init__(self, value: int) { self.value = value; }
    def __ne__(self, other: Parity) -> bool {
        calls += 1;
        return self.value % 2 != other.value % 2;
    }
}
def main() {
    print([Parity(1), Parity(2)] == [Parity(3), Parity(4)]);
    print([Parity(1), Parity(2)] == [Parity(2), Parity(4)]);
    print(calls);
}' "" "true\nfalse\n3\n"
# step 207: 容量を無視し、負数と上位バイトを含む全要素を比較する。
one_io_test 'def memcmp() -> int { return 42; }
def main() {
    empty: [int] = [];
    other_empty: [int] = [];
    a = [-9223372036854775807 - 1, -1, 7];
    b: [int] = [];
    b.append(a[0]);
    b.append(a[1]);
    b.append(a[2]);
    print(empty == other_empty, empty == a, a == [-1], a == b);
    b[2] = 7 + (1 << 40);
    print(a.__eq__(b), a != b, a == a, memcmp());
}' "" "true false false true\nfalse true true 42\n"
# step 202: 空・長さ超過・最初の一致・バイト添字・埋め込み NUL。
one_io_test 'def main() {
    print("".find(""), "".find("x"), "a".find("ab"), "abc".find(""));
    print("banana".find("a"), "banana".find("q"), "banana".find("ana"));
    print("ababab".find("abab"), "aaaab".find("aaab"), "abc".find("bc"));
    print("abc".find("abc"), "abc".find("bd"));
    s = "a\0\xff\0z";
    print(s.find("\0"), s.find("\xff"), s.find("\0z"), s.find("\xff\0"), s.find("\0x"));
    print("日本語".find("本"), s.contains("\0z"), "\xff\0" in s, "" in "", "ax" in s);
}' "" "0 -1 -1 0\n1 -1 1\n0 1 1\n0 -1\n1 2 3 2 -1\n3 true true true false\n"
one_io_test 'class Finder {
    def find(self, t: str) -> int { return t.len + 40; }
}
def memchr() -> int { return 3; }
def memmem() -> int { return 5; }
def main() {
    s = "abba";
    t = s;
    s[0] = "c";
    print(s.find("a"), t.find("a"), s.find("cb"), t.find("cb"), s.find(s));
    print(Finder().find("ab"), memchr(), memmem());
}' "" "3 0 0 -1 0\n42 3 5\n"

# step 208: バイト値と置換結果の独立性、長さによる実行時の経路選択。
one_io_test 'def main() {
    s = "\xff\0\0a\xff";
    r = s.replace("\0", "\xff");
    t = s.replace("\xff", "\0");
    print(r == "\xff\xff\xffa\xff", t == "\0\0\0a\0", s == "\xff\0\0a\xff");
    r[0] = "x";
    print(s == "\xff\0\0a\xff", r == "x\xff\xffa\xff");
    print("aaa".replace("a", "a"), "".replace("a", "b").len);
    for old in ["a", "aa", ""] {
        for new in ["b", "xy", ""] {
            print("aaa".replace(old, new));
        }
    }
}' "" "true true true\ntrue true\naaa 0\nbbb\nxyxyxy\n\nba\nxya\na\nbababab\nxyaxyaxyaxy\naaa\n"

# step 200: 回数式は反復前に1回評価し、continue 後も次の値を束縛する。
# 負・ゼロ回と通常終了では else を実行し、break では飛ばす。
one_io_test 'calls = 0
def count(n: int) -> int {
    calls = calls + 1;
    return n;
}
def run(n: int, stop: int) {
    for i in count(n):
        if i == stop: break
        if i == 1: continue
        print(i)
    else:
        print(99)
}
run(-1, 9)
run(0, 9)
run(4, 9)
run(4, 2)
print(calls)' "" "99\n99\n0\n2\n3\n99\n0\n4\n"

# 上端を取り出した配列が本体で短くなる場合は添え字の検査を残す。
one_rangeproof_test "def main() { a = [1, 2, 3]; for i in a.len { a = [4]; print(a[i]); } return 0; }" "main" 1

# 単純な整数反復の比較はカウンタと上端の比較1つ。
if [ "$BACKEND" = "asm" ]; then
    printf '%s\n' 'def sum(n: int) -> int { s = 0; for i in n { s = s + i; } return s; } def main() { return sum(3); }' > intforchk.sp
    if ! "$SPELL" -S -o intforchk intforchk.sp ||
            ! awk '
                /^spell_f_sum:/ { in_sum = 1; next }
                in_sum && /^[^[:space:].]/ { in_sum = 0 }
                in_sum && /^[[:space:]]+cmp[[:space:]]/ { comparisons++ }
                END { exit comparisons != 1 }
            ' intforchk.s; then
        echo "step 200: integer for comparison count test failed"
        fail_count=$((fail_count+1))
    fi
    n=$((n+1))
    rm -f intforchk.sp intforchk.s
fi

# step 205: if の副作用、戻り値と、ループ脱出時のスコープ解放を確認する。
one_io_test "$(cat test_if_merge.sp)" "" "2 1 2 92133\n9 0\n"

if [ "$BACKEND" = "asm" ]; then
    if ! "$SPELL" -S -o ifmergechk test_if_merge.sp || ! awk '
        /^spell_f_trim205:$/ { fn = "trim" }
        /^spell_f_loop205:$/ { fn = "loop" }
        /^[.]global / { fn = "" }
        fn == "trim" && $1 == "call" { calls++ }
        fn == "trim" && ($1 == "jmp" || ($0 ~ /mov rax, 0$/)) { extra++ }
        fn == "loop" && $1 == "jmp" { loop_jumps++ }
        END { exit !(calls == 4 && !extra && loop_jumps == 3) }
    ' ifmergechk.s; then
        echo "step 205: if merge assembly test failed"
        fail_count=$((fail_count+1))
    fi
    n=$((n+1))
    rm -f ifmergechk.s
fi

# step 204: 負添え字の比較・格納、偽側、構築済み区間和キャッシュ。
one_io_test 'def update(rw a: [int], i: int, v: int) {
    if v > a[i] { a[i] = v; } else { print(99); }
}
def main() {
    a = [1, 2, 3];
    print(a.sum(0..3));
    update(a, -1, 10);
    print(a.sum(0..3));
    update(a, -1, 7);
    print(a.sum(0..3));
}' "" "6\n13\n99\n13\n"
# 比較の右側に添え字が来る形、比較相手と右辺が異なる形、[char] の隣接バイト保護。
one_io_test 'def update_min(rw a: [int], i: int, v: int) {
    if v < a[i] { a[i] = v; } else { print(88); }
}
def main() {
    a = [10, 20, 30];
    print(a.sum(0..3));
    update_min(a, -1, 5);
    print(a.sum(0..3));
    update_min(a, -1, 7);
    print(a.sum(0..3));
    i = -2;
    w = 42;
    if a[i] == 20 { a[i] = w; }
    if 10 == a[0] { a[0] = 99; }
    print(a);
}' "" "60\n35\n88\n35\n99 42 5\n"
one_io_test 'def main() {
    a: [char] = [128, 255, 130];
    i = -3;
    v = 250;
    if a[i] < v { a[i] = v; }
    if v > a[i + 1] { a[i + 1] = v; }
    u = 129;
    if u < a[-2] { a[-2] = u; }
    if 130 == a[-1] { a[-1] = 200; }
    print(a[0], a[1], a[2]);
}' "" "250 129 200\n"
# 大域配列・大域添え字・rw 添え字・負添え字そのものの格納・idx_trusted 経路。
one_io_test 'ga = [5, 6, 7];
gi = -1;
gv = 2;
def rw_upd(rw a: [int], rw i: int, rw v: int) {
    if v < a[i] { a[i] = v; }
}
def main() {
    if gv < ga[gi] { ga[gi] = gv; }
    if 5 == ga[0] { ga[0] = 1; }
    rw_upd(ga, gi, gv);
    i = -1;
    if i < ga[i] { ga[i] = i; }
    print(ga);
    b = [3, 1, 4, 2];
    for k in 0..b.len {
        if 3 > b[k] { b[k] = 3; }
    }
    print(b);
}' "" "1 6 -1\n3 3 4 3\n"
# 右辺の呼び出しで配列が伸びると、負添え字の格納先も変わる。
one_io_test 'def grow(rw a: [int]) -> int { a.append(7); return 9; }
def main() {
    a = [1, 2];
    i = -1;
    if 8 > a[i] { a[i] = grow(a); }
    print(a);
    i = 0;
    if 8 > a[i] { i = 1; a[i] = 6; }
    print(a);
    if 8 > a[i] { a[0] = 4; }
    print(a);
}' "" "1 2 9\n1 6 9\n4 6 9\n"
one_runtime_error_test 'def touch(rw a: [int], i: int, v: int) { if v > a[i] { a[i] = v; } } def main() { a = [1]; touch(a, -2, 9); }' "添え字が範囲外"
one_debug_location_test $'def main() {\n    a = [1]; i = -2; if args().len > 999 { i = 0; }; v = 9;\n    if v > a[i] {\n        a[i] = v;\n    }\n}' "（dtmp.sp: 3行目）"

if [ "$BACKEND" = "asm" ]; then
    cat <<'SPEOF' > index204.sp
def update_max(rw a: [int], i: int, v: int) {
    if v > a[i] { a[i] = v; }
}
def update_min(rw a: [int], i: int, v: int) {
    if v < a[i] { a[i] = v; }
}
def clamp_trusted(rw a: [int], v: int) {
    for i in 0..a.len {
        if v > a[i] { a[i] = v; }
    }
}
def main() {
    a = [1, 2];
    update_max(a, -1, 9);
    update_min(a, -2, 0);
    clamp_trusted(a, 5);
    print(a);
}
SPEOF
    if ! "$SPELL" -S -o index204 index204.sp || ! awk '
        /^spell_f_update_max:$/ { fn = "max"; next }
        /^spell_f_update_min:$/ { fn = "min"; next }
        /^spell_f_clamp_trusted:$/ { fn = "trust"; next }
        /^[.]global / { fn = "" }
        fn == "max" && /jae __rt_spell_index_error$/ { max_checks++ }
        fn == "max" && /lea rax, \[rax\+rdi\*8\]$/ { max_addrs++ }
        fn == "max" && /cmp qword ptr \[rax\], rdi$/ { max_reads++ }
        fn == "max" && /mov \[rax\], rdi$/ { max_stores++ }
        fn == "min" && /jae __rt_spell_index_error$/ { min_checks++ }
        fn == "min" && /lea rax, \[rax\+rdi\*8\]$/ { min_addrs++ }
        fn == "min" && /cmp rsi, qword ptr \[rax\]$/ { min_reads++ }
        fn == "min" && /mov \[rax\], rdi$/ { min_stores++ }
        fn == "trust" && /__rt_spell_index_error/ { trust_checks++ }
        fn == "trust" && /lea rax, \[rax\+rdi\*8\]$/ { trust_addrs++ }
        fn == "trust" && /cmp qword ptr \[rax\], rdi$/ { trust_reads++ }
        fn == "trust" && /mov \[rax\], rdi$/ { trust_stores++ }
        END {
            exit !(max_checks == 1 && max_addrs == 1 && max_reads == 1 && max_stores == 1 &&
                   min_checks == 1 && min_addrs == 1 && min_reads == 1 && min_stores == 1 &&
                   trust_checks == 0 && trust_addrs == 1 && trust_reads == 1 && trust_stores == 1)
        }
    ' index204.s; then
        echo "step 204 index address reuse test failed"
        fail_count=$((fail_count+1))
    fi
    n=$((n+1))
    rm -f index204.sp index204.s
fi

# step 206: 直接呼び出しと整数式への展開は、結果と生成形の両方を確認する。
if [ "$BACKEND" = "asm" ]; then
    cat > vcall206.sp <<'SPELL'
def subtract(a: int, b: int) -> int { return a - b; }
def divide(a: int, b: int) -> int { return a / b; }
class Callback<T> {
    op: fn(T, T) -> T;
    def __init__(self, op: fn(T, T) -> T) { self.op = op; }
}
def main() {
    def plus_one(a: int) -> int { return a + 1; }
    f = divide;
    g = subtract;
    box = Callback<int>(subtract);
    x = 9;
    print(f(-7, 3), g(x, x = 2), box.op(10, 4), plus_one(2));
}
SPELL
    if ! compile_spell vcall206 vcall206.sp ||
            [ "$(./vcall206)" != "-3 7 6 3" ] ||
            ! grep -q 'call spell_f_divide$' vcall206.s ||
            grep -Eq 'call (r11|spell_f_subtract|spell_f___lambda_[0-9]+)$' vcall206.s; then
        echo "step 206: direct function values and integer expansion failed"
        fail_count=$((fail_count+1))
    fi
    n=$((n+1))
    rm -f vcall206 vcall206.sp vcall206.s

    cat > vcall206_local.sp <<'SPELL'
def bor(a: int, b: int) -> int { return a | b; }
def main() {
    def abs_val(x: int) -> int {
        if x < 0 { return -x; }
        return x;
    }
    fo = bor;
    print(abs_val(-42), abs_val(7), fo(32, 10));
}
SPELL
    if ! compile_spell vcall206_local vcall206_local.sp ||
            [ "$(./vcall206_local)" != "42 7 42" ] ||
            ! grep -Eq 'call spell_f___lambda_[0-9]+$' vcall206_local.s ||
            ! grep -q 'xor r10d, r10d$' vcall206_local.s ||
            grep -Eq 'call (r11|spell_f_bor)$' vcall206_local.s; then
        echo "step 206: capture-free local def direct call failed"
        fail_count=$((fail_count+1))
    fi
    n=$((n+1))
    rm -f vcall206_local vcall206_local.sp vcall206_local.s
fi

# step 209: 要素の評価回数、空配列、整数の全幅、汎用経路の評価順。
one_io_test "g = 0; def value() -> int { g = g * 10 + 1; return -5000000000; } def count() -> int { g = g * 10 + 2; return 2; } def main() { a = [value()] * (1 + 2); b = 0 * [value()]; c = [value()] * -1; d = count() * [value()]; print(a.len, a[-1], b.len, c.len, d.sum(), g); }" "" "3 -5000000000 0 0 -10000000000 11112\n"

if [ "$BACKEND" = "asm" ]; then
    printf '%s' 'def main() { a = [7] * 4; a[0] = 9; print(a[0], a[1], a.len); }' > array209.sp
    if ! compile_spell array209 array209.sp ||
            [ "$(./array209)" != "9 7 4" ] ||
            grep -Fq 'class$array$int.__mul__' array209.s; then
        echo "step 209: singleton int array repeat specialization failed"
        fail_count=$((fail_count+1))
    fi
    n=$((n+1))
    rm -f array209 array209.sp array209.s

fi

# step 210: 境界値と、証明できないときの通常の剰余を確かめる。
step210_source=$(cat <<'SPEOF'
def bounded_step210():
    a = 0;
    b = 0;
    for i in 1 { c = (a + b) % 7; a = b; b = c; }
    print(b);
    a = 0;
    b = 6;
    for i in 1 { c = (a + b) % 7; a = b; b = c; }
    print(b);
    a = 1;
    b = 6;
    for i in 1 { c = (a + b) % 7; a = b; b = c; }
    print(b);
    a = 2147483646;
    b = 2147483646;
    for i in 1 { c = (a + b) % 2147483647; a = b; b = c; }
    print(b);
    a = 1;
    b = 6;
    while a == 1 { c = (a + b) % 7; a = b; b = c; }
    print(b);
    a = 1;
    b = 1;
    for i in 0 { c = (a + b) % 7; a = b; b = c; }
    print(b);
def change_step210(rw a: int) -> bool:
    a = -3;
    return true;
def unbounded_step210():
    a = 7;
    b = 7;
    for i in 1 { c = (a + b) % 7; a = b; b = c; }
    print(b);
    a = 9223372036854775807;
    b = 1;
    for i in 1 { c = (a + b) % 7; a = b; b = c; }
    print(b);
    a = 1;
    b = 2;
    while b == 2 && change_step210(a) {
        c = (a + b) % 7;
        a = b;
        b = c;
    }
    print(b);
    a = 1;
    b = 2;
    for i in 2 { c = (a + b) % 7; a = b; b = c; a = -10; }
    print(b);
def main():
    bounded_step210();
    unbounded_step210();
SPEOF
)
one_io_test "$step210_source" "" "0\n6\n0\n2147483645\n0\n1\n0\n6\n6\n0\n"

if [ "$BACKEND" = "asm" ]; then
    printf '%s\n' "$step210_source" > mod210.sp
    if ! "$SPELL" -S -o mod210 mod210.sp || ! awk '
        /^spell_f_bounded_step210:$/ { fn = "bounded" }
        /^spell_f_unbounded_step210:$/ { fn = "unbounded" }
        /^[.]global / { fn = "" }
        fn == "bounded" && /cmovns rax, rdx$/ { subtractions++ }
        fn == "bounded" && /idiv rdi$/ { unexpected++ }
        fn == "unbounded" && /idiv rdi$/ { divisions++ }
        END { exit !(subtractions == 6 && !unexpected && divisions == 4) }
    ' mod210.s; then
        echo "step 210 conditional subtraction code generation test failed"
        fail_count=$((fail_count+1))
    fi
    n=$((n+1))
    rm -f mod210.sp mod210.s
    one_nasm_test "$step210_source"
fi

# step 211: 根と根の子をそのまま返し、長い経路は各探索で半減する。
dsu_find_source="$(cat <<'SPELL'
def main() {
    d = DSU(8);
    d._ps = [1, 2, 3, 4, 5, 6, -7, -1];
    print(d.find(6), d.find(5), d.find(-1));
    print(d._ps);
    print(d.find(0));
    print(d._ps);
    print(d.find(0));
    print(d._ps);
}
SPELL
)"
one_io_test "$dsu_find_source" "" "6 6 -1\n1 2 3 4 5 6 -7 -1\n6\n2 2 4 4 6 6 -7 -1\n6\n4 2 4 4 6 6 -7 -1\n"
one_nasm_test "$dsu_find_source"
# prelude の前方にメソッドが追加されても、親と祖父の読み出し位置を照合する。
dsu_parent_line=$(awk '$0 == "        while true { p = self._ps[v];" { print NR }' ../src/prelude.sp)
dsu_grandparent_line=$(awk '$0 == "            g = self._ps[p];" { print NR }' ../src/prelude.sp)
one_debug_location_test 'def main() { d = DSU(1); print(d.find(-2)); }' "prelude.sp: ${dsu_parent_line}行目"
one_debug_location_test 'def main() { d = DSU(1); d._ps[0] = 1; print(d.find(0)); }' "prelude.sp: ${dsu_grandparent_line}行目"
one_debug_location_test 'def main() { d = DSU(2); d._ps = [1, 2]; print(d.find(0)); }' "prelude.sp: ${dsu_parent_line}行目"


if [ "$BACKEND" = "asm" ]; then
    # step 212: 参照の種類と、削除できる定義の範囲を後処理単体で確認する。
    codegen_test_objects=()
    while IFS= read -r obj; do
        [ -n "$obj" ] && codegen_test_objects+=("../src/$obj")
    done < <(make -s --no-print-directory -C ../src print-common-objs)
    if ! cc -o labeltrim212 test_label_trim.c "${codegen_test_objects[@]}" || ! ./labeltrim212; then
        echo "step 212: unused local label trim failed"
        fail_count=$((fail_count+1))
    fi
    n=$((n+1))
    rm -f labeltrim212
    # step 223・224: 隣接 mov の除去条件を後処理単体で確認する。
    if ! cc -o deadmov223 test_dead_mov.c "${codegen_test_objects[@]}" || ! ./deadmov223; then
        echo "steps 223 and 224: redundant mov peephole failed"
        fail_count=$((fail_count+1))
    fi
    n=$((n+1))
    rm -f deadmov223
    one_nasm_test 'def main() { s = "a,b,c"; print(s.replace(",", "!")); }'
fi

# step 218: 全バイト値と、16バイト境界の前後で ASCII 大文字化を確認する。
step218_source="$(cat <<'SPELL'
def check_upper(n: int, start: int) -> bool {
    bytes: [char] = [0; n];
    for i in n { bytes[i] = (start + i) % 256; }
    s = str(bytes);
    u = s.upper();
    if (u.len != n) { return false; }
    for i in n {
        c = (start + i) % 256;
        expected = c;
        if (c >= 97 && c <= 122) { expected = c - 32; }
        if (u._chars[i] != expected || s._chars[i] != c) { return false; }
    }
    return true;
}

def main() {
    for n in 34 {
        if (!check_upper(n, 95)) { print(false); return; }
    }
    print(check_upper(257, 0));
    s = "aBcdefghijklmnopqz";
    u = s.upper();
    u.__setitem__(0, "X");
    s.__setitem__(1, "y");
    print(s, u);
}
SPELL
)"
one_io_test "$step218_source" "" "true\naycdefghijklmnopqz XBCDEFGHIJKLMNOPQZ\n"
one_nasm_test "$step218_source"
if [ "$BACKEND" = "asm" ]; then
    one_reach_test 'def main() { print("abc".upper()); }' '__rt_spell_str_upper' 'class$str.len'
    one_reach_test 'def main() { print("ABC".lower()); }' 'class$str.lower' '__rt_spell_str_upper'
fi
one_io_test 'def str(a: [char]) -> str { putchar(a[0]); putchar(10); exit(0); } def main() { print("a".upper()); }' "" "A\n"

# step 221: 空、単要素、偶数長、奇数長と 64 ビット加算を確認する。
step221_source="$(cat <<'SPELL'
calls = 0;
def values() -> [int] {
    calls += 1;
    return [5000000000, -7000000000, 42];
}
def main() {
    empty: [int] = [];
    a = [5000000000];
    a.append(-7000000000);
    a.append(42);
    print(empty.sum(), [-5000000000].sum(), [5000000000, 42].sum());
    print(a.sum(), a[0], values().sum(), calls);
    print([i * 2 i@4].sum());
    print(["ab", "cd"].sum());
}
SPELL
)"
one_io_test "$step221_source" "" "0 -5000000000 5000000042\n-1999999958 5000000000 -1999999958 1\n12\nabcd\n"
one_nasm_test "$step221_source"
if [ "$BACKEND" = "asm" ]; then
    one_io_test 'def main() { print([9223372036854775807, 1].sum(), [9223372036854775807, 1, -1].sum()); }' "" "-9223372036854775808 9223372036854775807\n"
    one_io_test 'def main() { a = [9223372036854775807, 1, -1]; b = a.cumsum; print(b); r = 0..2; print(b.sum(r)); b[0] = 2; print(b.sum(r), a[0]); }' "" "9223372036854775807 -9223372036854775808 9223372036854775807\n-1\n-9223372036854775806 9223372036854775807\n"
    one_io_test 'def main() { a = [1, 2, 3]; r = 1..3; print(a.sum(r), a.sum(r)); a[2] = 40; b: [inf] = [5000000000, 42]; print(a.sum(r), a.sum(), b.sum()); }' "" "5 5\n42 43 5000000042\n"
    one_reach_test 'def main() { print([1, 2, 3].sum()); }' '__rt_spell_int_array_sum' 'class$array$int.sum'
    one_reach_test 'def main() { a = [1, 2, 3]; print(a.sum(0..2), [i * 2 i@4].sum()); }' '__rt_spell_rangesum' '__rt_spell_int_array_sum'
fi

# step 222: 符号付き 64 ビット比較、論理長、レシーバの評価回数。
step222_source="$(cat <<'SPELL'
calls = 0;
def values() -> [int] {
    calls += 1;
    return [-7, 5000000000, -1, 5000000000];
}
def main() {
    a: [int] = [];
    a.append(-5000000000);
    print(a.max());
    a.append(-6000000000);
    a.append(-3);
    print(a.max(), a.min(), a[0], a.len);
    print(values().max(), calls);
    print(["ab", "cd", "aa"].max());
}
SPELL
)"
one_io_test "$step222_source" "" "-5000000000\n-3 -6000000000 -5000000000 3\n5000000000 1\ncd\n"
one_nasm_test "$step222_source"
step222_empty='def main() { a: [int] = []; print(a.max()); }'
one_runtime_error_test "$step222_empty" "添え字が範囲外"
step222_first_line=$(awk '/def max\(ro self\) -> T/ {print NR + 1}' ../src/prelude.sp)
one_debug_location_test "$step222_empty" "prelude.sp: ${step222_first_line}行目"
if [ "$BACKEND" = "asm" ]; then
    one_io_test 'def main() { b: [inf] = [-INF, 7, INF]; print(b.max()); }' "" "inf\n"
    one_reach_test 'def main() { print([1, 2, 3].max()); }' '__rt_spell_int_array_max' 'class$array$int.min'
    one_reach_test 'def main() { print([1, 2, 3].min(), ["a", "b"].max()); }' 'class$array$int.min' '__rt_spell_int_array_max'
fi

# step 227: 条件を先に一度だけ評価し、選んだ枝だけを評価する。
step227_source="$(cat test_conditional.sp)"
if [ "$BACKEND" = "asm" ]; then
    one_io_test "$step227_source" "" '2 4 1234\n1\n1\n2 2\n14\n10 12\n1 20\n2\n1 2 9 8\n1 2 6 10\n7 4\n40 2\n1 2\n12 12\n123 123\n0 4 5\n3\n'
    one_nasm_test "$step227_source"
    one_leak_test 'def main() { i = 0; while ([i; 10000] if i < 1000 else [0])[0] < 999: { i += 1; } print(i); }' "999" 65536
else
    one_io_test 'def main() { n = 7; print(n + 1 if n > 0 else 0); print(n + 1?n > 0|0); }' "" '8\n8\n'
fi

# step 239: 値セマンティクスと、入口コピー・終了時解放の生成形。
if [ "$BACKEND" = "asm" ]; then
    step239_source="$(cat test_implicit_ro.sp)"
    one_io_test "$step239_source" "" '14 13 7 66\n42 5 2\n3 30\n30 31\n4 41\n50 5 5 51\n53 51\n51 51 51 52\n'
    one_nasm_test "$step239_source"
    # 最終使用の引数でも呼び出し元が解放する。関数値の呼び先は実行時に決まる。
    one_leak_test 'def first(a: [int]) -> int { return a[0]; }
def direct(i: int) -> int { a = [i; 100000]; return first(a); }
def indirect(f: fn([int]) -> int, i: int) -> int { a = [i; 100000]; return f(a); }
def main() { s = 0; i@150: { s += direct(i) + indirect(first, i); } print(s); }' "22350" 65536
    if ! "$SPELL" -S -o implicit_ro test_implicit_ro.sp ||
       ! awk '
           /^\.global / { fn = $2 }
           /^spell_f_/ { seen[fn] = 1 }
           /call __rt_spell_copy_array$/ { copies[fn]++ }
           /call __rt_spell_free_array$/ { drops[fn]++ }
           END {
               split("read nested chars write", borrowed)
               for (i in borrowed) {
                   fn = "spell_f_" borrowed[i] "239"
                   if (!seen[fn] || copies[fn] || drops[fn]) exit 1
               }
               split("mutate recurse even odd capture field through alias pointer identity escape", owned)
               for (i in owned) {
                   fn = "spell_f_" owned[i] "239"
                   if (!seen[fn] || !copies[fn]) exit 1
               }
           }
        ' implicit_ro.s; then
        echo "step 239: unexpected array copy or drop in generated functions"
        fail_count=$((fail_count+1))
    fi
    n=$((n+1))
    rm -f implicit_ro.s
fi

# step 243: 推定は ASM を生成せず、既知部分と未推定理由を表示する。
complexity_tmp=$(mktemp -d)
for complexity_case in test_complexity test_complexity_top; do
    if [ -z "$complexity_tmp" ] \
        || ! "$SPELL" --complexity -o "$complexity_tmp/program" "$complexity_case.sp" > "$complexity_tmp/actual" \
        || ! diff -u "$complexity_case.expected" "$complexity_tmp/actual" \
        || [ -e "$complexity_tmp/program.s" ] || [ -e "$complexity_tmp/program" ]; then
        echo "step 243: unexpected complexity report or generated output ($complexity_case)"
        fail_count=$((fail_count+1))
    fi
    n=$((n+1))
done
if [ -n "$complexity_tmp" ]; then
    rm -f "$complexity_tmp/actual"
    rmdir "$complexity_tmp"
fi
if ! python3 test_complexity_limits.py; then
    echo "step 268: unexpected whole-program complexity report"
    fail_count=$((fail_count+1))
fi
n=$((n+1))

if ! python3 test_complexity_lsp.py; then
    echo "step 243: unexpected complexity hover"
    fail_count=$((fail_count+1))
fi
n=$((n+1))

if ! python3 test_bounds_lsp.py; then
    echo "step 248: unexpected bounds diagnostics"
    fail_count=$((fail_count+1))
fi
n=$((n+1))

if ! python3 test_token_pos.py; then
    echo "step 273: unexpected string token diagnostic position"
    fail_count=$((fail_count+1))
fi
n=$((n+1))

if ! python3 test_oob_warning.py; then
    echo "step 269: unexpected CLI out-of-bounds warnings"
    fail_count=$((fail_count+1))
fi
n=$((n+1))

if [ "$BACKEND" = "asm" ]; then
    if ! python3 test_input_constraints.py; then
        echo "step 262: input constraint test failed"
        fail_count=$((fail_count+1))
    fi
    n=$((n+1))
    if ! python3 test_stored_bounds.py; then
        echo "step 263: stored-value bounds test failed"
        fail_count=$((fail_count+1))
    fi
    n=$((n+1))
    if ! python3 test_flow_bounds.py; then
        echo "step 265: range proof flow test failed"
        fail_count=$((fail_count+1))
    fi
    n=$((n+1))
    if ! python3 test_run_mode.py; then
        echo "run mode CLI test failed"
        fail_count=$((fail_count+1))
    fi
    n=$((n+1))
fi

# step 253 / 258: /^ と添え字内の % のゼロ除数は / と同じ終了状態になる。
ceil_zero_dir=$(mktemp -d)
ceil_zero_ok=1
for op in / '/^' %; do
    if [ "$op" = "%" ]; then
        printf 'def main() { a: [int] = []; print(a[1 %% a.len]); }\n' > "$ceil_zero_dir/input.sp"
    else
        printf 'def main() { b = 0; print(1 %s b); }\n' "$op" > "$ceil_zero_dir/input.sp"
    fi
    if ! compile_spell "$ceil_zero_dir/program" "$ceil_zero_dir/input.sp"; then
        ceil_zero_ok=0
        break
    fi
    ("$ceil_zero_dir/program" > /dev/null 2>&1) 2>/dev/null
    status=$?
    case "$op" in
        /) floor_zero_status=$status ;;
        "/^") ceil_zero_status=$status ;;
        %) mod_zero_status=$status ;;
    esac
done
if [ "$ceil_zero_ok" != 1 ] || [ "$floor_zero_status" = 0 ] || [ "$floor_zero_status" != "$ceil_zero_status" ] \
        || [ "$floor_zero_status" != "$mod_zero_status" ]; then
    echo "step 253 / 258: division by zero behavior differs"
    fail_count=$((fail_count+1))
fi
rm -rf "$ceil_zero_dir"
n=$((n+1))

# step 279: Pos2 / Pos3 の距離。dist2 はユークリッド距離の2乗、
# manhattan は成分の差の絶対値の和で、引数なしは原点から。
# 2点の順序に依らず、受け手と引数は書き換わらない。32 bit を超える
# 値もそのまま int で求まる
one_io_test "def main() { p = {3, -4}; q = {0, 1}; print(p.dist2(q), q.dist2(p), p.manhattan(q), q.manhattan(p)); print(p.dist2(), p.manhattan(), p.dist2(p), p.manhattan(p)); print(p); print(q); return 0; }" "" "34 34 8 8\n25 7 0 0\n3 -4\n0 1\n"
one_io_test "def main() { p = {1, -2, 3}; q = {-1, 0, 1}; print(p.dist2(q), q.dist2(p), p.manhattan(q), q.manhattan(p)); print(p.dist2(), p.manhattan(), p.dist2(p), p.manhattan(p)); print(p); print(q); return 0; }" "" "12 12 6 6\n14 6 0 0\n1 -2 3\n-1 0 1\n"
one_io_test "def main() { p = {1000000000, -1000000000}; q = {-1000000000, 1000000000}; print(p.dist2(), p.manhattan(q), p.dist2({0, 0})); r = {1000000000, 1000000000, -1000000000}; print(r.dist2(), r.manhattan()); return 0; }" "" "2000000000000000000 4000000000 2000000000000000000\n3000000000000000000 3000000000\n"
one_io_test "def main() { s = 0; for d in DIR8 { s = s * 10 + d.dist2() + d.manhattan(); } print(s, {2, 3}.manhattan({1, 1} + {1, 0})); return 0; }" "" "24242424 2\n"

# step 281: Pos2 / Pos3 は Pos<2> / Pos<3> の別名で、同じ型として混ぜて使える
one_io_test "def f(p: Pos<2>) -> Pos2 { return p + Pos2(1, 1); } def g(p: Pos3) -> Pos<3> { return p * 2; } def main() { a: Pos2 = Pos<2>(1, 2); b: Pos<2> = {3, 4}; a = b; print(f(a), f(Pos2(0, 0)), g({1, 2, 3}), g(Pos<3>(1, 0, 0)).z); ps: [Pos<2>] = DIR4; print(ps[1] == Pos2(0, 1)); fs: [fn(Pos2) -> Pos<2>] = [f]; print(fs[0]({5, 6})); d: Dict<Pos<3>, int> = Dict(zero_int); d[Pos3(1, 2, 3)] = 7; print(d[{1, 2, 3}], d[Pos<3>(1, 2, 3)], d.len); q = Deque<Pos<3>>(); q <- {4, 5, 6}; r: Deque<Pos3> = q; print(r.front()); return 0; }" "" "4 5 1 1 2 4 6 0\ntrue\n6 7\n7 7 1\n4 5 6\n"
# step 281: 統一後の Pos の全操作（2次元と3次元）
one_io_test "def main() { p = {1, 2}; q = {1, 3}; print(p + q, p - q, p * 3, p[0], p[1], p.x, p.y); print(p < q, q <= p, p != q, p == {1, 2}, max(p, q), min(p, q)); print([{2, 1}, {1, 9}, {1, 3}].sorted()); print(p.dist2(q), p.dist2(), p.manhattan({4, 6}), p.manhattan()); a, b = p; print(a, b, [[1, 2, 3], [4, 5, 6]][p]); p.x = 8; print(p, zero_pos2()); return 0; }" "" "2 5 0 -1 3 6 1 2 1 2\ntrue false true true 1 3 1 2\n1 3 1 9 2 1\n1 5 7 3\n1 2 6\n8 2 0 0\n"
one_io_test "def main() { p = {1, 2, 3}; q = {1, 2, 4}; print(p + q, p - q, p * 3, p[0], p[1], p[2], p.x, p.y, p.z); print(p < q, q <= p, p != q, p == {1, 2, 3}, max(p, q), min(p, q)); print([{1, 2, 1}, {1, 1, 9}, {0, 9, 9}].sorted()); print(p.dist2(q), p.dist2(), p.manhattan({4, 6, 5}), p.manhattan()); a, b, c = p; print(a, b, c, [[[1, 2]], [[3, 4]]][{1, 0, 1}]); p.z = 8; print(p, zero_pos3()); return 0; }" "" "2 4 7 0 0 -1 3 6 9 1 2 3 1 2 3\ntrue false true true 1 2 4 1 2 3\n0 9 9 1 1 9 1 2 1\n1 14 9 6\n1 2 3 4\n1 2 8 0 0 0\n"
# step 281: 利用者のクラスでの数値の型パラメータ。値としての N、型との併用、
# 引数からの推論、入れ子、次元の入れ替え、ラムダと f-string の中の N
one_io_test $'class Mat<T, R: int, C: int> {\n    d: [[T]];\n    def __init__(self, v: T) { self.d = [[v; C]; R]; }\n    def turned(self) -> Mat<T, C, R> { return Mat<T, C, R>(self.d[0][0]); }\n    def name(self) -> str { f = (x: int) => x * R + C; return f"{R}x{C}:{f(10)}"; }\n}\ndef cells(m: Mat<str, 2, 3>) -> int { return m.d.len * m.d[0].len; }\nclass Pair<M: 2..=3> { a: Pos<M>; b: Pos<M>; def __init__(self, a: Pos<M>, b: Pos<M>) { self.a = a; self.b = b; } def sum(self) -> Pos<M> { return self.a + self.b; } }\nm = Mat<str, 2, 3>("ab")\nprint(m.name(), m.turned().name(), m.turned().d[2][1], cells(m))\nprint(Pair({1, 2}, {3, 4}).sum(), Pair({1, 2, 3}, {1, 1, 1}).sum())\n' "" "2x3:23 3x2:32 ab 6\n4 6 2 3 4\n"
# step 281: クラス本体の if（コロン形・elif・else）とメソッドの中の if。
# 残らない側は検査されず、フィールドの位置は実体ごとに詰まる
one_io_test $'class V<T, N: 1..=4>:\n    a: T\n    if N >= 2:\n        b: [int]\n        def tag(self) -> int:\n            return self.b.len\n    elif N == 1:\n        c: str\n    e: int\n    def name(self) -> str:\n        if N == 1:\n            return "one" + self.c\n        elif N == 2:\n            return "two"\n        s = "many"\n        if N == 4:\n            t = "!"\n            s += t\n        u = 5\n        return f"{s}{self.tag() + u + self.e}" if N > 2 else "none"\nv = V<int, 1>()\nv.c = "x"\nv.e = 3\nprint(v.name(), v.e)\n' "" "onex 3\n"
one_io_test $'class V<N: 1..=4>:\n    if N >= 2:\n        b: [int]\n        def tag(self) -> int:\n            return self.b.len\n    e: int\n    def name(self) -> str:\n        s = "many"\n        if N == 4:\n            t = "!"\n            s += t\n        u = 5\n        if N > 1:\n            return f"{s}{self.tag() + u + self.e}"\n        else:\n            return f"{s}{u + self.e}"\nx = V<1>()\nx.e = 1\ny = V<3>()\ny.b = [1, 2]\nz = V<4>()\nz.b = [7]\nz.e = 100\nprint(x.name(), y.name(), z.name())\n' "" "many6 many7 many!106\n"
# step 281: 実体に無い配列フィールドを解放しない
one_io_test "class C<N: int> { x: int; if N == 3 { a: [int]; } b: [int]; def __init__(self) { self.x = 1; if N == 3 { self.a = [N; 3]; } self.b = [4, 5]; } def s(self) -> int { if N == 3 { return self.a.sum(0..3) + self.b.sum(0..2); } else { return self.b.sum(0..2); } } } def main() { t = 0; i@20000 { c = C<2>(); d = C<3>(); t += c.s() + d.s(); c.b[0] = 6; t += c.s(); } print(t); return 0; }" "" "760000\n"
# step 281: 型の別名は宣言より前でも使え、type は普通の名前のまま使える
one_io_test $'def f(g: Grid, c: Cell) -> int { return g[c]; }\nq = Q()\nq <- Cell(1, 0)\ntype Cell = Pos<2>\ntype Grid = [[int]]\ntype Q = Deque<Cell>\nprint(f([[1, 2], [3, 4]], q.front()))\ntype = 5\ntype = type + 1\nprint(type)\n' "" "3\n6\n"
# step 281: リテラルのキーは、統一後もヒープに実体を作らずに探す
one_dict_keyproj_test "d: Dict<Pos<3>, int> = Dict(zero_int); d[{1, 2, 3}]++;" 1
if ! python3 test_const_generic_lsp.py; then
    fail_count=$((fail_count+1))
fi
n=$((n+1))

echo $(($n-$fail_count)) / $n tests passed.
if [ $fail_count -eq 0 ]; then
    exit 0
else
    exit 1
fi
