"""Check stored-value and repeated-read index proofs in submission code."""
from pathlib import Path
import re
import subprocess
import tempfile


SPELL = Path(__file__).resolve().parents[2] / "src" / "spell"


def test_bounds(work):
    def run(args, data=""):
        return subprocess.run(args, cwd=work, input=data, text=True, capture_output=True,
                              timeout=15)

    def compile_program(source):
        (work / "test.sp").write_text(source)
        compiled = run([SPELL, "-S", "-o", "test", "test.sp"])
        assert compiled.returncode == 0, compiled.stderr
        assembly = (work / "test.s").read_text()
        main = assembly.split("\nmain:\n", 1)[1]
        main = re.split(r"\n(?=[_a-zA-Z][\w.$]*:)", main, maxsplit=1)[0]
        linked = run(["cc", "-o", "test", "test.s"])
        assert linked.returncode == 0, linked.stderr
        return len(re.findall(r"^\s+j\w+ __rt_spell_index_error$", main, re.M))

    def output(data, expected):
        result = run(["./test"], data)
        assert (result.returncode, result.stdout) == (0, expected), result

    def bounds_error(data):
        result = run(["./test"], data)
        assert result.returncode != 0 and "範囲外" in result.stderr, result

    repeated = """>>n i v
items = [v]
a = [7; n]
if 0 <= items[i] && items[i] < a.len {
    a[items[i]] += 1
    print(a[items[i]])
}
"""
    # The first items[i] must still check i. Later reads see an unchanged
    # items array, even though the body writes to a.
    assert compile_program(repeated) == 1
    output("1 0 0\n", "8\n")
    output("1 -1 0\n", "8\n")
    output("0 0 0\n", "")
    bounds_error("1 1 0\n")
    changed = repeated.replace("    a[items[i]] += 1",
                               "    items[0] = n")
    assert compile_program(changed) >= 2
    bounds_error("1 0 0\n")
    borrowed = "def change(rw b: [int], x: int) { b[0] = x; }\n" + changed.replace(
        "items[0] = n", "change(items, n)")
    compile_program(borrowed)
    bounds_error("1 0 0\n")

    # Normal return from same bounds i for the read of items. The value
    # tests then bound the result of that read for the access to a.
    combined = """>>n i v
d = DSU(n)
items = [v; n]
a = [7; n]
if d.same(i, i) && 0 <= items[i] && items[i] < a.len {
    print(a[items[i]])
}
"""
    assert compile_program(combined) == 0
    output("1 0 0\n", "7\n")
    changed_length = "def clear(rw b: [int]) { b = []; }\n" + combined.replace(
        "    print", "    clear(items)\n    print")
    assert compile_program(changed_length) >= 1
    bounds_error("1 0 0\n")
    changed_value = "def change(rw b: [int], x: int) { b[0] = x; }\n" + combined.replace(
        "    print", "    change(items, n)\n    print")
    assert compile_program(changed_value) >= 1
    bounds_error("1 0 0\n")
    changed_count = combined.replace(
        "if d.same", "alias = d\nalias._ps = [-1, -1]\nif d.same")
    assert compile_program(changed_count) >= 1
    bounds_error("1 1 0\n")

    short = """>>n i flag
a = [7; n]
if flag == 1 || a?[i] {
    print(a[i])
}
"""
    compile_program(short)
    bounds_error("0 0 1\n")
    output("0 0 0\n", "")
    output("1 0 0\n", "7\n")
    assert compile_program(short.replace("flag == 1 || ", "")) == 0

    graph = """>>n where(n >= 1)
>>a- b- :: 0 <= a < n && 0 <= b < n
g = [[]; n]
g[a].append(b)
g[b].append(a)
seen = [7; n]
q = Deque()
q <- 0
if q {
    v <- q
    print(seen[v])
    for u in g[v] { print(seen[u]); }
}
"""
    graph_checks = compile_program(graph)
    assert graph_checks == 0, graph_checks
    output("1 1 1\n", "7\n7\n7\n")
    output("2 1 2\n", "7\n7\n")
    signed = graph.replace(">>a- b- :: 0 <= a < n && 0 <= b < n", ">>a b")
    assert compile_program(signed) == 2
    output("2 0 -2\n", "7\n7\n7\n")
    bounds_error("2 0 2\n")
    corrupt = graph.replace("if q {", "alias = q\nalias <- n\nif q {\n    unused <- q")
    compile_program(corrupt)
    output("1 1 1\n", "7\n7\n7\n")
    replace_row = "def reset(rw row: [int], x: int) { row = [x]; }\n" + graph.replace(
        "seen = [7; n]", "reset(g[0], n)\nseen = [7; n]")
    compile_program(replace_row)
    bounds_error("1 1 1\n")

    dictionary = """>>n key
keys = [8; n]
d = Dict<int, int>(zero_int)
i, x @ keys.enum: d[x] = i + 1
a = [7; keys.len + 1]
a = a.cumsum
print(a[d[key]], a[d[key] - 1])
"""
    assert compile_program(dictionary) == 0
    output("0 8\n", "7 7\n")
    output("1 8\n", "14 7\n")
    output("1 9\n", "7 14\n")
    alias = dictionary.replace("print(", "other = d\nother[key] = a.len\nprint(")
    assert compile_program(alias) == 2
    output("1 8\n", "14 7\n")
    factory = dictionary.replace("zero_int", "() => 99")
    assert compile_program(factory) == 2
    bounds_error("0 8\n")

    tuples = """>>n m
edges = []
@m:
    >>u v c :: 0 <= u < n && 0 <= v < n
    edges <- (c, u, v)
edges.sort()
dp = [7; n]
updates = []
x@edges:
    c, u, v = x
    updates <- (v, dp[u] + c)
    updates <- (u, dp[v] + c)
x@updates:
    k, value = x
    print(k, value, dp[k])
"""
    assert compile_program(tuples) == 0
    output("0 0\n", "")
    output("2 2\n0 1 9\n1 0 3\n", "0 10 7\n1 10 7\n1 16 7\n0 16 7\n")
    unverified = tuples.replace("edges.sort()", "edges <- (0, n, n)\nedges.sort()")
    assert compile_program(unverified) >= 2
    bounds_error("2 0\n")
    borrowed = "def replace(rw a: [(int,int,int)], n: int) { a[0] = (0,n,n); }\n" + (
        tuples.replace("edges.sort()", "replace(edges, n)\nedges.sort()"))
    assert compile_program(borrowed) >= 2
    bounds_error("2 1\n0 1 9\n")
    overwritten = tuples.replace("edges.sort()", "edges.sort()\nedges[0] = (0,n,n)")
    assert compile_program(overwritten) >= 2
    bounds_error("2 1\n0 1 9\n")
    comparator = tuples.replace("edges.sort()", "edges.sort_with((a, b) => a[0] < b[0])")
    assert compile_program(comparator) >= 2
    output("2 1\n0 1 9\n", "1 16 7\n0 16 7\n")
    shifted = tuples.replace("dp = [7; n]", "n = 1\ndp = [7; n]")
    # Assignment to the bound invalidates the collection certificate.
    assert compile_program(shifted) >= 1
    bounds_error("2 1\n0 1 9\n")

    decrement = """>>n :: n >= 1
>>a[n] where(all(1 <= v <= n for v in a))
x@a:x--
cnt = [0; n]
x@a:cnt[x]++
print(cnt)
"""
    assert compile_program(decrement) == 0
    output("1\n1\n", "1\n")
    output("3\n1 3 3\n", "1 0 2\n")
    partial = decrement.replace("x@a:x--", "x@a:{ x--; break; }")
    assert compile_program(partial) >= 1
    bounds_error("2\n1 2\n")
    duplicate = decrement.replace("x@a:x--", "x@a:{ x--; x--; }")
    assert compile_program(duplicate) >= 1
    output("1\n1\n", "1\n")  # -1 remains a valid negative index.
    resize = decrement.replace("x@a:x--", "x@a:{ x--; a <- n + 1; break; }")
    assert compile_program(resize) >= 1
    bounds_error("2\n1 2\n")
    borrowed = "def replace(rw a: [int], n: int) { a[0] = n; }\n" + (
        decrement.replace("cnt = ", "replace(a, n)\ncnt = "))
    assert compile_program(borrowed) >= 1
    bounds_error("1\n1\n")
    copy = decrement.replace("cnt = ", "b = a\nb[0] = n\ncnt = ")
    output_checks = compile_program(copy)
    assert output_checks == 0, output_checks
    output("1\n1\n", "1\n")
    alias = decrement.replace("print(cnt)", """q = Deque()
q <- 0
other = q
other <- n
unused <- q
i <- q
print(cnt[a[i]])
""")
    assert compile_program(alias) >= 1
    output("1\n1\n", "1\n")

    windows = """>>n :: 1 <= n <= 200000
>>>s
cnt = 0
x@s:?x == "1":cnt++
a = [7; n + 1]
i@0..=(n-cnt): print(a[i+cnt])
"""
    assert compile_program(windows) == 1
    output("1\n1\n", "7\n")
    bounds_error("1\n11\n")
    bounded = windows.replace("i@0", "?cnt<=n: i@0")
    assert compile_program(bounded) == 0
    output("1\n0\n", "7\n7\n")

    sentinel = """>>W
dp = [0, 1]
ans = dp.len - 1
@?dp[ans]>W:ans--
print(ans)
"""
    assert compile_program(sentinel) == 1
    output("0\n", "0\n")
    bounds_error("-1\n")


with tempfile.TemporaryDirectory() as directory:
    test_bounds(Path(directory))
