#[lang("pos")]
value class Pos<N: 2..=3> {
    x: int;
    y: int;
    if N == 3 { z: int; }

    def __add__(ro self, o: Pos<N>) -> Pos<N> {
        if N == 2 { return Pos<N>(self.x + o.x, self.y + o.y); }
        else { return Pos<N>(self.x + o.x, self.y + o.y, self.z + o.z); }
    }

    def __sub__(ro self, o: Pos<N>) -> Pos<N> {
        if N == 2 { return Pos<N>(self.x - o.x, self.y - o.y); }
        else { return Pos<N>(self.x - o.x, self.y - o.y, self.z - o.z); }
    }

    def __mul__(ro self, n: int) -> Pos<N> {
        if N == 2 { return Pos<N>(self.x * n, self.y * n); }
        else { return Pos<N>(self.x * n, self.y * n, self.z * n); }
    }

    # 距離（float が無いので、ユークリッド距離は2乗のまま返す）と
    # マンハッタン距離。引数なしは原点から。あふれは int の演算のまま
    #[property]
    #[doc("原点からの距離の2乗を返す。")]
    def dist2(ro self) -> int {
        if N == 2 { return self.x * self.x + self.y * self.y; }
        else { return self.x * self.x + self.y * self.y + self.z * self.z; }
    }

    #[doc("o との距離の2乗を返す。")]
    def dist2(ro self, o: Pos<N>) -> int {
        dx = self.x - o.x;
        dy = self.y - o.y;
        if N == 2 { return dx * dx + dy * dy; }
        else {
            dz = self.z - o.z;
            return dx * dx + dy * dy + dz * dz;
        }
    }

    #[property]
    #[doc("原点からのマンハッタン距離を返す。")]
    def manhattan(ro self) -> int {
        if N == 2 { return abs(self.x) + abs(self.y); }
        else { return abs(self.x) + abs(self.y) + abs(self.z); }
    }

    #[doc("o とのマンハッタン距離を返す。")]
    def manhattan(ro self, o: Pos<N>) -> int {
        if N == 2 { return abs(self.x - o.x) + abs(self.y - o.y); }
        else { return abs(self.x - o.x) + abs(self.y - o.y) + abs(self.z - o.z); }
    }

    def __getitem__(ro self, i: int) -> int {
        if i == 0 { return self.x; }
        if N == 2 { return self.y; }
        else {
            if i == 1 { return self.y; }
            return self.z;
        }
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

#[doc("原点 (0, 0) を返す初期値ファクトリ。")]
def zero_pos2() -> Pos2 { return Pos2(0, 0); }
#[doc("原点 (0, 0, 0) を返す初期値ファクトリ。")]
def zero_pos3() -> Pos3 { return Pos3(0, 0, 0); }
