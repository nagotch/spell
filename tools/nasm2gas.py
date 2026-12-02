#!/usr/bin/env python3
import re, sys

# 元の .sp ソースを ; コメントで埋め込むヘッダは --header を付けた
# ときだけ出す（step 122: 提出時のコード長を短くするため既定では
# 付けない）
args = sys.argv[1:]
with_header = '--header' in args
args = [a for a in args if a != '--header']
header = []
if with_header:
    header = ["; Original spell source: https://github.com/nagotch/spell"]
if with_header:
    for path in args:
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
defined = set(re.findall(r'^([A-Za-z_][\w]*):', src, re.M))
called = set(re.findall(r'call\s+([A-Za-z_][\w]*)', src))
# レジスタ名は間接 call のオペランドであって外部シンボルではない
_regs = {'rsp', 'rbp', 'rax', 'rbx', 'rcx', 'rdx', 'rsi', 'rdi'}
_regs |= {f'r{i}' for i in range(8, 16)}
called -= _regs
called -= {f'r{i}{sfx}' for i in range(8, 16) for sfx in ('d', 'w', 'b')}
called -= {'eax', 'ebx', 'ecx', 'edx', 'esi', 'edi', 'ebp', 'esp'}
externs = sorted(called - defined)

out = ['default rel']
out += [f'extern {name}' for name in externs]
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
    # GAS の [rip + x] は NASM では default rel 前提で [x] と書く
    line = re.sub(r'\[rip \+ ([^\]]+)\]', r'[\1]', line)
    m = re.match(r'^(\s*call\s+)([A-Za-z_][\w]*)\s*$', line)
    if m and m.group(2) in externs:
        line = f'{m.group(1)}{m.group(2)} wrt ..plt'
    out.append(line)
out.append('section .note.GNU-stack noalloc noexec nowrite progbits')
print('\n'.join(header + out))
