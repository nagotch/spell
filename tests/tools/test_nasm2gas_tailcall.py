"""nasm2gas.py: 末尾呼び出し（jmp 外部シンボル）を PLT 経由にすること。"""
import re
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

NASM2GAS = Path(__file__).resolve().parents[2] / "tools" / "nasm2gas.py"


def convert(asm):
    result = subprocess.run([sys.executable, "-B", NASM2GAS], input=asm,
                            capture_output=True, text=True, check=True)
    return result.stdout.splitlines()


def externs(out):
    return {l.split()[1] for l in out if l.startswith("extern ")}


HEAD = ".intel_syntax noprefix\n.text\n.global main\n"

# call を一切含まず、jmp だけが外部シンボルを参照する。
only_jmp = convert(HEAD + "main:\n  test rdi, rdi\n  jz .L1\n  jmp free\n.L1:\n  ret\n")
assert "extern free" in only_jmp, only_jmp
assert "  jmp free wrt ..plt" in only_jmp, only_jmp
assert not any(l.strip() == "jmp free" for l in only_jmp), only_jmp

# call と jmp が混在しても extern は 1 回だけ。
mixed = convert(HEAD + "main:\n  call free\n  jmp free\n")
assert [l for l in mixed if l == "extern free"] == ["extern free"], mixed
assert "  call free wrt ..plt" in mixed and "  jmp free wrt ..plt" in mixed, mixed

# ローカルラベル・内部ラベル（$ と . を含む名前を含む）・間接 jmp は変換しない。
internal = convert(HEAD + "\n".join([
    "main:",
    "  jmp .L7",
    "  jmp helper",
    "  jmp class$Foo.bar$3$int",
    "  call class$Foo.bar$3$int",
    "  jmp rax",
    "  jmp r11",
    "  jmp [rax]",
    "  jmp qword ptr [rax + 8]",
    "  jmp qword ptr [rip + table]",
    ".L7:",
    "  ret",
    "helper:",
    "  ret",
    "class$Foo.bar$3$int:",
    "  ret",
    "",
]))
assert externs(internal) == set(), internal
assert not any("wrt ..plt" in l for l in internal), internal
for want in ("  jmp .L7", "  jmp helper", "  jmp class$Foo.bar$3$int",
             "  call class$Foo.bar$3$int", "  jmp rax", "  jmp r11", "  jmp [rax]",
             "  jmp qword [rax + 8]", "  jmp qword [table]"):
    assert want in internal, (want, internal)

# 実際に NASM と PIE リンクが通る（nasm / gcc がある環境のみ）。
if shutil.which("nasm") and shutil.which("gcc"):
    asm = HEAD + "main:\n  mov edi, 16\n  call malloc\n  mov rdi, rax\n  call tail\n  xor eax, eax\n  ret\n" \
                 "tail:\n  jmp free\n"
    with tempfile.TemporaryDirectory() as work:
        work = Path(work)
        (work / "m.asm").write_text("\n".join(convert(asm)) + "\n")
        subprocess.run(["nasm", "-f", "elf64", "m.asm", "-o", "m.o"], cwd=work, check=True)
        subprocess.run(["gcc", "-pie", "m.o", "-o", "m"], cwd=work, check=True)
        assert subprocess.run([work / "m"]).returncode == 0

print("nasm2gas tailcall tests passed")
