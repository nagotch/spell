#include "codegen_internal.h"

static bool rt_used_str_alloc;
static bool rt_used_str_release;

void asm_rt_str_reset(void) {
    rt_used_str_alloc = false;
    rt_used_str_release = false;
}

// rdi の str の共有を1つ手放す呼び出し。rdi が 0 なら何もしない
void asm_emit_str_release(void) {
    rt_used_str_release = true;
    cg_emit_rt_call("__rt_spell_str_release");
}

// 共有数が 0 になった実体は __spell_str_free につなぎ、次の確保で使い回す。
// debug では使い回さず、`_chars` を 0 にして以後の読み書きを止める
static void emit_rt_str_release(void) {
    int done = cg_new_label();
    int dead = cg_new_label();
    int no_chars = cg_new_label();
    printf("__rt_spell_str_release:\n");
    printf("test rdi, rdi\n");
    printf("jz .L%d\n", done);
    printf("dec qword ptr [rdi+%d]\n", STR_COUNT_OFFSET);
    printf("jz .L%d\n", dead);
    if (spell_debug_mode) {
        // 解放済みをもう一度手放した
        printf("jns .L%d\n", done);
        printf("ud2\n");
    }
    printf(".L%d:\n", done);
    printf("ret\n");
    printf(".L%d:\n", dead);
    printf("push rdi\n");
    printf("mov rdi, [rdi]\n");
    printf("test rdi, rdi\n");
    printf("jz .L%d\n", no_chars);
    printf("sub rdi, %d\n", layout_array_header_bytes());
    printf("call free\n");
    printf(".L%d:\n", no_chars);
    printf("pop rax\n");
    if (spell_debug_mode) {
        printf("mov qword ptr [rax], 0\n");
    } else {
        printf("mov rcx, [rip + __spell_str_free]\n");
        printf("mov [rax], rcx\n");
        printf("mov [rip + __spell_str_free], rax\n");
    }
    printf("ret\n");
}

// 共有数 1 の str 実体を rax に返す呼び出し。`_chars` は呼び出し側が入れる
void asm_emit_str_alloc(void) {
    rt_used_str_alloc = true;
    asm_rt_mark_arena_alloc();
    cg_emit_rt_call("__rt_spell_str_alloc");
}

void asm_emit_rt_str_alloc(void) {
    if (rt_used_str_release) {
        emit_rt_str_release();
    }
    if (rt_used_str_alloc || rt_used_str_release) {
        printf(".bss\n");
        printf("__spell_str_free:\n");
        printf(".zero %d\n", layout_word_bytes());
        printf(".text\n");
    }
    if (!rt_used_str_alloc) {
        return;
    }
    int fresh = cg_new_label();
    printf("__rt_spell_str_alloc:\n");
    printf("mov rax, [rip + __spell_str_free]\n");
    printf("test rax, rax\n");
    printf("jz .L%d\n", fresh);
    printf("mov rcx, [rax]\n");
    printf("mov [rip + __spell_str_free], rcx\n");
    // 構築の `self._chars = ...` が前の値として解放しないよう、連結は消す
    printf("mov qword ptr [rax], 0\n");
    printf("mov qword ptr [rax+%d], 1\n", STR_COUNT_OFFSET);
    printf("ret\n");
    printf(".L%d:\n", fresh);
    printf("sub rsp, 8\n");
    printf("mov edi, %d\n", layout_class_instance_bytes(find_class("str", 3)));
    printf("call __rt_spell_arena_alloc\n");
    printf("mov qword ptr [rax+%d], 1\n", STR_COUNT_OFFSET);
    printf("add rsp, 8\n");
    printf("ret\n");
}

// rdi = [str]。末尾の要素を外して手放す。空なら何もしない
void asm_emit_rt_str_array_shrink(void) {
    int done = cg_new_label();
    rt_used_str_release = true;
    printf("%s:\n", builtin_rt_name(BUILTIN_STR_ARRAY_SHRINK));
    printf("mov rax, [rdi-%d]\n", layout_word_bytes());
    printf("test rax, rax\n");
    printf("jz .L%d\n", done);
    printf("dec rax\n");
    printf("mov [rdi-%d], rax\n", layout_word_bytes());
    printf("mov rdi, [rdi+rax*%d]\n", layout_word_bytes());
    printf("jmp __rt_spell_str_release\n");
    printf(".L%d:\n", done);
    printf("ret\n");
}

void asm_emit_rt_str_pin(void) {
    printf("%s:\n", builtin_rt_name(BUILTIN_STR_PIN));
    printf("mov rax, %ld\n", STR_COUNT_IMMORTAL);
    printf("mov [rdi+%d], rax\n", STR_COUNT_OFFSET);
    printf("ret\n");
}

// rdi = 格納場所が持つ str。書き換えてよい（共有数 1 の）str を返す。
// 共有中なら中身を写した新しい str を作り、元の共有を1つ手放す
void asm_emit_rt_str_own(void) {
    int shared = cg_new_label();
    int saved_depth = cg_set_stack_depth(4); // 戻りアドレス + 24B -> 16B 整列済み
    printf("%s:\n", builtin_rt_name(BUILTIN_STR_OWN));
    printf("cmp qword ptr [rdi+%d], 1\n", STR_COUNT_OFFSET);
    printf("jne .L%d\n", shared);
    printf("mov rax, rdi\n");
    printf("ret\n");
    printf(".L%d:\n", shared);
    printf("sub rsp, 24\n");
    printf("mov [rsp], rdi\n");
    printf("mov rdi, [rdi]\n");
    printf("xor esi, esi\n");
    printf("mov edx, 1\n");
    cg_emit_rt_call("__rt_spell_copy_array");
    asm_rt_mark_copy_array();
    printf("mov [rsp+8], rax\n");
    asm_emit_str_alloc();
    printf("mov rcx, [rsp+8]\n");
    printf("mov [rax], rcx\n");
    printf("mov rcx, [rsp]\n");
    printf("dec qword ptr [rcx+%d]\n", STR_COUNT_OFFSET);
    printf("add rsp, 24\n");
    printf("ret\n");
    cg_set_stack_depth(saved_depth);
}

// `s += t`。rdi = 格納場所が持つ s、rsi = t。s の末尾へ t を足した str を
// 返し、格納場所の s は手放す。s にほかの持ち主がいなければ、その場で足す。
// s と t は同じ str でもよい
void asm_emit_rt_str_append(void) {
    int header = layout_array_header_bytes();
    int shared = cg_new_label();
    int grow = cg_new_label();
    int copy = cg_new_label();
    int cap_ok = cg_new_label();
    int many = cg_new_label();
    int saved_depth = cg_set_stack_depth(6); // 戻りアドレス + 40B -> 16B 整列済み
    printf("__rt_spell_str_append:\n");
    printf("cmp qword ptr [rdi+%d], 1\n", STR_COUNT_OFFSET);
    printf("jne .L%d\n", shared);
    printf("mov rsi, [rsi]\n");
    printf("mov rax, [rdi]\n");
    printf("mov rcx, [rsi-8]\n");
    printf("mov rdx, [rax-8]\n");
    printf("lea r8, [rdx+rcx]\n");
    printf("cmp r8, [rax-16]\n");
    printf("ja .L%d\n", grow);
    // rax = s の文字、rdx = s の長さ、rsi = t の文字、rcx = t の長さ
    printf(".L%d:\n", copy);
    printf("mov [rax-8], r8\n");
    printf("cmp rcx, 1\n");
    printf("jne .L%d\n", many);
    printf("movzx ecx, byte ptr [rsi]\n");
    printf("mov [rax+rdx], cl\n");
    printf("mov rax, rdi\n");
    printf("ret\n");
    printf(".L%d:\n", many);
    printf("sub rsp, 40\n");
    printf("mov [rsp], rdi\n");
    printf("lea rdi, [rax+rdx]\n");
    printf("mov rdx, rcx\n");
    cg_emit_rt_call("memcpy");
    printf("mov rax, [rsp]\n");
    printf("add rsp, 40\n");
    printf("ret\n");
    // 容量を倍に伸ばす
    printf(".L%d:\n", grow);
    printf("sub rsp, 40\n");
    printf("mov [rsp], rdi\n");
    printf("mov [rsp+8], rsi\n");
    printf("lea r9, [r8+r8]\n");
    printf("cmp r9, 24\n");
    printf("jae .L%d\n", cap_ok);
    printf("mov r9d, 24\n");
    printf(".L%d:\n", cap_ok);
    printf("mov [rsp+16], r9\n");
    printf("lea rdi, [rax-%d]\n", header);
    printf("lea rsi, [r9+%d]\n", header);
    cg_emit_rt_call("realloc");
    printf("mov rcx, [rsp+16]\n");
    asm_emit_array_alloc_check("rcx");
    printf("mov [rax+%d], rcx\n", layout_array_cap_offset());
    printf("add rax, %d\n", header);
    printf("mov rdi, [rsp]\n");
    printf("mov rsi, [rsp+8]\n");
    printf("cmp rsi, [rdi]\n");
    printf("cmove rsi, rax\n");
    printf("mov [rdi], rax\n");
    printf("mov rcx, [rsi-8]\n");
    printf("mov rdx, [rax-8]\n");
    printf("lea r8, [rdx+rcx]\n");
    printf("add rsp, 40\n");
    printf("jmp .L%d\n", copy);
    printf(".L%d:\n", shared);
    printf("dec qword ptr [rdi+%d]\n", STR_COUNT_OFFSET);
    printf("mov rdi, [rdi]\n");
    printf("mov rsi, [rsi]\n");
    printf("jmp __rt_spell_str_add\n");
    cg_set_stack_depth(saved_depth);
}

// 文字列ループの書き戻し。rdi = ループが持つ str、rsi = 反復対象の場所の
// アドレス、rdx = 文字の位置、rcx = 書く文字。ループが次に持つ str を返す。
// 場所が別の str に付け替わっていれば何もしない。場所とループのほかに
// 持ち主がいれば、両者を新しい複製へ移してから書く
void asm_emit_rt_str_writeback(void) {
    int shared = cg_new_label();
    int detached = cg_new_label();
    int saved_depth = cg_set_stack_depth(6); // 戻りアドレス + 40B -> 16B 整列済み
    printf("%s:\n", builtin_rt_name(BUILTIN_STR_WRITEBACK));
    printf("mov rax, rdi\n");
    printf("cmp [rsi], rdi\n");
    printf("jne .L%d\n", detached);
    printf("cmp qword ptr [rdi+%d], 2\n", STR_COUNT_OFFSET);
    printf("jne .L%d\n", shared);
    printf("mov r8, [rdi]\n");
    printf("mov [r8+rdx], cl\n");
    printf(".L%d:\n", detached);
    printf("ret\n");
    printf(".L%d:\n", shared);
    printf("sub rsp, 40\n");
    printf("sub qword ptr [rdi+%d], 2\n", STR_COUNT_OFFSET);
    printf("mov [rsp], rsi\n");
    printf("mov [rsp+8], rdx\n");
    printf("mov [rsp+16], rcx\n");
    printf("mov rdi, [rdi]\n");
    printf("xor esi, esi\n");
    printf("mov edx, 1\n");
    cg_emit_rt_call("__rt_spell_copy_array");
    asm_rt_mark_copy_array();
    printf("mov rdx, [rsp+8]\n");
    printf("mov rcx, [rsp+16]\n");
    printf("mov [rax+rdx], cl\n");
    printf("mov [rsp+24], rax\n");
    asm_emit_str_alloc();
    printf("mov rcx, [rsp+24]\n");
    printf("mov [rax], rcx\n");
    printf("mov qword ptr [rax+%d], 2\n", STR_COUNT_OFFSET);
    printf("mov rsi, [rsp]\n");
    printf("mov [rsi], rax\n");
    printf("add rsp, 40\n");
    printf("ret\n");
    cg_set_stack_depth(saved_depth);
}

// ---- 文字列・数値変換・出力・f-string ランタイムヘルパ ----

// [rbp-32, rbp-12) に最大20文字を末尾から置く。
// 大きさは符号なしで扱い、INT64_MIN も一桁につき div 一回で変換する。
// 入力は rdi、結果の先頭は rsi。
static void emit_int_decimal_digits(void) {
    int digit = cg_new_label();
    int done = cg_new_label();
    printf("lea rsi, [rbp-12]\n");
    printf("mov rax, rdi\n");
    printf("neg rax\n");
    printf("test rdi, rdi\n");
    printf("cmovns rax, rdi\n");
    printf("mov ecx, 10\n");
    printf(".L%d:\n", digit);
    printf("xor edx, edx\n");
    printf("div rcx\n");
    printf("add dl, 48\n");
    printf("dec rsi\n");
    printf("mov [rsi], dl\n");
    printf("test rax, rax\n");
    printf("jne .L%d\n", digit);
    printf("test rdi, rdi\n");
    printf("jns .L%d\n", done);
    printf("dec rsi\n");
    printf("mov byte ptr [rsi], 45\n");
    printf(".L%d:\n", done);
}

void asm_emit_rt_float_to_str(void) {
    Class* str_class = find_class("str", 3);
    int header = layout_array_header_bytes();
    int saved_depth = cg_set_stack_depth(14); // 戻りアドレス、rbp、96バイトの作業領域
    printf("__rt_spell_float_to_str:\n");
    printf("push rbp\n");
    printf("mov rbp, rsp\n");
    printf("sub rsp, 96\n");
    printf("movq xmm0, rdi\n");
    printf("lea rdi, [rbp-80]\n");
    printf("mov esi, 64\n");
    printf("lea rdx, [rip + .Lspell_float_fmt]\n");
    printf("mov eax, 1\n");
    printf("call snprintf\n");
    printf("movsxd rcx, eax\n");
    printf("mov [rbp-8], rcx\n");
    printf("lea rdi, [rcx+%d]\n", header);
    cg_emit_rt_call("malloc");
    printf("mov rcx, [rbp-8]\n");
    emit_array_header_init("rax", "rcx", "rcx");
    printf("lea rdi, [rax+%d]\n", header);
    printf("mov [rbp-16], rdi\n");
    printf("lea rsi, [rbp-80]\n");
    printf("rep movsb\n");
    asm_emit_str_alloc();
    printf("mov rcx, [rbp-16]\n");
    printf("mov [rax+%d], rcx\n", str_class->fields->offset);
    printf("leave\n");
    printf("ret\n");
    printf(".Lspell_float_fmt:\n");
    printf(".string \"%%.15g\"\n");
    cg_set_stack_depth(saved_depth);
}

// rdi の [char] を NUL 終端して strtod で解析し、ビット列を rax に返す。
// 255 文字より後は読まない
void asm_emit_rt_str_to_float(void) {
    int saved_depth = cg_set_stack_depth(36); // 戻りアドレス、rbp、272バイトの作業領域
    printf("__rt_spell_str_to_float:\n");
    printf("push rbp\n");
    printf("mov rbp, rsp\n");
    printf("sub rsp, 272\n");
    printf("mov rsi, rdi\n");
    printf("mov rcx, [rsi-%d]\n", layout_word_bytes());
    printf("mov eax, 255\n");
    printf("cmp rcx, rax\n");
    printf("cmova rcx, rax\n");
    printf("lea rdi, [rbp-272]\n");
    printf("rep movsb\n");
    printf("mov byte ptr [rdi], 0\n");
    printf("lea rdi, [rbp-272]\n");
    printf("xor esi, esi\n");
    printf("call strtod\n");
    printf("movq rax, xmm0\n");
    printf("leave\n");
    printf("ret\n");
    cg_set_stack_depth(saved_depth);
}

void asm_emit_rt_int_to_str(void) {
    Class* str_class = find_class("str", 3);
    int header = layout_array_header_bytes();
    int saved_depth = cg_set_stack_depth(6); // 戻りアドレス、rbp、32バイトの作業領域
    printf("__rt_spell_int_to_str:\n");
    printf("push rbp\n");
    printf("mov rbp, rsp\n");
    printf("sub rsp, 32\n");
    emit_int_decimal_digits();
    printf("mov [rbp-8], rsi\n");
    printf("lea rdi, [rbp-12+%d]\n", header);
    printf("sub rdi, rsi\n");
    cg_emit_rt_call("malloc");
    printf("mov rsi, [rbp-8]\n");
    printf("lea rcx, [rbp-12]\n");
    printf("sub rcx, rsi\n");
    emit_array_header_init("rax", "rcx", "rcx");
    printf("lea rdi, [rax+%d]\n", header);
    printf("mov [rbp-8], rdi\n");
    printf("rep movsb\n");
    // 配列はフィールドへの書き戻し時に単独で解放され得る。
    asm_emit_str_alloc();
    printf("mov rcx, [rbp-8]\n");
    printf("mov [rax+%d], rcx\n", str_class->fields->offset);
    printf("leave\n");
    printf("ret\n");
    cg_set_stack_depth(saved_depth);
}

void asm_emit_rt_print_int(void) {
    int saved_depth = cg_set_stack_depth(6); // 戻りアドレス、rbp、32バイトの作業領域
    printf("__rt_spell_print_int:\n");
    printf("push rbp\n");
    printf("mov rbp, rsp\n");
    printf("sub rsp, 32\n");
    emit_int_decimal_digits();
    printf("mov byte ptr [rbp-12], 0\n");
    printf("mov rdi, rsi\n");
    cg_emit_rt_call("puts");
    printf("xor eax, eax\n");
    printf("leave\n");
    printf("ret\n");
    cg_set_stack_depth(saved_depth);
}

void asm_emit_rt_print_int_nonl(void) {
    int saved_depth = cg_set_stack_depth(6); // 戻りアドレス、rbp、32バイトの作業領域
    printf("__rt_spell_print_int_nonl:\n");
    printf("push rbp\n");
    printf("mov rbp, rsp\n");
    printf("sub rsp, 32\n");
    emit_int_decimal_digits();
    printf("mov byte ptr [rbp-12], 0\n");
    printf("mov rdi, rsi\n");
    printf("mov rsi, [rip + stdout@GOTPCREL]\n");
    printf("mov rsi, [rsi]\n");
    cg_emit_rt_call("fputs");
    printf("xor eax, eax\n");
    printf("leave\n");
    printf("ret\n");
    cg_set_stack_depth(saved_depth);
}

void asm_emit_rt_print_str(void) {
    int done = cg_new_label();
    printf("__rt_spell_print_str:\n");
    printf("mov rdx, [rdi-%d]\n", layout_word_bytes());
    printf("test rdx, rdx\n");
    printf("jz .L%d\n", done);
    printf("mov esi, 1\n");
    printf("mov rcx, [rip + stdout@GOTPCREL]\n");
    printf("mov rcx, [rcx]\n");
    int saved_depth = cg_set_stack_depth(1); // 戻りアドレス
    cg_emit_rt_call("fwrite");
    cg_set_stack_depth(saved_depth);
    printf(".L%d:\nxor eax, eax\nret\n", done);
}

void asm_emit_rt_str_lt(void) {
    int result = cg_new_label();
    int word = layout_word_bytes();
    printf("__rt_spell_str_lt:\n");
    printf("mov rax, [rdi-%d]\n", word);
    printf("mov rcx, [rsi-%d]\n", word);
    printf("mov rdx, rax\n");
    printf("cmp rax, rcx\n");
    printf("cmova rdx, rcx\n");
    // 共通部分が空または同値なら、長さの差の符号を使う。
    printf("sub rax, rcx\n");
    printf("test rdx, rdx\n");
    printf("jz .L%d\n", result);

    // 戻りアドレスと長さの差の2ワードで libc 呼び出しを整列する。
    int saved_depth = cg_set_stack_depth(1);
    cg_emit_push("rax");
    cg_emit_rt_call("memcmp");
    cg_emit_pop("rdx");
    cg_set_stack_depth(saved_depth);

    printf("movsxd rax, eax\n");
    printf("test eax, eax\n");
    printf("cmovz rax, rdx\n");
    printf(".L%d:\n", result);
    printf("shr rax, 63\n");
    printf("ret\n");
}

void asm_emit_rt_str_find(void) {
    int empty = cg_new_label();
    int missing = cg_new_label();
    int single = cg_new_label();
    int result = cg_new_label();
    int word = layout_word_bytes();
    printf("__rt_spell_str_find:\n");
    printf("mov rcx, [rsi-%d]\n", word);
    printf("test rcx, rcx\n");
    printf("jz .L%d\n", empty);
    printf("mov rax, [rdi-%d]\n", word);
    printf("cmp rax, rcx\n");
    printf("jb .L%d\n", missing);

    // libc 呼び出し後に添字へ戻せるよう、検索元を退避する。
    // 戻りアドレスと退避したポインタの2ワードで呼び出しは整列する。
    int saved_depth = cg_set_stack_depth(1);
    cg_emit_push("rdi");
    printf("cmp rcx, 1\n");
    printf("je .L%d\n", single);
    printf("mov rdx, rsi\n");
    printf("mov rsi, rax\n");
    cg_emit_rt_call("memmem");
    printf("jmp .L%d\n", result);
    printf(".L%d:\n", single);
    printf("movzx esi, byte ptr [rsi]\n");
    printf("mov rdx, rax\n");
    cg_emit_rt_call("memchr");
    printf(".L%d:\n", result);
    cg_emit_pop("rdx");
    cg_set_stack_depth(saved_depth);

    printf("test rax, rax\n");
    printf("jz .L%d\n", missing);
    printf("sub rax, rdx\n");
    printf("ret\n");
    printf(".L%d:\nxor eax, eax\nret\n", empty);
    printf(".L%d:\nmov rax, -1\nret\n", missing);
}

// 新しい str が所有する配列に ASCII 大文字化 / 小文字化の結果を直接書く。
static void emit_rt_str_case(bool to_lower) {
    Class* str_class = find_class("str", 3);
    int word = layout_word_bytes();
    int header = layout_array_header_bytes();
    int vector_loop32 = cg_new_label();
    int tail16 = cg_new_label();
    int tail = cg_new_label();
    int scalar_loop = cg_new_label();
    int done = cg_new_label();
    int saved_depth = cg_set_stack_depth(1); // 戻りアドレス
    printf("%s:\n", to_lower ? "__rt_spell_str_lower" : "__rt_spell_str_upper");
    cg_emit_push("rdi");
    printf("mov rdi, [rdi-%d]\n", word);
    printf("add rdi, %d\n", header);
    cg_emit_rt_call("malloc");
    cg_emit_pop("rsi");
    printf("mov rdx, [rsi-%d]\n", word);
    emit_array_header_init("rax", "rdx", "rdx");
    printf("lea rdi, [rax+%d]\n", header);
    cg_emit_push("rdi");

    // SSE2: 大文字化は 31、小文字化は 63 を足すと対象文字（a-z / A-Z）が
    // 符号付きの -128 から -103 に写る。-102 との比較でその範囲だけを選ぶ。
    printf("cmp rdx, 16\njb .L%d\n", tail);
    printf("mov eax, %s\nmovd xmm2, eax\npshufd xmm2, xmm2, 0\n",
        to_lower ? "0x3f3f3f3f" : "0x1f1f1f1f");
    printf("mov eax, 0x9a9a9a9a\nmovd xmm3, eax\npshufd xmm3, xmm3, 0\n");
    printf("mov eax, 0x20202020\nmovd xmm4, eax\npshufd xmm4, xmm4, 0\n");
    printf("cmp rdx, 32\njb .L%d\n", tail16);
    printf(".L%d:\n", vector_loop32);
    printf("movdqu xmm0, [rsi]\n");
    printf("movdqu xmm6, [rsi+16]\n");
    printf("movdqa xmm1, xmm3\n");
    printf("movdqa xmm7, xmm3\n");
    printf("movdqa xmm5, xmm0\npaddb xmm5, xmm2\n");
    printf("pcmpgtb xmm1, xmm5\npand xmm1, xmm4\n%s xmm0, xmm1\n",
        to_lower ? "paddb" : "psubb");
    printf("movdqa xmm5, xmm6\npaddb xmm5, xmm2\n");
    printf("pcmpgtb xmm7, xmm5\npand xmm7, xmm4\n%s xmm6, xmm7\n",
        to_lower ? "paddb" : "psubb");
    printf("movdqu [rdi], xmm0\n");
    printf("movdqu [rdi+16], xmm6\n");
    printf("add rsi, 32\nadd rdi, 32\nsub rdx, 32\n");
    printf("cmp rdx, 32\njae .L%d\n", vector_loop32);
    printf(".L%d:\n", tail16);
    printf("cmp rdx, 16\njb .L%d\n", tail);
    printf("movdqu xmm0, [rsi]\n");
    printf("movdqa xmm1, xmm3\n");
    printf("movdqa xmm5, xmm0\npaddb xmm5, xmm2\n");
    printf("pcmpgtb xmm1, xmm5\npand xmm1, xmm4\n%s xmm0, xmm1\n",
        to_lower ? "paddb" : "psubb");
    printf("movdqu [rdi], xmm0\n");
    printf("add rsi, 16\nadd rdi, 16\nsub rdx, 16\n");

    printf(".L%d:\ntest rdx, rdx\njz .L%d\n", tail, done);
    printf(".L%d:\n", scalar_loop);
    printf("movzx eax, byte ptr [rsi]\n");
    if (to_lower) {
        printf("lea ecx, [rax-65]\nlea r8d, [rax+32]\n");
    } else {
        printf("lea ecx, [rax-97]\nlea r8d, [rax-32]\n");
    }
    printf("cmp ecx, 25\ncmovbe eax, r8d\n");
    printf("mov [rdi], al\ninc rsi\ninc rdi\ndec rdx\n");
    printf("jnz .L%d\n", scalar_loop);

    // 配列はフィールドへの書き戻し時に単独で解放され得る。
    printf(".L%d:\n", done);
    asm_emit_str_alloc();
    cg_emit_pop("rcx");
    printf("mov [rax+%d], rcx\n", str_class->fields->offset);
    printf("ret\n");
    cg_set_stack_depth(saved_depth);
}

void asm_emit_rt_str_upper(void) {
    emit_rt_str_case(false);
}

void asm_emit_rt_str_lower(void) {
    emit_rt_str_case(true);
}

// rdi = self._chars ([char])。
// 前後の空白（32 および 9..13）を除いた新しい str を返す。
void asm_emit_rt_str_strip(void) {
    Class* str_class = find_class("str", 3);
    int word = layout_word_bytes();
    int header = layout_array_header_bytes();
    int chars_off = str_class->fields->offset;
    int l_lo = cg_new_label();
    int l_hi = cg_new_label();
    int l_hi_done = cg_new_label();
    int l_memcpy = cg_new_label();
    int l_wrap = cg_new_label();
    int saved_depth = cg_set_stack_depth(4); // 戻りアドレス + 24B -> 16B 整列済み
    printf("__rt_spell_str_strip:\n");
    printf("mov rdx, [rdi-%d]\n", word);
    printf("xor esi, esi\n");
    // ASCII 空白集合 {9..13, 32} のビットマスク
    printf("mov r9, 0x100003e00\n");
    printf(".L%d:\n", l_lo);
    printf("cmp rsi, rdx\n");
    printf("jae .L%d\n", l_hi);
    printf("movzx eax, byte ptr [rdi+rsi]\n");
    printf("cmp al, 32\n");
    printf("ja .L%d\n", l_hi);
    printf("bt r9, rax\n");
    printf("jnc .L%d\n", l_hi);
    printf("inc rsi\n");
    printf("jmp .L%d\n", l_lo);
    printf(".L%d:\n", l_hi);
    printf("cmp rdx, rsi\n");
    printf("jbe .L%d\n", l_hi_done);
    printf("movzx eax, byte ptr [rdi+rdx-1]\n");
    printf("cmp al, 32\n");
    printf("ja .L%d\n", l_hi_done);
    printf("bt r9, rax\n");
    printf("jnc .L%d\n", l_hi_done);
    printf("dec rdx\n");
    printf("jmp .L%d\n", l_hi);
    printf(".L%d:\n", l_hi_done);
    printf("sub rdx, rsi\n");
    printf("add rdi, rsi\n");
    printf("sub rsp, 24\n");
    printf("mov [rsp], rdi\n");
    printf("mov [rsp+8], rdx\n");
    printf("lea rdi, [rdx+%d]\n", header);
    cg_emit_rt_call("malloc");
    printf("mov rdx, [rsp+8]\n");
    emit_array_header_init("rax", "rdx", "rdx");
    printf("add rax, %d\n", header);
    printf("mov [rsp+16], rax\n");
    printf("test rdx, rdx\n");
    printf("jz .L%d\n", l_wrap);
    printf("mov rdi, rax\n");
    printf("mov rsi, [rsp]\n");
    printf("cmp rdx, 32\n");
    printf("ja .L%d\n", l_memcpy);
    printf("mov rcx, rdx\n");
    printf("rep movsb\n");
    printf("jmp .L%d\n", l_wrap);
    printf(".L%d:\n", l_memcpy);
    cg_emit_rt_call("memcpy");
    printf(".L%d:\n", l_wrap);
    asm_emit_str_alloc();
    printf("mov rcx, [rsp+16]\n");
    printf("mov [rax+%d], rcx\n", chars_off);
    printf("add rsp, 24\n");
    printf("ret\n");
    cg_set_stack_depth(saved_depth);
}

// rdi = self._chars ([char])。
// バイト列を反転した新しい str を返す。
void asm_emit_rt_str_rev(void) {
    Class* str_class = find_class("str", 3);
    int word = layout_word_bytes();
    int header = layout_array_header_bytes();
    int chars_off = str_class->fields->offset;
    int l_qloop16 = cg_new_label();
    int l_tail8 = cg_new_label();
    int l_tail = cg_new_label();
    int l_loop = cg_new_label();
    int l_wrap = cg_new_label();
    int saved_depth = cg_set_stack_depth(4); // 戻りアドレス + 24B -> 16B 整列済み
    printf("__rt_spell_str_rev:\n");
    printf("sub rsp, 24\n");
    printf("mov rdx, [rdi-%d]\n", word);
    printf("mov [rsp], rdi\n");
    printf("mov [rsp+8], rdx\n");
    printf("lea rdi, [rdx+%d]\n", header);
    cg_emit_rt_call("malloc");
    printf("mov rcx, [rsp+8]\n");
    emit_array_header_init("rax", "rcx", "rcx");
    printf("add rax, %d\n", header);
    printf("mov [rsp+16], rax\n");
    printf("test rcx, rcx\n");
    printf("jz .L%d\n", l_wrap);
    printf("mov rsi, [rsp]\n");
    printf("mov rdx, rcx\n");
    printf("lea rsi, [rsi+rcx-16]\n");
    printf("mov rdi, rax\n");
    printf("shr rcx, 4\n");
    printf("jz .L%d\n", l_tail8);
    printf(".L%d:\n", l_qloop16);
    printf("mov rax, [rsi+8]\n");
    printf("mov r8, [rsi]\n");
    printf("bswap rax\n");
    printf("bswap r8\n");
    printf("mov [rdi], rax\n");
    printf("mov [rdi+8], r8\n");
    printf("sub rsi, 16\n");
    printf("add rdi, 16\n");
    printf("dec rcx\n");
    printf("jnz .L%d\n", l_qloop16);
    printf(".L%d:\n", l_tail8);
    printf("test dl, 8\n");
    printf("jz .L%d\n", l_tail);
    printf("mov rax, [rsi+8]\n");
    printf("bswap rax\n");
    printf("mov [rdi], rax\n");
    printf("sub rsi, 8\n");
    printf("add rdi, 8\n");
    printf(".L%d:\n", l_tail);
    printf("and rdx, 7\n");
    printf("jz .L%d\n", l_wrap);
    printf("add rsi, 15\n");
    printf(".L%d:\n", l_loop);
    printf("mov al, [rsi]\n");
    printf("mov [rdi], al\n");
    printf("dec rsi\n");
    printf("inc rdi\n");
    printf("dec rdx\n");
    printf("jnz .L%d\n", l_loop);
    printf(".L%d:\n", l_wrap);
    asm_emit_str_alloc();
    printf("mov rcx, [rsp+16]\n");
    printf("mov [rax+%d], rcx\n", chars_off);
    printf("add rsp, 24\n");
    printf("ret\n");
    cg_set_stack_depth(saved_depth);
}

// rdi = self._chars ([char])。
// 先頭空白（32 および 9..13）と任意符号を読み、数字が続く間だけ atoi 変換する。
void asm_emit_rt_str_to_int(void) {
    int word = layout_word_bytes();
    int l_ws = cg_new_label();
    int l_ws_done = cg_new_label();
    int l_plus = cg_new_label();
    int l_digits = cg_new_label();
    int l_dloop = cg_new_label();
    int l_finish = cg_new_label();
    int l_done = cg_new_label();
    int l_ret = cg_new_label();
    printf("__rt_spell_str_to_int:\n");
    printf("mov rdx, [rdi-%d]\n", word);
    printf("xor esi, esi\n");
    printf("mov r9, 0x100003e00\n");
    printf(".L%d:\n", l_ws);
    printf("cmp rsi, rdx\n");
    printf("jae .L%d\n", l_ws_done);
    printf("movzx eax, byte ptr [rdi+rsi]\n");
    printf("cmp al, 32\n");
    printf("ja .L%d\n", l_ws_done);
    printf("bt r9, rax\n");
    printf("jnc .L%d\n", l_ws_done);
    printf("inc rsi\n");
    printf("jmp .L%d\n", l_ws);
    printf(".L%d:\n", l_ws_done);
    printf("xor r8d, r8d\n");
    printf("cmp rsi, rdx\n");
    printf("jae .L%d\n", l_done);
    printf("movzx eax, byte ptr [rdi+rsi]\n");
    printf("cmp al, 45\n");
    printf("jne .L%d\n", l_plus);
    printf("mov r8d, 1\n");
    printf("inc rsi\n");
    printf("jmp .L%d\n", l_digits);
    printf(".L%d:\n", l_plus);
    printf("cmp al, 43\n");
    printf("jne .L%d\n", l_digits);
    printf("inc rsi\n");
    printf(".L%d:\n", l_digits);
    printf("xor eax, eax\n");
    printf(".L%d:\n", l_dloop);
    printf("cmp rsi, rdx\n");
    printf("jae .L%d\n", l_finish);
    printf("movzx ecx, byte ptr [rdi+rsi]\n");
    printf("sub ecx, 48\n");
    printf("cmp ecx, 9\n");
    printf("ja .L%d\n", l_finish);
    printf("imul rax, rax, 10\n");
    printf("sub rax, rcx\n");
    printf("inc rsi\n");
    printf("jmp .L%d\n", l_dloop);
    printf(".L%d:\n", l_finish);
    printf("test r8d, r8d\n");
    printf("jnz .L%d\n", l_ret);
    printf("neg rax\n");
    printf(".L%d:\n", l_ret);
    printf("ret\n");
    printf(".L%d:\n", l_done);
    printf("xor eax, eax\n");
    printf("ret\n");
}

// rdi = self._chars ([char])。
// h = 5381; for c in self._chars: h = h *% 1000000007 +% c
// 4バイトずつ展開し、h * K^4 と ((c0*K+c1)*K^2 + (c2*K+c3)) を並列実行して imul 依存鎖を縮める。
void asm_emit_rt_str_hash(void) {
    int word = layout_word_bytes();
    int l_loop4 = cg_new_label();
    int l_tail2 = cg_new_label();
    int l_tail1 = cg_new_label();
    int l_done = cg_new_label();
    printf("__rt_spell_str_hash:\n");
    printf("mov eax, 5381\n");
    printf("mov rcx, [rdi-%d]\n", word);
    printf("mov rdx, rcx\n");
    printf("mov rsi, 1000000014000000049\n");
    printf("shr rdx, 2\n");
    printf("jz .L%d\n", l_tail2);
    printf("mov r8, 2173964608407773537\n");
    printf(".L%d:\n", l_loop4);
    printf("movzx r9d, byte ptr [rdi]\n");
    printf("movzx r10d, byte ptr [rdi+1]\n");
    printf("movzx r11d, byte ptr [rdi+2]\n");
    printf("imul rax, r8\n");
    printf("imul r9, r9, 1000000007\n");
    printf("add r9, r10\n");
    printf("movzx r10d, byte ptr [rdi+3]\n");
    printf("imul r9, rsi\n");
    printf("imul r11, r11, 1000000007\n");
    printf("add r11, r10\n");
    printf("add r9, r11\n");
    printf("add rax, r9\n");
    printf("add rdi, 4\n");
    printf("dec rdx\n");
    printf("jnz .L%d\n", l_loop4);
    printf(".L%d:\n", l_tail2);
    printf("test cl, 2\n");
    printf("jz .L%d\n", l_tail1);
    printf("movzx r9d, byte ptr [rdi]\n");
    printf("movzx r10d, byte ptr [rdi+1]\n");
    printf("imul rax, rsi\n");
    printf("imul r9, r9, 1000000007\n");
    printf("add r9, r10\n");
    printf("add rax, r9\n");
    printf("add rdi, 2\n");
    printf(".L%d:\n", l_tail1);
    printf("test cl, 1\n");
    printf("jz .L%d\n", l_done);
    printf("movzx r9d, byte ptr [rdi]\n");
    printf("imul rax, rax, 1000000007\n");
    printf("add rax, r9\n");
    printf(".L%d:\n", l_done);
    printf("ret\n");
}

// rdi = sep._chars ([char]), rsi = a ([str])。
// 合計長を先に求め、結果の [char] を1回だけ確保してコピーする。
void asm_emit_rt_str_join(void) {
    Class* str_class = find_class("str", 3);
    int word = layout_word_bytes();
    int header = layout_array_header_bytes();
    int chars_off = str_class->fields->offset;
    int l_measure = cg_new_label();
    int l_measure_done = cg_new_label();
    int l_no_sep_total = cg_new_label();
    int l_copy_sep = cg_new_label();
    int l_copy_elem = cg_new_label();
    int l_copy_next = cg_new_label();
    int l_sep_memcpy = cg_new_label();
    int l_elem_memcpy = cg_new_label();
    int l_copy_done = cg_new_label();
    int saved_depth = cg_set_stack_depth(1); // 戻りアドレス
    printf("__rt_spell_str_join:\n");
    cg_emit_push("rbx");
    cg_emit_push("r12");
    cg_emit_push("r13");
    cg_emit_push("r14");
    cg_emit_push("r15");
    printf("sub rsp, 16\n");
    cg_set_stack_depth(8); // 戻りアドレス + 5 pushes + 16B -> 16B 整列済み
    printf("mov rbx, rdi\n");                  // sep._chars
    printf("mov r12, rsi\n");                  // a
    printf("mov r13, [rsi-%d]\n", word);       // n = a.len
    printf("mov r14, [rdi-%d]\n", word);       // sep_len = sep._chars.len
    printf("xor r15d, r15d\n");                // total = 0
    printf("xor ecx, ecx\n");                  // i = 0
    printf(".L%d:\n", l_measure);
    printf("cmp rcx, r13\n");
    printf("jae .L%d\n", l_measure_done);
    printf("mov rax, [r12+rcx*8]\n");
    printf("mov rax, [rax+%d]\n", chars_off);
    printf("add r15, [rax-%d]\n", word);
    printf("inc rcx\n");
    printf("jmp .L%d\n", l_measure);
    printf(".L%d:\n", l_measure_done);
    printf("cmp r13, 1\n");
    printf("jbe .L%d\n", l_no_sep_total);
    printf("lea rax, [r13-1]\n");
    printf("imul rax, r14\n");
    printf("add r15, rax\n");
    printf(".L%d:\n", l_no_sep_total);
    printf("lea rdi, [r15+%d]\n", header);
    cg_emit_rt_call("malloc");
    emit_array_header_init("rax", "r15", "r15");
    printf("lea r15, [rax+%d]\n", header);
    printf("mov [rsp], r15\n");                // out_data
    printf("lea r13, [r12+r13*8]\n");          // end = a + n * 8
    printf("cmp r12, r13\n");
    printf("jae .L%d\n", l_copy_done);
    printf("jmp .L%d\n", l_copy_elem);
    printf(".L%d:\n", l_copy_sep);
    printf("test r14, r14\n");
    printf("jz .L%d\n", l_copy_elem);
    printf("cmp r14, 1\n");
    printf("jne .L%d\n", l_sep_memcpy);
    printf("mov al, byte ptr [rbx]\n");
    printf("mov [r15], al\n");
    printf("inc r15\n");
    printf("jmp .L%d\n", l_copy_elem);
    printf(".L%d:\n", l_sep_memcpy);
    printf("mov rdi, r15\n");
    printf("mov rsi, rbx\n");
    printf("mov rdx, r14\n");
    cg_emit_rt_call("memcpy");
    printf("add r15, r14\n");
    printf(".L%d:\n", l_copy_elem);
    printf("mov rax, [r12]\n");
    printf("add r12, 8\n");
    printf("mov rsi, [rax+%d]\n", chars_off);
    printf("mov rdx, [rsi-%d]\n", word);
    printf("test rdx, rdx\n");
    printf("jz .L%d\n", l_copy_next);
    printf("cmp rdx, 32\n");
    printf("ja .L%d\n", l_elem_memcpy);
    printf("mov rdi, r15\n");
    printf("mov rcx, rdx\n");
    printf("rep movsb\n");
    printf("mov r15, rdi\n");
    printf("jmp .L%d\n", l_copy_next);
    printf(".L%d:\n", l_elem_memcpy);
    printf("mov [rsp+8], rdx\n");
    printf("mov rdi, r15\n");
    cg_emit_rt_call("memcpy");
    printf("add r15, [rsp+8]\n");
    printf(".L%d:\n", l_copy_next);
    printf("cmp r12, r13\n");
    printf("jb .L%d\n", l_copy_sep);
    printf(".L%d:\n", l_copy_done);
    asm_emit_str_alloc();
    printf("mov rcx, [rsp]\n");
    printf("mov [rax+%d], rcx\n", chars_off);
    printf("add rsp, 16\n");
    cg_emit_pop("r15");
    cg_emit_pop("r14");
    cg_emit_pop("r13");
    cg_emit_pop("r12");
    cg_emit_pop("rbx");
    printf("ret\n");
    cg_set_stack_depth(saved_depth);
}

// rdi = self._chars ([char]), rsi = o._chars ([char])。
// 合計長で1回だけ確保し、両方を rep movsb / memcpy でコピーして新しい str に包む。
void asm_emit_rt_str_add(void) {
    Class* str_class = find_class("str", 3);
    int word = layout_word_bytes();
    int header = layout_array_header_bytes();
    int chars_off = str_class->fields->offset;
    int l_mem1 = cg_new_label();
    int l_copy2 = cg_new_label();
    int l_mem2 = cg_new_label();
    int l_wrap = cg_new_label();
    int saved_depth = cg_set_stack_depth(6); // 戻りアドレス + 40B -> 16B 整列済み
    printf("__rt_spell_str_add:\n");
    printf("sub rsp, 40\n");
    printf("mov [rsp], rdi\n");
    printf("mov [rsp+8], rsi\n");
    printf("mov rcx, [rdi-%d]\n", word);
    printf("mov rdx, [rsi-%d]\n", word);
    printf("mov [rsp+16], rcx\n");
    printf("mov [rsp+24], rdx\n");
    printf("add rcx, rdx\n");
    printf("lea rdi, [rcx+%d]\n", header);
    cg_emit_rt_call("malloc");
    printf("mov rcx, [rsp+16]\n");
    printf("add rcx, [rsp+24]\n");
    emit_array_header_init("rax", "rcx", "rcx");
    printf("add rax, %d\n", header);
    printf("mov [rsp+32], rax\n");
    printf("mov rdx, [rsp+16]\n");
    printf("test rdx, rdx\n");
    printf("jz .L%d\n", l_copy2);
    printf("mov rdi, rax\n");
    printf("mov rsi, [rsp]\n");
    printf("cmp rdx, 32\n");
    printf("ja .L%d\n", l_mem1);
    printf("mov rcx, rdx\n");
    printf("rep movsb\n");
    printf("jmp .L%d\n", l_copy2);
    printf(".L%d:\n", l_mem1);
    cg_emit_rt_call("memcpy");
    printf(".L%d:\n", l_copy2);
    printf("mov rdx, [rsp+24]\n");
    printf("test rdx, rdx\n");
    printf("jz .L%d\n", l_wrap);
    printf("mov rdi, [rsp+32]\n");
    printf("add rdi, [rsp+16]\n");
    printf("mov rsi, [rsp+8]\n");
    printf("cmp rdx, 32\n");
    printf("ja .L%d\n", l_mem2);
    printf("mov rcx, rdx\n");
    printf("rep movsb\n");
    printf("jmp .L%d\n", l_wrap);
    printf(".L%d:\n", l_mem2);
    cg_emit_rt_call("memcpy");
    printf(".L%d:\n", l_wrap);
    asm_emit_str_alloc();
    printf("mov rcx, [rsp+32]\n");
    printf("mov [rax+%d], rcx\n", chars_off);
    printf("add rsp, 40\n");
    printf("ret\n");
    cg_set_stack_depth(saved_depth);
}

static void emit_rt_str_affix(bool from_end) {
    int l_true = cg_new_label();
    int l_false = cg_new_label();
    int l_single = cg_new_label();
    int word = layout_word_bytes();
    printf("%s:\n", from_end ? "__rt_spell_str_ends_with" : "__rt_spell_str_starts_with");
    printf("mov rdx, [rsi-%d]\n", word);
    printf("test rdx, rdx\n");
    printf("jz .L%d\n", l_true);
    printf("mov rax, [rdi-%d]\n", word);
    printf("cmp rax, rdx\n");
    printf("jb .L%d\n", l_false);
    if (from_end) {
        printf("sub rax, rdx\n");
        printf("add rdi, rax\n");
    }
    printf("cmp rdx, 1\n");
    printf("je .L%d\n", l_single);
    int saved_depth = cg_set_stack_depth(1); // 戻りアドレス
    cg_emit_rt_call("memcmp");
    cg_set_stack_depth(saved_depth);
    printf("test eax, eax\n");
    printf("sete al\n");
    printf("movzx eax, al\n");
    printf("ret\n");
    printf(".L%d:\n", l_single);
    printf("mov al, [rdi]\n");
    printf("cmp al, [rsi]\n");
    printf("sete al\n");
    printf("movzx eax, al\n");
    printf("ret\n");
    printf(".L%d:\nmov eax, 1\nret\n", l_true);
    printf(".L%d:\nxor eax, eax\nret\n", l_false);
}

void asm_emit_rt_str_starts_with(void) {
    emit_rt_str_affix(false);
}

void asm_emit_rt_str_ends_with(void) {
    emit_rt_str_affix(true);
}

// rdi = self._chars ([char]), rsi = sub._chars ([char])。
// 重ならない出現回数を返す。空の sub は self.len + 1。
void asm_emit_rt_str_count(void) {
    int l_empty = cg_new_label();
    int l_zero = cg_new_label();
    int l_single = cg_new_label();
    int l_single_sse32 = cg_new_label();
    int l_single_tail16 = cg_new_label();
    int l_single_hadd = cg_new_label();
    int l_single_tail = cg_new_label();
    int l_single_loop = cg_new_label();
    int l_single_done = cg_new_label();
    int l_multi_loop = cg_new_label();
    int l_done = cg_new_label();
    int word = layout_word_bytes();
    printf("__rt_spell_str_count:\n");
    printf("mov rax, [rdi-%d]\n", word);
    printf("mov rcx, [rsi-%d]\n", word);
    printf("test rcx, rcx\n");
    printf("jz .L%d\n", l_empty);
    printf("cmp rax, rcx\n");
    printf("jb .L%d\n", l_zero);
    printf("cmp rcx, 1\n");
    printf("je .L%d\n", l_single);
    int saved_depth = cg_set_stack_depth(1); // 戻りアドレス（5 pushes で 6 = 16B 整列）
    cg_emit_push("rbx");
    cg_emit_push("r12");
    cg_emit_push("r13");
    cg_emit_push("r14");
    cg_emit_push("r15");
    printf("mov rbx, rdi\n");
    printf("lea r12, [rdi+rax]\n");
    printf("mov r13, rsi\n");
    printf("mov r14, rcx\n");
    printf("xor r15d, r15d\n");
    printf(".L%d:\n", l_multi_loop);
    printf("mov rsi, r12\n");
    printf("sub rsi, rbx\n");
    printf("cmp rsi, r14\n");
    printf("jb .L%d\n", l_done);
    printf("mov rdi, rbx\n");
    printf("mov rdx, r13\n");
    printf("mov rcx, r14\n");
    cg_emit_rt_call("memmem");
    printf("test rax, rax\n");
    printf("jz .L%d\n", l_done);
    printf("inc r15\n");
    printf("lea rbx, [rax+r14]\n");
    printf("jmp .L%d\n", l_multi_loop);
    printf(".L%d:\n", l_done);
    printf("mov rax, r15\n");
    cg_emit_pop("r15");
    cg_emit_pop("r14");
    cg_emit_pop("r13");
    cg_emit_pop("r12");
    cg_emit_pop("rbx");
    printf("ret\n");
    cg_set_stack_depth(saved_depth);
    printf(".L%d:\n", l_single);
    printf("movzx edx, byte ptr [rsi]\n");
    printf("mov r8, rax\n");
    printf("xor eax, eax\n");
    printf("cmp r8, 16\n");
    printf("jb .L%d\n", l_single_tail);
    printf("movd xmm2, edx\n");
    printf("punpcklbw xmm2, xmm2\n");
    printf("punpcklwd xmm2, xmm2\n");
    printf("pshufd xmm2, xmm2, 0\n");
    printf("pxor xmm3, xmm3\n");
    printf("pxor xmm4, xmm4\n");
    printf("mov r9d, 0x01010101\n");
    printf("movd xmm5, r9d\n");
    printf("pshufd xmm5, xmm5, 0\n");
    printf("mov rcx, r8\n");
    printf("shr rcx, 5\n");
    printf("jz .L%d\n", l_single_tail16);
    printf("pxor xmm7, xmm7\n");
    printf(".L%d:\n", l_single_sse32);
    printf("movdqu xmm0, [rdi]\n");
    printf("movdqu xmm6, [rdi+16]\n");
    printf("pcmpeqb xmm0, xmm2\n");
    printf("pcmpeqb xmm6, xmm2\n");
    printf("pand xmm0, xmm5\n");
    printf("pand xmm6, xmm5\n");
    printf("psadbw xmm0, xmm3\n");
    printf("psadbw xmm6, xmm3\n");
    printf("paddq xmm4, xmm0\n");
    printf("paddq xmm7, xmm6\n");
    printf("add rdi, 32\n");
    printf("dec rcx\n");
    printf("jnz .L%d\n", l_single_sse32);
    printf("paddq xmm4, xmm7\n");
    printf(".L%d:\n", l_single_tail16);
    printf("test r8b, 16\n");
    printf("jz .L%d\n", l_single_hadd);
    printf("movdqu xmm0, [rdi]\n");
    printf("pcmpeqb xmm0, xmm2\n");
    printf("pand xmm0, xmm5\n");
    printf("psadbw xmm0, xmm3\n");
    printf("paddq xmm4, xmm0\n");
    printf("add rdi, 16\n");
    printf(".L%d:\n", l_single_hadd);
    printf("movdqa xmm0, xmm4\n");
    printf("psrldq xmm0, 8\n");
    printf("paddq xmm4, xmm0\n");
    printf("movq rax, xmm4\n");
    printf(".L%d:\n", l_single_tail);
    printf("and r8, 15\n");
    printf("jz .L%d\n", l_single_done);
    printf("lea rcx, [rdi+r8]\n");
    printf("xor r8d, r8d\n");
    printf(".L%d:\n", l_single_loop);
    printf("cmp byte ptr [rdi], dl\n");
    printf("sete r8b\n");
    printf("add rax, r8\n");
    printf("inc rdi\n");
    printf("cmp rdi, rcx\n");
    printf("jne .L%d\n", l_single_loop);
    printf(".L%d:\n", l_single_done);
    printf("ret\n");
    printf(".L%d:\ninc rax\nret\n", l_empty);
    printf(".L%d:\nxor eax, eax\nret\n", l_zero);
}

// rdi = self._chars ([char]), rsi = n (int)。
// n <= 0 または self._chars が空なら空文字列を返す。1バイトは memset、複数バイトは倍加 memcpy。
void asm_emit_rt_str_mul(void) {
    Class* str_class = find_class("str", 3);
    int word = layout_word_bytes();
    int header = layout_array_header_bytes();
    int chars_off = str_class->fields->offset;
    int l_empty = cg_new_label();
    int l_alloc = cg_new_label();
    int l_big = cg_new_label();
    int l_nomem = cg_new_label();
    int l_multi = cg_new_label();
    int l_loop = cg_new_label();
    int l_wrap = cg_new_label();
    int saved_depth = cg_set_stack_depth(1);
    printf("%s:\n", builtin_rt_name(BUILTIN_STR_MUL));
    cg_emit_push("rbx");
    cg_emit_push("r12");
    cg_emit_push("r13");
    cg_emit_push("r14");
    cg_emit_push("r15");
    printf("mov r12, rdi\n");
    printf("mov r13, [rdi-%d]\n", word);
    printf("test rsi, rsi\n");
    printf("jle .L%d\n", l_empty);
    printf("test r13, r13\n");
    printf("jz .L%d\n", l_empty);
    printf("mov r15, r13\n");
    printf("imul r15, rsi\n");
    // 積が収まれば確保量は回り込まないので、大きすぎる値は malloc の失敗で分かる
    printf("jo .L%d\n", l_big);
    printf("jmp .L%d\n", l_alloc);
    printf(".L%d:\n", l_empty);
    printf("xor r15d, r15d\n");
    printf(".L%d:\n", l_alloc);
    printf("lea rdi, [r15+%d]\n", header);
    cg_emit_rt_call("malloc");
    printf("test rax, rax\n");
    printf("jz .L%d\n", l_nomem);
    emit_array_header_init("rax", "r15", "r15");
    printf("lea rbx, [rax+%d]\n", header);
    printf("test r15, r15\n");
    printf("jz .L%d\n", l_wrap);
    printf("cmp r13, 1\n");
    printf("jne .L%d\n", l_multi);
    printf("mov rdi, rbx\n");
    printf("movzx esi, byte ptr [r12]\n");
    printf("mov rdx, r15\n");
    cg_emit_rt_call("memset");
    printf("jmp .L%d\n", l_wrap);
    printf(".L%d:\n", l_multi);
    printf("mov rdi, rbx\n");
    printf("mov rsi, r12\n");
    printf("mov rdx, r13\n");
    cg_emit_rt_call("memcpy");
    printf("mov r12, r13\n");
    printf(".L%d:\n", l_loop);
    printf("cmp r12, r15\n");
    printf("jae .L%d\n", l_wrap);
    printf("mov rdx, r15\n");
    printf("sub rdx, r12\n");
    printf("cmp rdx, r12\n");
    printf("cmova rdx, r12\n");
    printf("lea rdi, [rbx+r12]\n");
    printf("mov rsi, rbx\n");
    printf("mov r14, rdx\n");
    cg_emit_rt_call("memcpy");
    printf("add r12, r14\n");
    printf("jmp .L%d\n", l_loop);
    printf(".L%d:\n", l_wrap);
    asm_emit_str_alloc();
    printf("mov [rax+%d], rbx\n", chars_off);
    cg_emit_pop("r15");
    cg_emit_pop("r14");
    cg_emit_pop("r13");
    cg_emit_pop("r12");
    cg_emit_pop("rbx");
    printf("ret\n");
    printf(".L%d:\n", l_big);
    asm_emit_array_size_fail("r13", "rsi");
    printf(".L%d:\n", l_nomem);
    asm_emit_array_size_fail("r15", "1");
    cg_set_stack_depth(saved_depth);
}

// rdi = self._chars ([char]), rsi = old._chars ([char]), rdx = new._chars ([char])。
// 空の old は各文字の前後と末尾に new を挿入、1バイト同士は単一走査で置換、
// それ以外は memmem で出現数を数えて1回確保し memcpy で組み立てる。
void asm_emit_rt_str_replace(void) {
    Class* str_class = find_class("str", 3);
    int word = layout_word_bytes();
    int header = layout_array_header_bytes();
    int chars_off = str_class->fields->offset;
    int l_empty_old = cg_new_label();
    int l_emp_loop = cg_new_label();
    int l_emp_skip = cg_new_label();
    int l_emp_tail = cg_new_label();
    int l_single = cg_new_label();
    int l_single_sse32 = cg_new_label();
    int l_single_tail16 = cg_new_label();
    int l_single_tail = cg_new_label();
    int l_single_loop = cg_new_label();
    int l_one_any = cg_new_label();
    int l_one_cnt_sse = cg_new_label();
    int l_one_cnt_tail = cg_new_label();
    int l_one_cnt_loop = cg_new_label();
    int l_one_cnt_done = cg_new_label();
    int l_one_exp = cg_new_label();
    int l_one_del_loop = cg_new_label();
    int l_one_del_skip = cg_new_label();
    int l_one_exp_loop = cg_new_label();
    int l_one_exp_hit = cg_new_label();
    int l_one_exp_2 = cg_new_label();
    int l_one_exp_mem = cg_new_label();
    int l_one_exp_next = cg_new_label();
    int l_copy_self = cg_new_label();
    int l_check_len = cg_new_label();
    int l_cnt_loop = cg_new_label();
    int l_cnt_done = cg_new_label();
    int l_cpy_loop = cg_new_label();
    int l_skip_chunk = cg_new_label();
    int l_skip_new = cg_new_label();
    int l_cpy_tail = cg_new_label();
    int l_wrap = cg_new_label();
    int saved_depth = cg_set_stack_depth(1);
    printf("%s:\n", builtin_rt_name(BUILTIN_STR_REPLACE));
    cg_emit_push("rbx");
    cg_emit_push("r12");
    cg_emit_push("r13");
    cg_emit_push("r14");
    cg_emit_push("r15");
    printf("sub rsp, 48\n");
    printf("mov [rsp], rdi\n");
    printf("mov [rsp+8], rsi\n");
    printf("mov [rsp+16], rdx\n");
    printf("mov rax, [rdi-%d]\n", word);
    printf("mov [rsp+24], rax\n");
    printf("mov r14, [rsi-%d]\n", word);
    printf("mov rcx, [rdx-%d]\n", word);
    printf("mov [rsp+32], rcx\n");
    printf("mov r12, rdi\n");
    printf("lea r13, [rdi+rax]\n");
    printf("test r14, r14\n");
    printf("jz .L%d\n", l_empty_old);
    printf("cmp r14, 1\n");
    printf("jne .L%d\n", l_check_len);
    printf("cmp rcx, 1\n");
    printf("je .L%d\n", l_single);
    printf("jmp .L%d\n", l_one_any);
    printf(".L%d:\n", l_check_len);
    printf("cmp rax, r14\n");
    printf("jb .L%d\n", l_copy_self);
    printf("xor r15d, r15d\n");
    printf(".L%d:\n", l_cnt_loop);
    printf("mov rsi, r13\n");
    printf("sub rsi, r12\n");
    printf("cmp rsi, r14\n");
    printf("jb .L%d\n", l_cnt_done);
    printf("mov rdi, r12\n");
    printf("mov rdx, [rsp+8]\n");
    printf("mov rcx, r14\n");
    cg_emit_rt_call("memmem");
    printf("test rax, rax\n");
    printf("jz .L%d\n", l_cnt_done);
    printf("inc r15\n");
    printf("lea r12, [rax+r14]\n");
    printf("jmp .L%d\n", l_cnt_loop);
    printf(".L%d:\n", l_cnt_done);
    printf("test r15, r15\n");
    printf("jz .L%d\n", l_copy_self);
    printf("mov rax, [rsp+32]\n");
    printf("sub rax, r14\n");
    printf("imul rax, r15\n");
    printf("add rax, [rsp+24]\n");
    printf("mov rbx, rax\n");
    printf("lea rdi, [rax+%d]\n", header);
    cg_emit_rt_call("malloc");
    emit_array_header_init("rax", "rbx", "rbx");
    printf("lea rbx, [rax+%d]\n", header);
    printf("mov [rsp+40], rbx\n");
    printf("mov r12, [rsp]\n");
    printf(".L%d:\n", l_cpy_loop);
    printf("test r15, r15\n");
    printf("jz .L%d\n", l_cpy_tail);
    printf("mov rdi, r12\n");
    printf("mov rsi, r13\n");
    printf("sub rsi, r12\n");
    printf("mov rdx, [rsp+8]\n");
    printf("mov rcx, r14\n");
    cg_emit_rt_call("memmem");
    printf("lea rcx, [rax+r14]\n");
    printf("mov [rsp], rcx\n");
    printf("mov rdx, rax\n");
    printf("sub rdx, r12\n");
    printf("test rdx, rdx\n");
    printf("jz .L%d\n", l_skip_chunk);
    printf("mov rdi, rbx\n");
    printf("mov rsi, r12\n");
    printf("add rbx, rdx\n");
    cg_emit_rt_call("memcpy");
    printf(".L%d:\n", l_skip_chunk);
    printf("mov rdx, [rsp+32]\n");
    printf("test rdx, rdx\n");
    printf("jz .L%d\n", l_skip_new);
    printf("mov rdi, rbx\n");
    printf("mov rsi, [rsp+16]\n");
    printf("add rbx, rdx\n");
    cg_emit_rt_call("memcpy");
    printf(".L%d:\n", l_skip_new);
    printf("mov r12, [rsp]\n");
    printf("dec r15\n");
    printf("jmp .L%d\n", l_cpy_loop);
    printf(".L%d:\n", l_cpy_tail);
    printf("mov rdx, r13\n");
    printf("sub rdx, r12\n");
    printf("test rdx, rdx\n");
    printf("jz .L%d\n", l_wrap);
    printf("mov rdi, rbx\n");
    printf("mov rsi, r12\n");
    cg_emit_rt_call("memcpy");
    printf("jmp .L%d\n", l_wrap);
    printf(".L%d:\n", l_copy_self);
    printf("mov rbx, [rsp+24]\n");
    printf("lea rdi, [rbx+%d]\n", header);
    cg_emit_rt_call("malloc");
    emit_array_header_init("rax", "rbx", "rbx");
    printf("lea rdi, [rax+%d]\n", header);
    printf("mov [rsp+40], rdi\n");
    printf("test rbx, rbx\n");
    printf("jz .L%d\n", l_wrap);
    printf("mov rsi, [rsp]\n");
    printf("mov rdx, rbx\n");
    cg_emit_rt_call("memcpy");
    printf("jmp .L%d\n", l_wrap);
    printf(".L%d:\n", l_single);
    printf("mov rbx, rax\n");
    printf("lea rdi, [rbx+%d]\n", header);
    cg_emit_rt_call("malloc");
    emit_array_header_init("rax", "rbx", "rbx");
    printf("lea rdi, [rax+%d]\n", header);
    printf("mov [rsp+40], rdi\n");
    printf("test rbx, rbx\n");
    printf("jz .L%d\n", l_wrap);
    printf("mov rsi, [rsp]\n");
    printf("mov r8, [rsp+8]\n");
    printf("movzx r8d, byte ptr [r8]\n");
    printf("mov r9, [rsp+16]\n");
    printf("movzx r9d, byte ptr [r9]\n");
    printf("cmp rbx, 16\n");
    printf("jb .L%d\n", l_single_tail);
    printf("movd xmm2, r8d\n");
    printf("punpcklbw xmm2, xmm2\n");
    printf("punpcklwd xmm2, xmm2\n");
    printf("pshufd xmm2, xmm2, 0\n");
    printf("movd xmm3, r9d\n");
    printf("punpcklbw xmm3, xmm3\n");
    printf("punpcklwd xmm3, xmm3\n");
    printf("pshufd xmm3, xmm3, 0\n");
    printf("mov rcx, rbx\n");
    printf("shr rcx, 5\n");
    printf("jz .L%d\n", l_single_tail16);
    printf(".L%d:\n", l_single_sse32);
    printf("movdqu xmm0, [rsi]\n");
    printf("movdqu xmm5, [rsi+16]\n");
    printf("movdqa xmm1, xmm0\n");
    printf("movdqa xmm6, xmm5\n");
    printf("pcmpeqb xmm1, xmm2\n");
    printf("pcmpeqb xmm6, xmm2\n");
    printf("movdqa xmm4, xmm1\n");
    printf("movdqa xmm7, xmm6\n");
    printf("pand xmm4, xmm3\n");
    printf("pand xmm7, xmm3\n");
    printf("pandn xmm1, xmm0\n");
    printf("pandn xmm6, xmm5\n");
    printf("por xmm4, xmm1\n");
    printf("por xmm7, xmm6\n");
    printf("movdqu [rdi], xmm4\n");
    printf("movdqu [rdi+16], xmm7\n");
    printf("add rsi, 32\n");
    printf("add rdi, 32\n");
    printf("dec rcx\n");
    printf("jnz .L%d\n", l_single_sse32);
    printf(".L%d:\n", l_single_tail16);
    printf("test bl, 16\n");
    printf("jz .L%d\n", l_single_tail);
    printf("movdqu xmm0, [rsi]\n");
    printf("movdqa xmm1, xmm0\n");
    printf("pcmpeqb xmm1, xmm2\n");
    printf("movdqa xmm4, xmm1\n");
    printf("pand xmm4, xmm3\n");
    printf("pandn xmm1, xmm0\n");
    printf("por xmm4, xmm1\n");
    printf("movdqu [rdi], xmm4\n");
    printf("add rsi, 16\n");
    printf("add rdi, 16\n");
    printf(".L%d:\n", l_single_tail);
    printf("and rbx, 15\n");
    printf("jz .L%d\n", l_wrap);
    printf("mov rcx, rbx\n");
    printf(".L%d:\n", l_single_loop);
    printf("movzx eax, byte ptr [rsi]\n");
    printf("cmp eax, r8d\n");
    printf("cmove eax, r9d\n");
    printf("mov [rdi], al\n");
    printf("inc rsi\n");
    printf("inc rdi\n");
    printf("dec rcx\n");
    printf("jnz .L%d\n", l_single_loop);
    printf("jmp .L%d\n", l_wrap);
    // old.len == 1 かつ new.len != 1: SSE2 で出現数を数えて1回確保し、直接走査で置換・削除する。
    printf(".L%d:\n", l_one_any);
    printf("test rax, rax\n");
    printf("jz .L%d\n", l_copy_self);
    printf("mov rsi, [rsp+8]\n");
    printf("movzx r14d, byte ptr [rsi]\n");
    printf("xor r15d, r15d\n");
    printf("mov rcx, rax\n");
    printf("shr rcx, 4\n");
    printf("jz .L%d\n", l_one_cnt_tail);
    printf("movd xmm1, r14d\n");
    printf("punpcklbw xmm1, xmm1\n");
    printf("punpcklwd xmm1, xmm1\n");
    printf("pshufd xmm1, xmm1, 0\n");
    printf("pcmpeqb xmm2, xmm2\n");
    printf("psrlw xmm2, 15\n");
    printf("packuswb xmm2, xmm2\n");
    printf("pxor xmm3, xmm3\n");
    printf("pxor xmm4, xmm4\n");
    printf(".L%d:\n", l_one_cnt_sse);
    printf("movdqu xmm0, [r12]\n");
    printf("pcmpeqb xmm0, xmm1\n");
    printf("pand xmm0, xmm2\n");
    printf("psadbw xmm0, xmm4\n");
    printf("paddq xmm3, xmm0\n");
    printf("add r12, 16\n");
    printf("dec rcx\n");
    printf("jnz .L%d\n", l_one_cnt_sse);
    printf("movdqa xmm0, xmm3\n");
    printf("psrldq xmm0, 8\n");
    printf("paddq xmm3, xmm0\n");
    printf("movq r15, xmm3\n");
    printf(".L%d:\n", l_one_cnt_tail);
    printf("and rax, 15\n");
    printf("jz .L%d\n", l_one_cnt_done);
    printf("xor edx, edx\n");
    printf(".L%d:\n", l_one_cnt_loop);
    printf("cmp byte ptr [r12], r14b\n");
    printf("sete dl\n");
    printf("add r15, rdx\n");
    printf("inc r12\n");
    printf("cmp r12, r13\n");
    printf("jb .L%d\n", l_one_cnt_loop);
    printf(".L%d:\n", l_one_cnt_done);
    printf("test r15, r15\n");
    printf("jz .L%d\n", l_copy_self);
    printf("mov rax, [rsp+32]\n");
    printf("dec rax\n");
    printf("imul rax, r15\n");
    printf("add rax, [rsp+24]\n");
    printf("mov rbx, rax\n");
    printf("lea rdi, [rax+%d]\n", header);
    cg_emit_rt_call("malloc");
    emit_array_header_init("rax", "rbx", "rbx");
    printf("lea rbx, [rax+%d]\n", header);
    printf("mov [rsp+40], rbx\n");
    printf("mov r12, [rsp]\n");
    printf("cmp qword ptr [rsp+32], 0\n");
    printf("jne .L%d\n", l_one_exp);
    printf(".L%d:\n", l_one_del_loop);
    printf("movzx eax, byte ptr [r12]\n");
    printf("cmp al, r14b\n");
    printf("je .L%d\n", l_one_del_skip);
    printf("mov [rbx], al\n");
    printf("inc rbx\n");
    printf(".L%d:\n", l_one_del_skip);
    printf("inc r12\n");
    printf("cmp r12, r13\n");
    printf("jb .L%d\n", l_one_del_loop);
    printf("jmp .L%d\n", l_wrap);
    printf(".L%d:\n", l_one_exp);
    printf("mov r8, [rsp+16]\n");
    printf("mov r9, [rsp+32]\n");
    printf("cmp r9, 2\n");
    printf("jne .L%d\n", l_one_exp_loop);
    printf("movzx r10d, word ptr [r8]\n");
    printf(".L%d:\n", l_one_exp_2);
    printf("movzx eax, byte ptr [r12]\n");
    printf("cmp al, r14b\n");
    printf("mov [rbx], al\n");
    printf("je .L%d\n", l_one_exp_hit);
    printf("inc rbx\n");
    printf("inc r12\n");
    printf("cmp r12, r13\n");
    printf("jb .L%d\n", l_one_exp_2);
    printf("jmp .L%d\n", l_wrap);
    printf(".L%d:\n", l_one_exp_hit);
    printf("mov [rbx], r10w\n");
    printf("add rbx, 2\n");
    printf("inc r12\n");
    printf("cmp r12, r13\n");
    printf("jb .L%d\n", l_one_exp_2);
    printf("jmp .L%d\n", l_wrap);
    printf(".L%d:\n", l_one_exp_loop);
    printf("movzx eax, byte ptr [r12]\n");
    printf("cmp al, r14b\n");
    printf("jne .L%d\n", l_one_exp_next);
    printf("mov rdi, rbx\n");
    printf("mov rsi, r8\n");
    printf("mov rdx, r9\n");
    printf("add rbx, r9\n");
    printf("cmp r9, 32\n");
    printf("ja .L%d\n", l_one_exp_mem);
    printf("mov rcx, r9\n");
    printf("rep movsb\n");
    printf("inc r12\n");
    printf("cmp r12, r13\n");
    printf("jb .L%d\n", l_one_exp_loop);
    printf("jmp .L%d\n", l_wrap);
    printf(".L%d:\n", l_one_exp_mem);
    printf("mov [rsp+8], r8\n");
    printf("mov [rsp+24], r9\n");
    cg_emit_rt_call("memcpy");
    printf("mov r8, [rsp+8]\n");
    printf("mov r9, [rsp+24]\n");
    printf("inc r12\n");
    printf("cmp r12, r13\n");
    printf("jb .L%d\n", l_one_exp_loop);
    printf("jmp .L%d\n", l_wrap);
    printf(".L%d:\n", l_one_exp_next);
    printf("mov [rbx], al\n");
    printf("inc rbx\n");
    printf("inc r12\n");
    printf("cmp r12, r13\n");
    printf("jb .L%d\n", l_one_exp_loop);
    printf("jmp .L%d\n", l_wrap);
    printf(".L%d:\n", l_empty_old);
    printf("lea rbx, [rax+1]\n");
    printf("imul rbx, rcx\n");
    printf("add rbx, rax\n");
    printf("lea rdi, [rbx+%d]\n", header);
    cg_emit_rt_call("malloc");
    emit_array_header_init("rax", "rbx", "rbx");
    printf("lea rbx, [rax+%d]\n", header);
    printf("mov [rsp+40], rbx\n");
    printf("mov r14, [rsp+24]\n");
    printf(".L%d:\n", l_emp_loop);
    printf("test r14, r14\n");
    printf("jz .L%d\n", l_emp_tail);
    printf("mov rdx, [rsp+32]\n");
    printf("test rdx, rdx\n");
    printf("jz .L%d\n", l_emp_skip);
    printf("mov rdi, rbx\n");
    printf("mov rsi, [rsp+16]\n");
    printf("add rbx, rdx\n");
    cg_emit_rt_call("memcpy");
    printf(".L%d:\n", l_emp_skip);
    printf("mov al, [r12]\n");
    printf("mov [rbx], al\n");
    printf("inc r12\n");
    printf("inc rbx\n");
    printf("dec r14\n");
    printf("jmp .L%d\n", l_emp_loop);
    printf(".L%d:\n", l_emp_tail);
    printf("mov rdx, [rsp+32]\n");
    printf("test rdx, rdx\n");
    printf("jz .L%d\n", l_wrap);
    printf("mov rdi, rbx\n");
    printf("mov rsi, [rsp+16]\n");
    cg_emit_rt_call("memcpy");
    printf(".L%d:\n", l_wrap);
    asm_emit_str_alloc();
    printf("mov rcx, [rsp+40]\n");
    printf("mov [rax+%d], rcx\n", chars_off);
    printf("add rsp, 48\n");
    cg_emit_pop("r15");
    cg_emit_pop("r14");
    cg_emit_pop("r13");
    cg_emit_pop("r12");
    cg_emit_pop("rbx");
    printf("ret\n");
    cg_set_stack_depth(saved_depth);
}

// rdi = self (str), rsi = lo, rdx = hi。境界は 0 <= lo <= hi <= self.len。
void asm_emit_rt_str_slice(void) {
    Class* str_class = find_class("str", 3);
    int header = layout_array_header_bytes();
    int chars_off = str_class->fields->offset;
    int no_copy = cg_new_label();
    int saved_depth = cg_set_stack_depth(4); // 戻りアドレスと24バイトの作業領域
    printf("%s:\n", builtin_rt_name(BUILTIN_STR_SLICE));
    printf("sub rsp, 24\n");
    printf("mov rdi, [rdi+%d]\n", chars_off);
    printf("sub rdx, rsi\n");
    printf("add rsi, rdi\n");
    printf("mov [rsp], rsi\n");
    printf("mov [rsp+8], rdx\n");
    printf("lea rdi, [rdx+%d]\n", header);
    cg_emit_rt_call("malloc");
    printf("mov rdx, [rsp+8]\n");
    emit_array_header_init("rax", "rdx", "rdx");
    printf("add rax, %d\n", header);
    printf("mov [rsp+16], rax\n");
    printf("test rdx, rdx\n");
    printf("je .L%d\n", no_copy);
    printf("mov rdi, rax\n");
    printf("mov rsi, [rsp]\n");
    cg_emit_rt_call("memcpy");
    printf(".L%d:\n", no_copy);
    asm_emit_str_alloc();
    printf("mov rcx, [rsp+16]\n");
    printf("mov [rax+%d], rcx\n", chars_off);
    printf("add rsp, 24\n");
    printf("ret\n");
    cg_set_stack_depth(saved_depth);
}

// 純粋な補間式の評価後に、各 int をスタック上で一度だけ桁取りする。
// リテラルと int.__str__ が 0 に返す共有 str は実行時の内容を読む。
// 合計長が決まったら、最終 str が所有する配列へ各部品をまとめて写す。
void asm_emit_rt_fstr(int zero_lit) {
    int saved_depth = cg_set_stack_depth(1);
    printf("__rt_spell_fstr:\n");
    cg_emit_push("rbx");
    cg_emit_push("r12");
    cg_emit_push("r13");
    cg_emit_push("r14");
    printf("mov rbx, rdi\n");
    printf("mov r12, rdi\n");
    printf("imul rsi, %d\n", FSTR_PART_BYTES);
    printf("lea r13, [rdi+rsi]\n");
    printf("xor r14d, r14d\n");
    printf(".Lrt_fstr_measure:\n");
    printf("mov rax, [r12]\n");
    printf("cmp qword ptr [r12+8], 0\n");
    printf("je .Lrt_fstr_literal\n");
    printf("mov r8, rax\n");
    printf("test rax, rax\n");
    printf("jne .Lrt_fstr_integer\n");
    cg_emit_str_literal_ref(zero_lit);
    printf(".Lrt_fstr_literal:\n");
    printf("mov rdi, [rax]\n");
    printf("mov rcx, [rdi-8]\n");
    printf("jmp .Lrt_fstr_part\n");
    printf(".Lrt_fstr_integer:\n");
    printf("lea rdi, [r12+%d]\n", FSTR_PART_BYTES);
    printf("jns .Lrt_fstr_digits\n");
    // MIN_INT も符号なしの絶対値として扱える。
    printf("neg rax\n");
    printf(".Lrt_fstr_digits:\n");
    printf("mov esi, 10\n");
    printf(".Lrt_fstr_digit:\n");
    printf("xor edx, edx\n");
    printf("div rsi\n");
    printf("add dl, 48\n");
    printf("dec rdi\n");
    printf("mov [rdi], dl\n");
    printf("test rax, rax\n");
    printf("jne .Lrt_fstr_digit\n");
    printf("test r8, r8\n");
    printf("jns .Lrt_fstr_digit_len\n");
    printf("dec rdi\n");
    printf("mov byte ptr [rdi], 45\n");
    printf(".Lrt_fstr_digit_len:\n");
    printf("lea rcx, [r12+%d]\n", FSTR_PART_BYTES);
    printf("sub rcx, rdi\n");
    printf(".Lrt_fstr_part:\n");
    printf("mov [r12], rdi\n");
    printf("mov [r12+8], rcx\n");
    printf("add r14, rcx\n");
    printf("add r12, %d\n", FSTR_PART_BYTES);
    printf("cmp r12, r13\n");
    printf("jb .Lrt_fstr_measure\n");

    int header = layout_array_header_bytes();
    printf("lea rdi, [r14+%d]\n", header);
    cg_emit_rt_call("malloc");
    emit_array_header_init("rax", "r14", "r14");
    printf("lea r12, [rax+%d]\n", header);
    printf("mov rdi, r12\n");
    printf(".Lrt_fstr_copy:\n");
    printf("mov rsi, [rbx]\n");
    printf("mov rcx, [rbx+8]\n");
    printf("rep movsb\n");
    printf("add rbx, %d\n", FSTR_PART_BYTES);
    printf("cmp rbx, r13\n");
    printf("jb .Lrt_fstr_copy\n");
    asm_emit_str_alloc();
    printf("mov [rax], r12\n");
    cg_emit_pop("r14");
    cg_emit_pop("r13");
    cg_emit_pop("r12");
    cg_emit_pop("rbx");
    printf("ret\n");
    cg_set_stack_depth(saved_depth);
}
