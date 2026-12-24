#!/usr/bin/env python3
import re, sys

header = ["; Original spell source: https://github.com/nagotch/spell"]
for path in sys.argv[1:]:
    try:
        with open(path) as f:
            lines = f.read().splitlines()
    except OSError:
        print(f"cannot read {path}", file=sys.stderr)
        sys.exit(1)
    header.append(f"; --- {path} ---")
    for line in lines:
        header.append("; " + line);

src = sys.stdin.read()
# クラスのメソッド名は `class$Foo.bar$3` のように `$` と `.` を含む
_ident = r'[A-Za-z_][\w$.]*'
defined = set(re.findall(rf'^({_ident}):', src, re.M))
# 末尾呼び出し（jmp 外部関数）も call と同じく PLT 経由にする。
# 行全体が `call/jmp シンボル` の形のものだけが対象なので、
# `jmp rax`・`jmp [rax]`・`jmp qword [..]` や `.L` ラベルは別途除外される
_branch = re.compile(rf'^(\s*(?:call|jmp)\s+)({_ident})\s*$')
called = {m.group(2) for m in map(_branch.match, src.splitlines()) if m}
# レジスタ名は間接 call のオペランドであって外部シンボルではない
_regs = {'rsp', 'rbp', 'rax', 'rbx', 'rcx', 'rdx', 'rsi', 'rdi'}
_regs |= {f'r{i}' for i in range(8, 16)}
called -= _regs
called -= {f'r{i}{sfx}' for i in range(8, 16) for sfx in ('d', 'w', 'b')}
called -= {'eax', 'ebx', 'ecx', 'edx', 'esi', 'edi', 'ebp', 'esp'}
# 外部データのアドレスは GOT を経由して読み出す。
got_ref = re.compile(r'\[rip \+ ([A-Za-z_][\w]*)@GOTPCREL\]')
got_symbols = set(got_ref.findall(src))
externs = called - defined

out = ['default rel']
out += [f'extern {name}' for name in sorted(externs | got_symbols)]
section = None
for line in src.splitlines():
    if line.startswith('.intel_syntax') or line.startswith('.section'):
        continue
    line = re.sub(r'^\.global\s+', 'global ', line)
    line = line.replace('movzb', 'movzx')
    # GAS の `qword ptr [...]` は NASM では ptr を付けない
    line = re.sub(r'\b(qword|dword|word|byte) ptr ', r'\1 ', line)
    # GAS のセクション指定とデータ定義を NASM 形式へ。
    # .data は step 104 の文字列リテラル静的配置で新たに現れた
    if line == '.bss':
        section = 'bss'
        line = 'section .bss'
    elif line == '.text':
        section = 'text'
        line = 'section .text'
    elif line == '.data':
        section = 'data'
        line = 'section .data'
    else:
        if section == 'bss':
            line = re.sub(r'^(\s*)\.zero\s+(\d+)\s*$', r'\1resb \2', line)
        else:
            line = re.sub(r'^(\s*)\.zero\s+(\d+)\s*$', r'\1times \2 db 0', line)
        line = re.sub(r'^(\s*)\.quad\s+', r'\1dq ', line)
        line = re.sub(r'^(\s*)\.byte\s+', r'\1db ', line)
        if section == 'bss':
            line = re.sub(r'^(\s*)\.balign\s+(\d+)\s*$', r'\1alignb \2', line)
        else:
            line = re.sub(r'^(\s*)\.balign\s+(\d+)\s*$', r'\1align \2', line)
    line = got_ref.sub(r'[rel \1 wrt ..got]', line)
    # GAS の [rip + x] は NASM では default rel 前提で [x] と書く
    line = re.sub(r'\[rip \+ ([^\]]+)\]', r'[\1]', line)
    m = _branch.match(line)
    if m and m.group(2) in externs:
        line = f'{m.group(1)}{m.group(2)} wrt ..plt'
    out.append(line)
out.append('section .note.GNU-stack noalloc noexec nowrite progbits')
print('\n'.join(header + out))
