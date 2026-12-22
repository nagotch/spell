#!/usr/bin/env python3
"""Check compile-time out-of-bounds errors across CLI modes."""
import os
import pty
import subprocess
import tempfile
from pathlib import Path

SPELL = Path(__file__).resolve().parents[1] / "src" / "spell"


def compile_stderr(work, name, source, extra_args, env=None):
    path = work / name
    path.write_text(source)
    out = work / (name + ".out")
    result = subprocess.run(
        [str(SPELL), *extra_args, "-o", str(out), str(path)],
        cwd=work,
        env=env,
        capture_output=True,
        text=True,
        timeout=30,
    )
    return result


def compile_pty_stderr(work, name, source, extra_args, env):
    path = work / name
    path.write_text(source)
    out = work / (name + ".out")
    master, slave = pty.openpty()
    proc = subprocess.Popen(
        [str(SPELL), *extra_args, "-o", str(out), str(path)],
        cwd=work,
        env=env,
        stdout=subprocess.DEVNULL,
        stderr=slave,
    )
    os.close(slave)
    chunks = []
    while True:
        try:
            data = os.read(master, 4096)
            if not data:
                break
            chunks.append(data)
        except OSError:
            break
    os.close(master)
    proc.wait(timeout=30)
    return proc.returncode, b"".join(chunks).decode("utf-8", "replace")


def main():
    with tempfile.TemporaryDirectory() as td:
        work = Path(td)

        # Senpai's reproduction case across -S, --debug -S, --submit -S, and -o
        repro = "a=[1,2,3,4,5,6,7,8,9,10]\n<<a[10]\n"
        for tag, extra in (
            ("asm", ["-S"]),
            ("debug", ["--debug", "-S"]),
            ("submit", ["--submit", "-S"]),
            ("link", []),
        ):
            res = compile_stderr(work, f"repro_{tag}.sp", repro, extra)
            assert res.returncode == 1, (tag, res.returncode, res.stderr)
            assert f"repro_{tag}.sp:2:" in res.stderr, (tag, res.stderr)
            assert "エラー: 添え字10は長さ10の範囲外です" in res.stderr, (tag, res.stderr)
            assert "警告:" not in res.stderr, (tag, res.stderr)
            assert "\x1b[" not in res.stderr, (tag, res.stderr)
            assert res.stderr.count("エラー:") == 1, (tag, res.stderr)

        # Terminal color detection: red ANSI when stderr is a tty, plain otherwise
        rc, pty_out = compile_pty_stderr(
            work, "repro_pty.sp", repro, ["-S"],
            dict(os.environ, TERM="xterm-256color"),
        )
        assert rc == 1, (rc, pty_out)
        assert "\x1b[1;31mエラー:\x1b[0m 添え字10は長さ10の範囲外です" in pty_out, pty_out
        assert "\x1b[1;31m^^\x1b[0m" in pty_out, pty_out

        rc, pty_nocolor = compile_pty_stderr(
            work, "repro_nocolor.sp", repro, ["-S"],
            dict(os.environ, TERM="xterm-256color", NO_COLOR="1"),
        )
        assert rc == 1, (rc, pty_nocolor)
        assert "\x1b[" not in pty_nocolor, pty_nocolor
        assert "エラー: 添え字10は長さ10の範囲外です" in pty_nocolor, pty_nocolor

        # Run-mode build: stops at compile-time error before running
        home = work / "home"
        home.mkdir()
        run_src = work / "repro_run.sp"
        run_src.write_text(repro)
        run_res = subprocess.run(
            [str(SPELL), str(run_src)],
            cwd=work,
            env=dict(os.environ, HOME=str(home)),
            capture_output=True,
            text=True,
            timeout=30,
        )
        assert run_res.returncode == 1, run_res
        assert "repro_run.sp:2:" in run_res.stderr, run_res.stderr
        assert "エラー: 添え字10は長さ10の範囲外です" in run_res.stderr, run_res.stderr
        assert "警告:" not in run_res.stderr, run_res.stderr
        assert run_res.stderr.count("エラー:") == 1, run_res.stderr

        # Positive cases: provably OOB -> compile error (exit 1)
        positive = [
            ("neg.sp", "a = [1, 2, 3]\n<< a[-4]\n", 2, "添え字-4は長さ3の範囲外です", 1),
            ("empty.sp", "a: [int] = []\n<< a[0]\n", 2, "添え字0は長さ0の範囲外です", 1),
            ("store.sp", "a = [1, 2, 3]\na[3] = 9\n", 2, "添え字3は長さ3の範囲外です", 1),
            ("var_idx.sp", "a = [1, 2, 3]\ni = 3\n<< a[i]\n", 3, "添え字3は長さ3の範囲外です", 1),
            ("str_oob.sp", 's = "abc"\n<< s[3]\n', 2, "添え字3は長さ3の範囲外です", 1),
            ("loop_oob.sp", "a = [1, 2, 3]\nfor i in 0..a.len { << a[i + 1] }\n", 2,
             "ループ変数が2のとき、添え字3は長さ3の範囲外です", 1),
            ("sym_oob.sp", "def get(a: [int]) {\n  if a.len <= 1 { print(a[1]); }\n}\n", 2,
             "添え字1は常に対象の範囲外です", 1),
            ("append_oob.sp", "a = [1, 2]\na.append(3)\n<< a[3]\n", 3,
             "添え字3は長さ3の範囲外です", 1),
            ("input_mul_oob.sp", ">>n::1<=n<=1e5\na=[0]*n\n<<a[n]\n", 3,
             "添え字は常に対象の範囲外です", 1),
            ("input_newarr_oob.sp", ">>n::1<=n<=1e5\na=[0; n]\n<<a[n]\n", 3,
             "添え字は常に対象の範囲外です", 1),
            ("input_mul_store.sp", ">>n::1<=n<=1e5\na=[0]*n\na[n]=1\n", 3,
             "添え字は常に対象の範囲外です", 1),
            ("param_newarr_oob.sp", "def f(n: int) {\n  if n >= 1 {\n    a = [0; n]\n    print(a[n])\n  }\n}\n", 4,
             "添え字は常に対象の範囲外です", 1),
            ("multi.sp", "a = [1, 2]\nb = [3, 4]\n<< a[2]\n<< b[-3]\n", 3,
             "添え字2は長さ2の範囲外です", 1),
        ]
        for name, src, line, snippet, count in positive:
            res = compile_stderr(work, name, src, ["-S"])
            assert res.returncode == 1, (name, res.returncode, res.stderr)
            assert f"{name}:{line}:" in res.stderr, (name, res.stderr)
            assert "エラー:" in res.stderr, (name, res.stderr)
            assert "警告:" not in res.stderr, (name, res.stderr)
            assert snippet in res.stderr, (name, res.stderr)
            assert res.stderr.count("エラー:") == count, (name, res.stderr)

        # Negative cases: in-bounds or unprovable -> 0 errors/warnings
        negative = [
            ("inbounds.sp", "a = [1, 2, 3, 4, 5, 6, 7, 8, 9, 10]\n<< a[9]\n<< a[-10]\n"),
            ("input_mul_ok.sp", ">>n::1<=n<=1e5\na=[0]*n\n<<a[n-1]\n"),
            ("safe_idx.sp", "a = [1, 2, 3]\n<< a?[3]\n"),
            ("param.sp", "def get(a: [int], x: int) -> int { return a[x]; }\n"),
            ("dp.sp", "def get(dp: [int], i: int) -> int { return dp[i - 1]; }\n"),
            ("dyn_len.sp", "def work(n: int) { a = [0; n]; print(a[0]); }\n"),
            ("append_ok.sp", "a = [1, 2]\na.append(3)\n<< a[2]\n"),
            ("grow_rw.sp", "def grow(rw a: [int]) { a.append(3); }\ndef main() { a = [1, 2]; grow(a); print(a[2]); }\n"),
            ("grow_glob.sp", "a = [1, 2]\ndef grow() { a.append(3); }\ngrow()\n<< a[2]\n"),
            ("empty_loop.sp", "a = [1, 2]\nfor i in 0..0 { << a[i + 10] }\n"),
            ("guarded_loop.sp", "a = [1, 2]\nfor i in a.len { if i + 1 < a.len { << a[i + 1] } }\n"),
            ("guarded_if.sp", "a = [1, 2]\nif a.len > 2 { << a[2] }\n"),
        ]
        for name, src in negative:
            res = compile_stderr(work, name, src, ["-S"])
            assert res.returncode == 0, (name, res.returncode, res.stderr)
            assert res.stderr == "", (name, res.stderr)

    print("oob cli errors: all cases passed")


if __name__ == "__main__":
    main()
