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

# 辞書。キーは __hash__ と __eq__ を持ち、等しいキーは等しいハッシュを
# 返す。読み取り時の欠落キーには既定値を返し、書き込み時に登録する。
# 参照クラスの値を返す読み取りでも、その参照の実体を登録する。
# 既定値は型のゼロ値で、Dict(() => x) で変更できる。
# 内部は開番地法で、キーと値は挿入順の並行配列に格納する。
# 削除済みスロットは再構築まで墓石として保持する。
# seed はキーの位置を決めるときに混ぜる値で、__mixed_hash を参照。
# slots は「要素番号 + 1」（0 が空き、-1 が墓石）を 4 バイトで持つので、
# 要素数の上限は 2^31。hs は混ぜた後のハッシュの列で、キーが int のときは
# 比較も再計算も安いので持たない（__spell_is_int は型検査で定数になる）。
# alive は最初の削除まで空で、空なら used より前はすべて生きている。
# 空でなければ長さは ks と同じ
#[lang("dict")]
value class Dict<K, V> {
    private factory: fn() -> V;
    private ks: [K];
    private vs: [V];
    private hs: [int];
    private alive: [bool];
    private slots: [i32];
    private count: int;
    private used: int;
    private tomb: int;
    private cap: int;
    private seed: int;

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
        self.seed = __spell_hash_seed();
    }

    #[property]
    #[doc("Dict のエントリ数を返す。")]
    def len(ro self) -> int {
        return self.count;
    }

    def __bool__(ro self) -> bool {
        return self.count > 0;
    }

    #[doc("key が登録されているかを返す。登録はしない。")]
    #[unchecked]
    def has(ro self, key: K) -> bool {
        cap = self.cap;
        if cap == 0 { return false; }
        # __mixed_hash と __find_slot の中身をここへ埋め込んである（呼び出し
        # の段数を減らすため）。ハッシュの値も探査の順序も、元の
        # __mixed_hash / __find_slot と完全に同じ
        m = 6364136223846793005;
        a = 1442695036593996111;
        hk = key.__hash__() ^ self.seed;
        h = (hk ^ (((hk >> 32) *% m) & 4294967295)) *% m +% a;
        i = (h >> 32) & (cap - 1);
        while true {
            sv = self.slots[i];
            if sv == 0 { return false; }
            if sv > 0 {
                e = sv - 1;
                if (__spell_is_int(key) || self.hs[e] == h) && self.ks[e] == key { return true; }
            }
            i += 1;
            if i == cap { i = 0; }
        }
    }

    # キーがあるかどうか（演算子 `in` の実体）。値では
    # なくキーの有無を見る（Python の dict と同じ）
    def __contains__(ro self, key: K) -> bool {
        return self.has(key);
    }

    #[doc("key を削除し、あったときに true を返す。無ければ何もせず false。")]
    def remove(self, key: K) -> bool {
        if self.cap == 0 { return false; }
        h = self.__mixed_hash(key);
        s = self.__find_slot(key, h);
        if s < 0 { return false; }
        e = self.slots[s] - 1;
        self.slots[s] = -1;
        if self.alive.len == 0 { self.alive = [true; self.ks.len]; }
        self.alive[e] = false;
        self.count -= 1;
        self.tomb += 1;
        return true;
    }

    #[doc("remove の別名。")]
    def erase(self, key: K) -> bool {
        return self.remove(key);
    }

    #[property]
    #[doc("キーを挿入順に並べた配列のコピーを返す。")]
    def keys(ro self) -> [K] {
        cnt = self.count;
        if cnt == 0 { return []; }
        if self.tomb == 0 {
            r = [self.ks[0]; cnt];
            i = 1;
            while i < cnt {
                r[i] = self.ks[i];
                i += 1;
            }
            return r;
        }
        i = 0;
        while !self.alive[i] { i += 1; }
        r = [self.ks[i]; cnt];
        k = 1;
        i += 1;
        used = self.used;
        while i < used {
            if self.alive[i] {
                r[k] = self.ks[i];
                k += 1;
            }
            i += 1;
        }
        return r;
    }

    # 読み取り。キーが無ければ既定値を返すだけで登録しない
    #[unchecked]
    def __getitem__(ro self, key: K) -> V {
        e = self.__probe_view__(key);
        if e >= 0 { return self.vs[e]; }
        return self.factory();
    }

    # 書き込み先として借りる。キーが無ければ既定値を登録する
    #[unchecked]
    def __at__(self, key: K) -> rw V {
        e = self.__probe_update__(key);
        return self.vs[e];
    }

    # 参照クラスの値は、読み取りでも既定値を登録して共有する
    #[unchecked]
    def __get_or_insert__(self, key: K) -> V {
        e = self.__probe_update__(key);
        return self.vs[e];
    }

    #[doc("key があれば Some(値)、無ければ None を返す。登録はしない。")]
    #[unchecked]
    def get(ro self, key: K) -> Option<V> {
        e = self.__probe_view__(key);
        if e < 0 { return None; }
        return Some(self.vs[e]);
    }

    #[unchecked]
    def __setitem__(self, key: K, v: V) {
        # __mixed_hash と __find_slot の中身をここへ埋め込んである（has と
        # 同じ形。ハッシュの値も探査の順序も元のメソッドと同じ）
        m = 6364136223846793005;
        a = 1442695036593996111;
        hk = key.__hash__() ^ self.seed;
        h = (hk ^ (((hk >> 32) *% m) & 4294967295)) *% m +% a;
        cap = self.cap;
        if cap > 0 {
            i = (h >> 32) & (cap - 1);
            while true {
                sv = self.slots[i];
                if sv == 0 { break; }
                if sv > 0 {
                    e = sv - 1;
                    if (__spell_is_int(key) || self.hs[e] == h) && self.ks[e] == key {
                        # 上書きではキーの並び（挿入位置）は変えない
                        self.vs[e] = v;
                        return;
                    }
                }
                i += 1;
                if i == cap { i = 0; }
            }
        }
        self.__insert_entry(key, h, v);
    }

    # 複合代入（`d[k]++`、`d[k] op= v`）の高速経路。型検査が
    # 組み立てるブロックから呼ばれる。__getitem__ と全く同じ探査と
    # 工場の意味論のまま、値ではなく要素番号を返す。呼び出し側は
    # __entry__ で今の値を読み、演算して __set_entry__ で書き戻す
    # ため、探査は1回で済む（従来は __getitem__ と __setitem__ で
    # 2回だった）。ミスのときに工場の前後で2回探査する理由も
    # __getitem__ と同じ（工場が同じキーを入れていたら、その要素を
    # 使う）。探査の埋め込みも has / __getitem__ と同じ形
    #[unchecked]
    def __probe_update__(self, key: K) -> int {
        m = 6364136223846793005;
        a = 1442695036593996111;
        hk = key.__hash__() ^ self.seed;
        h = (hk ^ (((hk >> 32) *% m) & 4294967295)) *% m +% a;
        cap = self.cap;
        if cap > 0 {
            i = (h >> 32) & (cap - 1);
            while true {
                sv = self.slots[i];
                if sv == 0 { break; }
                if sv > 0 {
                    e = sv - 1;
                    if (__spell_is_int(key) || self.hs[e] == h) && self.ks[e] == key { return e; }
                }
                i += 1;
                if i == cap { i = 0; }
            }
        }
        v = self.factory();
        cap = self.cap;
        if cap > 0 {
            i = (h >> 32) & (cap - 1);
            while true {
                sv = self.slots[i];
                if sv == 0 { break; }
                if sv > 0 {
                    e = sv - 1;
                    if (__spell_is_int(key) || self.hs[e] == h) && self.ks[e] == key { return e; }
                }
                i += 1;
                if i == cap { i = 0; }
            }
        }
        self.__insert_entry(key, h, v);
        return self.used - 1;
    }

    # 融合した読み取り用。欠落時は未使用の末尾枠にだけ既定値を置く
    #[unchecked]
    def __probe_read__(self, key: K) -> int {
        e = self.__probe_view__(key);
        if e >= 0 { return e; }
        v = self.factory();
        u = self.used;
        if u == self.ks.len {
            self.ks.append(key);
            self.vs.append(v);
            if !__spell_is_int(key) { self.hs.append(0); }
            if self.alive.len > 0 { self.alive.append(false); }
        } else {
            self.vs[u] = v;
        }
        return u;
    }

    # 一時キーの射影探査。添え字のキーがその場で作られる
    # 新鮮な構築のとき、型検査はキー実体をフレーム上に作って（ビュー）
    # こちらへ渡し、ヒットすれば実体化を丸ごと省く。こちらは探査だけ
    # を行い、工場も挿入もしない（ミスなら -1 を返し、呼び出し側が
    # 実体化したキーで通常の __getitem__ / __probe_update__ へ
    # フォールバックする）。キーに対しては __hash__ と __eq__ の
    # 読み取りしか行わない。埋め込み探査は has / __getitem__ と同じ形
    #[unchecked]
    def __probe_view__(ro self, key: K) -> int {
        m = 6364136223846793005;
        a = 1442695036593996111;
        hk = key.__hash__() ^ self.seed;
        h = (hk ^ (((hk >> 32) *% m) & 4294967295)) *% m +% a;
        cap = self.cap;
        if cap > 0 {
            i = (h >> 32) & (cap - 1);
            while true {
                sv = self.slots[i];
                if sv == 0 { return -1; }
                if sv > 0 {
                    e = sv - 1;
                    if (__spell_is_int(key) || self.hs[e] == h) && self.ks[e] == key { return e; }
                }
                i += 1;
                if i == cap { i = 0; }
            }
        }
        return -1;
    }

    # __probe_update__ が返した要素番号の値の読み書き。
    # 1つの更新操作の最中に削除は走らないため、番号は有効なまま
    def __entry__(ro self, e: int) -> V {
        return self.vs[e];
    }

    def __set_entry__(self, e: int, v: V) {
        self.vs[e] = v;
    }

    def __iter__(ro self) -> DictIter<K> {
        if self.tomb == 0 {
            return DictIter(self.ks, self.count);
        }
        live_ks = self.keys();
        return DictIter(live_ks, live_ks.len);
    }

    def __mixed_hash(ro self, key: K) -> int {
        # キーのハッシュをテーブル用に64ビット全体へ混ぜる。ビット演算が
        # 無いので、Knuth の LCG 定数による乗算と加算で代用する。定数は
        # 32ビット即値に収まらないため、上位と下位に分けて組み立てる
        # （6364136223846793005 = 1481765933 * 2^32 + 1284865837、
        #   1442695040888963407 = 335903614 * 2^32 + (2^32 - 144211633)）
        # 表の位置には結果の上位ビット（h >> 32）を使う。乗算は下位の
        # ビットを上へしか運ばないため、上位だけが違うキー（k << 48 など）
        # が固まらないように、掛ける前に上半分を下半分へ畳み込む。上半分は
        # 定数を掛けてから畳み込む（そのまま xor すると、上位と下位が打ち消し
        # 合うキーが seed に関係なく固まる）。
        # seed は実行ごとに変わる乱数（debug では 0）で、キーを選べる相手に
        # 表の位置を固められないようにする。下位32ビットの範囲のキーでは位置が
        # ずれるだけなので、連番のキーが散らばる性質は保たれる。利用者が呼ぶ
        # __hash__ の値は変わらず、反復は挿入順なので出力も変わらない。
        # 文字列・配列・タプルの __hash__ 自体が衝突する入力は防げない
        m = 6364136223846793005;
        a = 1442695036593996111;
        hk = key.__hash__() ^ self.seed;
        return (hk ^ (((hk >> 32) *% m) & 4294967295)) *% m +% a;
    }

    def __find_slot(ro self, key: K, h: int) -> int {
        # 戻り値: キーがあればそのスロット位置、なければ -(挿入位置) - 1。
        # cap > 0 のときだけ呼ぶこと。has / __getitem__ / __setitem__ は
        # 呼び出しの段数を減らすため、この探査を各々の中へ埋め込んである
        # （__insert_entry / remove は引き続きこちらを使う）
        cap = self.cap;
        i = (h >> 32) & (cap - 1);
        while true {
            s = self.slots[i];
            if s == 0 { return -i - 1; }
            if s > 0 {
                e = s - 1;
                if (__spell_is_int(key) || self.hs[e] == h) && self.ks[e] == key { return i; }
            }
            i += 1;
            if i == cap { i = 0; }
        }
    }

    #[unchecked]
    def __insert_entry(self, key: K, h: int, v: V) {
        # 負荷率（tombstone 込み）が 2/3 を超えるなら再構築する
        if (self.used + 1) * 3 > self.cap * 2 { self.__grow_table(); }
        # 呼び出し元でキー不在が確認済みなので空き枠（0）だけを探す
        cap = self.cap;
        i = (h >> 32) & (cap - 1);
        while self.slots[i] != 0 {
            i += 1;
            if i == cap { i = 0; }
        }
        u = self.used;
        if u == self.ks.len {
            self.ks.append(key);
            self.vs.append(v);
            if !__spell_is_int(key) { self.hs.append(h); }
            if self.alive.len > 0 { self.alive.append(true); }
        } else {
            self.ks[u] = key;
            self.vs[u] = v;
            if !__spell_is_int(key) { self.hs[u] = h; }
            if self.alive.len > 0 { self.alive[u] = true; }
        }
        self.slots[i] = u + 1;
        self.used = u + 1;
        self.count = self.count + 1;
    }

    #[unchecked]
    def __grow_table(self) {
        if self.tomb > 0 {
            w = 0;
            r = 0;
            used = self.used;
            while r < used {
                if self.alive[r] {
                    if w != r {
                        self.ks[w] = self.ks[r];
                        self.vs[w] = self.vs[r];
                        if !__spell_is_int(self.ks[w]) { self.hs[w] = self.hs[r]; }
                    }
                    w += 1;
                }
                r += 1;
            }
            self.alive = [];
            self.used = w;
            self.count = w;
            self.tomb = 0;
        }
        ncap = self.cap;
        if ncap == 0 || (self.count + 1) * 3 > ncap * 2 {
            ncap = __dict_next_cap(ncap);
        }
        # ローカル変数経由でフィールドへ代入すると束縛の
        # コピーがかかる。self.slots へ直接新しいテーブルを置く。
        # 古い表は先に手放し、新旧が同時に残らないようにする
        self.slots = [];
        self.slots = [0; ncap];
        mask = ncap - 1;
        n = self.count;
        e = 0;
        while e < n {
            eh = self.__mixed_hash(self.ks[e]) if __spell_is_int(self.ks[e]) else self.hs[e];
            i = (eh >> 32) & mask;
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

# 集合。所属確認は Dict.has を使い、欠損キーを作らない。
# 反復は Dict と同じく開始時点の挿入順のスナップショット。
#[lang("set")]
value class Set<T> {
    private data: Dict<T, bool>;
    def __init__(self) { self.data = Dict<T, bool>(); }
    def __init__(self, ro a: [T]) {
        self.data = Dict<T, bool>();
        for x in a { self.add(x); }
    }
    #[doc("x を追加する。既にあれば何もしない。")]
    def add(self, x: T) { self.data[x] = true; }
    #[doc("x を削除し、あったときに true を返す。")]
    def remove(self, x: T) -> bool { return self.data.remove(x); }
    #[doc("remove の別名。")]
    def erase(self, x: T) -> bool { return self.data.erase(x); }

    def __contains__(ro self, x: T) -> bool { return self.data.has(x); }
    #[property]
    #[doc("要素数を返す。")]
    def len(ro self) -> int { return self.data.len; }
    def __bool__(ro self) -> bool { return self.data.__bool__(); }
    def __iter__(ro self) -> DictIter<T> { return self.data.__iter__(); }
    #[doc("和集合を新しい Set として返す。")]
    def union(ro self, ro other: Set<T>) -> Set<T> {
        result = Set<T>();
        for x in self { result.add(x); }
        for x in other { result.add(x); }
        return result;
    }
    #[doc("積集合を新しい Set として返す。")]
    def intersection(ro self, ro other: Set<T>) -> Set<T> {
        result = Set<T>();
        for x in self { if x in other { result.add(x); } }
        return result;
    }
    #[doc("自分から other の要素を除いた差集合を新しい Set として返す。")]
    def diff(ro self, ro other: Set<T>) -> Set<T> {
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
value class OrderedSet<T> {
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

    #[property]
    #[doc("要素数を返す。")]
    def len(ro self) -> int {
        return self.count;
    }

    def __bool__(ro self) -> bool {
        return self.count > 0;
    }

    def __find_bucket(ro self, x: T) -> int {
        lo = 0;
        hi = self.maxes.len;
        while lo < hi {
            mid = (lo + hi) / 2;
            if self.maxes[mid] < x {
                lo = mid + 1;
            } else {
                hi = mid;
            }
        }
        return lo;
    }

    def __find_in_bucket(ro self, bi: int, x: T) -> int {
        lo = 0;
        hi = self.buckets[bi].len;
        while lo < hi {
            mid = (lo + hi) / 2;
            if self.buckets[bi][mid] < x {
                lo = mid + 1;
            } else {
                hi = mid;
            }
        }
        return lo;
    }

    #[doc("x が含まれるかを返す。")]
    def has(ro self, x: T) -> bool {
        if self.count == 0 { return false; }
        bi = self.__find_bucket(x);
        if bi == self.buckets.len { return false; }
        pos = self.__find_in_bucket(bi, x);
        if pos == self.buckets[bi].len { return false; }
        return self.buckets[bi][pos] == x;
    }

    def __contains__(ro self, x: T) -> bool {
        return self.has(x);
    }

    #[doc("x を追加する。新規に追加したときだけ true を返す。")]
    def add(self, x: T) -> bool {
        if self.count == 0 {
            self.buckets.append([x]);
            self.maxes.append(x);
            self.count = 1;
            return true;
        }
        bi = self.__find_bucket(x);
        nb = self.buckets.len;
        if bi == nb {
            bi = nb - 1;
            self.buckets[bi].append(x);
            self.maxes[bi] = x;
            self.count += 1;
            if self.buckets[bi].len > 512 { self.__split_bucket(bi); }
            return true;
        }
        pos = self.__find_in_bucket(bi, x);
        n = self.buckets[bi].len;
        if pos < n && self.buckets[bi][pos] == x {
            return false;
        }
        self.buckets[bi].append(x);
        i = n;
        while i > pos {
            self.buckets[bi][i] = self.buckets[bi][i - 1];
            i -= 1;
        }
        self.buckets[bi][pos] = x;
        if pos == n { self.maxes[bi] = x; }
        self.count += 1;
        if n >= 512 { self.__split_bucket(bi); }
        return true;
    }

    def __split_bucket(self, bi: int) {
        n = self.buckets[bi].len;
        half = n / 2;
        right = self.buckets[bi][half:n];
        for _ in n - half {
            self.buckets[bi].pop();
        }
        self.maxes[bi] = self.buckets[bi][half - 1];
        nb = self.buckets.len;
        rmax = right[n - half - 1];
        self.buckets.append(right);
        self.maxes.append(rmax);
        if bi + 1 < nb {
            i = nb;
            while i > bi + 1 {
                self.buckets[i] = self.buckets[i - 1];
                self.maxes[i] = self.maxes[i - 1];
                i -= 1;
            }
            self.buckets[bi + 1] = right;
            self.maxes[bi + 1] = rmax;
        }
    }

    #[doc("x を削除し、あったときに true を返す。")]
    def remove(self, x: T) -> bool {
        if self.count == 0 { return false; }
        bi = self.__find_bucket(x);
        nb = self.buckets.len;
        if bi == nb { return false; }
        pos = self.__find_in_bucket(bi, x);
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

    #[doc("remove の別名。")]
    def erase(self, x: T) -> bool {
        return self.remove(x);
    }

    #[doc("最小の要素を返す。空の集合では添え字範囲外の実行時エラー。")]
    def min(ro self) -> T {
        return self.buckets[0][0];
    }

    #[doc("最大の要素を返す。空の集合では添え字範囲外の実行時エラー。")]
    def max(ro self) -> T {
        return self.maxes[self.maxes.len - 1];
    }

    #[doc("x 以上の最初の要素の0始まりの順位を返す。無ければ要素数。")]
    def lower_bound(ro self, x: T) -> int {
        c = self.count;
        if c == 0 { return 0; }
        bi = self.__find_bucket(x);
        if bi == self.buckets.len { return c; }
        idx = 0;
        for i in bi { idx += self.buckets[i].len; }
        return idx + self.__find_in_bucket(bi, x);
    }

    #[doc("x より大きい最初の要素の0始まりの順位を返す。無ければ要素数。")]
    def upper_bound(ro self, x: T) -> int {
        c = self.count;
        if c == 0 { return 0; }
        bi = self.__find_bucket(x);
        if bi == self.buckets.len { return c; }
        idx = 0;
        for i in bi { idx += self.buckets[i].len; }
        lo = 0;
        hi = self.buckets[bi].len;
        while lo < hi {
            mid = (lo + hi) / 2;
            if x < self.buckets[bi][mid] {
                hi = mid;
            } else {
                lo = mid + 1;
            }
        }
        return idx + lo;
    }

    #[doc("0始まりで k 番目に小さい要素を返す。範囲外は添え字範囲外の実行時エラー。")]
    def kth(ro self, k: int) -> T {
        rem = k;
        for i in self.buckets.len {
            bl = self.buckets[i].len;
            if rem < bl { return self.buckets[i][rem]; }
            rem -= bl;
        }
        return self.buckets[0][self.count];
    }

    #[doc("昇順の配列のコピーを返す。")]
    def to_array(ro self) -> [T] {
        c = self.count;
        if c == 0 { return []; }
        r: [T] = [self.buckets[0][0]; c];
        k = 1;
        nb = self.buckets.len;
        for i in nb {
            bl = self.buckets[i].len;
            j = 1 if i == 0 else 0;
            while j < bl {
                r[k] = self.buckets[i][j];
                k += 1;
                j += 1;
            }
        }
        return r;
    }

    def __iter__(ro self) -> OrderedSetIter<T> {
        return OrderedSetIter(self.to_array());
    }

    # 値クラスの自動生成はブロックの分け方まで比べてしまうため、内容（昇順の要素）で
    # 比べる。ハッシュと文字列化も同じ内容から作る
    def __eq__(ro self, ro o: OrderedSet<T>) -> bool {
        return self.to_array() == o.to_array();
    }

    def __hash__(ro self) -> int {
        return self.to_array().__hash__();
    }

    def __str__(ro self) -> str {
        return self.to_array().__str__();
    }
}

# 順序付きマップ（キー昇順保持、defaultdict 式）。キー型には __lt__ と __eq__ が必要。
#[lang("ordered_map")]
value class OrderedMap<K, V> {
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

    #[property]
    #[doc("エントリ数を返す。")]
    def len(ro self) -> int {
        return self.count;
    }

    def __bool__(ro self) -> bool {
        return self.count > 0;
    }

    def __find_bucket(ro self, key: K) -> int {
        lo = 0;
        hi = self.maxes.len;
        while lo < hi {
            mid = (lo + hi) / 2;
            if self.maxes[mid] < key {
                lo = mid + 1;
            } else {
                hi = mid;
            }
        }
        return lo;
    }

    def __find_in_bucket(ro self, bi: int, key: K) -> int {
        lo = 0;
        hi = self.kbuckets[bi].len;
        while lo < hi {
            mid = (lo + hi) / 2;
            if self.kbuckets[bi][mid] < key {
                lo = mid + 1;
            } else {
                hi = mid;
            }
        }
        return lo;
    }

    #[doc("key が登録されているかを返す。登録はしない。")]
    def has(ro self, key: K) -> bool {
        if self.count == 0 { return false; }
        bi = self.__find_bucket(key);
        if bi == self.kbuckets.len { return false; }
        pos = self.__find_in_bucket(bi, key);
        if pos == self.kbuckets[bi].len { return false; }
        return self.kbuckets[bi][pos] == key;
    }

    def __contains__(ro self, key: K) -> bool {
        return self.has(key);
    }

    def __insert_at(self, bi: int, pos: int, key: K, v: V) {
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
        if n >= 512 { self.__split_bucket(bi); }
    }

    def __split_bucket(self, bi: int) {
        n = self.kbuckets[bi].len;
        half = n / 2;
        kr = self.kbuckets[bi][half:n];
        vr = self.vbuckets[bi][half:n];
        for _ in n - half {
            self.kbuckets[bi].pop();
            self.vbuckets[bi].pop();
        }
        self.maxes[bi] = self.kbuckets[bi][half - 1];
        nb = self.kbuckets.len;
        rmax = kr[n - half - 1];
        self.kbuckets.append(kr);
        self.vbuckets.append(vr);
        self.maxes.append(rmax);
        if bi + 1 < nb {
            i = nb;
            while i > bi + 1 {
                self.kbuckets[i] = self.kbuckets[i - 1];
                self.vbuckets[i] = self.vbuckets[i - 1];
                self.maxes[i] = self.maxes[i - 1];
                i -= 1;
            }
            self.kbuckets[bi + 1] = kr;
            self.vbuckets[bi + 1] = vr;
            self.maxes[bi + 1] = rmax;
        }
    }

    # 読み取り。キーが無ければ既定値を返すだけで登録しない（Dict と同じ）。
    # 書き込み先として使うときだけ __at__ が登録する
    def __getitem__(ro self, key: K) -> V {
        if self.count == 0 { return self.factory(); }
        bi = self.__find_bucket(key);
        if bi == self.kbuckets.len { return self.factory(); }
        pos = self.__find_in_bucket(bi, key);
        if pos < self.kbuckets[bi].len && self.kbuckets[bi][pos] == key {
            return self.vbuckets[bi][pos];
        }
        return self.factory();
    }

    # 値が参照クラスのときの読み取り（型検査が d[k] をこちらにする）と __at__ の登録。
    # キーが無ければ既定値を登録して、その値を返す
    def __get_or_insert__(self, key: K) -> V {
        if self.count == 0 {
            v = self.factory();
            self.kbuckets.append([key]);
            self.vbuckets.append([v]);
            self.maxes.append(key);
            self.count = 1;
            return v;
        }
        bi = self.__find_bucket(key);
        nb = self.kbuckets.len;
        if bi == nb {
            v = self.factory();
            last = nb - 1;
            self.kbuckets[last].append(key);
            self.vbuckets[last].append(v);
            self.maxes[last] = key;
            self.count += 1;
            if self.kbuckets[last].len > 512 { self.__split_bucket(last); }
            return v;
        }
        pos = self.__find_in_bucket(bi, key);
        if pos < self.kbuckets[bi].len && self.kbuckets[bi][pos] == key {
            return self.vbuckets[bi][pos];
        }
        v = self.factory();
        self.__insert_at(bi, pos, key, v);
        return v;
    }

    # 書き込み先として借りる。キーが無ければ既定値を登録する
    def __at__(self, key: K) -> rw V {
        self.__get_or_insert__(key);
        bi = self.__find_bucket(key);
        pos = self.__find_in_bucket(bi, key);
        return self.vbuckets[bi][pos];
    }

    #[doc("key に対応する値を Option で返す。登録はしない。")]
    def get(ro self, key: K) -> Option<V> {
        if self.count == 0 { return None; }
        bi = self.__find_bucket(key);
        if bi == self.kbuckets.len { return None; }
        pos = self.__find_in_bucket(bi, key);
        if pos < self.kbuckets[bi].len && self.kbuckets[bi][pos] == key {
            return Some(self.vbuckets[bi][pos]);
        }
        return None;
    }

    def __setitem__(self, key: K, v: V) {
        if self.count == 0 {
            self.kbuckets.append([key]);
            self.vbuckets.append([v]);
            self.maxes.append(key);
            self.count = 1;
            return;
        }
        bi = self.__find_bucket(key);
        nb = self.kbuckets.len;
        if bi == nb {
            last = nb - 1;
            self.kbuckets[last].append(key);
            self.vbuckets[last].append(v);
            self.maxes[last] = key;
            self.count += 1;
            if self.kbuckets[last].len > 512 { self.__split_bucket(last); }
            return;
        }
        pos = self.__find_in_bucket(bi, key);
        if pos < self.kbuckets[bi].len && self.kbuckets[bi][pos] == key {
            self.vbuckets[bi][pos] = v;
            return;
        }
        self.__insert_at(bi, pos, key, v);
    }

    #[doc("key を削除し、あったときに true を返す。")]
    def remove(self, key: K) -> bool {
        if self.count == 0 { return false; }
        bi = self.__find_bucket(key);
        nb = self.kbuckets.len;
        if bi == nb { return false; }
        pos = self.__find_in_bucket(bi, key);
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

    #[doc("remove の別名。")]
    def erase(self, key: K) -> bool {
        return self.remove(key);
    }

    #[doc("昇順のキー配列のコピーを返す。")]
    def keys(ro self) -> [K] {
        if self.count == 0 { return []; }
        r: [K] = [self.kbuckets[0][0]; self.count];
        k = 1;
        nb = self.kbuckets.len;
        for i in nb {
            bl = self.kbuckets[i].len;
            j = 1 if i == 0 else 0;
            while j < bl {
                r[k] = self.kbuckets[i][j];
                k += 1;
                j += 1;
            }
        }
        return r;
    }

    #[doc("最小のキーを返す。空では添え字範囲外の実行時エラー。")]
    def min_key(ro self) -> K {
        return self.kbuckets[0][0];
    }

    #[doc("最大のキーを返す。空では添え字範囲外の実行時エラー。")]
    def max_key(ro self) -> K {
        return self.maxes[self.maxes.len - 1];
    }

    def __iter__(ro self) -> OrderedSetIter<K> {
        return OrderedSetIter(self.keys());
    }

    # 値クラスの自動生成はブロックの分け方まで比べてしまうため、内容（キーと値）で
    # 比べる。既定値ファクトリは比べない
    def __eq__(ro self, ro o: OrderedMap<K, V>) -> bool {
        if self.count != o.count { return false; }
        ks = self.keys();
        if !(ks == o.keys()) { return false; }
        for k in ks {
            if !(self[k] == o[k]) { return false; }
        }
        return true;
    }

    def __hash__(ro self) -> int {
        ks = self.keys();
        h = ks.__hash__();
        for k in ks { h = h *% 1000000007 +% self[k].__hash__(); }
        return h;
    }
}

# 両端キュー（Queue としても Stack としても使える）。円環バッファで、
# 先頭位置 head と要素数 n だけを動かすので、両端の出し入れは容量の
# 倍増を除いて定数時間。生成は Dict と同じく既定値ファクトリを
# 受け取る（広げた領域の埋め草に使う）。添字は論理位置（0 が先頭）。
# 空のときに pop_front / pop_back / front / back を呼ぶのは誤りで、
# debug では検査して位置つきで停止し、submit では未定義（検査しない）。
# 反復と to_array は開始時点のスナップショットに対するもの
#[lang("deque")]
value class Deque<T> {
    # factory は内部用だが、ゼロ値ファクトリの回帰テストが直接読み書きするため
    # public のままにする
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

    #[property]
    #[doc("要素数を返す。")]
    def len(ro self) -> int {
        return self.n;
    }

    def __bool__(ro self) -> bool {
        return self.n > 0;
    }

    # 容量は常に 8 × 2^k なので、円環の位置はビット積で求められる
    def __grow(self) {
        old_cap = self.buf.len;
        cap = old_cap * 2;
        if cap == 0 { cap = 8; }
        nb = [self.factory(); cap];
        head = self.head;
        n = self.n;
        mask = old_cap - 1;
        i = 0;
        while i < n {
            nb[i] = self.buf[(head + i) & mask];
            i += 1;
        }
        self.buf = nb;
        self.head = 0;
    }

    # 矢印演算子 `<-` / `->` の実体は、この dunder 群。
    # 演算子は通常メソッドを呼ばず dunder へ書き換えられる、という
    # 言語の統一規則に従う。push 系は更新後の値を返す
    def __push_back__(self, v: T) -> Deque<T> {
        self.push_back(v);
        return self;
    }

    #[doc("v を末尾へ追加する。")]
    def push_back(self, v: T) {
        n = self.n;
        cap = self.buf.len;
        if n == cap {
            self.__grow();
            cap = self.buf.len;
        }
        self.buf[(self.head + n) & (cap - 1)] = v;
        self.n = n + 1;
    }

    def __push_front__(self, v: T) -> Deque<T> {
        self.push_front(v);
        return self;
    }

    #[doc("v を先頭へ追加する。")]
    def push_front(self, v: T) {
        n = self.n;
        cap = self.buf.len;
        if n == cap {
            self.__grow();
            cap = self.buf.len;
        }
        h = (self.head - 1) & (cap - 1);
        self.head = h;
        self.buf[h] = v;
        self.n = n + 1;
    }

    def __pop_back__(self) -> T {
        n = self.n - 1;
        self.n = n;
        return self.buf[(self.head + n) & (self.buf.len - 1)];
    }

    def __pop_front__(self) -> T {
        h = self.head;
        v = self.buf[h];
        self.head = (h + 1) & (self.buf.len - 1);
        self.n -= 1;
        return v;
    }

    # pop 系の公開メソッドは dunder の薄いラッパー
    #[doc("末尾を取り出して返す。空のときは契約違反（debug では位置つきで停止、提出では未定義）。")]
    def pop_back(self) -> T {
        return self.__pop_back__();
    }

    #[doc("先頭を取り出して返す。空のときは契約違反（debug では位置つきで停止、提出では未定義）。")]
    def pop_front(self) -> T {
        return self.__pop_front__();
    }

    #[property]
    #[doc("先頭を取り出さずに返す。空のときは契約違反。")]
    def front(ro self) -> T {
        return self.buf[self.head];
    }

    #[property]
    #[doc("末尾を取り出さずに返す。空のときは契約違反。")]
    def back(ro self) -> T {
        return self.buf[(self.head + self.n - 1) & (self.buf.len - 1)];
    }

    def __getitem__(ro self, i: int) -> T {
        return self.buf[(self.head + i) & (self.buf.len - 1)];
    }

    def __at__(self, i: int) -> rw T {
        return self.buf[(self.head + i) & (self.buf.len - 1)];
    }

    def __iter__(ro self) -> ArrayIter<T> {
        return ArrayIter(self.to_array());
    }

    #[property]
    #[doc("先頭から末尾の順の配列のコピーを返す。")]
    def to_array(ro self) -> [T] {
        n = self.n;
        if n == 0 { return []; }
        head = self.head;
        mask = self.buf.len - 1;
        r = [self.buf[head]; n];
        i = 1;
        while i < n {
            r[i] = self.buf[(head + i) & mask];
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
# 背後の配列は伸ばすだけで縮めず、論理サイズは _n で持つ。
# 空の pop / peek は Deque と同じく debug ではエラー、submit では未定義（検査しない）
#[lang("heap")]
value class Heap<T> {
    private _a: [T];
    private _n: int;
    private _less: fn(T, T) -> bool;
    private _keyed: bool;

    def __init__(self) {
        self._a = [];
        self._n = 0;
        # ここの `<` が、順序の無い型をキーなしで使えないことを確かめる
        self._less = (a: T, b: T) -> bool => a < b;
        self._keyed = false;
    }

    # `Heap<T>(key)` は型検査がこの形へ書き換える
    def __init__(self, less: fn(T, T) -> bool, keyed: bool) {
        self._a = [];
        self._n = 0;
        self._less = less;
        self._keyed = keyed;
    }

    #[property]
    #[doc("要素数を返す。")]
    def len(ro self) -> int {
        return self._n;
    }

    def __bool__(ro self) -> bool {
        return self._n > 0;
    }

    # 添字 i にある要素を、親より小さい間だけ上に泳がせる。要素の
    # 実体は1回だけ読み、ずらした親を書き戻して最後に置く
    def _sift_up(self, i: int) {
        if self._keyed { self._sift_up_by(i); return; }
        v = self._a[i];
        while i > 0 {
            p = (i - 1) / 2;
            if __lt_if_ordered(v, self._a[p]) {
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
        if self._keyed { self._sift_down_by(i); return; }
        v = self._a[i];
        n = self._n;
        while true {
            l = i * 2 + 1;
            if l >= n { break; }
            c = l;
            r = l + 1;
            if r < n && __lt_if_ordered(self._a[r], self._a[l]) { c = r; }
            if __lt_if_ordered(self._a[c], v) {
                self._a[i] = self._a[c];
                i = c;
            } else {
                break;
            }
        }
        self._a[i] = v;
    }

    # 順序キーつきの版。_sift_up / _sift_down と同じ形で、比較だけが違う
    def _sift_up_by(self, i: int) {
        v = self._a[i];
        while i > 0 {
            p = (i - 1) / 2;
            if self._less(v, self._a[p]) {
                self._a[i] = self._a[p];
                i = p;
            } else {
                break;
            }
        }
        self._a[i] = v;
    }

    def _sift_down_by(self, i: int) {
        v = self._a[i];
        n = self._n;
        while true {
            l = i * 2 + 1;
            if l >= n { break; }
            c = l;
            r = l + 1;
            if r < n && self._less(self._a[r], self._a[l]) { c = r; }
            if self._less(self._a[c], v) {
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
    # __pop_front__ へ書き換えられる。push は更新後の値を返す
    def __push_back__(self, v: T) -> Heap<T> {
        self.push(v);
        return self;
    }

    #[doc("v を追加する。O(log n)。")]
    def push(self, v: T) {
        n = self._n;
        if n == self._a.len {
            self._a.append(v);
        } else {
            self._a[n] = v;
        }
        self._n = n + 1;
        self._sift_up(n);
    }

    def __pop_front__(self) -> T {
        r = self._a[0];
        n = self._n - 1;
        self._n = n;
        if n > 0 {
            self._a[0] = self._a[n];
            self._sift_down(0);
        }
        return r;
    }

    # pop の公開メソッドは dunder の薄いラッパー
    #[doc("最も小さい要素を取り出して返す。O(log n)。空のときは契約違反（debug では位置つきで停止、提出では未定義）。")]
    def pop(self) -> T {
        return self.__pop_front__();
    }

    # 最小の要素を取り出さずに見る。空なら debug でエラー
    #[property]
    #[doc("最も小さい要素を取り出さずに返す。空のときは契約違反。")]
    def peek(ro self) -> T {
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
