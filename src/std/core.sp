# 1文字 str の共有キャッシュ: 文字コードごとの長さ1の str を一度だけ
# 作って使い回し、`s[i]` と chr のたびに新しい str を確保しない。
# 共有数を不滅にしておくので、書き換えも解放もされない
# （`__setitem__` 直接呼び出しは別）。
# 遅延初期化で、最初の利用時に256枠をまとめて構築する
__char_strs: [str] = [];
__char_strs_ready = false;

def __ensure_char_strs() {
    rw __char_strs, __char_strs_ready
    if !__char_strs_ready {
        __char_strs_ready = true;
        i = 0;
        while i < 256 {
            b: [char] = [i];
            c = str(b);
            __spell_str_pin(c);
            __char_strs.append(c);
            i += 1;
        }
    }
}

# 中身を写した新しい str。返り値への書き換えは s へ届かない。
# 型検査が、場所を持たない str への `s[i] = v` に差し込む
# （書き込みは捨てられるが、共有先は無事）
def __copy_str(s: str) -> str {
    return str(s._chars);
}

#[lang("str")]
class str {
    # 中身の文字コード列。`_` 始まりは内部実装の印で、
    # 利用者が直接触るための公開フィールドではない
    _chars: [char];

    def __init__(self, ro _chars: [char]) {
        # フィールドへの代入で複製されるため、str が
        # 所有する配列は引数と独立になる。引数は読み取り専用
        # 借用で受け、入口の複製は省く
        self._chars = _chars;
    }

    #[property]
    #[doc("文字列の長さをバイト数で返す。")]
    def len(ro self) -> int {
        return self._chars.len;
    }

    def __getitem__(ro self, i: int) -> str {
        # 共有キャッシュから返す。self._chars[i]
        # は文字コード（0〜255）なので、キャッシュへの添え字は
        # つねに範囲内。i 自体の範囲確認は _chars への添え字が
        # 担う（範囲外は実行時エラー）
        __ensure_char_strs();
        return __char_strs[self._chars[i]];
    }

    # 添字代入: i 番目の文字を v の先頭文字で置き換える。v が空なら
    # 実行時エラー（StrIter.__set_current__ は空なら何もしない）。
    # i の範囲外はエラー、負の添字は配列と同じ回り込み。通常構文では、
    # 共有中の str なら書き込み前に複製へ付け替える
    def __setitem__(self, i: int, v: str) {
        self._chars[i] = v._chars[0];
    }

    def __add__(ro self, o: str) -> str {
        # 自分の文字配列の複製へ、相手の文字を append で足す。
        #配列の __add__ 経由だと要素ごとのコピー
        # ループが支配的になるため、複製と成長はランタイム側の
        # 一括コピーに寄せる。結果の値は従来と変わらない
        r: [char] = self._chars;
        ol = o._chars.len;
        i = 0;
        while i < ol {
            r.append(o._chars[i]);
            i += 1;
        }
        return str(r);
    }

    # 文字演算。長さは値を使う時点で検査する。
    def __char_code(ro self) -> int {
        if self._chars.len != 1 {
            eprint("エラー: 文字演算には長さ1の文字列が必要です");
            exit(1);
        }
        return self._chars[0];
    }

    def __char_add(ro self, n: int) -> str {
        return chr((self.__char_code() + (n & 255)) & 255);
    }

    def __char_sub(ro self, n: int) -> str {
        return chr((self.__char_code() - (n & 255)) & 255);
    }

    def __char_diff(ro self, o: str) -> int {
        return self.__char_code() - o.__char_code();
    }

    # 繰り返し。配列の `__mul__` に委ねる。回数が 0 以下
    # なら空文字列（Python と同じ）
    def __mul__(ro self, n: int) -> str {
        return str(self._chars * max(n, 0));
    }

    def __eq__(ro self, o: str) -> bool {
        return self._chars == o._chars;
    }

    def __ne__(ro self, o: str) -> bool {
        return !(self == o);
    }

    # 辞書順（文字コードの列としての大小）。共通部分が等しければ
    # 短い方が小さい。アセンブリ版は文字配列を一括比較する
    def __lt__(ro self, o: str) -> bool {
        for a, b in zip(self._chars, o._chars) {
            if a != b { return a < b; }
        }
        return self._chars.len < o._chars.len;
    }

    def __le__(ro self, o: str) -> bool {
        return !(o < self);
    }

    def __hash__(ro self) -> int {
        h = 5381;
        for c in self._chars { h = h *% 1000000007 +% c; }
        return h;
    }

    def __str__(ro self) -> str {
        return self;
    }

    def __bool__(ro self) -> bool {
        return self._chars.len > 0;
    }

    def __iter__(ro self) -> StrIter {
        return StrIter(self);
    }

    #[property]
    #[doc("逆順にした新しい文字列を返す。")]
    def rev(ro self) -> str {
        return str(self._chars.rev);
    }

    # 部分文字列（スライス `s[lo:hi]` の実体）。境界は型検査が
    # 正規化済み（0 <= lo <= hi <= 長さ）で渡してくる
    def __slice__(ro self, lo: int, hi: int) -> str {
        return str(self._chars.__slice__(lo, hi));
    }

    # t で始まるかどうか
    #[doc("t で始まるかを返す。")]
    def starts_with(ro self, t: str) -> bool {
        m = t._chars.len;
        if m > self._chars.len { return false; }
        for a, b in zip(self._chars, t._chars) {
            if a != b { return false; }
        }
        return true;
    }

    # t で終わるかどうか
    #[doc("t で終わるかを返す。")]
    def ends_with(ro self, t: str) -> bool {
        n = self._chars.len;
        m = t._chars.len;
        if m > n { return false; }
        base = n - m;
        for i in m {
            if self._chars[base + i] != t._chars[i] { return false; }
        }
        return true;
    }

    # t が最初に現れる位置。無ければ -1。空の t は 0（Python と同じ）
    # アセンブリでは長さ付きのバイト列検索に置き換える。
    #[doc("部分文字列 t が最初に現れるバイト位置を返す。見つからなければ -1、t が空なら 0。")]
    def find(ro self, t: str) -> int {
        n = self._chars.len;
        m = t._chars.len;
        i = 0;
        while i + m <= n {
            j = 0;
            while j < m && self._chars[i + j] == t._chars[j] {
                j += 1;
            }
            if j == m { return i; }
            i += 1;
        }
        return -1;
    }

    # t を含むかどうか
    #[doc("t を部分文字列として含むかを返す。")]
    def contains(ro self, t: str) -> bool {
        return self.find(t) >= 0;
    }

    # t を部分文字列として含むかどうか（演算子 `in` の実体）。
    # 空の t は find が 0 を返すため、Python と同じく
    # 常に含む扱いになる
    def __contains__(ro self, t: str) -> bool {
        return self.find(t) >= 0;
    }

    # at から t が続いているか。at + t.len <= self.len が前提
    def __matches(ro self, at: int, ro t: str) -> bool {
        for j in t._chars.len {
            if self._chars[at + j] != t._chars[j] { return false; }
        }
        return true;
    }

    # sep で分割した部分文字列の配列。区切りが連続・端にある場合は
    # 空文字列が含まれる（Python の str.split(sep) と同じ）。
    # sep が空文字列の場合は分割せず、自分だけからなる配列を返す
    #[doc("sep で分割し、空の部分も残す。sep が空なら元の文字列だけを含む配列を返す。")]
    def split(ro self, sep: str) -> [str] {
        m = sep._chars.len;
        if m == 0 { return [self]; }
        n = self._chars.len;
        r = [self; self.count(sep) + 1];
        k = 0;
        start = 0;
        i = 0;
        if m == 1 {
            sep_byte = sep._chars[0];
            for j in n {
                if self._chars[j] == sep_byte {
                    r[k] = self.__slice__(start, j);
                    k += 1;
                    start = j + 1;
                }
            }
        } else {
            while i + m <= n {
                if self.__matches(i, sep) {
                    r[k] = self.__slice__(start, i);
                    k += 1;
                    i += m;
                    start = i;
                } else {
                    i += 1;
                }
            }
        }
        r[k] = self.__slice__(start, n);
        return r;
    }

    # a の要素を、自分の文字列を区切りにしてつないだ文字列。
    # 合計長を先に数え、結果の [char] を最終サイズで1回だけ確保
    # して添え字書き込みで埋める（__add__ の繰り返し
    # だと、コピーが積み重なって二乗オーダーになる）。引数は
    # 読み取り専用借用（ro）で受け、コピーしない
    #[doc("自分を区切りにして a の要素をつないだ文字列を返す。")]
    def join(ro self, ro a: [str]) -> str {
        n = a.len;
        sep_len = self._chars.len;
        total = 0;
        i = 0;
        while i < n {
            total += a[i]._chars.len;
            i += 1;
        }
        if n > 1 { total = total + sep_len * (n - 1); }
        out: [char] = [0; total];
        k = 0;
        for i in n {
            if i > 0 {
                j = 0;
                while j < sep_len {
                    out[k] = self._chars[j];
                    k += 1;
                    j += 1;
                }
            }
            s = a[i];
            slen = s._chars.len;
            for j in slen {
                out[k] = s._chars[j];
                k += 1;
            }
        }
        return str(out);
    }

    # atoi 式の変換: 先頭の空白（空白・タブ・改行など）と符号を
    # 読み、数字が続く間だけ読む。数字以外で止まり、数字が
    # 無ければ 0
    #[property]
    #[doc("先頭の空白と符号を読み、数字が続く間だけ読んで整数にする。数字が無ければ 0。")]
    def to_int(ro self) -> int {
        nlen = self._chars.len;
        i = 0;
        while i < nlen {
            c = self._chars[i];
            if c != 32 && !(9 <= c <= 13) { break; }
            i += 1;
        }
        negative = false;
        if i < nlen {
            c = self._chars[i];
            if c == 45 {
                negative = true;
                i += 1;
            } elif c == 43 {
                i += 1;
            }
        }
        n = 0;
        while i < nlen {
            c = self._chars[i];
            if !(48 <= c <= 57) { break; }
            n = n * 10 - (c - 48);
            i += 1;
        }
        return n if negative else -n;
    }

    # to_int と違い、全体が数でなければ実行時エラー。負の側で積み上げるので
    # INT_MIN も読める。int に収まらない値は、submit モードでも巻き戻さずに止める
    #[doc("b 進法（2 以上 36 以下）の文字列を整数にする。英字は大文字でも小文字でもよく、先頭の - と + を 1 つ受け付ける。空文字列、進数外の文字、int に収まらない値、範囲外の b は実行時エラー。")]
    def from_base(ro self, b: int) -> int {
        if b < 2 || b > 36 { __radix_error("エラー: from_base の進数は 2 以上 36 以下でなければなりません\n"); }
        nlen = self._chars.len;
        i = 0;
        negative = false;
        if nlen > 0 {
            c = self._chars[0];
            if c == 45 {
                negative = true;
                i = 1;
            } elif c == 43 {
                i = 1;
            }
        }
        if i == nlen { __radix_error("エラー: from_base の文字列に数字がありません\n"); }
        # n は 0 以下。最小値と進数の商より下がると、次の桁で必ず溢れる
        low = -9223372036854775807 - 1;
        edge = low / b + (1 if low % b != 0 else 0);
        n = 0;
        while i < nlen {
            c = self._chars[i];
            d = 36;
            if 48 <= c <= 57 {
                d = c - 48;
            } elif 97 <= c <= 122 {
                d = c - 87;
            } elif 65 <= c <= 90 {
                d = c - 55;
            }
            if d >= b { __radix_error("エラー: from_base の文字列に進数外の文字があります\n"); }
            if n < edge || n * b < low + d { __radix_error("エラー: from_base の値が int の範囲を超えています\n"); }
            n = n * b - d;
            i += 1;
        }
        if !negative && n == low { __radix_error("エラー: from_base の値が int の範囲を超えています\n"); }
        return n if negative else -n;
    }

    # old の重ならない出現を、左から全部 new に置き換えた新しい
    # 文字列。old が空文字列の場合は Python と同じく、各文字の間と
    # 両端に new を挟む
    #[doc("old の重ならない出現を左から全部 new に置き換えた新しい文字列を返す。")]
    def replace(ro self, old: str, new: str) -> str {
        n = self._chars.len;
        m = old._chars.len;
        new_len = new._chars.len;
        if m == 0 {
            out: [char] = [0; n + (n + 1) * new_len];
            k = 0;
            for i in n {
                for c in new._chars { out[k] = c; k += 1; }
                out[k] = self._chars[i];
                k += 1;
            }
            for c in new._chars { out[k] = c; k += 1; }
            return str(out);
        }
        # 1バイト同士なら長さは変わらず、出現回数の走査は不要。
        single_byte = m == 1 && new_len == 1;
        size = n;
        if !single_byte { size = n + self.count(old) * (new_len - m); }
        out: [char] = [0; size];
        if single_byte {
            from_byte = old._chars[0];
            to_byte = new._chars[0];
            for i in n {
                b = self._chars[i];
                if b == from_byte { b = to_byte; }
                out[i] = b;
            }
        } else {
            k = 0;
            i = 0;
            while i + m <= n {
                if self.__matches(i, old) {
                    for c in new._chars { out[k] = c; k += 1; }
                    i += m;
                } else {
                    out[k] = self._chars[i];
                    k += 1;
                    i += 1;
                }
            }
            while i < n {
                out[k] = self._chars[i];
                k += 1;
                i += 1;
            }
        }
        return str(out);
    }

    # sub の重ならない出現回数。空の sub は Python と同じく
    # 長さ + 1 を返す
    #[doc("sub の重ならない出現回数を返す。空の sub は長さ + 1。")]
    def count(ro self, sub: str) -> int {
        n = self._chars.len;
        m = sub._chars.len;
        if m == 0 { return n + 1; }
        c = 0;
        i = 0;
        if m == 1 {
            ch = sub._chars[0];
            for x in self._chars {
                if x == ch { c += 1; }
            }
            return c;
        }
        while i + m <= n {
            j = 0;
            while j < m && self._chars[i + j] == sub._chars[j] {
                j += 1;
            }
            if j == m {
                c += 1;
                i += m;
            } else {
                i += 1;
            }
        }
        return c;
    }

    # 前後の空白（スペース・タブ・改行・CR など、コード 32 と
    # 9〜13）を取り除いた新しい文字列
    #[property]
    #[doc("前後の空白を取り除いた新しい文字列を返す。")]
    def strip(ro self) -> str {
        nlen = self._chars.len;
        lo = 0;
        while lo < nlen {
            c = self._chars[lo];
            if c != 32 && !(9 <= c <= 13) { break; }
            lo += 1;
        }
        hi = nlen;
        while hi > lo {
            c = self._chars[hi - 1];
            if c != 32 && !(9 <= c <= 13) { break; }
            hi -= 1;
        }
        return self.__slice__(lo, hi);
    }

    # ASCII の小文字（a-z）だけを大文字に変えた新しい文字列。
    # それ以外の文字コードはそのまま
    #[property]
    #[doc("ASCII の小文字だけを大文字にした新しい文字列を返す。")]
    def upper(ro self) -> str {
        n = self._chars.len;
        out: [char] = [0; n];
        i = 0;
        while i < n {
            c = self._chars[i];
            if 97 <= c <= 122 { c -= 32; }
            out[i] = c;
            i += 1;
        }
        return str(out);
    }

    # ASCII の大文字（A-Z）だけを小文字に変えた新しい文字列。
    # それ以外の文字コードはそのまま
    #[property]
    #[doc("ASCII の大文字だけを小文字にした新しい文字列を返す。")]
    def lower(ro self) -> str {
        n = self._chars.len;
        out: [char] = [0; n];
        i = 0;
        while i < n {
            c = self._chars[i];
            if c >= 65 && c <= 90 { c += 32; }
            out[i] = c;
            i += 1;
        }
        return str(out);
    }
}

class StrIter {
    private s: str;
    private i: int;

    def __init__(self, s: str) {
        self.s = s;
        self.i = 0;
    }

    def __has_next__(self) -> bool {
        return self.i < self.s._chars.len;
    }

    def __next__(self) -> str {
        # `s[i]` と同じく共有キャッシュ経由で返す
        v = self.s[self.i];
        self.i = self.i + 1;
        return v;
    }

    # 書き戻し: 現在位置の文字を、渡された文字列の先頭の文字で置き換える。
    # 空文字列が渡された場合は何もしない
    def __set_current__(self, v: str) {
        if v.len > 0 {
            self.s[self.i - 1] = v;
        }
    }
}

#[lang("int")]
class int {
    def __add__(self, o: int) -> int { return self + o; }
    def __sub__(self, o: int) -> int { return self - o; }
    def __mul__(self, o: int) -> int { return self * o; }
    def __div__(self, o: int) -> int { return self / o; }
    def __mod__(self, o: int) -> int { return self % o; }
    def __eq__(self, o: int) -> bool { return self == o; }
    def __ne__(self, o: int) -> bool { return self != o; }
    def __lt__(self, o: int) -> bool { return self < o; }
    def __le__(self, o: int) -> bool { return self <= o; }

    def __char_add(self, o: str) -> str {
        return o.__char_add(self);
    }

    # mint99 / mint17 との混合演算。型検査が、int 左辺・
    # クラス右辺の二項演算で相手の型に合うオーバーロードがある場合に
    # こちらへ委ねる（check_binop_rest）。int 同士の演算は従来どおり
    # スカラ経路で、ここは通らない。単項マイナス `-m` は `0 - m` に
    # 脱糖されるため、__sub__ のオーバーロードでそのまま効く
    def __add__(self, o: mint99) -> mint99 { return mint99(self) + o; }
    def __sub__(self, o: mint99) -> mint99 { return mint99(self) - o; }
    def __mul__(self, o: mint99) -> mint99 { return mint99(self) * o; }
    def __div__(self, o: mint99) -> mint99 { return mint99(self) / o; }
    def __eq__(self, o: mint99) -> bool { return mint99(self) == o; }
    def __ne__(self, o: mint99) -> bool { return mint99(self) != o; }
    def __add__(self, o: mint17) -> mint17 { return mint17(self) + o; }
    def __sub__(self, o: mint17) -> mint17 { return mint17(self) - o; }
    def __mul__(self, o: mint17) -> mint17 { return mint17(self) * o; }
    def __div__(self, o: mint17) -> mint17 { return mint17(self) / o; }
    def __eq__(self, o: mint17) -> bool { return mint17(self) == o; }
    def __ne__(self, o: mint17) -> bool { return mint17(self) != o; }

    # frac との混合演算。mint と同じく、int 左辺は frac
    # 側のオーバーロードへ委ねる。比較も両方向で使える
    def __add__(self, o: frac) -> frac { return frac(self) + o; }
    def __sub__(self, o: frac) -> frac { return frac(self) - o; }
    def __mul__(self, o: frac) -> frac { return frac(self) * o; }
    def __div__(self, o: frac) -> frac { return frac(self) / o; }
    def __eq__(self, o: frac) -> bool { return frac(self) == o; }
    def __ne__(self, o: frac) -> bool { return frac(self) != o; }
    def __lt__(self, o: frac) -> bool { return frac(self) < o; }
    def __le__(self, o: frac) -> bool { return frac(self) <= o; }

    def __hash__(ro self) -> int { return self; }

    # ---- bit 演算の道具（bit 全探索向け） ----
    # 64 ビットの 2 の補数表現で考える。負の数でも、INT_MIN でも
    # オーバーフロー検査に引っかからないよう、巻き戻り演算（`-%` `*%`）を使う

    #[property]
    #[doc("立っている bit の数を返す（負の数は 64 ビットの 2 の補数で数える）。")]
    def popcount(ro self) -> int {
        x = self;
        x = x -% ((x >> 1) & 0x5555555555555555);
        x = (x & 0x3333333333333333) + ((x >> 2) & 0x3333333333333333);
        x = (x + (x >> 4)) & 0x0f0f0f0f0f0f0f0f;
        return ((x *% 0x0101010101010101) >> 56) & 0xff;
    }

    #[doc("下から i 番目（0 始まり）の bit が立っているかを返す。`(self >> i & 1) == 1` と同じ。")]
    def bit(ro self, i: int) -> bool {
        return (self >> i & 1) == 1;
    }

    #[property]
    #[doc("最下位の立っている bit の位置（0 始まり）を返す。0 のときは 64。")]
    def ctz(ro self) -> int {
        lowest = self & (0 -% self);
        return (lowest -% 1).popcount;
    }

    #[doc("下位 n 個の bit を、0 番目から順に並べた長さ n の bool 配列にして返す。")]
    def bools(ro self, n: int) -> [bool] {
        r = [false] * n;
        for i in n {
            r[i] = (self >> i & 1) == 1;
        }
        return r;
    }

    #[property]
    #[doc("立っている bit の位置を昇順に並べた配列を返す。`for i in mask.bits:` は配列を作らずに回る。")]
    def bits(ro self) -> [int] {
        r = [0] * self.popcount;
        m = self;
        k = 0;
        while m != 0 {
            r[k] = m.ctz;
            m &= m -% 1;
            k += 1;
        }
        return r;
    }

    #[property]
    #[doc("self の部分集合（サブマスク）を昇順に並べた配列を返す。0 と self 自身を含む。`for sub in mask.submasks:` は配列を作らずに回る。")]
    def submasks(ro self) -> [int] {
        r: [int] = [];
        s = 0;
        while true {
            r.append(s);
            if s == self {
                break;
            }
            s = (s -% self) & self;
        }
        return r;
    }

    def __iter__(self) -> RangeIter {
        return RangeIter(0, self, 1, 0);
    }

    # ---- 進数変換 ----

    #[doc("非負の整数を b 進法の桁の配列（上位の桁が先頭）にする。0 は [0]。b が 2 未満、または負の整数なら実行時エラー。")]
    def digits(ro self, b: int) -> [int] {
        return self.digits(b, 1);
    }

    # 桁数は掛け算だけで数える。p <= lim の間は p * b <= self なので溢れない
    #[doc("digits(b) の結果を、長さが len になるまで先頭を 0 で埋める。桁数が len より多いときは切り捨てずに全桁を返す。")]
    #[unchecked]
    def digits(ro self, b: int, len: int) -> [int] {
        if b < 2 { __radix_error("エラー: digits の進数は 2 以上でなければなりません\n"); }
        if self < 0 { __radix_error("エラー: digits は負の整数には使えません\n"); }
        lim = self / b;
        p = 1;
        n = 1;
        while p <= lim {
            p *= b;
            n += 1;
        }
        if n < len { n = len; }
        r: [int] = [0; n];
        v = self;
        i = n - 1;
        while v > 0 {
            r[i] = v % b;
            v /= b;
            i -= 1;
        }
        return r;
    }

    # 負の数は符号を反転せずに下の桁から取り出すので、INT_MIN も扱える
    #[doc("b 進法（2 以上 36 以下、10 以上の桁は小文字の a-z）の文字列にする。負の数は先頭に - が付く。範囲外の b は実行時エラー。")]
    def to_base(ro self, b: int) -> str {
        if b < 2 || b > 36 { __radix_error("エラー: to_base の進数は 2 以上 36 以下でなければなりません\n"); }
        if self == 0 { return "0"; }
        n = self;
        neg = 1 if n < 0 else 0;
        digits: [char] = [0; 64];
        i = 0;
        while n != 0 {
            d = n % b;
            q = n / b;
            if n < 0 && d != 0 {
                d = b - d;
                q += 1;
            }
            digits[i] = 48 + d if d < 10 else 87 + d;
            n = q;
            i += 1;
        }
        r: [char] = [0; i + neg];
        j = 0;
        if neg == 1 {
            r[0] = 45;
            j = 1;
        }
        while i > 0 {
            i -= 1;
            r[j] = digits[i];
            j += 1;
        }
        return str(r);
    }

    def __str__(ro self) -> str {
        if self == 0 {
            return "0";
        }
        n = self; # ここから下は str を利用者が定義した場合に使う。
        neg = 1 if n < 0 else 0;
        digits: [char] = [0; 20];
        i = 0;
        while n != 0 {
            d = n % 10;
            q = n / 10;
            if n < 0 && d != 0 {
                # `/` と `%` は Python 式（床除算）なので、負の間は
                # 切り捨て除算の桁と商に直してから使う
                d = 10 - d;
                q += 1;
            }
            digits[i] = 48 + d;
            n = q;
            i += 1;
        }
        r: [char] = [0; i + neg];
        j = 0;
        if neg == 1 {
            r[0] = 45;
            j = 1;
        }
        while i > 0 {
            i -= 1;
            r[j] = digits[i];
            j += 1;
        }
        return str(r);
    }
}

#[lang("bool")]
class bool {
    def __hash__(ro self) -> int {
        return 1 if self else 0;
    }

    def __str__(ro self) -> str {
        return "true" if self else "false";
    }
}

#[lang("array")]
class array<T> {
    def __add__(ro self, ro o: [T]) -> [T] {
        n = self.len;
        m = o.len;
        total = n + m;
        if total == 0 { return []; }
        r: [T] = [];
        i = 0;
        j = 0;
        if n > 0 {
            r = [self[0]; total];
            i = 1;
        } else {
            r = [o[0]; total];
            j = 1;
        }
        while i < n {
            r[i] = self[i];
            i += 1;
        }
        while j < m {
            r[n + j] = o[j];
            j += 1;
        }
        return r;
    }

    # 型検査で prelude の [char] と [int] 版だけをバイト列比較へ特殊化する。
    def __eq__(ro self, ro o: [T]) -> bool {
        if self.len != o.len { return false; }
        for i in self.len {
            if self[i] != o[i] { return false; }
        }
        return true;
    }

    def __ne__(ro self, ro o: [T]) -> bool {
        return !(self == o);
    }

    def __lt__(ro self, ro o: [T]) -> bool {
        n = min(self.len, o.len);
        for i in n {
            if self[i] < o[i] { return true; }
            if o[i] < self[i] { return false; }
        }
        return self.len < o.len;
    }

    def __le__(ro self, ro o: [T]) -> bool {
        return !(o < self);
    }

    def __gt__(ro self, ro o: [T]) -> bool {
        return o < self;
    }

    def __ge__(ro self, ro o: [T]) -> bool {
        return !(self < o);
    }

    #[doc("末尾の要素を取り除いて返す。空の配列では実行時エラー。")]
    def pop(self) -> T {
        if self.len == 0 { __empty_array_pop(); }
        v = self[self.len - 1];
        __spell_array_shrink(self);
        return v;
    }

    def __hash__(ro self) -> int {
        # 要素のハッシュを合成する。配列は書き換え可能なので、辞書のキーに
        # 使ったあとで中身を変えると、そのエントリは引けなくなる
        h = 5381;
        for i in self.len { h = h *% 1000000007 +% self[i].__hash__(); }
        return h;
    }

    def __mul__(ro self, n: int) -> [T] {
        m = self.len;
        if m == 0 || n <= 0 { return []; }
        # 要素数が int を超える繰り返しは、掛ける前に止める
        if n > 9223372036854775807 / m {
            eprint(f"エラー: 配列が大きすぎます（要素数 {m}×{n}）")
            exit(1)
        }
        r: [T] = [self[0]; m * n];
        if m == 1 { return r; }
        base = 0;
        for _ in n {
            for j in m { r[base + j] = self[j]; }
            base += m;
        }
        return r;
    }

    def __bool__(ro self) -> bool {
        return self.len > 0;
    }

    def __iter__(ro self) -> ArrayIter<T> {
        return ArrayIter(self);
    }

    #[property]
    #[doc("逆順にした新しい配列を返す。")]
    def rev(ro self) -> [T] {
        n = self.len;
        if n == 0 { return []; }
        r: [T] = [self[0]; n];
        for i in n {
            r[i] = self[n - 1 - i];
        }
        return r;
    }

    # 以下の __rev_inplace / __cumsum_inplace / __unique_sorted は、受け手が
    # その場で作られた配列のとき、コンパイラが rev / cumsum / unique の
    # 代わりに呼ぶ（LLVM バックエンド）
    #[unchecked]
    def __rev_inplace(self) {
        i = 0;
        j = self.len - 1;
        while i < j {
            self[i]<->self[j];
            i += 1;
            j -= 1;
        }
    }

    #[unchecked]
    def __cumsum_inplace(self) {
        for i in self.len - 1 {
            self[i + 1] = self[i] + self[i + 1];
        }
    }

    # 整列済みの self から、隣り合う重複を詰めて除く
    #[unchecked]
    def __unique_sorted(self) {
        n = self.len;
        if n < 2 { return; }
        w = 1;
        for i in 1..n {
            if self[i] != self[w - 1] {
                self[w] = self[i];
                w += 1;
            }
        }
        for _ in n - w { __spell_array_shrink(self); }
    }

    #[property]
    #[doc("2 次元グリッド（[[T]] または [str]）の転置を新しい配列で返す。行の長さがそろっていないと実行時エラー。空配列は空配列。")]
    def transpose(ro self) -> [T] {
        h = self.len;
        if h == 0 { return []; }
        w = self[0].len;
        for i in h {
            if self[i].len != w { __grid_ragged(); }
        }
        r: [T] = [self[0][0:1] * h for _ in w];
        for i in h {
            for j in w {
                r[j][i] = self[i][j];
            }
        }
        return r;
    }

    #[property]
    #[doc("2 次元グリッドを時計回りに 90 度回転した新しい配列を返す。")]
    def rotate_cw(ro self) -> [T] {
        return self.rev.transpose;
    }

    #[property]
    #[doc("2 次元グリッドを反時計回りに 90 度回転した新しい配列を返す。")]
    def rotate_ccw(ro self) -> [T] {
        return self.transpose.rev;
    }

    # 昇順に並べ替える（インプレース）。要素型に `__lt__` が必要。
    # 安定ソートではない（等しい要素の前後関係は保たれない）
    #[doc("配列を昇順に並べ替える。要素は比較できる必要がある。")]
    def sort(self) {
        self.__sort_range(0, self.len);
    }

    # 分割深さを制限し、超えた区間はヒープソートに切り替える。
    def __sort_range(self, lo: int, hi: int) {
        depth = 0;
        n = hi - lo;
        while n > 1 { n /= 2; depth += 2; }
        self.__sort_intro(lo, hi, depth);
    }

    #[unchecked]
    def __sort_intro(self, lo: int, hi: int, depth: int) {
        depth := depth;
        while hi - lo > 12 {
            if depth == 0 { self.__sort_heap(lo, hi); return; }
            depth -= 1;
            mid = (lo + hi) / 2;
            # lo, mid, hi - 1 の中央値が self[mid] に来るよう並べ替える
            self[lo]<=>self[mid];
            self[lo]<=>self[hi - 1];
            self[mid]<=>self[hi - 1];
            pivot = self[mid];
            # Hoare 分割。ピボットの値は区間内に実在する要素なので、
            # 両側の走査は区間の外に出ない
            i = lo;
            j = hi - 1;
            while true {
                while self[i] < pivot { i += 1; }
                while pivot < self[j] { j -= 1; }
                if i >= j { break; }
                self[i]<->self[j];
                i += 1;
                j -= 1;
            }
            # 分割点は j。[lo, j + 1) の各要素は [j + 1, hi) の各要素以下
            if j + 1 - lo < hi - j - 1 {
                self.__sort_intro(lo, j + 1, depth);
                lo = j + 1;
            } else {
                self.__sort_intro(j + 1, hi, depth);
                hi = j + 1;
            }
        }
        # 挿入ソート
        i = lo + 1;
        while i < hi {
            v = self[i];
            j = i - 1;
            while j >= lo && v < self[j] {
                self[j + 1] = self[j];
                j -= 1;
            }
            self[j + 1] = v;
            i += 1;
        }
    }

    # [lo, hi) を最大ヒープにして末尾から取り出す。
    #[unchecked]
    def __sort_heap(self, lo: int, hi: int) {
        n = hi - lo;
        start = n / 2;
        while start > 0 {
            start -= 1;
            self.__sort_sift(lo, start, n);
        }
        while n > 1 {
            n -= 1;
            self[lo]<->self[lo + n];
            self.__sort_sift(lo, 0, n);
        }
    }

    #[unchecked]
    def __sort_sift(self, lo: int, root: int, n: int) {
        while root < n / 2 {
            child = root * 2 + 1;
            if child + 1 < n && self[lo + child] < self[lo + child + 1] {
                child += 1;
            }
            if !(self[lo + root] < self[lo + child]) { break; }
            self[lo + root]<->self[lo + child];
            root = child;
        }
    }

    # ソート済みの新しい配列を返す（元の配列は変更しない）。要素型に
    # `__lt__` が必要。中身のコピーを作って sort するので、中核の処理は
    # sort と共有する
    #[property]
    #[doc("要素を昇順に並べた新しい配列を返す。")]
    def sorted(ro self) -> [T] {
        # 借用した self を通常の値束縛でコピーする。
        # 配列の複製と要素のコピーには型ごとの既存規則が適用される。
        # 空配列も同じ経路で独立した配列になる。

        # コピーをローカルで所有し、既存 sort で並べ替える。
        # return はその所有権を呼び出し側に渡す。
        r: [T] = self;
        r.sort();
        return r;
    }

    # 最初の出現順を保って重複を除いた新しい配列を返す。
    #[property]
    #[doc("最初の出現順で重複を除いた新しい配列を返す。")]
    def unique(ro self) -> [T] {
        seen: Dict<T, bool> = Dict();
        result: [T] = [];
        for i in self.len {
            v = self[i];
            if !seen.has(v) {
                seen[v] = true;
                result.append(v);
            }
        }
        return result;
    }

    # 各要素を、配列内の異なる値を昇順に並べたときの順位へ置き換える
    # （座標圧縮）。値の順に添字を一度だけ並べ、隣と値が変わるたびに順位を
    # 進める。[int] は基数ソートになるので O(n)。二分探索も Dict も使わない。
    # 要素型に `__lt__` と `__eq__` が必要
    #[property]
    #[unchecked]
    #[doc("各要素を、異なる値を昇順に並べたときの 0 始まりの順位に置き換えた新しい配列を返す（座標圧縮）。")]
    def compress(ro self) -> [int] {
        n = self.len;
        if n == 0 { return []; }
        order = __array_key_order(self);
        r: [int] = [0; n];
        rank = 0;
        prev = order[0];
        for k in 1..n {
            i = order[k];
            if self[prev] != self[i] { rank += 1; }
            r[i] = rank;
            prev = i;
        }
        return r;
    }

    # 元の配列を変更せず、先頭からの累積和を返す。
    #[property]
    #[doc("先頭から + で累積した新しい配列を返す。")]
    def cumsum(ro self) -> [T] {
        r: [T] = self;
        # カウンタ反復では空配列・1要素ともに本体を実行しない。
        # r.len を上限の式に残し、i と i + 1 の範囲を証明できるようにする。
        for i in r.len - 1 {
            r[i + 1] = r[i] + r[i + 1];
        }
        return r;
    }

    # 最初の要素を種に、左から f を適用した途中結果を返す。
    #[doc("先頭要素を種に f を左から適用した途中結果の新しい配列を返す。")]
    def scan(ro self, f: fn(T, T) -> T) -> [T] {
        r: [T] = self;
        for i in r.len - 1 {
            r[i + 1] = f(r[i], r[i + 1]);
        }
        return r;
    }

    # 全要素を先頭から `+` で畳み込んだ値。要素型に `__add__` が必要で、
    # 戻り値は要素型そのもの（[str] なら連結、座標型なら成分ごとの和）。
    # 積算は最初の要素から始めるため、この本体が空で呼ばれることは
    # int / inf 要素では無い（コンパイラ側で「空なら 0」
    # に包まれる）。str・クラス要素の空は従来どおり範囲外エラー
    #[property]
    #[doc("要素を先頭から + で足し合わせる。空の int・inf 配列は 0 を返す。")]
    def sum(ro self) -> T {
        r = self[0];
        i = 1;
        n = self.len;
        while i < n {
            r += self[i];
            i += 1;
        }
        return r;
    }

    # 最小の要素。要素型に `__lt__` が必要。空の配列では実行時エラー
    #[property]
    #[doc("最小の要素を返す。空の配列では実行時エラー。")]
    def min(ro self) -> T {
        if self.len == 0 { __empty_array_min(); }
        r = self[0];
        i = 1;
        n = self.len;
        while i < n {
            if self[i] < r { r = self[i]; }
            i += 1;
        }
        return r;
    }

    # 最大の要素。要素型に `__lt__` が必要。空の配列では実行時エラー
    #[property]
    #[doc("最大の要素を返す。空の配列では実行時エラー。")]
    def max(ro self) -> T {
        if self.len == 0 { __empty_array_max(); }
        r = self[0];
        i = 1;
        n = self.len;
        while i < n {
            if r < self[i] { r = self[i]; }
            i += 1;
        }
        return r;
    }

    # 桁の範囲は調べず、ホーナー法で評価する（[int] 向け）
    #[doc("上位の桁が先頭の [int] を b 進法の整数にする。空配列は 0。各要素の範囲は調べない。b が 2 未満なら実行時エラー。")]
    def from_digits(ro self, b: int) -> int {
        if b < 2 { __radix_error("エラー: from_digits の進数は 2 以上でなければなりません\n"); }
        r = 0;
        for d in self { r = r * b + d; }
        return r;
    }

    # v と等しい要素の個数。等しさは要素型の `==`（`__eq__` があれば
    # それ、無ければ同一性）で判定する
    #[doc("v と等しい要素の個数を返す。")]
    def count(ro self, v: T) -> int {
        c = 0;
        for i in self.len {
            if self[i] == v { c += 1; }
        }
        return c;
    }

    # v と等しい要素があるかどうか（演算子 `in` の実体）。
    # 等しさは count と同じく要素型の `==` で判定し、見つけたら
    # そこで打ち切る
    def __contains__(ro self, v: T) -> bool {
        for i in self.len {
            if self[i] == v { return true; }
        }
        return false;
    }

    # 部分配列（スライス `a[lo:hi]` の実体）。境界は型検査が
    # 正規化済み（0 <= lo <= hi <= 長さ）で渡してくる。要素を
    # コピーした新しい配列を返す（元の配列は変わらない）
    def __slice__(ro self, lo: int, hi: int) -> [T] {
        n = hi - lo;
        if n == 0 { return []; }
        r: [T] = [self[lo]; n];
        i = 1;
        while i < n {
            r[i] = self[lo + i];
            i += 1;
        }
        return r;
    }

    # 辞書順で次の順列へ、その場で書き換える。末尾の降順の区間の直前 i を探し、
    # i と「区間内で i を超える最後の要素」を交換してから区間を反転する。
    # 区間が全体なら反転だけで最初の順列に戻る。j の下限を i + 1 で止めるのは、
    # __lt__ の結果が呼び出しごとに変わっても範囲外を読まないため
    #[doc("辞書順で次の順列にその場で書き換えて true を返す。最後の順列（降順）なら昇順に戻して false を返す。重複する要素があっても、異なる順列を 1 回ずつ辿る。")]
    #[unchecked]
    def next_perm(self) -> bool {
        n = self.len;
        if n < 2 { return false; }
        i = n - 2;
        while i >= 0 && !(self[i] < self[i + 1]) { i -= 1; }
        if i >= 0 {
            j = n - 1;
            while j > i + 1 && !(self[i] < self[j]) { j -= 1; }
            self[i]<->self[j];
        }
        l = i + 1;
        r = n - 1;
        while l < r {
            self[l]<->self[r];
            l += 1;
            r -= 1;
        }
        return i >= 0;
    }

    # next_perm の大小を逆にしたもの
    #[doc("辞書順で前の順列にその場で書き換えて true を返す。最初の順列（昇順）なら降順に戻して false を返す。重複する要素があっても、異なる順列を 1 回ずつ辿る。")]
    #[unchecked]
    def prev_perm(self) -> bool {
        n = self.len;
        if n < 2 { return false; }
        i = n - 2;
        while i >= 0 && !(self[i + 1] < self[i]) { i -= 1; }
        if i >= 0 {
            j = n - 1;
            while j > i + 1 && !(self[j] < self[i]) { j -= 1; }
            self[i]<->self[j];
        }
        l = i + 1;
        r = n - 1;
        while l < r {
            self[l]<->self[r];
            l += 1;
            r -= 1;
        }
        return i >= 0;
    }

    #[property]
    #[doc("要素を昇順に並べた状態から、異なる順列を辞書順にすべて辿る反復対象を返す。元の配列は変えない。空配列は空の順列を 1 回だけ返す。")]
    def perms(ro self) -> Permutations<T> {
        return Permutations(self.sorted, true);
    }

    # 比較関数 cmp で安定ソートした新しい配列を返す（元の配列は変更しない）。
    # cmp(a, b) は a が b より厳密に前なら真（C++ の厳密弱順序）。
    # 小区間（幅16以下）は挿入ソート、以降はボトムアップのマージソートで
    # 最悪 O(n log n) かつ安定（同点時は元の位置が先の要素を優先）
    #[doc("比較関数 cmp（左が厳密に前なら真）で安定ソートした新しい配列を返す。")]
    def sorted_with(ro self, cmp: fn(T, T) -> bool) -> [T] {
        n = self.len;
        if n == 0 { return []; }
        idx: [int] = [0; n];
        for i in n { idx[i] = i; }
        if n > 1 {
            run = 16;
            lo = 0;
            while lo < n {
                hi = lo + run;
                if hi > n { hi = n; }
                i = lo + 1;
                while i < hi {
                    id = idx[i];
                    j = i - 1;
                    while j >= lo && cmp(self[id], self[idx[j]]) {
                        idx[j + 1] = idx[j];
                        j -= 1;
                    }
                    idx[j + 1] = id;
                    i += 1;
                }
                lo = hi;
            }
            if n > run {
                tmp: [int] = [0; n];
                in_idx = true;
                width = run;
                while width < n {
                    if in_idx {
                        __merge_pass_with(idx, tmp, self, cmp, width);
                    } else {
                        __merge_pass_with(tmp, idx, self, cmp, width);
                    }
                    in_idx = !in_idx;
                    width *= 2;
                }
                if !in_idx {
                    for i in n { idx[i] = tmp[i]; }
                }
            }
        }
        out: [T] = [self[idx[0]]; n];
        i = 1;
        while i < n {
            out[i] = self[idx[i]];
            i += 1;
        }
        return out;
    }

    # 比較関数 cmp でインプレース安定ソートする。
    # cmp(a, b) は a が b より厳密に前なら真（C++ 式）
    #[doc("比較関数 cmp（左が厳密に前なら真）でインプレースに安定ソートする。")]
    def sort_with(self, cmp: fn(T, T) -> bool) {
        n = self.len;
        if n <= 1 { return; }
        out = self.sorted_with(cmp);
        for i in min(n, out.len) { self[i] = out[i]; }
    }

    # 真とみなせる要素が1つ以上あるか（短絡評価）。空配列は false
    #[property]
    #[doc("真とみなせる要素が1つ以上あるかを返す（短絡評価）。空配列は false。")]
    def any(ro self) -> bool {
        for i in self.len {
            if self[i] { return true; }
        }
        return false;
    }

    # pred を満たす要素が1つ以上あるか（短絡評価）。空配列は false
    #[doc("pred を満たす要素が1つ以上あるかを返す（短絡評価）。空配列は false。")]
    def any(ro self, pred: fn(T) -> bool) -> bool {
        for i in self.len {
            if pred(self[i]) { return true; }
        }
        return false;
    }

    # 添え字（0始まり）と要素を渡す any
    #[doc("pred(添え字, 要素) が真になる要素が1つ以上あるかを返す（短絡評価）。空配列は false。")]
    def any(ro self, pred: fn(int, T) -> bool) -> bool {
        for i in self.len {
            if pred(i, self[i]) { return true; }
        }
        return false;
    }

    # 全要素が真とみなせるか（短絡評価）。空配列は true
    #[property]
    #[doc("全要素が真とみなせるかを返す（短絡評価）。空配列は true。")]
    def all(ro self) -> bool {
        for i in self.len {
            if !self[i] { return false; }
        }
        return true;
    }

    # 全要素が pred を満たすか（短絡評価）。空配列は true
    #[doc("全要素が pred を満たすかを返す（短絡評価）。空配列は true。")]
    def all(ro self, pred: fn(T) -> bool) -> bool {
        for i in self.len {
            if !pred(self[i]) { return false; }
        }
        return true;
    }

    # 添え字（0始まり）と要素を渡す all
    #[doc("全要素で pred(添え字, 要素) が真かを返す（短絡評価）。空配列は true。")]
    def all(ro self, pred: fn(int, T) -> bool) -> bool {
        for i in self.len {
            if !pred(i, self[i]) { return false; }
        }
        return true;
    }

    # pred を満たす要素の個数
    #[doc("pred を満たす要素の個数を返す。")]
    def count_if(ro self, pred: fn(T) -> bool) -> int {
        c = 0;
        for i in self.len {
            if pred(self[i]) { c += 1; }
        }
        return c;
    }

    # 添え字（0始まり）と要素を渡す count_if
    #[doc("pred(添え字, 要素) が真になる要素の個数を返す。")]
    def count_if(ro self, pred: fn(int, T) -> bool) -> int {
        c = 0;
        for i in self.len {
            if pred(i, self[i]) { c += 1; }
        }
        return c;
    }

    # pred を満たす最初の要素の添字（0始まり、短絡評価）。
    # 見つからなければ -1（str.find の規約に揃える）
    #[doc("pred を満たす最初の要素の0始まりの添え字を返す。無ければ -1。")]
    def find_if(ro self, pred: fn(T) -> bool) -> int {
        for i in self.len {
            if pred(self[i]) { return i; }
        }
        return -1;
    }

    # pred を満たす要素だけを元の順で集めた新しい配列を返す
    #[doc("pred を満たす要素だけを元の順で集めた新しい配列を返す。")]
    def filter(ro self, pred: fn(T) -> bool) -> [T] {
        r: [T] = [];
        for i in self.len {
            if pred(self[i]) { r.append(self[i]); }
        }
        return r;
    }

    # 添え字（0始まり）と要素を渡す filter
    #[doc("pred(添え字, 要素) が真の要素だけを元の順で集めた新しい配列を返す。")]
    def filter(ro self, pred: fn(int, T) -> bool) -> [T] {
        r: [T] = [];
        for i in self.len {
            if pred(i, self[i]) { r.append(self[i]); }
        }
        return r;
    }

    # 要素の文字列を [str] に集めてから " " で join する。
    # join は合計長を先に数えて1回だけ確保する
    def __str__(ro self) -> str {
        n = self.len;
        if n == 0 { return ""; }
        parts: [str] = [""; n];
        for i in n {
            parts[i] = self[i].__str__();
        }
        return " ".join(parts);
    }
}

def __merge_pass_with(ro src: [int], rw dst: [int], ro a, cmp, width: int) {
    n = src.len;
    lo = 0;
    while lo < n {
        mid = lo + width;
        if mid > n { mid = n; }
        hi = mid + width;
        if hi > n { hi = n; }
        l = lo;
        r = mid;
        k = lo;
        while l < mid && r < hi {
            ir = src[r];
            il = src[l];
            if cmp(a[ir], a[il]) {
                dst[k] = ir;
                r += 1;
            } else {
                dst[k] = il;
                l += 1;
            }
            k += 1;
        }
        while l < mid {
            dst[k] = src[l];
            l += 1;
            k += 1;
        }
        while r < hi {
            dst[k] = src[r];
            r += 1;
            k += 1;
        }
        lo = hi;
    }
}

def __merge_pass_by(ro src: [int], rw dst: [int], ro keys, width: int) {
    n = src.len;
    lo = 0;
    while lo < n {
        mid = lo + width;
        if mid > n { mid = n; }
        hi = mid + width;
        if hi > n { hi = n; }
        l = lo;
        r = mid;
        k = lo;
        while l < mid && r < hi {
            ir = src[r];
            il = src[l];
            if keys[ir] < keys[il] {
                dst[k] = ir;
                r += 1;
            } else {
                dst[k] = il;
                l += 1;
            }
            k += 1;
        }
        while l < mid {
            dst[k] = src[l];
            l += 1;
            k += 1;
        }
        while r < hi {
            dst[k] = src[r];
            r += 1;
            k += 1;
        }
        lo = hi;
    }
}

# キーを評価し終えてから、安定な順列を作る。LLVM の int キーでは
# この関数の本体をランタイムの基数ソートに差し替える。
def __array_key_order(ro keys) -> [int] {
    n = keys.len;
    idx: [int] = [0; n];
    for i in n { idx[i] = i; }
    if n > 1 {
        run = 16;
        lo = 0;
        while lo < n {
            hi = lo + run;
            if hi > n { hi = n; }
            i = lo + 1;
            while i < hi {
                id = idx[i];
                j = i - 1;
                while j >= lo && keys[id] < keys[idx[j]] {
                    idx[j + 1] = idx[j];
                    j -= 1;
                }
                idx[j + 1] = id;
                i += 1;
            }
            lo = hi;
        }
        if n > run {
            tmp: [int] = [0; n];
            in_idx = true;
            width = run;
            while width < n {
                if in_idx {
                    __merge_pass_by(idx, tmp, keys, width);
                } else {
                    __merge_pass_by(tmp, idx, keys, width);
                }
                in_idx = !in_idx;
                width *= 2;
            }
            if !in_idx {
                for i in n { idx[i] = tmp[i]; }
            }
        }
    }
    return idx;
}

# 追加の型変数を持つ配列メソッドの内部テンプレート。
# typecheck が配列に対する sort_by / sorted_by / min_by / max_by / map
# をここへ実体化する。self の型は [T] として扱われる
class __array_ext<T, U> {
    # `Heap<T>(key)` が使う比較関数を作る
    def __heap_order(ro self, key: fn(T) -> U) -> fn(T, T) -> bool {
        return (a: T, b: T) -> bool => key(a) < key(b);
    }

    # キー関数 key の昇順で安定ソートした新しい配列を返す。
    # key は各要素について先頭から1回だけ評価し、キー型 U の `<` で比較する
    #[doc("キー関数 key の昇順で安定ソートした新しい配列を返す。key は各要素について1回だけ評価される。")]
    def sorted_by(ro self, key: fn(T) -> U) -> [T] {
        n = self.len;
        if n == 0 { return []; }
        keys: [U] = [key(self[0]); n];
        i = 1;
        while i < n {
            keys[i] = key(self[i]);
            i += 1;
        }
        idx = __array_key_order(keys);
        out: [T] = [self[idx[0]]; n];
        i = 1;
        while i < n {
            out[i] = self[idx[i]];
            i += 1;
        }
        return out;
    }

    # キー関数 key の昇順でインプレース安定ソートする。
    # key は各要素について先頭から1回だけ評価する
    #[doc("キー関数 key の昇順でインプレースに安定ソートする。key は各要素について1回だけ評価される。")]
    def sort_by(self, key: fn(T) -> U) {
        n = self.len;
        if n == 0 { return; }
        out = self.sorted_by(key);
        if n <= 1 { return; }
        for i in min(n, out.len) { self[i] = out[i]; }
    }

    # `a.sum(f)`: 各要素に f を適用した値の総和。中間配列を作らず1ループで
    # 積算する。空配列の扱いは引数なしの sum と同じで、f の戻り型が int / inf
    # なら 0、それ以外（float・str・mint・クラス要素など）は範囲外エラー。
    # int / inf の場合はコンパイラが下の __sum_int / __sum_inf を選ぶ
    # （この本体に int の 0 を書くと、他の U で型が通らない）
    #[doc("各要素に f を適用した値を先頭から + で足し合わせる。中間配列は作らない。f の戻り型が int・inf なら空の配列は 0 を返し、int の和は sum() と同じく巻き戻る。")]
    def sum(ro self, f: fn(T) -> U) -> U {
        r = f(self[0]);
        i = 1;
        n = self.len;
        while i < n {
            r += f(self[i]);
            i += 1;
        }
        return r;
    }

    # [int].sum と同じく巻き戻り加算にする
    def __sum_int(ro self, f: fn(T) -> U) -> U {
        r = 0;
        for i in self.len { r = r +% f(self[i]); }
        return r;
    }

    def __sum_inf(ro self, f: fn(T) -> U) -> U {
        r: inf = 0;
        for i in self.len { r += f(self[i]); }
        return r;
    }

    # `a.sum(f)` の、f へ添え字（0始まり）と要素を渡す形。扱いは 1 引数版と同じ
    #[doc("各要素に f(添え字, 要素) を適用した値を先頭から + で足し合わせる。中間配列は作らない。f の戻り型が int・inf なら空の配列は 0 を返し、int の和は sum() と同じく巻き戻る。")]
    def sum(ro self, f: fn(int, T) -> U) -> U {
        r = f(0, self[0]);
        i = 1;
        n = self.len;
        while i < n {
            r += f(i, self[i]);
            i += 1;
        }
        return r;
    }

    def __sum_int(ro self, f: fn(int, T) -> U) -> U {
        r = 0;
        for i in self.len { r = r +% f(i, self[i]); }
        return r;
    }

    def __sum_inf(ro self, f: fn(int, T) -> U) -> U {
        r: inf = 0;
        for i in self.len { r += f(i, self[i]); }
        return r;
    }

    # キー関数 key の値が最小の要素を返す。
    # 同点時は先に現れた要素。空配列では実行時エラー（min() と同じ）
    #[doc("キー関数 key の値が最小の要素を返す。同点時は先に現れた要素。空の配列では実行時エラー。")]
    def min_by(ro self, key: fn(T) -> U) -> T {
        if self.len == 0 { __empty_array_min(); }
        best_i = 0;
        best_k = key(self[0]);
        i = 1;
        n = self.len;
        while i < n {
            k = key(self[i]);
            if k < best_k {
                best_i = i;
                best_k = k;
            }
            i += 1;
        }
        return self[best_i];
    }

    # キー関数 key の値が最大の要素を返す。
    # 同点時は先に現れた要素。空配列では実行時エラー（max() と同じ）
    #[doc("キー関数 key の値が最大の要素を返す。同点時は先に現れた要素。空の配列では実行時エラー。")]
    def max_by(ro self, key: fn(T) -> U) -> T {
        if self.len == 0 { __empty_array_max(); }
        best_i = 0;
        best_k = key(self[0]);
        i = 1;
        n = self.len;
        while i < n {
            k = key(self[i]);
            if best_k < k {
                best_i = i;
                best_k = k;
            }
            i += 1;
        }
        return self[best_i];
    }

    # 各要素へ f を適用した結果を元の順で集めた新しい配列を返す
    #[doc("各要素へ f を適用した結果を元の順で集めた新しい配列を返す。")]
    def map(ro self, f: fn(T) -> U) -> [U] {
        n = self.len;
        if n == 0 { return []; }
        r: [U] = [f(self[0]); n];
        i = 1;
        while i < n {
            r[i] = f(self[i]);
            i += 1;
        }
        return r;
    }

    # 添え字（0始まり）と要素を渡す map
    #[doc("各要素へ f(添え字, 要素) を適用した結果を元の順で集めた新しい配列を返す。")]
    def map(ro self, f: fn(int, T) -> U) -> [U] {
        n = self.len;
        if n == 0 { return []; }
        r: [U] = [f(0, self[0]); n];
        i = 1;
        while i < n {
            r[i] = f(i, self[i]);
            i += 1;
        }
        return r;
    }
}

class RangeIter {
    private cur: int;
    private end: int;
    private step: int;
    private fin: bool;

    def __init__(self, lo: int, hi: int, step: int, incl: int) {
        self.step = step;
        self.fin = false;
        if step == 0 {
            self.cur = 0;
            self.end = 0;
            self.fin = true;
        } elif incl == 1 {
            if lo > hi {
                self.cur = 0;
                self.end = 0;
                self.fin = true;
            } elif step > 0 {
                self.cur = lo;
                self.end = hi;
            } else {
                self.cur = hi;
                self.end = lo;
            }
        } else {
            if lo >= hi {
                self.cur = 0;
                self.end = 0;
                self.fin = true;
            } elif step > 0 {
                self.cur = lo;
                self.end = hi - 1;
            } else {
                self.cur = hi - 1;
                self.end = lo;
            }
        }
    }

    def __has_next__(self) -> bool {
        return !self.fin;
    }

    def __next__(self) -> int {
        v = self.cur;
        if self.step > 0 {
            if v >= 0 || self.end < 0 || self.end <= 9223372036854775807 + v {
                if self.end - v < self.step { self.fin = true; }
                else { self.cur = v + self.step; }
            } else {
                self.cur = v + self.step;
            }
        } else {
            k = -self.step;
            if self.end >= 0 || v < 0 || v <= 9223372036854775807 + self.end {
                if v - self.end < k { self.fin = true; }
                else { self.cur = v - k; }
            } else {
                self.cur = v - k;
            }
        }
        return v;
    }
}

#[lang("range")]
class Range {
    lo: int;
    hi: int;
    incl: int;
    private _step: int;

    def __init__(self, lo: int, hi: int, incl: int) {
        self.lo = lo;
        self.hi = hi;
        self.incl = incl;
        self._step = 1;
    }

    def __init__(self, lo: int, hi: int, incl: int, step: int) {
        self.lo = lo;
        self.hi = hi;
        self.incl = incl;
        self._step = step;
    }

    def __iter__(ro self) -> RangeIter {
        return RangeIter(self.lo, self.hi, self._step, self.incl);
    }

    #[property]
    #[doc("向きを反転した範囲を返す。")]
    def rev(ro self) -> Range {
        return Range(self.lo, self.hi, self.incl, -self._step);
    }

    #[doc("正の整数 k おきにたどる範囲を返す。k が 0 以下ならエラー（定数はコンパイル時、動的な値は実行時）。")]
    def step(ro self, k: int) -> Range {
        if k <= 0 { __range_step_error(); }
        s = k;
        if self._step < 0 { s = -k; }
        return Range(self.lo, self.hi, self.incl, s);
    }

    # for で回る順に要素を並べる。要素数を先に求めて 1 回で確保する。
    # 添え字は 0 から要素数 - 1 までなので、範囲内
    #[property]
    #[unchecked]
    #[doc("範囲の整数を for で回る順に並べた配列を返す。空の範囲は空配列。.rev と .step(k) にも従う。")]
    def to_array(ro self) -> [int] {
        step = self._step;
        if step == 0 { return []; }
        lo = self.lo;
        hi = self.hi;
        if self.incl == 1 {
            if lo > hi { return []; }
        } else {
            if lo >= hi { return []; }
            hi -= 1;
        }
        k = step if step > 0 else -step;
        span = hi -% lo;
        # 両端の差が int に収まらない範囲は、端の扱いを反復子に任せる
        if span < 0 {
            rest: [int] = [];
            for v in self { rest.append(v); }
            return rest;
        }
        n = span / k + 1;
        a: [int] = [0; n];
        v = lo if step > 0 else hi;
        for i in n {
            a[i] = v;
            v = v +% step;
        }
        return a;
    }
}

class ArrayIter<T> {
    # arr は内部用だが、反復子の書き戻し先を確かめる回帰テストが
    # 直接読むため public のままにする
    public arr: [T];
    private i: int;

    def __init__(self, ro arr: [T]) {
        self.arr = arr;
        self.i = 0;
    }

    def __has_next__(self) -> bool {
        return self.i < self.arr.len;
    }

    def __next__(self) -> T {
        v = self.arr[self.i];
        self.i = self.i + 1;
        return v;
    }

    # 書き戻し: 直前に __next__ で返した要素を置き換える
    def __set_current__(self, v: T) {
        self.arr[self.i - 1] = v;
    }
}
# 順列の全列挙（`perms(n)` / `a.perms`）の反復対象。開始の並びを持つ値で、
# for のたびに反復子を作るので、何度でも最初から辿れる
value class Permutations<T> {
    private first: [T];
    private nonempty: bool;

    def __init__(self, ro first: [T], nonempty: bool) {
        self.first = first;
        self.nonempty = nonempty;
    }

    def __iter__(ro self) -> PermutationIter<T> {
        return PermutationIter(self.first, self.nonempty);
    }
}

# 作業用の配列を 1 本だけ持ち、next_perm で進める。渡す順列はその複製なので、
# ループの中で書き換えたり保存したりしても次の周回に影響しない
class PermutationIter<T> {
    private cur: [T];
    private more: bool;

    def __init__(self, ro first: [T], more: bool) {
        self.cur = first;
        self.more = more;
    }

    def __has_next__(self) -> bool {
        return self.more;
    }

    def __next__(self) -> [T] {
        v: [T] = self.cur;
        self.more = self.cur.next_perm();
        return v;
    }
}

#[doc("0 を返す初期値ファクトリ。")]
def zero_int() -> int { return 0; }
#[doc("inf 型の 0 を返す初期値ファクトリ。")]
def zero_inf() -> inf { return 0; }
#[doc("0.0 を返す初期値ファクトリ。")]
def zero_float() -> float { return 0.0; }
enum Option<T>: Some(T) | None;
#[doc("false を返す初期値ファクトリ。")]
def zero_bool() -> bool { return false; }
#[doc("空文字列を返す初期値ファクトリ。")]
def zero_str() -> str { return ""; }

# 配列型のゼロ値（新しい空配列）。要素型は呼び出し側の文脈で決まるため、
# 戻り値の注釈は付けず、空リテラルから推論される「要素型不明」のままにする
#[doc("新しい空配列を返す補助関数。")]
def zero_array() { return []; }

# 絶対値（int 用）。最も小さい int（-9223372036854775808）の絶対値は
# int の範囲に収まらないため未定義（そのままオーバーフローする）
#[doc("x の絶対値を返す。")]
def abs(x: int) -> int {
    if x < 0 { return -x; }
    return x;
}

# 絶対値（inf 用）。abs(-INF) は INF になる（符号反転は
# 飽和演算なので、そのまま書ける）
#[doc("x の絶対値を返す。")]
def abs(x: inf) -> inf {
    if x < 0 { return -x; }
    return x;
}

# 空の配列の min / max / pop（min_by / max_by・内包表記の min / max を含む）の
# 実行時エラー。他の実行時エラーと同じく、stderr に出して終了する
def __empty_array_min() -> int {
    eprint("エラー: 空の配列の min は取れません");
    exit(1);
    return 0;
}

def __empty_array_max() -> int {
    eprint("エラー: 空の配列の max は取れません");
    exit(1);
    return 0;
}

def __grid_ragged() -> int {
    __spell_stderr_chars("エラー: 行の長さがそろっていません\n"._chars);
    exit(1);
    return 0;
}

def __empty_array_pop() -> int {
    # eprint を経由しない（pop を使うだけのプログラムに eprint 一式を
    # 取り込まないため）。出力は eprint と同じく改行つき
    __spell_stderr_chars("エラー: 空の配列の pop はできません\n"._chars);
    exit(1);
    return 0;
}

# Range.step の幅が 0 以下のときの実行時エラー。他の実行時エラーと同じく、
# stderr に出して終了する（__empty_array_pop と同じく eprint を経由しない）
def __range_step_error() -> int {
    __spell_stderr_chars("エラー: Range.step の幅は正の整数でなければなりません\n"._chars);
    exit(1);
    return 0;
}

# 進数変換の実行時エラー。他の実行時エラーと同じく、stderr に出して終了する
def __radix_error(msg: str) -> int {
    __spell_stderr_chars(msg._chars);
    exit(1);
    return 0;
}

# inf 型の値の文字列化。コンパイラが表示の変換地点
# （print / f-string / `__str__`）から呼ぶ。有限値は内部表現
# の数値として int に直してから、int の __str__ に任せる
def __inf_str(x: inf) -> str {
    if x == INF { return "inf"; }
    if x == -INF { return "-inf"; }
    return int(x).__str__();
}

# 文字コード n から、長さ1の文字列を作る（`s[i]` で取り出す
# 文字の逆向き）。定数が 0〜255 の範囲外ならコンパイルエラー。
#実行時の値は下位1バイトになる（chr(300) は
# 文字コード 44 と同じ文字）。添え字の回り込みは
# 無いため、キャッシュへの添え字は剰余で明示的に丸める
#[doc("文字コード n から長さ1の文字列を作る。実行時の値は下位1バイトになる。")]
def chr(n: int) -> str {
    __ensure_char_strs();
    return __char_strs[n % 256];
}

def __count_range(n: int) -> Range {
    if n < 0 { return Range(0, 0, 0); }
    return Range(0, n, 0);
}

# 連番の配列。長さを先に決めて 1 回で確保する。添え字は範囲内
#[unchecked]
#[doc("0 から n - 1 までの整数を昇順に並べた配列を返す。n が 0 以下なら空配列。")]
def iota(n: int) -> [int] {
    if n <= 0 { return []; }
    a: [int] = [0; n];
    for i in n { a[i] = i; }
    return a;
}

#[unchecked]
#[doc("l から r - 1 までの整数を昇順に並べた配列を返す。l が r 以上なら空配列。")]
def iota(l: int, r: int) -> [int] {
    if l >= r { return []; }
    n = r - l;
    a: [int] = [0; n];
    for i in n { a[i] = l + i; }
    return a;
}

#[doc("0 から n - 1 までの順列を辞書順にすべて辿る反復対象を返す。n が 0 なら空の順列を 1 回返し、n が負なら何も返さない。")]
def perms(n: int) -> Permutations<int> {
    return Permutations(iota(n), n >= 0);
}

