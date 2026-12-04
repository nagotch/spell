def t001() { a=3; return a; }
def t002() { a=3; b=5*6-8; return a+b/2; }
def t003() { a=b=3; return a+b; }
def t004() { foo=3; return foo; }
def t005() { foo=3; bar=5; return foo+bar; }
def t006() { fo=1; foo=2; return fo+foo; }
def t007() { foo1=5; return foo1; }
def t008() { return 42; }
def t009() { return 5; return 8; }
def t010() { a=3; b=5*6-8; return a+b/2; }
def t011() { returnx=3; return returnx; }
def t012() { return1=7; return return1; }
def t013() { if (0) return 1; return 2; }
def t014() { if (1) return 1; return 2; }
def t015() { if (0) return 1; else return 2; }
def t016() { if (1) return 1; else return 2; }
def t017() { a=0; if (1) a=1; return a; }
def t018() { a=0; if (0) a=1; return a; }
def t019() { a=0; while (a<10) a=a+1; return a; }
def t020() { s=0; for i in 10 s=s+i; return s; }
def t021() { while (1) return 3; }
def t022() { a=0; while (a<3) a=a+1; return a; }
def t023() { a=0; { a=1; a=2; } return a; }
def t024() { a=0; if (1) { a=1; a=2; } return a; }
def t025() { a=0; if (0) { a=1; } else { a=2; } return a; }
def t026() { a=0; while (a<3) { a=a+1; a=a+1; } return a; }
def t027() { s=0; for i in 3 { s=s+i; s=s+1; } return s; }
def t028() { a=0; { a=1; { a=2; } } return a; }
def t029() { a=5; {} return a; }
def t030() { i = 0; while (1) { i += 1; if (i == 5) { break; } } return i; }
def t031() { i = 0; s = 0; while (i < 10) { i += 1; if (i == 5) { continue; } s += i; } return s; }
def t032() { s = 0; for i in 5 { if (i == 2) { continue; } s += i; } return s; }
def t033() { total = 0; for i in 3 { for j in 10 { if (j == 2) { break; } total += 1; } } return total; }
def t034() { x: int = 40; x = x + 2; return x; }
def t035() { s = 0; for i in 1..5 { s = s + i; } return s; }
def t036() { s = 0; for 4 { s = s + 3; } return s; }
def t037() { i = 7; for i in 3 { } return i; }
def t038() { s = 0; j = 0; for i in 3 { j = 99; s = s + 1; } return s; }
def t039() { x = 2; if (x == 1) { return 1; } elif (x == 2) { return 2; } else { return 3; } }
def t040() { s = 0; i = 0; while (i < 10) { i++; if (i == 3) { ^; } if (i == 6) { !; } s = s + i; } return s; }
def t041() { x = 5; x++; x++; x--; a = [10]; a[0]++; return x * 100 + a[0]; }
def t042() { t = 0; i@5 { t = t + i; } u = 0; i@1..4 { u = u + i; } v = 0; @3 { v = v + 2; } return t * 100 + u * 10 + v; }
def t043() { s = 0; for i in 1..=3 { s = s + i; } for i in 3..=3 { s = s + i; } return s; }
def t044() { r = 0; for i in 3..0 { r = r * 10 + i; } q = 0; for i in 5..=2 { q = q * 10 + i; } return r * 10000 + q; }
def t045() { c = 0; @-2 { c++; } for -3 { c++; } return c; }
def t046() { m = 1; for i in 62 { m = m * 2; } m = m * 2 - 1; c = 0; for i in m..=m { c++; } d = 0; for i in m..=(m - 2) { d++; } return c * 10 + d; }
cnt = 0;
g98 = [1, 2, 3];
def get98() -> [int] { return g98; }
def bump98(a: [int]) -> int { for x in a { x = x + 1; } return a[0] * 100 + a[1] * 10 + a[2]; }
def bump() { cnt = cnt + 1; return cnt; }
def sum2(a, b) { return a + b; }
def t047() { a = 1; b = 2; a, b = b, a; x = 0; y = 0; x, y = 5, x + 10; return a * 1000 + b * 100 + x * 10 + y; }
def t048() { arr = [7, 8]; arr[0], arr[1] = arr[1], arr[0]; return arr[0] * 10 + arr[1]; }
def t049() { r = 0; if (1 < 2 < 3) { r = r + 1; } if (3 > 2 > 1) { r = r + 2; } if (1 < 2 < 2) { r = r + 4; } q = 2 < bump() < 3; if (q) { r = r + 8; } return r * 100 + cnt; }
def t050() { r = 0; if (5 == 5 == 5) { r = r + 1; } if (5 == 5 != 5) { r = r + 2; } if (1 == 1 == 1) { r = r + 4; } return r; }
def t051() { s = 0; for i in 5 { if (i == 2) { break; } s = s + 1; } else { s = 100; } t = 0; for i in 3 { t = t + 1; } else { t = 100; } return s * 1000 + t; }
def t052() { u = 0; for i in 3 { for j in 2 { break; } u = u + 1; } else { u = 100; } return u; }
def t053() { v = 0; for i in 0 { v = 1; } else { v = 42; } return v; }
def t054() {
    a = 3
    b = 4
    return a * 10 + b
}
def t055() {
    i = 0
    s = 0
    while (i < 5) {
        s = s + i
        i = i + 1
    }
    return s
}
def t056() {
    x = 0
    if (1)
        x = 1
    else
        x = 2
    return x
}
def t057() {
    s = 0
    for i in 4
        s = s + i
    return s
}
def t058() {
    a = 1 +
        2
    return a
}
def t059() {
    a = 1 +
    2
    b = a
    - 1
    return b * 10 + a
}
def t060() {
    i = 0
    s = 0
    while (1) {
        i = i + 1
        if (i == 3)
            ^
        if (i == 5)
            !
        s = s + i
    }
    return s * 100 + i
}
def t061() {
    ;;a = 1;
    b = 2
    ; c = a + b;
    return c * 10 + b
}
def t062() {
    a = [
        1,
        2,
        3
    ]
    s = 0
    for x in a
        s = s + x
    return s
}
def t063() {
    r = sum2(10,
        5)
    return r
}
def t064() {
    a = [10, 20, 30]
    x = a
    [1]
    return x[0] * 100 + x[1]
}
def t065() {
    i = 0
    s = 0
    while (i < 3) {
        i = i + 1
        !i
        s = s + 1
    }
    return s
}
def t066() {
    i = 0
    while (i <
        3) {
        i = i + 1
    }
    return i
}
def t067() {
    s = 0
    @3
        s = s + 2
    i@1..3
        s = s + i
    return s
}
def t068() {
    i = 0
    s = 0
    while (1) {
        i = i + 1
        if (i == 2)
            continue
        if (i == 4)
            break
        s = s + i
    }
    return s * 10 + i
}

def t069() {
    i = 0
    s = 0
    @ {
        i = i + 1
        if (i > 5)
            break
        s = s + i
    }
    return s
}

def t070() {
    i = 0
    s = 0
    @ {
        i = i + 1
        if (i % 2 == 0)
            continue
        if (i >= 9)
            !
        s = s + i
    }
    return s
}

def t071() {
    n = 0
    t = 0
    while (n < 3) {
        n = n + 1
        @ {
            t = t + 1
            break
        }
    }
    return t * 10 + n
}

// step 98: 左辺値の配列を回す for は借用モードになり、step 58 の
// 書き戻しが元の配列へ届く（t072〜t075 は step 58 時代の期待値に
// 戻した）。対象が一時値のときは step 96 のスナップショットのまま
def t072() { a = [1, 2, 3]; x@a { x = x * 2; } return a[0] * 100 + a[1] * 10 + a[2]; }

def t073() { a = [1, 2, 3, 4]; for x in a { x = x * 10; if (x == 20) { break; } } return a[0] * 1000 + a[1] * 100 + a[2] * 10 + a[3]; }

def t074() { a = [1, 2, 3]; for x in a { x = x + 1; if (x == 3) { continue; } x = x * 10; } return a[0] * 10000 + a[1] * 100 + a[2]; }

def t075() { a = [1, 2]; b = [10, 20]; for x in a { for y in b { y = y + 1; } } return a[0] * 1000 + a[1] * 100 + b[0] * 10 + b[1]; }
def t105() { g = [[1, 2], [3, 4]]; for row in g { row[0] = 99; } return g[0][0] * 10 + g[1][0]; }

// step 98: 借用モードと for...else（break で else は抑えられ、
// break 直前の書き戻しも効く）
def t106() { a = [1, 2, 3]; r = 0; for x in a { x = x * 10; if (x == 20) { break; } } else { r = 1000; } return r + a[0] * 100 + a[1] * 10 + a[2]; }
def t107() { a = [1, 2, 3]; r = 0; for x in a { x = x + 1; } else { r = 7; } return r * 1000 + a[0] * 100 + a[1] * 10 + a[2]; }
// step 98: 対象が呼び出し結果（一時値）ならスナップショットのまま
// で、書き戻しはどこにも届かない（t109 より先に走る前提）
def t108() { for x in get98() { x = 99; } return g98[0] * 100 + g98[1] * 10 + g98[2]; }
// step 98: グローバル配列は借用でき、書き戻しが届く
def t109() { for x in g98 { x = x + 1; } return g98[0] * 100 + g98[1] * 10 + g98[2]; }
// step 98: 添え字で辿れる配列も借用できる
def t110() { g = [[1, 2], [3, 4]]; for x in g[0] { x = x + 1; } return g[0][0] * 100 + g[0][1] * 10 + g[1][0]; }
// step 98: 書き戻しの格納は束縛の原則どおり複製する（書き戻した
// 行が元の x と別物になる）
def t111() { x = [9]; g = [[1], [2]]; for row in g { row = x; } x[0] = 77; return g[0][0] * 10 + g[1][0]; }
// step 98: 引数の配列は関数内の借用で書き換わり、呼び出し側の
// 配列（step 96 の引数コピー）には届かない
def t112() { v = [1, 2, 3]; r = bump98(v); return r * 1000 + v[0]; }
// step 98: リテラル（一時値）の反復は従来どおり
def t113() { s = 0; for x in [1, 2, 3] { x = 99; s = s + 1; } return s; }

// step 101: 借用ループの本体での付け替え・要素の上書きは、反復中
// のブロックを解放しない（反復は開始時点のブロックを見続ける）
def t114() { a = [1, 2, 3]; n = 0; for x in a { n = n + 1; a = [9, 9]; } return n * 100 + a.len * 10 + a[0]; }
def t115() { a = [[1], [2], [3]]; for row in a { a[0] = [42]; } return a[0][0] * 10 + a[1][0]; }
// step 101: 複数代入の一時スロットは対象の現在の値を別名で持つ
// ため、束縛そのものではドロップしない（交換の意味論が保たれる）
def t116() { a = [[1]]; b = [[2]]; a, b = b, a; a[0][0] = 9; b[0][0] = 7; return a[0][0] * 10 + b[0][0]; }
// step 101 残件: 複数代入の古い値は、束縛前に退避して束縛後に解放
// する。作られたばかりの値と交換・回転はムーブになり、コピーも
// 解放も起きない。値の意味論は従来どおり
def t117() { a = [1, 2]; b = [3, 4]; a, b = [9], [8]; a[0] = 7; return a[0] * 100 + b[0] * 10 + a.len; }
def t118() { a = [[1]]; b = [[2]]; a, b = a, a; a[0][0] = 9; return b[0][0] * 10 + a[0][0]; }
def t119() { a = [[1]]; b = [[2]]; c = [[3]]; a, b, c = b, c, a; return a[0][0] * 100 + b[0][0] * 10 + c[0][0]; }
def t120() { a = [1, 2]; b = [3]; a, b = a + b, a; return a.len * 100 + a[2] * 10 + b[0]; }
def t121() { a = [1, 2]; a, a = [9], [8, 7]; return a[0] * 100 + a[1] * 10 + a.len; }
def t122() { a = [[7]]; a, a = a, [[9]]; a[0][0] = 5; return a[0][0] * 10 + a.len; }

// step 104 書き戻しガード（一般形）: 書き戻しのある str 反復では、
// 反復前に場所自体を複製へ付け替える。書き戻しは変数へ届き、共有
// リテラルと1文字キャッシュは汚染されない。リテラルの無事は、
// 実行時に組み立てた文字列（chr の連結）との比較で確かめる
class SBox104 {
    s: str;
    def __init__(self, s: str) {
        self.s = s;
    }
}
g127 = 0;
def inc127() { g127 = g127 + 1; return 1; }
def t123() { t = "abc"; for c in t { c = "z"; } r = 0; if (t == "z" * 3) { r = r + 1; } if ("abc" == chr(97) + chr(98) + chr(99)) { r = r + 10; } return r; }
def t124() { s = "hello"; u = s[0]; for c in u { c = "X"; } r = 0; if (u == "X") { r = r + 1; } if (s[0] == "h") { r = r + 10; } return r; }
def t125() { b = SBox104("abc"); for c in b.s { c = "z"; } r = 0; if (b.s == "z" * 3) { r = r + 1; } if ("abc" == chr(97) + chr(98) + chr(99)) { r = r + 10; } return r; }
def t126() { t = "ab"; r = 0; for c in t { c = "q"; } else { r = 100; } if (t == "q" * 2) { r = r + 1; } if ("ab" == chr(97) + chr(98)) { r = r + 10; } return r; }
def t127() { strs = ["pq", "abc"]; for c in strs[inc127()] { c = "z"; } r = g127 * 100; if (strs[1] == "z" * 3) { r = r + 1; } if (strs[0] == "pq") { r = r + 10; } return r; }
def t128() { for c in "abc" { c = "z"; } if ("abc" == chr(97) + chr(98) + chr(99)) { return 1; } return 0; }

def t129() { a = [1, 2, 3]; t = [0]; i = 0; while (i < 3) { t = a; i = i + 1; } return t[0] + t[1] + t[2] + (a[0] + a[1] + a[2]) * 10; }

def t130() { a = [1, 2, 3]; t = [0]; for i in 3 { t = a; } return t[0] + t[1] + t[2] + (a[0] + a[1] + a[2]) * 10; }

def sum3x(a: [int]) -> int { return a[0] + a[1] + a[2]; }

def t131() { a = [1, 2, 3]; s = 0; i = 0; while (i < 3) { s = s + sum3x(a); i = i + 1; } return s; }

// step 109: 範囲ループの特殊化（カウンタ化）。意味論が従来の
// RangeIter 経由と一致することの回帰テスト
def t132() { s = 0; c = 0; for i in 5..0 { s = s + i; c = c + 1; } r = s * 10 + c; s = 0; c = 0; for i in 5..=0 { s = s + i; c = c + 1; } return r * 1000 + s * 10 + c; }
def t133() { r = 0; q = (0..3).rev; for i in q { r = r * 10 + i; } s = 0; q2 = (1..=3).rev; for i in q2 { s = s * 10 + i; } return r * 1000 + s; }
def t134() { r = 0..3; c = 0; for i in r { r.lo = 99; r = 0..100; c = c + 1; } n = 4; c2 = 0; for i in n { n = 100; c2 = c2 + 1; } return c * 10 + c2; }
g135 = 0;
def inc135() { g135 = g135 + 1; return g135; }
def t135() { s = 0; for i in inc135()..inc135() + 1 { s = s + i; } return s * 10 + g135; }
def t136() { lo = 9223372036854775806; c = 0; for i in lo..=9223372036854775807 { c = c + 1; } hi = 0 - 9223372036854775807 - 1; lo2 = hi + 1; c2 = 0; for i in lo2..=hi { c2 = c2 + 1; } c3 = 0; for i in lo..9223372036854775807 { c3 = c3 + 1; } return c * 100 + c2 * 10 + c3; }
def t137() { a = Range(0, 3, 5); s = 0; for i in a { s = s + i; } b = Range(3, 0, 2); t = 0; for i in b { t = t + i; } c = Range(0, 3, 1); u = 0; for i in c { u = u + i; } return s * 100 + t * 10 + u; }
def t138() { n = 0 - 3; c1 = 0; for i in n { c1 = c1 + 1; } c2 = 0; @n { c2 = c2 + 1; } c3 = 0; for i in 2..2 { c3 = c3 + 1; } s4 = 0; for i in 2..=2 { s4 = s4 + i; } return c1 + c2 * 10 + c3 * 100 + s4 * 1000; }
def mk139() { return 2..5; }
def sumr139(r: Range) { s = 0; for i in r { s = s + i; } return s; }
def t139() { s = 0; for i in mk139() { j@i { if (j == 1) { !; } s = s + 1; } } return s * 100 + sumr139(9..6); }

// step 110: 配列・str ループの特殊化（添え字ループ化）。意味論が
// 従来のプロトコル経路（スナップショット＋__set_current__）および
// step 98 の借用モードと一致することの回帰テスト
def mk140() -> [int] { return [1, 2, 3]; }
def t140() { s = 0; for x in mk140() { x = x * 10; s = s + x; } return s; }
def t141() { a = [[1], [2]]; for x in a + a { x[0] = 99; } return a[0][0] * 10 + a[1][0]; }
def t142() { a = [1, 2, 3]; s = 0; for x in a + a { a[0] = 99; s = s + x; } return s; }
g143 = [1, 2, 3];
def sum143(ro a: [int]) -> int { s = 0; for x in a { g143[0] = 99; s = s + x; } return s; }
def t143() { return sum143(g143) * 1000 + g143[0]; }
def t144() { a = [[1], [2]]; f = fn() -> int { s = 0; for x in a { x[0] = 99; s = s + 1; } return s; }; r = f(); return r * 100 + a[0][0] * 10 + a[1][0]; }
def t145() { s = "abc"; n = 0; for c in s { c = "z"; if (s[0] == "a") { n = n + 1; } } if (s == "zzz") { return 10 + n; } return 0; }
g146 = "abc";
def f146() -> int { for c in g146 { c = "z"; return 1; } return 0; }
def t146() { s = "abc"; for c in s { c = "z"; break; } r = f146(); v = 0; if (s == "zbc") { v = v + 100; } if (g146 == "abc") { v = v + 1; } return v + r * 10; }
def t147() { s = "abc"; i = 0; for c in s { if (i == 0) { c = ""; } if (i == 1) { c = "zz"; } i = i + 1; } for c in "abc" { c = "z"; } if (s == "azc") { return 11; } return 0; }
def mk148() -> [char] { c: [char] = [97, 98]; return c; }
def t148() { s = 0; for x in mk148() { s = s + x; x = 65; s = s + x; } return s; }
def t149() { a = [1, 2, 3, 4]; s = 0; for x in a[1:3] { s = s + x; } t = 0; for y in [[1], [2]] { y.append(9); t = t + y.len; } return s * 100 + t; }
def t150() { grid = [[1, 2], [3, 4]]; for row in grid { for x in row { x = 9; } } return grid[0][0] * 1000 + grid[0][1] * 100 + grid[1][0] * 10 + grid[1][1]; }
def t151() { arr = ["ab", "cd"]; for s in arr { for c in s { c = "z"; } } v = 0; if (arr[0] == "ab") { v = v + 10; } if (arr[1] == "cd") { v = v + 1; } return v; }
class Box152 {
    s: str;
    def __init__(self, v: str) { self.s = v; }
}
def t152() { b = Box152("abc"); for c in b.s { c = "z"; } if (b.s == "zzz") { return 1; } return 0; }
def upd153(rw b: [int]) { b[0] = 42; }
def t153() { s = 0; for x in [[7], [8]] { upd153(x); s = s + x[0]; } return s; }

// step 111: レジスタ割り当て。熱い変数が、レジスタを使う側の関数を
// 呼んでも壊れないこと（callee-saved の退避・復元）
def heavy154(n: int) -> int { a = 0; b = 1; c = 2; d = 3; e = 4; i = 0; while (i < n) { a += 1; b += 2; c += 3; d += 4; e += 5; i += 1; } return a + b + c + d + e; }
def t154() { x = 5; y = 6; z = 7; i = 0; s = 0; while (i < 20) { s += heavy154(5) + x + y + z; i += 1; } return s; }
// step 111: 再帰と早期 return の経路でも割り当てが正しいこと
def rec155(n: int) -> int { s = 0; i = 0; while (i < 3) { s += i * 7; i += 1; } if (n <= 0) { return s; } return s + rec155(n - 1); }
def t155() { return rec155(5); }
// step 111: 配列のローカル（基底ポインタ）も割り当て対象になること
def t156() { dp = [100, 0, 0]; i = 0; while (i < 3) { ndp = dp; ndp[1] = dp[1] + dp[0]; ndp[2] = dp[2] + dp[1]; dp = ndp; i += 1; } return dp[0] * 10000 + dp[1] * 100 + dp[2]; }
// step 111: 対象外の形（捕捉される変数・アドレスを取られる変数）が
// ループ内でも従来どおり正しいこと
def t157() { base = 3; f: fn(int) -> int = fn(v: int) -> int { return v + base; }; x = 10; p = &x; s = 0; i = 0; while (i < 5) { s += f(i); *p += 2; i += 1; } return s * 100 + x; }

def t076() { s = "ABCA"; for x in s { if (x != "A") { x = "."; } } if (s == "A..A") { return 1; } return 0; }

def t077() { s = "abc"; n = 0; for x in s { n = n + x.len; } return n; }

def t078() { x = 2; r = 0; if x == 1 { r = 1; } elif x == 2 { r = 2; } else { r = 3; } if x == 2 { r = r + 10; } return r; }

def t079() {
    x = 5
    r = 0
    if x < 0:
        r = 1
    elif x < 10:
        r = 2
    else:
        r = 3
    if x == 5: r = r + 20
    return r
}

def t080() {
    i = 0
    s = 0
    while i < 5:
        s = s + i
        i = i + 1
    j = 0
    while j < 3 { s = s + 100; j = j + 1; }
    return s * 100 + i * 10 + j
}

def t081() { a = 2; b = 3; r = 0; if (a + b) * 2 > 9 { r = 1; } if (a + b) * 2 == 10: r = r + 2; return r; }

def t082() { x = 3; r = 0; if 0 <= x < 4 { r = r + 1; } if 0 <= x && x < 4: r = r + 2; if 1 < x < 3 { r = r + 4; } if x < 2 || x > 2 { r = r + 8; } return r; }

def t083() { done = 1 > 2; r = 0; if !done { r = 1; } i = 0; while sum2(i, 1) < 5 { i = i + 1; } return r * 10 + i; }

def pairp(n: int) -> int { s = 0; i = 0; while (i < n) { if (i % 2 == 0) { s = s + i; } i = i + 1; } return s; }

def pairn(n: int) -> int:
    s = 0
    i = 0
    while i < n:
        if i % 2 == 0: s = s + i
        i = i + 1
    return s

def t084() { return pairp(10) * 1000 + pairn(10); }

def t085() {
    a = 1
    b = 2
    r = 0
    if a == 1 &&
        b == 2
        r = 5
    i = 0
    while i < 3 &&
        r == 5 { i = i + 1; }
    return r * 10 + i
}

def t086() {
    r = 0
    if true: r = r + 1
    if F: r = r + 10
    else: r = r + 2
    if (false) { r = r + 100; }
    while F { r = r + 1000; }
    return r
}

def t087() {
    r = 0
    if T && !F:
        r = 7
    if false || F:
        r = 99
    return r
}

def t088() {
    // step 73: 文頭の `?` は if の糖衣（真・偽・else）
    r = 0
    ? 1 < 2: r = r + 1
    ? 1 > 2: r = r + 100
    else: r = r + 2
    ? false { r = r + 1000; }
    return r
}

def t089() {
    // step 73: elif / else との併用、括弧つき条件、`{}` 形式ブロック
    x = 2
    r = 0
    ? (x == 1) {
        r = 10
    } elif (x == 2) {
        r = 20
    } else {
        r = 30
    }
    ? x == 3:
        r = r + 1000
    elif x == 2:
        r = r + 200
    else:
        r = r + 3000
    return r
}

def t090() {
    // step 73: ネストした `?` と、while / for との混在
    s = 0
    i = 0
    while i < 5:
        ? i % 2 == 0:
            ? i > 0:
                s = s + i
        i = i + 1
    for j in 3:
        ? j == 2:
            s = s + 100
    return s
}

def t091() {
    // step 73: if 文と `?` の混在（`?` は if 専用）
    r = 0
    if true { r = r + 1; }
    ? T: r = r + 2
    if F: r = r + 100
    ? F: r = r + 1000
    else: r = r + 4
    return r
}

def mark(n) {
    print_int(n); putchar(10); fflush(0);
    return 0;
}

def check(got, expected) {
    if (got != expected) return 1;
    return 0;
}

def t092() {
    r = 0
    a = 1
    if a == 0:
        r = 100
    | a == 1:
        r = 101
    | a == 2:
        r = 102
    |:
        r = 199
    b = 9
    if b == 0:
        r = r + 1000
    | b == 1:
        r = r + 2000
    |:
        r = r + 3000
    return r
}

def t093() {
    r = 0
    x = 2
    if x == 1:
        r = 1
    elif x == 2:
        r = 2
    |:
        r = 3
    y = 3
    if y == 1:
        r = r + 10
    | y == 2:
        r = r + 20
    else:
        r = r + 30
    z = 0
    if z == 1 {
        r = r + 100
    } | z == 0 {
        r = r + 200
    } else {
        r = r + 400
    }
    return r
}

def t094() { a = 2; r = 0; if a == 0 { r = 1; } | a == 1 { r = 2; } | a == 2 { r = 3; } | { r = 4; } return r; }

def t095() {
    s = 0
    for i in 0..5:
        if i == 3:
            break
        s = s + 1
    |:
        s = 100
    t = 0
    for j in 3:
        t = t + 1
    |:
        t = t + 10
    return s * 100 + t
}

def t096() {
    r = 0
    if 1 == 1:
        if 2 == 3:
            r = 1
        |:
            r = 2
    |:
        r = 3
    if 1 == 2:
        r = r + 10
    |:
        r = r + 20
    return r
}

def t097() {
    r = 0
    if 1 == 2: r = 1
    |: r = 2
    if 1 == 1: r = r + 10
    |: r = r + 100
    return r
}

def t098() {
    n = 10
    s = 0
    @? n > 0:
        n -= 1
        ? n == 5: continue
        ? n == 2: break
        s += n
    return s * 10 + n
}

def t099() {
    q = Deque()
    q.push_back(1)
    q.push_back(2)
    q.push_back(3)
    s = 0
    @? q:
        v <- q
        s = s * 10 + v
    return s
}

def t100() {
    i = 0
    s = 0
    @? i < 3 {
        i += 1
        @2 { s += 1 }
        ? i == 2: s += 10
    }
    return s * 10 + i
}

def t101() {
    i = 0
    s = 0
    @? i < 2:
        j = 0
        @? j < 3: j += 1
        s += j
        i += 1
    return s * 10 + i
}

def t102() {
    a = 0
    if not false and true:
        a = 1
    if true and not true:
        a = 2
    return a
}

def t103() {
    i = 0
    while i < 10 and not (i == 4):
        i += 1
    s = 0
    while s < 3 or false:
        s += 1
    return i * 10 + s
}

def t104() {
    a = 2
    ? not a == 1 or false:
        a = 5
    @? a < 10 and a > 0:
        a += 5
    return a
}

// 添え字格納の評価順の修正: 右辺を先に評価し、対象のアドレス
// （基底・添え字）はその後に計算する（Python の代入順）。右辺が
// 対象の配列を変更すると、アドレス先行の旧順序では古いブロック
// へ書いて壊れていた
g158 = [[1], [2], [3]]
def grow158() -> [int] { i = 0; while (i < 50) { g158.append([i]); i += 1; } return [9, 9, 9]; }
def t158() { g158[0] = grow158(); return g158.len * 1000 + g158[0][0] * 10 + g158[0].len; }
g159 = [1, 2, 3]
def grow159() -> int { i = 0; while (i < 50) { g159.append(i); i += 1; } return 9; }
def t159() { g159[0] = grow159(); return g159.len * 100 + g159[0]; }
g160 = [1, 2, 3]
def reb160() -> int { g160 = [10, 20, 30, 40]; return 9; }
def t160() { g160[1] = reb160(); return g160.len * 100 + g160[1]; }
g161: [int] = []
def fr161() -> int { g161.append(1); return 9; }
def gr161() -> int { g161.append(2); return 0; }
def t161() { a = [0, 0, 0]; a[gr161()] = fr161(); return g161[0] * 1000 + g161[1] * 100 + a[0]; }
class Hold162 {
    arr: [int];
    def __init__(self, a: [int]) { self.arr = a; }
}
g162 = Hold162([1, 2, 3])
def grow162() -> int { i = 0; while (i < 50) { g162.arr.append(i); i += 1; } return 9; }
def t162() { g162.arr[0] = grow162(); return g162.arr.len * 100 + g162.arr[0]; }
def idx163() -> int { return 1; }
def t163() { a = [10, 20, 30]; a[idx163()] += 5; a[0] += a[1]; d = Dict<str, int>(zero_int); d["k"] += 7; d["k"] += 1; s = [1, 2, 3]; s[2] *= 10; return a[1] * 100000 + a[0] * 1000 + d["k"] * 100 + s[2]; }
g164 = [[1], [2], [3]]
def f164() -> [int] { g164[0] = [7]; return [9, 9]; }
def t164() { i = 0; while (i < 20) { g164[0] = f164(); i += 1; } return g164[0][0] * 100 + g164[0].len * 10 + g164.len; }

// 複合代入の格納先の再解決: 値の読み取りは右辺より前（退避スロット）
// だが、格納は右辺評価の後、その時点で対象コンテナが現在持って
// いる配列へ行う。右辺が対象を伸長・付け替えすると、退避した基底
// のままでは更新が旧ブロックへ行って黙って失われていた
g165 = [10, 20]
def grow165() -> int { i = 0; while (i < 200) { g165.append(0); i += 1; } return 5; }
def t165() { g165[0] += grow165(); return g165.len * 1000 + g165[0]; }
g166 = [10, 20]
def ow166() -> int { g166[0] = 100; return 5; }
def t166() { g166[0] += ow166(); return g166[0]; }
g167 = [[1, 2], [3, 4]]
def rep167() -> int { g167[0] = [50, 60]; return 5; }
def t167() { g167[0][1] += rep167(); return g167[0][0] * 100 + g167[0][1]; }
class Obj168 {
    f: int;
    def __init__(self, v: int) { self.f = v; }
}
g168 = [Obj168(10)]
def rep168() -> int { g168[0] = Obj168(100); return 5; }
def t168() { g168[0].f += rep168(); return g168[0].f; }
class Inner169 {
    f: int;
    def __init__(self, v: int) { self.f = v; }
}
class Hold169 {
    inner: Inner169;
    def __init__(self, i: Inner169) { self.inner = i; }
}
g169 = Hold169(Inner169(10))
def rep169() -> int { g169.inner = Inner169(100); return 5; }
def t169() { g169.inner.f += rep169(); return g169.inner.f; }
g170 = [[0, 0], [0, 0]]
def rep170() -> int { g170[0] = [9, 9]; return 5; }
def t170() { pos = (0, 1); g170[pos] += rep170(); return g170[0][0] * 10 + g170[0][1]; }
d171 = Dict<str, int>(zero_int)
e171 = Dict<str, int>(zero_int)
def ow171() -> int { d171["k"] = 100; d171["new"] = 1; return 5; }
def grow171() -> int { i = 0; while (i < 200) { e171[f"k{i}"] = i; i += 1; } e171["k"] = 100; return 5; }
def t171() { d171["k"] = 10; d171["k"] += ow171(); e171["k"] = 10; e171["k"] += grow171(); return d171["k"] * 1000 + e171["k"] * 10 + e171["k7"]; }
class Obj172 {
    f: int;
    def __init__(self, v: int) { self.f = v; }
}
d172 = Dict<str, Obj172>(fn() -> Obj172 { return Obj172(0); })
def rep172() -> int { d172["k"] = Obj172(100); return 5; }
def t172() { d172["k"] = Obj172(10); d172["k"].f += rep172(); return d172["k"].f; }
c173: [char] = [97, 98]
def grow173() -> int { i = 0; while (i < 200) { c173.append(99); i += 1; } return 1; }
def t173() { c173[0] += grow173(); return c173[0] * 1000 + c173.len; }
g174 = [[9, 9]]
def reb174() -> int { g174 = [[100, 200]]; return 5; }
def t174() { g174[0][0] += reb174(); return g174[0][0] * 100 + g174[0][1]; }
def grow175(rw xs: [int]) -> int { i = 0; while (i < 200) { xs.append(0); i += 1; } return 5; }
def t175() { a = [10, 20]; a[0] += grow175(a); return a.len * 100 + a[0]; }

// 複合代入の読み取り値の実体化: 対象要素が配列型の場合、読みは
// 要素ブロックへのポインタでしかなく、実体は二項演算の先で
// 右辺の評価後にたどられる。右辺がコンテナを付け替えると旧
// コンテナのドロップが要素ブロックまで解放し、たどる先が
// 解放済みになっていた（範囲エラーや黙った化け）。読みを
// ND_COPY で包み、右辺より前に値の実体を確保する
g176 = [[1], [2]]
def reb176() -> [int] { g176 = [[9], [9]]; return [5]; }
def t176() { g176[0] += reb176(); return g176[0][0] * 1000 + g176[0][1] * 100 + g176[0].len * 10 + g176[1][0]; }
class Hold177 {
    arr: [[int]];
    def __init__(self, a: [[int]]) { self.arr = a; }
}
g177 = Hold177([[1], [2]])
def reb177() -> [int] { g177.arr = [[9], [9]]; return [5]; }
def t177() { g177.arr[0] += reb177(); return g177.arr[0][0] * 1000 + g177.arr[0][1] * 100 + g177.arr[1][0]; }
class Hold178 {
    arr: [int];
    def __init__(self, a: [int]) { self.arr = a; }
}
g178 = Hold178([1, 2])
def reb178() -> [int] { g178.arr = [9, 9]; return [5]; }
def t178() { g178.arr += reb178(); return g178.arr[2] * 1000 + g178.arr.len; }
g179 = [[[1], [2]], [[3], [4]]]
def rep179() -> [int] { g179[0] = [[9], [9]]; return [5]; }
def t179() { g179[0][0] += rep179(); return g179[0][0][0] * 10000 + g179[0][0][1] * 1000 + g179[0][1][0] * 100 + g179[1][0][0]; }
g180: [[char]] = [[104, 105], [106, 107]]
def reb180() -> [char] { g180 = [[48, 48], [49, 49]]; return [33]; }
def t180() { g180[0] += reb180(); return g180[0].len * 10000 + g180[0][0] * 100 + g180[0][2] * 10 + g180[1][0]; }
g181 = [[1, 2], [3]]
def reb181() -> int { g181 = [[9], [9]]; return 2; }
def t181() { g181[0] *= reb181(); return g181[0].len * 1000 + g181[0][0] * 100 + g181[0][3] * 10 + g181[1][0]; }
class Val182 {
    v: int;
    def __init__(self, v0: int) { self.v = v0; }
    def __add__(self, o: Val182) -> Val182 { return Val182(self.v + o.v); }
}
g182 = [Val182(1), Val182(2)]
def reb182() -> Val182 { g182 = [Val182(90), Val182(91)]; return Val182(5); }
def t182() { g182[0] += reb182(); return g182[0].v * 100 + g182[1].v; }

// else の付き先（コロン形式）: if の本体末尾にある内側の構文が、
// 外側の if の else を横取りしないこと
def t183() {
    r = 0
    if 1 == 1:
        for j in 2:
            r = r + 1
    |:
        r = 99
    s = 0
    if 1 == 2:
        for j in 2:
            s = s + 1
    |:
        s = 7
    return r * 10 + s
}

def t184() {
    r = 0
    if 1 == 1:
        if 2 == 3:
            r = 1
    |:
        r = 2
    s = 0
    if 3 == 4:
        if 1 == 1:
            s = 1
    |:
        s = 5
    return r * 10 + s
}

def t185() {
    s = 0
    for i in 3:
        if i == 1:
            s = s + 10
        |:
            s = s + 1
    t = 0
    for j in 3:
        t = t + 1
    |:
        t = t + 10
    return s * 100 + t
}

def t186() {
    r = 0
    if 1 == 2:
        for j in 2:
            r = r + 1
    else:
        r = 9
    w = 0
    n = 0
    if 1 == 2:
        while n < 3:
            n = n + 1
    |:
        w = 7
    return r * 10 + w
}

def t187() {
    r = 0
    if 1 == 2:
        @2:
            r = r + 1
    | 1 == 1:
        r = 50
    |:
        r = 99
    s = 0
    if 1 == 1:
        @2:
            s = s + 1
    |:
        s = 99
    return r * 100 + s
}

def t188() {
    m = 0
    k = 0
    while k < 3:
        if k == 1:
            m = m + 10
        |:
            m = m + 1
        k = k + 1
    return m
}

// else の付き先（1行形 suite）: 1行形の本体である内側の文が開く
// ブロックの後に、頭の文の段で置いた else は頭の文に付くこと
def t189() {
    r = 0
    if 1 == 1: for j in [1, 2]:
            r = r + j
    |:
        r = 99
    s = 0
    if 1 == 2: for j in [1, 2]:
            s = s + j
    |:
        s = 7
    return r * 10 + s
}

def t190() {
    r = 0
    if 1 == 1: if 2 == 3:
            r = 1
    |:
        r = 99
    s = 0
    if 1 == 2: if 2 == 2:
            s = 1
    |:
        s = 7
    return r * 10 + s
}

def t191() {
    r = 0
    if 1 == 2: @2:
            r = r + 1
    |:
        r = 5
    s = 0
    if 1 == 1: @2:
            s = s + 1
    |:
        s = 99
    return r * 10 + s
}

// step 137: 多段 break / continue（深さ指定）
def t204() {
    s = 0;
    for i in 5 {
        for j in 5 {
            if (j == 2) { !2; }
            s = s + 1;
        }
        s = s + 100;
    }
    return s;
}

def t205() {
    a = 0;
    for i in 3 {
        for j in 4 {
            if (j == 1) { continue 2; }
            a = a + 1;
        }
        a = a + 100;
    }
    b = 0;
    for i in 5 {
        for j in 5 {
            if (j == 2) { break 2; }
            b = b + 1;
        }
        b = b + 100;
    }
    return a * 100 + b;
}

def t206() {
    s = 0;
    i@3 {
        j@3 {
            k@3 {
                ?k == 1: ^2;
                s = s + 1;
            }
            s = s + 10;
        }
        s = s + 100;
    }
    return s;
}

def t207() {
    a = 0;
    for i in 10 { if (i == 3) { !; } a = a + 1; }
    b = 0;
    for i in 10 { if (i == 3) { !1; } b = b + 1; }
    c = 0;
    for i in 10 { if (i == 3) { break 1; } c = c + 1; }
    d = 0;
    for i in 10 { if (i == 3) { ^; } d = d + 1; }
    e = 0;
    for i in 10 { if (i == 3) { ^1; } e = e + 1; }
    f = 0;
    for i in 10 { if (i == 3) { continue 1; } f = f + 1; }
    return a * 100000 + b * 10000 + c * 1000 + d * 100 + e * 10 + f;
}

def t208() {
    a = [0, 0, 0];
    b = [0, 0, 0];
    x@a {
        x = 100;
        y@b {
            y = 200;
            !2;
        }
    }
    return a[0] + b[0];
}

def t209() {
    a = [0, 0];
    b = [0, 0];
    x@a {
        x = x + 1;
        y@b {
            y = y + 10;
            ^2;
        }
        x = 999;
    }
    return a[0] * 1000 + a[1] * 100 + b[0] * 10 + b[1];
}

def t210() {
    r = 7;
    for i in 3 {
        for j in 3 {
            !2;
        }
    } else {
        r = 100;
    }
    r2 = 0;
    n = 0;
    for i in 3 {
        for j in 3 {
            ^2;
        }
        n = 999;
    } else {
        r2 = 100;
    }
    return r * 1000 + r2 + n;
}

def t211() {
    r = 0;
    cnt = 0;
    for i in 2 {
        cnt = cnt + 1;
        for j in 3 {
            for k in 3 { ^3; }
        } else {
            r = 100;
        }
    }
    s = 0;
    i = 0;
    while (i < 5) {
        i = i + 1;
        for j in 5 {
            if (j == 2) { break 2; }
            s = s + 1;
        }
        s = s + 100;
    }
    return cnt * 10000 + r * 10 + s;
}

def t212() {
    t = "abc";
    for c in t {
        c = "z";
        j@2 { !2; }
    }
    if (t == "zbc") { return 1; }
    return 0;
}

log201 = [];
class It213 {
    n: int;
    i: int;
    def __init__(self, n: int) { self.n = n; self.i = 0; }
    def __has_next__(self) -> bool { return self.i < self.n; }
    def __next__(self) -> int { self.i = self.i + 1; return self.i; }
    def __set_current__(self, v: int) { log201.append(v); }
}
class Coll201 {
    def __iter__(self) -> It213 { return It213(3); }
}
def t213() {
    c = Coll201();
    x@c {
        x = x * 10;
        j@2 { !2; }
    }
    return log201.len * 100 + log201[0];
}

// step 140: `-> void`（値なし return の早期離脱と末尾落ち）
g214 = 0
def h214(x: int) -> void {
    ?x == 0: return;
    g214 = g214 + 1;
}
def t214() {
    h214(0)
    a = g214
    h214(5)
    h214(0)
    return a * 10 + g214
}

// step 140: 末尾がメソッド呼び出しの void メソッド（値は捨てられる）
class C215 {
    xs: [int];
    def __init__(self) { self.xs = []; }
    def add(self, v: int) -> void {
        self.xs.append(v);
    }
}
def t215() {
    c = C215();
    c.add(3);
    c.add(4);
    return c.xs.sum();
}

// step 140: ラムダの `-> void`
g216 = []
def t216() {
    h = fn(x: int) -> void {
        ?x == 0: return;
        g216.append(x);
    };
    h(0);
    h(5);
    h(7);
    return g216.sum();
}

// step 140: 宣言 void 関数の関数値としての受け渡し（fn 型の戻り位置）
g217 = 0
def h217(x: int) -> void {
    g217 = g217 + x;
}
def apply217(f: fn(int) -> void, v: int) {
    f(v);
}
def t217() {
    apply217(h217, 3);
    apply217(h217, 4);
    return g217;
}

// step 140: 末尾式だけの関数は void（文としてなら呼べる）。
// `<-;` による void 関数からの早期離脱
def tail218() { 42; }
g218 = 0
def h218() -> void {
    g218 = 1;
    <-;
    g218 = 2;
}
def t218() {
    tail218();
    h218();
    return g218;
}

// step 140 修正: 値なし `return`（`;` なし）の直後の文を飲み込まない。
// 値の式は `return` と同じ行で始まる場合に限る（ブロック途中形）
g219 = 0
def h219():
    g219 = 1
    return
    g219 = 2
def t219():
    h219()
    return g219

// step 140 修正: `-> void` 関数で値なし return の後に代入文が続く形
// （以前は「値が返されています」エラーになった）
g220 = 0
def h220() -> void:
    g220 = 1
    return
    g220 = 3
def t220():
    h220()
    return g220

// step 140 修正: 値なし return の後に if 文が続く形
// （以前は「数値が必要ですが、`if`が見つかりました」エラーになった）
g221 = 0
def h221() -> void:
    g221 = 1
    return
    if true:
        g221 = 2
def t221():
    h221()
    return g221

// step 140 修正: ブロック末尾の値なし return の後にトップレベルの
// def が続く形（以前は def を式として飲もうとしてエラーになった）
g222 = 0
def h222() -> void:
    g222 = 9
    return
def t222():
    h222()
    return g222

// step 140 修正: 糖衣 `<-` の同形（ブロック途中・ブロック末尾）
g223 = 0
def h223():
    g223 = 1
    <-
    g223 = 2
def k223():
    g223 = g223 + 10
    <-
def t223():
    h223()
    k223()
    return g223


def t192() {
    ?2 > 1: <- 40
    <- 2
}

g193 = 0
def h193(x) {
    ?x == 0: <-;
    g193 = g193 + 1
    <-
}
def t193() {
    h193(0)
    a = g193
    h193(5)
    return a * 10 + g193
}

def t194() {
    h = fn(x: int) -> int {
        ?x > 10: <- 99
        <- x + 1
    }
    return h(5) + h(20)
}

def t195() {
    a = [3, 1]
    a <- 4
    s = 0
    i@a: s += i
    <- s
}

def main() {
    fails = 0;

    mark(1); fails=fails+check(t001(), 3);
    mark(2); fails=fails+check(t002(), 14);
    mark(3); fails=fails+check(t003(), 6);
    mark(4); fails=fails+check(t004(), 3);
    mark(5); fails=fails+check(t005(), 8);
    mark(6); fails=fails+check(t006(), 3);
    mark(7); fails=fails+check(t007(), 5);
    mark(8); fails=fails+check(t008(), 42);
    mark(9); fails=fails+check(t009(), 5);
    mark(10); fails=fails+check(t010(), 14);
    mark(11); fails=fails+check(t011(), 3);
    mark(12); fails=fails+check(t012(), 7);
    mark(13); fails=fails+check(t013(), 2);
    mark(14); fails=fails+check(t014(), 1);
    mark(15); fails=fails+check(t015(), 2);
    mark(16); fails=fails+check(t016(), 1);
    mark(17); fails=fails+check(t017(), 1);
    mark(18); fails=fails+check(t018(), 0);
    mark(19); fails=fails+check(t019(), 10);
    mark(20); fails=fails+check(t020(), 45);
    mark(21); fails=fails+check(t021(), 3);
    mark(22); fails=fails+check(t022(), 3);
    mark(23); fails=fails+check(t023(), 2);
    mark(24); fails=fails+check(t024(), 2);
    mark(25); fails=fails+check(t025(), 2);
    mark(26); fails=fails+check(t026(), 4);
    mark(27); fails=fails+check(t027(), 6);
    mark(28); fails=fails+check(t028(), 2);
    mark(29); fails=fails+check(t029(), 5);
    mark(30); fails=fails+check(t030(), 5);
    mark(31); fails=fails+check(t031(), 50);
    mark(32); fails=fails+check(t032(), 8);
    mark(33); fails=fails+check(t033(), 6);
    mark(34); fails=fails+check(t034(), 42);
    mark(35); fails=fails+check(t035(), 10);
    mark(36); fails=fails+check(t036(), 12);
    mark(37); fails=fails+check(t037(), 7);
    mark(38); fails=fails+check(t038(), 3);
    mark(39); fails=fails+check(t039(), 2);
    mark(40); fails=fails+check(t040(), 12);
    mark(41); fails=fails+check(t041(), 611);
    mark(42); fails=fails+check(t042(), 1066);
    mark(43); fails=fails+check(t043(), 9);
    mark(44); fails=fails+check(t044(), 2105432);
    mark(45); fails=fails+check(t045(), 0);
    mark(46); fails=fails+check(t046(), 13);
    mark(47); fails=fails+check(t047(), 2160);
    mark(48); fails=fails+check(t048(), 87);
    mark(49); fails=fails+check(t049(), 301);
    mark(50); fails=fails+check(t050(), 5);
    mark(51); fails=fails+check(t051(), 2100);
    mark(52); fails=fails+check(t052(), 100);
    mark(53); fails=fails+check(t053(), 42);
    mark(54); fails=fails+check(t054(), 34);
    mark(55); fails=fails+check(t055(), 10);
    mark(56); fails=fails+check(t056(), 1);
    mark(57); fails=fails+check(t057(), 6);
    mark(58); fails=fails+check(t058(), 3);
    mark(59); fails=fails+check(t059(), 33);
    mark(60); fails=fails+check(t060(), 705);
    mark(61); fails=fails+check(t061(), 32);
    mark(62); fails=fails+check(t062(), 6);
    mark(63); fails=fails+check(t063(), 15);
    mark(64); fails=fails+check(t064(), 1020);
    mark(65); fails=fails+check(t065(), 3);
    mark(66); fails=fails+check(t066(), 3);
    mark(67); fails=fails+check(t067(), 9);
    mark(68); fails=fails+check(t068(), 44);
    mark(69); fails=fails+check(t069(), 15);
    mark(70); fails=fails+check(t070(), 16);
    mark(71); fails=fails+check(t071(), 33);
    mark(72); fails=fails+check(t072(), 246);
    mark(73); fails=fails+check(t073(), 12034);
    mark(74); fails=fails+check(t074(), 200340);
    mark(75); fails=fails+check(t075(), 1342);
    mark(76); fails=fails+check(t076(), 1);
    mark(77); fails=fails+check(t077(), 3);
    mark(78); fails=fails+check(t078(), 12);
    mark(79); fails=fails+check(t079(), 22);
    mark(80); fails=fails+check(t080(), 31053);
    mark(81); fails=fails+check(t081(), 3);
    mark(82); fails=fails+check(t082(), 11);
    mark(83); fails=fails+check(t083(), 14);
    mark(84); fails=fails+check(t084(), 20020);
    mark(85); fails=fails+check(t085(), 53);
    mark(86); fails=fails+check(t086(), 3);
    mark(87); fails=fails+check(t087(), 7);
    mark(88); fails=fails+check(t088(), 3);
    mark(89); fails=fails+check(t089(), 220);
    mark(90); fails=fails+check(t090(), 106);
    mark(91); fails=fails+check(t091(), 7);
    mark(92); fails=fails+check(t092(), 3101);
    mark(93); fails=fails+check(t093(), 232);
    mark(94); fails=fails+check(t094(), 3);
    mark(95); fails=fails+check(t095(), 313);
    mark(96); fails=fails+check(t096(), 22);
    mark(97); fails=fails+check(t097(), 12);
    mark(98); fails=fails+check(t098(), 372);
    mark(99); fails=fails+check(t099(), 123);
    mark(100); fails=fails+check(t100(), 163);
    mark(101); fails=fails+check(t101(), 62);
    mark(102); fails=fails+check(t102(), 1);
    mark(103); fails=fails+check(t103(), 43);
    mark(104); fails=fails+check(t104(), 12);
    mark(105); fails=fails+check(t105(), 1089);
    mark(106); fails=fails+check(t106(), 1203);
    mark(107); fails=fails+check(t107(), 7234);
    mark(108); fails=fails+check(t108(), 123);
    mark(109); fails=fails+check(t109(), 234);
    mark(110); fails=fails+check(t110(), 233);
    mark(111); fails=fails+check(t111(), 99);
    mark(112); fails=fails+check(t112(), 234001);
    mark(113); fails=fails+check(t113(), 3);
    mark(114); fails=fails+check(t114(), 329);
    mark(115); fails=fails+check(t115(), 422);
    mark(116); fails=fails+check(t116(), 97);
    mark(117); fails=fails+check(t117(), 781);
    mark(118); fails=fails+check(t118(), 19);
    mark(119); fails=fails+check(t119(), 231);
    mark(120); fails=fails+check(t120(), 331);
    mark(121); fails=fails+check(t121(), 872);
    mark(122); fails=fails+check(t122(), 51);
    mark(123); fails=fails+check(t123(), 11);
    mark(124); fails=fails+check(t124(), 11);
    mark(125); fails=fails+check(t125(), 11);
    mark(126); fails=fails+check(t126(), 111);
    mark(127); fails=fails+check(t127(), 111);
    mark(128); fails=fails+check(t128(), 1);
    mark(129); fails=fails+check(t129(), 66);
    mark(130); fails=fails+check(t130(), 66);
    mark(131); fails=fails+check(t131(), 18);
    mark(132); fails=fails+check(t132(), 105156);
    mark(133); fails=fails+check(t133(), 210321);
    mark(134); fails=fails+check(t134(), 34);
    mark(135); fails=fails+check(t135(), 32);
    mark(136); fails=fails+check(t136(), 221);
    mark(137); fails=fails+check(t137(), 336);
    mark(138); fails=fails+check(t138(), 2000);
    mark(139); fails=fails+check(t139(), 321);
    mark(140); fails=fails+check(t140(), 60);
    mark(141); fails=fails+check(t141(), 12);
    mark(142); fails=fails+check(t142(), 12);
    mark(143); fails=fails+check(t143(), 6099);
    mark(144); fails=fails+check(t144(), 212);
    mark(145); fails=fails+check(t145(), 11);
    mark(146); fails=fails+check(t146(), 111);
    mark(147); fails=fails+check(t147(), 11);
    mark(148); fails=fails+check(t148(), 325);
    mark(149); fails=fails+check(t149(), 504);
    mark(150); fails=fails+check(t150(), 9999);
    mark(151); fails=fails+check(t151(), 11);
    mark(152); fails=fails+check(t152(), 1);
    mark(153); fails=fails+check(t153(), 84);
    mark(154); fails=fails+check(t154(), 2060);
    mark(155); fails=fails+check(t155(), 126);
    mark(156); fails=fails+check(t156(), 1030300);
    mark(157); fails=fails+check(t157(), 2520);
    mark(158); fails=fails+check(t158(), 53093);
    mark(159); fails=fails+check(t159(), 5309);
    mark(160); fails=fails+check(t160(), 409);
    mark(161); fails=fails+check(t161(), 1209);
    mark(162); fails=fails+check(t162(), 5309);
    mark(163); fails=fails+check(t163(), 2535830);
    mark(164); fails=fails+check(t164(), 923);
    mark(165); fails=fails+check(t165(), 202015);
    mark(166); fails=fails+check(t166(), 15);
    mark(167); fails=fails+check(t167(), 5007);
    mark(168); fails=fails+check(t168(), 15);
    mark(169); fails=fails+check(t169(), 15);
    mark(170); fails=fails+check(t170(), 95);
    mark(171); fails=fails+check(t171(), 15157);
    mark(172); fails=fails+check(t172(), 15);
    mark(173); fails=fails+check(t173(), 98202);
    mark(174); fails=fails+check(t174(), 1600);
    mark(175); fails=fails+check(t175(), 20215);
    mark(176); fails=fails+check(t176(), 1529);
    mark(177); fails=fails+check(t177(), 1509);
    mark(178); fails=fails+check(t178(), 5003);
    mark(179); fails=fails+check(t179(), 15903);
    mark(180); fails=fails+check(t180(), 40779);
    mark(181); fails=fails+check(t181(), 4129);
    mark(182); fails=fails+check(t182(), 691);
    mark(183); fails=fails+check(t183(), 27);
    mark(184); fails=fails+check(t184(), 5);
    mark(185); fails=fails+check(t185(), 1213);
    mark(186); fails=fails+check(t186(), 97);
    mark(187); fails=fails+check(t187(), 5002);
    mark(188); fails=fails+check(t188(), 12);
    mark(189); fails=fails+check(t189(), 37);
    mark(190); fails=fails+check(t190(), 7);
    mark(191); fails=fails+check(t191(), 52);
    mark(192); fails=fails+check(t192(), 40);
    mark(193); fails=fails+check(t193(), 1);
    mark(194); fails=fails+check(t194(), 105);
    mark(195); fails=fails+check(t195(), 8);

    mark(204); fails=fails+check(t204(), 2);
    mark(205); fails=fails+check(t205(), 302);
    mark(206); fails=fails+check(t206(), 309);
    mark(207); fails=fails+check(t207(), 333999);
    mark(208); fails=fails+check(t208(), 300);
    mark(209); fails=fails+check(t209(), 1300);
    mark(210); fails=fails+check(t210(), 7100);
    mark(211); fails=fails+check(t211(), 20002);
    mark(212); fails=fails+check(t212(), 1);
    mark(213); fails=fails+check(t213(), 110);
    mark(214); fails=fails+check(t214(), 1);
    mark(215); fails=fails+check(t215(), 7);
    mark(216); fails=fails+check(t216(), 12);
    mark(217); fails=fails+check(t217(), 7);
    mark(218); fails=fails+check(t218(), 1);
    mark(219); fails=fails+check(t219(), 1);
    mark(220); fails=fails+check(t220(), 1);
    mark(221); fails=fails+check(t221(), 1);
    mark(222); fails=fails+check(t222(), 9);
    mark(223); fails=fails+check(t223(), 11);
    print_str("done"); putchar(10);
    return fails > 0;
}
