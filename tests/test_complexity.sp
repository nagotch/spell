def search(a: [int], target: int) -> int:
    for value in a:
        if value == target:
            return 1
    return 0

def triangle(n: int) -> int:
    total = 0
    for i in n:
        for j in i:
            total += 1
    return total

def descending(n: int) -> int:
    total = 0
    r = (n..=0).rev()
    for i in r:
        total += 1
    return total

def empty(n: int) -> int:
    for i in 5..5:
        for j in n:
            return j
    return 0

def sort_values(a: [int]) -> [int]:
    return a.sorted()

def heap_pop(h: Heap<int>) -> int:
    return h.pop()

def heap_push(h: Heap<int>, v: int):
    h.push(v)

def recurse(n: int) -> int:
    a = [0; n]
    if n <= 1:
        return a.len
    return recurse(n - 1)

def copy_value(ro a: [int]) -> int:
    b = a
    b[0] = 1
    return b[0]

def copy_at_entry(a: [int]) -> int:
    a[0] = 1
    return a[0]

def head(a: [int]) -> int:
    return a[0]

def split(a: [int], b: [int], flag: int) -> int:
    total = 0
    if flag > 0:
        for i in a:
            total += 1
    else:
        for i in b:
            total += 1
    return total

def changing(ro a: [int]) -> int:
    b = a
    for i in b:
        b <- i
    return b.len

n = in
m = in
a = in[n]
for i in a:
    for j in m:
        0
print(a.len)

def branches(n: int, m: int):
    if n > 0:
        for i in n:
            0
    else:
        for j in m:
            0

def descending_half_open(n: int) -> int:
    total = 0
    for i in n..0:
        total += 1
    return total

def warmup_then_while(n: int, a: [int]) -> int:
    b = [0; n]
    while n > 0:
        b[0] = a.sum()
        n -= 1
    return b.len

def dict_has(d: Dict<int, int>, key: int) -> bool:
    return d.has(key)

def dsu_find(d: DSU, i: int) -> int:
    return d.find(i)

class CustomSort243:
    def sort(self):
        0

def custom_sort(a: CustomSort243):
    a.sort()

def capture(ro a: [int]) -> fn() -> int:
    return () => a[0]

def print_scalars():
    print(1, 2)
