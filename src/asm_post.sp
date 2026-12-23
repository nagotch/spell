# ponytail: Keep the three passes together until another tool needs them.

def line_end(source: str, start: int) -> int:
    end = start
    size = source.len
    while end < size and source[end] != "\n":
        end += 1
    return end

def has_char(source: str, start: int, end: int, ch: str) -> bool:
    pos = start
    while pos < end:
        if source[pos] == ch:
            return true
        pos += 1
    return false

def starts_at(source: str, start: int, end: int, prefix: str) -> bool:
    plen = prefix.len
    if end - start < plen:
        return false
    i = 0
    while i < plen:
        if source[start + i] != prefix[i]:
            return false
        i += 1
    return true

def indent_line_at(source: str, start: int, end: int) -> bool:
    if start == end or source[start] == " " or source[start] == "\t":
        return false
    if source[end - 1] == ":" and not has_char(source, start, end, " ") and not has_char(source, start, end, "\t"):
        return false
    if source[start] == ".":
        return starts_at(source, start, end, ".zero ") or starts_at(source, start, end, ".byte ") or starts_at(source, start, end, ".quad ")
    return true

def add_indent(source: str) -> str:
    pieces: [str] = []
    start = 0
    copied = 0
    size = source.len
    while start < size:
        end = line_end(source, start)
        if indent_line_at(source, start, end):
            if copied < start:
                pieces.append(source[copied:start])
            pieces.append("  ")
            copied = start
        start = end + 1
    if copied < size:
        pieces.append(source[copied:size])
    return "".join(pieces)

def digit_bool_at(source: str, pos: int) -> bool:
    return source[pos] >= "0" and source[pos] <= "9"

def digit_at(source: str, pos: int) -> int:
    if source[pos] < "0" or source[pos] > "9":
        return -1
    if source[pos] == "0": return 0
    if source[pos] == "1": return 1
    if source[pos] == "2": return 2
    if source[pos] == "3": return 3
    if source[pos] == "4": return 4
    if source[pos] == "5": return 5
    if source[pos] == "6": return 6
    if source[pos] == "7": return 7
    if source[pos] == "8": return 8
    return 9

def symbol_start_at(source: str, pos: int) -> bool:
    return (source[pos] >= "a" and source[pos] <= "z") or (source[pos] >= "A" and source[pos] <= "Z") or source[pos] == "_" or source[pos] == "." or source[pos] == "$"

def symbol_end(source: str, start: int, limit: int) -> int:
    end = start
    while end < limit and (symbol_start_at(source, end) or digit_bool_at(source, end)):
        end += 1
    return end

def parse_reserved_num(source: str, start: int, end: int) -> int:
    if start >= end:
        return -1
    first = digit_at(source, start)
    if first <= 0:
        return -1
    val = first
    pos = start + 1
    while pos < end:
        d = digit_at(source, pos)
        if d < 0:
            return -1
        if val > 900000000000000000:
            return -1
        val = val * 10 + d
        pos += 1
    return val

def next_symbol(source: str, start: int, skip_numbers: bool) -> (int, int):
    pos = start
    size = source.len
    quoted = false
    while pos < size:
        if source[pos] == "\n":
            quoted = false
        elif quoted and source[pos] == "\\" and pos + 1 < size:
            pos += 2
            continue
        elif source[pos] == "\"":
            quoted = not quoted
        elif not quoted:
            if symbol_start_at(source, pos):
                return (pos, symbol_end(source, pos + 1, size))
            if skip_numbers and digit_bool_at(source, pos):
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
        if end - start > 8 and source[start] == "." and starts_at(source, start, end, ".global "):
            name_end = symbol_end(source, start + 8, end)
            exported[source[start + 8:name_end]] = true
        elif end - start >= 2 and symbol_start_at(source, start):
            name_end = symbol_end(source, start + 1, end)
            if name_end < end and source[name_end] == ":" and (name_end + 1 == end or source[name_end + 1] == " "):
                name = source[start:name_end]
                if not indices.has(name):
                    indices[name] = definitions.len
                definitions.append(Label(name, start, name_end + 1 == end and source[start] == "."))
        start = end + 1

    # Only candidates of the form L<n> or .L<n> (n >= 1) can ever clash.
    reserved_L: Dict<int, bool> = Dict(zero_bool)
    reserved_dotL: Dict<int, bool> = Dict(zero_bool)
    pos = 0
    # Match C's reservation scan, which also sees symbol suffixes after digits.
    while pos < size:
        lo, hi = next_symbol(source, pos, false)
        if lo == size:
            break
        if source[lo] == ".":
            if hi - lo >= 3 and source[lo + 1] == "L":
                num = parse_reserved_num(source, lo + 2, hi)
                if num > 0:
                    reserved_dotL[num] = true
            name = source[lo:hi]
            if indices.has(name):
                definition = definitions[indices[name]]
                if definition.start != lo:
                    definition.removable = false
        elif source[lo] == "L" and hi - lo >= 2:
            num = parse_reserved_num(source, lo + 1, hi)
            if num > 0:
                reserved_L[num] = true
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
        is_local = name[0] == "."
        prefix = ".L" if is_local else "L"
        while true:
            num = number
            number += 1
            if is_local:
                if reserved_dotL.has(num):
                    continue
            else:
                if reserved_L.has(num):
                    continue
            candidate = f"{prefix}{num}"
            if not indices.has(candidate):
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
        if copied < lo:
            pieces.append(source[copied:lo])
        if definition.removable and definition.start == lo:
            pos = min(hi + 2, size)
        else:
            pieces.append(definition.replacement)
        copied = pos
    if copied < size:
        pieces.append(source[copied:size])
    return "".join(pieces)

def general_register(reg: str) -> bool:
    return reg == "rax" or reg == "rbx" or reg == "rcx" or reg == "rdx" or reg == "rsi" or reg == "rdi" or reg == "rbp" or reg == "r8" or reg == "r9" or reg == "r10" or reg == "r11" or reg == "r12" or reg == "r13" or reg == "r14" or reg == "r15"

def stack_register_at(source: str, line_start: int, line_end_pos: int, opcode: str) -> str:
    start = line_start
    end = line_end_pos
    while start < end and source[start] == " ":
        start += 1
    olen = opcode.len
    if start + olen > end or not starts_at(source, start, end, opcode):
        return ""
    start += olen
    while end > start and source[end - 1] == " ":
        end -= 1
    if end - start < 2 or end - start > 3 or source[start] != "r":
        return ""
    reg = source[start:end]
    return reg if general_register(reg) else ""

def text_section_at(source: str, start: int, end: int, in_text: bool) -> bool:
    if start == end or source[start] != ".":
        return in_text
    if end - start == 5 and starts_at(source, start, end, ".text"):
        return true
    if (end - start == 5 and (starts_at(source, start, end, ".data") or starts_at(source, start, end, ".bss"))) or starts_at(source, start, end, ".section"):
        return false
    return in_text

def immediate_at(source: str, line_start: int, line_end_pos: int) -> str:
    line_len = line_end_pos - line_start
    if line_len <= 9 or line_len > 33 or not starts_at(source, line_start, line_end_pos, "mov rax, "):
        return ""
    start = line_start + (10 if source[line_start + 9] == "-" else 9)
    if start == line_end_pos:
        return ""
    magnitude = 0
    for pos in start..line_end_pos:
        d = digit_at(source, pos)
        if d < 0:
            return ""
        magnitude = magnitude * 10 + d
        if magnitude > 2147483648:
            return ""
    if start == line_start + 9 and magnitude == 2147483648:
        return ""
    return source[line_start + 9:line_end_pos]

def mentions_rax(source: str, start: int, end: int) -> bool:
    pos = start
    while pos + 3 <= end:
        if source[pos] == "r" and source[pos + 1] == "a" and source[pos + 2] == "x":
            return true
        pos += 1
    return false

def rax_clobbered(source: str, start: int) -> bool:
    pos = start
    size = source.len
    for step in 256:
        if pos >= size:
            return false
        end = line_end(source, pos)
        # A call may preserve rax. Only a recognized write proves it dead.
        if pos == end or source[end - 1] == ":" or source[pos] == "." or source[pos] == "j" or (end - pos == 3 and starts_at(source, pos, end, "ret")) or (end - pos > 5 and starts_at(source, pos, end, "call ")):
            return false
        if end - pos > 9 and starts_at(source, pos, end, "mov rax, ") and not mentions_rax(source, pos + 9, end):
            return true
        if end - pos == 12 and starts_at(source, pos, end, "xor rax, rax"):
            return true
        if stack_register_at(source, pos, end, "pop ") == "rax":
            return true
        if mentions_rax(source, pos, end):
            return false
        pos = end + 1
    return false

def mov_register(reg: str) -> bool:
    return general_register(reg) and reg != "rbp"

def mov_source_at(source: str, start: int, end: int) -> bool:
    if start >= end:
        return false
    if source[start] == "r":
        return end - start >= 2 and end - start <= 3 and mov_register(source[start:end])
    pos = start + (1 if source[start] == "-" else 0)
    if pos == end:
        return false
    while pos < end:
        if digit_at(source, pos) < 0:
            return false
        pos += 1
    return true

def remove_redundant_movs(source: str) -> str:
    pieces: [str] = []
    in_text = false
    start = 0
    copied = 0
    size = source.len
    prev_start = 0
    prev_end = 0
    has_prev = false
    while start < size:
        end = line_end(source, start)
        next_start = min(end + 1, size)
        if start < end and source[start] == ".":
            in_text = text_section_at(source, start, end, in_text)
        elif in_text and end - start >= 9 and source[start] == "m" and starts_at(source, start, end, "mov "):
            comma = start + 4
            while comma < end and source[comma] != ",":
                comma += 1
            if comma < end and comma + 2 < end and source[comma + 1] == " ":
                dest = source[start + 4:comma]
                op_start = comma + 2
                if mov_register(dest) and mov_source_at(source, op_start, end):
                    prefix_len = op_start - start
                    overwritten = false
                    if next_start + prefix_len <= size and starts_at(source, next_start, next_start + prefix_len, source[start:op_start]):
                        next_end = line_end(source, next_start)
                        next_op_start = next_start + prefix_len
                        if mov_source_at(source, next_op_start, next_end):
                            overwritten = source[next_op_start:next_end] != dest
                    # Use the previous retained line and the next input line.
                    reversed = false
                    if has_prev and prev_end - prev_start == end - start and source[op_start] == "r":
                        operand = source[op_start:end]
                        if mov_register(operand):
                            reversed = starts_at(source, prev_start, prev_end, f"mov {operand}, {dest}")
                    if overwritten or reversed:
                        if copied < start:
                            pieces.append(source[copied:start])
                        copied = next_start
                        start = next_start
                        continue
        prev_start = start
        prev_end = end
        has_prev = true
        start = next_start
    if copied < size:
        pieces.append(source[copied:size])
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
        if has_pending and start < end and (source[start] == "p" or source[start] == " "):
            reg = stack_register_at(source, start, end, "pop ")
            if reg != "":
                if copied < pending_start:
                    pieces.append(source[copied:pending_start])
                if reg != pending_reg:
                    pieces.append(f"mov {reg}, {pending_reg}\n")
                copied = next_start
                has_pending = false
                start = next_start
                continue
        has_pending = false
        if start < end and source[start] == ".":
            in_text = text_section_at(source, start, end, in_text)
        elif in_text and start < end:
            if source[start] == "m" and next_start < size:
                imm = immediate_at(source, start, end)
                if imm != "":
                    push_end = line_end(source, next_start)
                    if push_end + 1 < size and stack_register_at(source, next_start, push_end, "push ") == "rax":
                        after_push = push_end + 1
                        after_push_end = line_end(source, after_push)
                        if stack_register_at(source, after_push, after_push_end, "pop ") != "rax" and rax_clobbered(source, after_push):
                            if copied < start:
                                pieces.append(source[copied:start])
                            pieces.append(f"push {imm}\n")
                            copied = after_push
                            start = after_push
                            continue
            if source[start] == "p" or source[start] == " ":
                pending_reg = stack_register_at(source, start, end, "push ")
                if pending_reg != "":
                    has_pending = true
                    pending_start = start
        start = next_start
    if copied < size:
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
