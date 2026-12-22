"""Check branch, decrement, and nested array bounds in submission code."""
from pathlib import Path
import re
import subprocess
import tempfile


SPELL = Path(__file__).resolve().parents[1] / "src" / "spell"


def test_bounds(work):
    def run(args, data=""):
        return subprocess.run(args, cwd=work, input=data, text=True, capture_output=True,
                              timeout=15)

    def checks(source):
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

    def outside(data):
        result = run(["./test"], data)
        assert result.returncode != 0 and "範囲外" in result.stderr, result

    decrement = """>>n
v = [7; n]
>>a b :: 1 <= a <= n && 1 <= b <= n
a--
b--
print(v[a], v[b])
"""
    assert checks(decrement) == 0
    output("3 1 3\n", "7 7\n")
    assert checks(decrement.replace("v = [7; n]\n", "").replace(
        "print(", "n--; v = [7; n]; print(")) >= 1
    outside("3 1 3\n")
    borrow = "def change(rw a: int) { a = 3; }\n"
    assert checks(borrow + decrement.replace("a--", "change(a)\na--")) >= 1
    outside("1 1 1\n")
    assert checks(borrow + decrement.replace("print(", "change(b)\nprint(")) >= 1
    outside("1 1 1\n")
    overflow = """>>a :: a <= 1
a--
v = [7]
print(v[a])
"""
    assert checks(overflow) == 1
    outside("-9223372036854775808\n")

    sliced = """>>n :: 1 <= n <= 20
>>a[n]
if n > 8 { a = a[:8]; n = 8; }
i@n: print(a[i])
"""
    assert checks(sliced) == 0
    output("1 7\n", "7\n")
    output("8 1 2 3 4 5 6 7 8\n", "1\n2\n3\n4\n5\n6\n7\n8\n")
    output("9 1 2 3 4 5 6 7 8 9\n", "1\n2\n3\n4\n5\n6\n7\n8\n")
    assert checks(sliced.replace("if n > 8 { a = a[:8]; n = 8; }",
                                 "?n>8:a=a[:8];n=8")) == 1
    outside("1 7\n")
    assert checks(sliced.replace("n = 8", "n = 9")) == 1
    outside("9 1 2 3 4 5 6 7 8 9\n")

    matrix = """>>n m
c = [[0; n]; n]
@m:
    >>a b :: 0 <= a < n && 0 <= b < n
    if a > b { a,b = b,a; }
    c[a][b]++
    print(c[a][b])
"""
    assert checks(matrix) == 0
    output("2 3 1 0 0 1 1 1\n", "1\n2\n1\n")
    output("0 0\n", "")
    shorter = matrix.replace("    c[a][b]++", "    c[a] = [0]\n    c[a][b]++")
    assert checks(shorter) >= 1
    outside("2 1 0 1\n")
    row_borrow = "def reset(rw row: [int]) { row = [0]; }\n"
    assert checks(row_borrow + shorter.replace("c[a] = [0]", "reset(c[a])")) >= 1
    outside("2 1 0 1\n")
    appended = matrix.replace("    c[a][b]++", "    c[a].append(9)\n    c[a][b]++")
    assert checks(appended) >= 1
    output("2 1 0 1\n", "1\n")

    bounded = """>>h :: 1 <= h <= 1000
s = [7; h]
to_h = h
while to_h > 1 { to_h--; }
i@0..to_h: print(s[i])
"""
    assert checks(bounded) == 0
    output("1\n", "7\n")
    output("1000\n", "7\n")


with tempfile.TemporaryDirectory() as directory:
    test_bounds(Path(directory))
