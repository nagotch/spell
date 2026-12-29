# 入力の一括読み: 最初の入力操作のときに標準入力の
# 全内容を一度だけ読み、グローバルなバッファとカーソルで保持する。
# 以後の read_int / read_token / read_line / read_str はバッファ上を
# 進むだけになり、1文字ごとの getchar 呼び出しが消える。読み込みは
# 遅延実行（入力を使わないプログラムは標準入力でブロックしない）。
# バッファはグローバルなので Drop の対象にはならない。
# 注意: 利用者が getchar() を直接呼ぶと読み位置がずれる（バッファに
# 取り込まれた分は stdio 側から読めない）。一括読みの速さを優先する
# 判断で、この不整合は許容する
__stdin_buf: [char] = [];
__stdin_pos = 0;
__stdin_len = 0;
__stdin_ready = false;

def __ensure_stdin() {
    rw __stdin_ready, __stdin_buf, __stdin_len
    if !__stdin_ready {
        __stdin_ready = true;
        __stdin_buf = __spell_read_stdin_chars();
        __stdin_len = __stdin_buf.len;
        # 末尾に番兵として 0 を1つ足す。read_int の内側ループが
        # 「まだバッファ内か」の判定なしに次の文字を覗けるように
        # するため（0 は空白でも数字でも符号でもないので、番兵に
        # 当たると読み取りループが EOF のときと同じ形で止まる）。
        # 有効な長さは __stdin_len で管理し、番兵が読み取り結果に
        # 現れることはない
        __stdin_buf.append(0);
    }
}

# 読み取り関数群は、カーソル位置の文字を c に覗きながら進む形に
# してある（添え字アクセスは1文字につき1回だけ。条件式の中で
# 繰り返し添え字を引くと、回り込み判定つきの生成コードが文字ごとに
# 数回走って getchar 実装より遅くなるため）。pos は「c が覗いている
# 文字の位置」で、最後に終端の1文字分を進めて __stdin_pos へ戻す
#[cfg(not(debug))]
#[doc("標準入力から整数を n 個読み、配列で返す。")]
#[unchecked]
def read_ints(n: int) -> [int] {
    rw __stdin_pos
    a = [0; n];
    if n == 0 { return a; }
    if !__stdin_ready { __ensure_stdin(); }
    # read_int を1個ずつ呼ぶ形だと、呼び出しと読み位置の出し入れが
    # 個数分だけ乗るため、解析の芯をここにも書いて一括で読む。
    # 読み位置の進み方（空白の読み飛ばし・符号・終端1文字の消費）は
    # read_int と完全に揃えてある
    slen = __stdin_len;
    pos = __stdin_pos;
    c = __stdin_buf[pos];
    i = 0;
    while i < n {
        while c == 32 || c == 10 || c == 13 || c == 9 {
            pos += 1;
            c = __stdin_buf[pos];
        }
        is_negative = c == 45;
        if is_negative {
            pos += 1;
            c = __stdin_buf[pos];
        }
        v = 0; # 負の側で積み、最小の int も途中であふれさせない
        while 48 <= c && c <= 57 {
            v = v * 10 - (c - 48);
            pos += 1;
            c = __stdin_buf[pos];
        }
        if pos < slen { pos += 1; c = __stdin_buf[pos]; }
        if !is_negative { v = -v; }
        a[i] = v;
        i += 1;
    }
    __stdin_pos = pos;
    return a;
}

#[doc("標準入力から整数を h 行 w 列の二次元配列として読む。")]
def read_ints2(h: int, w: int) -> [[int]] {
    a = [[0]; h];
    for i in h { a[i] = read_ints(w); }
    return a;
}

#[doc("標準入力から整数を n 個読み、それぞれ 1 を引いた配列を返す。")]
def read_ints_dec(n: int) -> [int] {
    a = read_ints(n);
    for i in n { a[i] -= 1; }
    return a;
}

#[cfg(not(debug))]
#[doc("標準入力から空白区切りのトークンを1個読む。")]
#[unchecked]
def read_token() -> str {
    rw __stdin_pos
    if !__stdin_ready { __ensure_stdin(); }
    n = __stdin_len;
    pos = __stdin_pos;
    c = -1;
    if pos < n { c = __stdin_buf[pos]; }
    while c == 32 || c == 10 || c == 13 || c == 9 {
        pos += 1;
        if pos < n { c = __stdin_buf[pos]; } else { c = -1; }
    }
    start = pos;
    while c != -1 && c != 32 && c != 10 && c != 13 && c != 9 {
        pos += 1;
        if pos < n { c = __stdin_buf[pos]; } else { c = -1; }
    }
    end = pos;
    # 終端の区切り文字も消費する（getchar 実装の読み位置と揃える）
    if pos < n { pos += 1; }
    __stdin_pos = pos;
    return str(__stdin_buf[start:end]);
}

#[doc("標準入力から空白区切りのトークンを n 個読む。")]
def read_tokens(n: int) -> [str] {
    if n == 0 { return []; }
    a = [""; n];
    for i in n { a[i] = read_token(); }
    return a;
}

#[cfg(not(debug))]
#[doc("標準入力の現在位置から次の改行までを読む。末尾の改行は返さない。")]
#[unchecked]
def read_line() -> str {
    rw __stdin_pos
    if !__stdin_ready { __ensure_stdin(); }
    n = __stdin_len;
    start = __stdin_pos;
    pos = start;
    c = -1;
    if pos < n { c = __stdin_buf[pos]; }
    while c != -1 && c != 10 {
        pos += 1;
        if pos < n { c = __stdin_buf[pos]; } else { c = -1; }
    }
    end = pos;
    # 行末の改行も消費する（getchar 実装の読み位置と揃える）
    if pos < n { pos += 1; }
    __stdin_pos = pos;
    return str(__stdin_buf[start:end]);
}

# `in<float>` の実体
def __read_float() -> float {
    s = read_token();
    return __spell_str_to_float(s._chars);
}

# `in<T>[n]` / `in<T>[h][w]` の実体（int と str は専用の関数を使う）
def __read_array<T>(n: int) -> [T] {
    if n <= 0 { return []; }
    first: T = in;
    a: [T] = [first; n];
    i = 1;
    while i < n {
        a[i] = in;
        i += 1;
    }
    return a;
}

def __read_array2<T>(h: int, w: int) -> [[T]] {
    a: [[T]] = [];
    for _ in h {
        row: [T] = in[w];
        a.append(row);
    }
    return a;
}

#[doc("真なら Yes、偽なら No を改行付きで出力する。")]
def print_yn(b: bool) {
    if b { print("Yes"); } else { print("No"); }
}


#[cfg(not(debug))]
#[doc("標準入力から空白を読み飛ばして整数を1個読む。")]
#[unchecked]
def read_int() -> int {
    rw __stdin_pos
    if !__stdin_ready { __ensure_stdin(); }
    n = __stdin_len;
    pos = __stdin_pos;
    # pos は常に n 以下（読み取り側が保つ不変条件）で、バッファの
    # 末尾には番兵の 0 があるため、範囲判定なしに覗いてよい
    c = __stdin_buf[pos];
    # 先行する空白は読み飛ばす（read_token と揃える。これが
    # 無いと、空白が2つ以上続いたり入力の先頭に空白があると 0 を
    # 返して以降の読みが全部ずれる）
    while c == 32 || c == 10 || c == 13 || c == 9 {
        pos += 1;
        c = __stdin_buf[pos];
    }
    is_negative = c == 45;
    if is_negative {
        pos += 1;
        c = __stdin_buf[pos];
    }
    ret = 0;
    while 48 <= c && c <= 57 {
        ret = ret * 10 - (c - 48);
        pos += 1;
        c = __stdin_buf[pos];
    }
    # 数字の直後の1文字（区切り）も消費する。getchar 実装では終端の
    # 1文字を読み過ぎて捨てていたため、read_line などと混ぜたときの
    # 読み位置を従来と揃える
    if pos < n { pos += 1; }
    __stdin_pos = pos;
    if !is_negative {
        ret = -ret;
    }
    return ret;
}

#[cfg(not(debug))]
#[doc("標準入力の現在位置から EOF までの残りをすべて読む。")]
def read_str() -> str {
    rw __stdin_pos
    if !__stdin_ready { __ensure_stdin(); }
    start = __stdin_pos;
    __stdin_pos = __stdin_len;
    return str(__stdin_buf[start:__stdin_len]);
}

#[doc("整数を10進表記で標準出力に書く。改行は付けない。")]
def print_int(n: int) {
    s = n.__str__();
    print_str(s);
}

# アセンブリでは標準 putchar の場合に限り一括出力に置き換える。
#[doc("文字列を標準出力に書く。改行は付けない。")]
def print_str(s: str) {
    for c in s._chars {
        putchar(c);
    }
}

def __println(s: str) {
    print_str(s);
    putchar(10);
}

# int の10進表示の長さ（符号込み）。10 のべき乗との比較で
# 除算を使わずに数える（-10^18 以下を先に返すため符号反転で
# INT64_MIN もあふれない）
def __int_str_len(n: int) -> int {
    c = 0;
    if n < 0 {
        if n <= -1000000000000000000 { return 20; }
        c = 1;
        n = -n;
    }
    if n < 10000000000 {
        if n < 100000 {
            if n < 100 { return c + (1 if n < 10 else 2); }
            if n < 1000 { return c + 3; }
            return c + (4 if n < 10000 else 5);
        }
        if n < 10000000 { return c + (6 if n < 1000000 else 7); }
        if n < 100000000 { return c + 8; }
        return c + (9 if n < 1000000000 else 10);
    }
    if n < 100000000000000 {
        if n < 1000000000000 { return c + (11 if n < 100000000000 else 12); }
        return c + (13 if n < 10000000000000 else 14);
    }
    if n < 10000000000000000 { return c + (15 if n < 1000000000000000 else 16); }
    if n < 100000000000000000 { return c + 17; }
    return c + (18 if n < 1000000000000000000 else 19);
}

# [int] の表示（array.__str__ と同じ「要素間は半角スペース1つ」の
# 形）を、要素ごとの str 実体を作らずに文字配列として組み立てる。
#総長を先に数えて1回だけ確保し、添え字書き込みで
# 埋める
def __int_array_chars(ro a: [int]) -> [char] {
    n = a.len;
    total = n - 1 if n > 0 else 0;
    for i in n {
        total += __int_str_len(a[i]);
    }
    buf: [char] = [0; total];
    pos = 0;
    for i in n {
        if i > 0 { buf[pos] = 32; pos += 1; }
        v = a[i];
        stop = pos + __int_str_len(v);
        if v == 0 {
            buf[pos] = 48;
        } else {
            p = stop;
            if v < 0 {
                buf[pos] = 45;
                if v == -9223372036854775807 - 1 {
                    p -= 1;
                    buf[p] = 56;
                    v = 922337203685477580;
                } else {
                    v = -v;
                }
            }
            while v > 0 {
                q = v / 10;
                p -= 1;
                buf[p] = 48 + (v - q * 10);
                v = q;
            }
        }
        pos = stop;
    }
    return buf;
}

# [int] の print 専用経路。型検査が、出力文に由来する
# print（`<<` を含む）をこちらへ振り替える。出力は array.__str__
# 経由とバイト単位で同一
def __print_int_array(ro a: [int]) {
    __println(str(__int_array_chars(a)));
}

# 複数値の print 用。区切りと改行は呼び出し側が出す
def __print_int_array_no_newline(ro a: [int]) {
    print_str(str(__int_array_chars(a)));
}

# ドライバ層。コンパイラ組み込みプリミティブ（__spell_*）の
# 薄いラッパで、argv・ファイル・stderr・終了コードを扱う

# コマンドライン引数。[0] はプログラム名（C / sys.argv と同じ）
#[doc("コマンドライン引数を返す。[0] はプログラム名。")]
def args() -> [str] {
    n = __spell_argc();
    if n == 0 { return []; }
    r = [""; n];
    for i in n { r[i] = str(__spell_argv_chars(i)); }
    return r;
}

# read_file の結果。ok は、開けて最後まで読めたときだけ true。
# 空のファイルは ok = true で text = ""
class FileData {
    ok: bool;
    text: str;

    def __init__(self, ok: bool, text: str) {
        self.ok = ok;
        self.text = text;
    }
}

#[doc("path のファイル全体を読む。結果の ok が真のときだけ text が有効。")]
def read_file(path: str) -> FileData {
    ok, chars = __spell_read_file_chars(path._chars);
    return FileData(ok, str(chars));
}

# 全部書けて閉じられたら true
#[doc("path へ text を書き出す。全部書けて閉じられたら true。")]
def write_file(path: str, text: str) -> bool {
    return __spell_write_file_chars(path._chars, text._chars) == 1;
}

# eprint の実体（print の __println に相当）。文字列化は型検査側で済み、
# ここでは改行を付けて stderr へ出す
def __eprintln(s: str) {
    nl: [char] = [10];
    __spell_stderr_chars(s._chars + nl);
}

# debug() の実体。改行なしで stderr へ出す
def __eprint_str(s: str) {
    __spell_stderr_chars(s._chars);
}

# debug() 用の文字列エスケープ。二重引用符で囲み、特殊文字を戻す
def __debug_str(s: str) -> str {
    r: [char] = [34];
    for c in s._chars {
        if c == 34 { r.append(92); r.append(34); }
        else if c == 92 { r.append(92); r.append(92); }
        else if c == 10 { r.append(92); r.append(110); }
        else if c == 13 { r.append(92); r.append(114); }
        else if c == 9 { r.append(92); r.append(116); }
        else { r.append(c); }
    }
    r.append(34);
    return str(r);
}

#[cfg(debug)]
#[doc("標準入力から空白を読み飛ばして整数を1個読む。")]
def read_int() -> int {
    c = __spell_stdin_char();
    while c == 32 || c == 10 || c == 13 || c == 9 {
        c = __spell_stdin_char();
    }
    negative = c == 45;
    if negative { c = __spell_stdin_char(); }
    v = 0;
    while 48 <= c && c <= 57 {
        v = v * 10 - (c - 48);
        c = __spell_stdin_char();
    }
    if negative { return v; }
    return -v;
}

#[cfg(debug)]
#[doc("標準入力から整数を n 個読み、配列で返す。")]
def read_ints(n: int) -> [int] {
    a = [0; n];
    for i in n { a[i] = read_int(); }
    return a;
}

# debug では区切り文字まで読み、次の入力を先取りしない。
# 先行空白、終端1文字の消費、EOF での戻り値は一括読みと揃える。
#[cfg(debug)]
#[doc("標準入力から空白区切りのトークンを1個読む。")]
def read_token() -> str {
    c = __spell_stdin_char();
    while c == 32 || c == 10 || c == 13 || c == 9 {
        c = __spell_stdin_char();
    }
    a: [char] = [];
    while c != -1 && c != 32 && c != 10 && c != 13 && c != 9 {
        a.append(c);
        c = __spell_stdin_char();
    }
    return str(a);
}

#[cfg(debug)]
#[doc("標準入力の現在位置から次の改行までを読む。末尾の改行は返さない。")]
def read_line() -> str {
    a: [char] = [];
    c = __spell_stdin_char();
    while c != -1 && c != 10 {
        a.append(c);
        c = __spell_stdin_char();
    }
    return str(a);
}

# 残り全体を返す read_str の終端は EOF。
#[cfg(debug)]
#[doc("標準入力の現在位置から EOF までの残りをすべて読む。")]
def read_str() -> str {
    a: [char] = [];
    c = __spell_stdin_char();
    while c != -1 {
        a.append(c);
        c = __spell_stdin_char();
    }
    return str(a);
}

def __spell_input_constraint_failed(line: int, condition: str, index: int, lhs: int, rhs: int) {
    if index >= 0 {
        __eprintln(f"行 {line}: 制約違反 {condition} (添字 {index}, 実値 {lhs}, {rhs})");
    } else {
        __eprintln(f"行 {line}: 制約違反 {condition} (実値 {lhs}, {rhs})");
    }
}
