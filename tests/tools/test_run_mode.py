"""Exercise the real CLI with an isolated cache and working directory."""
import os
from pathlib import Path
import select
import shutil
import signal
import subprocess
import tempfile

import backend


SPELL = Path(__file__).resolve().parents[2] / "src" / "spell"
# 実行モードがリンクに使うツールと、生成物を決めるコンパイラの部品
LINKER = "clang" if backend.LLVM else "cc"
PART = "runtime.ll" if backend.LLVM else "asm-post"
EXT = backend.EXT


def test_run(work):
    env = dict(os.environ, HOME=str(work))
    cache = work / ".cache" / "spell"

    def run(*args, input="", environment=env):
        return subprocess.run([SPELL, *backend.FLAGS, *args], cwd=work, env=environment,
                              input=input, capture_output=True, text=True, timeout=15)

    def binaries():
        return {p for p in cache.iterdir() if not p.name.startswith(".")}

    program = work / "main.sp"
    program.write_text('print(read_int() + 2);\n')
    result = run("main.sp", input="40\n")
    assert (result.returncode, result.stdout, result.stderr) == (0, "42\n", ""), result
    assert {p.name for p in work.iterdir()} == {"main.sp", ".cache"}
    first, = binaries()
    original = first.stat()
    no_cc = dict(env, PATH=str(work))
    result = run("main.sp", input="10\n", environment=no_cc)
    assert (result.returncode, result.stdout) == (0, "12\n"), result
    assert binaries() == {first} and first.stat().st_ino == original.st_ino

    program.write_text('print(read_int() + 3);\n')
    result = run("main.sp", input="40\n", environment=no_cc)
    assert result.returncode != 0 and f"{LINKER}:" in result.stderr, result
    assert binaries() == {first}
    result = run("main.sp", input="40\n")
    assert (result.returncode, result.stdout) == (0, "43\n"), result
    assert len(binaries()) == 2

    program.write_text('a = args();\nprint(a.len);\nfor s in a { print(s); }\neprint("err");\nexit(42);\n')
    result = run("--debug", "main.sp", "--", "a b", "", "--timeout", "0", "--")
    assert (result.returncode, result.stdout, result.stderr) == (
        42, "6\nmain.sp\na b\n\n--timeout\n0\n--\n", "err\n"), result

    program.write_text(
        "def apply(f: fn(int) -> int, v: int) -> int { return f(v); }\n"
        "def inc(v: int) -> int { return v + 1; }\n"
        "def dec(v: int) -> int { return v - 1; }\n"
        "f = inc; if args().len > 1 { f = dec; }\n"
        "print(apply(f, 41));\n"
    )
    assert run("main.sp").stdout == "42\n"
    assert run("main.sp", "--", "dec").stdout == "40\n"

    program.write_text('debug(42);\n')
    result = run("main.sp")
    assert result.returncode == 0 and "42" in result.stdout + result.stderr, result

    program.write_text('a = [0]; i = 2; if args().len > 999 { i = 0; }\nprint(a[i]);\n')
    result = run("main.sp")
    assert result.returncode == 1 and "main.sp: 2行目" in result.stderr, result

    program.write_text('q = Deque();\nprint(q.front());\n')
    result = run("main.sp")
    assert result.returncode == 1 and "空の Deque" in result.stderr, result

    program.write_text('print(unknown_variable);\n')
    result = run("main.sp")
    explicit = run("-o", "program", "main.sp")
    assert result.returncode != 0 and result.stdout == "", result
    assert result.stderr == explicit.stderr and "unknown_variable" in result.stderr, result
    assert not list(cache.glob(".build-*"))
    assert not (work / "program").exists()

    program.write_text('print(42);\n')
    for args in [
        ("--submit",), ("--debug", "--submit"), ("-C",), ("--complexity", "-S"), ("-S", "--timeout", "0"),
        ("-S", "--"), ("--timeout", "-1"), ("--timeout", "no"), ("--bad",),
    ]:
        result = run("main.sp", *args)
        assert result.returncode != 0 and result.stderr, result
    for flag in ("--timeout", "-o"):
        result = run("main.sp", flag)
        assert result.returncode != 0 and flag in result.stderr, result

    result = run("--submit", "-S", "-o", "submission", "main.sp")
    assert result.returncode == 0 and (work / f"submission{EXT}").is_file(), result
    assert not (work / "submission").exists()
    result = run("-o", "my program", "main.sp")
    assert result.returncode == 0 and not (work / f"my program{EXT}").exists(), result
    assert subprocess.check_output([work / "my program"], text=True) == "42\n"

    # The cache also invalidates when the compiler, asm-post or prelude is replaced.
    copy = work / "spell"
    prelude = work / "prelude.sp"
    shutil.copyfile(SPELL, copy)
    copy.chmod(0o755)
    shutil.copyfile(SPELL.with_name("prelude.sp"), prelude)
    shutil.copy(SPELL.with_name("asm-post"), work / "asm-post")
    if backend.LLVM:
        shutil.copyfile(SPELL.with_name("runtime.ll"), work / "runtime.ll")
    part = work / PART
    shutil.copytree(SPELL.with_name("std"), work / "std", dirs_exist_ok=True)

    def run_copy(environment):
        return subprocess.run([copy, *backend.FLAGS, "main.sp"], cwd=work, env=environment,
                              capture_output=True, text=True, timeout=15)

    assert run_copy(env).stdout == "42\n"
    assert run_copy(no_cc).stdout == "42\n"
    os.utime(copy, (1, 1))
    assert run_copy(no_cc).returncode != 0
    assert run_copy(env).stdout == "42\n"
    os.utime(part, (1, 1))
    assert run_copy(no_cc).returncode != 0
    assert run_copy(env).stdout == "42\n"
    with prelude.open("a") as file:
        file.write("\n")
    assert run_copy(no_cc).returncode != 0
    assert run_copy(env).stdout == "42\n"

    # Editing an imported module, directly or through another one, or std does too.
    (work / "inner.sp").write_text("def g():\n    return 1\n")
    (work / "outer.sp").write_text("from inner import g\n\ndef f():\n    return g()\n")
    (work / "imports.sp").write_text("from outer import f\nprint(f())\n")

    def run_imports(environment):
        return subprocess.run([copy, *backend.FLAGS, "imports.sp"], cwd=work, env=environment,
                              capture_output=True, text=True, timeout=15)

    assert run_imports(env).stdout == "1\n"
    assert run_imports(no_cc).stdout == "1\n"
    (work / "inner.sp").write_text("def g():\n    return 2\n")
    assert run_imports(env).stdout == "2\n"
    with (work / "std" / "core.sp").open("a") as file:
        file.write("\n")
    assert run_imports(no_cc).returncode != 0

    # Place older files in the cache and verify that a hit refreshes the binary
    # even when its previous timestamp would make it the first eviction.
    os.utime(first, (1, 1))
    stale = []
    for i in range(70):
        path = cache / f"{i:016x}"
        path.touch()
        os.utime(path, (100 + i, 100 + i))
        stale.append(path)
    unrelated = cache / "keep-me"
    unrelated.touch()
    program.write_text('print(read_int() + 2);\n')
    result = run("main.sp", input="40\n", environment=no_cc)
    assert (result.returncode, result.stdout) == (0, "42\n"), result
    assert first.exists() and unrelated.exists()
    assert len(binaries() - {unrelated}) == 64
    remaining = [path for path in stale if path.exists()]
    assert remaining and remaining == stale[-len(remaining):]

    # Signals and debug-mode contract traps are explained with a source position.
    for source, line, status, message in [
        ('x = args().len - 1;\nprint(5 % x);\n', 2, 1, "0 で割れません"),
        ('x = args().len - 1;\n\nprint(1 / x);\n', 3, 1, "0 で割れません"),
        ('def f(x: int) -> int { return f(x + 1) + 1; }\nprint(f(0));\n', 1, 139, "スタックあふれ"),
    ]:
        program.write_text(source)
        for extra in ((), ("--timeout", "0")):
            result = run("main.sp", *extra)
            assert result.returncode == status and message in result.stderr, result
            if status == 1:
                assert f"main.sp: {line}行目" in result.stderr, result
            else:
                assert f"main.sp:{line} の付近で発生しました" in result.stderr, result
    program.write_text('exit(136);\n')
    result = run("main.sp")
    assert (result.returncode, result.stderr) == (136, ""), result

    program.write_text('def spin() {\n    n = 0;\n    while true {\n        n += 1;\n    }\n}\nspin();\n')
    result = run("main.sp", "--timeout", "0.15")
    assert result.returncode == 124 and "タイムアウト（0.15 秒）" in result.stderr, result
    assert any(f"main.sp:{line} で止まっていました" in result.stderr for line in (3, 4)), result

    # The unlimited invocation waits for input across the default deadline.
    blocked = work / "blocked.sp"
    blocked.write_text('print(read_int());\n')
    command = [SPELL, *backend.FLAGS, "blocked.sp", "--timeout", "0"]
    with subprocess.Popen(command, cwd=work, env=env,
                          stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                          text=True, start_new_session=True) as unlimited:
        try:
            result = run("main.sp")
            assert result.returncode == 124 and "タイムアウト（5 秒）" in result.stderr, result
            assert unlimited.poll() is None
            assert unlimited.communicate("42\n", timeout=5) == ("42\n", "")
            assert unlimited.returncode == 0
        finally:
            if unlimited.poll() is None:
                os.killpg(unlimited.pid, signal.SIGKILL)

    blocked.write_text('eprint("ready");\nprint(read_int());\n')
    # A background test runner can inherit SIGINT ignored. Recreate the
    # disposition a foreground command gets before sending the group signal.
    with subprocess.Popen(command, cwd=work, env=env,
                          stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                          text=True, start_new_session=True,
                          preexec_fn=lambda: signal.signal(signal.SIGINT, signal.SIG_DFL)) as interrupted:
        try:
            assert select.select([interrupted.stderr], [], [], 5)[0]
            assert interrupted.stderr.readline() == "ready\n"
            # Deliver the same foreground-process-group signal as Ctrl-C.
            os.killpg(interrupted.pid, signal.SIGINT)
            _, stderr = interrupted.communicate(timeout=5)
            assert interrupted.returncode == -signal.SIGINT and "タイムアウト" not in stderr
        finally:
            if interrupted.poll() is None:
                os.killpg(interrupted.pid, signal.SIGKILL)


def test_stdin(work):
    env = dict(os.environ, HOME=str(work))

    def compile_mode(mode):
        subprocess.run([SPELL, *backend.FLAGS, mode, "-o", "program", "main.sp"],
                       cwd=work, env=env, check=True, timeout=15)
        return [work / "program"]

    def run(command, sample):
        return subprocess.run(command, cwd=work, env=env, input=sample,
                              capture_output=True, timeout=15)

    def without_eof(command, sample):
        with subprocess.Popen(command, cwd=work, env=env, stdin=subprocess.PIPE,
                              stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                              start_new_session=True) as child:
            try:
                child.stdin.write(sample)
                child.stdin.flush()
                child.wait(timeout=10)
                return child.returncode, child.stdout.read(), child.stderr.read()
            finally:
                if child.poll() is None:
                    os.killpg(child.pid, signal.SIGKILL)

    program = work / "main.sp"
    program.write_text(
        ">> x-, y;\n"
        ">> a-[2];\n"
        ">> m[1][2];\n"
        ">>> t;\n"
        ">>> ts[2];\n"
        "line = in_line;\n"
        'print(x, y, a, m[0], t, ts, line, sep="|");\n'
    )
    sample = b" -12x3\t4 5 6 7 token two three rest of line\r\n"
    expected = (0, b"-13|3|3 4|6 7|token|two three|rest of line\r\n", b"")
    result = run(compile_mode("--submit"), sample)
    assert (result.returncode, result.stdout, result.stderr) == expected, result
    assert without_eof(compile_mode("--debug"), sample) == expected
    assert without_eof([SPELL, *backend.FLAGS, "main.sp"], sample) == expected

    program.write_text(
        'print(read_token().len);\n'
        'print(read_line().len);\n'
        'print(read_str().len);\n'
        'print(read_ints_dec(2));\n'
        'print(read_token().len, read_line().len, read_str().len);\n'
    )
    for mode in ("--submit", "--debug"):
        command = compile_mode(mode)
        for sample, expected_out in [
            (b"", b"0\n0\n0\n-1 -1\n0 0 0\n"),
            (b"\x00\xff a\r\nrest", b"2\n2\n4\n-1 -1\n0 0 0\n"),
        ]:
            result = run(command, sample)
            assert (result.returncode, result.stdout, result.stderr) == (0, expected_out, b""), result

    program.write_text('s = read_token();\nprint(\n    s[0]\n);\n')
    core = SPELL.parent / "std" / "core.sp"
    access_line = next(number for number, line in enumerate(core.read_text().splitlines(), 1)
                       if line.strip() == "return __char_strs[self._chars[i]];")
    location = f"std/core.sp: {access_line}行目".encode()
    for command in (compile_mode("--debug"), [SPELL, *backend.FLAGS, "main.sp"]):
        result = run(command, b"")
        assert result.returncode == 1 and location in result.stderr, result
        assert "呼び出し元: main.sp: 3行目" in result.stderr.decode(), result

    program.write_text('print(\n    read_ints(2)\n);\n')
    result = without_eof([SPELL, *backend.FLAGS, "main.sp", "--timeout", "0.5"], b"42\n")
    assert result[0] == 124 and result[1] == b"", result
    assert "std/io.sp:" in result[2].decode(), result
    assert "呼び出し元: main.sp:2" in result[2].decode(), result



def test_assembly_output(work):
    env = dict(os.environ, HOME=str(work))
    (work / "main.sp").write_text('print(42);\n')

    def run(*args, environment=env):
        return subprocess.run([SPELL, *backend.FLAGS, *args], cwd=work, env=environment,
                              capture_output=True, text=True, timeout=15)

    def names():
        return {p.name for p in work.iterdir() if p.name != ".cache"}

    # -o writes only the executable; the assembly never lands in the working directory.
    assert run("-o", "main", "main.sp").returncode == 0
    assert names() == {"main.sp", "main"}
    assert subprocess.check_output([work / "main"], text=True) == "42\n"
    assert run("--submit", "-o", "sub", "main.sp").returncode == 0
    assert run("--debug", "-o", "dbg", "main.sp").returncode == 0
    assert names() == {"main.sp", "main", "sub", "dbg"}
    for stale in ("main", "sub", "dbg"):
        (work / stale).unlink()

    # -S alone is named after the input file, not a.out.s.
    assert run("-S", "main.sp").returncode == 0
    assert names() == {"main.sp", f"main{EXT}"}
    assembly = (work / f"main{EXT}").read_text()
    (work / f"main{EXT}").unlink()

    # -S -o writes <out>.s / <out>.ll (or <out> when it already has the extension) and no executable.
    assert run("-S", "-o", "foo", "main.sp").returncode == 0
    assert run("-S", "-o", f"bar{EXT}", "main.sp").returncode == 0
    assert names() == {"main.sp", f"foo{EXT}", f"bar{EXT}"}
    assert (work / f"foo{EXT}").read_text() == (work / f"bar{EXT}").read_text() == assembly
    (work / f"foo{EXT}").unlink()
    (work / f"bar{EXT}").unlink()

    # An input in another directory still writes next to the working directory.
    (work / "sub").mkdir()
    (work / "sub" / "prog.sp").write_text('print(1);\n')
    assert run("-S", "sub/prog.sp").returncode == 0
    assert (work / f"prog{EXT}").is_file() and not (work / "sub" / f"prog{EXT}").exists()
    (work / f"prog{EXT}").unlink()

    # The cache honors an absolute XDG_CACHE_HOME and ignores a relative one.
    xdg = work / "xdg"
    xdg.mkdir()
    result = run("main.sp", environment=dict(env, XDG_CACHE_HOME=str(xdg)))
    assert (result.returncode, result.stdout) == (0, "42\n"), result
    assert [p for p in (xdg / "spell").iterdir() if not p.name.startswith(".")]
    before = {p.name for p in (work / ".cache" / "spell").iterdir()} if (work / ".cache").exists() else set()
    result = run("main.sp", environment=dict(env, XDG_CACHE_HOME="relative"))
    assert (result.returncode, result.stdout) == (0, "42\n"), result
    assert not (work / "relative").exists()
    assert {p.name for p in (work / ".cache" / "spell").iterdir()} != before


with tempfile.TemporaryDirectory() as home:
    test_run(Path(home))
with tempfile.TemporaryDirectory() as home:
    test_stdin(Path(home))
with tempfile.TemporaryDirectory() as home:
    test_assembly_output(Path(home))
print("run mode tests passed")
