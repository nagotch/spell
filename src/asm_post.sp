# ponytail: Keep the three passes together until another tool needs them.

def line_end(source: str, start: int) -> int:
    end = start
    size = source.len
    while end < size and source[end] != "\n":
        end += 1
    return end

def indent_line(line: str) -> bool:
    if line.len == 0 or line[0] == " " or line[0] == "\t":
        return false
    if line[-1] == ":" and " " not in line and "\t" not in line:
        return false
    if line[0] == ".":
        return line.starts_with(".zero ") or line.starts_with(".byte ") or line.starts_with(".quad ")
    return true

def add_indent(source: str) -> str:
    pieces: [str] = []
    start = 0
    copied = 0
    while start < source.len:
        end = line_end(source, start)
        if indent_line(source[start:end]):
            pieces.append(source[copied:start])
            pieces.append("  ")
            copied = start
        start = end + 1
    pieces.append(source[copied:source.len])
    return "".join(pieces)

def digit(c: str) -> bool:
    return "0" <= c <= "9"

def symbol_start(c: str) -> bool:
    return "a" <= c <= "z" or "A" <= c <= "Z" or c == "_" or c == "." or c == "$"

def symbol_end(source: str, start: int, limit: int) -> int:
    end = start
    while end < limit and (symbol_start(source[end]) or digit(source[end])):
        end += 1
    return end

def next_symbol(source: str, start: int, skip_numbers: bool) -> (int, int):
    pos = start
    size = source.len
    quoted = false
    while pos < size:
        c = source[pos]
        if c == "\n":
            quoted = false
        elif quoted and c == "\\" and pos + 1 < size:
            pos += 2
            continue
        elif c == "\"":
            quoted = not quoted
        elif not quoted:
            if symbol_start(c):
                return (pos, symbol_end(source, pos + 1, size))
            if skip_numbers and digit(c):
                pos = symbol_end(source, pos + 1, size)
                continue
        pos += 1
    return (size, size)

class Label:
    name: str
    start: int
    removable: bool
    replacement: str

    def __init__(self, name: str, start: int, removable: bool):
        self.name = name
        self.start = start
        self.removable = removable
        self.replacement = ""

def shorten_labels(source: str) -> str:
    definitions: [Label] = []
    indices: Dict<str, int> = Dict(zero_int)
    exported: Dict<str, bool> = Dict(zero_bool)
    start = 0
    size = source.len
    while start < size:
        end = line_end(source, start)
        if end - start > 8 and source[start:start + 8] == ".global ":
            name_end = symbol_end(source, start + 8, end)
            exported[source[start + 8:name_end]] = true
        elif end - start >= 2 and symbol_start(source[start]):
            name_end = symbol_end(source, start + 1, end)
            if name_end < end and source[name_end] == ":" and (name_end + 1 == end or source[name_end + 1] == " "):
                name = source[start:name_end]
                if not indices.has(name):
                    indices[name] = definitions.len
                definitions.append(Label(name, start, name_end + 1 == end and name[0] == "."))
        start = end + 1

    reserved: Dict<str, bool> = Dict(zero_bool)
    pos = 0
    # Match C's reservation scan, which also sees symbol suffixes after digits.
    while pos < size:
        lo, hi = next_symbol(source, pos, false)
        if lo == size:
            break
        name = source[lo:hi]
        reserved[name] = true
        if name[0] == "." and indices.has(name):
            definition = definitions[indices[name]]
            if definition.start != lo:
                definition.removable = false
        pos = hi

    # Even a removable definition consumes a number in the C pass.
    number = 1
    for definition in definitions:
        name = definition.name
        if name == "main" or name.starts_with("__rt_spell_") or name.starts_with("spell_g_") or exported.has(name):
            continue
        first = definitions[indices[name]]
        if first.replacement != "":
            definition.replacement = first.replacement
            continue
        prefix = ".L" if name[0] == "." else "L"
        while true:
            candidate = f"{prefix}{number}"
            number += 1
            if not indices.has(candidate) and not reserved.has(candidate):
                definition.replacement = candidate
                break

    pieces: [str] = []
    copied = 0
    pos = 0
    while pos < size:
        lo, hi = next_symbol(source, pos, true)
        pos = hi
        if lo == size:
            break
        name = source[lo:hi]
        if not indices.has(name):
            continue
        definition = definitions[indices[name]]
        if definition.replacement == "":
            continue
        pieces.append(source[copied:lo])
        if definition.removable and definition.start == lo:
            pos = min(hi + 2, size)
        else:
            pieces.append(definition.replacement)
        copied = pos
    pieces.append(source[copied:size])
    return "".join(pieces)

def general_register(reg: str) -> bool:
    return reg == "rax" or reg == "rbx" or reg == "rcx" or reg == "rdx" or reg == "rsi" or reg == "rdi" or reg == "rbp" or reg == "r8" or reg == "r9" or reg == "r10" or reg == "r11" or reg == "r12" or reg == "r13" or reg == "r14" or reg == "r15"

def stack_register(line: str, opcode: str) -> str:
    start = 0
    size = line.len
    while start < size and line[start] == " ":
        start += 1
    if start + opcode.len > size or line[start:start + opcode.len] != opcode:
        return ""
    start += opcode.len
    while size > start and line[size - 1] == " ":
        size -= 1
    reg = line[start:size]
    return reg if general_register(reg) else ""

def text_section(line: str, in_text: bool) -> bool:
    if line == ".text":
        return true
    if line == ".data" or line == ".bss" or line.starts_with(".section"):
        return false
    return in_text

def immediate(line: str) -> str:
    if line.len <= 9 or line.len > 33 or not line.starts_with("mov rax, "):
        return ""
    start = 10 if line[9] == "-" else 9
    if start == line.len:
        return ""
    magnitude = 0
    for pos in start..line.len:
        c = line[pos]
        if not digit(c):
            return ""
        magnitude = magnitude * 10 + (c - "0")
        if magnitude > 2147483648:
            return ""
    if start == 9 and magnitude == 2147483648:
        return ""
    return line[9:line.len]

def rax_clobbered(source: str, start: int) -> bool:
    pos = start
    for step in 256:
        if pos >= source.len:
            return false
        end = line_end(source, pos)
        line = source[pos:end]
        # A call may preserve rax. Only a recognized write proves it dead.
        if line.len == 0 or line[-1] == ":" or line[0] == "." or line[0] == "j" or line == "ret" or (line.len > 5 and line.starts_with("call ")):
            return false
        if line.len > 9 and line.starts_with("mov rax, ") and "rax" not in line[9:line.len]:
            return true
        if line == "xor rax, rax":
            return true
        if stack_register(line, "pop ") == "rax":
            return true
        if "rax" in line:
            return false
        pos = end + 1
    return false

def mov_register(reg: str) -> bool:
    return general_register(reg) and reg != "rbp"

def mov_source(operand: str) -> bool:
    if operand.len == 0:
        return false
    if operand[0] == "r":
        return mov_register(operand)
    start = 1 if operand[0] == "-" else 0
    if start == operand.len:
        return false
    for pos in start..operand.len:
        if not digit(operand[pos]):
            return false
    return true

def remove_redundant_movs(source: str) -> str:
    pieces: [str] = []
    in_text = false
    start = 0
    copied = 0
    previous = ""
    while start < source.len:
        end = line_end(source, start)
        line = source[start:end]
        next_start = min(end + 1, source.len)
        in_text = text_section(line, in_text)
        if in_text and line.len >= 9 and line.starts_with("mov "):
            comma = line.find(",")
            if comma >= 4 and comma + 2 < line.len and line[comma + 1] == " ":
                dest = line[4:comma]
                operand = line[comma + 2:line.len]
                if mov_register(dest) and mov_source(operand):
                    prefix = line[0:comma + 2]
                    overwritten = false
                    if next_start + prefix.len <= source.len and source[next_start:next_start + prefix.len] == prefix:
                        next_end = line_end(source, next_start)
                        next_operand = source[next_start + prefix.len:next_end]
                        overwritten = next_operand != dest and mov_source(next_operand)
                    # Use the previous retained line and the next input line.
                    reversed = mov_register(operand) and previous == f"mov {operand}, {dest}"
                    if overwritten or reversed:
                        pieces.append(source[copied:start])
                        copied = next_start
                        start = next_start
                        continue
        previous = line
        start = next_start
    pieces.append(source[copied:source.len])
    return "".join(pieces)

def peephole(source: str) -> str:
    pieces: [str] = []
    in_text = false
    has_pending = false
    pending_start = 0
    pending_reg = ""
    start = 0
    copied = 0
    size = source.len
    while start < size:
        end = line_end(source, start)
        next_start = min(end + 1, size)
        line = source[start:end]
        if has_pending:
            reg = stack_register(line, "pop ")
            if reg != "":
                pieces.append(source[copied:pending_start])
                if reg != pending_reg:
                    pieces.append(f"mov {reg}, {pending_reg}\n")
                copied = next_start
                has_pending = false
                start = next_start
                continue
        has_pending = false
        in_text = text_section(line, in_text)
        if in_text and next_start < size:
            imm = immediate(line)
            if imm != "":
                push_end = line_end(source, next_start)
                if push_end + 1 < size and stack_register(source[next_start:push_end], "push ") == "rax":
                    after_push = push_end + 1
                    after_push_end = line_end(source, after_push)
                    if stack_register(source[after_push:after_push_end], "pop ") != "rax" and rax_clobbered(source, after_push):
                        pieces.append(source[copied:start])
                        pieces.append(f"push {imm}\n")
                        copied = after_push
                        start = after_push
                        continue
        if in_text:
            pending_reg = stack_register(line, "push ")
            if pending_reg != "":
                has_pending = true
                pending_start = start
        start = next_start
    pieces.append(source[copied:size])
    if size > 0 and copied < size and source[size - 1] != "\n":
        pieces.append("\n")
    return remove_redundant_movs("".join(pieces))

def main():
    argv = args()
    if argv.len != 3:
        eprint(f"usage: {argv[0]} INPUT OUTPUT")
        exit(1)
    input_path = argv[1]
    output_path = argv[2]
    input = read_file(input_path)
    if not input.ok:
        eprint(f"read: {input_path}")
        exit(1)
    source = input.text
    if chr(0) in source:
        eprint(f"read: {input_path}: NUL byte")
        exit(1)
    result = add_indent(shorten_labels(peephole(source)))
    if not write_file(output_path, result):
        eprint(f"write: {output_path}")
        exit(1)
