class Point {
    x: int;
    y: int;
    def __init__(self, x: int, y: int) {
        self.x = x;
        self.y = y;
    }

    def sum(self) -> int {
        return self.x + self.y;
    }

    def add(self, a:int) -> int {
        return self.x + self.y + a;
    }

    def total(self) -> int {
        return self.add(10);
    }

    def move(self, dx: int) {
        self.x = self.x + dx;
    }
}

class Box {
    v: int;
}

class Bag {
    n: int;
    def __init__(self, n: int) {
        self.n = n;
    }
    def len(self) -> int {
        return self.n * 2;
    }
}

def t001() {
    p = Point(3, 4);
    return p.x * 10 + p.y;
}

def t002() {
    p = Point(3, 4);
    p.x = 9;
    return p.x * 10 + p.y;
}

def t003() {
    b = Box();
    b.v = 7;
    return b.v;
}

def t004() {
    p = Point(1, 2);
    q = p;
    q.y = 5;
    return p.x * 10 + p.y;
}

def t005() {
    p = Point(3, 4);
    return p.sum();
}

def t006() {
    return Point(3, 4).add(10);
}

def t007() {
    return Point(3, 4).total();
}

def t008() {
    p = Point(3, 4);
    p.move(5);
    return p.x * 10 + p.y;
}

def t009() {
    p = Point(3, 4);
    return p.sum;
}

def t010() {
    b = Bag(21);
    return b.len + b.len();
}

def t011() {
    a = [1, 2, 3];
    return a.len + a.len();
}

class Sw {
    a: int;
    b: int;
    def __init__(self, c: int) {
        if (c) { self.a = 1; self.b = 2; } else { self.a = 3; self.b = 4; }
    }
}

def t012() {
    s = Sw(1);
    t = Sw(0);
    return s.a * 1000 + s.b * 100 + t.a * 10 + t.b;
}

def t013() {
    b = Box();
    return b.v;
}

class Vec2 {
    x: int;
    y: int;
    def __init__(self, x: int, y: int) { self.x = x; self.y = y; }
    def __add__(self, o: Vec2) -> Vec2 { return Vec2(self.x + o.x, self.y + o.y); }
    def __eq__(self, o: Vec2) -> bool { return self.x == o.x && self.y == o.y; }
    def __lt__(self, o: Vec2) -> bool { return self.x < o.x; }
}

class Arr {
    a: [int];
    def __init__(self) { self.a = [0; 3]; }
    def __getitem__(self, i: int) -> int { return self.a[i]; }
    def __setitem__(self, i: int, v: int) -> int { self.a[i] = v; return v; }
}

class Grid96 {
    rows: [[int]];
    def __init__(self) { self.rows = []; }
}

def t014() {
    v = Vec2(1, 2) + Vec2(3, 4);
    return v.x * 100 + v.y;
}

def t015() {
    a = Vec2(1, 2); b = Vec2(2, 1); c = Vec2(1, 2);
    r = 0;
    if (a < b) { r = r + 1; }
    if (b > a) { r = r + 2; }
    if (a == c) { r = r + 4; }
    if (a == b) { r = r + 8; }
    return r;
}

def t016() {
    arr = Arr();
    arr[1] = 42;
    arr[1] = arr[1] + 1;
    arr[0] = 5;
    arr[0] += 7;
    return arr[0] * 100 + arr[1];
}

class CountIter {
    n: int;
    def __init__(self, n: int) { self.n = n; }
    def __has_next__(self) -> bool { return self.n > 0; }
    def __next__(self) -> int { self.n = self.n - 1; return self.n; }
}

class Countdown {
    n: int;
    def __init__(self, n: int) { self.n = n; }
    def __iter__(self) -> CountIter { return CountIter(self.n); }
}

def t023() { s = 0; for i in Countdown(4) { s = s + i; } return s; }
class Cmp {
    v: int;
    def __init__(self, v: int) { self.v = v; }
    def __lt__(self, o: Cmp) -> bool { return self.v < o.v; }
}
def t024() { if (Cmp(1) < Cmp(2) < Cmp(3)) { return 1; } return 0; }

def mark(n) {
    print_int(n); putchar(10); fflush(0);
    return 0;
}


class GBox<T> {
    v: T;
    def __init__(self, v: T) {
        self.v = v;
    }
    def get(self) -> T {
        return self.v;
    }
}

class GNode<T> {
    v: T;
    next: GNode<T>;
    has_next: int;
    def __init__(self, v: T) {
        self.v = v;
        self.next = self;
        self.has_next = 0;
    }
    def link(self, n: GNode<T>) {
        self.next = n;
        self.has_next = 1;
    }
    def sum(self) -> T {
        if (self.has_next) {
            return self.v + self.next.sum();
        }
        return self.v;
    }
}

class GArr<T> {
    data: [T];
    def __init__(self, d: [T]) {
        self.data = d;
    }
    def __getitem__(self, i: int) -> T {
        return self.data[i];
    }
}

def t017() {
    b = GBox(42);
    return b.get();
}

def t018() {
    a = GBox(10);
    b = GBox(32);
    return a.get() + b.get();
}

def t019() {
    a = GNode(10);
    b = GNode(20);
    c = GNode(30);
    b.link(c);
    a.link(b);
    return a.sum();
}

def t020() {
    a = GArr([10, 20, 30]);
    return a[1];
}

def t021() {
    b: GBox<int> = GBox(7);
    b.v = 9;
    return b.v;
}

def t022() {
    b = GBox("abcd");
    return b.get().len;
}

class Pair<A, B> {
    first: A;
    second: B;
    def __init__(self, a: A, b: B) {
        self.first = a;
        self.second = b;
    }
    def get_first(self) -> A {
        return self.first;
    }
    def get_second(self) -> B {
        return self.second;
    }
    def swap(self) -> Pair<B, A> {
        return Pair(self.second, self.first);
    }
}

class Triple<A, B, C> {
    x: A;
    y: B;
    z: C;
    def __init__(self, x: A, y: B, z: C) {
        self.x = x;
        self.y = y;
        self.z = z;
    }
}

def t025() {
    p = Pair(42, "ab");
    return p.first + p.second.len;
}

def t026() {
    p: Pair<int, str> = Pair(7, "xyz");
    return p.get_second().len * 10 + p.get_first();
}

def t027() {
    p = Pair(5, "ab");
    q = p.swap();
    return q.first.len * 10 + q.second;
}

def t028() {
    b: GBox<Pair<int, str>> = GBox(Pair(3, "abcd"));
    return b.get().second.len + b.get().first;
}

def t029() {
    p1 = Pair(1, 2);
    p2 = Pair(1, "ab");
    return p1.second + p2.second.len;
}

def t030() {
    t = Triple(1, "ab", [10, 20, 30]);
    return t.x + t.y.len + t.z.len;
}

class Handler {
    cb: fn(int) -> int;
    def __init__(self, cb: fn(int) -> int) { self.cb = cb; }
    def run(self, x: int) -> int { return self.cb(x); }
}

def t031() {
    h = Handler(fn(v: int) -> int { return v * 2; });
    return h.run(21);
}

class FnBox<T> {
    v: T;
    def __init__(self, v: T) { self.v = v; }
    def getter(self) -> fn() -> T {
        return fn() -> T { return self.v; };
    }
}

def t032() {
    bi = FnBox(42);
    gi = bi.getter();
    bs = FnBox("ab");
    gs = bs.getter();
    s = gs();
    return gi() + s.len;
}

def t033() {
    # 辞書: 文字列キーで単語を数える（未存在キーは 0 で生える）
    cnt: Dict<str, int> = Dict(zero_int);
    words = ["a", "b", "a", "c", "b", "a"];
    for w in words { cnt[w]++; }
    return cnt["a"] * 100 + cnt["b"] * 10 + cnt["c"] + cnt.len;
}

def t034() {
    # 辞書: int キー、生やす読み取りと上書き
    d: Dict<int, int> = Dict(zero_int);
    d[5]++;
    d[5]++;
    d[9] = 10;
    d[5] = d[5] + d[9];
    x = d[7];
    return d[5] * 100 + d[9] * 10 + x * 1000 + d.len;
}

class Pt {
    x: int;
    y: int;
    def __init__(self, x: int, y: int) { self.x = x; self.y = y; }
    def __hash__(self) -> int { return self.x * 31 + self.y; }
    def __eq__(self, o: Pt) -> bool { return self.x == o.x && self.y == o.y; }
}

def t035() {
    # 辞書: __hash__/__eq__ を定義した自作クラスがキーになる
    d: Dict<Pt, int> = Dict(zero_int);
    d[Pt(1, 2)] = 5;
    d[Pt(1, 2)] = d[Pt(1, 2)] + 1;
    d[Pt(3, 4)]++;
    return d[Pt(1, 2)] * 100 + d[Pt(3, 4)] * 10 + d.len;
}

def t036() {
    # 辞書: ファクトリ既定値（キーごとに新しい配列が生える）
    g: Dict<str, [int]> = Dict(fn() -> [int] { return []; });
    g["x"] = g["x"] + [7];
    g["x"] = g["x"] + [8];
    gy = g["y"];
    return g["x"].len * 100 + g["x"][0] * 10 + g["x"][1] + gy.len * 1000 + g.len;
}

def t037() {
    # 辞書: 挿入順イテレーション（上書きしても位置は変わらない）と keys()
    d: Dict<int, str> = Dict(zero_str);
    d[3] = "c";
    d[1] = "a";
    d[2] = "b";
    d[1] = "A";
    s = 0;
    for k in d { s = s * 10 + k; }
    ks = d.keys();
    v = 0;
    for k in d { v = v + d[k].len; }
    if (ks.len != 3 || ks[0] != 3 || ks[1] != 1 || ks[2] != 2) { return 1; }
    return s * 10 + v;
}

def t038() {
    # 辞書: has / len と zero_bool / zero_str の既定値
    d: Dict<str, bool> = Dict(zero_bool);
    a = 0;
    if (d.has("x")) { a = 100; }
    b = d["x"];
    if (b) { a = a + 100; }
    d["x"] = 1 == 1;
    if (d.has("x")) { a = a + 1; }
    e: Dict<int, str> = Dict(zero_str);
    sv = e[42];
    return a * 100 + d.len * 10 + sv.len;
}

def t039() {
    # 辞書: 大量挿入でリハッシュを繰り返したあとの全件検証
    d: Dict<int, int> = Dict(zero_int);
    i = 0;
    while (i < 5000) { d[i] = i * 3; i = i + 1; }
    s = 0;
    i = 0;
    while (i < 5000) { s = s + d[i]; i = i + 1; }
    if (d.len != 5000) { return 1; }
    if (d.has(5000)) { return 2; }
    return s % 1000;
}

def t040() {
    # 辞書: bool キーと、値で等しい配列キー
    d: Dict<bool, int> = Dict(zero_int);
    d[1 == 1] = 3;
    d[1 == 0] = 4;
    a: Dict<[int], int> = Dict(zero_int);
    a[[1, 2]] = 5;
    a[[1, 2]] = a[[1, 2]] + 1;
    a[[3]] = 7;
    return d[1 == 1] * 100 + d[1 == 0] * 10 + d.len + a[[1, 2]] * 1000 + a.len * 10000;
}

class NoSemi {
    a: int
    b: int
    def __init__(self, a: int, b: int) {
        self.a = a
        self.b = b
    }
    def sum(self) -> int {
        return self.a + self.b
    }
}
def t041() {
    p = NoSemi(3, 4)
    return p.sum()
}

class SemiMix {
    a: int;
    ;
    b: int
    def __init__(self) { self.a = 1; self.b = 2; }
    def sum(self) -> int { return self.a + self.b; }
}
def t042() {
    p = SemiMix()
    return p.sum()
}

def make_pt() -> Pt { return Pt(0, 0); }

def t048() {
    # Deque: FIFO と push_front の混在。両端からの取り出し順
    q: Deque<int> = Deque(zero_int);
    q.push_back(1);
    q.push_back(2);
    q.push_back(3);
    q.push_front(0);
    a = q.pop_front();
    b = q.pop_back();
    c = q.pop_front();
    d = q.pop_back();
    return a * 10000 + b * 1000 + c * 100 + d * 10 + q.len;
}

def t049() {
    # Deque: LIFO（後ろで出し入れする Stack、先頭で出し入れする Stack）
    q: Deque<int> = Deque(zero_int);
    q.push_back(1);
    q.push_back(2);
    q.push_back(3);
    x = q.pop_back() * 100 + q.pop_back() * 10 + q.pop_back();
    q.push_front(4);
    q.push_front(5);
    q.push_front(6);
    y = q.pop_front() * 100 + q.pop_front() * 10 + q.pop_front();
    return x * 1000 + y;
}

def t050() {
    # Deque: 巻き戻し。容量 8 を満たし、先頭を 5 つ抜いてから物理末尾を
    # 越えて push_back し、全順序を drain で確認する
    q: Deque<int> = Deque(zero_int);
    i = 0;
    while (i < 8) { q.push_back(i); i = i + 1; }
    i = 0;
    while (i < 5) { x = q.pop_front(); i = i + 1; }
    i = 8;
    while (i < 13) { q.push_back(i); i = i + 1; }
    n = q.len;
    s = 0;
    j = 0;
    while (q.len > 0) { s = s + q.pop_front() * (j + 1); j = j + 1; }
    return s + n;
}

def t051() {
    # Deque: 両端を交互に 100 個入れ、倍増をまたいでも全順序が保たれる
    q: Deque<int> = Deque(zero_int);
    i = 0;
    while (i < 100) {
        if (i % 2 == 0) { q.push_back(i); } else { q.push_front(i); }
        i = i + 1;
    }
    s = 0;
    j = 0;
    while (j < 100) { s = s + q[j] * (j + 1); j = j + 1; }
    return s;
}

def t052() {
    # Deque: push_front 側から倍増させる（100 個入れて逆順に drain）
    q: Deque<int> = Deque(zero_int);
    i = 0;
    while (i < 100) { q.push_front(i); i = i + 1; }
    s = 0;
    j = 0;
    while (q.len > 0) { s = s + q.pop_front() * (j + 1); j = j + 1; }
    return s;
}

def t053() {
    # Deque: 巻き戻した状態での添字・front・back と、物理的に巻き戻った
    # 位置からの pop_back
    q: Deque<int> = Deque(zero_int);
    i = 0;
    while (i < 8) { q.push_back(i); i = i + 1; }
    i = 0;
    while (i < 3) { x = q.pop_front(); i = i + 1; }
    q.push_back(8);
    q.push_back(9);
    r = q[0] * 10000 + q[3] * 1000 + q[q.len - 1] * 100 + q.front() * 10 + q.back();
    a = q.pop_back();
    b = q.pop_back();
    return r * 100 + a * 10 + b;
}

def t054() {
    # Deque: 巻き戻した状態での反復（先頭から末尾の順）
    q: Deque<int> = Deque(zero_int);
    i = 0;
    while (i < 8) { q.push_back(i); i = i + 1; }
    i = 0;
    while (i < 5) { x = q.pop_front(); i = i + 1; }
    i = 8;
    while (i < 13) { q.push_back(i); i = i + 1; }
    s = 0;
    j = 0;
    for v in q { s = s + v * (j + 1); j = j + 1; }
    # to_array も同じ並びを返し、反復はスナップショットなので反復中の
    # push_back は周回回数に影響しない
    a = q.to_array();
    cnt = 0;
    sum2 = 0;
    for v in q { q.push_back(99); sum2 = sum2 + v; cnt = cnt + 1; }
    r = s * 10 + cnt;
    r = r * 100 + sum2;
    return r * 100 + a[0] * 10 + a[a.len - 1];
}

def t055() {
    # Deque: str の Deque
    d: Deque<str> = Deque(zero_str);
    d.push_back("b");
    d.push_front("a");
    d.push_back("c");
    d.push_front("z");
    x = d.pop_back();
    s = d.pop_front() + d.pop_front() + d.pop_front();
    r = 0;
    if (s == "zab" && x == "c") { r = 1; }
    return r * 1000 + s.len;
}

def t056() {
    # Deque: クラスの Deque（ファクトリで Pt を生やす）
    q: Deque<Pt> = Deque(make_pt);
    q.push_back(Pt(1, 2));
    q.push_front(Pt(3, 4));
    q.push_back(Pt(5, 6));
    a = q.pop_front();
    b = q.pop_back();
    return a.x * 1000 + b.y * 100 + q.front().y * 10 + q.len;
}

def t057() {
    # Deque をキューにした幅優先探索（4x4 グリッドの最短路）
    rows = ["S..#", "##..", "...#", "..G."];
    dist = [0 - 1; 16];
    q: Deque<int> = Deque(zero_int);
    dist[0] = 0;
    q.push_back(0);
    dr = [0 - 1, 1, 0, 0];
    dc = [0, 0, 0 - 1, 1];
    while (q.len > 0) {
        cur = q.pop_front();
        r = cur / 4;
        c = cur % 4;
        k = 0;
        while (k < 4) {
            nr = r + dr[k];
            nc = c + dc[k];
            if (0 <= nr && nr < 4 && 0 <= nc && nc < 4) {
                if (rows[nr][nc] != "#" && dist[nr * 4 + nc] == 0 - 1) {
                    dist[nr * 4 + nc] = dist[cur] + 1;
                    q.push_back(nr * 4 + nc);
                }
            }
            k = k + 1;
        }
    }
    return dist[3 * 4 + 2];
}

# step 65: フィールドへの append、評価順序、ユーザークラスの append
class AppBox {
    a: [int];
    def __init__(self) { self.a = [1; 1]; }
}
def t058() {
    p = AppBox();
    p.a.append(2);
    p.a.append(3);
    return p.a.len * 100 + p.a[1] * 10 + p.a[2];
}

class AppH {
    a: [int];
    def __init__(self) {
        self.a = [0; 3];
        self.a[0] = 1;
        self.a[1] = 2;
        self.a[2] = 3;
    }
    def g(self) -> int { self.a.append(100); return 7; }
}
def t059() {
    h = AppH();
    h.a.append(h.g());
    return h.a.len * 10000 + h.a[3] * 10 + h.a[4];
}

class AppBag {
    n: int;
    def __init__(self) { self.n = 0; }
    def append(self, v: int) -> int { self.n = self.n + v; return self.n; }
}
def t060() {
    bag = AppBag();
    r1 = bag.append(5);
    r2 = bag.append(3);
    return r1 * 100 + r2 * 10 + bag.n;
}

# ジェネリックなクラスの中でも、[T] フィールドへ append できる
# （実体化したクローン側で要素型つきに検査される）
class GBag<T> {
    a: [T];
    def __init__(self) { self.a = []; }
    def add(self, v: T) { self.a.append(v); }
    def get(self, i: int) -> T { return self.a[i]; }
    def n(self) -> int { return self.a.len; }
}
def t061() {
    b: GBag<int> = GBag();
    b.add(5);
    b.add(6);
    return b.n() * 100 + b.get(0) * 10 + b.get(1);
}

# step 66: 矢印演算子は dunder プロトコルへの書き換え。
# `q <- x` = __push_back__、`x <- q` = __pop_front__、
# `x -> q` = __push_front__、`q -> x` = __pop_back__
def t062() {
    q: Deque<int> = Deque(zero_int);
    q <- 1;
    q <- 2;
    0 -> q;
    q <- 3;
    a <- q;
    q -> b;
    return a * 1000 + b * 100 + q[0] * 10 + q.len;
}

def t063() {
    # 矢印で書く幅優先探索（t057 と同じ迷路・同じ答え）
    rows = ["S..#", "##..", "...#", "..G."];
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
                if (rows[nr][nc] != "#" && dist[nr * 4 + nc] == 0 - 1) {
                    dist[nr * 4 + nc] = dist[cur] + 1;
                    q <- nr * 4 + nc;
                }
            }
            k = k + 1;
        }
    }
    return dist[3 * 4 + 2];
}

def t064() {
    # push 系の矢印の値はコンテナ自身（dunder が self を返す）
    q: Deque<int> = Deque(zero_int);
    r = (q <- 7);
    s = (8 -> q);
    ok = 0;
    if (r == q && s == q) { ok = 1; }
    return ok * 1000 + q[0] * 10 + q[1];
}

# dunder を自分で定義したクラスでも矢印が使える（プロトコルであって
# Deque 専用の決め打ちではない）
class ArrowSt {
    a: [int];
    n: int;
    def __init__(self) { self.a = [0; 16]; self.n = 0; }
    def __push_back__(self, v: int) -> ArrowSt {
        self.a[self.n] = v;
        self.n = self.n + 1;
        return self;
    }
    def __pop_back__(self) -> int {
        self.n = self.n - 1;
        return self.a[self.n];
    }
    def __push_front__(self, v: int) -> ArrowSt {
        i = self.n;
        while (i > 0) { self.a[i] = self.a[i - 1]; i = i - 1; }
        self.a[0] = v;
        self.n = self.n + 1;
        return self;
    }
    def __pop_front__(self) -> int {
        v = self.a[0];
        i = 0;
        while (i + 1 < self.n) { self.a[i] = self.a[i + 1]; i = i + 1; }
        self.n = self.n - 1;
        return v;
    }
}
def t065() {
    s = ArrowSt();
    s <- 1;
    s <- 2;
    0 -> s;
    a <- s;
    s -> b;
    return a * 100 + b * 10 + s.n;
}

# pop の代入先: 配列の要素・フィールド・__setitem__ を持つクラスへの添字
class ArrowArr {
    a: [int];
    def __init__(self) { self.a = [0; 3]; }
    def __getitem__(self, i: int) -> int { return self.a[i]; }
    def __setitem__(self, i: int, v: int) { self.a[i] = v; }
}
class ArrowHolder {
    v: int;
    def __init__(self) { self.v = 0; }
}
def t066() {
    q: Deque<int> = Deque(zero_int);
    q <- 10;
    q <- 20;
    q <- 30;
    arr = [0, 0];
    arr[1] <- q;
    h = ArrowHolder();
    h.v <- q;
    aa = ArrowArr();
    aa[2] <- q;
    return arr[1] * 100 + h.v * 10 + aa[2];
}

def t067() {
    # str の Deque でも矢印が使える
    q: Deque<str> = Deque(zero_str);
    q <- "b";
    "a" -> q;
    q <- "c";
    x <- q;
    q -> y;
    s = x + q[0] + y;
    if (s == "abc") { return 100 + q.len; }
    return 0;
}

def t068() {
    # コンテナが添字の先にある形（左辺が識別子でない矢印）
    qa: Deque<int> = Deque(zero_int);
    qb: Deque<int> = Deque(zero_int);
    qs = [qa, qb];
    qs[0] <- 11;
    22 -> qs[1];
    qs[0] -> w;
    v <- qs[1];
    return w * 100 + v;
}

def t069() {
    # 矢印で両端から 100 個入れ（倍増と巻き戻しをまたぐ）、前から drain
    q: Deque<int> = Deque(zero_int);
    i = 0;
    while (i < 50) { q <- i; i -> q; i = i + 1; }
    first <- q;
    s = 0;
    while (q.len > 0) { v <- q; s = s + v; }
    return first * 10000 + s;
}

class NamedT {
    T: int;
    def __init__(self, v: int) { self.T = v; }
}

class Cell<T> {
    v: T;
    def __init__(self, v: T) { self.v = v; }
}

def t070() {
    # step 70: 型パラメータ名 T とメンバ名 T は真理値リテラルと無関係に
    # 従来どおり使え、式の位置の T / true はリテラルとして読める
    c: Cell<bool> = Cell(F);
    o = NamedT(40);
    r = o.T;
    if (!c.v && T) { r = r + 2; }
    return r;
}

def t071() {
    # step 77: Pos2 リテラルとフィールド・添字読み
    p = {3, 4};
    return p.x * 1000 + p.y * 100 + p[0] * 10 + p[1];
}

def t072() {
    # step 77: Pos2 の要素ごとの演算（+ / - / スカラー倍）
    a = {1, 2} + {10, 20};
    b = a - {1, 2};
    c = {1, 2} * 3;
    return (a.x + a.y) * 100 + (b.x + b.y) * 10 + (c.x + c.y);
}

def t073() {
    # step 77: Pos2 の等価性と Dict のキーとしての読み書き
    d: Dict<Pos2, int> = Dict(zero_int);
    d[{1, 2}] = 5;
    d[{1, 2}] = d[{1, 2}] + 3;
    r = d[{1, 2}] * 10;
    if (d.has({2, 1})) { r = r + 100; }
    if ({1, 2} == {1, 2} && {1, 2} != {2, 1}) { r = r + 1; }
    return r;
}

def t074() {
    # step 77: Pos2 の __str__ は空白区切り
    if ({3, 5}.__str__() == "3 5") { return 1; }
    return 0;
}

def t075() {
    # step 77: Pos3 のリテラル・演算・添字
    q = {1, 2, 3} + {10, 20, 30};
    return q.x * 1000 + q.y * 100 + q.z * 10 + q[2];
}

def t076() {
    # step 77: Pos3 の等価性と __str__
    r = 0;
    if ({1, 2, 3} == {1, 2, 3} && {1, 2, 3} != {1, 2, 4}) { r = r + 1; }
    if ({1, 2, 3}.__str__() == "1 2 3") { r = r + 10; }
    return r;
}

def t077() {
    # step 77: a[p] の読み（二次元配列への Pos 添字）
    a = [[1, 2], [3, 4]];
    return a[{0, 1}] + a[{1, 0}] * 10;
}

def t078() {
    # step 77: a[p] の代入（リテラルと変数の両方）
    a = [[1, 2], [3, 4]];
    a[{1, 1}] = 99;
    p = {0, 1};
    a[p] = 7;
    return a[1][1] * 100 + a[0][1];
}

def t079() {
    # step 77: a[p] の三次元版（読みと代入）
    b = [[[1, 2], [3, 4]], [[5, 6], [7, 8]]];
    r = b[{1, 0, 1}];
    b[{0, 1, 0}] = 30;
    return r * 100 + b[0][1][0];
}

def t080() {
    # step 77: Pos リテラルを要素とする配列と、加算での隣接セル列挙
    # （BFS の dirs イディオムの形）
    dirs = [{1, 0}, {0, 1}, {-1, 0}, {0, -1}];
    p = {5, 5};
    n1 = p + dirs[0];
    n2 = p + dirs[2];
    return n1.x * 1000 + n1.y * 100 + n2.x * 10 + n2.y;
}

# step 91: メソッドのオーバーロード（型違い・個数違い）
class OvC {
    def m(self, x: int) -> int { return 10; }
    def m(self, x: str) -> int { return 20; }
    def m(self, x: int, y: int) -> int { return 30; }
}
def t081() { c = OvC(); return c.m(1) + c.m("a") + c.m(1, 2); }

# step 91: __init__ のオーバーロードは引数で選ばれる
class OvP {
    x: int;
    def __init__(self, a: int) { self.x = a; }
    def __init__(self, a: str) { self.x = 99; }
}
def t082() { p = OvP(42); q = OvP("a"); return p.x + q.x; }

# step 91: dunder（__add__）もオーバーロードできる
class OvV {
    def __add__(self, o: int) -> int { return 100 + o; }
    def __add__(self, o: str) -> int { return 200; }
}
def t083() { v = OvV(); return (v + 1) + (v + "a"); }

# step 91: ジェネリッククラスのメソッドのオーバーロードは、実体化
# された型で解決される
class OvBox<T> {
    def store(self, v: T) -> int { return 1; }
    def store(self, v: int) -> int { return 2; }
}
def t084() { b: OvBox<str> = OvBox(); return b.store("a") * 10 + b.store(3); }

# step 91: テンプレート内では型変数同士でも別署名として共存し、
# 実体化後の具体型で呼び分けられる
class OvPair<T, U> {
    def val(self, x: T) -> int { return 1; }
    def val(self, x: U) -> int { return 2; }
    def go(self, a: T, b: U) -> int { return self.val(a) * 10 + self.val(b); }
}
def t085() { p: OvPair<int, str> = OvPair(); return p.go(1, "a"); }
def t086() { g = Grid96(); src = [[1, 2], [3, 4]]; g.rows = src; src[0][0] = 99; g.rows[1][1] = 44; return g.rows[0][0] * 1000 + src[1][1] * 10 + g.rows[1][1]; }
def t087() { d: Dict<str, [int]> = Dict(zero_array); v = [10, 20]; d["k"] = v; v[0] = 99; got = d["k"]; got[1] = 88; return d["k"][0] * 100 + d["k"][1] * 10 + got[0]; }

# step 98: フィールドで辿れる配列も借用できる
class Bag98 {
    rows: [[int]];
    vals: [int];
    def __init__(self, rows: [[int]], vals: [int]) { self.rows = rows; self.vals = vals; }
}
def t088() { b = Bag98([[1, 2], [3, 4]], [5, 6, 7]); for row in b.rows { row[0] = 99; } return b.rows[0][0] * 10 + b.rows[1][0]; }
def t089() { b = Bag98([[1]], [5, 6, 7]); for x in b.vals { x = x * 2; } return b.vals[0] * 100 + b.vals[1] * 10 + b.vals[2]; }
# ---- step 99: SegTree / LazySegTree ----
def seg_add(a: int, b: int) -> int { return a + b; }
def seg_min(a: int, b: int) -> int { if (a < b) { return a; } return b; }
def seg_max(a: int, b: int) -> int { if (a > b) { return a; } return b; }
def seg_gcd(a: int, b: int) -> int { while (b != 0) { t = a % b; a = b; b = t; } return a; }
def seg_add_map(f: int, x: int) -> int { return x + f; }
def seg_psum(a: Pos2, b: Pos2) -> Pos2 { return Pos2(a.x + b.x, a.y + b.y); }
def seg_psum_map(f: int, x: Pos2) -> Pos2 { return Pos2(x.x + f * x.y, x.y); }
def seg_asg_map(f: int, x: int) -> int { if (f < 0) { return x; } return f; }
def seg_asg_comp(f: int, g: int) -> int { if (f < 0) { return g; } return f; }
def seg_asg_map2(f: int, x: Pos2) -> Pos2 { if (f < 0) { return x; } return Pos2(f * x.y, x.y); }

def t090() {
    t = SegTree([3, 1, 4, 1, 5], 0, seg_add);
    r = t.all_prod() + t.prod(1, 4) * 10 + t.len * 100;
    t.set(2, 10);
    return r + t.all_prod() * 1000 + t.get(2) * 10000 + t.prod(2, 2) * 100000;
}
def t091() {
    t = SegTree(5, 1000000, seg_min);
    t.set(0, 7); t.set(1, 3); t.set(2, 9); t.set(3, 3); t.set(4, 8);
    u = SegTree(5, -1000000, seg_max);
    u.set(0, 7); u.set(1, 3); u.set(2, 9); u.set(3, 3); u.set(4, 8);
    return t.prod(0, 5) + t.prod(2, 4) * 10 + u.all_prod() * 100 + u.prod(0, 2) * 1000;
}
def t092() {
    t = SegTree([12, 18, 30], 0, seg_gcd);
    u = SegTree(3, 0, seg_gcd);
    u.set(0, 14); u.set(1, 21); u.set(2, 35);
    return t.all_prod() + t.prod(0, 2) * 10 + u.all_prod() * 100;
}
def t093() {
    act: Act<int, int> = Act(0, seg_add_map, seg_add);
    t = LazySegTree([3, 1, 4, 1, 5], -100, seg_max, act);
    r = t.all_prod();
    t.apply(1, 4, 10);
    r = r * 100 + t.all_prod();
    t.apply(2, 100);
    r = r * 100 + t.get(2);
    t.set(2, 7);
    return r * 100 + t.prod(0, 5);
}
def t094() {
    init: [Pos2] = [Pos2(1, 1), Pos2(2, 1), Pos2(3, 1), Pos2(4, 1)];
    act: Act<Pos2, int> = Act(0, seg_psum_map, seg_add);
    t = LazySegTree(init, Pos2(0, 0), seg_psum, act);
    r = t.all_prod().x;
    t.apply(0, 4, 5);
    r = r * 100 + t.all_prod().x;
    r = r * 100 + t.prod(1, 3).x;
    t.apply(2, 1);
    return r * 100 + t.get(2).x;
}
def t095() {
    act: Act<int, int> = Act(-1, seg_asg_map, seg_asg_comp);
    t = LazySegTree(5, -1000000, seg_max, act);
    t.apply(0, 5, 3);
    r = t.all_prod();
    t.apply(1, 3, 9);
    r = r * 100 + t.all_prod();
    r = r * 100 + t.get(0);
    t.apply(4, 2);
    r = r * 100 + t.prod(0, 5);
    init: [Pos2] = [Pos2(1, 1), Pos2(2, 1), Pos2(3, 1)];
    act2: Act<Pos2, int> = Act(-1, seg_asg_map2, seg_asg_comp);
    u = LazySegTree(init, Pos2(0, 0), seg_psum, act2);
    u.apply(0, 3, 7);
    return r * 100 + u.all_prod().x;
}

# 差分テスト用の決定的疑似乱数（LCG）
seg_seed = 987654321;
def seg_rnd(n: int) -> int {
    seg_seed = (seg_seed * 1103515245 + 12345) % 2147483648;
    return seg_seed % n;
}

# SegTree を素朴な配列実装と突き合わせる。折り畳みは素朴側も同じ
# op / e で行う。不一致の数を返す（0 が正常。比較回数が不足したら 999）
def seg_diff(op: fn(int, int) -> int, e: int) -> int {
    n = 37;
    t = SegTree(n, e, op);
    a = [0; n];
    bad = 0;
    cmps = 0;
    i = 0;
    while (i < n) { v = seg_rnd(100); t.set(i, v); a[i] = v; i = i + 1; }
    k = 0;
    while (k < 2000) {
        o = seg_rnd(4);
        if (o == 0) {
            i = seg_rnd(n); v = seg_rnd(100); t.set(i, v); a[i] = v;
        } else if (o == 1) {
            i = seg_rnd(n); cmps = cmps + 1;
            if (t.get(i) != a[i]) { bad = bad + 1; }
        } else if (o == 2) {
            l = seg_rnd(n + 1); r = seg_rnd(n + 1);
            if (l > r) { tmp = l; l = r; r = tmp; }
            s = e; j = l;
            while (j < r) { s = op(s, a[j]); j = j + 1; }
            cmps = cmps + 1;
            if (t.prod(l, r) != s) { bad = bad + 1; }
        } else {
            s = e; j = 0;
            while (j < n) { s = op(s, a[j]); j = j + 1; }
            cmps = cmps + 1;
            if (t.all_prod() != s) { bad = bad + 1; }
        }
        k = k + 1;
    }
    if (cmps < 500) { return 999; }
    return bad;
}
def t096() {
    return seg_diff(seg_add, 0) + seg_diff(seg_min, 1000000) + seg_diff(seg_max, -1000000);
}

# LazySegTree 区間 add・区間 max の差分
def seg_diff_lazy_max() -> int {
    n = 33;
    act: Act<int, int> = Act(0, seg_add_map, seg_add);
    t = LazySegTree(n, -1000000, seg_max, act);
    a = [0; n];
    bad = 0;
    cmps = 0;
    i = 0;
    while (i < n) { v = seg_rnd(100); t.set(i, v); a[i] = v; i = i + 1; }
    k = 0;
    while (k < 2000) {
        o = seg_rnd(5);
        if (o == 0) {
            l = seg_rnd(n + 1); r = seg_rnd(n + 1);
            if (l > r) { tmp = l; l = r; r = tmp; }
            f = seg_rnd(10); t.apply(l, r, f);
            j = l; while (j < r) { a[j] = a[j] + f; j = j + 1; }
        } else if (o == 1) {
            i = seg_rnd(n); f = seg_rnd(10); t.apply(i, f); a[i] = a[i] + f;
        } else if (o == 2) {
            i = seg_rnd(n); v = seg_rnd(100); t.set(i, v); a[i] = v;
        } else if (o == 3) {
            i = seg_rnd(n); cmps = cmps + 1;
            if (t.get(i) != a[i]) { bad = bad + 1; }
        } else {
            l = seg_rnd(n + 1); r = seg_rnd(n + 1);
            if (l > r) { tmp = l; l = r; r = tmp; }
            s = -1000000; j = l;
            while (j < r) { s = seg_max(s, a[j]); j = j + 1; }
            cmps = cmps + 1;
            if (t.prod(l, r) != s) { bad = bad + 1; }
            s = -1000000; j = 0;
            while (j < n) { s = seg_max(s, a[j]); j = j + 1; }
            cmps = cmps + 1;
            if (t.all_prod() != s) { bad = bad + 1; }
        }
        k = k + 1;
    }
    if (cmps < 500) { return 999; }
    return bad;
}

# LazySegTree 区間 add・区間和（Pos2 で (合計, 長さ) を持つ）の差分
def seg_diff_lazy_sum() -> int {
    n = 33;
    init = [Pos2(0, 1); n];
    a = [0; n];
    i = 0;
    while (i < n) { v = seg_rnd(100); init[i] = Pos2(v, 1); a[i] = v; i = i + 1; }
    act: Act<Pos2, int> = Act(0, seg_psum_map, seg_add);
    t = LazySegTree(init, Pos2(0, 0), seg_psum, act);
    bad = 0;
    cmps = 0;
    k = 0;
    while (k < 2000) {
        o = seg_rnd(5);
        if (o == 0) {
            l = seg_rnd(n + 1); r = seg_rnd(n + 1);
            if (l > r) { tmp = l; l = r; r = tmp; }
            f = seg_rnd(10); t.apply(l, r, f);
            j = l; while (j < r) { a[j] = a[j] + f; j = j + 1; }
        } else if (o == 1) {
            i = seg_rnd(n); f = seg_rnd(10); t.apply(i, f); a[i] = a[i] + f;
        } else if (o == 2) {
            i = seg_rnd(n); v = seg_rnd(100); t.set(i, Pos2(v, 1)); a[i] = v;
        } else if (o == 3) {
            i = seg_rnd(n); cmps = cmps + 1;
            if (t.get(i).x != a[i]) { bad = bad + 1; }
        } else {
            l = seg_rnd(n + 1); r = seg_rnd(n + 1);
            if (l > r) { tmp = l; l = r; r = tmp; }
            s = 0; j = l;
            while (j < r) { s = s + a[j]; j = j + 1; }
            cmps = cmps + 1;
            if (t.prod(l, r).x != s) { bad = bad + 1; }
            s = 0; j = 0;
            while (j < n) { s = s + a[j]; j = j + 1; }
            cmps = cmps + 1;
            if (t.all_prod().x != s) { bad = bad + 1; }
        }
        k = k + 1;
    }
    if (cmps < 500) { return 999; }
    return bad;
}
def t097() {
    return seg_diff_lazy_max() + seg_diff_lazy_sum();
}

# LazySegTree 区間代入の差分（区間 max と、Pos2 での区間和）
def seg_diff_lazy_asg() -> int {
    n = 33;
    act: Act<int, int> = Act(-1, seg_asg_map, seg_asg_comp);
    t = LazySegTree(n, -1000000, seg_max, act);
    a = [0; n];
    bad = 0;
    cmps = 0;
    i = 0;
    while (i < n) { v = seg_rnd(100); t.set(i, v); a[i] = v; i = i + 1; }
    k = 0;
    while (k < 2000) {
        o = seg_rnd(5);
        if (o == 0) {
            l = seg_rnd(n + 1); r = seg_rnd(n + 1);
            if (l > r) { tmp = l; l = r; r = tmp; }
            f = seg_rnd(10); t.apply(l, r, f);
            j = l; while (j < r) { a[j] = f; j = j + 1; }
        } else if (o == 1) {
            i = seg_rnd(n); f = seg_rnd(10); t.apply(i, f); a[i] = f;
        } else if (o == 2) {
            i = seg_rnd(n); v = seg_rnd(100); t.set(i, v); a[i] = v;
        } else if (o == 3) {
            i = seg_rnd(n); cmps = cmps + 1;
            if (t.get(i) != a[i]) { bad = bad + 1; }
        } else {
            l = seg_rnd(n + 1); r = seg_rnd(n + 1);
            if (l > r) { tmp = l; l = r; r = tmp; }
            s = -1000000; j = l;
            while (j < r) { s = seg_max(s, a[j]); j = j + 1; }
            cmps = cmps + 1;
            if (t.prod(l, r) != s) { bad = bad + 1; }
            s = -1000000; j = 0;
            while (j < n) { s = seg_max(s, a[j]); j = j + 1; }
            cmps = cmps + 1;
            if (t.all_prod() != s) { bad = bad + 1; }
        }
        k = k + 1;
    }
    if (cmps < 500) { return 999; }
    return bad;
}
def seg_diff_lazy_asg_sum() -> int {
    n = 33;
    init = [Pos2(0, 1); n];
    a = [0; n];
    i = 0;
    while (i < n) { v = seg_rnd(100); init[i] = Pos2(v, 1); a[i] = v; i = i + 1; }
    act: Act<Pos2, int> = Act(-1, seg_asg_map2, seg_asg_comp);
    t = LazySegTree(init, Pos2(0, 0), seg_psum, act);
    bad = 0;
    cmps = 0;
    k = 0;
    while (k < 2000) {
        o = seg_rnd(5);
        if (o == 0) {
            l = seg_rnd(n + 1); r = seg_rnd(n + 1);
            if (l > r) { tmp = l; l = r; r = tmp; }
            f = seg_rnd(10); t.apply(l, r, f);
            j = l; while (j < r) { a[j] = f; j = j + 1; }
        } else if (o == 1) {
            i = seg_rnd(n); f = seg_rnd(10); t.apply(i, f); a[i] = f;
        } else if (o == 2) {
            i = seg_rnd(n); v = seg_rnd(100); t.set(i, Pos2(v, 1)); a[i] = v;
        } else if (o == 3) {
            i = seg_rnd(n); cmps = cmps + 1;
            if (t.get(i).x != a[i]) { bad = bad + 1; }
        } else {
            l = seg_rnd(n + 1); r = seg_rnd(n + 1);
            if (l > r) { tmp = l; l = r; r = tmp; }
            s = 0; j = l;
            while (j < r) { s = s + a[j]; j = j + 1; }
            cmps = cmps + 1;
            if (t.prod(l, r).x != s) { bad = bad + 1; }
            s = 0; j = 0;
            while (j < n) { s = s + a[j]; j = j + 1; }
            cmps = cmps + 1;
            if (t.all_prod().x != s) { bad = bad + 1; }
        }
        k = k + 1;
    }
    if (cmps < 500) { return 999; }
    return bad;
}
def t098() {
    return seg_diff_lazy_asg() + seg_diff_lazy_asg_sum();
}

# 非可換な演算（文字列連結）で prod の左から右への順序を固定する
def seg_cat(a: str, b: str) -> str { return a + b; }
def t099() {
    t = SegTree(["a", "b", "c", "d"], "", seg_cat);
    r = 0;
    if (t.prod(0, 4) == "abcd") { r = r + 1; }
    if (t.prod(1, 3) == "bc") { r = r + 2; }
    if (t.all_prod() == "abcd") { r = r + 4; }
    t.set(0, "z");
    if (t.prod(0, 2) == "zb") { r = r + 8; }
    if (t.get(3) == "d") { r = r + 16; }
    return r;
}

# step 105: `**` は `__pow__` へディスパッチする
class PowBox {
    v: int;
    def __init__(self, v: int) {
        self.v = v;
    }
    def __pow__(self, o: PowBox) -> PowBox {
        return PowBox((self.v * o.v) % 100);
    }
}
def t100() {
    a = PowBox(7);
    b = PowBox(6);
    c = a ** b;
    return c.v;
}

# step 108: Dict の要素へのメソッド呼び出し（d[k].append(v) が届く）
def t101() {
    d: Dict<str, [int]> = Dict(zero_array);
    d["a"] = [1];
    n = d["a"].append(2);
    i = 0;
    while (i < 20) { d["a"].append(i); i = i + 1; }
    return n * 100000 + d["a"].len * 1000 + d["a"].sum();
}
def t102() {
    d: Dict<str, [int]> = Dict(zero_array);
    d["new"].append(42);
    r = d["new"].len * 100 + d["new"][0];
    if (d.has("new")) { r = r + 10000; }
    return r;
}
kcell108 = [0];
def nextk108() -> str { kcell108[0] = kcell108[0] + 1; return "k"; }
def t103() {
    d: Dict<str, [int]> = Dict(zero_array);
    d[nextk108()].append(7);
    return kcell108[0] * 100 + d["k"][0];
}
def t104() {
    xs = [3, 1, 3, 2, 1, 3];
    pos: Dict<int, [int]> = Dict(zero_array);
    j = 0;
    for x in xs {
        pos[x].append(j);
        j = j + 1;
    }
    return pos[3].len * 10000 + pos[3][2] * 100 + pos[1].len * 10 + pos[2].len;
}
def t105() {
    d: Dict<str, [int]> = Dict(zero_array);
    d["a"] = [3, 1, 2];
    d["a"].sort();
    c = d["a"];
    d["a"].append(99);
    return d["a"].sum() * 1000 + d["a"][0] * 100 + c.len * 10 + d["a"].len;
}
def t106() {
    d: Dict<str, inf> = Dict(zero_inf);
    r = 0;
    if (d["x"] == 0) { r = r + 1; }
    d["x"] = INF;
    if (d["x"] + 1 == INF) { r = r + 2; }
    d["y"] = 5;
    if (d["y"] == 5) { r = r + 4; }
    if (d.len == 2) { r = r + 8; }
    return r;
}

# ---- step 120: DSU（prelude） ----
def t107() {
    d = DSU(5);
    r = 0;
    if (d.union(0, 1) == false) { r = r + 1; }
    if (d.union(1, 2) == false) { r = r + 2; }
    if (d.union(0, 2) == true) { r = r + 4; }
    if (d.same(0, 2)) { r = r + 8; }
    if (d.same(0, 3)) { r = r + 16; }
    r = r + d.size(0) * 100;
    r = r + d.size(3) * 1000;
    r = r + d.find(4) * 10000;
    if (d.find(2) == d.find(0)) { r = r + 100000; }
    return r;
}
def t108() {
    d = DSU(6);
    d.union(0, 1); d.union(2, 3); d.union(3, 4);
    gs = d.groups();
    r = gs.len;
    i = 0;
    while (i < gs.len) {
        r = r * 100 + gs[i].len;
        j = 0;
        while (j < gs[i].len) { r = r * 10 + gs[i][j]; j = j + 1; }
        i = i + 1;
    }
    e = DSU(0);
    r = r * 10 + e.groups().len;
    o = DSU(1);
    r = r * 10 + o.groups().len;
    r = r * 10 + o.size(0);
    return r;
}

# DSU の差分テスト用の決定的疑似乱数（LCG。seg 系と種を変える）
dsu_seed = 555444333;
def dsu_rnd(n: int) -> int {
    dsu_seed = (dsu_seed * 1103515245 + 12345) % 2147483648;
    return dsu_seed % n;
}

# DSU を愚直なラベル付けモデルと突き合わせる。モデルの union は
# 片方のラベルを全要素に塗り直す。根の同一性は実装依存なので、
# same の全ペア・size・groups（グループの並びと中身まで）で比較
# する。不一致の数を返す（0 が正常。比較回数が不足したら 999）
def dsu_diff(n: int, steps: int) -> int {
    d = DSU(n);
    lab = [0; n];
    i = 0;
    while (i < n) { lab[i] = i; i = i + 1; }
    bad = 0;
    cmps = 0;
    k = 0;
    while (k < steps) {
        o = dsu_rnd(3);
        x = dsu_rnd(n);
        y = dsu_rnd(n);
        if (o == 0) {
            was_same = d.union(x, y);
            if (was_same != (lab[x] == lab[y])) { bad = bad + 1; }
            if (lab[x] != lab[y]) {
                from = lab[y];
                to = lab[x];
                j = 0;
                while (j < n) { if (lab[j] == from) { lab[j] = to; } j = j + 1; }
            }
        } else if (o == 1) {
            cmps = cmps + 1;
            if (d.same(x, y) != (lab[x] == lab[y])) { bad = bad + 1; }
        } else {
            cnt = 0;
            j = 0;
            while (j < n) { if (lab[j] == lab[x]) { cnt = cnt + 1; } j = j + 1; }
            cmps = cmps + 1;
            if (d.size(x) != cnt) { bad = bad + 1; }
        }
        k = k + 1;
    }
    # 全ペアの same と groups を最後に通しで比較する
    x = 0;
    while (x < n) {
        y = 0;
        while (y < n) {
            cmps = cmps + 1;
            if (d.same(x, y) != (lab[x] == lab[y])) { bad = bad + 1; }
            y = y + 1;
        }
        x = x + 1;
    }
    gs = d.groups();
    seen = [0; n];
    gi = 0;
    while (gi < gs.len) {
        g = gs[gi];
        if (g.len == 0) { bad = bad + 1; }
        j = 0;
        while (j < g.len) {
            if (seen[g[j]] != 0) { bad = bad + 1; }
            seen[g[j]] = 1;
            if (lab[g[j]] != lab[g[0]]) { bad = bad + 1; }
            if (j > 0 && g[j] <= g[j - 1]) { bad = bad + 1; }
            j = j + 1;
        }
        gi = gi + 1;
    }
    i = 0;
    while (i < n) { if (seen[i] == 0) { bad = bad + 1; } i = i + 1; }
    if (cmps < 500) { return 999; }
    return bad;
}
def t109() {
    return dsu_diff(40, 3000) + dsu_diff(7, 1500) + dsu_diff(1, 2000);
}

# ---- step 121: mint99 / mint17（prelude） ----
def t110() {
    r = 0;
    if (mint99(-1).val() == 998244352) { r = r + 1; }
    if (mint99(998244353).val() == 0) { r = r + 2; }
    if (mint99(998244358).val() == 5) { r = r + 4; }
    if (mint99(-998244353).val() == 0) { r = r + 8; }
    if ((mint99(3) + mint99(4)).val() == 7) { r = r + 16; }
    if ((mint99(3) - mint99(5)).val() == 998244351) { r = r + 32; }
    if ((mint99(123456789) * mint99(987654321)).val() == 263684735) { r = r + 64; }
    if ((mint99(1) / mint99(2)).val() == 499122177) { r = r + 128; }
    if (mint99(2).inv().val() == 499122177) { r = r + 256; }
    if ((mint99(2) ** 10).val() == 1024) { r = r + 512; }
    if ((mint99(2) ** -1).val() == 499122177) { r = r + 1024; }
    if ((mint99(2) ** -3).val() == 873463809) { r = r + 2048; }
    if ((-mint99(1)).val() == 998244352) { r = r + 4096; }
    if ((5 + mint99(1)).val() == 6) { r = r + 8192; }
    if ((mint99(1) + 5).val() == 6) { r = r + 16384; }
    if ((10 - mint99(3)).val() == 7) { r = r + 32768; }
    if ((mint99(3) - 10).val() == 998244346) { r = r + 65536; }
    if ((3 * mint99(7)).val() == 21) { r = r + 131072; }
    if ((mint99(7) * 3).val() == 21) { r = r + 262144; }
    if ((mint99(6) * 1000000000000).val() == 551438470) { r = r + 524288; }
    if ((1 / mint99(2)).val() == 499122177) { r = r + 1048576; }
    if ((mint99(1) / 2).val() == 499122177) { r = r + 2097152; }
    if (mint99(5) == 5) { r = r + 4194304; }
    if (5 == mint99(5)) { r = r + 8388608; }
    if (mint99(5) != 6) { r = r + 16777216; }
    if (6 != mint99(5)) { r = r + 33554432; }
    if (mint99(5) == 998244358) { r = r + 67108864; }
    m = mint99(1);
    m += 2; m *= 10; m -= 5; m **= 2;
    if (m.val() == 625) { r = r + 134217728; }
    if (mint99(0)) { r = r + 1000000000; }
    if (mint99(3)) { r = r + 268435456; }
    if (mint99(42).__str__() == "42") { r = r + 536870912; }
    return r;
}
def t111() {
    r = 0;
    if (mint17(-1).val() == 1000000006) { r = r + 1; }
    if (mint17(1000000007).val() == 0) { r = r + 2; }
    if (mint17(2).inv().val() == 500000004) { r = r + 4; }
    if ((mint17(1) / mint17(2)).val() == 500000004) { r = r + 8; }
    if ((mint17(2) ** -1).val() == 500000004) { r = r + 16; }
    if ((mint17(3) * mint17(5)).val() == 15) { r = r + 32; }
    if ((2 * mint17(3)).val() == 6) { r = r + 64; }
    if ((mint17(10) - 15).val() == 1000000002) { r = r + 128; }
    if (mint17(7) == 7) { r = r + 256; }
    if (7 == mint17(7)) { r = r + 512; }
    if ((mint17(2) ** 10).val() == 1024) { r = r + 1024; }
    return r;
}

# mint の差分テスト用の決定的疑似乱数と、int だけで書いた参照モデル
# （累乗は二分累乗、逆元は拡張ユークリッド。prelude のフェルマー
# 小定理とは独立の計算で突き合わせる）
mint_seed = 987654321;
def mint_rnd(n: int) -> int {
    mint_seed = (mint_seed * 1103515245 + 12345) % 2147483648;
    return mint_seed % n;
}
def mint_model_pow(a: int, e: int, p: int) -> int {
    r = 1 % p;
    b = a % p;
    while (e > 0) {
        if (e % 2 == 1) { r = r * b % p; }
        b = b * b % p;
        e = e / 2;
    }
    return r;
}
def mint_model_inv(a: int, p: int) -> int {
    aa = a % p;
    b = p;
    x = 1;
    y = 0;
    while (b != 0) {
        q = aa / b;
        t = b; b = aa % b; aa = t;
        t = y; y = x - q * y; x = t;
    }
    return x % p;
}
def mint99_diff(steps: int) -> int {
    p = 998244353;
    bad = 0;
    m = mint99(0);
    v = 0;
    k = 0;
    while (k < steps) {
        o = mint_rnd(6);
        a = mint_rnd(2000000000);
        if (o == 0) {
            m = m + mint99(a);
            v = (v + a) % p;
        } else if (o == 1) {
            m = m - a;
            v = (v - a) % p;
        } else if (o == 2) {
            m = a * m;
            v = (a % p) * v % p;
        } else if (o == 3) {
            d = (a % (p - 1)) + 1;
            m = m / mint99(d);
            v = v * mint_model_inv(d, p) % p;
        } else if (o == 4) {
            e = mint_rnd(20);
            m = m ** e;
            v = mint_model_pow(v, e, p);
        } else {
            e = mint_rnd(10) + 1;
            if (v != 0) {
                m = m ** (0 - e);
                v = mint_model_pow(mint_model_inv(v, p), e, p);
            } else {
                m = m + 1;
                v = (v + 1) % p;
            }
        }
        if (m.val() != v) { bad = bad + 1; }
        if (!(m == v)) { bad = bad + 1; }
        if (!(v == m)) { bad = bad + 1; }
        k = k + 1;
    }
    return bad;
}
def mint17_diff(steps: int) -> int {
    p = 1000000007;
    bad = 0;
    m = mint17(0);
    v = 0;
    k = 0;
    while (k < steps) {
        o = mint_rnd(6);
        a = mint_rnd(2000000000);
        if (o == 0) {
            m = m + mint17(a);
            v = (v + a) % p;
        } else if (o == 1) {
            m = m - a;
            v = (v - a) % p;
        } else if (o == 2) {
            m = a * m;
            v = (a % p) * v % p;
        } else if (o == 3) {
            d = (a % (p - 1)) + 1;
            m = m / mint17(d);
            v = v * mint_model_inv(d, p) % p;
        } else if (o == 4) {
            e = mint_rnd(20);
            m = m ** e;
            v = mint_model_pow(v, e, p);
        } else {
            e = mint_rnd(10) + 1;
            if (v != 0) {
                m = m ** (0 - e);
                v = mint_model_pow(mint_model_inv(v, p), e, p);
            } else {
                m = m + 1;
                v = (v + 1) % p;
            }
        }
        if (m.val() != v) { bad = bad + 1; }
        if (!(m == v)) { bad = bad + 1; }
        if (!(v == m)) { bad = bad + 1; }
        k = k + 1;
    }
    return bad;
}
def t112() {
    return mint99_diff(3000) + mint17_diff(3000);
}

# step 121 の境界（Luna レビュー P2 / P3）: int 最小値での正規化と、
# 最小値の負の指数。期待値は Python の剰余・pow(a, -2**63, p) で確認
def t113() {
    lo = -9223372036854775807 - 1;
    r = 0;
    if (mint99(lo).val() != 532218398) { r = r + 1; }
    if (mint17(lo).val() != 708828003) { r = r + 2; }
    if (mint99(lo) != lo) { r = r + 4; }
    if ((mint99(2) ** lo).val() != 915251816) { r = r + 8; }
    return r;
}

# step 124: Heap<T>（最小ヒープ）
def t114() {
    # int の push / pop 順序（重複あり）。小さい順に全部出る
    h = Heap<int>();
    xs = [5, 1, 4, 1, 5, 9, 2, 6, 3, 0];
    i = 0;
    while (i < xs.len) { h.push(xs[i]); i = i + 1; }
    s = 0;
    while (h) { s = s * 10 + h.pop(); }
    return s;
}

def t115() {
    # Pos2 は辞書順: 第1成分が同点なら第2成分の小さい順。peek は
    # 取り出さない
    h = Heap<Pos2>();
    h.push(Pos2(3, 9));
    h.push(Pos2(3, 2));
    h.push(Pos2(1, 7));
    h.push(Pos2(3, 2));
    s = 0;
    p = h.peek();
    s = s * 10 + p.x;
    s = s * 10 + p.y;
    while (h) {
        q = h.pop();
        s = s * 10 + q.x;
        s = s * 10 + q.y;
    }
    return s + h.len;
}

def t116() {
    # push と pop の混在、len と __bool__ の遷移、空にした後の再利用
    h = Heap<int>();
    r = 0;
    if (h) { r = r + 1; }
    h.push(4);
    h.push(2);
    if (h.len != 2) { r = r + 2; }
    if (h.pop() != 2) { r = r + 4; }
    h.push(1);
    h.push(3);
    if (h.peek() != 1) { r = r + 8; }
    if (h.pop() != 1) { r = r + 16; }
    if (h.pop() != 3) { r = r + 32; }
    if (h.pop() != 4) { r = r + 64; }
    if (h) { r = r + 128; }
    if (h.len != 0) { r = r + 256; }
    h.push(7);
    if (h.pop() != 7) { r = r + 512; }
    return r;
}

def t117() {
    # `<-`: pq <- x が push、x <- pq が pop（step 66 の dunder 配線）
    h = Heap<int>();
    h <- 4;
    h <- 1;
    h <- 3;
    a <- h;
    b = h.pop();
    h <- 2;
    c <- h;
    return a * 1000 + b * 100 + c * 10 + h.len;
}

def t118() {
    # 差分: 決定的シードのランダム列を全部 push して全部 pop した列が
    # sorted() と一致する
    h = Heap<int>();
    xs: [int] = [];
    s = 12345;
    i = 0;
    while (i < 500) {
        s = (s * 1103515245 + 12345) % 2147483648;
        xs.append(s % 1000);
        i = i + 1;
    }
    i = 0;
    while (i < xs.len) { h.push(xs[i]); i = i + 1; }
    ys = xs.sorted();
    bad = 0;
    sum = 0;
    i = 0;
    while (h) {
        v = h.pop();
        if (v != ys[i]) { bad = bad + 1; }
        sum = sum + v * (i + 1);
        i = i + 1;
    }
    return bad * 1000000000 + sum % 1000000000;
}

def t119() {
    # 差分（混在操作）: 素朴なモデル（配列を線形走査して最小を抜く）と
    # 各ステップで peek / pop / len が一致する
    h = Heap<int>();
    m: [int] = [];
    s = 999331;
    bad = 0;
    i = 0;
    while (i < 300) {
        s = (s * 1103515245 + 12345) % 2147483648;
        if (m.len == 0 || s % 3 != 0) {
            v = s % 100;
            h.push(v);
            m.append(v);
        } else {
            mi = 0;
            j = 1;
            while (j < m.len) {
                if (m[j] < m[mi]) { mi = j; }
                j = j + 1;
            }
            if (h.peek() != m[mi]) { bad = bad + 1; }
            if (h.pop() != m[mi]) { bad = bad + 1; }
            m = m[0:mi] + m[mi + 1:m.len];
        }
        if (h.len != m.len) { bad = bad + 1; }
        i = i + 1;
    }
    return bad;
}

def t120() {
    # Dijkstra の差分: Heap を使う Dijkstra と素朴な O(n^2) Dijkstra で
    # 距離が一致する（小さいランダムグラフ、決定的シード）
    n = 12;
    g: [[Pos2]] = [];
    i = 0;
    while (i < n) { g.append([]); i = i + 1; }
    s = 424243;
    i = 0;
    while (i < n) {
        j = i + 1;
        while (j < n) {
            s = (s * 1103515245 + 12345) % 2147483648;
            if (s % 5 < 2) {
                w = s % 9 + 1;
                g[i].append(Pos2(j, w));
                g[j].append(Pos2(i, w));
            }
            j = j + 1;
        }
        i = i + 1;
    }
    big = 1000000000;
    d1 = [big] * n;
    d1[0] = 0;
    pq = Heap<Pos2>();
    pq.push(Pos2(0, 0));
    while (pq) {
        p = pq.pop();
        if (p.x != d1[p.y]) { continue; }
        k = 0;
        while (k < g[p.y].len) {
            e = g[p.y][k];
            nd = p.x + e.y;
            if (nd < d1[e.x]) {
                d1[e.x] = nd;
                pq.push(Pos2(nd, e.x));
            }
            k = k + 1;
        }
    }
    d2 = [big] * n;
    d2[0] = 0;
    used = [0] * n;
    rep = 0;
    while (rep < n) {
        v = -1;
        i = 0;
        while (i < n) {
            if (used[i] == 0 && (v == -1 || d2[i] < d2[v])) { v = i; }
            i = i + 1;
        }
        if (v == -1 || d2[v] == big) { break; }
        used[v] = 1;
        k = 0;
        while (k < g[v].len) {
            e = g[v][k];
            if (d2[v] + e.y < d2[e.x]) { d2[e.x] = d2[v] + e.y; }
            k = k + 1;
        }
        rep = rep + 1;
    }
    bad = 0;
    sum = 0;
    i = 0;
    while (i < n) {
        if (d1[i] != d2[i]) { bad = bad + 1; }
        sum = sum + d1[i] * (i + 1);
        i = i + 1;
    }
    return bad * 1000000000 + sum % 1000000000;
}

def t121() {
    # str の Heap（辞書順）
    h = Heap<str>();
    h.push("pear");
    h.push("apple");
    h.push("orange");
    h.push("apple");
    r = 0;
    if (h.pop() != "apple") { r = r + 1; }
    if (h.pop() != "apple") { r = r + 2; }
    if (h.pop() != "orange") { r = r + 4; }
    if (h.pop() != "pear") { r = r + 8; }
    return r + h.len;
}

class W {
    v: int;
    def __init__(self, v: int) { self.v = v; }
    def __lt__(self, o: W) -> bool { return self.v < o.v; }
    def __eq__(self, o: W) -> bool { return self.v == o.v; }
}

def t122() {
    # 自作クラス（__lt__ を持つ型）の Heap
    h = Heap<W>();
    h.push(W(3));
    h.push(W(1));
    h.push(W(2));
    return h.pop().v * 100 + h.pop().v * 10 + h.pop().v;
}

# ---- step 125: インスタンスの生成管理の回帰（解放が値の意味を
# 変えないこと。解放そのものの確認は leakcheck / ASan 側） ----

class G125 {
    v: int;
    child: G125;
    a: [int];
    def __init__(self, v: int) { self.v = v; self.child = self; self.a = [10, 20, 30]; }
    def identity(self) -> G125 { return self; }
    def mk(self, k: int) -> G125 { c = G125(k); return c; }
}

def t123() {
    # 別名束縛の後に元の変数を付け替えても、別名は旧い値を指す
    x = G125(42);
    y = x;
    x = G125(1);
    return y.v * 100 + x.v;
}

class Box125 {
    a: [G125];
    def __init__(self) { self.a = [G125(0); 4]; }
    def store(self, x: G125) { self.a[1] = x; }
}

def t124() {
    # 保持するメソッドへ渡した値は、呼び出し側の付け替えで
    # 解放されない
    b = Box125();
    x = G125(42);
    b.store(x);
    x = G125(1);
    return b.a[1].v;
}

g125reg: [Pub125] = [];

class Pub125 {
    v: int;
    def __init__(self, v: int) { self.v = v; g125reg.append(self); }
}

def t125() {
    # __init__ が self を公開するクラスの構築値は生成扱いされず、
    # 付け替えでも解放されない
    p = Pub125(42);
    p = Pub125(1);
    return g125reg[0].v * 100 + g125reg[1].v;
}

def t126() {
    # identity（self を返すメソッド）の結果は生成ではない
    x = G125(42);
    y = x.identity();
    x = G125(1);
    return y.v;
}

def t127() {
    # 派生アドレス（&x.f / &x.a[i]）が外へ出たら付け替えで
    # 解放されない
    x = G125(42);
    p = &x.v;
    x = G125(1);
    q = &x.a[1];
    x = G125(2);
    return *p * 100 + *q;
}

def t128() {
    # a.child = b の後に a がスコープ終了で解放されても、
    # クラス型フィールドの b は深く解放されない
    b = G125(42);
    r = 0;
    {
        a = G125(1);
        a.child = b;
        r = a.child.v;
    }
    return r * 100 + b.v;
}

def t129() {
    # 生成の付け替えループと Deque の出し入れ（BFS の形の縮小版）
    q = Deque<Pos2>();
    q <- {0, 0};
    acc = 0;
    n = 0;
    while (n < 20) {
        now <- q;
        acc = acc + now.x;
        nxt = now + {1, 1};
        q <- nxt;
        n = n + 1;
    }
    return acc;
}

def t130() {
    # [fill; n] の共有 fill は、作った文の後で読んでも生きている
    acc = 0;
    i = 0;
    while (i < 100) {
        arr = [G125(3); 10];
        acc = acc + arr[5].v;
        i = i + 1;
    }
    return acc;
}

def t131() {
    # returns_owned なメソッドの結果の付け替えと、捨てられる
    # 一時値（レシーバ位置・引数位置）
    x = G125(1);
    acc = 0;
    i = 0;
    while (i < 100) {
        x = x.mk(i);
        acc = acc + x.mk(1).v;
        i = i + 1;
    }
    return acc + x.v;
}

# ---- step 125 修正ラウンド: fill の格納扱い・連鎖比較の退避束縛・
# 別名と return 移転の固定 ----

class F125 {
    v: int;
    def __init__(self, v: int) { self.v = v; }
}

def f125_build() -> [F125] {
    x = F125(5);
    a = [x; 3];
    return a;
}

def t132() {
    # [fill; n] の fill は全スロットで共有される格納。fill を作った
    # 保持変数が関数終了で死んでも、配列の要素は生きている
    a = f125_build();
    return a[0].v + a[1].v + a[2].v;
}

def t133() {
    # 同じ形で、保持変数がブロック終了で死ぬ場合
    a: [F125] = [F125(0); 1];
    {
        x = F125(5);
        a = [x; 3];
    }
    return a[0].v + a[1].v + a[2].v;
}

def f125_alias() -> F125 {
    x = F125(42);
    y = x;
    return x;
}

def t134() {
    # 別名束縛のある名前付きローカルの return（p1 の形）。要約側は
    # owned と言い、生成側は移転を取らずフラグを落とす。解放は
    # 呼び出し側の所有でちょうど1回だけ起きる
    c = f125_alias();
    d = f125_alias();
    return c.v * 100 + d.v;
}

def f125_make() -> F125 {
    x = F125(7);
    return x;
}

def t135() {
    # 名前付きローカルの return 移転（p2 の形）。callee はスロットを
    # 空にして返し、呼び出し側が所有して解放する（二重解放なし）
    c = f125_make();
    d = f125_make();
    return c.v * 100 + d.v;
}

g125fill: [F125] = [];

def f125_fillret() -> F125 {
    x = F125(5);
    a = [x; 3];
    g125fill = a;
    return x;
}

def t136() {
    # fill で格納された候補は returns_owned にならない（配列が
    # グローバルへ逃げているため、戻り値を呼び出し側が解放すると
    # 配列側が宙に浮く）
    r = 0;
    {
        c = f125_fillret();
        r = c.v;
    }
    return r * 1000 + g125fill[0].v * 100 + g125fill[1].v * 10 + g125fill[2].v;
}

g125sink: [R125] = [];

class R125 {
    v: int;
    def __init__(self, v: int) { self.v = v; }
    def __lt__(self, o: R125) -> bool {
        g125sink.append(o);
        return self.v < o.v;
    }
}

def t137() {
    # 連鎖比較の中間オペランドは退避束縛を経て、保持する演算子の
    # 引数へ流れる。退避が透過と誤判定されると付け替えで解放
    # されてしまう
    base = g125sink.len;
    lo = R125(1);
    mid = R125(5);
    hi = R125(9);
    r = 0;
    if (lo < mid < hi) {
        r = 1;
    }
    lo = R125(10);
    mid = R125(50);
    hi = R125(90);
    return r * 10000 + g125sink[base].v * 100 + g125sink[base + 1].v;
}

def f125_check2(a: R125, o: R125, b: R125) -> bool {
    return a < o < b;
}

def t138() {
    # 同じ流れが関数の引数要約を通る形: 連鎖比較の中で引数が
    # 保持される場合、呼び出し側でも引数はエスケープ扱いになる
    base = g125sink.len;
    lo = R125(1);
    mid = R125(5);
    hi = R125(9);
    r = 0;
    if (f125_check2(lo, mid, hi)) {
        r = 1;
    }
    mid = R125(50);
    return r * 10000 + g125sink[base].v * 100 + g125sink[base + 1].v;
}

def f125_make2() -> R125 {
    x = R125(5);
    lo = R125(1);
    hi = R125(9);
    b = lo < x < hi;
    return x;
}

def t139() {
    # 連鎖比較の中で保持された候補は returns_owned にならない
    base = g125sink.len;
    c = f125_make2();
    r = c.v;
    c = f125_make2();
    return r * 10000 + g125sink[base].v * 100 + g125sink[base + 1].v;
}

g125lamreg: [F125] = [];
g125lam: F125 = F125(0);

def t140() {
    # ラムダ本体からのグローバル参照も単一アクセス解析に数え
    # られる。数えられないと、トップレベル側でそのグローバルが
    # 所有扱いされ、ラムダが保持した旧い値が付け替えで解放
    # されてしまう
    f = fn() -> int {
        g125lamreg.append(g125lam);
        return 0;
    };
    g125lam = F125(42);
    dummy = f();
    g125lam = F125(1);
    return g125lamreg[0].v + dummy;
}

g125greg: [Gen125<int>] = [];

class Gen125<T> {
    v: T;
    def __init__(self, v0: T) {
        self.v = v0;
        g125greg.append(self);
    }
}

def t141() {
    # ジェネリッククラスの構築でも __init__ の保持要約が効く
    # （実体化された __init__ が解決され、その param_escape で
    # コンストラクタの門が判定される）
    x = Gen125<int>(42);
    x = Gen125<int>(1);
    return g125greg[0].v * 100 + g125greg[1].v;
}

g125fill2: [F125] = [];

def f125_putfill(p: F125) {
    a = [p; 2];
    g125fill2 = a;
}

def t142() {
    # 引数が fill 経由で格納される場合も、引数の保持要約に
    # エスケープとして現れる（呼び出し側は実引数を所有し続けない）
    x = F125(5);
    f125_putfill(x);
    x = F125(1);
    return g125fill2[0].v * 10 + g125fill2[1].v;
}

def f125_churn() {
    # 解放されたチャンクが再利用されるよう、同サイズの生成を
    # 作っては付け替える。解放後使用があると、保持したはずの
    # 値がこちらの値で上書きされて見える
    i@20: tmp = F125(1000 + i);
}

def f125_build_assign_fill() -> [F125] {
    x = F125(0);
    a = [(x = F125(5)); 2];
    return a;
}

def t143() {
    # fill が代入式で新規生成を束縛する形（ラウンド2 の p4a）。
    # 束縛された生成は fill への格納でエスケープしなければなら
    # ない。格納が見えないと、build 終了時の x の死亡処理で
    # 解放され、配列が解放済みを参照する
    a = f125_build_assign_fill();
    f125_churn();
    return a[0].v + a[1].v;
}

def f125_build_self_fill() -> [F125] {
    x = F125(5);
    a = [(x = x); 2];
    return a;
}

def t144() {
    # fill が自分自身への束縛式の形。素読みの自己束縛例外は
    # 束縛そのものの話で、fill への格納は別途エスケープになる
    a = f125_build_self_fill();
    f125_churn();
    return a[0].v + a[1].v;
}

def f125_build_nested_fill() -> [F125] {
    x = F125(0);
    y = F125(1);
    a = [(y = (x = F125(5))); 2];
    return a;
}

def t145() {
    # fill が入れ子の束縛式の形。内側の束縛が作った生成が、
    # 外側の束縛を経て fill へ届く
    a = f125_build_nested_fill();
    f125_churn();
    return a[0].v + a[1].v;
}

def f125_make5() -> F125 {
    return F125(5);
}

def f125_build_owned_fill() -> [F125] {
    x = F125(0);
    a = [(x = f125_make5()); 2];
    return a;
}

def t146() {
    # fill が returns_owned 呼び出しの結果を束縛する形。束縛
    # された生成は fill への格納でエスケープする
    a = f125_build_owned_fill();
    f125_churn();
    return a[0].v + a[1].v;
}

def f125_build_assign_elem() -> [F125] {
    x = F125(0);
    a = [(x = F125(5)), F125(1)];
    return a;
}

def t147() {
    # 配列リテラルの要素が束縛式の形（fill と同じ格納位置）
    a = f125_build_assign_elem();
    f125_churn();
    return a[0].v + a[1].v;
}

def f125_build_assign_append() -> [F125] {
    x = F125(0);
    a: [F125] = [];
    a.append((x = F125(5)));
    return a;
}

def t148() {
    # append の引数が束縛式の形
    a = f125_build_assign_append();
    f125_churn();
    return a[0].v;
}

def f125_build_assign_bind() -> F125 {
    x = F125(0);
    y = (x = F125(5));
    return y;
}

def t149() {
    # 右辺が束縛式の束縛。届いた生成は y へ別名として入り、
    # x の死亡処理では解放されない
    c = f125_build_assign_bind();
    f125_churn();
    return c.v;
}

def f125_build_assign_return() -> F125 {
    x = F125(0);
    return (x = F125(5));
}

def t150() {
    # return の子が束縛式の形。届いた生成は呼び出し側へ渡る
    c = f125_build_assign_return();
    f125_churn();
    return c.v;
}

class B125 {
    f: F125;
    def __init__(self, f0: F125) { self.f = f0; }
    def setf(self, v: F125) { self.f = v; }
}

def f125_build_assign_field() -> B125 {
    x = F125(0);
    b = B125(F125(1));
    b.f = (x = F125(5));
    return b;
}

def t151() {
    # フィールド格納の右辺が束縛式の形
    b = f125_build_assign_field();
    f125_churn();
    return b.f.v;
}

def f125_build_assign_arg() -> B125 {
    x = F125(0);
    b = B125(F125(1));
    b.setf((x = F125(5)));
    return b;
}

def t152() {
    # 保持するメソッドの引数が束縛式の形
    b = f125_build_assign_arg();
    f125_churn();
    return b.f.v;
}

def f125_zero() -> F125 {
    return F125(0);
}

def f125_build_assign_dict() -> Dict<int, F125> {
    x = F125(0);
    d: Dict<int, F125> = Dict(f125_zero);
    d[1] = (x = F125(5));
    return d;
}

def t153() {
    # Dict への格納（__setitem__ 書き換え経由）が束縛式の形
    d = f125_build_assign_dict();
    f125_churn();
    return d[1].v;
}

def f125_build_assign_arrow() -> Deque<F125> {
    x = F125(0);
    q: Deque<F125> = Deque(f125_zero);
    q <- (x = F125(5));
    return q;
}

def t154() {
    # 矢印（__push_back__ 書き換え経由）の値が束縛式の形
    q = f125_build_assign_arrow();
    f125_churn();
    v <- q;
    return v.v;
}

class S125 {
    a: [F125];
    def __init__(self) { self.a = []; }
    def __push_back__(self, v: F125) -> S125 {
        self.a.append(v);
        return self;
    }
}

def f125_build_assign_arrow2() -> S125 {
    x = F125(0);
    s = S125();
    s <- (x = F125(5));
    return s;
}

def t155() {
    # 同じ矢印でも、書き換え後の呼び出しノードは args と
    # right_child の両方から同じ束縛に届く。束縛記録が複数
    # できても、エスケープの印は全件に付かなければならない
    s = f125_build_assign_arrow2();
    f125_churn();
    return s.a[0].v;
}

g125store: F125 = F125(0);

def f125_setg() {
    x = F125(1);
    g125store = (x = F125(5));
}

def t156() {
    # グローバル格納の右辺が束縛式の形
    f125_setg();
    f125_churn();
    return g125store.v;
}

class H125 {
    v: int;
    def __init__(self, v: int) { self.v = v; }
    def into(self, &a: [H125]) { a.append(self); }
}

def f125_build_assign_receiver() -> [H125] {
    x = H125(0);
    a: [H125] = [];
    (x = H125(5)).into(a);
    return a;
}

def t157() {
    # self を保持するメソッドのレシーバが束縛式の形
    a = f125_build_assign_receiver();
    i@20: tmp = H125(1000 + i);
    return a[0].v;
}

def f125_build_assign_index() -> [F125] {
    x = F125(0);
    a = [F125(1), F125(2)];
    a[0] = (x = F125(5));
    return a;
}

def t158() {
    # 添え字格納の右辺が束縛式の形
    a = f125_build_assign_index();
    f125_churn();
    return a[0].v + a[1].v;
}

# ---- step 126: 場所の置換ドロップ（126a）と Dict append 融合（126b） ----

class B126 {
    f: [int];
    def __init__(self) {
        self.f = [];
    }
}

def t159() {
    # Dict スロットの上書きで追い出される旧値が落ちる（126a）。
    # 漏れ自体は test.sh の one_leak_test が上限付きで見る
    d = Dict<str, [int]>(fn() -> [int] { return []; });
    i@100:
        d["k"] = [i; 3];
    return d["k"].len * 1000 + d["k"][0] + d["k"][2];
}

def t160() {
    # フィールドの上書きで追い出される旧値が落ちる（126a）
    b = B126();
    i@100:
        b.f = [i; 2];
    return b.f.len * 100 + b.f[0];
}

def t161() {
    # 自己代入で壊れない（126a）: フィールドと Dict スロット
    b = B126();
    b.f = [1, 2, 3];
    i@50:
        b.f = b.f;
    d = Dict<str, [int]>(fn() -> [int] { return []; });
    d["k"] = [4, 5];
    i@50:
        d["k"] = d["k"];
    return b.f.len * 100 + b.f[2] * 10 + d["k"].len + d["k"][1];
}

class H126 {
    a: [int];
    def __init__(self) {
        self.a = [];
    }
    def grow(self, n: int) {
        i@n:
            self.a.append(i);
    }
}

def t162() {
    # フィールドの配列への append の成長で旧バッキングが
    # 落ちる（126a。Heap の伸長と同じ形）
    h = H126();
    h.grow(1000);
    s = 0;
    i@1000:
        s += h.a[i];
    return s;
}

def t163() {
    # 一時配列（getitem のコピー）からの要素束縛で一時値が
    # 落ちる（126a の hoist 切り分け）
    d = Dict<str, [Pos2]>(fn() -> [Pos2] { return []; });
    i@100:
        d["k"].append({i, i * 2});
    s = 0;
    i@100:
        p = d["k"][i];
        s += p.y;
    return s;
}

class I126 {
    v: int;
    def __init__(self, v: int) {
        self.v = v;
    }
}

class O126 {
    inst: I126;
    arr: [int];
    n: int;
    def __init__(self) {
        self.inst = I126(42);
        self.arr = [5, 6, 7];
        self.n = 11;
    }
}

def f126_outer() -> O126 {
    return O126();
}

def t164() {
    # 一時オブジェクトからのフィールド読み（126a）: クラス
    # 参照・スカラー・配列（複製）とも、結果を確保すれば
    # 基底を生かし続けなくてよい
    p = f126_outer().inst;
    a = f126_outer().arr;
    return p.v * 1000 + f126_outer().n * 10 + a[1];
}

def t165() {
    # 値セマンティクスの不変条件: 読み出したコピーを書き換
    # えても格納値は変わらない。融合 append の後も同じ
    d = Dict<str, [int]>(fn() -> [int] { return []; });
    j@5:
        d["k"].append(j);
    x = d["k"];
    x[0] = 99;
    x.append(7);
    return d["k"][0] * 100 + d["k"].len;
}

def t166() {
    # イテレータの捕捉: 要素の __iter__ は従来形（コピーの
    # 上）で得るため、後の append は反復に見えない
    d = Dict<str, [int]>(fn() -> [int] { return []; });
    j@3:
        d["k"].append(j + 1);
    it = d["k"].__iter__();
    d["k"].append(99);
    s = 0;
    while (it.__has_next__()) {
        s = s * 10 + it.__next__();
    }
    return s * 100 + d["k"].len;
}

g126 = Dict<str, [int]>(fn() -> [int] { return []; });

def f126_side() -> int {
    g126["k"].append(1);
    return 2;
}

def t167() {
    # 融合のゲート: 引数の中の呼び出しが同じキーへ書く形は
    # 従来形（スナップショット→公開）になる。[0] へ 1 が
    # 入ってから 2 が公開されるのではなく、[0, 2] になる
    g126["k"] = [0];
    g126["k"].append(f126_side());
    return g126["k"].len * 100 + g126["k"][0] * 10 + g126["k"][1];
}

def t168() {
    # 融合: ミス＋工場と複数キー
    d = Dict<str, [int]>(fn() -> [int] { return [7]; });
    d["a"].append(1);
    d["b"].append(2);
    d["a"].append(3);
    return d["a"].len * 1000 + d["b"].len * 100 + d["a"][0] * 10 + d["a"][2];
}

def f126_inner() -> Dict<str, [int]> {
    return Dict<str, [int]>(fn() -> [int] { return []; });
}

def t169() {
    # 融合: 入れ子の Dict の要素への append と、戻り値
    # （新しい長さ）
    d = Dict<str, Dict<str, [int]>>(f126_inner);
    n = d["a"]["b"].append(5);
    m = d["a"]["b"].append(6);
    return n * 1000 + m * 100 + d["a"]["b"][0] * 10 + d["a"]["b"][1];
}

def t170() {
    # 借用ループの本体でのフィールド付け替え・append は
    # ピンの対象（反復が読んでいるブロックを解放しない）
    b = B126();
    b.f = [1, 2, 3];
    s = 0;
    n = 0;
    for x in b.f {
        s += x;
        n += 1;
        if (n == 1) {
            b.f = [10, 20, 30, 40];
        }
    }
    s2 = 0;
    for y in b.f {
        s2 += y;
        if (y == 10) {
            b.f.append(50);
        }
    }
    return s * 10000 + n * 1000 + s2 * 10 + b.f.len;
}

def f126_mk() -> [Pos2] {
    return [{10, 1}, {20, 2}, {30, 3}];
}

def t171() {
    # 安全添え字の一時基底（ヒット・ミス・負の添え字と
    # bool 形）
    r = 0;
    if (f126_mk()?[1] == {20, 2}) {
        r += 1;
    }
    if (f126_mk()?[7] == {20, 2}) {
        r += 100;
    }
    if (f126_mk()?[0 - 1] == {10, 1}) {
        r += 10000;
    }
    x = f126_mk()?[2];
    if (x) {
        r += 10;
    }
    return r;
}

def t172() {
    # [char] 値への融合 append（要素サイズ1バイトの形）
    d = Dict<str, [char]>(fn() -> [char] { return []; });
    d["k"].append(97);
    d["k"].append(98);
    return d["k"].len * 100 + d["k"][0];
}

g126box = B126();

def t173() {
    # グローバルオブジェクトのフィールド上書き（126a）
    i@50:
        g126box.f = [i; 2];
    return g126box.f.len * 100 + g126box.f[0];
}

def t174() {
    # 融合の引数が配列リテラルの中の構築（自明な __init__）
    # でも効き、値が正しい
    d = Dict<str, [Pos2]>(fn() -> [Pos2] { return []; });
    i@50:
        d["k"].append({i, i + 1});
    return d["k"].len * 1000 + d["k"][49].x + d["k"][49].y;
}

# ---- step 150: frac（prelude）と `//` 演算子 ----
def t175() {
    r = 0;
    if (frac(1, 2) + frac(1, 3) == frac(5, 6)) { r = r + 1; }
    if (frac(2, 4) == frac(1, 2)) { r = r + 2; }
    if (frac(6, 3) == 2) { r = r + 4; }
    if (frac(-1, 2) == frac(1, -2)) { r = r + 8; }
    if (frac(0, 5) == 0 && frac(0, 5).den() == 1) { r = r + 16; }
    if (frac(6, 4).num() == 3 && frac(6, 4).den() == 2) { r = r + 32; }
    if (1//2 + 1//3 == frac(5, 6)) { r = r + 64; }
    if (1//2//3 == frac(1, 6)) { r = r + 128; }
    if (6//3 == 2) { r = r + 256; }
    if (2 + 1//2 == frac(5, 2)) { r = r + 512; }
    if (frac(1, 2) // 2 == frac(1, 4)) { r = r + 1024; }
    if (3 // frac(1, 2) == 6) { r = r + 2048; }
    if (frac(1, 2) + 1 == frac(3, 2) && 1 + frac(1, 2) == frac(3, 2)) { r = r + 4096; }
    if (2 * frac(1, 3) == frac(2, 3) && frac(1, 3) * 2 == frac(2, 3)) { r = r + 8192; }
    if (1 / frac(1, 2) == 2 && frac(1, 2) / 2 == frac(1, 4)) { r = r + 16384; }
    if (frac(1, 3) < frac(1, 2) && frac(1, 2) <= frac(1, 2)
            && frac(3, 2) > 1 && 1 < frac(3, 2) && frac(3, 2) >= frac(3, 2)
            && !(frac(1, 2) < frac(1, 3)) && frac(1, 2) != frac(1, 3)) { r = r + 32768; }
    if (frac(2, 3) ** 3 == frac(8, 27) && frac(2, 3) ** -2 == frac(9, 4)
            && frac(2, 3) ** 0 == 1) { r = r + 65536; }
    if (frac(1, 2).inv() == 2 && frac(-2, 3).inv() == frac(-3, 2)) { r = r + 131072; }
    if (-frac(1, 2) == frac(-1, 2) && -frac(-1, 2) == frac(1, 2)) { r = r + 262144; }
    f = frac(1, 2);
    f += frac(1, 3);
    ok = f == frac(5, 6);
    f *= 6;
    ok = ok && f == 5;
    f -= 2;
    ok = ok && f == 3;
    f /= 2;
    ok = ok && f == frac(3, 2);
    f **= 2;
    ok = ok && f == frac(9, 4);
    f //= 3;
    ok = ok && f == frac(3, 4);
    if (ok) { r = r + 524288; }
    if (frac(1, 3).decimal(10) == "0.3333333333"
            && frac(2, 3).decimal(5) == "0.66667"
            && frac(-7, 2).decimal(3) == "-3.500"
            && frac(-1, 3).decimal(2) == "-0.33"
            && frac(99, 100).decimal(1) == "1.0"
            && frac(7, 2).decimal(0) == "4") { r = r + 1048576; }
    if (frac(3, 2).__str__() == "3/2" && frac(4, 2).__str__() == "2"
            && frac(-1, 2).__str__() == "-1/2"
            && frac(0, 7).__str__() == "0") { r = r + 2097152; }
    d: Dict<frac, int> = Dict(zero_int);
    d[frac(1, 2)] = 5;
    if (d[frac(2, 4)] == 5 && d[frac(1, 3)] == 0) { r = r + 4194304; }
    if (frac(1, 1000000007) > frac(1, 1000000009)
            && frac(1000000007, 1000000009) > frac(1000000006, 1000000009)
            && frac(123456789, 987654321) < frac(123456790, 987654321)) { r = r + 8388608; }
    b = 0;
    if (frac(3)) { b = b + 1; }
    if (frac(0)) { b = b + 2; }
    if (b == 1) { r = r + 16777216; }
    if (frac(1000000007, 1000000009) * frac(1000000009, 1000000007) == 1) { r = r + 33554432; }
    if (zero_frac() == 0) { r = r + 67108864; }
    if ([frac(1, 2), frac(1, 3), frac(3, 4)].sum() == frac(19, 12)
            && [frac(1, 2), frac(1, 3), frac(3, 4)].min() == frac(1, 3)
            && [frac(1, 2), frac(1, 3), frac(3, 4)].max() == frac(3, 4)) { r = r + 134217728; }
    # step 150 修正: int 最小値が絡む構築（約分が符号反転より先）
    mn = 0 - 9223372036854775807 - 1;
    if (frac(mn, -2) == 4611686018427387904
            && frac(2, mn) == frac(-1, 4611686018427387904)
            && frac(-2, mn) == frac(1, 4611686018427387904)
            && frac(mn, mn) == 1
            && frac(0, mn) == 0
            && frac(mn, 2) == -4611686018427387904) { r = r + 268435456; }
    # step 150 修正: decimal の int 最小値（絶対値が int に収まらない）
    if (frac(mn, 1).decimal(0) == "-9223372036854775808"
            && frac(mn, 1).decimal(3) == "-9223372036854775808.000"
            && frac(mn, 3).decimal(5) == "-3074457345618258602.66667") { r = r + 536870912; }
    return r;
}

def check(got, expected) {
    if (got != expected) return 1;
    return 0;
}

def main() {
    fails = 0;
    mark(1); fails=fails+check(t001(), 34);
    mark(2); fails=fails+check(t002(), 94);
    mark(3); fails=fails+check(t003(), 7);
    mark(4); fails=fails+check(t004(), 15);
    mark(5); fails=fails+check(t005(), 7);
    mark(6); fails=fails+check(t006(), 17);
    mark(7); fails=fails+check(t007(), 17);
    mark(8); fails=fails+check(t008(), 84);
    mark(9); fails=fails+check(t009(), 7);
    mark(10); fails=fails+check(t010(), 84);
    mark(11); fails=fails+check(t011(), 6);
    mark(12); fails=fails+check(t012(), 1234);
    mark(13); fails=fails+check(t013(), 0);
    mark(14); fails=fails+check(t014(), 406);
    mark(15); fails=fails+check(t015(), 7);
    mark(16); fails=fails+check(t016(), 1243);
    mark(17); fails=fails+check(t017(), 42);
    mark(18); fails=fails+check(t018(), 42);
    mark(19); fails=fails+check(t019(), 60);
    mark(20); fails=fails+check(t020(), 20);
    mark(21); fails=fails+check(t021(), 9);
    mark(22); fails=fails+check(t022(), 4);
    mark(23); fails=fails+check(t023(), 6);
    mark(24); fails=fails+check(t024(), 1);
    mark(25); fails=fails+check(t025(), 44);
    mark(26); fails=fails+check(t026(), 37);
    mark(27); fails=fails+check(t027(), 25);
    mark(28); fails=fails+check(t028(), 7);
    mark(29); fails=fails+check(t029(), 4);
    mark(30); fails=fails+check(t030(), 6);
    mark(31); fails=fails+check(t031(), 42);
    mark(32); fails=fails+check(t032(), 44);
    mark(33); fails=fails+check(t033(), 324);
    mark(34); fails=fails+check(t034(), 1303);
    mark(35); fails=fails+check(t035(), 612);
    mark(36); fails=fails+check(t036(), 280);
    mark(37); fails=fails+check(t037(), 3123);
    mark(38); fails=fails+check(t038(), 110);
    mark(39); fails=fails+check(t039(), 500);
    mark(40); fails=fails+check(t040(), 26342);
    mark(41); fails=fails+check(t041(), 7);
    mark(42); fails=fails+check(t042(), 3);
    mark(48); fails=fails+check(t048(), 3120);
    mark(49); fails=fails+check(t049(), 321654);
    mark(50); fails=fails+check(t050(), 356);
    mark(51); fails=fails+check(t051(), 248725);
    mark(52); fails=fails+check(t052(), 166650);
    mark(53); fails=fails+check(t053(), 3693998);
    mark(54); fails=fails+check(t054(), 34886862);
    mark(55); fails=fails+check(t055(), 1003);
    mark(56); fails=fails+check(t056(), 3621);
    mark(57); fails=fails+check(t057(), 5);
    mark(58); fails=fails+check(t058(), 323);
    mark(59); fails=fails+check(t059(), 51007);
    mark(60); fails=fails+check(t060(), 588);
    mark(61); fails=fails+check(t061(), 256);
    mark(62); fails=fails+check(t062(), 312);
    mark(63); fails=fails+check(t063(), 5);
    mark(64); fails=fails+check(t064(), 1087);
    mark(65); fails=fails+check(t065(), 21);
    mark(66); fails=fails+check(t066(), 1230);
    mark(67); fails=fails+check(t067(), 101);
    mark(68); fails=fails+check(t068(), 1122);
    mark(69); fails=fails+check(t069(), 492401);
    mark(70); fails=fails+check(t070(), 42);
    mark(71); fails=fails+check(t071(), 3434);
    mark(72); fails=fails+check(t072(), 3609);
    mark(73); fails=fails+check(t073(), 81);
    mark(74); fails=fails+check(t074(), 1);
    mark(75); fails=fails+check(t075(), 13563);
    mark(76); fails=fails+check(t076(), 11);
    mark(77); fails=fails+check(t077(), 32);
    mark(78); fails=fails+check(t078(), 9907);
    mark(79); fails=fails+check(t079(), 630);
    mark(80); fails=fails+check(t080(), 6545);
    mark(81); fails=fails+check(t081(), 60);
    mark(82); fails=fails+check(t082(), 141);
    mark(83); fails=fails+check(t083(), 301);
    mark(84); fails=fails+check(t084(), 12);
    mark(85); fails=fails+check(t085(), 12);
    mark(86); fails=fails+check(t086(), 1084);
    mark(87); fails=fails+check(t087(), 1210);
    mark(88); fails=fails+check(t088(), 1089);
    mark(89); fails=fails+check(t089(), 1134);
    mark(90); fails=fails+check(t090(), 120574);
    mark(91); fails=fails+check(t091(), 7933);
    mark(92); fails=fails+check(t092(), 766);
    mark(93); fails=fails+check(t093(), 5151411);
    mark(94); fails=fails+check(t094(), 10301509);
    mark(95); fails=fails+check(t095(), 309030921);
    mark(96); fails=fails+check(t096(), 0);
    mark(97); fails=fails+check(t097(), 0);
    mark(98); fails=fails+check(t098(), 0);
    mark(99); fails=fails+check(t099(), 31);
    mark(100); fails=fails+check(t100(), 42);
    mark(101); fails=fails+check(t101(), 222193);
    mark(102); fails=fails+check(t102(), 10142);
    mark(103); fails=fails+check(t103(), 107);
    mark(104); fails=fails+check(t104(), 30521);
    mark(105); fails=fails+check(t105(), 105134);
    mark(106); fails=fails+check(t106(), 15);
    mark(107); fails=fails+check(t107(), 141315);
    mark(108); fails=fails+check(t108(), 3020103234015011);
    mark(109); fails=fails+check(t109(), 0);
    mark(110); fails=fails+check(t110(), 1073741823);
    mark(111); fails=fails+check(t111(), 2047);
    mark(112); fails=fails+check(t112(), 0);
    mark(113); fails=fails+check(t113(), 0);
    mark(114); fails=fails+check(t114(), 112345569);
    mark(115); fails=fails+check(t115(), 1717323239);
    mark(116); fails=fails+check(t116(), 0);
    mark(117); fails=fails+check(t117(), 1321);
    mark(118); fails=fails+check(t118(), 80837439);
    mark(119); fails=fails+check(t119(), 0);
    mark(120); fails=fails+check(t120(), 424);
    mark(121); fails=fails+check(t121(), 0);
    mark(122); fails=fails+check(t122(), 123);
    mark(123); fails=fails+check(t123(), 4201);
    mark(124); fails=fails+check(t124(), 42);
    mark(125); fails=fails+check(t125(), 4201);
    mark(126); fails=fails+check(t126(), 42);
    mark(127); fails=fails+check(t127(), 4220);
    mark(128); fails=fails+check(t128(), 4242);
    mark(129); fails=fails+check(t129(), 190);
    mark(130); fails=fails+check(t130(), 300);
    mark(131); fails=fails+check(t131(), 199);
    mark(132); fails=fails+check(t132(), 15);
    mark(133); fails=fails+check(t133(), 15);
    mark(134); fails=fails+check(t134(), 4242);
    mark(135); fails=fails+check(t135(), 707);
    mark(136); fails=fails+check(t136(), 5555);
    mark(137); fails=fails+check(t137(), 10509);
    mark(138); fails=fails+check(t138(), 10509);
    mark(139); fails=fails+check(t139(), 50509);
    mark(140); fails=fails+check(t140(), 42);
    mark(141); fails=fails+check(t141(), 4201);
    mark(142); fails=fails+check(t142(), 55);
    mark(143); fails=fails+check(t143(), 10);
    mark(144); fails=fails+check(t144(), 10);
    mark(145); fails=fails+check(t145(), 10);
    mark(146); fails=fails+check(t146(), 10);
    mark(147); fails=fails+check(t147(), 6);
    mark(148); fails=fails+check(t148(), 5);
    mark(149); fails=fails+check(t149(), 5);
    mark(150); fails=fails+check(t150(), 5);
    mark(151); fails=fails+check(t151(), 5);
    mark(152); fails=fails+check(t152(), 5);
    mark(153); fails=fails+check(t153(), 5);
    mark(154); fails=fails+check(t154(), 5);
    mark(155); fails=fails+check(t155(), 5);
    mark(156); fails=fails+check(t156(), 5);
    mark(157); fails=fails+check(t157(), 5);
    mark(158); fails=fails+check(t158(), 7);
    mark(159); fails=fails+check(t159(), 3198);
    mark(160); fails=fails+check(t160(), 299);
    mark(161); fails=fails+check(t161(), 337);
    mark(162); fails=fails+check(t162(), 499500);
    mark(163); fails=fails+check(t163(), 9900);
    mark(164); fails=fails+check(t164(), 42116);
    mark(165); fails=fails+check(t165(), 5);
    mark(166); fails=fails+check(t166(), 12304);
    mark(167); fails=fails+check(t167(), 202);
    mark(168); fails=fails+check(t168(), 3273);
    mark(169); fails=fails+check(t169(), 1256);
    mark(170); fails=fails+check(t170(), 64005);
    mark(171); fails=fails+check(t171(), 11);
    mark(172); fails=fails+check(t172(), 297);
    mark(173); fails=fails+check(t173(), 249);
    mark(174); fails=fails+check(t174(), 50099);
    mark(175); fails=fails+check(t175(), 1073741823);

    print_str("done"); putchar(10);
    return fails > 0;
}
