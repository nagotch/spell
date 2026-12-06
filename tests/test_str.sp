// str のテスト（step 145 で新設）。主に `s[i] = v`（__setitem__）と
// その値セマンティクス（共有インスタンスを汚染しないこと）を守る。
// リテラルの無事は、連結で作った別の文字列との比較で確かめる
// （同じリテラル同士の比較では、汚染されていても等しくなってしまう）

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

// Dict 要素への添字代入は、他のクラス要素と同じく一時コピーへの
// 書き込みになり、辞書へは書き戻されない（step 108 系の対象外。
// 現行のクラス一般の挙動を記録する）。要素とリテラルは無事
def t016() { d = Dict<str, str>(zero_str); d["k"] = "ab"; d["k"][0] = "x"; r = 0; if (d["k"] == "ab") { r = r + 1; } if ("a" + "b" == "ab") { r = r + 2; } return r; }

gg145 = "abc";
def setg145() { gg145[0] = "x"; return 0; }
def t017() { setg145(); if (gg145 == "xbc") { return 1; } return 0; }

def setrw145(rw a: [str]) { a[0][0] = "x"; return 0; }
def t018() { t = ["abc"]; setrw145(t); r = 0; if (t[0] == "xbc") { r = r + 1; } if ("a" + "bc" == "abc") { r = r + 2; } return r; }

def t019() { s = "abc"; s[1] = "z"; r = 0; if (s + "d" == "azcd") { r = r + 1; } if (s.len == 3) { r = r + 2; } return r; }
def t020() { a = "abc"; b = "abc"; a[0] = "x"; r = 0; if (b == "abc") { r = r + 1; } if (a == "xbc") { r = r + 2; } return r; }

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
    print_str("done"); putchar(10);
    return fails > 0;
}
