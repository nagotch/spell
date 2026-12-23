#include "spell.h"

// ---- 生成アセンブリのピープホール最適化 ----
//
// 照合専用: spell の通常経路が使う後処理は src/asm_post.sp。
// 規則を変えるときは両方を直し、tests/asm_post.py で全バイト一致を確認する。
//
// 生成テキストへの後処理。emit 層はラベルを断片 printf で組み立てる
// 箇所が多く、1行保持の組み合わせが難しいため、最終テキストを
// 行単位で書き換える方式にした。対象は .text セクションの命令
// 行だけで、.data / .bss のディレクティブには触らない。隣接とは
// 間に行が一切無いことで、ラベル定義行・セクション切り替え行が
// 間に入れば組み合わせない。
//
// 規則（push/pop はフラグを変えず、組にすれば rsp も正味ゼロ）:
//   push R  / pop R   （同じレジスタ）→ 両方消す
//   push R1 / pop R2  （違うレジスタ）→ mov R2, R1
// オペランドはレジスタのみ（rsp は除外。メモリ operand は対象外）。

static bool is_gp64_without_rsp(const char* reg, int len) {
    static const char* regs[] = {
        "rax", "rbx", "rcx", "rdx", "rsi", "rdi", "rbp",
        "r8", "r9", "r10", "r11", "r12", "r13", "r14", "r15",
    };
    for (int i = 0; i < (int)(sizeof(regs) / sizeof(regs[0])); i++) {
        if (len == (int)strlen(regs[i]) && !memcmp(reg, regs[i], len)) {
            return true;
        }
    }
    return false;
}

// 行が `push <reg>` / `pop <reg>` だけなら true を返し、reg に
// レジスタ名、is_push に向きを返す
static bool parse_push_pop(const char* line, int len, bool* is_push, char* reg) {
    int i = 0;
    while (i < len && line[i] == ' ') {
        i++;
    }
    if (i + 5 <= len && !memcmp(line + i, "push ", 5)) {
        *is_push = true;
        i += 5;
    } else if (i + 4 <= len && !memcmp(line + i, "pop ", 4)) {
        *is_push = false;
        i += 4;
    } else {
        return false;
    }
    int j = 0;
    while (i < len && line[i] != ' ' && line[i] != '\n') {
        if (j >= 15) {
            return false;
        }
        char c = line[i];
        if (!(c >= 'a' && c <= 'z') && !(c >= '0' && c <= '9')) {
            return false;
        }
        reg[j++] = c;
        i++;
    }
    while (i < len && line[i] == ' ') {
        i++;
    }
    if (i != len || j == 0) {
        return false;
    }
    reg[j] = '\0';
    // 対象は64ビット汎用レジスタだけに限定する
    // （トークンの形だけでは esp や sp のような別幅・スタックポイン
    // タの別名を排除できないため、許可リストで照合する。rsp はス
    // タックポインタそのものなので含めない）
    return is_gp64_without_rsp(reg, j);
}

static bool line_is(const char* line, int len, const char* text) {
    int tl = (int)strlen(text);
    return len == tl && !memcmp(line, text, tl);
}

// ---- `mov rax, <imm>` + `push rax` → `push <imm>` ----
//
// リテラルの push は、生成モデルでは「左辺の値を rax に入れて退避」
// の形で現れる。push の後ろでは rax は次の部分式の作業レジスタに
// 戻るため、rax の即値を直接 push しても観測は変わらない。ただし
// それは「push の後ろで、rax が読まれる前に必ず上書きされる」場合
// に限るので、後続の行を走査して確認できた場合だけ置き換える。
// ラベル（別経路の合流点）・ジャンプ・ret・call・rax を読む行に
// 当たったら諦める（call が中止条件の理由は rax_clobbered_before_read
// のコメント参照）。push の即値は32ビット符号拡張なので、即値が
// 32ビットに収まる場合だけが対象

// (line, len) の範囲に "rax" の部分文字列があるか
static bool range_mentions_rax(const char* line, int len) {
    for (int i = 0; i + 3 <= len; i++) {
        if (!memcmp(line + i, "rax", 3)) {
            return true;
        }
    }
    return false;
}

// 行が `mov rax, <整数>` だけなら true を返し、即値テキストを返す
static bool parse_mov_rax_imm(const char* line, int len, char* imm) {
    if (len <= 9 || memcmp(line, "mov rax, ", 9)) {
        return false;
    }
    int i = 9;
    int j = 0;
    if (i < len && line[i] == '-') {
        imm[j++] = '-';
        i++;
    }
    bool any_digit = false;
    while (i < len && line[i] >= '0' && line[i] <= '9') {
        if (j >= 24) {
            return false;
        }
        imm[j++] = line[i++];
        any_digit = true;
    }
    if (!any_digit || i != len) {
        return false;
    }
    imm[j] = '\0';
    // strtol は範囲外を LONG_MAX / LONG_MIN に丸めるので、32ビット
    // に収まらないもの（丸められたものを含む）は弾ける
    long v = strtol(imm, NULL, 10);
    return v >= INT32_MIN && v <= INT32_MAX;
}

// p 以降の行を走査し、rax が「読まれる前に上書きされる」ことが
// 確実なら true を返す
static bool rax_clobbered_before_read(const char* p) {
    for (int n = 0; n < 256; n++) {
        if (!*p) {
            return false;
        }
        const char* nl = strchr(p, '\n');
        int len = nl ? (int)(nl - p) : (int)strlen(p);
        if (len == 0) {
            return false;
        }
        // ラベル定義とディレクティブ: 別経路が合流し得るので中止
        if (p[len - 1] == ':' || p[0] == '.') {
            return false;
        }
        // ジャンプと ret: 制御が移るので中止
        if (p[0] == 'j' || line_is(p, len, "ret")) {
            return false;
        }
        // call は中止する。caller-saved は「壊してよい」であって
        // 「必ず壊す」ではないため、rax を保存する被呼び出し（空に
        // 近い void 関数など）を挟むと、変換後の rax 読みが変換前と
        // 違う値を観測し得る。可変長呼び出しでは直前に mov rax, 0
        // が出るので、その場合は先にそちらで検出される
        if (len > 5 && !memcmp(p, "call ", 5)) {
            return false;
        }
        // rax への単純な書き込み（オペランドが rax を読まない形）
        if (len > 9 && !memcmp(p, "mov rax, ", 9)
                && !range_mentions_rax(p + 9, len - 9)) {
            return true;
        }
        if (line_is(p, len, "xor rax, rax")) {
            return true;
        }
        {
            bool is_push;
            char reg[16];
            if (parse_push_pop(p, len, &is_push, reg) && !is_push
                    && !strcmp(reg, "rax")) {
                return true;
            }
        }
        // それ以外で rax に触れる行は読みの可能性があるので中止
        if (range_mentions_rax(p, len)) {
            return false;
        }
        p = nl ? nl + 1 : p + len;
    }
    return false;
}

static bool is_peephole_mov_reg(const char* reg, int len) {
    return is_gp64_without_rsp(reg, len)
        && !(len == 3 && !memcmp(reg, "rbp", 3));
}

// 生成書式の mov で使う整数リテラルと64ビット汎用レジスタ。
static bool is_dead_mov_source(const char* operand, int len) {
    if (len == 0) {
        return false;
    }
    if (operand[0] == 'r') {
        return is_peephole_mov_reg(operand, len);
    }
    int i = operand[0] == '-';
    if (i == len) {
        return false;
    }
    for (; i < len; i++) {
        if (operand[i] < '0' || operand[i] > '9') {
            return false;
        }
    }
    return true;
}

static bool mov_overwritten_on_next_line(const char* line, int len,
                                         const char* next) {
    if (len < 9 || memcmp(line, "mov ", 4)) {
        return false;
    }
    const char* dest = line + 4;
    const char* comma = memchr(dest, ',', len - 4);
    if (!comma) {
        return false;
    }
    int dest_len = comma - dest;
    int prefix_len = comma - line + 2;
    if (prefix_len >= len || comma[1] != ' '
            || !is_peephole_mov_reg(dest, dest_len)
            || !is_dead_mov_source(line + prefix_len, len - prefix_len)
            || strncmp(line, next, prefix_len)) {
        return false;
    }
    const char* source = next + prefix_len;
    int source_len = strcspn(source, "\n");
    return is_dead_mov_source(source, source_len)
        && (source_len != dest_len || memcmp(source, dest, dest_len));
}

// mov A, B の後も B は元の値を保持する。
static bool mov_reverses_previous_line(const char* line, int len,
                                       const char* previous, int previous_len) {
    if (len < 10 || len != previous_len || memcmp(line, "mov ", 4)
            || memcmp(previous, "mov ", 4)) {
        return false;
    }
    const char* dest = line + 4;
    const char* comma = memchr(dest, ',', len - 4);
    if (!comma || line + len - comma <= 2 || comma[1] != ' ') {
        return false;
    }
    const char* source = comma + 2;
    int dest_len = comma - dest;
    int source_len = line + len - source;
    const char* previous_dest = previous + 4;
    return !memcmp(previous_dest, source, source_len)
        && !memcmp(previous_dest + source_len, ", ", 2)
        && !memcmp(previous_dest + source_len + 2, dest, dest_len)
        && is_peephole_mov_reg(dest, dest_len)
        && is_peephole_mov_reg(source, source_len);
}

// push/pop から生成された mov も、後処理後の隣接行として調べる。
static void remove_redundant_movs(char* asm_text) {
    bool in_text = false;
    char* out = asm_text;
    const char* previous = asm_text;
    int previous_len = 0;
    for (const char* line = asm_text; *line;) {
        int len = strcspn(line, "\n");
        const char* next = line + len + (line[len] == '\n');
        if (line_is(line, len, ".text")) {
            in_text = true;
        } else if (line_is(line, len, ".data") || line_is(line, len, ".bss")
                   || (len >= 8 && !memcmp(line, ".section", 8))) {
            in_text = false;
        }
        if (!(in_text && (mov_overwritten_on_next_line(line, len, next)
                          || mov_reverses_previous_line(line, len,
                                                        previous, previous_len)))) {
            previous = out;
            previous_len = len;
            memmove(out, line, next - line);
            out += next - line;
        }
        line = next;
    }
    *out = '\0';
}

char* peephole_asm(char* src) {
    int cap = (int)strlen(src) + 64;
    char* out = malloc(cap);
    int out_len = 0;
    bool in_text = false;
    // 保留中の push 行（次の行と組み合わせる候補）
    bool has_pending = false;
    char pending[64];
    int pending_len = 0;
    char pending_reg[16];
    const char* p = src;
    while (*p) {
        const char* nl = strchr(p, '\n');
        int len = nl ? (int)(nl - p) : (int)strlen(p);
        bool is_push = false;
        char reg[16];
        bool is_pp = in_text && parse_push_pop(p, len, &is_push, reg);
        if (is_pp && !is_push && has_pending) {
            // 直前の push と組にする
            if (!strcmp(reg, pending_reg)) {
                // push R / pop R: 両方消す
                has_pending = false;
            } else {
                // push R1 / pop R2: mov R2, R1 の1行にする
                out_len += snprintf(out + out_len, cap - out_len,
                                    "mov %s, %s\n", reg, pending_reg);
                has_pending = false;
            }
            p += len + (nl ? 1 : 0);
            continue;
        }
        if (has_pending) {
            // 組にできなかったので保留していた push を先に出す
            memcpy(out + out_len, pending, pending_len);
            out_len += pending_len;
            out[out_len++] = '\n';
            has_pending = false;
        }
        if (line_is(p, len, ".text")) {
            in_text = true;
        } else if (line_is(p, len, ".data") || line_is(p, len, ".bss")
                   || (len >= 8 && !memcmp(p, ".section", 8))) {
            in_text = false;
        }
        if (in_text) {
            // `mov rax, <imm>` の直後が `push rax` で、その
            // 後ろで rax が読まれる前に上書きされることが確認でき
            // れば、`push <imm>` の1行に畳む
            char imm[32];
            if (parse_mov_rax_imm(p, len, imm) && nl) {
                const char* np = nl + 1;
                const char* nnl = strchr(np, '\n');
                int nlen = nnl ? (int)(nnl - np) : (int)strlen(np);
                bool npush;
                char nreg[16];
                // push の直後が pop rax なら、既存の push/pop 相殺
                // （mov だけが残る）が勝るので、そちらに譲る
                bool next_is_pop_rax = false;
                if (nnl) {
                    const char* ap = nnl + 1;
                    const char* anl = strchr(ap, '\n');
                    int alen = anl ? (int)(anl - ap) : (int)strlen(ap);
                    bool apush;
                    char areg[16];
                    if (parse_push_pop(ap, alen, &apush, areg) && !apush
                            && !strcmp(areg, "rax")) {
                        next_is_pop_rax = true;
                    }
                }
                if (!next_is_pop_rax
                        && parse_push_pop(np, nlen, &npush, nreg) && npush
                        && !strcmp(nreg, "rax")
                        && rax_clobbered_before_read(nnl ? nnl + 1 : np + nlen)) {
                    out_len += snprintf(out + out_len, cap - out_len,
                                        "push %s\n", imm);
                    p = nnl ? nnl + 1 : np + nlen;
                    continue;
                }
            }
        }
        if (is_pp && is_push) {
            // 次の行との組み合わせに備えて保留する
            memcpy(pending, p, len);
            pending_len = len;
            strcpy(pending_reg, reg);
            has_pending = true;
        } else {
            memcpy(out + out_len, p, len);
            out_len += len;
            out[out_len++] = '\n';
        }
        p += len + (nl ? 1 : 0);
    }
    if (has_pending) {
        memcpy(out + out_len, pending, pending_len);
        out_len += pending_len;
        out[out_len++] = '\n';
    }
    out[out_len] = '\0';
    remove_redundant_movs(out);
    return out;
}
