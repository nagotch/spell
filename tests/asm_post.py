#!/usr/bin/env python3
"""Compare asm-post with C in both modes and check self-application.

Run with nix develop -c python3 tests/asm_post.py.
"""

from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
import json
import os
import shutil
import subprocess
import tempfile

from run import Context, ROOT, load_cases


SRC = ROOT / "src"
PASSES = {"indent": "add_indent", "labels": "shorten_labels", "peephole": "peephole"}
FIXTURES = {
    "empty": b"",
    "format": b".text\n\n\tret\n  ret\nfoo:\nfoo: nop\n.zero 8\n.byte 1, 2\n.quad foo + 1\nret",
    "labels": (
        '.global exported\nmain:\nexported:\n__rt_spell_helper:\nspell_g_data:\n'
        'long_name:\nlong_name2:\n.ignored:\n.used:\n.dup:\n.dup:\n.keep: nop\n'
        'call L0\ncall L1\n.quad long_name + long_name2 + .used + xFF\n'
        '.byte 0xFF\n.ascii "日本語\\" .ignored long_name"\nxFF:'
    ).encode(),
    "peephole": (
        b".text\npush rax\npop rax\npush rax\npop rbx\npush rax\nlabel:\npop rbx\n"
        b"push rax\n\npop rbx\npush rsp\npop rsp\npush rbp\npop rax\n"
        b"mov rax, -2147483648\npush rax\nmov rax, 2147483647\npush rax\nxor rax, rax\n"
        b"mov rax, -2147483649\npush rax\nmov rax, 2147483648\npush rax\nxor rax, rax\n"
        b"mov rax, 7\npush rax\ncall helper\nxor rax, rax\n"
        b"mov rax, 9\npush rax\npop rax\npush rdx\n.section .bss\npop rax\n"
        b".text\nmov rax, 2\nmov rax, 4\nmov rax, rdi\nmov rdi, rax\nmov rbx, 8\nmov rbx, rbx"
    ),
}


def command(work, argv, env=None, status=0, quiet=True):
    argv = list(map(str, argv))
    log = work / "commands.jsonl"
    with log.open("a") as stream:
        print(json.dumps({"argv": argv, "env": env and {
            k: v for k, v in env.items() if k.startswith("SPELL_")
        }}), file=stream, flush=True)
        result = subprocess.run(argv, cwd=work, env=env, capture_output=True, timeout=60)
        print(json.dumps({"status": result.returncode,
                          "stdout": os.fsdecode(result.stdout),
                          "stderr": os.fsdecode(result.stderr)}), file=stream)
    if result.returncode != status or (quiet and result.stdout):
        raise RuntimeError(f"unexpected exit status or stdout in {log}")
    return result


def compare(work, expected, actual):
    a = (work / expected).read_bytes()
    b = (work / actual).read_bytes()
    if a != b:
        offset = next((i for i, pair in enumerate(zip(a, b), 1) if pair[0] != pair[1]),
                      min(len(a), len(b)) + 1)
        raise RuntimeError(f"{work}: {expected} and {actual} first differ at byte {offset}")


# expected.s は生アセンブリに C 版を掛けたもの。通常経路の出力も一致させる
def capture(work, oracle, source, flags, env):
    command(work, [SRC / "spell", "--backend=asm", *flags, "--raw-asm", "-S", "-o", "raw", source], env)
    command(work, [oracle, "all", "raw.s", "expected.s"])
    command(work, [SRC / "spell", "--backend=asm", *flags, "-S", "-o", "captured", source], env)
    compare(work, "expected.s", "captured.s")


def diagnose(work, root, input_name):
    for stage in reversed(PASSES):
        expected = f"c-{stage}.s"
        actual = f"spell-{stage}.s"
        command(work, [root / "oracle", stage, input_name, expected])
        command(work, [root / stage, input_name, actual])
        compare(work, expected, actual)
        input_name = expected


def compare_post(work, binary, actual, root):
    command(work, [binary, "raw.s", actual])
    try:
        compare(work, "expected.s", actual)
    except RuntimeError:
        diagnose(work, root, "raw.s")
        raise


def stages(root):
    source = (SRC / "asm_post.sp").read_text().split("\ndef main():\n")[0]
    for stage, function in PASSES.items():
        stage_source = root / f"{stage}.sp"
        stage_source.write_text(source + f"""

def main():
    argv = args()
    input = read_file(argv[1])
    if not input.ok or not write_file(argv[2], {function}(input.text)):
        exit(1)
""")
        command(root, [SRC / "spell", "--backend=asm", "-o", stage, stage_source])
        for label, raw in FIXTURES.items():
            work = root / f"{stage}-{label}"
            work.mkdir()
            (work / "input.s").write_bytes(raw)
            command(work, [root / "oracle", stage, "input.s", "expected.s"])
            command(work, [root / stage, "input.s", "actual.s"])
            compare(work, "expected.s", "actual.s")


def fixed_point(root, mode, env):
    work = root / mode
    work.mkdir()
    source = SRC / "asm_post.sp"
    capture(work, root / "oracle", source, [], env)
    command(work, [SRC / "spell", "--backend=asm", "-S", "-o", "asm-post", source], env)
    command(work, [SRC / "spell", "--backend=asm", "-o", "asm-post", source], env)
    compare(work, "expected.s", "asm-post.s")
    p1 = work / "asm-post"
    p2 = work / "asm-post-stage2"
    compare_post(work, p1, "s1.s", root)
    command(work, ["cc", "-o", p2, "-x", "assembler", "s1.s"])
    compare_post(work, p2, "s2.s", root)
    compare(work, "s1.s", "s2.s")
    return p1, p2


def cli_contract(root, cli):
    work = root / "cli"
    work.mkdir()
    (work / "empty").touch()
    (work / "nul").write_bytes(b"prefix\x00suffix")
    for argv, diagnostic in [
        ([], f"usage: {cli} INPUT OUTPUT"),
        (["missing", "unused"], "read: missing"),
        (["empty", "missing-dir/out"], "write: missing-dir/out"),
        (["nul", "unused"], "read: nul: NUL byte"),
    ]:
        result = command(work, [cli, *argv], status=1)
        if result.stderr != (diagnostic + "\n").encode():
            raise RuntimeError(f"{work}: unexpected diagnostic {result.stderr!r}")
    command(work, [cli, "empty", "out"])
    compare(work, "empty", "out")
    if (work / "unused").exists():
        raise RuntimeError(f"{work}: failed input produced an output")


def corpus_case(root, case, mode, binaries):
    work = Path(tempfile.mkdtemp(prefix=f"{case.name[:40]}.{mode}.", dir=root))
    ctx = Context(case, mode, work, SRC / "spell", None, None)
    (work / "main.sp").write_bytes(case.source())
    for section in case.all("env"):
        ctx.env.update(a.split("=", 1) for a in section.args)
    flags = [arg for section in case.all("flags") for arg in section.args]
    capture(work, root / "oracle", "main.sp", flags, ctx.env)
    for i, binary in enumerate(binaries, 1):
        compare_post(work, binary, f"s{i}.s", root)
    size = (work / "raw.s").stat().st_size
    shutil.rmtree(work)
    return size, case.ident


def main():
    root = Path(tempfile.mkdtemp(prefix="spell-asm-post.", dir="/tmp"))
    print(f"Verification files: {root}", flush=True)
    command(root, ["make", "-C", SRC, "spell", "asm-post"], quiet=False)
    command(root, ["cc", "-O2", "-I", SRC, ROOT / "tests/tools/asm_post_oracle.c",
                   SRC / "codegen/asm_format.c", SRC / "codegen/asm_peephole.c", "-o", "oracle"])
    stages(root)
    cases = [case for case in load_cases() if case.kind not in ("error", "script")]
    env = {k: v for k, v in os.environ.items()
           if k != "SPELL_ASSERT_CALL_ALIGN"}
    for mode in ("normal", "align"):
        build_env = dict(env, SPELL_ASSERT_CALL_ALIGN="1") if mode == "align" else env
        binaries = fixed_point(root, mode, build_env)
        if mode == "normal":
            cli_contract(root, binaries[0])
        with ThreadPoolExecutor(min(os.cpu_count() or 1, 8)) as pool:
            results = list(pool.map(lambda case: corpus_case(root, case, mode, binaries), cases))
        size, name = max(results)
        print(f"{mode}: fixed point and {len(results)} cases matched. Largest: {name}, {size} bytes.",
              flush=True)


if __name__ == "__main__":
    main()
