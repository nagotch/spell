zip_trace = 0;

def zip_source(n: int) -> [int] {
    rw zip_trace
    zip_trace = zip_trace * 10 + n;
    return [n];
}

def zip_snapshot(ro a: [[int]], b: [int]) {
    for row, x in zip(a, b):
        row[0] += x
        row = [9]
}

def main() {
    a = [1, 2];
    b = [10, 20];
    empty: [int] = [];
    total = 0;
    x = 99;
    x,y@a,b:
        total += x * y
    if total != 50 || x != 99 { return 1; }

    for x, y in zip(a, [10]):
        total += x + y
    for x, y in zip([10], a):
        total += x + y
    for x, y in zip(empty, a):
        return 2
    _,y@a,empty:
        return 3
    if total != 72 { return 4; }

    for x, y, z in zip(zip_source(1), zip_source(2), zip_source(3)):
        total += x + y + z
    if total != 78 || zip_trace != 123 { return 5; }

    for x, y in zip(a, b):
        p,q,r@[1, 2], [3, 4], [5]:
            total += x + y + p + q + r
    if total != 129 { return 6; }

    a = [1, 2, 3];
    for x, y in zip(a, b):
        x += y
        y += 1
        if x == 11:
            ^
        !
    else:
        return 7
    if a != [11, 22, 3] || b != [11, 21] { return 8; }

    for x, y in zip(a, b):
        for z, w in zip([1], [2]):
            x += z
            y += w
            ^2
    if a != [12, 23, 3] || b != [13, 23] { return 9; }

    rows = [[1], [2]];
    zip_snapshot(rows, b);
    if rows != [[1], [2]] { return 10; }
    row,_@rows,b:
        row[0] += 10
    if rows != [[11], [12]] { return 11; }

    s = "abc";
    saved = s;
    for x, c in zip(a, s):
        x += 1
        c = "Z!"
        if x == 13:
            ^
        if x == 24:
            c = ""
    if a != [13, 24, 4] || s != "ZbZ" || saved != "abc" { return 12; }

    u = [1, 2, 3];
    u.append(4);
    v = [10, 20, 30, 40, 50, 60];
    count = 0;
    for x, y in zip(u, v):
        count += 1
        if count == 1:
            u.append(5)
    else:
        count += 10
    if count != 15 { return 13; }

    a = [1, 2];
    b = [10, 20];
    total = 0;
    for x, y in zip(a, b):
        total += x * y
        if x == 1:
            a = [40]
            b = [50]
    if total != 50 || a != [40] || b != [50] { return 14; }

    a = [1, 2];
    total = 0;
    for x, y in zip(a, (a = [10, 20])):
        total += x * y
    if total != 50 { return 15; }

    print("done");
    return 0;
}
