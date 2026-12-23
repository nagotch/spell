trace = 0
def mark205(v: int) -> int {
    rw trace
    trace = trace * 10 + v
    return v
}
def trim205(n: int) -> int {
    if n < 1 { mark205(9); }
    if n == 1 { mark205(1); }
    if n == 0 {
        return mark205(2)
    } else {
        mark205(3);
    }
    return n
}
def loop205(n: int) -> int {
    s = 0
    for i in n {
        if i < 2 {
            a := [i + 4]
            if i == 0 { s += a[0]; continue; } else { s += a[0]; break; }
        } else {
            s += 100
        }
    }
    return s
}
def main() {
    print(trim205(0), trim205(1), trim205(2), trace)
    print(loop205(3), loop205(0))
}
