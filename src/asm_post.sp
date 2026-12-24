# ponytail: Keep the three passes together until another tool needs them.

REGISTERS = ["rax", "rbx", "rcx", "rdx", "rsi", "rdi", "rbp", "r8", "r9", "r10", "r11", "r12", "r13", "r14", "r15"]
# Ordered by frequency in asm output, since "in" searches from the left.
WORD_CHARS = "rpaxosmdvle1bc_iut8h.2n04L635j97$gfyqzwDkFRIGNUABCEHJKMOPQSTVWXYZ"

# Every slice, concatenation and f-string allocates a new str.
# Test characters in place and slice only when needed.
# Measured: in hot loops .enum, "c in text" and str ordering cost several times
# more than an index loop and ==.
def is_digit(c: str) -> bool:
    return 0 <= c - "0" <= 9

def is_blank(c: str) -> bool:
    return c == " " or c == "\t"

def starts_at(ro source: str, at: int, ro prefix: str) -> bool:
    if at + prefix.len > source.len:
        return false
    for k in prefix.len:
        if source[at + k] != prefix[k]:
            return false
    return true

# Where every line starts, plus one past the end.
def line_starts(ro source: str) -> [int]:
    starts = [0]
    for i in source.len:
        if source[i] == "\n":
            starts <- i + 1
    starts <- source.len + 1
    return starts

def needs_indent(ro source: str, start: int, end: int) -> bool:
    if start == end or is_blank(source[start]):
        return false
    if source[start] == ".":
        return starts_at(source, start, ".zero ") or starts_at(source, start, ".byte ") or starts_at(source, start, ".quad ")
    if source[end - 1] != ":":
        return true
    # A label with blanks in it is indented.
    for i in start..end:
        if is_blank(source[i]):
            return true
    return false

def add_indent(ro source: str) -> str:
    starts = line_starts(source)
    pieces: [str] = []
    copied = 0
    for i in starts.len - 1:
        if needs_indent(source, starts[i], starts[i + 1] - 1):
            pieces <- source[copied:starts[i]]
            pieces <- "  "
            copied = starts[i]
    pieces <- source[copied:]
    return "".join(pieces)

# Start and end of every symbol or number run outside quotes.
def word_spans(ro source: str) -> ([int], [int]):
    starts: [int] = []
    ends: [int] = []
    start = -1
    quoted = false
    escaped = false
    for i in source.len:
        c = source[i]
        if not quoted and c in WORD_CHARS:
            if start < 0:
                start = i
            continue
        if start >= 0:
            starts <- start
            ends <- i
            start = -1
        if escaped:
            escaped = false
        elif c == "\"":
            quoted = not quoted
        elif c == "\n":
            quoted = false
        elif quoted and c == "\\":
            escaped = true
    if start >= 0:
        starts <- start
        ends <- source.len
    return (starts, ends)

# Label candidates only clash with ".x" and "L..." words.
def reservable(ro source: str, at: int) -> bool:
    return source?[at] == "." or source?[at] == "L"

def word_end(ro source: str, at: int) -> int:
    at := at
    while at < source.len and source[at] in WORD_CHARS:
        at += 1
    return at

def shorten_labels(source: str) -> str:
    starts, ends = word_spans(source)
    # Occurrences: referenced local labels and taken candidate names.
    uses: Dict<str, int> = Dict(zero_int)
    for lo, hi in zip(starts, ends):
        # "xFF" in "0xFF": the C pass also reserves symbol suffixes after digits.
        at = lo
        while at < hi and is_digit(source[at]):
            at += 1
        if reservable(source, at):
            uses[source[at:hi]] += 1

    # Like C, find definitions line by line, whatever the quoting.
    exported: Set<str> = Set()
    definitions: [(str, bool, int)] = []
    lines = line_starts(source)
    for i in lines.len - 1:
        lo = lines[i]
        hi = word_end(source, lo)
        if starts_at(source, lo, ".global "):
            exported.add(source[lo + 8:word_end(source, lo + 8)])
        elif hi > lo and not is_digit(source[lo]) and source?[hi] == ":" and (hi + 1 == source.len or source[hi + 1] in " \n"):
            definitions <- (source[lo:hi], not (source?[hi + 1] == " "), lo)

    # A defined name is taken even if quoting hid it from the word scan.
    for name, _, _ in definitions:
        uses[name] += 0

    renames: Dict<str, str> = Dict(zero_str)
    removed: Dict<str, int> = Dict(zero_int)  # name -> where to drop it
    initials: Set<str> = Set()
    number = 0
    for name, bare, at in definitions:
        if name in renames or name in exported or name == "main" or name.starts_with("__rt_spell_") or name.starts_with("spell_g_"):
            continue
        local = name.starts_with(".")
        prefix = ".L" if local else "L"
        number += 1
        while f"{prefix}{number}" in uses:
            number += 1
        renames[name] = f"{prefix}{number}"
        initials.add(name[0])
        # An unreferenced local label disappears, but still consumes its number.
        if local and bare and uses[name] == 1:
            removed[name] = at

    pieces: [str] = []
    copied = 0
    for lo, hi in zip(starts, ends):
        # Opcodes and registers are never sliced.
        if source[lo] not in initials:
            continue
        name = source[lo:hi]
        if name not in renames:
            continue
        pieces <- source[copied:lo]
        if name in removed and removed[name] == lo:
            copied = min(hi + 2, source.len)  # the ":" and newline too
        else:
            pieces <- renames[name]
            copied = hi
    pieces <- source[copied:]
    return "".join(pieces)

# The line passes work on source[start:end] in place; see starts_at.
def is_line(ro source: str, start: int, end: int, ro text: str) -> bool:
    return end - start == text.len and starts_at(source, start, text)

# REGISTERS index of source[start:end], or -1.
def register(ro source: str, start: int, end: int) -> int:
    if source?[start] != "r" or end - start < 2 or end - start > 3:
        return -1
    for k in REGISTERS.len:
        if source[start + 1] == REGISTERS[k][1] and is_line(source, start, end, REGISTERS[k]):
            return k
    return -1

# Register of "push rax" / "pop rax", or -1.
def stack_register(ro source: str, start: int, end: int, ro opcode: str) -> int:
    start := start
    end := end
    while start < end and source[start] == " ":
        start += 1
    if source?[start] != "p" or not starts_at(source, start, opcode):
        return -1
    while end > start and source[end - 1] == " ":
        end -= 1
    return register(source, start + opcode.len, end)

def text_section(ro source: str, start: int, end: int, in_text: bool) -> bool:
    if is_line(source, start, end, ".text"):
        return true
    if is_line(source, start, end, ".data") or is_line(source, start, end, ".bss") or starts_at(source, start, ".section"):
        return false
    return in_text

# Whether source[start:end] is an optionally negative run of digits.
def is_integer(ro source: str, start: int, end: int) -> bool:
    start := start
    end := end
    if source?[start] == "-":
        start += 1
    if start >= end:
        return false
    while start < end and is_digit(source[start]):
        start += 1
    return start == end

# Whether the line is "mov rax, <32-bit immediate>".
def is_immediate(ro source: str, start: int, end: int) -> bool:
    if source?[start] != "m" or end - start > 33 or not starts_at(source, start, "mov rax, ") or not is_integer(source, start + 9, end):
        return false
    negative = source[start + 9] == "-"
    magnitude = 0
    for i in start + (10 if negative else 9)..end:
        magnitude = min(magnitude * 10 + (source[i] - "0"), 1 << 32)
    return magnitude <= (2147483648 if negative else 2147483647)

def mentions_rax(ro source: str, start: int, end: int) -> bool:
    for i in start..max(start, end - 2):
        if source[i] == "r" and source[i + 1] == "a" and source[i + 2] == "x":
            return true
    return false

# Whether rax is certainly overwritten before it is read.
def rax_clobbered(ro source: str, ro starts: [int], first: int) -> bool:
    for i in first..min(first + 256, starts.len - 1):
        lo = starts[i]
        hi = starts[i + 1] - 1
        # A call may preserve rax. Only a recognized write proves it dead.
        if lo == hi or source[hi - 1] == ":" or source[lo] == "." or source[lo] == "j" or is_line(source, lo, hi, "ret") or (hi - lo > 5 and starts_at(source, lo, "call ")):
            return false
        if is_line(source, lo, hi, "xor rax, rax") or (hi - lo > 9 and starts_at(source, lo, "mov rax, ") and not mentions_rax(source, lo + 9, hi)):
            return true
        if stack_register(source, lo, hi, "pop ") == 0:
            return true
        if mentions_rax(source, lo, hi):
            return false
    return false

def mov_register(ro source: str, start: int, end: int) -> bool:
    reg = register(source, start, end)
    return reg >= 0 and REGISTERS[reg] != "rbp"

def mov_source(ro source: str, start: int, end: int) -> bool:
    if source?[start] == "r":
        return mov_register(source, start, end)
    return is_integer(source, start, end)

def same_text(ro source: str, a: int, b: int, size: int) -> bool:
    for k in size:
        if source[a + k] != source[b + k]:
            return false
    return true

def remove_redundant_movs(ro source: str) -> str:
    starts = line_starts(source)
    pieces: [str] = []
    copied = 0
    in_text = false
    previous = -1  # last retained line
    for i in starts.len - 1:
        lo = starts[i]
        hi = starts[i + 1] - 1
        if source?[lo] == ".":
            in_text = text_section(source, lo, hi, in_text)
        if in_text and source?[lo] == "m" and starts_at(source, lo, "mov "):
            comma = lo + 4
            while comma < hi and source[comma] != ",":
                comma += 1
            operand = comma + 2
            if operand < hi and source[comma + 1] == " " and mov_register(source, lo + 4, comma) and mov_source(source, operand, hi):
                size = comma - lo - 4  # of dest
                overwritten = false
                next = hi + 1
                if i + 2 < starts.len and next + operand - lo <= starts[i + 2] - 1 and same_text(source, lo, next, operand - lo):
                    value = next + operand - lo
                    end = starts[i + 2] - 1
                    overwritten = mov_source(source, value, end) and not (end - value == size and same_text(source, value, lo + 4, size))
                # The previous retained line already made both equal.
                reversed = false
                if previous >= 0 and starts[previous + 1] - 1 - starts[previous] == hi - lo and mov_register(source, operand, hi):
                    first = starts[previous]
                    split = first + 4 + hi - operand
                    reversed = starts_at(source, first, "mov ") and same_text(source, first + 4, operand, hi - operand) and starts_at(source, split, ", ") and same_text(source, split + 2, lo + 4, size)
                if overwritten or reversed:
                    pieces <- source[copied:lo]
                    copied = hi + 1
                    continue
        previous = i
    pieces <- source[copied:]
    return "".join(pieces)

def peephole(ro source: str) -> str:
    starts = line_starts(source)
    count = starts.len - 1
    pieces: [str] = []
    copied = 0
    in_text = false
    skip = false
    for i in count:
        if skip:
            skip = false
            continue
        lo = starts[i]
        hi = starts[i + 1] - 1
        if source?[lo] == ".":
            in_text = text_section(source, lo, hi, in_text)
        elif in_text and i + 1 < count:
            next = starts[i + 1]
            next_end = starts[i + 2] - 1
            reg = stack_register(source, lo, hi, "push ")
            if reg >= 0:
                popped = stack_register(source, next, next_end, "pop ")
                if popped >= 0:
                    pieces <- source[copied:lo]
                    if popped != reg:
                        pieces <- f"mov {REGISTERS[popped]}, {REGISTERS[reg]}\n"
                    copied = starts[i + 2]
                    skip = true
                    continue
            if i + 2 < count and is_immediate(source, lo, hi) and stack_register(source, next, next_end, "push ") == 0 and stack_register(source, starts[i + 2], starts[i + 3] - 1, "pop ") != 0 and rax_clobbered(source, starts, i + 2):
                pieces <- source[copied:lo]
                pieces <- f"push {source[lo + 9:hi]}\n"
                copied = starts[i + 2]
                skip = true
    pieces <- source[copied:]
    # Every retained line ends with a newline.
    if copied < source.len and not source.ends_with("\n"):
        pieces <- "\n"
    return remove_redundant_movs("".join(pieces))

def main():
    argv = args()
    if argv.len != 3:
        eprint(f"usage: {argv[0]} INPUT OUTPUT")
        exit(1)
    input = read_file(argv[1])
    if not input.ok:
        eprint(f"read: {argv[1]}")
        exit(1)
    if chr(0) in input.text:
        eprint(f"read: {argv[1]}: NUL byte")
        exit(1)
    if not write_file(argv[2], add_indent(shorten_labels(peephole(input.text)))):
        eprint(f"write: {argv[2]}")
        exit(1)
