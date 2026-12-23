# str のテスト。主に `s[i] = v`（__setitem__）と
# その値セマンティクス（共有インスタンスを汚染しないこと）を守る。
# リテラルの無事は、連結で作った別の文字列との比較で確かめる
# （同じリテラル同士の比較では、汚染されていても等しくなってしまう）

def t001() { s = "abc"; s[0] = "x"; r = 0; if (s == "xbc") { r = r + 1; } if ("a" + "bc" == "abc") { r = r + 2; } return r; }
def t002() { t = "hello"; u = t; u[0] = "x"; r = 0; if (t == "hello") { r = r + 1; } if (u == "xello") { r = r + 2; } return r; }
def t003() { s = "abc"; c = s[0]; c[0] = "x"; r = 0; if (s == "abc") { r = r + 1; } if (c == "x") { r = r + 2; } if ("banana"[1] == "a") { r = r + 4; } return r; }
def t004() { g = ["ab", "cd"]; g[0][0] = "x"; r = 0; if (g[0] == "xb") { r = r + 1; } if (g[1] == "cd") { r = r + 2; } if ("a" + "b" == "ab") { r = r + 4; } return r; }
def t005() { s = "abcde"; i = 0; while (i < 5) { s[i] = "z"; i = i + 1; } if (s == "zzzzz") { return 1; } return 0; }
def t006() { s = "abc"; s[-1] = "x"; if (s == "abx") { return 1; } return 0; }
def t007() { s = "abc"; s[0] = "xyz"; if (s == "xbc") { return 1; } return 0; }
def t008() { s = "abc"; s[1] = s[2]; if (s == "acc") { return 1; } return 0; }
def t009() { s = "abc"; s[0] += "x"; r = 0; if (s == "abc") { r = r + 1; } if ("a" + "bc" == "abc") { r = r + 2; } return r; }

class StrBox145 {
    s: str;
    def __init__(self, s: str) { self.s = s; }
}
def t010() { b = StrBox145("abc"); b.s[0] = "x"; r = 0; if (b.s == "xbc") { r = r + 1; } if ("a" + "bc" == "abc") { r = r + 2; } return r; }

def setfirst145(s: str) -> str { s[0] = "x"; return s; }
def t011() { t = "abc"; r = setfirst145(t); q = 0; if (r == "xbc") { q = q + 1; } if (t == "abc") { q = q + 2; } return q; }

def t012() { q: Deque<str> = Deque(); q.push_back("q"); s = "abc"; s[0] <- q; r = 0; if (s == "qbc") { r = r + 1; } if ("a" + "bc" == "abc") { r = r + 2; } return r; }
def t013() { s = "abc"; s[0][0] = "x"; r = 0; if (s == "abc") { r = r + 1; } if ("zzz"[0] == "z") { r = r + 2; } return r; }
def t014() { g = ["ab", "cd"]; j = 0; while (j < 10) { g[j % 2][0] = "y"; j = j + 1; } r = 0; if (g[0] == "yb") { r = r + 1; } if (g[1] == "yd") { r = r + 2; } return r; }

def mk145() -> str { return "abc"; }
def t015() { s = mk145(); s[0] = "x"; if (s == "xbc") { return 1; } return 0; }

# Dict 要素への添字代入は、他のクラス要素と同じく一時コピーへの
# 書き込みになり、辞書へは書き戻されない（書き戻しの対象外。
# 現行のクラス一般の挙動を記録する）。要素とリテラルは無事
def t016() { d = Dict<str, str>(zero_str); d["k"] = "ab"; d["k"][0] = "x"; r = 0; if (d["k"] == "ab") { r = r + 1; } if ("a" + "b" == "ab") { r = r + 2; } return r; }

gg145 = "abc";
def setg145() { rw gg145; gg145[0] = "x"; return 0; }
def t017() { setg145(); if (gg145 == "xbc") { return 1; } return 0; }

def setrw145(rw a: [str]) { a[0][0] = "x"; return 0; }
def t018() { t = ["abc"]; setrw145(t); r = 0; if (t[0] == "xbc") { r = r + 1; } if ("a" + "bc" == "abc") { r = r + 2; } return r; }

def t019() { s = "abc"; s[1] = "z"; r = 0; if (s + "d" == "azcd") { r = r + 1; } if (s.len == 3) { r = r + 2; } return r; }
def t020() { a = "abc"; b = "abc"; a[0] = "x"; r = 0; if (b == "abc") { r = r + 1; } if (a == "xbc") { r = r + 2; } return r; }

g145ord = "abc";
def idx145() -> int { rw g145ord; g145ord[0] = "z"; return 0; }
def rhs145() -> str { rw g145ord; g145ord[1] = "y"; return "x"; }
def rhs145b() -> str { rw g145ord; g145ord = "zz"; return "q"; }
gg145arr = ["ab", "cd"];
def idx145d() -> int { rw gg145arr; gg145arr[0] = "zz"; return 0; }

# 評価順序: 添字式の副作用が受け手自身を
# 書き換える形。添字は付け替えより先に評価されるので、外側の
# 書き込みは副作用後の文字列へ届く（付け替えが先だと失われる）
def t021() { rw g145ord; g145ord = "abc"; g145ord[idx145()] = "x"; if (g145ord == "xbc") { return 1; } return 0; }
# 右辺の副作用が受け手を書き換える形（右辺が最初に評価される）
def t022() { rw g145ord; g145ord = "abc"; g145ord[0] = rhs145(); if (g145ord == "xyc") { return 1; } return 0; }
# 右辺が受け手の変数自体を付け替える形。通常代入と同じく、
# 付け替え後の文字列へ書き込む
def t023() { rw g145ord; g145ord = "abc"; g145ord[0] = rhs145b(); if (g145ord == "qz") { return 1; } return 0; }
# 配列要素が受け手で、setitem の添字式がその要素を付け替える形
def t024() { rw gg145arr; gg145arr = ["ab", "cd"]; gg145arr[0][idx145d()] = "x"; r = 0; if (gg145arr[0] == "xz") { r = r + 1; } if (gg145arr[1] == "cd") { r = r + 2; } return r; }

# 空文字列・単一バイト・非重複・末尾境界
def t025() {
    if ("".count("") != 1 || "abc".count("") != 4) { return 0; }
    if ("".count("a") != 0 || "abc".count("z") != 0 || "abaca".count("a") != 3) { return 0; }
    if ("ab".count("aba") != 0 || "abac".count("abac") != 1) { return 0; }
    if ("aaaaa".count("aa") != 2 || "abaab".count("ab") != 2) { return 0; }
    if ("aaba".count("aba") != 1 || "aba".count("ac") != 0) { return 0; }
    nul = chr(0);
    if ((nul + "a" + nul).count(nul) != 2 || ("a" + nul).count("a" + nul) != 1) { return 0; }
    return 1;
}

# 空・前方一致・NUL 後の差・符号なしバイト順。
def t026() {
    nul = chr(0);
    lo = chr(127);
    hi = chr(128);
    xs = ["", nul, nul + "a", nul + "b", "a", "aa", lo, hi, chr(255)];
    for i in xs.len {
        for j in xs.len {
            a = xs[i];
            b = xs[j];
            if ((a < b) != (i < j) || (a <= b) != (i <= j)
                || (a > b) != (i > j) || (a >= b) != (i >= j)
                || (a == b) != (i == j) || (a != b) != (i != j)) { return 0; }
        }
    }
    return 1;
}

class Reverse213 {
    s: str;
    def __init__(self, s: str) { self.s = s; }
    def __lt__(self, o: Reverse213) -> bool { return o.s < self.s; }
}

def t027() {
    a = Reverse213("a");
    b = Reverse213("b");
    if (b < a && !(a < b)) { return 1; }
    return 0;
}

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
        (t001, 3), (t002, 3), (t003, 7), (t004, 7), (t005, 1),
        (t006, 1), (t007, 1), (t008, 1), (t009, 3), (t010, 3),
        (t011, 3), (t012, 3), (t013, 3), (t014, 3), (t015, 1),
        (t016, 3), (t017, 1), (t018, 3), (t019, 3), (t020, 3),
        (t021, 1), (t022, 1), (t023, 1), (t024, 3), (t025, 1),
        (t026, 1), (t027, 1)
    ];
    fails = run_tests(tests);

    print_str("done"); putchar(10);
    return fails > 0;
}
