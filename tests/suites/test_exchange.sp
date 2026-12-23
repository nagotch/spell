class ExchangeBox {
    key: int;
    def __init__(self, n: int) { self.key = n; }
    def __lt__(self, other: ExchangeBox) -> bool { return self.key < other.key; }
}

exchange_trace = 0;
def exchange_index(i: int) -> int {
    rw exchange_trace
    exchange_trace = exchange_trace * 10 + i + 1;
    return i;
}

class ExchangeProxy {
    data: [int];
    reads: int;
    def __init__(self) { self.data = [7, 3]; self.reads = 0; }
    def __getitem__(self, i: int) -> int { self.reads += 1; return self.data[i]; }
    def __setitem__(self, i: int, n: int) { self.data[i] = n; }
    def snapshot(self) -> [int] { self.reads += 1; return self.data; }
}

def exchange_borrow(rw a: [int]) { a[0]<->a[1]; }

def main() {
    a = 1; b = 2;
    a<=>b;
    if !(a == 1 && b == 2 && a <= b) { return 1; }
    a = 8; b = 3;
    a<=>b;
    if !(a == 3 && b == 8) { return 2; }
    a = 9; b = 9;
    a<=>b;
    if !(a == 9 && b == 9) { return 3; }
    a = 4; b = 1;
    ?a>b:a<->b;
    if !(a == 1 && b == 4) { return 4; }
    ?a>b:a<->b;
    if !(a == 1 && b == 4) { return 5; }

    xs = [8, 3];
    xs[exchange_index(0)]<=>xs[exchange_index(1)];
    xs[exchange_index(1)]<->xs[exchange_index(0)];
    if !(xs == [8, 3] && exchange_trace == 1221) { return 6; }
    xs[-1]<->xs[1];
    if xs != [8, 3] { return 7; }

    x = ExchangeBox(9); y = ExchangeBox(2);
    old_x = x;
    x<=>y;
    if !(x.key == 2 && y.key == 9 && y == old_x) { return 8; }
    x<->y;
    if !(x == old_x && y.key == 2) { return 9; }
    x.key<=>y.key;
    if !(x.key == 2 && y.key == 9) { return 10; }

    words = ["zebra", "apple"];
    words[0]<=>words[1];
    if words != ["apple", "zebra"] { return 11; }
    words[1]<->words[1];
    if words != ["apple", "zebra"] { return 12; }

    rows = [[11, 12], [21]];
    rows[0]<->rows[1];
    rows[0]<->rows[-2];
    if rows != [[21], [11, 12]] { return 13; }
    left = [1, 2]; right = [3];
    separate = left;
    left<->right;
    right[0] = 7;
    if !(left == [3] && right == [7, 2] && separate == [1, 2]) { return 14; }
    proxy = ExchangeProxy();
    proxy[exchange_index(0)]<=>proxy[exchange_index(1)];
    if !(proxy.data == [3, 7] && proxy.reads == 2 && exchange_trace == 122112) { return 15; }

    cached = [2, 1];
    if cached.sum(0..1) != 2 { return 16; }
    exchange_borrow(cached);
    if cached.sum(0..1) != 1 { return 17; }

    v = 12;
    proxy.snapshot()[0]<=>v;
    if !(proxy.reads == 3 && v == 12) { return 18; }
    proxy.snapshot()[0]<->v;
    if !(proxy.reads == 4 && v == 3 && proxy.data == [3, 7]) { return 19; }

    print("done");
    return 0;
}
