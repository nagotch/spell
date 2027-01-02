#[lang("segtree")]
class SegTree<T> {
    private n: int;
    private size: int;
    private d: [T];
    # e（単位元）は内部用だが、メモリ検査の回帰テストが直接読むため public のままにする
    public e: T;
    private op: fn(T, T) -> T;

    def __init__(self, n: int, e: T, op: fn(T, T) -> T) {
        self.n = n;
        sz = 1;
        while sz < n { sz = sz * 2; }
        self.size = sz;
        self.d = [e; sz * 2];
        self.e = e;
        self.op = op;
    }

    def __init__(self, a: [T], e: T, op: fn(T, T) -> T) {
        n = a.len;
        self.n = n;
        sz = 1;
        while sz < n { sz = sz * 2; }
        self.size = sz;
        self.d = [e; sz * 2];
        self.e = e;
        self.op = op;
        i = 0;
        while i < n {
            self.d[sz + i] = a[i];
            i += 1;
        }
        i = sz - 1;
        while i >= 1 {
            c = i * 2;
            self.d[i] = self.op(self.d[c], self.d[c + 1]);
            i -= 1;
        }
    }

    #[property]
    #[doc("要素数を返す。")]
    def len(ro self) -> int {
        return self.n;
    }

    #[doc("位置 i の値を x に置き換える。")]
    def set(self, i: int, x: T) {
        p = i + self.size;
        self.d[p] = x;
        p /= 2;
        while p >= 1 {
            c = p * 2;
            self.d[p] = self.op(self.d[c], self.d[c + 1]);
            p /= 2;
        }
    }

    #[doc("位置 i の要素を返す。")]
    def get(ro self, i: int) -> T {
        return self.d[i + self.size];
    }

    # `__at__` は葉を直接書き換えて親の更新を飛ばすので付けない。
    # 複合代入や chmin は、読み出して `__setitem__` へ書き戻す
    #[doc("t[i] で位置 i の要素を返す。get(i) と同じ。O(1)。")]
    def __getitem__(ro self, i: int) -> T {
        return self.get(i);
    }

    #[doc("t[i] = x で位置 i の値を x に置き換える。set(i, x) と同じ。O(log n)。")]
    def __setitem__(self, i: int, x: T) {
        self.set(i, x);
    }

    #[doc("半開区間 [l, r) の要素を結合する。空区間では単位元を返す。")]
    def prod(ro self, l: int, r: int) -> T {
        l := l;
        r := r;
        sml = self.e;
        smr = self.e;
        sz = self.size;
        l += sz;
        r += sz;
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

    #[property]
    #[doc("全区間の積を返す。")]
    def all_prod(ro self) -> T {
        return self.d[1];
    }

    # pred(prod(l, r)) が真になる最大の r を返す（AtCoder Library と同じ）。
    # pred(e) は真で、区間を右へ伸ばすと真から偽へ一度だけ変わる前提。
    # O(log n)
    #[doc("pred(prod(l, r)) が真になる最大の r を木の上の二分探索で返す。O(log n)。")]
    def max_right(ro self, l: int, pred: fn(T) -> bool) -> int {
        l := l;
        n = self.n;
        if l == n { return n; }
        sz = self.size;
        k = l + sz;
        sm = self.e;
        while true {
            while k % 2 == 0 { k /= 2; }
            t = self.op(sm, self.d[k]);
            if !pred(t) {
                # この節の中に境目があるので、葉まで降りる
                while k < sz {
                    k *= 2;
                    u = self.op(sm, self.d[k]);
                    if pred(u) {
                        sm = u;
                        k += 1;
                    }
                }
                return k - sz;
            }
            sm = t;
            k += 1;
            if (k & -k) == k { break; }
        }
        return n;
    }

    # pred(prod(l, r)) が真になる最小の l を返す（AtCoder Library と同じ）。
    # pred(e) は真で、区間を左へ伸ばすと真から偽へ一度だけ変わる前提。
    # O(log n)
    #[doc("pred(prod(l, r)) が真になる最小の l を木の上の二分探索で返す。O(log n)。")]
    def min_left(ro self, r: int, pred: fn(T) -> bool) -> int {
        r := r;
        if r == 0 { return 0; }
        sz = self.size;
        k = r + sz;
        sm = self.e;
        while true {
            k -= 1;
            while k > 1 && k % 2 == 1 { k /= 2; }
            t = self.op(self.d[k], sm);
            if !pred(t) {
                while k < sz {
                    k = k * 2 + 1;
                    u = self.op(self.d[k], sm);
                    if pred(u) {
                        sm = u;
                        k -= 1;
                    }
                }
                return k + 1 - sz;
            }
            sm = t;
            if (k & -k) == k { break; }
        }
        return 0;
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
# 遅延セグメント木。SegTree の演算 op / 単位元 e に加えて、
# 作用の単位元・適用・合成を直接受け取る。遅延の押し下げは
# mapping(idf, x) == x の前提のもとで無条件に行う。
# 区間は半開区間 [l, r)。範囲外アクセスは未定義で、検査はしない。
# 実装は SegTree と同じ 2 の冪の配置の上での再帰
#[lang("lazy_segtree")]
class LazySegTree<T, F> {
    private n: int;
    private size: int;
    private d: [T];
    private lz: [F];
    # e は SegTree と同じ理由で public のまま
    public e: T;
    private op: fn(T, T) -> T;
    private idf: F;
    private mapping: fn(F, T) -> T;
    private composition: fn(F, F) -> F;
    # 問い合わせ範囲と作用は、再帰のたびに引数で運ばないように
    # 一時フィールド経由で渡す（再入は想定しない）
    private tmp_l: int;
    private tmp_r: int;
    private tmp_f: F;

    def __init__(self, n: int, e: T, op: fn(T, T) -> T, idf: F,
            mapping: fn(F, T) -> T, composition: fn(F, F) -> F) {
        self.n = n;
        sz = 1;
        while sz < n { sz = sz * 2; }
        self.size = sz;
        self.d = [e; sz * 2];
        self.lz = [idf; sz * 2];
        self.e = e;
        self.op = op;
        self.idf = idf;
        self.mapping = mapping;
        self.composition = composition;
        self.tmp_l = 0;
        self.tmp_r = 0;
        self.tmp_f = idf;
    }

    def __init__(self, a: [T], e: T, op: fn(T, T) -> T, idf: F,
            mapping: fn(F, T) -> T, composition: fn(F, F) -> F) {
        n = a.len;
        self.n = n;
        sz = 1;
        while sz < n { sz = sz * 2; }
        self.size = sz;
        self.d = [e; sz * 2];
        self.lz = [idf; sz * 2];
        self.e = e;
        self.op = op;
        self.idf = idf;
        self.mapping = mapping;
        self.composition = composition;
        self.tmp_l = 0;
        self.tmp_r = 0;
        self.tmp_f = idf;
        i = 0;
        while i < n {
            self.d[sz + i] = a[i];
            i += 1;
        }
        i = sz - 1;
        while i >= 1 {
            c = i * 2;
            self.d[i] = self.op(self.d[c], self.d[c + 1]);
            i -= 1;
        }
    }

    #[property]
    #[doc("要素数を返す。")]
    def len(ro self) -> int {
        return self.n;
    }

    # ノード k へ作用 f を適用する（d へ反映し、内部ノードなら遅延にも積む）
    def __apply_node(self, k: int, f: F) {
        self.d[k] = self.mapping(f, self.d[k]);
        if k < self.size {
            self.lz[k] = self.composition(f, self.lz[k]);
        }
    }

    # ノード k に積まれた遅延を子へ押し下げて消す
    def __push(self, k: int) {
        if k < self.size {
            f = self.lz[k];
            c = k * 2;
            self.__apply_node(c, f);
            self.__apply_node(c + 1, f);
            self.lz[k] = self.idf;
        }
    }

    #[doc("位置 i の要素を x に置き換える。")]
    def set(self, i: int, x: T) {
        self.__set_rec(1, 0, self.size, i, x);
    }

    def __set_rec(self, k: int, l: int, r: int, i: int, x: T) {
        if r - l == 1 {
            self.d[k] = x;
        } else {
            self.__push(k);
            m = (l + r) / 2;
            c = k * 2;
            if i < m {
                self.__set_rec(c, l, m, i, x);
            } else {
                self.__set_rec(c + 1, m, r, i, x);
            }
            self.d[k] = self.op(self.d[c], self.d[c + 1]);
        }
    }

    #[doc("位置 i の要素を返す。")]
    def get(self, i: int) -> T {
        return self.__get_rec(1, 0, self.size, i);
    }

    def __get_rec(self, k: int, l: int, r: int, i: int) -> T {
        if r - l == 1 {
            return self.d[k];
        }
        self.__push(k);
        m = (l + r) / 2;
        if i < m {
            return self.__get_rec(k * 2, l, m, i);
        }
        return self.__get_rec(k * 2 + 1, m, r, i);
    }

    #[doc("半開区間 [l, r) の積を返す。空区間は e。")]
    def prod(self, l: int, r: int) -> T {
        return self.__prod_rec(1, 0, self.size, l, r);
    }

    def __prod_rec(self, k: int, l: int, r: int, ql: int, qr: int) -> T {
        if qr <= l || r <= ql {
            return self.e;
        }
        if ql <= l && r <= qr {
            return self.d[k];
        }
        self.__push(k);
        m = (l + r) / 2;
        c = k * 2;
        return self.op(self.__prod_rec(c, l, m, ql, qr),
                       self.__prod_rec(c + 1, m, r, ql, qr));
    }

    #[doc("位置 i の1点へ作用 f を適用する。")]
    def apply(self, i: int, f: F) {
        self.apply(i, i + 1, f);
    }

    #[doc("半開区間 [l, r) へ作用 f を適用する。")]
    def apply(self, l: int, r: int, f: F) {
        self.tmp_l = l;
        self.tmp_r = r;
        self.tmp_f = f;
        self.__apply_rec(1, 0, self.size);
    }

    def __apply_rec(self, k: int, l: int, r: int) {
        tl = self.tmp_l;
        tr = self.tmp_r;
        if tr <= l || r <= tl {
            # 問い合わせ範囲の外。何もしない
        } else if tl <= l && r <= tr {
            self.__apply_node(k, self.tmp_f);
        } else {
            self.__push(k);
            m = (l + r) / 2;
            c = k * 2;
            self.__apply_rec(c, l, m);
            self.__apply_rec(c + 1, m, r);
            self.d[k] = self.op(self.d[c], self.d[c + 1]);
        }
    }

    #[property]
    #[doc("全区間の積を返す。")]
    def all_prod(ro self) -> T {
        return self.d[1];
    }
}

# Segment Tree Beats（Ji Driver）。int の区間 chmin / chmax / add / assign と
# 区間の sum / min / max を 1 つの型で扱う。chmin / chmax は区間和の変化が
# ノードの要約から決まらず LazySegTree の作用にできないので、専用の型にする。
# 区間は半開区間 [l, r) で、添え字の範囲からはみ出した部分は無視する。
#
# ノードは d の 8 語で、先頭の添え字 p から順に
#   p+0 max1  最大値          p+3 min1  最小値
#   p+1 max2  2 番目の最大値  p+4 min2  2 番目の最小値
#   p+2 maxc  最大値の個数    p+5 minc  最小値の個数
#   p+6 sum   区間和（2^64 を法とする。和が int に収まれば正しい値になる）
#   p+7 lazy  子へ未適用の加算
# 並びは行きがけ順で、区間 [l, r) のノード p の左の子は p + 8、右の子は
# p + 16 * (m - l)（m は中点）。ノードは 2n - 1 個で済む。
#
# max1 == min1（全要素が同じ値）のノードは、子の内容を古いままにして、押し下げで
# 上書きする。区間代入はこの状態を作るだけなので、代入用の遅延は持たない。
# このノードの max2 は INT_MIN、min2 は INT_MAX の番兵で、加算してはならない。
# 2 番目の値があるかは番兵との比較ではなく max1 != min1 で判定するので、
# 要素には int の全範囲を使える。
#
# 全要素が同じでないノードの遅延は「lazy を加算し、max1 で chmin、min1 で
# chmax」の順に子へ適用する
#[lang("segtree_beats")]
class SegTreeBeats {
    private n: int;
    private d: [int];

    def __init__(self, n: int) {
        self.n = max(n, 0);
        if n > 0 {
            # 全要素 0 は、全要素が同じ根を作れば足りる
            self.d = [0; 16 * n - 8];
            self.__fill(0, n, 0);
        } else {
            self.d = [INT_MIN, INT_MIN, 0, INT_MAX, INT_MAX, 0, 0, 0];
        }
    }

    def __init__(self, ro a: [int]) {
        n = a.len;
        self.n = n;
        if n > 0 {
            self.d = [0; 16 * n - 8];
            self.__build(a, 0, 0, n);
        } else {
            self.d = [INT_MIN, INT_MIN, 0, INT_MAX, INT_MAX, 0, 0, 0];
        }
    }

    #[unchecked]
    def __build(self, ro a: [int], p: int, l: int, r: int) {
        if r - l == 1 {
            self.__fill(p, 1, a[l]);
            return;
        }
        m = (l + r) >> 1;
        lc = p + 8;
        rc = p + ((m - l) << 4);
        self.__build(a, lc, l, m);
        self.__build(a, rc, m, r);
        self.__pull(p, lc, rc);
    }

    # 長さ len のノード p の全要素を x にする
    #[unchecked]
    def __fill(self, p: int, len: int, x: int) {
        self.d[p] = x;
        self.d[p + 1] = INT_MIN;
        self.d[p + 2] = len;
        self.d[p + 3] = x;
        self.d[p + 4] = INT_MAX;
        self.d[p + 5] = len;
        self.d[p + 6] = x *% len;
        self.d[p + 7] = 0;
    }

    # 長さ len のノード p の全要素に x を足す
    #[unchecked]
    def __add_node(self, p: int, len: int, x: int) {
        top = self.d[p];
        bottom = self.d[p + 3];
        self.d[p] = top + x;
        self.d[p + 3] = bottom + x;
        self.d[p + 6] = self.d[p + 6] +% x *% len;
        if top != bottom {
            self.d[p + 1] = self.d[p + 1] + x;
            self.d[p + 4] = self.d[p + 4] + x;
            self.d[p + 7] = self.d[p + 7] + x;
        }
    }

    # ノード p の最大値を x に下げる。x < max1 で、x が 2 番目の最大値より
    # 大きいか、全要素が同じであること
    #[unchecked]
    def __lower_max(self, p: int, x: int) {
        top = self.d[p];
        self.d[p + 6] = self.d[p + 6] -% (top -% x) *% self.d[p + 2];
        # 値が 1 種類か 2 種類なら、最大値は最小値の側にも現れる
        if self.d[p + 3] == top {
            self.d[p + 3] = x;
        } elif self.d[p + 4] == top {
            self.d[p + 4] = x;
        }
        self.d[p] = x;
    }

    # ノード p の最小値を x に上げる。__lower_max の逆向き
    #[unchecked]
    def __raise_min(self, p: int, x: int) {
        bottom = self.d[p + 3];
        self.d[p + 6] = self.d[p + 6] +% (x -% bottom) *% self.d[p + 5];
        if self.d[p] == bottom {
            self.d[p] = x;
        } elif self.d[p + 1] == bottom {
            self.d[p + 1] = x;
        }
        self.d[p + 3] = x;
    }

    # ノード p の遅延を子 lc（長さ llen）と rc（長さ rlen）へ押し下げる
    #[unchecked]
    def __push(self, p: int, lc: int, rc: int, llen: int, rlen: int) {
        top = self.d[p];
        bottom = self.d[p + 3];
        if top == bottom {
            self.__fill(lc, llen, top);
            self.__fill(rc, rlen, top);
            return;
        }
        lazy = self.d[p + 7];
        if lazy != 0 {
            self.__add_node(lc, llen, lazy);
            self.__add_node(rc, rlen, lazy);
            self.d[p + 7] = 0;
        }
        if self.d[lc] > top { self.__lower_max(lc, top); }
        if self.d[lc + 3] < bottom { self.__raise_min(lc, bottom); }
        if self.d[rc] > top { self.__lower_max(rc, top); }
        if self.d[rc + 3] < bottom { self.__raise_min(rc, bottom); }
    }

    # 子 lc / rc の内容からノード p を作り直す
    #[unchecked]
    def __pull(self, p: int, lc: int, rc: int) {
        a = self.d[lc];
        b = self.d[rc];
        if a == b {
            self.d[p] = a;
            self.d[p + 1] = max(self.d[lc + 1], self.d[rc + 1]);
            self.d[p + 2] = self.d[lc + 2] + self.d[rc + 2];
        } elif a > b {
            self.d[p] = a;
            self.d[p + 1] = max(self.d[lc + 1], b);
            self.d[p + 2] = self.d[lc + 2];
        } else {
            self.d[p] = b;
            self.d[p + 1] = max(a, self.d[rc + 1]);
            self.d[p + 2] = self.d[rc + 2];
        }
        a = self.d[lc + 3];
        b = self.d[rc + 3];
        if a == b {
            self.d[p + 3] = a;
            self.d[p + 4] = min(self.d[lc + 4], self.d[rc + 4]);
            self.d[p + 5] = self.d[lc + 5] + self.d[rc + 5];
        } elif a < b {
            self.d[p + 3] = a;
            self.d[p + 4] = min(self.d[lc + 4], b);
            self.d[p + 5] = self.d[lc + 5];
        } else {
            self.d[p + 3] = b;
            self.d[p + 4] = min(a, self.d[rc + 4]);
            self.d[p + 5] = self.d[rc + 5];
        }
        self.d[p + 6] = self.d[lc + 6] +% self.d[rc + 6];
    }

    # 以下の __*_rec は、[ql, qr) がノードの区間 [l, r) と交わるときだけ呼ぶ

    #[unchecked]
    def __chmin_rec(self, p: int, l: int, r: int, ql: int, qr: int, x: int) {
        top = self.d[p];
        if top <= x { return; }
        if ql <= l && r <= qr && (top == self.d[p + 3] || self.d[p + 1] < x) {
            self.__lower_max(p, x);
            return;
        }
        m = (l + r) >> 1;
        lc = p + 8;
        rc = p + ((m - l) << 4);
        self.__push(p, lc, rc, m - l, r - m);
        if ql < m { self.__chmin_rec(lc, l, m, ql, qr, x); }
        if m < qr { self.__chmin_rec(rc, m, r, ql, qr, x); }
        self.__pull(p, lc, rc);
    }

    #[unchecked]
    def __chmax_rec(self, p: int, l: int, r: int, ql: int, qr: int, x: int) {
        bottom = self.d[p + 3];
        if bottom >= x { return; }
        if ql <= l && r <= qr && (bottom == self.d[p] || self.d[p + 4] > x) {
            self.__raise_min(p, x);
            return;
        }
        m = (l + r) >> 1;
        lc = p + 8;
        rc = p + ((m - l) << 4);
        self.__push(p, lc, rc, m - l, r - m);
        if ql < m { self.__chmax_rec(lc, l, m, ql, qr, x); }
        if m < qr { self.__chmax_rec(rc, m, r, ql, qr, x); }
        self.__pull(p, lc, rc);
    }

    #[unchecked]
    def __add_rec(self, p: int, l: int, r: int, ql: int, qr: int, x: int) {
        if ql <= l && r <= qr {
            self.__add_node(p, r - l, x);
            return;
        }
        m = (l + r) >> 1;
        lc = p + 8;
        rc = p + ((m - l) << 4);
        self.__push(p, lc, rc, m - l, r - m);
        if ql < m { self.__add_rec(lc, l, m, ql, qr, x); }
        if m < qr { self.__add_rec(rc, m, r, ql, qr, x); }
        self.__pull(p, lc, rc);
    }

    #[unchecked]
    def __assign_rec(self, p: int, l: int, r: int, ql: int, qr: int, x: int) {
        if ql <= l && r <= qr {
            self.__fill(p, r - l, x);
            return;
        }
        m = (l + r) >> 1;
        lc = p + 8;
        rc = p + ((m - l) << 4);
        self.__push(p, lc, rc, m - l, r - m);
        if ql < m { self.__assign_rec(lc, l, m, ql, qr, x); }
        if m < qr { self.__assign_rec(rc, m, r, ql, qr, x); }
        self.__pull(p, lc, rc);
    }

    # sum / min / max は、全要素が同じノードでは子へ降りずに答える

    #[unchecked]
    def __sum_rec(self, p: int, l: int, r: int, ql: int, qr: int) -> int {
        if ql <= l && r <= qr { return self.d[p + 6]; }
        top = self.d[p];
        if top == self.d[p + 3] { return top *% (min(r, qr) - max(l, ql)); }
        m = (l + r) >> 1;
        lc = p + 8;
        rc = p + ((m - l) << 4);
        self.__push(p, lc, rc, m - l, r - m);
        res = 0;
        if ql < m { res = self.__sum_rec(lc, l, m, ql, qr); }
        if m < qr { res = res +% self.__sum_rec(rc, m, r, ql, qr); }
        return res;
    }

    #[unchecked]
    def __min_rec(self, p: int, l: int, r: int, ql: int, qr: int) -> int {
        bottom = self.d[p + 3];
        if (ql <= l && r <= qr) || bottom == self.d[p] { return bottom; }
        m = (l + r) >> 1;
        lc = p + 8;
        rc = p + ((m - l) << 4);
        self.__push(p, lc, rc, m - l, r - m);
        res = INT_MAX;
        if ql < m { res = self.__min_rec(lc, l, m, ql, qr); }
        if m < qr { res = min(res, self.__min_rec(rc, m, r, ql, qr)); }
        return res;
    }

    #[unchecked]
    def __max_rec(self, p: int, l: int, r: int, ql: int, qr: int) -> int {
        top = self.d[p];
        if (ql <= l && r <= qr) || top == self.d[p + 3] { return top; }
        m = (l + r) >> 1;
        lc = p + 8;
        rc = p + ((m - l) << 4);
        self.__push(p, lc, rc, m - l, r - m);
        res = INT_MIN;
        if ql < m { res = self.__max_rec(lc, l, m, ql, qr); }
        if m < qr { res = max(res, self.__max_rec(rc, m, r, ql, qr)); }
        return res;
    }

    # 遅延を押し下げず、葉から根へ戻りながら適用する。書き換えないので ro で読める
    #[unchecked]
    def __get_rec(ro self, p: int, l: int, r: int, i: int) -> int {
        top = self.d[p];
        bottom = self.d[p + 3];
        if top == bottom { return top; }
        m = (l + r) >> 1;
        v = 0;
        if i < m {
            v = self.__get_rec(p + 8, l, m, i);
        } else {
            v = self.__get_rec(p + ((m - l) << 4), m, r, i);
        }
        return max(min(v + self.d[p + 7], top), bottom);
    }

    def __check_index(ro self, i: int) {
        if i < 0 || i >= self.n { __beats_index_error(); }
    }

    #[property]
    #[doc("要素数を返す。")]
    def len(ro self) -> int {
        return self.n;
    }

    #[doc("半開区間 [l, r) の各要素を min(要素, x) にする。")]
    def chmin(self, l: int, r: int, x: int) {
        lo = max(l, 0);
        hi = min(r, self.n);
        if lo < hi { self.__chmin_rec(0, 0, self.n, lo, hi, x); }
    }

    #[doc("範囲 r（l..r または l..=r）の各要素を min(要素, x) にする。")]
    def chmin(self, r: Range, x: int) {
        self.chmin(r.lo, r.hi + r.incl, x);
    }

    #[doc("半開区間 [l, r) の各要素を max(要素, x) にする。")]
    def chmax(self, l: int, r: int, x: int) {
        lo = max(l, 0);
        hi = min(r, self.n);
        if lo < hi { self.__chmax_rec(0, 0, self.n, lo, hi, x); }
    }

    #[doc("範囲 r（l..r または l..=r）の各要素を max(要素, x) にする。")]
    def chmax(self, r: Range, x: int) {
        self.chmax(r.lo, r.hi + r.incl, x);
    }

    #[doc("半開区間 [l, r) の各要素に x を足す。")]
    def add(self, l: int, r: int, x: int) {
        lo = max(l, 0);
        hi = min(r, self.n);
        if lo < hi { self.__add_rec(0, 0, self.n, lo, hi, x); }
    }

    #[doc("範囲 r（l..r または l..=r）の各要素に x を足す。")]
    def add(self, r: Range, x: int) {
        self.add(r.lo, r.hi + r.incl, x);
    }

    #[doc("半開区間 [l, r) の各要素を x にする。")]
    def assign(self, l: int, r: int, x: int) {
        lo = max(l, 0);
        hi = min(r, self.n);
        if lo < hi { self.__assign_rec(0, 0, self.n, lo, hi, x); }
    }

    #[doc("範囲 r（l..r または l..=r）の各要素を x にする。")]
    def assign(self, r: Range, x: int) {
        self.assign(r.lo, r.hi + r.incl, x);
    }

    #[doc("半開区間 [l, r) の和を返す。空区間は 0。")]
    def sum(self, l: int, r: int) -> int {
        lo = max(l, 0);
        hi = min(r, self.n);
        if lo >= hi { return 0; }
        return self.__sum_rec(0, 0, self.n, lo, hi);
    }

    #[doc("範囲 r（l..r または l..=r）の和を返す。空区間は 0。")]
    def sum(self, r: Range) -> int {
        return self.sum(r.lo, r.hi + r.incl);
    }

    #[doc("半開区間 [l, r) の最小値を返す。空区間は INT_MAX。")]
    def min(self, l: int, r: int) -> int {
        lo = max(l, 0);
        hi = min(r, self.n);
        if lo >= hi { return INT_MAX; }
        return self.__min_rec(0, 0, self.n, lo, hi);
    }

    #[doc("範囲 r（l..r または l..=r）の最小値を返す。空区間は INT_MAX。")]
    def min(self, r: Range) -> int {
        return self.min(r.lo, r.hi + r.incl);
    }

    #[doc("半開区間 [l, r) の最大値を返す。空区間は INT_MIN。")]
    def max(self, l: int, r: int) -> int {
        lo = max(l, 0);
        hi = min(r, self.n);
        if lo >= hi { return INT_MIN; }
        return self.__max_rec(0, 0, self.n, lo, hi);
    }

    #[doc("範囲 r（l..r または l..=r）の最大値を返す。空区間は INT_MIN。")]
    def max(self, r: Range) -> int {
        return self.max(r.lo, r.hi + r.incl);
    }

    #[property]
    #[doc("全要素の和を返す。要素が無ければ 0。")]
    def all_sum(ro self) -> int {
        return self.d[6];
    }

    #[property]
    #[doc("全要素の最小値を返す。要素が無ければ INT_MAX。")]
    def all_min(ro self) -> int {
        return self.d[3];
    }

    #[property]
    #[doc("全要素の最大値を返す。要素が無ければ INT_MIN。")]
    def all_max(ro self) -> int {
        return self.d[0];
    }

    #[doc("位置 i の要素を返す。範囲外は実行時エラー。")]
    def get(ro self, i: int) -> int {
        self.__check_index(i);
        return self.__get_rec(0, 0, self.n, i);
    }

    #[doc("位置 i の値を x に置き換える。範囲外は実行時エラー。")]
    def set(self, i: int, x: int) {
        self.__check_index(i);
        self.__assign_rec(0, 0, self.n, i, i + 1, x);
    }

    #[doc("t[i] で位置 i の要素を返す。get(i) と同じ。O(log n)。")]
    def __getitem__(ro self, i: int) -> int {
        return self.get(i);
    }

    #[doc("t[i] = x で位置 i の値を x に置き換える。set(i, x) と同じ。O(log n)。")]
    def __setitem__(self, i: int, x: int) {
        self.set(i, x);
    }
}

def __beats_index_error() -> int {
    __spell_stderr_chars("エラー: SegTreeBeats の添え字が範囲外です\n"._chars);
    exit(1);
    return 0;
}

# 2次元・3次元の座標。N は
# 次元で、成分は x / y（3次元なら z も）。リテラル `{x, y}` / `{x, y, z}`
# は Pos<2> / Pos<3> の構築への糖衣。
# `(...)` はタプル専用。演算は要素ごとで、`__eq__` /
# `__hash__` があるため Dict のキーにも使える。添字 `p[0]` / `p[1]` /
# `p[2]` は x / y / z に対応する。グリッド配列への `a[p]` は、型検査が
# `a[p[0]][p[1]]` へ書き換える。
# `if N == ...` は実体化の時点で決まり、成り立つ側だけが残る

#[lang("dsu")]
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
    #[doc("x が属する集合の代表元を返す。探索経路を短縮する。")]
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

    # x と y の集合を併合して true を返す。既に同じ集合なら何も
    # せず false。大きい方の集合の根を残す
    #[doc("x と y の集合を併合する。併合したときは true、同じ集合なら false を返す。")]
    def merge(self, $x: int, $y: int) -> bool {
        rx = self.find(x);
        ry = self.find(y);
        if rx == ry { return false; }
        sx = self._ps[rx];
        sy = self._ps[ry];
        if sx > sy { rx<->ry; }
        self._ps[rx] = sx + sy;
        self._ps[ry] = rx;
        return true;
    }

    #[doc("x と y が同じ集合に属するかを返す。")]
    def same(self, $x: int, $y: int) -> bool {
        return self.find(x) == self.find(y);
    }

    # x の属する集合の要素数
    #[doc("x が属する集合の要素数を返す。")]
    def size(self, $x: int) -> int {
        return -self._ps[self.find(x)];
    }

    # 全グループを返す。要素を 0..n-1 の順に走査して、最初に現れた
    # 根の順にグループを並べ、各グループの中は要素の昇順になる
    #[doc("全グループを返す。各グループ内は昇順で、グループは最初に現れた根の順。")]
    def groups(self) -> [[int]] {
        res: [[int]] = [];
        n = self._n;
        gid = [-1] * n;
        i = 0;
        while i < n {
            r = self.find(i);
            g = gid[r];
            if g < 0 {
                g = res.len;
                gid[r] = g;
                res.append([i]);
            } else {
                res[g].append(i);
            }
            i += 1;
        }
        return res;
    }
}

# 座標圧縮の対応表。登録した異なる値を昇順の配列で持ち、値→番号は二分探索、
# 番号→値は添字で引く。要素型に `__lt__` と `__eq__` が必要。
# `add` / `add_all` で値を足したあとは `build()` まで問い合わせできない
# （古い表を黙って引かないよう、実行時エラーにする）
#[lang("compress")]
value class Compress<T> {
    private _vals: [T];
    private _dirty: bool;

    def __init__(self) {
        self._vals = [];
        self._dirty = false;
    }

    def __init__(self, ro xs: [T]) {
        self._vals = xs;
        self._dirty = true;
        self.build();
    }

    #[doc("値 x を登録する。問い合わせの前に build() が必要。")]
    def add(self, x: T) {
        self._vals.append(x);
        self._dirty = true;
    }

    #[doc("配列 xs の値をすべて登録する。問い合わせの前に build() が必要。")]
    def add_all(self, ro xs: [T]) {
        for i in xs.len { self._vals.append(xs[i]); }
        self._dirty = true;
    }

    #[doc("登録した値を昇順に並べて重複を除き、問い合わせできる状態にする。")]
    def build(self) {
        if !self._dirty { return; }
        self._vals.sort();
        self._vals.__unique_sorted();
        self._dirty = false;
    }

    def __check_built(ro self) {
        if self._dirty { __compress_not_built(); }
    }

    #[property]
    #[doc("異なる値の個数を返す。")]
    def len(ro self) -> int {
        self.__check_built();
        return self._vals.len;
    }

    #[property]
    #[doc("異なる値を昇順に並べた配列のコピーを返す。")]
    def vals(ro self) -> [T] {
        self.__check_built();
        return self._vals;
    }

    # 表示と比較は、昇順の値の並びで行う
    def __str__(ro self) -> str {
        self.__check_built();
        return self._vals.__str__();
    }

    #[doc("番号 i の値を返す。")]
    def val(ro self, i: int) -> T {
        self.__check_built();
        return self._vals[i];
    }

    def __getitem__(ro self, i: int) -> T {
        self.__check_built();
        return self._vals[i];
    }

    # 二分探索の添え字は常に 0..len なので、提出モードでは検査しない
    #[unchecked]
    #[doc("x 以上の最初の値の番号を返す。無ければ len。登録した値なら、その値の番号。")]
    def lower_bound(ro self, x: T) -> int {
        self.__check_built();
        lo = 0;
        hi = self._vals.len;
        while lo < hi {
            mid = (lo + hi) >> 1;
            if self._vals[mid] < x {
                lo = mid + 1;
            } else {
                hi = mid;
            }
        }
        return lo;
    }

    #[unchecked]
    #[doc("x より大きい最初の値の番号を返す。無ければ len。")]
    def upper_bound(ro self, x: T) -> int {
        self.__check_built();
        lo = 0;
        hi = self._vals.len;
        while lo < hi {
            mid = (lo + hi) >> 1;
            if x < self._vals[mid] {
                hi = mid;
            } else {
                lo = mid + 1;
            }
        }
        return lo;
    }

    #[doc("値 x の番号を返す（lower_bound と同じ）。")]
    def id(ro self, x: T) -> int {
        return self.lower_bound(x);
    }

    #[doc("値 x が登録されているかを返す。")]
    def has(ro self, x: T) -> bool {
        i = self.lower_bound(x);
        return i < self._vals.len && self._vals[i] == x;
    }

    #[unchecked]
    #[doc("xs の各値を id に置き換えた新しい配列を返す。")]
    def map(ro self, ro xs: [T]) -> [int] {
        r = [0; xs.len];
        for i in xs.len { r[i] = self.lower_bound(xs[i]); }
        return r;
    }
}

def __compress_not_built() -> int {
    __spell_stderr_chars("エラー: Compress に値を追加したあとは build() が必要です\n"._chars);
    exit(1);
    return 0;
}
