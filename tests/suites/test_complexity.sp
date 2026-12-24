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
    r = (0..=n).rev()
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

def heap_pop(rw h: Heap<int>) -> int:
    return h.pop()

def heap_push(rw h: Heap<int>, v: int):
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
    a := a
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
    for i in (0..n).rev:
        total += 1
    return total

def warmup_then_while(n: int, a: [int]) -> int:
    n := n
    b = [0; n]
    while n > 0:
        b[0] = a.sum()
        n -= 1
    return b.len

def dict_has(d: Dict<int, int>, key: int) -> bool:
    return d.has(key)

def dsu_find(rw d: DSU, i: int) -> int:
    return d.find(i)

class CustomSort243:
    def sort(ro self):
        0

def custom_sort(a: CustomSort243):
    a.sort()

def capture(ro a: [int]) -> fn() -> int:
    return () => a[0]

def print_scalars():
    print(1, 2)

# call-site substitution and returned sizes.
def sum_ro(ro a: [int]) -> int:
    return a.sum()

def make_array(n: int) -> [int]:
    return [0; n]

def relay(n: int, m: int) -> int:
    generated = make_array(n)
    for i in m:
        sum_ro(generated)
    return sum_ro(generated)

def nested_copy(ro a: [[int]]) -> int:
    b = a
    b[0][0] = 1
    return b.len

def rectangular(n: int, m: int) -> int:
    matrix = [[0; m]; n]
    return nested_copy(matrix)

def ragged(n: int, m: int) -> int:
    matrix = [[0; n], [0; m]]
    return nested_copy(matrix)

def triple_copy(a: [[[int]]]) -> int:
    a := a
    a[0][0][0] = 1
    return a.len

def halving(n: int):
    n := n
    while n > 0:
        n /= 2

def skip_update(n: int):
    n := n
    while n > 0:
        if n == 2:
            continue
        n -= 1

def reset_counter(n: int):
    n := n
    while n > 0:
        n = in
        n -= 1

def zero_halving(n: int):
    n := n
    while n >= 0:
        n /= 2

def recurse_half(n: int) -> int:
    if n <= 1:
        return 1
    return recurse_half(n / 2)

def recurse_unproved(n: int) -> int:
    return recurse_unproved(n)

def recurse_zero(n: int) -> int:
    if n < 0:
        return 0
    return recurse_zero(n / 2)

def cycle_a(n: int) -> int:
    return cycle_b(n)

def cycle_b(n: int) -> int:
    return cycle_a(n)

def twice_read(n: int):
    x = in
    y = in
    relay(x, y)

relay(n, m)
rectangular(n, m)

def replaced_shape(n: int, m: int) -> int:
    rows = [[0]; n]
    rows[0] = [0; m]
    return nested_copy(rows)

def recurse_growing(n: int) -> int:
    if n <= 0:
        return 0
    return recurse_growing(n + 1)

def recurse_rebound(n: int) -> int:
    if n <= 0:
        return 0
    n = in
    return recurse_rebound(n - 1)

def subtract_two(n: int):
    n := n
    while n >= 1:
        n -= 2


def recurse_to_zero(n: int) -> int:
    if n <= 0:
        return 0
    return recurse_to_zero(n / 2)

# The size of a previously evaluated fill/index must not survive a mutation.
grid = [[0]]

def grow_grid(n: int) -> int:
    rw grid
    grid[0] = [0; n]
    return 1

def filled_after_effect(n: int) -> int:
    filled = [grid; grow_grid(n)]
    return filled.len

def indexed_after_effect(n: int) -> int:
    return copy_value(grid[grow_grid(n) - 1])

def recurse_empty() -> int:
    return recurse(0)

class ArrayBox246:
    values: [int]
    def __init__(self, values: [int]):
        values := values
        values[0] = 1
        self.values = values

def construct_box(ro values: [int]) -> ArrayBox246:
    return ArrayBox246(values)

def ignore_tuple(value: (int, [int])):
    0

def pass_tuple(value: (int, [int])):
    ignore_tuple(value)
