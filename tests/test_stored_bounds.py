"""Check stored-value and repeated-read index proofs in submission code."""
from pathlib import Path
import re
import subprocess
import tempfile


SPELL = Path(__file__).resolve().parents[1] / "src" / "spell"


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
    bounds_error("1 1 1\n")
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
    bounds_error("1 8\n")
    factory = dictionary.replace("zero_int", "() => 99")
    assert compile_program(factory) == 2
    bounds_error("0 8\n")


with tempfile.TemporaryDirectory() as directory:
    test_bounds(Path(directory))
