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
# 並行配列に持ち、テーブルはエントリ番号を引く。削除はないので
# tombstone は持たない。イテレーションは開始時点のキー並びを見る。
class Dict<K, V> {
    private factory: fn() -> V;
    private ks: [K];
    private vs: [V];
    private hs: [int];
    private slots: [int];
    private count: int;
    private cap: int;

    def __init__(self, factory: fn() -> V) {
        self.factory = factory;
        self.ks = [];
        self.vs = [];
        self.hs = [];
        self.slots = [];
        self.count = 0;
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
            e = sv - 1;
            if self.hs[e] == h && self.ks[e] == key { s = i; break; }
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

    def keys(self) -> [K] {
        if self.count == 0 { return []; }
        r = [self.ks[0]; self.count];
        i = 0;
        while i < self.count {
            r[i] = self.ks[i];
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
                e = sv - 1;
                if self.hs[e] == h && self.ks[e] == key { s = i; break; }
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
                e = sv - 1;
                if self.hs[e] == h && self.ks[e] == key { s = i; break; }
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
                e = sv - 1;
                if self.hs[e] == h && self.ks[e] == key { s = i; break; }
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
                e = sv - 1;
                if self.hs[e] == h && self.ks[e] == key { s = i; break; }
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
                e = sv - 1;
                if self.hs[e] == h && self.ks[e] == key { s = i; break; }
                i += 1;
                if i == self.cap { i = 0; }
            }
            if s >= 0 { return self.slots[s] - 1; }
        }
        self.insert_entry(key, h, v);
        return self.count - 1;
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
                e = sv - 1;
                if self.hs[e] == h && self.ks[e] == key { return e; }
                i += 1;
                if i == self.cap { i = 0; }
            }
        }
        return -1;
    }

    # __probe_update__ が返した要素番号の値の読み書き。
    # 要素は挿入位置が動かない（追加のみ）ため、番号は Dict が
    # 成長しても同じ要素を指し続ける
    def __entry__(self, e: int) -> V {
        return self.vs[e];
    }

    def __set_entry__(self, e: int, v: V) {
        self.vs[e] = v;
    }

    def __iter__(self) -> DictIter<K> {
        return DictIter(self.ks, self.count);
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
        # （insert_entry は引き続きこちらを使う）
        i = (h >> 32) & (self.cap - 1);
        while true {
            s = self.slots[i];
            if s == 0 { return -i - 1; }
            e = s - 1;
            if self.hs[e] == h && self.ks[e] == key { return i; }
            i += 1;
            if i == self.cap { i = 0; }
        }
    }

    def insert_entry(self, key: K, h: int, v: V) {
        # 負荷率が 2/3 を超えるなら先にテーブルを広げる
        if (self.count + 1) * 3 > self.cap * 2 { self.grow_table(); }
        # エントリ配列の容量が一杯なら、今の cap まで広げる。埋め草は
        # 挿入するキー・値・ハッシュ自身で、count の範囲外は読まれない
        if self.count == self.ks.len {
            # 新しい配列へ移し替えてフィールドへ代入すると、
            # 束縛のコピーで全体がもう一度複製されてしまう。代わり
            # にフィールドの配列を append で直接伸ばす（既存の要素は
            # そのまま残る）。この呼び出しで増えるエントリは1つなの
            # で、埋め草も1つずつで足りる。埋め草はキーはキー自身、
            # 値はファクトリの既定値（直後に本物の値で上書きされる
            # ので、v を append すると無駄な複製になる）、ハッシュは
            # ハッシュ自身で、count の範囲外は読まれない
            self.ks.append(key);
            self.vs.append(self.factory());
            self.hs.append(h);
        }
        s = self.find_slot(key, h);
        self.ks[self.count] = key;
        self.vs[self.count] = v;
        self.hs[self.count] = h;
        self.slots[-s - 1] = self.count + 1;
        self.count = self.count + 1;
    }

    def grow_table(self) {
        ncap = __dict_next_cap(self.cap);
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

class Set<T> {
    private data: Dict<T, bool>;
    def __init__(self) { self.data = Dict<T, bool>(zero_bool); }
    def __init__(self, a: [T]) {
        self.data = Dict<T, bool>(zero_bool);
        for x in a { self.add(x); }
    }
    def add(self, x: T) { self.data[x] = true; }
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
