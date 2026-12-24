g239 = [3];

class Box239 {
    values: [int];
    def __init__(self) { self.values = [4]; }
}

def read239(a: [int], ro b: [[int]], i: int) -> int {
    if a.len > 0 {
        return a[i] + b[0][-1];
    }
    return 0;
}

def nested239(a: [[int]]) -> int { return a[-1][0] if a.len > 0 else 0; }
def chars239(a: [char]) -> int { return a[-1]; }

def mutate239(a: [int]) -> int {
    a := a;
    a[0] = 40;
    a.append(2);
    return a[0] + a[-1];
}

def recurse239(a: [int], n: int) -> int {
    rw g239;
    if n == 0 { g239[0] = 30; return a[0]; }
    return recurse239(a, n - 1);
}

def even239(a: [int], n: int) -> int {
    if n == 0 { return a[0]; }
    return odd239(a, n - 1);
}
def odd239(a: [int], n: int) -> int {
    rw g239;
    g239[0] = 31;
    return even239(a, n - 1);
}

def capture239(a: [int]) -> fn(int) -> int {
    return (i: int) -> int => a[i];
}

def field239(a: [int], rw box: Box239) -> int {
    box.values[0] = 41;
    return a[0];
}

def write239(rw a: [int]) { a[0] = 50; }
def through239(a: [int]) -> int { a := a; write239(a); return a[0]; }
def alias239(a: [int], rw b: [int]) -> int {
    b[0] = 51;
    return a[0];
}

def pointer239(a: [int]) -> int { a := a; p = &a[0]; *p = 53; return a[0]; }
def identity239(a: [int]) -> [int] { return a; }
def escape239(a: [int]) { rw g239; g239 = a; }

def main() {
    a = [5, 6];
    b = [[7, 8]];
    c: [char] = [65, 66];
    read = read239;
    print(read239(a, b, -1), read(a, b, 0), nested239(b), chars239(c));
    print(mutate239(a), a[0], a.len);
    print(recurse239(g239, 1), g239[0]);
    print(even239(g239, 2), g239[0]);
    box = Box239();
    print(field239(box.values, box), box.values[0]);
    print(through239(a), a[0], alias239(a, a), a[0]);
    print(pointer239(a), a[0]);
    get = capture239(a);
    out = identity239(a);
    escape239(a);
    a[0] = 52;
    print(get(0), out[0], g239[0], a[0]);
}
