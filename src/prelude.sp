# 1文字 str の共有キャッシュ: 文字コードごとの長さ1の str を一度だけ
# 作って使い回し、`s[i]` と chr のたびに新しい str を確保しない。
# `s[i] = v` と書き戻し反復は書き込み前に `__copy_str` で複製へ
# 付け替えるため共有先は書き換わらない（`__setitem__` 直接呼び出し等は別）。
# 遅延初期化で、最初の利用時に256枠をまとめて構築する
__char_strs: [str] = [];
__char_strs_ready = false;

def __ensure_char_strs() {
    if !__char_strs_ready {
        __char_strs_ready = true;
        i = 0;
        while i < 256 {
            b: [char] = [i];
            __char_strs.append(str(b));
            i += 1;
        }
    }
}

# 共有インスタンス（文字列リテラル・`s[i]` の共有1文字 str）を
# 書き戻しから守るための複製。中身は新しい [char]
# へコピーされるので、返り値への書き換えは共有先へ届かない。
# 型検査が、書き戻しのある反復の対象が共有インスタンスそのもの
# のときにだけ差し込む
def __copy_str(s: str) -> str {
    return str(s._chars);
}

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

    def len(self) -> int {
        return self._chars.len;
    }

    def __getitem__(self, i: int) -> str {
        # 共有キャッシュから返す。self._chars[i]
        # は文字コード（0〜255）なので、キャッシュへの添え字は
        # つねに範囲内。i 自体の範囲確認は _chars への添え字が
        # 担う（範囲外は実行時エラー）
        __ensure_char_strs();
        return __char_strs[self._chars[i]];
    }

    # 添字代入: i 番目の文字を v の先頭文字で置き換える。v が空なら
    # 実行時エラー（StrIter.__set_current__ は空なら何もしない）。
    # i の範囲外はエラー、負の添字は配列と同じ回り込み。通常構文では
    # 書き込み前に `__copy_str` で複製へ付け替えるため共有先へ届かない
    def __setitem__(self, i: int, v: str) {
        self._chars[i] = v._chars[0];
    }

    def __add__(self, o: str) -> str {
        # 自分の文字配列の複製へ、相手の文字を append で足す。
        #配列の __add__ 経由だと要素ごとのコピー
        # ループが支配的になるため、複製と成長はランタイム側の
        # 一括コピーに寄せる。結果の値は従来と変わらない
        r: [char] = self._chars;
        i = 0;
        while i < o._chars.len {
            r.append(o._chars[i]);
            i += 1;
        }
        return str(r);
    }

    # 文字演算。長さは値を使う時点で検査する。
    def __char_code(self) -> int {
        if self._chars.len != 1 {
            eprint("エラー: 文字演算には長さ1の文字列が必要です");
            exit(1);
        }
        return self._chars[0];
    }

    def __char_add(self, n: int) -> str {
        return chr((self.__char_code() + (n & 255)) & 255);
    }

    def __char_sub(self, n: int) -> str {
        return chr((self.__char_code() - (n & 255)) & 255);
    }

    def __char_diff(self, o: str) -> int {
        return self.__char_code() - o.__char_code();
    }

    # 繰り返し。配列の `__mul__` に委ねる。回数が 0 以下
    # なら空文字列（Python と同じ）
    def __mul__(self, n: int) -> str {
        if n <= 0 { return ""; }
        return str(self._chars * n);
    }

    def __eq__(self, o: str) -> bool {
        return self._chars == o._chars;
    }

    def __ne__(self, o: str) -> bool {
        return !(self == o);
    }

    # 辞書順（文字コードの列としての大小）。共通部分が等しければ
    # 短い方が小さい。アセンブリ版は文字配列を一括比較する
    def __lt__(self, o: str) -> bool {
        for a, b in zip(self._chars, o._chars) {
            if a != b { return a < b; }
        }
        return self._chars.len < o._chars.len;
    }

    def __le__(self, o: str) -> bool {
        return !(o < self);
    }

    def __hash__(self) -> int {
        h = 5381;
        for c in self._chars { h = h * 33 + c; }
        return h;
    }

    def __str__(self) -> str {
        return self;
    }

    def __bool__(self) -> bool {
        return self.len > 0;
    }

    def __iter__(self) -> StrIter {
        return StrIter(self);
    }

    def rev(self) -> str {
        return str(self._chars.rev);
    }

    # 部分文字列（スライス `s[lo:hi]` の実体）。境界は型検査が
    # 正規化済み（0 <= lo <= hi <= 長さ）で渡してくる
    def __slice__(self, lo: int, hi: int) -> str {
        return str(self._chars.__slice__(lo, hi));
    }

    # t で始まるかどうか
    def starts_with(self, t: str) -> bool {
        if t.len > self.len { return false; }
        for a, b in zip(self._chars, t._chars) {
            if a != b { return false; }
        }
        return true;
    }

    # t で終わるかどうか
    def ends_with(self, t: str) -> bool {
        if t.len > self.len { return false; }
        base = self.len - t.len;
        for i in t.len {
            if self._chars[base + i] != t._chars[i] { return false; }
        }
        return true;
    }

    # t が最初に現れる位置。無ければ -1。空の t は 0（Python と同じ）
    # アセンブリでは長さ付きのバイト列検索に置き換える。
    def find(self, t: str) -> int {
        n = self.len;
        m = t.len;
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
    def contains(self, t: str) -> bool {
        return self.find(t) >= 0;
    }

    # t を部分文字列として含むかどうか（演算子 `in` の実体）。
    # 空の t は find が 0 を返すため、Python と同じく
    # 常に含む扱いになる
    def __contains__(self, t: str) -> bool {
        return self.find(t) >= 0;
    }

    # sep で分割した部分文字列の配列。区切りが連続・端にある場合は
    # 空文字列が含まれる（Python の str.split(sep) と同じ）。
    # sep が空文字列の場合は分割せず、自分だけからなる配列を返す
    def split(self, sep: str) -> [str] {
        m = sep.len;
        if m == 0 { return [self]; }
        n = self.len;
        cnt = 1;
        i = 0;
        # 1バイト区切りは、照合用のスライスを作らずに比較する。
        sep_byte = 0;
        if m == 1 {
            sep_byte = sep._chars[0];
            for c in self._chars {
                if c == sep_byte { cnt += 1; }
            }
        } else {
            while i + m <= n {
                if self.__slice__(i, i + m) == sep {
                    cnt += 1;
                    i += m;
                } else {
                    i += 1;
                }
            }
        }
        r = [self; cnt];
        k = 0;
        start = 0;
        i = 0;
        if m == 1 {
            for j in n {
                if self._chars[j] == sep_byte {
                    r[k] = self.__slice__(start, j);
                    k += 1;
                    start = j + 1;
                }
            }
        } else {
            while i + m <= n {
                if self.__slice__(i, i + m) == sep {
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
    def join(self, ro a: [str]) -> str {
        total = 0;
        i = 0;
        while i < a.len {
            total += a[i].len;
            i += 1;
        }
        if a.len > 1 { total = total + self.len * (a.len - 1); }
        out: [char] = [0; total];
        k = 0;
        for i in a.len {
            if i > 0 {
                j = 0;
                while j < self.len {
                    out[k] = self._chars[j];
                    k += 1;
                    j += 1;
                }
            }
            s = a[i];
            for j in s.len {
                out[k] = s._chars[j];
                k += 1;
            }
        }
        return str(out);
    }

    # atoi 式の変換: 先頭の空白（空白・タブ・改行など）と符号を
    # 読み、数字が続く間だけ読む。数字以外で止まり、数字が
    # 無ければ 0
    def to_int(self) -> int {
        i = 0;
        while i < self.len && (self._chars[i] == 32 || 9 <= self._chars[i] <= 13) {
            i += 1;
        }
        sign = 1;
        if i < self.len && self._chars[i] == 45 {
            sign = -1;
            i += 1;
        } elif i < self.len && self._chars[i] == 43 {
            i += 1;
        }
        n = 0;
        while i < self.len && 48 <= self._chars[i] <= 57 {
            n = n * 10 + (self._chars[i] - 48);
            i += 1;
        }
        return sign * n;
    }

    # old の重ならない出現を、左から全部 new に置き換えた新しい
    # 文字列。old が空文字列の場合は Python と同じく、各文字の間と
    # 両端に new を挟む
    def replace(self, old: str, new: str) -> str {
        n = self.len;
        m = old.len;
        if m == 0 {
            out: [char] = [0; n + (n + 1) * new.len];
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
        single_byte = m == 1 && new.len == 1;
        size = n;
        if !single_byte {
            cnt = 0;
            i = 0;
            while i + m <= n {
                if self.__slice__(i, i + m) == old {
                    cnt += 1;
                    i += m;
                } else {
                    i += 1;
                }
            }
            size = n + cnt * (new.len - m);
        }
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
                if self.__slice__(i, i + m) == old {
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
    def count(self, sub: str) -> int {
        n = self.len;
        m = sub.len;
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
    def strip(self) -> str {
        lo = 0;
        while lo < self.len && (self._chars[lo] == 32 || 9 <= self._chars[lo] <= 13) {
            lo += 1;
        }
        hi = self.len;
        while hi > lo && (self._chars[hi - 1] == 32 || 9 <= self._chars[hi - 1] <= 13) {
            hi -= 1;
        }
        return self.__slice__(lo, hi);
    }

    # ASCII の小文字（a-z）だけを大文字に変えた新しい文字列。
    # それ以外の文字コードはそのまま
    def upper(self) -> str {
        out: [char] = [0; self.len];
        i = 0;
        while i < self.len {
            c = self._chars[i];
            if 97 <= c <= 122 { c -= 32; }
            out[i] = c;
            i += 1;
        }
        return str(out);
    }

    # ASCII の大文字（A-Z）だけを小文字に変えた新しい文字列。
    # それ以外の文字コードはそのまま
    def lower(self) -> str {
        out: [char] = [0; self.len];
        i = 0;
        while i < self.len {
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
        return self.i < self.s.len;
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
            self.s._chars[self.i - 1] = v._chars[0];
        }
    }
}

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

    def __hash__(self) -> int { return self; }

    def __iter__(self) -> RangeIter {
        return RangeIter(0, self, 1, 0);
    }
    def __str__(self) -> str {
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

class bool {
    def __hash__(self) -> int {
        return 1 if self else 0;
    }

    def __str__(self) -> str {
        return "true" if self else "false";
    }
}

class array<T> {
    def __add__(ro self, ro o: [T]) -> [T] {
        if self.len == 0 && o.len == 0 { return []; }
        r: [T] = [];
        if self.len > 0 {
            r = [self[0]; self.len + o.len];
        } else {
            r = [o[0]; self.len + o.len];
        }
        i = 0;
        while i < self.len {
            r[i] = self[i];
            i += 1;
        }
        j = 0;
        while j < o.len {
            r[self.len + j] = o[j];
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

    def pop(self) -> T {
        v = self[self.len - 1];
        __spell_array_shrink(self);
        return v;
    }

    def __hash__(ro self) -> int {
        # 要素のハッシュを合成する。配列は書き換え可能なので、辞書のキーに
        # 使ったあとで中身を変えると、そのエントリは引けなくなる
        h = 5381;
        for i in self.len { h = h * 1000000007 + self[i].__hash__(); }
        return h;
    }

    def __mul__(ro self, n: int) -> [T] {
        if self.len == 0 { return []; }
        r: [T] = [self[0]; self.len * n];
        i = 0;
        while i < n {
            for j in self.len { r[i * self.len + j] = self[j]; }
            i += 1;
        }
        return r;
    }

    def __bool__(ro self) -> bool {
        return self.len > 0;
    }

    def __iter__(ro self) -> ArrayIter<T> {
        return ArrayIter(self);
    }

    def rev(ro self) -> [T] {
        if self.len == 0 { return []; }
        r: [T] = [self[0]; self.len];
        i = 0;
        while i < self.len {
            r[i] = self[self.len - 1 - i];
            i += 1;
        }
        return r;
    }

    # 昇順に並べ替える（インプレース）。要素型に `__lt__` が必要。
    # 安定ソートではない（等しい要素の前後関係は保たれない）
    def sort(self) {
        self.sort_range(0, self.len);
    }

    # 分割深さを制限し、超えた区間はヒープソートに切り替える。
    def sort_range(self, lo: int, hi: int) {
        depth = 0;
        n = hi - lo;
        while n > 1 { n /= 2; depth += 2; }
        self.sort_intro(lo, hi, depth);
    }

    def sort_intro(self, lo: int, hi: int, depth: int) {
        while hi - lo > 12 {
            if depth == 0 { self.sort_heap(lo, hi); return; }
            depth -= 1;
            mid = lo + (hi - lo) / 2;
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
                self.sort_intro(lo, j + 1, depth);
                lo = j + 1;
            } else {
                self.sort_intro(j + 1, hi, depth);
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
    def sort_heap(self, lo: int, hi: int) {
        n = hi - lo;
        start = n / 2;
        while start > 0 {
            start -= 1;
            self.sort_sift(lo, start, n);
        }
        while n > 1 {
            n -= 1;
            self[lo]<->self[lo + n];
            self.sort_sift(lo, 0, n);
        }
    }

    def sort_sift(self, lo: int, root: int, n: int) {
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
    def unique(ro self) -> [T] {
        seen: Dict<T, bool> = Dict(zero_bool);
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

    # 元の配列を変更せず、先頭からの累積和を返す。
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

    # 最小の要素。要素型に `__lt__` が必要。空の配列では結果は不定
    def min(ro self) -> T {
        r = self[0];
        i = 1;
        n = self.len;
        while i < n {
            if self[i] < r { r = self[i]; }
            i += 1;
        }
        return r;
    }

    # 最大の要素。要素型に `__lt__` が必要。空の配列では範囲外エラー
    def max(ro self) -> T {
        r = self[0];
        i = 1;
        n = self.len;
        while i < n {
            if r < self[i] { r = self[i]; }
            i += 1;
        }
        return r;
    }

    # v と等しい要素の個数。等しさは要素型の `==`（`__eq__` があれば
    # それ、無ければ同一性）で判定する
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
        i = 0;
        while i < n {
            r[i] = self[lo + i];
            i += 1;
        }
        return r;
    }

    # 比較関数 cmp で安定ソートした新しい配列を返す（元の配列は変更しない）。
    # cmp(a, b) は a が b より厳密に前なら真（C++ の厳密弱順序）。
    # 小区間（幅16以下）は挿入ソート、以降はボトムアップのマージソートで
    # 最悪 O(n log n) かつ安定（同点時は元の位置が先の要素を優先）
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
                width = run;
                while width < n {
                    lo = 0;
                    while lo < n {
                        mid = lo + width;
                        if mid >= n { break; }
                        hi = mid + width;
                        if hi > n { hi = n; }
                        l = lo;
                        r = mid;
                        k = lo;
                        while l < mid && r < hi {
                            if cmp(self[idx[r]], self[idx[l]]) {
                                tmp[k] = idx[r];
                                r += 1;
                            } else {
                                tmp[k] = idx[l];
                                l += 1;
                            }
                            k += 1;
                        }
                        while l < mid {
                            tmp[k] = idx[l];
                            l += 1;
                            k += 1;
                        }
                        while r < hi {
                            tmp[k] = idx[r];
                            r += 1;
                            k += 1;
                        }
                        k = lo;
                        while k < hi {
                            idx[k] = tmp[k];
                            k += 1;
                        }
                        lo = hi;
                    }
                    width *= 2;
                }
            }
        }
        out: [T] = [];
        for t in idx { out.append(self[t]); }
        return out;
    }

    # 比較関数 cmp でインプレース安定ソートする。
    # cmp(a, b) は a が b より厳密に前なら真（C++ 式）
    def sort_with(self, cmp: fn(T, T) -> bool) {
        n = self.len;
        if n <= 1 { return; }
        out = self.sorted_with(cmp);
        for i in min(n, out.len) { self[i] = out[i]; }
    }

    # pred を満たす要素が1つ以上あるか（短絡評価）。空配列は false
    def any(ro self, pred: fn(T) -> bool) -> bool {
        for i in self.len {
            if pred(self[i]) { return true; }
        }
        return false;
    }

    # 全要素が pred を満たすか（短絡評価）。空配列は true
    def all(ro self, pred: fn(T) -> bool) -> bool {
        for i in self.len {
            if !pred(self[i]) { return false; }
        }
        return true;
    }

    # pred を満たす要素の個数
    def count_if(ro self, pred: fn(T) -> bool) -> int {
        c = 0;
        for i in self.len {
            if pred(self[i]) { c += 1; }
        }
        return c;
    }

    # pred を満たす最初の要素の添字（0始まり、短絡評価）。
    # 見つからなければ -1（str.find の規約に揃える）
    def find_if(ro self, pred: fn(T) -> bool) -> int {
        for i in self.len {
            if pred(self[i]) { return i; }
        }
        return -1;
    }

    # pred を満たす要素だけを元の順で集めた新しい配列を返す
    def filter(ro self, pred: fn(T) -> bool) -> [T] {
        r: [T] = [];
        for i in self.len {
            if pred(self[i]) { r.append(self[i]); }
        }
        return r;
    }

    # 要素の文字列を [str] に集めてから " " で join する。
    # `r = r + ...` の連結の繰り返しだと、連結のたびに新しい str が
    # 確保され、中間文字列が解放されないまま残るため、要素数に
    # 対して時間・メモリとも二乗オーダーに膨れる。join は合計長を
    # 先に数えて1回だけ確保するので線形で済む
    def __str__(ro self) -> str {
        parts: [str] = [];
        i = 0;
        while i < self.len {
            parts.append(self[i].__str__());
            i += 1;
        }
        return " ".join(parts);
    }
}

# 追加の型変数を持つ配列メソッドの内部テンプレート。
# typecheck が配列に対する sort_by / sorted_by / min_by / max_by / map
# をここへ実体化する。self の型は [T] として扱われる
class __array_ext<T, U> {
    # キー関数 key の昇順で安定ソートした新しい配列を返す。
    # key は各要素について先頭から1回だけ評価し、キー型 U の `<` で比較する
    def sorted_by(ro self, key: fn(T) -> U) -> [T] {
        n = self.len;
        if n == 0 { return []; }
        idx: [int] = [0; n];
        keys: [U] = [];
        i = 0;
        while i < n {
            idx[i] = i;
            keys.append(key(self[i]));
            i += 1;
        }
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
                width = run;
                while width < n {
                    lo = 0;
                    while lo < n {
                        mid = lo + width;
                        if mid >= n { break; }
                        hi = mid + width;
                        if hi > n { hi = n; }
                        l = lo;
                        r = mid;
                        k = lo;
                        while l < mid && r < hi {
                            if keys[idx[r]] < keys[idx[l]] {
                                tmp[k] = idx[r];
                                r += 1;
                            } else {
                                tmp[k] = idx[l];
                                l += 1;
                            }
                            k += 1;
                        }
                        while l < mid {
                            tmp[k] = idx[l];
                            l += 1;
                            k += 1;
                        }
                        while r < hi {
                            tmp[k] = idx[r];
                            r += 1;
                            k += 1;
                        }
                        k = lo;
                        while k < hi {
                            idx[k] = tmp[k];
                            k += 1;
                        }
                        lo = hi;
                    }
                    width *= 2;
                }
            }
        }
        out: [T] = [];
        for t in idx { out.append(self[t]); }
        return out;
    }

    # キー関数 key の昇順でインプレース安定ソートする。
    # key は各要素について先頭から1回だけ評価する
    def sort_by(self, key: fn(T) -> U) {
        n = self.len;
        if n == 0 { return; }
        out = self.sorted_by(key);
        if n <= 1 { return; }
        for i in min(n, out.len) { self[i] = out[i]; }
    }

    # キー関数 key の値が最小の要素を返す。
    # 同点時は先に現れた要素。空配列では min() と同じく添字範囲外の実行時エラー
    def min_by(ro self, key: fn(T) -> U) -> T {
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
    # 同点時は先に現れた要素。空配列では max() と同じく添字範囲外の実行時エラー
    def max_by(ro self, key: fn(T) -> U) -> T {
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
    def map(ro self, f: fn(T) -> U) -> [U] {
        r: [U] = [];
        for i in self.len { r.append(f(self[i])); }
        return r;
    }
}

class RangeIter {
    private cur: int;
    private end: int;
    private step: int;
    private incl: int;
    private fin: bool;

    def __init__(self, cur: int, end: int, step: int, incl: int) {
        self.cur = cur;
        self.end = end;
        self.step = step;
        self.incl = incl;
        self.fin = false;
    }

    def __has_next__(self) -> bool {
        # 終端を含む範囲では、端の値を返した後に cur が巻き戻っても
        # 継続と誤判定しないよう、返し終えたことを fin で覚える
        if self.fin { return false; }
        if self.step > 0 { return self.cur < self.end || (self.incl == 1 && self.cur == self.end); }
        return self.cur > self.end || (self.incl == 1 && self.cur == self.end);
    }

    def __next__(self) -> int {
        if self.step > 0 {
            v = self.cur;
            self.cur = self.cur + 1;
            if self.incl == 1 && v == self.end { self.fin = true; }
            return v;
        }
        if self.incl == 1 {
            v = self.cur;
            self.cur = self.cur - 1;
            if v == self.end { self.fin = true; }
            return v;
        }
        self.cur = self.cur - 1;
        return self.cur;
    }
}

class Range {
    lo: int;
    hi: int;
    incl: int;

    def __init__(self, lo: int, hi: int, incl: int) {
        self.lo = lo;
        self.hi = hi;
        self.incl = incl;
    }

    def __iter__(self) -> RangeIter {
        if self.lo <= self.hi {
            return RangeIter(self.lo, self.hi, 1, self.incl);
        }
        return RangeIter(self.lo, self.hi, -1, self.incl);
    }

    def rev(self) -> Range {
        return Range(self.hi, self.lo, self.incl);
    }
}

# 範囲 r（l..r または l..=r）の中で pred が真になる最小の整数を返す二分探索。
#pred は範囲内で単調（false...false true...true）である前提。
# 昇順の範囲として扱い、l..r は [l, r)（l >= r なら空）、l..=r は [l, r]
# （l > r なら空）。範囲内に真が無い場合（空範囲を含む）は範囲外の番兵値
# （l..r なら r、l..=r なら r + 1）を返す。中点計算はビット演算で溢れを避ける
def first_true(r: Range, pred: fn(int) -> bool) -> int {
    lo = r.lo;
    hi = r.hi;
    ans = hi;
    if r.incl == 0 {
        if lo >= hi { return ans; }
        hi -= 1;
    } else {
        ans = hi + 1;
        if lo > hi { return ans; }
    }
    while lo <= hi {
        mid = (lo & hi) + ((lo ^ hi) >> 1);
        if pred(mid) {
            ans = mid;
            if mid == lo { break; }
            hi = mid - 1;
        } else {
            if mid == hi { break; }
            lo = mid + 1;
        }
    }
    return ans;
}

# 範囲 r（l..r または l..=r）の中で pred が真になる最大の整数を返す二分探索。
#pred は範囲内で単調（true...true false...false）である前提。
# 昇順の範囲として扱い、l..r は [l, r)（l >= r なら空）、l..=r は [l, r]
# （l > r なら空）。範囲内に真が無い場合（空範囲を含む）は範囲外の番兵値
# l - 1 を返す。中点計算はビット演算で溢れを避ける
def last_true(r: Range, pred: fn(int) -> bool) -> int {
    lo = r.lo;
    hi = r.hi;
    ans = lo - 1;
    if r.incl == 0 {
        if lo >= hi { return ans; }
        hi -= 1;
    } elif lo > hi {
        return ans;
    }
    while lo <= hi {
        mid = (lo & hi) + ((lo ^ hi) >> 1);
        if pred(mid) {
            ans = mid;
            if mid == hi { break; }
            lo = mid + 1;
        } else {
            if mid == lo { break; }
            hi = mid - 1;
        }
    }
    return ans;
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

class DictIter<K> {
    private ks: [K];
    private n: int;
    private i: int;

    def __init__(self, ks: [K], n: int) {
        self.ks = ks;
        self.n = n;
        self.i = 0;
    }

    def __has_next__(self) -> bool {
        return self.i < self.n;
    }

    def __next__(self) -> K {
        v = self.ks[self.i];
        self.i = self.i + 1;
        return v;
    }
}

def __dict_next_cap(cap: int) -> int {
    # 容量は2の冪にする（位置を剰余ではなくビット積で求めるため）
    if cap == 0 { return 16; }
    return cap * 2;
}

# 辞書。キーは __hash__ と __eq__ を持つ型なら何でもよい（等しいキーは
# 等しいハッシュを返すこと）。読み取り d[k] は、キーが無ければ構築時に
# 渡したファクトリで作った既定値を登録してから返す（defaultdict 式）。
# ファクトリはキーごとに呼ばれるので、既定値が共有されることはない。
# ファクトリの中で同じ辞書を触ってはいけない（キーを入れた場合だけ、
# 入れた側の値が返るよう __getitem__ が引き直す）。
# 内部はオープンアドレス法のハッシュテーブルで、キーと値は挿入順の
# 並行配列に持ち、テーブルはエントリ番号を引く。削除は tombstone (-1)
# で記録し、再ハッシュ時に生存要素だけ詰めて挿入順を保つ。
# イテレーションは開始時点のキー並びを見る。
class Dict<K, V> {
    private factory: fn() -> V;
    private ks: [K];
    private vs: [V];
    private hs: [int];
    private alive: [bool];
    private slots: [int];
    private count: int;
    private used: int;
    private tomb: int;
    private cap: int;

    def __init__(self, factory: fn() -> V) {
        self.factory = factory;
        self.ks = [];
        self.vs = [];
        self.hs = [];
        self.alive = [];
        self.slots = [];
        self.count = 0;
        self.used = 0;
        self.tomb = 0;
        self.cap = 0;
    }

    def len(self) -> int {
        return self.count;
    }

    def __bool__(self) -> bool {
        return self.count > 0;
    }

    def has(self, key: K) -> bool {
        if self.cap == 0 { return false; }
        # mixed_hash と find_slot の中身をここへ埋め込んである（呼び出し
        # の段数を減らすため）。ハッシュの値も探査の順序も、元の
        # mixed_hash / find_slot と完全に同じ
        m = (1481765933 * 65536) * 65536 + 1284865837;
        a = (335903614 * 65536) * 65536 - 144211633;
        hk = key.__hash__();
        h = (hk ^ (hk >> 32)) * m + a;
        i = (h >> 32) & (self.cap - 1);
        s = 0;
        while true {
            sv = self.slots[i];
            if sv == 0 { s = -i - 1; break; }
            if sv > 0 {
                e = sv - 1;
                if self.hs[e] == h && self.ks[e] == key { s = i; break; }
            }
            i += 1;
            if i == self.cap { i = 0; }
        }
        return s >= 0;
    }

    # キーがあるかどうか（演算子 `in` の実体）。値では
    # なくキーの有無を見る（Python の dict と同じ）
    def __contains__(self, key: K) -> bool {
        return self.has(key);
    }

    def remove(self, key: K) -> bool {
        if self.cap == 0 { return false; }
        h = self.mixed_hash(key);
        s = self.find_slot(key, h);
        if s < 0 { return false; }
        e = self.slots[s] - 1;
        self.slots[s] = -1;
        self.alive[e] = false;
        self.count -= 1;
        self.tomb += 1;
        return true;
    }

    def erase(self, key: K) -> bool {
        return self.remove(key);
    }

    def keys(self) -> [K] {
        if self.count == 0 { return []; }
        if self.tomb == 0 {
            r = [self.ks[0]; self.count];
            i = 0;
            while i < self.count {
                r[i] = self.ks[i];
                i += 1;
            }
            return r;
        }
        r: [K] = [];
        i = 0;
        while i < self.used {
            if self.alive[i] { r.append(self.ks[i]); }
            i += 1;
        }
        return r;
    }

    def __getitem__(self, key: K) -> V {
        # mixed_hash と find_slot の中身をここへ埋め込んである（has と
        # 同じ形。ハッシュの値も探査の順序も元のメソッドと同じ）
        m = (1481765933 * 65536) * 65536 + 1284865837;
        a = (335903614 * 65536) * 65536 - 144211633;
        hk = key.__hash__();
        h = (hk ^ (hk >> 32)) * m + a;
        if self.cap > 0 {
            i = (h >> 32) & (self.cap - 1);
            s = 0;
            while true {
                sv = self.slots[i];
                if sv == 0 { s = -i - 1; break; }
                if sv > 0 {
                    e = sv - 1;
                    if self.hs[e] == h && self.ks[e] == key { s = i; break; }
                }
                i += 1;
                if i == self.cap { i = 0; }
            }
            if s >= 0 { return self.vs[self.slots[s] - 1]; }
        }
        v = self.factory();
        # ファクトリが同じ辞書にこのキーを入れていたら、そちらを返す
        if self.cap > 0 {
            i = (h >> 32) & (self.cap - 1);
            s = 0;
            while true {
                sv = self.slots[i];
                if sv == 0 { s = -i - 1; break; }
                if sv > 0 {
                    e = sv - 1;
                    if self.hs[e] == h && self.ks[e] == key { s = i; break; }
                }
                i += 1;
                if i == self.cap { i = 0; }
            }
            if s >= 0 { return self.vs[self.slots[s] - 1]; }
        }
        self.insert_entry(key, h, v);
        return v;
    }

    def __setitem__(self, key: K, v: V) {
        # mixed_hash と find_slot の中身をここへ埋め込んである（has と
        # 同じ形。ハッシュの値も探査の順序も元のメソッドと同じ）
        m = (1481765933 * 65536) * 65536 + 1284865837;
        a = (335903614 * 65536) * 65536 - 144211633;
        hk = key.__hash__();
        h = (hk ^ (hk >> 32)) * m + a;
        done = 0;
        if self.cap > 0 {
            i = (h >> 32) & (self.cap - 1);
            s = 0;
            while true {
                sv = self.slots[i];
                if sv == 0 { s = -i - 1; break; }
                if sv > 0 {
                    e = sv - 1;
                    if self.hs[e] == h && self.ks[e] == key { s = i; break; }
                }
                i += 1;
                if i == self.cap { i = 0; }
            }
            if s >= 0 {
                # 上書きではキーの並び（挿入位置）は変えない
                self.vs[self.slots[s] - 1] = v;
                return;
            }
        }
        self.insert_entry(key, h, v);
    }

    # 複合代入（`d[k]++`、`d[k] op= v`）の高速経路。型検査が
    # 組み立てるブロックから呼ばれる。__getitem__ と全く同じ探査と
    # 工場の意味論のまま、値ではなく要素番号を返す。呼び出し側は
    # __entry__ で今の値を読み、演算して __set_entry__ で書き戻す
    # ため、探査は1回で済む（従来は __getitem__ と __setitem__ で
    # 2回だった）。ミスのときに工場の前後で2回探査する理由も
    # __getitem__ と同じ（工場が同じキーを入れていたら、その要素を
    # 使う）。探査の埋め込みも has / __getitem__ と同じ形
    def __probe_update__(self, key: K) -> int {
        m = (1481765933 * 65536) * 65536 + 1284865837;
        a = (335903614 * 65536) * 65536 - 144211633;
        hk = key.__hash__();
        h = (hk ^ (hk >> 32)) * m + a;
        if self.cap > 0 {
            i = (h >> 32) & (self.cap - 1);
            s = 0;
            while true {
                sv = self.slots[i];
                if sv == 0 { s = -i - 1; break; }
                if sv > 0 {
                    e = sv - 1;
                    if self.hs[e] == h && self.ks[e] == key { s = i; break; }
                }
                i += 1;
                if i == self.cap { i = 0; }
            }
            if s >= 0 { return self.slots[s] - 1; }
        }
        v = self.factory();
        if self.cap > 0 {
            i = (h >> 32) & (self.cap - 1);
            s = 0;
            while true {
                sv = self.slots[i];
                if sv == 0 { s = -i - 1; break; }
                if sv > 0 {
                    e = sv - 1;
                    if self.hs[e] == h && self.ks[e] == key { s = i; break; }
                }
                i += 1;
                if i == self.cap { i = 0; }
            }
            if s >= 0 { return self.slots[s] - 1; }
        }
        self.insert_entry(key, h, v);
        return self.used - 1;
    }

    # 一時キーの射影探査。添え字のキーがその場で作られる
    # 新鮮な構築のとき、型検査はキー実体をフレーム上に作って（ビュー）
    # こちらへ渡し、ヒットすれば実体化を丸ごと省く。こちらは探査だけ
    # を行い、工場も挿入もしない（ミスなら -1 を返し、呼び出し側が
    # 実体化したキーで通常の __getitem__ / __probe_update__ へ
    # フォールバックする）。キーに対しては __hash__ と __eq__ の
    # 読み取りしか行わない。埋め込み探査は has / __getitem__ と同じ形
    def __probe_view__(self, key: K) -> int {
        m = (1481765933 * 65536) * 65536 + 1284865837;
        a = (335903614 * 65536) * 65536 - 144211633;
        hk = key.__hash__();
        h = (hk ^ (hk >> 32)) * m + a;
        if self.cap > 0 {
            i = (h >> 32) & (self.cap - 1);
            while true {
                sv = self.slots[i];
                if sv == 0 { return -1; }
                if sv > 0 {
                    e = sv - 1;
                    if self.hs[e] == h && self.ks[e] == key { return e; }
                }
                i += 1;
                if i == self.cap { i = 0; }
            }
        }
        return -1;
    }

    # __probe_update__ が返した要素番号の値の読み書き。
    # 1つの更新操作の最中に削除は走らないため、番号は有効なまま
    def __entry__(self, e: int) -> V {
        return self.vs[e];
    }

    def __set_entry__(self, e: int, v: V) {
        self.vs[e] = v;
    }

    def __iter__(self) -> DictIter<K> {
        if self.tomb == 0 {
            return DictIter(self.ks, self.count);
        }
        live_ks = self.keys();
        return DictIter(live_ks, live_ks.len);
    }

    def mixed_hash(self, key: K) -> int {
        # キーのハッシュをテーブル用に64ビット全体へ混ぜる。ビット演算が
        # 無いので、Knuth の LCG 定数による乗算と加算で代用する。定数は
        # 32ビット即値に収まらないため、上位と下位に分けて組み立てる
        # （6364136223846793005 = 1481765933 * 2^32 + 1284865837、
        #   1442695040888963407 = 335903614 * 2^32 + (2^32 - 144211633)）
        # 表の位置には結果の上位ビット（h >> 32）を使う。乗算は下位の
        # ビットを上へしか運ばないため、上位だけが違うキー（k << 48 など）
        # が固まらないように、掛ける前に上半分を下半分へ畳み込む
        m = (1481765933 * 65536) * 65536 + 1284865837;
        a = (335903614 * 65536) * 65536 - 144211633;
        hk = key.__hash__();
        return (hk ^ (hk >> 32)) * m + a;
    }

    def find_slot(self, key: K, h: int) -> int {
        # 戻り値: キーがあればそのスロット位置、なければ -(挿入位置) - 1。
        # cap > 0 のときだけ呼ぶこと。has / __getitem__ / __setitem__ は
        # 呼び出しの段数を減らすため、この探査を各々の中へ埋め込んである
        # （insert_entry / remove は引き続きこちらを使う）
        i = (h >> 32) & (self.cap - 1);
        while true {
            s = self.slots[i];
            if s == 0 { return -i - 1; }
            if s > 0 {
                e = s - 1;
                if self.hs[e] == h && self.ks[e] == key { return i; }
            }
            i += 1;
            if i == self.cap { i = 0; }
        }
    }

    def insert_entry(self, key: K, h: int, v: V) {
        # 負荷率（tombstone 込み）が 2/3 を超えるなら再構築する
        if (self.used + 1) * 3 > self.cap * 2 { self.grow_table(); }
        if self.used == self.ks.len {
            self.ks.append(key);
            self.vs.append(self.factory());
            self.hs.append(h);
            self.alive.append(true);
        }
        s = self.find_slot(key, h);
        self.ks[self.used] = key;
        self.vs[self.used] = v;
        self.hs[self.used] = h;
        self.alive[self.used] = true;
        self.slots[-s - 1] = self.used + 1;
        self.used = self.used + 1;
        self.count = self.count + 1;
    }

    def grow_table(self) {
        if self.tomb > 0 {
            w = 0;
            r = 0;
            while r < self.used {
                if self.alive[r] {
                    if w != r {
                        self.ks[w] = self.ks[r];
                        self.vs[w] = self.vs[r];
                        self.hs[w] = self.hs[r];
                        self.alive[w] = true;
                    }
                    w += 1;
                }
                r += 1;
            }
            self.used = w;
            self.count = w;
            self.tomb = 0;
        }
        ncap = self.cap;
        if self.cap == 0 || (self.count + 1) * 3 > self.cap * 2 {
            ncap = __dict_next_cap(self.cap);
        }
        # ローカル変数経由でフィールドへ代入すると束縛の
        # コピーがかかる。self.slots へ直接新しいテーブルを置く
        self.slots = [0; ncap];
        e = 0;
        while e < self.count {
            i = (self.hs[e] >> 32) & (ncap - 1);
            while self.slots[i] != 0 {
                i += 1;
                if i == ncap { i = 0; }
            }
            self.slots[i] = e + 1;
            e += 1;
        }
        self.cap = ncap;
    }
}

# Dict の既定値ファクトリ（型ごとのゼロ値）
def zero_int() -> int { return 0; }
def zero_inf() -> inf { return 0; }
def zero_bool() -> bool { return false; }
def zero_str() -> str { return ""; }
def zero_pos2() -> Pos2 { return Pos2(0, 0); }
def zero_pos3() -> Pos3 { return Pos3(0, 0, 0); }
def zero_mint99() -> mint99 { return mint99(0); }
def zero_mint17() -> mint17 { return mint17(0); }
def zero_frac() -> frac { return frac(0); }
# 配列型のゼロ値（新しい空配列）。要素型は呼び出し側の文脈で決まるため、
# 戻り値の注釈は付けず、空リテラルから推論される「要素型不明」のままにする
def zero_array() { return []; }

# 絶対値（int 用）。最も小さい int（-9223372036854775808）の絶対値は
# int の範囲に収まらないため未定義（そのままオーバーフローする）
def abs(x: int) -> int {
    if x < 0 { return -x; }
    return x;
}

# 絶対値（inf 用）。abs(-INF) は INF になる（符号反転は
# 飽和演算なので、そのまま書ける）
def abs(x: inf) -> inf {
    if x < 0 { return -x; }
    return x;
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
def chr(n: int) -> str {
    __ensure_char_strs();
    return __char_strs[n % 256];
}

# 集合。所属確認は Dict.has を使い、欠損キーを作らない。
# 反復は Dict と同じく開始時点の挿入順のスナップショット。
class Set<T> {
    private data: Dict<T, bool>;
    def __init__(self) { self.data = Dict<T, bool>(zero_bool); }
    def __init__(self, a: [T]) {
        self.data = Dict<T, bool>(zero_bool);
        for x in a { self.add(x); }
    }
    def add(self, x: T) { self.data[x] = true; }
    def remove(self, x: T) -> bool { return self.data.remove(x); }
    def erase(self, x: T) -> bool { return self.data.erase(x); }
    def __contains__(self, x: T) -> bool { return self.data.has(x); }
    def len(self) -> int { return self.data.len; }
    def __bool__(self) -> bool { return self.data.__bool__(); }
    def __iter__(self) -> DictIter<T> { return self.data.__iter__(); }
    def union(self, other: Set<T>) -> Set<T> {
        result = Set<T>();
        for x in self { result.add(x); }
        for x in other { result.add(x); }
        return result;
    }
    def intersection(self, other: Set<T>) -> Set<T> {
        result = Set<T>();
        for x in self { if x in other { result.add(x); } }
        return result;
    }
    def diff(self, other: Set<T>) -> Set<T> {
        result = Set<T>();
        for x in self { if x not in other { result.add(x); } }
        return result;
    }
}

# 順序付き集合 / 順序付きマップ用の昇順スナップショット反復子
class OrderedSetIter<T> {
    private items: [T];
    private i: int;
    private n: int;

    def __init__(self, items: [T]) {
        self.items = items;
        self.i = 0;
        self.n = items.len;
    }

    def __has_next__(self) -> bool {
        return self.i < self.n;
    }

    def __next__(self) -> T {
        v = self.items[self.i];
        self.i = self.i + 1;
        return v;
    }
}

# 順序付き集合（重複なし、昇順保持）。要素型には __lt__ と __eq__ が必要。
# キャッシュ効率重視のソート済みブロック配列（B-Tree 相当の1段分割）。
class OrderedSet<T> {
    private buckets: [[T]];
    private maxes: [T];
    private count: int;

    def __init__(self) {
        self.buckets = [];
        self.maxes = [];
        self.count = 0;
    }

    def __init__(self, a: [T]) {
        self.buckets = [];
        self.maxes = [];
        self.count = 0;
        for x in a { self.add(x); }
    }

    def len(self) -> int {
        return self.count;
    }

    def __bool__(self) -> bool {
        return self.count > 0;
    }

    def find_bucket(self, x: T) -> int {
        lo = 0;
        hi = self.maxes.len;
        while lo < hi {
            mid = lo + (hi - lo) / 2;
            if self.maxes[mid] < x {
                lo = mid + 1;
            } else {
                hi = mid;
            }
        }
        return lo;
    }

    def find_in_bucket(self, bi: int, x: T) -> int {
        lo = 0;
        hi = self.buckets[bi].len;
        while lo < hi {
            mid = lo + (hi - lo) / 2;
            if self.buckets[bi][mid] < x {
                lo = mid + 1;
            } else {
                hi = mid;
            }
        }
        return lo;
    }

    def has(self, x: T) -> bool {
        if self.count == 0 { return false; }
        bi = self.find_bucket(x);
        if bi == self.buckets.len { return false; }
        pos = self.find_in_bucket(bi, x);
        if pos == self.buckets[bi].len { return false; }
        return self.buckets[bi][pos] == x;
    }

    def __contains__(self, x: T) -> bool {
        return self.has(x);
    }

    def add(self, x: T) -> bool {
        if self.count == 0 {
            self.buckets.append([x]);
            self.maxes.append(x);
            self.count = 1;
            return true;
        }
        bi = self.find_bucket(x);
        if bi == self.buckets.len {
            bi = self.buckets.len - 1;
            self.buckets[bi].append(x);
            self.maxes[bi] = x;
            self.count += 1;
            if self.buckets[bi].len > 512 { self.split_bucket(bi); }
            return true;
        }
        pos = self.find_in_bucket(bi, x);
        if pos < self.buckets[bi].len && self.buckets[bi][pos] == x {
            return false;
        }
        n = self.buckets[bi].len;
        self.buckets[bi].append(x);
        i = n;
        while i > pos {
            self.buckets[bi][i] = self.buckets[bi][i - 1];
            i -= 1;
        }
        self.buckets[bi][pos] = x;
        self.maxes[bi] = self.buckets[bi][n];
        self.count += 1;
        if self.buckets[bi].len > 512 { self.split_bucket(bi); }
        return true;
    }

    def split_bucket(self, bi: int) {
        n = self.buckets[bi].len;
        half = n / 2;
        right = self.buckets[bi][half:n];
        while self.buckets[bi].len > half {
            self.buckets[bi].pop();
        }
        self.maxes[bi] = self.buckets[bi][half - 1];
        nb = self.buckets.len;
        self.buckets.append(right);
        self.maxes.append(right[right.len - 1]);
        i = nb;
        while i > bi + 1 {
            self.buckets[i] = self.buckets[i - 1];
            self.maxes[i] = self.maxes[i - 1];
            i -= 1;
        }
        self.buckets[bi + 1] = right;
        self.maxes[bi + 1] = right[right.len - 1];
    }

    def remove(self, x: T) -> bool {
        if self.count == 0 { return false; }
        bi = self.find_bucket(x);
        if bi == self.buckets.len { return false; }
        pos = self.find_in_bucket(bi, x);
        n = self.buckets[bi].len;
        if pos == n || !(self.buckets[bi][pos] == x) { return false; }
        i = pos;
        while i + 1 < n {
            self.buckets[bi][i] = self.buckets[bi][i + 1];
            i += 1;
        }
        self.buckets[bi].pop();
        self.count -= 1;
        if n == 1 {
            nb = self.buckets.len;
            j = bi;
            while j + 1 < nb {
                self.buckets[j] = self.buckets[j + 1];
                self.maxes[j] = self.maxes[j + 1];
                j += 1;
            }
            self.buckets.pop();
            self.maxes.pop();
        } else {
            self.maxes[bi] = self.buckets[bi][n - 2];
        }
        return true;
    }

    def erase(self, x: T) -> bool {
        return self.remove(x);
    }

    def min(self) -> T {
        return self.buckets[0][0];
    }

    def max(self) -> T {
        return self.maxes[self.maxes.len - 1];
    }

    def lower_bound(self, x: T) -> int {
        if self.count == 0 { return 0; }
        bi = self.find_bucket(x);
        if bi == self.buckets.len { return self.count; }
        idx = 0;
        for i in bi { idx += self.buckets[i].len; }
        return idx + self.find_in_bucket(bi, x);
    }

    def upper_bound(self, x: T) -> int {
        if self.count == 0 { return 0; }
        bi = self.find_bucket(x);
        if bi == self.buckets.len { return self.count; }
        idx = 0;
        for i in bi { idx += self.buckets[i].len; }
        lo = 0;
        hi = self.buckets[bi].len;
        while lo < hi {
            mid = lo + (hi - lo) / 2;
            if x < self.buckets[bi][mid] {
                hi = mid;
            } else {
                lo = mid + 1;
            }
        }
        return idx + lo;
    }

    def kth(self, k: int) -> T {
        rem = k;
        for i in self.buckets.len {
            bl = self.buckets[i].len;
            if rem < bl { return self.buckets[i][rem]; }
            rem -= bl;
        }
        return self.buckets[0][self.count];
    }

    def to_array(self) -> [T] {
        r: [T] = [];
        for i in self.buckets.len {
            for j in self.buckets[i].len {
                r.append(self.buckets[i][j]);
            }
        }
        return r;
    }

    def __iter__(self) -> OrderedSetIter<T> {
        return OrderedSetIter(self.to_array());
    }
}

# 順序付きマップ（キー昇順保持、defaultdict 式）。キー型には __lt__ と __eq__ が必要。
class OrderedMap<K, V> {
    private factory: fn() -> V;
    private kbuckets: [[K]];
    private vbuckets: [[V]];
    private maxes: [K];
    private count: int;

    def __init__(self, factory: fn() -> V) {
        self.factory = factory;
        self.kbuckets = [];
        self.vbuckets = [];
        self.maxes = [];
        self.count = 0;
    }

    def len(self) -> int {
        return self.count;
    }

    def __bool__(self) -> bool {
        return self.count > 0;
    }

    def find_bucket(self, key: K) -> int {
        lo = 0;
        hi = self.maxes.len;
        while lo < hi {
            mid = lo + (hi - lo) / 2;
            if self.maxes[mid] < key {
                lo = mid + 1;
            } else {
                hi = mid;
            }
        }
        return lo;
    }

    def find_in_bucket(self, bi: int, key: K) -> int {
        lo = 0;
        hi = self.kbuckets[bi].len;
        while lo < hi {
            mid = lo + (hi - lo) / 2;
            if self.kbuckets[bi][mid] < key {
                lo = mid + 1;
            } else {
                hi = mid;
            }
        }
        return lo;
    }

    def has(self, key: K) -> bool {
        if self.count == 0 { return false; }
        bi = self.find_bucket(key);
        if bi == self.kbuckets.len { return false; }
        pos = self.find_in_bucket(bi, key);
        if pos == self.kbuckets[bi].len { return false; }
        return self.kbuckets[bi][pos] == key;
    }

    def __contains__(self, key: K) -> bool {
        return self.has(key);
    }

    def insert_at(self, bi: int, pos: int, key: K, v: V) {
        n = self.kbuckets[bi].len;
        self.kbuckets[bi].append(key);
        self.vbuckets[bi].append(v);
        i = n;
        while i > pos {
            self.kbuckets[bi][i] = self.kbuckets[bi][i - 1];
            self.vbuckets[bi][i] = self.vbuckets[bi][i - 1];
            i -= 1;
        }
        self.kbuckets[bi][pos] = key;
        self.vbuckets[bi][pos] = v;
        if pos == n { self.maxes[bi] = key; }
        self.count += 1;
        if self.kbuckets[bi].len > 512 { self.split_bucket(bi); }
    }

    def split_bucket(self, bi: int) {
        n = self.kbuckets[bi].len;
        half = n / 2;
        kr = self.kbuckets[bi][half:n];
        vr = self.vbuckets[bi][half:n];
        while self.kbuckets[bi].len > half {
            self.kbuckets[bi].pop();
            self.vbuckets[bi].pop();
        }
        self.maxes[bi] = self.kbuckets[bi][half - 1];
        nb = self.kbuckets.len;
        self.kbuckets.append(kr);
        self.vbuckets.append(vr);
        self.maxes.append(kr[kr.len - 1]);
        i = nb;
        while i > bi + 1 {
            self.kbuckets[i] = self.kbuckets[i - 1];
            self.vbuckets[i] = self.vbuckets[i - 1];
            self.maxes[i] = self.maxes[i - 1];
            i -= 1;
        }
        self.kbuckets[bi + 1] = kr;
        self.vbuckets[bi + 1] = vr;
        self.maxes[bi + 1] = kr[kr.len - 1];
    }

    def __getitem__(self, key: K) -> V {
        if self.count == 0 {
            v = self.factory();
            self.kbuckets.append([key]);
            self.vbuckets.append([v]);
            self.maxes.append(key);
            self.count = 1;
            return v;
        }
        bi = self.find_bucket(key);
        if bi == self.kbuckets.len {
            v = self.factory();
            last = self.kbuckets.len - 1;
            self.kbuckets[last].append(key);
            self.vbuckets[last].append(v);
            self.maxes[last] = key;
            self.count += 1;
            if self.kbuckets[last].len > 512 { self.split_bucket(last); }
            return v;
        }
        pos = self.find_in_bucket(bi, key);
        if pos < self.kbuckets[bi].len && self.kbuckets[bi][pos] == key {
            return self.vbuckets[bi][pos];
        }
        v = self.factory();
        self.insert_at(bi, pos, key, v);
        return v;
    }

    def __setitem__(self, key: K, v: V) {
        if self.count == 0 {
            self.kbuckets.append([key]);
            self.vbuckets.append([v]);
            self.maxes.append(key);
            self.count = 1;
            return;
        }
        bi = self.find_bucket(key);
        if bi == self.kbuckets.len {
            last = self.kbuckets.len - 1;
            self.kbuckets[last].append(key);
            self.vbuckets[last].append(v);
            self.maxes[last] = key;
            self.count += 1;
            if self.kbuckets[last].len > 512 { self.split_bucket(last); }
            return;
        }
        pos = self.find_in_bucket(bi, key);
        if pos < self.kbuckets[bi].len && self.kbuckets[bi][pos] == key {
            self.vbuckets[bi][pos] = v;
            return;
        }
        self.insert_at(bi, pos, key, v);
    }

    def remove(self, key: K) -> bool {
        if self.count == 0 { return false; }
        bi = self.find_bucket(key);
        if bi == self.kbuckets.len { return false; }
        pos = self.find_in_bucket(bi, key);
        n = self.kbuckets[bi].len;
        if pos == n || !(self.kbuckets[bi][pos] == key) { return false; }
        i = pos;
        while i + 1 < n {
            self.kbuckets[bi][i] = self.kbuckets[bi][i + 1];
            self.vbuckets[bi][i] = self.vbuckets[bi][i + 1];
            i += 1;
        }
        self.kbuckets[bi].pop();
        self.vbuckets[bi].pop();
        self.count -= 1;
        if n == 1 {
            nb = self.kbuckets.len;
            j = bi;
            while j + 1 < nb {
                self.kbuckets[j] = self.kbuckets[j + 1];
                self.vbuckets[j] = self.vbuckets[j + 1];
                self.maxes[j] = self.maxes[j + 1];
                j += 1;
            }
            self.kbuckets.pop();
            self.vbuckets.pop();
            self.maxes.pop();
        } else {
            self.maxes[bi] = self.kbuckets[bi][n - 2];
        }
        return true;
    }

    def erase(self, key: K) -> bool {
        return self.remove(key);
    }

    def keys(self) -> [K] {
        r: [K] = [];
        for i in self.kbuckets.len {
            for j in self.kbuckets[i].len {
                r.append(self.kbuckets[i][j]);
            }
        }
        return r;
    }

    def min_key(self) -> K {
        return self.kbuckets[0][0];
    }

    def max_key(self) -> K {
        return self.maxes[self.maxes.len - 1];
    }

    def __iter__(self) -> OrderedSetIter<K> {
        return OrderedSetIter(self.keys());
    }
}

# 両端キュー（Queue としても Stack としても使える）。円環バッファで、
# 先頭位置 head と要素数 n だけを動かすので、両端の出し入れは容量の
# 倍増を除いて定数時間。生成は Dict と同じく既定値ファクトリを
# 受け取る（広げた領域の埋め草に使う）。添字は論理位置（0 が先頭）。
# 空のときに pop_front / pop_back / front / back を呼ぶのは誤りで、
# 結果は不定（配列の範囲外アクセスと同じで、検査はしない）。
# 反復と to_array は開始時点のスナップショットに対するもの
class Deque<T> {
    public factory: fn() -> T;
    private buf: [T];
    private head: int;
    private n: int;

    def __init__(self, factory: fn() -> T) {
        self.factory = factory;
        self.buf = [];
        self.head = 0;
        self.n = 0;
    }

    def len(self) -> int {
        return self.n;
    }

    def __bool__(self) -> bool {
        return self.n > 0;
    }

    # 容量は常に 8 × 2^k なので、円環の位置はビット積で求められる
    def grow(self) {
        cap = self.buf.len * 2;
        if cap == 0 { cap = 8; }
        nb = [self.factory(); cap];
        i = 0;
        while i < self.n {
            nb[i] = self.buf[(self.head + i) & (self.buf.len - 1)];
            i += 1;
        }
        self.buf = nb;
        self.head = 0;
    }

    # 矢印演算子 `<-` / `->` の実体は、この dunder 群。
    # 演算子は通常メソッドを呼ばず dunder へ書き換えられる、という
    # 言語の統一規則に従う。push 系は self を返す
    def __push_back__(self, v: T) -> Deque<T> {
        if self.n == self.buf.len { self.grow(); }
        self.buf[(self.head + self.n) & (self.buf.len - 1)] = v;
        self.n = self.n + 1;
        return self;
    }

    def __push_front__(self, v: T) -> Deque<T> {
        if self.n == self.buf.len { self.grow(); }
        self.head = self.head - 1;
        if self.head < 0 { self.head = self.buf.len - 1; }
        self.buf[self.head] = v;
        self.n = self.n + 1;
        return self;
    }

    def __pop_back__(self) -> T {
        self.n = self.n - 1;
        return self.buf[(self.head + self.n) & (self.buf.len - 1)];
    }

    def __pop_front__(self) -> T {
        v = self.buf[self.head];
        self.head = self.head + 1;
        if self.head == self.buf.len { self.head = 0; }
        self.n = self.n - 1;
        return v;
    }

    # 公開メソッドは dunder の薄いラッパー
    def push_back(self, v: T) {
        self.__push_back__(v);
    }

    def push_front(self, v: T) {
        self.__push_front__(v);
    }

    def pop_back(self) -> T {
        return self.__pop_back__();
    }

    def pop_front(self) -> T {
        return self.__pop_front__();
    }

    def front(self) -> T {
        return self.buf[self.head];
    }

    def back(self) -> T {
        return self.buf[(self.head + self.n - 1) & (self.buf.len - 1)];
    }

    def __getitem__(self, i: int) -> T {
        return self.buf[(self.head + i) & (self.buf.len - 1)];
    }

    def __iter__(self) -> ArrayIter<T> {
        return ArrayIter(self.to_array());
    }

    def to_array(self) -> [T] {
        if self.n == 0 { return []; }
        r = [self.buf[self.head]; self.n];
        i = 0;
        while i < self.n {
            r[i] = self.buf[(self.head + i) & (self.buf.len - 1)];
            i += 1;
        }
        return r;
    }
}

# 優先度付きキュー。最小ヒープ: 要素のうち `<` で最小の
# ものを取り出す。内部は配列ベースの二分ヒープで、push / pop とも
# O(log n)。順序は要素型の `<`（`__lt__`）で決まるため、int でも
# Pos2（辞書順。同距離なら第2成分の小さい順）でも自作クラスでも
# そのまま使える。Dijkstra の「（距離, 頂点）」が主用途。
# 背後の配列は伸ばすだけで縮めず、論理サイズは _n で持つ（配列に
# 末尾を取り除く操作が無いため）。空の pop / peek は Deque と同じく
# debug ではエラー、submit では未定義（検査しない）
class Heap<T> {
    private _a: [T];
    private _n: int;

    def __init__(self) {
        self._a = [];
        self._n = 0;
    }

    def len(self) -> int {
        return self._n;
    }

    def __bool__(self) -> bool {
        return self._n > 0;
    }

    # 添字 i にある要素を、親より小さい間だけ上に泳がせる。要素の
    # 実体は1回だけ読み、ずらした親を書き戻して最後に置く
    def _sift_up(self, i: int) {
        v = self._a[i];
        while i > 0 {
            p = (i - 1) / 2;
            if v < self._a[p] {
                self._a[i] = self._a[p];
                i = p;
            } else {
                break;
            }
        }
        self._a[i] = v;
    }

    # 添字 i にある要素を、小さい方の子より大きい間だけ下に沈める
    def _sift_down(self, i: int) {
        v = self._a[i];
        while true {
            l = i * 2 + 1;
            if l >= self._n { break; }
            c = l;
            r = l + 1;
            if r < self._n && self._a[r] < self._a[l] { c = r; }
            if self._a[c] < v {
                self._a[i] = self._a[c];
                i = c;
            } else {
                break;
            }
        }
        self._a[i] = v;
    }

    # 矢印演算子 `<-` の実体（dunder プロトコル、Deque と
    # 同じ配線）。`pq <- x` がこの __push_back__、`x <- pq` が
    # __pop_front__ へ書き換えられる。push 系は self を返す
    def __push_back__(self, v: T) -> Heap<T> {
        if self._n == self._a.len {
            self._a.append(v);
        } else {
            self._a[self._n] = v;
        }
        self._n = self._n + 1;
        self._sift_up(self._n - 1);
        return self;
    }

    def __pop_front__(self) -> T {
        r = self._a[0];
        self._n = self._n - 1;
        if self._n > 0 {
            self._a[0] = self._a[self._n];
            self._sift_down(0);
        }
        return r;
    }

    # 公開メソッドは dunder の薄いラッパー（Deque と同じ形）
    def push(self, v: T) {
        self.__push_back__(v);
    }

    def pop(self) -> T {
        return self.__pop_front__();
    }

    # 最小の要素を取り出さずに見る。空なら debug でエラー
    def peek(self) -> T {
        return self._a[0];
    }
}

# セグメント木。区間への二項演算 op と単位元 e で、点更新と
# 区間積をどちらも O(log n) で行う。演算は要素型の dunder では決められ
# ない（同じ int でも和・最小・最大・gcd と変わる）ため、コンストラクタ
# で関数値として受け取る（AtCoder Library と同じ方式）。op には名前付き
# 関数、fn 型の注釈つき変数へ入れたラムダ、または `_1 + _2` のような
# プレースホルダラムダを直接渡せる。本体の型が int と
# 推論できない形（str の連結など）は型変数を決められないため、
# 名前付き関数か注釈つき変数を使うこと。
# 区間は半開区間 [l, r)。添字・区間の範囲外アクセスは他のコンテナと
# 同様に未定義で、検査はしない。実装はボトムアップ（長さを 2 の冪に
# 切り上げ、葉を後半に並べる）
class SegTree<T> {
    public n: int;
    public size: int;
    public d: [T];
    public e: T;
    private op: fn(T, T) -> T;

    def __init__(self, n: int, e: T, op: fn(T, T) -> T) {
        self.n = n;
        self.size = 1;
        while self.size < n { self.size = self.size * 2; }
        self.d = [e; self.size * 2];
        self.e = e;
        self.op = op;
    }

    def __init__(self, a: [T], e: T, op: fn(T, T) -> T) {
        self.n = a.len;
        self.size = 1;
        while self.size < self.n { self.size = self.size * 2; }
        self.d = [e; self.size * 2];
        self.e = e;
        self.op = op;
        i = 0;
        while i < self.n {
            self.d[self.size + i] = a[i];
            i += 1;
        }
        i = self.size - 1;
        while i >= 1 {
            self.d[i] = self.op(self.d[i * 2], self.d[i * 2 + 1]);
            i -= 1;
        }
    }

    def len(self) -> int {
        return self.n;
    }

    def set(self, i: int, x: T) {
        p = i + self.size;
        self.d[p] = x;
        p /= 2;
        while p >= 1 {
            self.d[p] = self.op(self.d[p * 2], self.d[p * 2 + 1]);
            p /= 2;
        }
    }

    def get(self, i: int) -> T {
        return self.d[i + self.size];
    }

    def prod(self, l: int, r: int) -> T {
        sml = self.e;
        smr = self.e;
        l += self.size;
        r += self.size;
        while l < r {
            if l % 2 == 1 {
                sml = self.op(sml, self.d[l]);
                l += 1;
            }
            if r % 2 == 1 {
                r -= 1;
                smr = self.op(self.d[r], smr);
            }
            l /= 2;
            r /= 2;
        }
        return self.op(sml, smr);
    }

    def all_prod(self) -> T {
        return self.d[1];
    }
}

# 遅延セグメント木の「作用」の3点セット。作用の単位元 idf、
# 作用を要素へ適用する mapping、作用同士の合成 composition をまとめた
# もので、LazySegTree のコンストラクタへ1つにまとめて渡す。spell の
# 引数は self を含めて6個までという制限があり、LazySegTree に必要な
# 6点（長さ・単位元・演算・単位元・適用・合成）がそのままでは渡せない
# ため、この形にしている。composition(f, g) は「g を適用した後に f を
# 適用する」合成を返す（AtCoder Library と同じ規約）。mapping(idf, x)
# == x と composition(idf, f) == f の成立が前提。加えて
# composition(f, idf) == f、composition の結合則、そして作用と演算の
# 整合性 mapping(f, op(x, y)) == op(mapping(f, x), mapping(f, y)) が
# 必要。もう1つの前提として、
# mapping(f, x) は作用後のノード値が作用前のノード値 x だけから決まる
# ものでなければならない。例えば区間代入で区間和を取りたい場合は、
# 要素を (合計, 長さ) の組（Pos2 等）で持ち、mapping が長さを使える
# 形にする
class Act<T, F> {
    idf: F;
    mapping: fn(F, T) -> T;
    composition: fn(F, F) -> F;

    def __init__(self, idf: F, mapping: fn(F, T) -> T, composition: fn(F, F) -> F) {
        self.idf = idf;
        self.mapping = mapping;
        self.composition = composition;
    }
}

# 遅延セグメント木。SegTree の演算 op / 単位元 e に加えて、
# 区間への作用を Act<T, F> として受け取る。遅延の押し下げは
# mapping(idf, x) == x の前提のもとで無条件に行う。
# 区間は半開区間 [l, r)。範囲外アクセスは未定義で、検査はしない。
# 実装は SegTree と同じ 2 の冪の配置の上での再帰
class LazySegTree<T, F> {
    public n: int;
    public size: int;
    public d: [T];
    private lz: [F];
    public e: T;
    private op: fn(T, T) -> T;
    private idf: F;
    private mapping: fn(F, T) -> T;
    private composition: fn(F, F) -> F;
    # apply の再帰が引数上限（self 込み6個）に当たるため、問い合わせ
    # 範囲と作用は一時フィールド経由で渡す（再入は想定しない）
    private tmp_l: int;
    private tmp_r: int;
    private tmp_f: F;

    def __init__(self, n: int, e: T, op: fn(T, T) -> T, act: Act<T, F>) {
        self.n = n;
        self.size = 1;
        while self.size < n { self.size = self.size * 2; }
        self.d = [e; self.size * 2];
        self.lz = [act.idf; self.size * 2];
        self.e = e;
        self.op = op;
        self.idf = act.idf;
        self.mapping = act.mapping;
        self.composition = act.composition;
        self.tmp_l = 0;
        self.tmp_r = 0;
        self.tmp_f = act.idf;
    }

    def __init__(self, a: [T], e: T, op: fn(T, T) -> T, act: Act<T, F>) {
        self.n = a.len;
        self.size = 1;
        while self.size < self.n { self.size = self.size * 2; }
        self.d = [e; self.size * 2];
        self.lz = [act.idf; self.size * 2];
        self.e = e;
        self.op = op;
        self.idf = act.idf;
        self.mapping = act.mapping;
        self.composition = act.composition;
        self.tmp_l = 0;
        self.tmp_r = 0;
        self.tmp_f = act.idf;
        i = 0;
        while i < self.n {
            self.d[self.size + i] = a[i];
            i += 1;
        }
        i = self.size - 1;
        while i >= 1 {
            self.d[i] = self.op(self.d[i * 2], self.d[i * 2 + 1]);
            i -= 1;
        }
    }

    def len(self) -> int {
        return self.n;
    }

    # ノード k へ作用 f を適用する（d へ反映し、内部ノードなら遅延にも積む）
    def apply_node(self, k: int, f: F) {
        self.d[k] = self.mapping(f, self.d[k]);
        if k < self.size {
            self.lz[k] = self.composition(f, self.lz[k]);
        }
    }

    # ノード k に積まれた遅延を子へ押し下げて消す
    def push(self, k: int) {
        if k < self.size {
            self.apply_node(k * 2, self.lz[k]);
            self.apply_node(k * 2 + 1, self.lz[k]);
            self.lz[k] = self.idf;
        }
    }

    def set(self, i: int, x: T) {
        self.set_rec(1, 0, self.size, i, x);
    }

    def set_rec(self, k: int, l: int, r: int, i: int, x: T) {
        if r - l == 1 {
            self.d[k] = x;
        } else {
            self.push(k);
            m = (l + r) / 2;
            if i < m {
                self.set_rec(k * 2, l, m, i, x);
            } else {
                self.set_rec(k * 2 + 1, m, r, i, x);
            }
            self.d[k] = self.op(self.d[k * 2], self.d[k * 2 + 1]);
        }
    }

    def get(self, i: int) -> T {
        return self.get_rec(1, 0, self.size, i);
    }

    def get_rec(self, k: int, l: int, r: int, i: int) -> T {
        if r - l == 1 {
            return self.d[k];
        }
        self.push(k);
        m = (l + r) / 2;
        if i < m {
            return self.get_rec(k * 2, l, m, i);
        }
        return self.get_rec(k * 2 + 1, m, r, i);
    }

    def prod(self, l: int, r: int) -> T {
        return self.prod_rec(1, 0, self.size, l, r);
    }

    def prod_rec(self, k: int, l: int, r: int, ql: int, qr: int) -> T {
        if qr <= l || r <= ql {
            return self.e;
        }
        if ql <= l && r <= qr {
            return self.d[k];
        }
        self.push(k);
        m = (l + r) / 2;
        return self.op(self.prod_rec(k * 2, l, m, ql, qr),
                       self.prod_rec(k * 2 + 1, m, r, ql, qr));
    }

    def apply(self, i: int, f: F) {
        self.apply(i, i + 1, f);
    }

    def apply(self, l: int, r: int, f: F) {
        self.tmp_l = l;
        self.tmp_r = r;
        self.tmp_f = f;
        self.apply_rec(1, 0, self.size);
    }

    def apply_rec(self, k: int, l: int, r: int) {
        if self.tmp_r <= l || r <= self.tmp_l {
            # 問い合わせ範囲の外。何もしない
        } else if self.tmp_l <= l && r <= self.tmp_r {
            self.apply_node(k, self.tmp_f);
        } else {
            self.push(k);
            m = (l + r) / 2;
            self.apply_rec(k * 2, l, m);
            self.apply_rec(k * 2 + 1, m, r);
            self.d[k] = self.op(self.d[k * 2], self.d[k * 2 + 1]);
        }
    }

    def all_prod(self) -> T {
        return self.d[1];
    }
}

# 2次元・3次元の座標。N は
# 次元で、成分は x / y（3次元なら z も）。リテラル `{x, y}` / `{x, y, z}`
# は Pos<2> / Pos<3> の構築への糖衣。
# `(...)` はタプル専用。演算は要素ごとで、`__eq__` /
# `__hash__` があるため Dict のキーにも使える。添字 `p[0]` / `p[1]` /
# `p[2]` は x / y / z に対応する。グリッド配列への `a[p]` は、型検査が
# `a[p[0]][p[1]]` へ書き換える。
# `if N == ...` は実体化の時点で決まり、成り立つ側だけが残る
class Pos<N: 2..=3> {
    x: int;
    y: int;
    if N == 3 { z: int; }

    if N == 2 {
        def __init__(self, x: int, y: int) {
            self.x = x;
            self.y = y;
        }
    } else {
        def __init__(self, x: int, y: int, z: int) {
            self.x = x;
            self.y = y;
            self.z = z;
        }
    }

    def __add__(self, o: Pos<N>) -> Pos<N> {
        if N == 2 { return Pos<N>(self.x + o.x, self.y + o.y); }
        else { return Pos<N>(self.x + o.x, self.y + o.y, self.z + o.z); }
    }

    def __sub__(self, o: Pos<N>) -> Pos<N> {
        if N == 2 { return Pos<N>(self.x - o.x, self.y - o.y); }
        else { return Pos<N>(self.x - o.x, self.y - o.y, self.z - o.z); }
    }

    def __mul__(self, n: int) -> Pos<N> {
        if N == 2 { return Pos<N>(self.x * n, self.y * n); }
        else { return Pos<N>(self.x * n, self.y * n, self.z * n); }
    }

    def __eq__(self, o: Pos<N>) -> bool {
        if N == 2 { return self.x == o.x && self.y == o.y; }
        else { return self.x == o.x && self.y == o.y && self.z == o.z; }
    }

    def __ne__(self, o: Pos<N>) -> bool {
        return !(self == o);
    }

    # 辞書順（x、次に y、次に z）。座標のソートや min / max で使う
    def __lt__(self, o: Pos<N>) -> bool {
        if self.x != o.x { return self.x < o.x; }
        if N == 2 { return self.y < o.y; }
        else {
            if self.y != o.y { return self.y < o.y; }
            return self.z < o.z;
        }
    }

    def __le__(self, o: Pos<N>) -> bool {
        return !(o < self);
    }

    # 距離（float が無いので、ユークリッド距離は2乗のまま返す）と
    # マンハッタン距離。引数なしは原点から。あふれは int の演算のまま
    def dist2(self) -> int {
        if N == 2 { return self.x * self.x + self.y * self.y; }
        else { return self.x * self.x + self.y * self.y + self.z * self.z; }
    }

    def dist2(self, o: Pos<N>) -> int {
        dx = self.x - o.x;
        dy = self.y - o.y;
        if N == 2 { return dx * dx + dy * dy; }
        else {
            dz = self.z - o.z;
            return dx * dx + dy * dy + dz * dz;
        }
    }

    def manhattan(self) -> int {
        if N == 2 { return abs(self.x) + abs(self.y); }
        else { return abs(self.x) + abs(self.y) + abs(self.z); }
    }

    def manhattan(self, o: Pos<N>) -> int {
        if N == 2 { return abs(self.x - o.x) + abs(self.y - o.y); }
        else { return abs(self.x - o.x) + abs(self.y - o.y) + abs(self.z - o.z); }
    }

    def __hash__(self) -> int {
        h = 5381;
        h = h * 33 + self.x;
        h = h * 33 + self.y;
        if N == 3 { h = h * 33 + self.z; }
        return h;
    }

    def __getitem__(self, i: int) -> int {
        if i == 0 { return self.x; }
        if N == 2 { return self.y; }
        else {
            if i == 1 { return self.y; }
            return self.z;
        }
    }

    def __str__(self) -> str {
        if N == 2 { return f"{self.x} {self.y}"; }
        else { return f"{self.x} {self.y} {self.z}"; }
    }
}

type Pos2 = Pos<2>;
type Pos3 = Pos<3>;

# グリッド移動の方向定数。第0成分が行方向（下が +）、
# 第1成分が列方向（右が +）。DIR4 は上下左右の4方向、DIR8 は斜めを
# 含む8方向で、どちらも (1, 0) から反時計回り（画面上の見た目）。配列は値意味論（束縛
# のたびにディープコピー）なので、`d = DIR4` のコピーを書き換えても
# 定数そのものは汚れない
DIR4: [Pos2] = [{1, 0}, {0, 1}, {-1, 0}, {0, -1}];
DIR8: [Pos2] = [{1, 0}, {1, 1}, {0, 1}, {-1, 1}, {-1, 0}, {-1, -1}, {0, -1}, {1, -1}];

# 素集合データ構造（Union-Find）。経路圧縮つきの find と
# サイズ基準の union（union by size）で、操作はほぼ定数時間になる
# （アッカーマン関数の逆関数のオーダー）。内部は AtCoder Library と
# 同じく _ps の1本だけで、根の要素には「その集合の要素数の負数」を、
# それ以外の要素には親の添え字を入れる。根判定とサイズ取得が同じ
# 1回の読みで済む。union の返り値は、既に同じ集合だったら true
# （何もしない）、併合したら false で、利用者が手書きしていた版の
# 規約をそのまま引き継ぐ
class DSU {
    private _n: int;
    # 下の _ps は内部用だが、経路の形を組んで find を検査する回帰
    # テストが直接読み書きするため public のままにする
    public _ps: [int];

    def __init__(self, $n: int) {
        self._n = n;
        self._ps = [-1] * n;
    }

    # 根を返す。辿りながら各要素を祖父へ付け替える（経路半減）ため、
    # 木は急速に浅くなる。再帰ではなく反復で書くので、深い木でも
    # スタックはあふれない
    def find(self, $x: int) -> int {
        v = x;
        while true { p = self._ps[v];
            if p < 0 { return v; }
            g = self._ps[p];
            if g < 0 { return p; }
            # 保持している祖父の添え字から探索を続ける
            self._ps[v] = g;
            v = g;
        }
    }

    # x と y の集合を併合する。既に同じ集合なら true を返して何も
    # しない。併合したら false。大きい方の集合の根を残す
    def union(self, $x: int, $y: int) -> bool {
        rx = self.find(x);
        ry = self.find(y);
        if rx == ry { return true; }
        if self._ps[rx] > self._ps[ry] { rx<->ry; }
        self._ps[rx] = self._ps[rx] + self._ps[ry];
        self._ps[ry] = rx;
        return false;
    }

    def same(self, $x: int, $y: int) -> bool {
        return self.find(x) == self.find(y);
    }

    # x の属する集合の要素数
    def size(self, $x: int) -> int {
        return -self._ps[self.find(x)];
    }

    # 全グループを返す。要素を 0..n-1 の順に走査して、最初に現れた
    # 根の順にグループを並べ、各グループの中は要素の昇順になる
    def groups(self) -> [[int]] {
        d: Dict<int, [int]> = Dict(zero_array);
        i = 0;
        while i < self._n {
            d[self.find(i)].append(i);
            i += 1;
        }
        ks = d.keys();
        res: [[int]] = [];
        j = 0;
        while j < ks.len {
            res.append(d[ks[j]]);
            j += 1;
        }
        return res;
    }
}

# 剰余つき累乗（mint99 / mint17 の内部用）。base は
# 0..mod-1 に正規化済みの前提で、二分累乗する。法はどちらも 2^31
# 未満なので、途中の積は 2^62 未満に収まり int からあふれない
def __powmod(base: int, e: int, mod: int) -> int {
    r = 1 % mod;
    b = base;
    while e > 0 {
        if e % 2 == 1 { r = r * b % mod; }
        b = b * b % mod;
        e /= 2;
    }
    return r;
}

# 0 の逆元を取ろうとした・0 で割った場合の実行時エラー。
# 他の実行時エラー（添え字・inf）と同じく、stderr に出して終了する
def __mint_no_inverse() {
    eprint("エラー: 0 の逆元は存在しません");
    exit(1);
}

# 法 998244353 の剰余クラス。値は常に 0..法-1 に正規化
# して持つ。演算は被演算子を書き換えず常に新しい実体を返す（クラス
# は参照型だが、書き換えるメソッドを持たないことで値らしく振る舞
# う）。int との混合演算は両方向とも使える: mint 側は int 引数の
# オーバーロード、int 左辺は class int 側のオーバーロードへ型検査が
# 委ねる。法の違う mint17 との演算は型エラーになる。割り算は逆元
# （フェルマーの小定理。法は素数）との積で、0 で割ると実行時エラー
class mint99 {
    private _v: int;

    def __init__(self, x: int) {
        # spell の % は床剰余なので、負数でも 0..法-1 に
        # 収まる。法以上の値や大きな値もここで正規化される
        self._v = x % 998244353;
    }

    # 中の値（0..法-1）
    def val(self) -> int { return self._v; }

    def __add__(self, o: mint99) -> mint99 { return mint99(self._v + o._v); }
    def __sub__(self, o: mint99) -> mint99 { return mint99(self._v - o._v); }
    def __mul__(self, o: mint99) -> mint99 { return mint99(self._v * o._v); }
    def __div__(self, o: mint99) -> mint99 { return self * o.inv(); }

    def __add__(self, o: int) -> mint99 { return self + mint99(o); }
    def __sub__(self, o: int) -> mint99 { return self - mint99(o); }
    def __mul__(self, o: int) -> mint99 { return self * mint99(o); }
    def __div__(self, o: int) -> mint99 { return self / mint99(o); }

    def __eq__(self, o: mint99) -> bool { return self._v == o._v; }
    def __ne__(self, o: mint99) -> bool { return self._v != o._v; }
    def __eq__(self, o: int) -> bool { return self._v == o % 998244353; }
    def __ne__(self, o: int) -> bool { return self._v != o % 998244353; }

    # 逆元（a^(法-2)。法は素数）。0 の逆元は存在しないので実行時
    # エラーにする
    def inv(self) -> mint99 {
        if self._v == 0 { __mint_no_inverse(); }
        return mint99(__powmod(self._v, 998244353 - 2, 998244353));
    }

    # 累乗。負の指数は逆元の累乗（`__pow__` ディスパッチ）。
    # -n があふれる n = int 最小値でも正しくなるよう、指数は
    # -(n + 1) で回して最後に逆元を1回掛ける
    def __pow__(self, n: int) -> mint99 {
        if n < 0 {
            b = self.inv()._v;
            return mint99(__powmod(b, -(n + 1), 998244353) * b % 998244353);
        }
        return mint99(__powmod(self._v, n, 998244353));
    }

    def __hash__(self) -> int { return self._v; }
    def __bool__(self) -> bool { return self._v != 0; }
    def __str__(self) -> str { return self._v.__str__(); }
}

# 法 1000000007 の剰余クラス。mint99 と法の定数だけが
# 違う同型のクラスで、仕様・注意は mint99 と同じ
class mint17 {
    private _v: int;

    def __init__(self, x: int) {
        self._v = x % 1000000007;
    }

    def val(self) -> int { return self._v; }

    def __add__(self, o: mint17) -> mint17 { return mint17(self._v + o._v); }
    def __sub__(self, o: mint17) -> mint17 { return mint17(self._v - o._v); }
    def __mul__(self, o: mint17) -> mint17 { return mint17(self._v * o._v); }
    def __div__(self, o: mint17) -> mint17 { return self * o.inv(); }

    def __add__(self, o: int) -> mint17 { return self + mint17(o); }
    def __sub__(self, o: int) -> mint17 { return self - mint17(o); }
    def __mul__(self, o: int) -> mint17 { return self * mint17(o); }
    def __div__(self, o: int) -> mint17 { return self / mint17(o); }

    def __eq__(self, o: mint17) -> bool { return self._v == o._v; }
    def __ne__(self, o: mint17) -> bool { return self._v != o._v; }
    def __eq__(self, o: int) -> bool { return self._v == o % 1000000007; }
    def __ne__(self, o: int) -> bool { return self._v != o % 1000000007; }

    def inv(self) -> mint17 {
        if self._v == 0 { __mint_no_inverse(); }
        return mint17(__powmod(self._v, 1000000007 - 2, 1000000007));
    }

    def __pow__(self, n: int) -> mint17 {
        if n < 0 {
            b = self.inv()._v;
            return mint17(__powmod(b, -(n + 1), 1000000007) * b % 1000000007);
        }
        return mint17(__powmod(self._v, n, 1000000007));
    }

    def __hash__(self) -> int { return self._v; }
    def __bool__(self) -> bool { return self._v != 0; }
    def __str__(self) -> str { return self._v.__str__(); }
}

# 有理数（frac の内部用）。int の最大値と最小値。最小値は
# リテラルでは書けない（9223372036854775808 が int に収まらない）
# ため、式で組み立てる
__frac_max = 9223372036854775807;
__frac_min = -9223372036854775807 - 1;

# frac の実行時エラー。他の実行時エラーと同じく、
# stderr に出して終了する
def __frac_zero_denominator() {
    eprint("エラー: 分母が0の分数は作れません");
    exit(1);
}

def __frac_no_inverse() {
    eprint("エラー: 0 の逆元は存在しません");
    exit(1);
}

def __frac_overflow() {
    eprint("エラー: 分数の演算が桁あふれしました");
    exit(1);
}

def __frac_bad_digits() {
    eprint("エラー: decimal の桁数は0以上でなければなりません");
    exit(1);
}

# 桁あふれ検査つきの加減乗。あふれる計算は黙って
# 回り込まず、実行時エラーにする
def __frac_chk_add(a: int, b: int) -> int {
    if b > 0 && a > __frac_max - b { __frac_overflow(); }
    if b < 0 && a < __frac_min - b { __frac_overflow(); }
    return a + b;
}

def __frac_chk_sub(a: int, b: int) -> int {
    if b < 0 && a > __frac_max + b { __frac_overflow(); }
    if b > 0 && a < __frac_min + b { __frac_overflow(); }
    return a - b;
}

def __frac_chk_mul(a: int, b: int) -> int {
    if a == 0 || b == 0 { return 0; }
    # 積が int 最小値の符号反転になる形は、割り戻し検査の前に止める
    if a == -1 && b == __frac_min { __frac_overflow(); }
    if b == -1 && a == __frac_min { __frac_overflow(); }
    r = a * b;
    # あふれた積は割り戻すと相手と一致しない（床除算でも、ずれる
    # 量は1以上になる）
    if r / a != b { __frac_overflow(); }
    return r;
}

def __frac_chk_neg(a: int) -> int {
    if a == __frac_min { __frac_overflow(); }
    return -a;
}

# 最大公約数（frac 内部用）。b > 0 の前提で、a は負でも
# よい（床剰余で 0 <= a % b < b に落ちるため、そのままユークリッド
# 互除法が回る）。結果は正
def __frac_gcd(a: int, b: int) -> int {
    a = a % b;
    while a != 0 {
        t = b % a;
        b = a;
        a = t;
    }
    return b;
}

# 符号つきのまま互除法を回す。床剰余では |a % b| < |b| が
# 成り立つ。int 最小値 % -1 は除算があふれるため、先に 1 を返す。
# 真の gcd が 2^63 のときは int 最小値を返す。frac の構築では
# その値で分子と分母を割って約分できる。
def __gcd_int(a: int, b: int) -> int {
    while b != 0 {
        if b == -1 { return 1; }
        t = a % b;
        a = b;
        b = t;
    }
    if a < 0 && a != __frac_min { return -a; }
    return a;
}

def gcd(a: int, b: int) -> int {
    return __gcd_int(a, b);
}

def lcm(a: int, b: int) -> int {
    if a == 0 || b == 0 { return 0; }
    m = (a / __gcd_int(a, b)) * b;
    if m < 0 { return -m; }
    return m;
}

# 非負の指数の累乗（frac の `__pow__` 内部用）。二分累乗。
# 最後の1回で不要な二乗をしない（結果が収まるのに二乗側だけが
# あふれて誤ってエラーになるのを防ぐ）
def __frac_pow_pos(b: frac, e: int) -> frac {
    r = frac(1);
    while e > 0 {
        if e % 2 == 1 { r = r * b; }
        e = e / 2;
        if e > 0 { b = b * b; }
    }
    return r;
}

# 有理数。分子と分母で持ち、常に既約・分母は正・0 は
# 0/1 に正規化する。演算は被演算子を書き換えず常に新しい実体を
# 返す（mint と同じ方針）。int との混合演算は両方向とも使える:
# frac 側は int 引数のオーバーロード、int 左辺は class int 側の
# オーバーロードへ型検査が委ねる。全ての演算は桁あふれを検査し、
# あふれたら実行時エラーにする（黙って回り込まない）。中間値を
# 小さく保つため、加減は分母の gcd で割ってから、乗算はクロス
# 約分してから計算する。`int / int` は従来どおり整数除算で、
# 分数が欲しいときは `//` 演算子（`frac(x) / frac(y)` と等価）か
# frac への変換を使う
class frac {
    private _num: int;
    private _den: int;

    def __init__(self, n: int) {
        self._num = n;
        self._den = 1;
    }

    def __init__(self, n: int, d: int) {
        if d == 0 { __frac_zero_denominator(); }
        if n == 0 {
            self._num = 0;
            self._den = 1;
            return;
        }
        # 先に約分してから符号を正規化する。符号
        # 反転が先だと、frac(INT_MIN, -2) のように正規形が表現
        # できる形まで INT_MIN の反転で桁あふれエラーになった。
        # 約分後の値への反転は、正規形が表現できない場合にだけ
        # （例: frac(INT_MIN, -1)）正しくエラーになる
        g = __gcd_int(n, d);
        n = n / g;
        d = d / g;
        if d < 0 {
            n = __frac_chk_neg(n);
            d = __frac_chk_neg(d);
        }
        self._num = n;
        self._den = d;
    }

    # frac の frac 化はそのもの（`//` の脱糖が両辺を frac で包む
    # ため、その受け皿でもある）
    def __init__(self, f: frac) {
        self._num = f._num;
        self._den = f._den;
    }

    # 分子と分母（正規化済み）
    def num(self) -> int { return self._num; }
    def den(self) -> int { return self._den; }

    def __add__(self, o: frac) -> frac {
        g = __frac_gcd(self._den, o._den);
        bd = self._den / g;
        od = o._den / g;
        n = __frac_chk_add(__frac_chk_mul(self._num, od),
                           __frac_chk_mul(o._num, bd));
        return frac(n, __frac_chk_mul(self._den, od));
    }

    def __sub__(self, o: frac) -> frac {
        g = __frac_gcd(self._den, o._den);
        bd = self._den / g;
        od = o._den / g;
        n = __frac_chk_sub(__frac_chk_mul(self._num, od),
                           __frac_chk_mul(o._num, bd));
        return frac(n, __frac_chk_mul(self._den, od));
    }

    def __mul__(self, o: frac) -> frac {
        # クロス約分してから掛ける
        g1 = __frac_gcd(self._num, o._den);
        g2 = __frac_gcd(o._num, self._den);
        n = __frac_chk_mul(self._num / g1, o._num / g2);
        d = __frac_chk_mul(self._den / g2, o._den / g1);
        return frac(n, d);
    }

    def __div__(self, o: frac) -> frac { return self * o.inv(); }

    def __add__(self, o: int) -> frac { return self + frac(o); }
    def __sub__(self, o: int) -> frac { return self - frac(o); }
    def __mul__(self, o: int) -> frac { return self * frac(o); }
    def __div__(self, o: int) -> frac { return self / frac(o); }

    def __eq__(self, o: frac) -> bool {
        return self._num == o._num && self._den == o._den;
    }
    def __ne__(self, o: frac) -> bool { return !(self == o); }
    # 通分しての比較。両辺の分母を gcd で割って共通分母に
    # 直し、分子だけを比べる。結果は -1 / 0 / 1
    def __cmp(self, o: frac) -> int {
        g = __frac_gcd(self._den, o._den);
        l = __frac_chk_mul(self._num, o._den / g);
        r = __frac_chk_mul(o._num, self._den / g);
        if l < r { return -1; }
        if l > r { return 1; }
        return 0;
    }
    def __lt__(self, o: frac) -> bool { return self.__cmp(o) < 0; }
    def __le__(self, o: frac) -> bool { return self.__cmp(o) <= 0; }
    def __eq__(self, o: int) -> bool {
        return self._den == 1 && self._num == o;
    }
    def __ne__(self, o: int) -> bool { return !(self == o); }
    def __lt__(self, o: int) -> bool { return self.__cmp(frac(o)) < 0; }
    def __le__(self, o: int) -> bool { return self.__cmp(frac(o)) <= 0; }

    # 逆数。0 の逆元は存在しないので実行時エラーにする
    def inv(self) -> frac {
        if self._num == 0 { __frac_no_inverse(); }
        if self._num > 0 { return frac(self._den, self._num); }
        return frac(__frac_chk_neg(self._den), __frac_chk_neg(self._num));
    }

    # 累乗。指数は int のみ。負の指数は逆数の累乗（
    # `__pow__` ディスパッチ）。-n があふれる n = int 最小値でも
    # 正しくなるよう、指数は -(n + 1) で回して最後に逆数を1回
    # 掛ける（mint と同じ形）
    def __pow__(self, n: int) -> frac {
        if n < 0 {
            b = self.inv();
            return __frac_pow_pos(b, -(n + 1)) * b;
        }
        return __frac_pow_pos(self, n);
    }

    # 小数表記。小数第 k 位までを四捨五入して文字列で
    # 返す。k = 0 なら整数に丸める。符号は分子側に寄せ（分母は
    # 常に正）、丸めは絶対値に対して行う
    def decimal(self, k: int) -> str {
        if k < 0 { __frac_bad_digits(); }
        neg = self._num < 0;
        # 床除算の商と余りから、絶対値の整数部 a と余り rem
        # （0 <= rem < 分母）に直す。符号は最後に付ける（整数部が
        # 0 の負数でも符号が消えないように）
        a = self._num / self._den;
        rem = self._num % self._den;
        if rem == 0 {
            # 割り切れるので値は整数 a そのもの。絶対値への符号
            # 反転を経由しない（a が int 最小値だと -a が回り込み、
            # 符号が二重になる）。小数部は全て
            # 0 で、丸めも起きない
            s0 = a.__str__();
            if k > 0 {
                s0 += ".";
                i0 = 0;
                while i0 < k {
                    s0 += "0";
                    i0 += 1;
                }
            }
            return s0;
        }
        if neg {
            a = -a - 1;
            rem = self._den - rem;
        }
        ds: [int] = [];
        i = 0;
        while i < k {
            rem = __frac_chk_mul(rem, 10);
            ds.append(rem / self._den);
            rem %= self._den;
            i += 1;
        }
        # 四捨五入: 残りの尾が半分以上（rem / 分母 >= 1/2）なら
        # 末尾の桁を繰り上げる
        if rem >= self._den - rem {
            carry = true;
            j = ds.len - 1;
            while j >= 0 && carry {
                if ds[j] == 9 {
                    ds[j] = 0;
                    j -= 1;
                } else {
                    ds[j] = ds[j] + 1;
                    carry = false;
                }
            }
            if carry { a += 1; }
        }
        s = a.__str__();
        if neg { s = "-" + s; }
        if k > 0 {
            s += ".";
            j = 0;
            while j < ds.len {
                s += chr(48 + ds[j]);
                j += 1;
            }
        }
        return s;
    }

    def __hash__(self) -> int {
        h = 5381;
        h = h * 1000000007 + self._num;
        h = h * 1000000007 + self._den;
        return h;
    }
    def __bool__(self) -> bool { return self._num != 0; }
    def __str__(self) -> str {
        if self._den == 1 { return self._num.__str__(); }
        return f"{self._num}/{self._den}";
    }
}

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
def read_ints(n: int) -> [int] {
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
        v = 0;
        while 48 <= c && c <= 57 {
            v = v * 10 + c - 48;
            pos += 1;
            c = __stdin_buf[pos];
        }
        if pos < slen { pos += 1; c = __stdin_buf[pos]; }
        if is_negative { v = -v; }
        a[i] = v;
        i += 1;
    }
    __stdin_pos = pos;
    return a;
}

def read_ints2(h: int, w: int) -> [[int]] {
    a = [[0]; h];
    for i in h { a[i] = read_ints(w); }
    return a;
}

def read_ints_dec(n: int) -> [int] {
    a = read_ints(n);
    for i in n { a[i] -= 1; }
    return a;
}

def read_token() -> str {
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

def read_tokens(n: int) -> [str] {
    if n == 0 { return []; }
    a = [""; n];
    for i in n { a[i] = read_token(); }
    return a;
}

def read_line() -> str {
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

def print_yn(b: bool) {
    if b { print("Yes"); } else { print("No"); }
}

def __count_range(n: int) -> Range {
    if n < 0 { return Range(0, 0, 0); }
    return Range(0, n, 0);
}

def read_int() -> int {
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
        ret = ret * 10 + c - 48;
        pos += 1;
        c = __stdin_buf[pos];
    }
    # 数字の直後の1文字（区切り）も消費する。getchar 実装では終端の
    # 1文字を読み過ぎて捨てていたため、read_line などと混ぜたときの
    # 読み位置を従来と揃える
    if pos < n { pos += 1; }
    __stdin_pos = pos;
    if is_negative {
        ret = -ret;
    }
    return ret;
}

def read_str() -> str {
    if !__stdin_ready { __ensure_stdin(); }
    start = __stdin_pos;
    __stdin_pos = __stdin_len;
    return str(__stdin_buf[start:__stdin_len]);
}

def print_int(n: int) {
    s = n.__str__();
    print_str(s);
}

# アセンブリでは標準 putchar の場合に限り一括出力に置き換える。
def print_str(s: str) {
    for c in s._chars {
        putchar(c);
    }
}

def __println(s: str) {
    print_str(s);
    putchar(10);
}

# int の10進表示の長さ（符号込み）。桁取りは int.__str__
# と同じ形で、負の数でも符号反転せずに数える（最も小さい int でも
# あふれない）
def __int_str_len(n: int) -> int {
    if n == 0 { return 1; }
    c = 1 if n < 0 else 0;
    while n != 0 {
        d = n % 10;
        q = n / 10;
        if n < 0 && d != 0 { q += 1; }
        n = q;
        c += 1;
    }
    return c;
}

# [int] の表示（array.__str__ と同じ「要素間は半角スペース1つ」の
# 形）を、要素ごとの str 実体を作らずに文字配列として組み立てる。
#総長を先に数えて1回だけ確保し、添え字書き込みで
# 埋める
def __int_array_chars(ro a: [int]) -> [char] {
    total = 0;
    for i in a.len {
        if i > 0 { total += 1; }
        total += __int_str_len(a[i]);
    }
    buf: [char] = [0; total];
    pos = 0;
    for i in a.len {
        if i > 0 { buf[pos] = 32; pos += 1; }
        v = a[i];
        vl = __int_str_len(v);
        stop = pos + vl;
        if v == 0 {
            buf[pos] = 48;
        } else {
            if v < 0 { buf[pos] = 45; }
            p = stop;
            while v != 0 {
                d = v % 10;
                q = v / 10;
                if v < 0 && d != 0 { d = 10 - d; q += 1; }
                p -= 1;
                buf[p] = 48 + d;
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

def read_file(path: str) -> FileData {
    chars = __spell_read_file_chars(path._chars);
    # __spell_io_ok は直前の読み書きの結果を返すので、他のプリミティブを
    # 挟まずにここで読む
    ok = __spell_io_ok();
    return FileData(ok, str(chars));
}

# 全部書けて閉じられたら true
def write_file(path: str, text: str) -> bool {
    return __spell_write_file_chars(path._chars, text._chars) == 1;
}

# eprint の実体（print の __println に相当）。文字列化は型検査側で済み、
# ここでは改行を付けて stderr へ出す
def __eprintln(s: str) {
    nl: [char] = [10];
    __spell_stderr_chars(s._chars + nl);
}

# 整数の数学的な切り上げ除算。床商と剰余を使い、加算前のオーバーフローを避ける。
def ceil_div(a: int, b: int) -> int {
    q = a / b;
    if a % b != 0 { return q + 1; }
    return q;
}

# debug では区切り文字まで読み、次の入力を先取りしない。
# 先行空白、終端1文字の消費、EOF での戻り値は一括読みと揃える。
def __debug_read_int() -> int {
    c = __spell_stdin_char();
    while c == 32 || c == 10 || c == 13 || c == 9 {
        c = __spell_stdin_char();
    }
    negative = c == 45;
    if negative { c = __spell_stdin_char(); }
    v = 0;
    while 48 <= c && c <= 57 {
        v = v * 10 + c - 48;
        c = __spell_stdin_char();
    }
    if negative { return -v; }
    return v;
}

def __debug_read_ints(n: int) -> [int] {
    a = [0; n];
    for i in n { a[i] = read_int(); }
    return a;
}

def __debug_read_token() -> str {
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

def __debug_read_line() -> str {
    a: [char] = [];
    c = __spell_stdin_char();
    while c != -1 && c != 10 {
        a.append(c);
        c = __spell_stdin_char();
    }
    return str(a);
}

# 残り全体を返す read_str の終端は EOF。
def __debug_read_str() -> str {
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
