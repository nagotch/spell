trace = 0

def mark(n: int) -> int:
    rw trace
    trace = trace * 10 + n
    return n

def pick() -> [[int]]:
    a = [[7]]
    return a?true|[[8]]

def pair(c: bool) -> (int, int):
    p = (1, 2)
    return p if c else (3, 4)

def combine(a: int, b: int) -> int:
    return a * 10 + b

def main():
    rw trace
    x = mark(2) if mark(1) == 1 else mark(9)
    y = mark(9)?mark(3) == 0|mark(4)
    print(x, y, trace)
    print(1 if true else 2 if false else 3)
    print(1?true|2?false|3)
    print(1 if false else 2?true|3, (1?false|2) if true else 3)
    print(2 + 3 * 4 if 1 + 1 < 3 and true else 0)
    print(10?(1 | 2) == 3|4 | 8, 10?false|4 | 8)
    selected = [x * 10 if x == 2 else x for x in [0, 1, 2] if x > 0 if x < 3]
    print(selected)
    print([x for x in ([1, 2] if true else [3]) if (true if x > 1 else false)])
    a = [[1]]
    b = [[2]]
    c = a if true else b
    c[0][0] = 9
    d = a?false|b
    d[0][0] = 8
    print(a[0][0], b[0][0], c[0][0], d[0][0])
    t = (a, 10)
    u = (b, 20)
    v = t?true|u
    v[0][0][0] = 6
    print(t[0][0][0], u[0][0][0], v[0][0][0], v[1])
    print(pick()[0][0], pair(false)[1])
    ? a?[0]:
        print(40 if a?[0] else 0, 2?(a?[0])|0)
    print(f"{1?true|0} {2 if true else 0}")
    trace = 1
    print(combine(trace, ([mark(2)] if true else [mark(9)])[0]), trace)
    print(combine(trace, ([mark(9)]?false|[mark(3)])[0]), trace)
    e: [int] = [] if true else []
    print(e.len, ([]?false|[4])[0], ([5] if true else [])[0])
    total = 0
    for x in [1, 2] if true else [3]:
        total += x
    print(total)
