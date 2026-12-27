"""Exercise input constraints through both execution and submission."""
import os
from pathlib import Path
import subprocess
import tempfile

import backend


SPELL = Path(__file__).resolve().parents[2] / "src" / "spell"


def test_constraints(work):
    program = work / "main.sp"
    # spell の実行モードは $HOME/.cache/spell に書く（XDG_CACHE_HOME は見ない）
    env = dict(os.environ, HOME=str(work))

    def run(args, data=""):
        return subprocess.run(args, cwd=work, env=env, input=data,
                              capture_output=True, text=True, timeout=15)

    def compile_source(source, *flags):
        program.write_text(source)
        return run([SPELL, *backend.FLAGS, "-S", "-o", "program", *flags, program])

    def assembly(source, *flags):
        result = compile_source(source, *flags)
        assert result.returncode == 0, result
        return backend.without_comments((work / f"program{backend.EXT}").read_text())

    def check_columns(asm):
        return backend.bounds_checks(asm, rest=True)

    # debug の生成物に制約違反の検査が残るか。LLVM IR は関数名を持たないので文言で見る
    def constraint_check(asm):
        if backend.LLVM:
            return "".join(f"\\{byte:02X}" for byte in "制約違反".encode()) in asm
        return "__spell_input_constraint_failed" in asm

    def run_program(source, data=""):
        program.write_text(source)
        return run([SPELL, *backend.FLAGS, program], data)

    def debug_failure(source, data, *words):
        result = run_program(source, data)
        assert result.returncode == 1 and result.stdout == "", result
        assert all(word in result.stderr for word in words), result

    def debug_output(source, data, output):
        result = run_program(source, data)
        assert (result.returncode, result.stdout, result.stderr) == (0, output, ""), result

    scalar = ">>n where(n >= 1)\n>>c- :: 0 <= c < n\n<<c\n"
    debug_failure(scalar, "0\n", "行 1", "n >= 1", "実値 0, 1")
    shadow_exit = "def exit(code: int) {}\ndef __spell_exit(code: int) {}\n"
    debug_failure(shadow_exit + scalar, "0\n", "行 3", "制約違反")
    debug_failure(scalar, "3 0\n", "行 2", "0 <= c < n", "実値 0, -1")
    debug_failure(scalar, "3 4\n", "行 2", "0 <= c < n", "実値 3, 3")
    assembly(scalar, "--debug")
    built = run(backend.link_command("program"))
    assert built.returncode == 0, built
    result = run(["./program"], "3 0\n")
    assert result.returncode == 1 and "実値 0, -1" in result.stderr, result

    array = (
        ">>n\n>>a-[n] where(all(0 <= v && v < n for v in a))\n"
        "cnt = [0; n]\nx@a: cnt[x]++\n<<cnt\n"
    )
    debug_failure(array, "3 1 2 4\n", "行 2", "all(", "添字 2", "実値 3, 3")
    result = run([SPELL, *backend.FLAGS, program], "0\n")
    assert (result.returncode, result.stdout, result.stderr) == (0, "\n", ""), result
    result = run([SPELL, *backend.FLAGS, program], "3 1 2 3\n")
    assert (result.returncode, result.stdout, result.stderr) == (0, "1 1 1\n", ""), result
    assert check_columns(assembly(array, "--submit")) + 1 == check_columns(
        assembly(array.replace(" where(all(0 <= v && v < n for v in a))", "")))

    nested = (
        ">>n\n>>a[n] :: all(0 <= v < n for v in a)\n"
        ">>i\nb = [0; n]\n<<b[a[i]]\n"
    )
    nested_checks = check_columns(assembly(nested))
    assert nested_checks >= 1
    assert nested_checks + 1 == check_columns(
        assembly(nested.replace(" :: all(0 <= v < n for v in a)", "")))

    chain = (
        ">>n\nl = [0; n]\nr = [0; n]\n"
        "i@n: >>l[i] r[i] :: 0<=l[i]<r[i]<=1e9\n<<l r\n"
    )
    debug_output(chain, "2 0 1 3 4\n", "0 3 1 4\n")
    debug_failure(chain, "2 0 1 3 2\n", "行 4", "0<=l[i]<r[i]<=1e9", "実値 3, 2")
    debug_failure(chain, "1 0 1000000001\n", "行 4", "実値 1000000001, 1000000000")
    submitted_chain = assembly(chain, "--submit")
    plain_chain = assembly(chain.replace(" :: 0<=l[i]<r[i]<=1e9", ""), "--submit")
    assert not constraint_check(submitted_chain)
    assert len(submitted_chain.splitlines()) == len(plain_chain.splitlines())

    indexed = ">>n i\n>>a[n] where(0 <= a[i] < n)\nb = [42; n]\n<<b[a[i]]\n"
    debug_output(indexed, "2 -1 0 1\n", "42\n")
    debug_failure(indexed, "2 1 0 2\n", "行 2", "0 <= a[i] < n", "実値 2, 2")
    # The proof saves only the outer check. The erased constraint read
    # cannot establish that evaluating a[i] itself is safe.
    indexed_asm = assembly(indexed, "--submit")
    plain_indexed = indexed.replace(" where(0 <= a[i] < n)", "")
    assert not constraint_check(indexed_asm)
    assert check_columns(indexed_asm) + 1 == check_columns(assembly(plain_indexed))
    for data in ("2 2 0 1\n", "2 -3 0 1\n", "0 0\n"):
        debug_failure(indexed, data, "範囲外", "2行目")

    literal = indexed.replace("a[i]", "a[-1]")
    debug_output(literal, "2 0 0 1\n", "42\n")
    plain_literal = plain_indexed.replace("a[i]", "a[-1]")
    assert check_columns(assembly(literal)) < check_columns(assembly(plain_literal))

    for change, data in [
        ("a[i] = n", "2 0 0 1\n"),
        ("a[i] += n", "2 0 0 1\n"),
        ("i = 1", "2 0 0 2\n"),
        ("a = [n; n]", "2 0 0 1\n"),
    ]:
        changed = indexed.replace("<<b[a[i]]", f"{change}\n<<b[a[i]]")
        changed_plain = changed.replace(" where(0 <= a[i] < n)", "")
        assert check_columns(assembly(changed)) == check_columns(assembly(changed_plain))
        debug_failure(changed, data, "範囲外", "5行目")

    # A proof about the original array must survive neither a shrink nor a
    # write through an explicit writable borrow or an iteration variable.
    shrink = ">>n i\n>>a[n] where(0 <= i < a.len)\na = a[:0]\n<<a[i]\n"
    borrow = (
        "def change(rw a: [int], n: int) { a[0] = n; }\n"
        ">>n\n>>a[n] where(all(0 <= v < n for v in a))\n"
        "change(a, n)\nb = [0; n]\n<<b[a[0]]\n"
    )
    writeback = borrow.replace("change(a, n)", "x@a: x = n")
    update = borrow.replace("change(a, n)", "a[0] += n")
    for source, data in [
        (shrink, "2 1 5 6\n"), (borrow, "2 0 1\n"),
        (writeback, "2 0 1\n"), (update, "2 0 1\n"),
    ]:
        assert check_columns(assembly(source)) >= 1
        debug_failure(source, data, "範囲外")

    # A new input inside a branch or loop cannot establish a postcondition
    # on paths that skip it.
    branch = (
        ">>n i flag\na = [0; n]\n"
        "?flag:\n    >>x where(0 <= i < n)\n<<a[i]\n"
    )
    assert check_columns(assembly(branch)) == 1
    both = branch.replace("<<a[i]", "|:\n    >>y :: 0 <= i < n\n<<a[i]")
    assert check_columns(assembly(both)) == 0

    sorted_input = (
        ">>n\n>>a- b- where(0 <= a < n && 0 <= b < n)\n"
        "?a > b: a, b = b, a\nx = [0; n]\n<<x[a] x[b]\n"
    )
    assert check_columns(assembly(sorted_input)) == 0

    invalid = [
        (">>n a b where(n < a && a <= b && b <= n)\n", "矛盾"),
        (">>n where(n >= 1)\n>>a[n] where(all(1 <= v <= 0 for v in a))\n", "矛盾"),
        (">>n where(n >= 1 && n <= 0)\n", "矛盾"),
        (">>n where(n != 1 && n == 1)\n", "矛盾"),
        (">>n where(read_int() < n)\n", "制約"),
        (">>n where(n++ < 2)\n", "制約"),
        (">>n where(n.foo < 2)\n", "制約"),
        (">>n where(n.len < 2)\n", "組込み配列"),
        (">>n where(n[0] < 2)\n", "整数配列"),
        ("i = (0, 0)\n>>a[1] where(a[i] < 2)\n", "添字には整数"),
        (">>a[1] where(a[0 + 0] < 2)\n", "]"),
        (">>n where(n < 2 || n > 3)\n", "エラー"),
    ]
    for source, message in invalid:
        for flags in [("--submit",), ("--debug",)]:
            result = compile_source(source, *flags)
            assert result.returncode != 0 and message in result.stderr, result

    where = (
        "def assume(x: int) -> int { return x + 1; }\n"
        ">>where\n>>x where\n>>y where(where >= 0)\n"
        "<<assume(where) + x + y\n"
    )
    result = run_program(where, "1 2 3 4\n")
    assert (result.returncode, result.stdout, result.stderr) == (0, "10\n", ""), result

    unchecked = assembly(scalar, "--submit")
    plain = assembly(">>n\n>>c-\n<<c\n", "--submit")
    assert unchecked == plain
    assert constraint_check(assembly(scalar, "--debug"))
    result = run(backend.link_command("program"))
    assert result.returncode == 0, result
    assert run(["./program"], "3 1\n").stdout == "0\n"


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as directory:
        test_constraints(Path(directory))
