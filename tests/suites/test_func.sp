def t001() { return ret3(); }
def t002() { return add(3, 5); }
def t003() { return sub(5, 3); }
def t004() { return add6(1, 2, 3, 4, 5, 6); }
def t005() { return sub6(100, 1, 2, 3, 4, 5); }
def t006() { return add6(1, 2, add6(3,4,5,6,7,8),9,10,11); }
def t007() { return add6(1,2,add6(3,add6(4,5,6,7,8,9),10,11,12,13),14,15,16); }
def t008() { a=3; return add(a,4); }
def t009() { return ret3() + ret3(); }
def three() { return 3; }
def t010() { return three(); }
def plus(x, y) { return x + y; }
def t011() { return plus(3, 5); }
def f(x) { y = x * 2; return y; }
def t012() { return f(21); }
def sum6(a, b, c, d, e, f) { return a + b + c + d + e + f; }
def t013() { return sum6(1, 2, 3, 4, 5, 6); }
def fib(x) { if (x <= 1) return 1; return fib(x - 1) + fib(x - 2); }
def t014() { return fib(9); }
def t015() {
    # 1を返す
    return 1;
}
def t016() {
    /*
    1を返す
    */
    return 1;
}
def t017(p) { x = p; x = 1; return x;}
def t018(x: int, y: int) -> int { return x + y; }

g_val = 40 + 2;
g_counter = 0;
def get_g() { return g_val; }
def bump() { g_counter += 1; return g_counter; }

arrow_cnt = 0;
def arrow_bump(v: int) -> int { arrow_cnt = arrow_cnt + 1; return v; }

def dbl(x: int) -> int { return x * 2; }
def apply1(f: fn(int) -> int, x: int) -> int { return f(x); }
def apply6(f: fn(int, int, int, int, int, int) -> int, a: int) -> int {
    return f(a, a + 1, a + 2, a + 3, a + 4, a + 5);
}
def sort_with(a: [int], cmp: fn(int, int) -> int) -> [int] {
    n = a.len;
    i = 0;
    while (i < n) {
        j = 0;
        while (j + 1 < n - i) {
            if (cmp(a[j], a[j + 1]) > 0) {
                t = a[j];
                a[j] = a[j + 1];
                a[j + 1] = t;
            }
            j = j + 1;
        }
        i = i + 1;
    }
    return a;
}
def t019() { g = dbl; return g(10); }
def t020() { return apply1(dbl, 1); }
def t021() { return apply1((v: int) -> int => v + 100, 1); }
def t022() { return apply1((v) => v + 1000, 1); }
def t023() { return apply1(_ + 5, 1); }
def t024() { return ((x: int) -> int => x * 3)(7); }
def t025() { x = 10; f = () -> int => x + 1; return f(); }
def t026() {
    y = 1;
    c = () -> int =>:
        y = y + 1;
        return y;
    c();
    return c();
}
def t027() {
    y = 1;
    c = () -> int =>:
        y = y + 1;
        return y;
    c();
    c();
    return y;
}
def t028() { z = 1; g = () -> int => z; z = 99; return g(); }
def t029() {
    w = 7;
    maker = () -> fn() -> int => () -> int => w;
    inner = maker();
    return inner();
}
def t030() {
    maker = () -> fn() -> int =>:
        local = 5;
        return () -> int => local;
    inner = maker();
    return inner();
}
def t031() { a = [1, 2, 3]; s = () -> int => a[0] + a[1] + a[2]; return s(); }
def t032() {
    fs = [() -> int => 0; 3];
    i = 0;
    while (i < 3) {
        v = i * 10;
        fs[i] = () -> int => v;
        i = i + 1;
    }
    f0 = fs[0];
    f1 = fs[1];
    f2 = fs[2];
    return f0() + f1() + f2();
}
def t033() {
    factory = () -> [int] => [0; 2];
    a1 = factory();
    a2 = factory();
    a1[0] = 5;
    return a1[0] * 10 + a2[0];
}
def t034() {
    h = dbl;
    return apply6((a: int, b: int, c: int, d: int, e: int, g: int) -> int => a + b + c + d + e + g, h(1) - 1);
}
def t035() {
    base = dbl;
    wrap = (x: int) -> int => base(x) + 1;
    return wrap(5);
}
def t036() {
    a = [3, 1, 2];
    # step 96: 引数の配列はコピーされるため、並べ替えた結果は
    # 戻り値で受け取る（引数経由の書き換えは呼び出し側へ届かない）
    a = sort_with(a, _1 - _2);
    return a[0] * 100 + a[1] * 10 + a[2];
}
def t037() {
    x = 1;
    maker = () -> fn() -> int =>:
        x = x + 10;
        return () -> int => x;
    inner = maker();
    r = inner();
    if (x != 1) { return -1; }
    return r;
}

def t038() {
    # step 66: 両辺が int の矢印は比較（相手を符号反転）。
    # `a <- b` は a < (-b)、`a -> b` は a > (-b) と一致する
    a = 3; b = 5;
    r = 0;
    if (a <- b) { r = r + 1; }
    if (a -> b) { r = r + 2; }
    if ((0 - 7) <- (0 - 2)) { r = r + 4; }
    if ((0 - 7) -> (0 - 2)) { r = r + 8; }
    if (b <- a) { r = r + 16; }
    if (b -> a) { r = r + 32; }
    return r;
}

def t039() {
    # step 66: 比較形の右辺はちょうど1回だけ評価される
    arrow_cnt = 0;
    a = (3 <- arrow_bump(5));
    b = ((0 - 3) -> arrow_bump(2));
    if (a || b) { return -1; }
    return arrow_cnt;
}

def t040() {
    # step 66: ラムダの3形は従来どおり（裸の識別子は未束縛名のとき、
    # (x, y) 形と fn 形は形で区別される）
    f: fn(int) -> int = v => v * 3;
    g: fn(int, int) -> int = (p, q) => p - q;
    h = (x: int) -> int => x + 1;
    return f(10) + g(10, 3) + h(1);
}

def t041() {
    # step 66: 束縛済みの int 変数と同名では裸ラムダにならず比較になる
    x = 6;
    if (x -> 2) { return 1; }
    return 0;
}

def t042() {
    x = 0 - 5;
    if (x -> 2) { return 1; }
    return 2;
}
def yes() -> bool { return T; }
def no() -> bool { return false; }
def t043() { if (yes() && !no()) { return 1; } return 0; }

# step 91: オーバーロード（型違い・個数違い・bool と int の区別）
def ov1(x: int) -> int { return 1; }
def ov1(x: str) -> int { return 2; }
def ov1(x: int, y: int) -> int { return 3; }
def t044() { return ov1(0) * 100 + ov1("a") * 10 + ov1(1, 2); }

def ov2(x: int) -> int { return 10; }
def ov2(x: bool) -> int { return 20; }
def t045() { b = 1 < 2; return ov2(0) + ov2(b); }

# step 91: 関数値は注釈の fn 型でオーバーロードを選ぶ
def t046() { g: fn(int) -> int = ov1; h: fn(str) -> int = ov1; return g(0) + h("a"); }

# step 91: 高階関数の引数位置にある関数参照は、呼び出しの解決後に
# 候補側の型で選び直される
def apply91(g: fn(int) -> int, v: int) -> int { return g(v); }
def apply91(g: fn(str) -> int, v: str) -> int { return g(v); }
def t047() { return apply91(ov1, 0) * 10 + apply91(ov1, "a"); }

# step 91: 注釈なし引数は緩く合う。個数で1件に絞れれば解決できる
def ov3(x: int) -> int { return 5; }
def ov3(x: int, y: int) -> int { return 6; }
def passthrough91(v) -> int { return ov3(v); }
def t048() { return passthrough91(0); }

# step 92: 可変引数の min / max と abs（組み込み）
def t049() { return min(3, 5) * 10 + max(3, 5); }
def t050() { return min(7) + max(9); }
def t051() { return min(4, 2, 8, 1, 9, 3, 5) * 10 + max(4, 2, 8, 1, 9, 3, 5); }
mm_cnt = 0;
mm_log = 0;
def mm_nxt(v: int) -> int { mm_cnt = mm_cnt + 1; mm_log = mm_log * 10 + v; return v; }
# 引数は左から右へちょうど1回ずつ評価される（cnt=3, log=312）
def t052() { r = min(mm_nxt(3), mm_nxt(1), mm_nxt(2)); return r * 1000 + mm_cnt * 100 + mm_log; }
def t053() {
    a = min("b", "a", "c");
    b = max("b", "a", "c");
    if (a == "a" && b == "c") { return 1; }
    return 0;
}
def t054() {
    p = min({1, 2}, {0, 5}, {3, 0});
    q = max({1, 2}, {0, 5}, {3, 0});
    return (p.x * 10 + p.y) + (q.x * 10 + q.y);
}
def t055() { x = 10; return min(x + 1, x * 2, x - 3) + max(x + 1, x * 2, x - 3); }
def t056() { return abs(-5) + abs(5) + abs(0); }
def pick92(v: int) -> int { return min(v, 3); }
def t057() { return min(max(1, 9), max(2, 3)) + pick92(5) + pick92(2); }
def fmax92(v) -> int { return max(v, 10); }
def t058() { return fmax92(5) + fmax92(20); }

def stomp96(a: [[int]]) { a[0][0] = 99; }
def maker96() -> [[int]] { r = [[5]]; return r; }
def ident96(a: [[int]]) -> [[int]] { return a; }
def t059() { g = [[1]]; stomp96(g); return g[0][0]; }
def t060() { a = maker96(); a[0][0] = 9; b = maker96(); return a[0][0] * 10 + b[0][0]; }
def t061() { g = [[3]]; h = ident96(g); h[0][0] = 8; return g[0][0] * 10 + h[0][0]; }

# step 100: min / max の専用ノード＋cmov 化。クラス経路（str）でも
# 引数は左から右へちょうど1回ずつ評価される（cnt=6, log=cabcab）
mm2_cnt = 0;
mm2_log = "";
def mm2_nxt(v: str) -> str { mm2_cnt = mm2_cnt + 1; mm2_log = mm2_log + v; return v; }
def t062() {
    a = min(mm2_nxt("c"), mm2_nxt("a"), mm2_nxt("b"));
    b = max(mm2_nxt("c"), mm2_nxt("a"), mm2_nxt("b"));
    if (a == "a" && b == "c" && mm2_cnt == 6 && mm2_log == "cabcab") { return 1; }
    return 0;
}
# step 100: 同じ呼び出し地点を通る再帰と、ループでのスロット再利用
def rec100(n: int) -> int { if (n <= 1) { return 1; } return min(rec100(n - 1) + 1, 100); }
def t063() {
    s = 0;
    i = 0;
    while (i < 5) { s = s + min(i, 3); i = i + 1; }
    return rec100(5) * 100 + s;
}
# step 100: 最初の引数の値は、後の引数が評価されるより前に確定する
gx100 = 10;
def ch100() -> int { gx100 = 1; return 50; }
def t064() { return min(gx100, ch100()) * 10 + gx100; }
# step 100: ユーザ定義クラス（`__lt__`）と Pos3 のクラス経路
class W100 {
    v: int;
    def __init__(self, v: int) { self.v = v; }
    def __lt__(self, o: W100) -> bool { return self.v < o.v; }
}
def t065() {
    a = min(W100(7), W100(2), W100(9));
    b = max(W100(7), W100(2), W100(9));
    p = min({1, 2, 3}, {1, 2, 2});
    q = max({1, 2, 3}, {1, 2, 2});
    return a.v * 1000 + b.v * 100 + p.z * 10 + q.z;
}
# step 100: 入れ子の min / max（外側の評価中に内側が走る。スロットは
# 呼び出し地点ごとに別枠）
def t066() {
    a = min(min(9, 4), min(2, 8));
    b = max(max(1, 7), max(9, 3));
    c = min(max(5, 1), min(6, 2), 4);
    d = min(3, min(9, 1));
    s = min("m", min("z", "a"));
    if (s == "a") { return a * 1000 + b * 100 + c * 10 + d; }
    return 0;
}

# step 101: 条件付きで束縛される配列ローカルと早期 return。
# 束縛されなかった経路でも、された経路でも値は変わらない
def pick101(n: int) { if (n > 0) { a = [1, 2, 3]; if (n > 1) { return a[0] + a[2]; } return a[1]; } return 7; }
def t067() { return pick101(0) * 100 + pick101(1) * 10 + pick101(2); }
# step 101: 再帰の各フレームで配列ローカルが解放される
def depth101(n: int) { a = [n, n + 1]; if (n <= 0) { return a[0] + a[1]; } return a[0] + depth101(n - 1); }
def t068() { return depth101(50); }
# step 101: ラムダに捕捉された変数はドロップされない（捕捉先が
# 生きている間、付け替えも安全でなければならない）
def t069() {
    a = [1, 2, 3];
    f = () -> int =>:
        a.append(4);
        return a.len;
    r = f(); a = [9]; return r * 100 + a.len * 10 + a[0];
}

# step 106: 借用引数（ro / rw）
def b_upd(rw a: [int]) { a[0] = 99; a.append(7); }
def t070() { x = [1, 2, 3]; b_upd(x); return x[0] + x.len * 10 + x[3]; }
def b_rebind(rw a: [int]) { a = [42, 43]; }
def t071() { x = [1]; b_rebind(x); return x.len * 100 + x[0]; }
def b_both(rw a: [int], rw b: [int]) { a[0] = 5; return b[0]; }
def t072() { y = [0]; return b_both(y, y) * 10 + y[0]; }
def b_ret(ro a: [int]) -> [int] { return a; }
def t073() { x = [7, 8]; r = b_ret(x); r[0] = 1; return x[0] * 10 + r[0]; }
def b_use(ro a: [int]) -> int { t = [0; 200]; return a.len + t.len; }
def t074() { x = [5, 6, 7]; n = 0; i = 0; while (i < 20) { n = b_use(x); i = i + 1; } return n * 1000 + x[0] * 100 + x[1] * 10 + x[2]; }
def b_sym(&a: [int]) { a[0] = 77; }
def b_symr($a: [int]) -> int { return a[0]; }
def t075() { x = [1]; b_sym(x); return b_symr(x); }
class BBox { arr: [int]; def __init__(self, arr: [int]) { self.arr = arr; } }
def b_inc(rw a: [int]) { a[0] = a[0] + 1; }
def t076() { b = BBox([10, 20]); b_inc(b.arr); g = [[1]]; b_inc(g[0]); return b.arr[0] * 100 + g[0][0]; }
def t077() { a = ",".join(["a", "bb", "ccc"]); b = ",".join([]); c = ",".join(["x"]); if (a == "a,bb,ccc" && b == "" && c == "x") { return a.len; } return -1; }
def b_stats(ro a: [int]) -> int { s = a.sorted(); return s[0] * 100 + a.sum(); }
def t078() { x = [3, 1, 2]; return b_stats(x) * 10 + x[0]; }

# return の経路の保護（終了時ドロップに値を壊されない・解放済みの
# 配列が返らない）の回帰テスト群。元は暗黙リターン（本体末尾の値が
# 戻り値になる形）のテストだったが、step 140 で暗黙リターンが廃止
# されたため、全て明示 return の形に書き換えた。保護の対象が末尾の
# 式から明示 return へ移っただけで、検証する内容は同じ
def t079() { a = [1, 2, 3]; s = a.sum(); r = 0; if (s == 6) { r = r + 1; } if (s == 6) { r = r + 2; } return r; }
def t080() { a = [1, 2, 3]; return a.sum(); }
def ir81() -> [int] { a = [1, 2, 3]; return a; }
def t081() { b = ir81(); return b.sum() + b.len(); }
def ir82() -> [int] { return [5, 6]; }
def ir82f() -> [int] { a = [1, 2, 3]; return ir82(); }
def t082() { b = ir82f(); return b.sum(); }
def ir83() -> [int] { a = [1, 2, 3]; if (a.len() == 3) { return a; } else { return a; } }
def t083() { b = ir83(); return b.sum(); }
def ir84() -> [int] { a = [1, 2, 3]; { return a; } }
def ir84b() -> [int] { { b = [1, 2]; return b; } }
def t084() { x = ir84(); y = ir84b(); return x.sum() * 10 + y.sum(); }
def ir85() -> [int] { a = [1, 2, 3]; return a + [4]; }
def t085() { b = ir85(); return b.sum(); }
def ir86() -> [int] { a = [[1, 2], [3, 4]]; return a[1]; }
def t086() { b = ir86(); return b.sum(); }
def t087() {
    a = [1, 2, 3];
    f = (x: int) -> int =>:
        s = a.sum();
        return s + x;
    return f(10);
}
def ir88() -> str { t = "abcde"; s = t.len(); return t; }
def t088() { return ir88().len(); }

# 戻り値の型が未宣言の関数（明示 return からの推論）の回帰テスト群。
# 型が判明する return は保護を受ける
def ir89() { a = [1, 2, 3]; return a; }
def t089() { b = ir89(); c = [7, 7, 7]; return b.sum(); }
def ir90() { return ir82(); }
def t090() { b = ir90(); c = [7, 7, 7]; return b.sum(); }
def ir91() { s = "ab"; return s + "cd"; }
def t091() { return ir91().len(); }
def t092() {
    g = (x: int) =>:
        a = [1, 2, 3];
        return a;
    b = g(0); c = [7, 7, 7]; return b.sum();
}
def ir93() { a = [1, 2, 3]; if (a.len() == 3) { return a; } else { return a; } }
def t093() { b = ir93(); c = [7, 7, 7]; return b.sum(); }
def ir94() { a = [1, 2, 3]; b = a; return b; }
def t094() { b = ir94(); c = [7, 7, 7]; return b.sum(); }
class P95 { x: int; y: int; def __init__(self, a: int, b: int) { self.x = a; self.y = b; } }
class Q95 { x: int; y: int; def __init__(self, a: int, b: int) { self.x = a; return self.y = b; } }
def t095() { p = P95(3, 4); q = Q95(10, 20); return p.x + p.y + q.x + q.y; }

def mark(n) {
    print_int(n); putchar(10); fflush(0);
    return 0;
}

# 番号を出してから呼ぶので、異常終了しても直前の番号でテストが分かる
def run_tests(tests: [(fn() -> int, int)]) -> int {
    fails = 0;
    for i, (test, want) in tests.enum {
        num = i + 1;
        mark(num);
        got = test();
        if (got != want) {
            eprint(f"FAIL {num}: got {got}, want {want}");
            fails += 1;
        }
    }
    return fails;
}

def main() {
    # 1行に5件。番号は先頭の表から順に数える
    tests: [(fn() -> int, int)] = [
        (t001, 3), (t002, 8), (t003, 2), (t004, 21), (t005, 85),
        (t006, 66), (t007, 136), (t008, 7), (t009, 6), (t010, 3),
        (t011, 8), (t012, 42), (t013, 21), (t014, 55), (t015, 1),
        (t016, 1), (get_g, 42), (bump, 1), (bump, 2), (() -> int => t017(3), 1),
        (() -> int => t018(40, 2), 42), (t019, 20), (t020, 2), (t021, 101), (t022, 1001),
        (t023, 6), (t024, 21), (t025, 11), (t026, 3), (t027, 1),
        (t028, 1), (t029, 7), (t030, 5), (t031, 6), (t032, 30),
        (t033, 50), (t034, 21), (t035, 11), (t036, 123), (t037, 11),
        (t038, 38), (t039, 2), (t040, 39), (t041, 1), (t042, 2),
        (t043, 1), (t044, 123), (t045, 30), (t046, 3), (t047, 12),
        (t048, 5), (t049, 35), (t050, 16), (t051, 19), (t052, 1612),
        (t053, 1), (t054, 35), (t055, 27), (t056, 10), (t057, 8),
        (t058, 30), (t059, 1), (t060, 95), (t061, 38), (t062, 1),
        (t063, 509), (t064, 101), (t065, 2923), (t066, 2921), (t067, 724),
        (t068, 1276), (t069, 419), (t070, 146), (t071, 242), (t072, 55),
        (t073, 71), (t074, 203567), (t075, 77), (t076, 1102), (t077, 8),
        (t078, 1063), (t079, 3), (t080, 6), (t081, 9), (t082, 11),
        (t083, 6), (t084, 63), (t085, 10), (t086, 7), (t087, 16),
        (t088, 5), (t089, 6), (t090, 11), (t091, 4), (t092, 6),
        (t093, 6), (t094, 6), (t095, 37)
    ];
    fails = run_tests(tests);

    print_str("done"); putchar(10);
    return fails > 0;
}
