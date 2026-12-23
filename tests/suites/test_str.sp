# str のテスト（step 145 で新設）。主に `s[i] = v`（__setitem__）と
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
# 書き込みになり、辞書へは書き戻されない（step 108 系の対象外。
# 現行のクラス一般の挙動を記録する）。要素とリテラルは無事
def t016() { d = Dict<str, str>(zero_str); d["k"] = "ab"; d["k"][0] = "x"; r = 0; if (d["k"] == "ab") { r = r + 1; } if ("a" + "b" == "ab") { r = r + 2; } return r; }

gg145 = "abc";
def setg145() { gg145[0] = "x"; return 0; }
def t017() { setg145(); if (gg145 == "xbc") { return 1; } return 0; }

def setrw145(rw a: [str]) { a[0][0] = "x"; return 0; }
def t018() { t = ["abc"]; setrw145(t); r = 0; if (t[0] == "xbc") { r = r + 1; } if ("a" + "bc" == "abc") { r = r + 2; } return r; }

def t019() { s = "abc"; s[1] = "z"; r = 0; if (s + "d" == "azcd") { r = r + 1; } if (s.len == 3) { r = r + 2; } return r; }
def t020() { a = "abc"; b = "abc"; a[0] = "x"; r = 0; if (b == "abc") { r = r + 1; } if (a == "xbc") { r = r + 2; } return r; }

g145ord = "abc";
def idx145() -> int { g145ord[0] = "z"; return 0; }
def rhs145() -> str { g145ord[1] = "y"; return "x"; }
def rhs145b() -> str { g145ord = "zz"; return "q"; }
gg145arr = ["ab", "cd"];
def idx145d() -> int { gg145arr[0] = "zz"; return 0; }

# 評価順序（step 145 修正ラウンド）: 添字式の副作用が受け手自身を
# 書き換える形。添字は付け替えより先に評価されるので、外側の
# 書き込みは副作用後の文字列へ届く（付け替えが先だと失われる）
def t021() { g145ord = "abc"; g145ord[idx145()] = "x"; if (g145ord == "xbc") { return 1; } return 0; }
# 右辺の副作用が受け手を書き換える形（右辺が最初に評価される）
def t022() { g145ord = "abc"; g145ord[0] = rhs145(); if (g145ord == "xyc") { return 1; } return 0; }
# 右辺が受け手の変数自体を付け替える形。通常代入と同じく、
# 付け替え後の文字列へ書き込む
def t023() { g145ord = "abc"; g145ord[0] = rhs145b(); if (g145ord == "qz") { return 1; } return 0; }
# 配列要素が受け手で、setitem の添字式がその要素を付け替える形
def t024() { gg145arr = ["ab", "cd"]; gg145arr[0][idx145d()] = "x"; r = 0; if (gg145arr[0] == "xz") { r = r + 1; } if (gg145arr[1] == "cd") { r = r + 2; } return r; }

# step 181: 空文字列・単一バイト・非重複・末尾境界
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

# step 213: 空・前方一致・NUL 後の差・符号なしバイト順。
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

def check(got, expected) {
    if (got != expected) return 1;
    return 0;
}

def main() {
    fails = 0;

    mark(1); fails=fails+check(t001(), 3);
    mark(2); fails=fails+check(t002(), 3);
    mark(3); fails=fails+check(t003(), 7);
    mark(4); fails=fails+check(t004(), 7);
    mark(5); fails=fails+check(t005(), 1);
    mark(6); fails=fails+check(t006(), 1);
    mark(7); fails=fails+check(t007(), 1);
    mark(8); fails=fails+check(t008(), 1);
    mark(9); fails=fails+check(t009(), 3);
    mark(10); fails=fails+check(t010(), 3);
    mark(11); fails=fails+check(t011(), 3);
    mark(12); fails=fails+check(t012(), 3);
    mark(13); fails=fails+check(t013(), 3);
    mark(14); fails=fails+check(t014(), 3);
    mark(15); fails=fails+check(t015(), 1);
    mark(16); fails=fails+check(t016(), 3);
    mark(17); fails=fails+check(t017(), 1);
    mark(18); fails=fails+check(t018(), 3);
    mark(19); fails=fails+check(t019(), 3);
    mark(20); fails=fails+check(t020(), 3);
    mark(21); fails=fails+check(t021(), 1);
    mark(22); fails=fails+check(t022(), 1);
    mark(23); fails=fails+check(t023(), 1);
    mark(24); fails=fails+check(t024(), 3);
    mark(25); fails=fails+check(t025(), 1);
    mark(26); fails=fails+check(t026(), 1);
    mark(27); fails=fails+check(t027(), 1);
    print_str("done"); putchar(10);
    return fails > 0;
}
