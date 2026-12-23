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

def zero_mint99() -> mint99 { return mint99(0); }
def zero_mint17() -> mint17 { return mint17(0); }
def zero_frac() -> frac { return frac(0); }
# 配列型のゼロ値（新しい空配列）。要素型は呼び出し側の文脈で決まるため、
# 戻り値の注釈は付けず、空リテラルから推論される「要素型不明」のままにする

def ceil_div(a: int, b: int) -> int {
    q = a / b;
    if a % b != 0 { return q + 1; }
    return q;
}

# debug では区切り文字まで読み、次の入力を先取りしない。
# 先行空白、終端1文字の消費、EOF での戻り値は一括読みと揃える。
