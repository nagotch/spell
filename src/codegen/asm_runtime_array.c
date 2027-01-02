#include "codegen_internal.h"

// [int].cumsum の本体。入力は借用し、結果の配列を1回の走査で埋める。
void asm_emit_int_array_cumsum(void) {
    int header = layout_array_header_bytes();
    int word = layout_word_bytes();
    int loop = cg_new_label();
    int done = cg_new_label();
    int saved_depth = cg_set_stack_depth(4); // 戻りアドレスと24バイトの作業領域
    printf("sub rsp, 24\n");
    printf("mov [rsp], rdi\n");
    printf("mov rcx, [rdi-%d]\n", word);
    printf("mov [rsp+8], rcx\n");
    printf("lea rdi, [rcx*%d+%d]\n", word, header);
    cg_emit_rt_call("malloc");
    printf("mov rsi, [rsp]\n");
    printf("mov rcx, [rsp+8]\n");
    asm_emit_array_alloc_check("rcx");
    printf("add rsp, 24\n");
    cg_set_stack_depth(saved_depth);
    emit_array_header_init("rax", "rcx", "rcx");
    printf("add rax, %d\n", header);
    printf("test rcx, rcx\n");
    printf("jz .L%d\n", done);
    printf("xor edx, edx\n");
    printf("xor edi, edi\n");
    printf(".L%d:\n", loop);
    printf("add rdx, [rsi+rdi*%d]\n", word);
    printf("mov [rax+rdi*%d], rdx\n", word);
    printf("inc rdi\n");
    printf("cmp rdi, rcx\n");
    printf("jb .L%d\n", loop);
    printf(".L%d:\nret\n", done);
}

// ---- 配列組み込み・キャッシュ付き区間和ランタイムヘルパ ----

// rdi = self、rsi = lo、rdx = hi。境界は 0 <= lo <= hi <= self.len。
void asm_emit_rt_int_array_slice(void) {
    int header = layout_array_header_bytes();
    int stride = layout_word_bytes();
    int done = cg_new_label();
    int saved_depth = cg_set_stack_depth(4); // 戻りアドレスと24バイトの作業領域
    printf("%s:\n", builtin_rt_name(BUILTIN_INT_ARRAY_SLICE));
    printf("sub rsp, 24\n");
    printf("sub rdx, rsi\n");
    printf("lea rsi, [rdi+rsi*%d]\n", stride);
    printf("mov [rsp], rsi\n");
    printf("mov [rsp+8], rdx\n");
    printf("lea rdi, [rdx*%d+%d]\n", stride, header);
    cg_emit_rt_call("malloc");
    printf("mov rdx, [rsp+8]\n");
    asm_emit_array_alloc_check("rdx");
    emit_array_header_init("rax", "rdx", "rdx");
    printf("add rax, %d\n", header);
    printf("test rdx, rdx\n");
    printf("je .L%d\n", done);
    printf("mov rdi, rax\n");
    printf("mov rsi, [rsp]\n");
    printf("lea rdx, [rdx*%d]\n", stride);
    cg_emit_rt_call("memcpy");
    printf(".L%d:\n", done);
    printf("add rsp, 24\n");
    printf("ret\n");
    cg_set_stack_depth(saved_depth);
}

void asm_emit_rt_array_eq(SpellBuiltin builtin) {
    int different = cg_new_label();
    int same = cg_new_label();
    printf("%s:\n", builtin_rt_name(builtin));
    printf("mov rdx, [rdi-%d]\n", layout_word_bytes());
    printf("cmp rdx, [rsi-%d]\n", layout_word_bytes());
    printf("jne .L%d\n", different);
    printf("test rdx, rdx\n");
    printf("jz .L%d\n", same);
    if (builtin == BUILTIN_INT_ARRAY_EQ) {
        printf("lea rdx, [rdx*%d]\n", layout_word_bytes());
    }
    // ヘルパ入口では戻りアドレスの1ワードが積まれている。
    int saved_depth = cg_set_stack_depth(1);
    cg_emit_rt_call("memcmp");
    cg_set_stack_depth(saved_depth);
    printf("test eax, eax\n");
    printf("jne .L%d\n", different);
    printf(".L%d:\nmov eax, 1\nret\n", same);
    printf(".L%d:\nxor eax, eax\nret\n", different);
}

void asm_emit_rt_int_array_count(void) {
    int loop4 = cg_new_label();
    int tail2 = cg_new_label();
    int tail1 = cg_new_label();
    int done = cg_new_label();
    int word = layout_word_bytes();
    printf("%s:\n", builtin_rt_name(BUILTIN_INT_ARRAY_COUNT));
    printf("mov rcx, [rdi-%d]\n", word);
    printf("mov rdx, rcx\n");
    printf("shr rdx, 2\n");
    printf("movq xmm2, rsi\n");
    printf("pshufd xmm2, xmm2, 0x44\n");
    printf("pxor xmm3, xmm3\n");
    printf("jz .L%d\n", tail2);
    printf("pxor xmm4, xmm4\n");
    printf(".L%d:\n", loop4);
    printf("movdqu xmm0, [rdi]\n");
    printf("movdqu xmm5, [rdi+%d]\n", 2 * word);
    printf("pcmpeqd xmm0, xmm2\n");
    printf("pcmpeqd xmm5, xmm2\n");
    printf("movdqa xmm1, xmm0\n");
    printf("movdqa xmm6, xmm5\n");
    printf("pshufd xmm1, xmm1, 0xb1\n");
    printf("pshufd xmm6, xmm6, 0xb1\n");
    printf("pand xmm0, xmm1\n");
    printf("pand xmm5, xmm6\n");
    printf("psubq xmm3, xmm0\n");
    printf("psubq xmm4, xmm5\n");
    printf("add rdi, %d\n", 4 * word);
    printf("dec rdx\n");
    printf("jnz .L%d\n", loop4);
    printf("paddq xmm3, xmm4\n");
    printf(".L%d:\n", tail2);
    printf("test cl, 2\n");
    printf("jz .L%d\n", tail1);
    printf("movdqu xmm0, [rdi]\n");
    printf("pcmpeqd xmm0, xmm2\n");
    printf("movdqa xmm1, xmm0\n");
    printf("pshufd xmm1, xmm1, 0xb1\n");
    printf("pand xmm0, xmm1\n");
    printf("psubq xmm3, xmm0\n");
    printf("add rdi, %d\n", 2 * word);
    printf(".L%d:\n", tail1);
    printf("movdqa xmm0, xmm3\n");
    printf("psrldq xmm0, %d\n", word);
    printf("paddq xmm3, xmm0\n");
    printf("movq rax, xmm3\n");
    printf("test cl, 1\n");
    printf("jz .L%d\n", done);
    printf("xor edx, edx\n");
    printf("cmp [rdi], rsi\n");
    printf("sete dl\n");
    printf("add rax, rdx\n");
    printf(".L%d:\nret\n", done);
}

void asm_emit_rt_int_array_sum(void) {
    int loop4 = cg_new_label();
    int tail2 = cg_new_label();
    int tail1 = cg_new_label();
    int done = cg_new_label();
    int word = layout_word_bytes();
    printf("%s:\n", builtin_rt_name(BUILTIN_INT_ARRAY_SUM));
    printf("mov rcx, [rdi-%d]\n", word);
    printf("pxor xmm0, xmm0\n");
    printf("pxor xmm1, xmm1\n");
    printf("mov rdx, rcx\n");
    printf("shr rdx, 2\n");
    printf("jz .L%d\n", tail2);
    // SSE2 の各レーンも通常の int 加算と同じく下位 64 ビットを残す。
    printf(".L%d:\n", loop4);
    printf("movdqu xmm2, [rdi]\n");
    printf("movdqu xmm3, [rdi+%d]\n", 2 * word);
    printf("paddq xmm0, xmm2\n");
    printf("paddq xmm1, xmm3\n");
    printf("add rdi, %d\n", 4 * word);
    printf("dec rdx\n");
    printf("jnz .L%d\n", loop4);
    printf("paddq xmm0, xmm1\n");
    printf(".L%d:\n", tail2);
    printf("test cl, 2\n");
    printf("jz .L%d\n", tail1);
    printf("movdqu xmm2, [rdi]\n");
    printf("paddq xmm0, xmm2\n");
    printf("add rdi, %d\n", 2 * word);
    printf(".L%d:\n", tail1);
    printf("movdqa xmm1, xmm0\n");
    printf("psrldq xmm1, %d\n", word);
    printf("paddq xmm0, xmm1\n");
    printf("movq rax, xmm0\n");
    printf("test cl, 1\n");
    printf("jz .L%d\n", done);
    printf("add rax, [rdi]\n");
    printf(".L%d:\nret\n", done);
}

static void emit_rt_int_array_extremum(bool is_min) {
    int loop = cg_new_label();
    int next = cg_new_label();
    int done = cg_new_label();
    int word = layout_word_bytes();
    printf("%s:\n", builtin_rt_name(is_min ? BUILTIN_INT_ARRAY_MIN : BUILTIN_INT_ARRAY_MAX));
    printf("mov rax, rsi\n");
    printf("mov rcx, [rdi-%d]\n", word);
    printf("lea rcx, [rdi+rcx*%d]\n", word);
    printf("add rdi, %d\n", word);
    printf("cmp rdi, rcx\n");
    printf("je .L%d\n", done);
    printf(".L%d:\n", loop);
    printf("mov rdx, [rdi]\n");
    printf("cmp rax, rdx\n");
    printf("%s .L%d\n", is_min ? "jle" : "jge", next);
    printf("mov rax, rdx\n");
    printf(".L%d:\n", next);
    printf("add rdi, %d\n", word);
    printf("cmp rdi, rcx\n");
    printf("jne .L%d\n", loop);
    printf(".L%d:\nret\n", done);
}

void asm_emit_rt_int_array_max(void) {
    emit_rt_int_array_extremum(false);
}

void asm_emit_rt_int_array_min(void) {
    emit_rt_int_array_extremum(true);
}

// rdi = self ([int])。要素を逆順にした新しい [int] を返す。
void asm_emit_rt_int_array_rev(void) {
    int header = layout_array_header_bytes();
    int word = layout_word_bytes();
    int sse_loop4 = cg_new_label();
    int tail2 = cg_new_label();
    int tail1 = cg_new_label();
    int done = cg_new_label();
    int saved_depth = cg_set_stack_depth(4); // 戻りアドレスと24バイトの作業領域
    printf("%s:\n", builtin_rt_name(BUILTIN_INT_ARRAY_REV));
    printf("sub rsp, 24\n");
    printf("mov [rsp], rdi\n");
    printf("mov rcx, [rdi-%d]\n", word);
    printf("mov [rsp+8], rcx\n");
    printf("lea rdi, [rcx*%d+%d]\n", word, header);
    cg_emit_rt_call("malloc");
    printf("mov rcx, [rsp+8]\n");
    asm_emit_array_alloc_check("rcx");
    emit_array_header_init("rax", "rcx", "rcx");
    printf("add rax, %d\n", header);
    printf("test rcx, rcx\n");
    printf("jz .L%d\n", done);
    printf("mov rsi, [rsp]\n");
    printf("mov rdx, rcx\n");
    printf("lea rsi, [rsi+rdx*%d-%d]\n", word, 4 * word);
    printf("mov rdi, rax\n");
    printf("shr rcx, 2\n");
    printf("jz .L%d\n", tail2);
    printf(".L%d:\n", sse_loop4);
    printf("movdqu xmm0, [rsi+%d]\n", 2 * word);
    printf("movdqu xmm1, [rsi]\n");
    printf("pshufd xmm0, xmm0, 0x4e\n");
    printf("pshufd xmm1, xmm1, 0x4e\n");
    printf("movdqu [rdi], xmm0\n");
    printf("movdqu [rdi+%d], xmm1\n", 2 * word);
    printf("sub rsi, %d\n", 4 * word);
    printf("add rdi, %d\n", 4 * word);
    printf("dec rcx\n");
    printf("jnz .L%d\n", sse_loop4);
    printf(".L%d:\n", tail2);
    printf("test dl, 2\n");
    printf("jz .L%d\n", tail1);
    printf("movdqu xmm0, [rsi+%d]\n", 2 * word);
    printf("pshufd xmm0, xmm0, 0x4e\n");
    printf("movdqu [rdi], xmm0\n");
    printf("sub rsi, %d\n", 2 * word);
    printf("add rdi, %d\n", 2 * word);
    printf(".L%d:\n", tail1);
    printf("test dl, 1\n");
    printf("jz .L%d\n", done);
    printf("mov rcx, [rsi+%d]\n", 3 * word);
    printf("mov [rdi], rcx\n");
    printf(".L%d:\n", done);
    printf("add rsp, 24\n");
    printf("ret\n");
    cg_set_stack_depth(saved_depth);
}

// rdi = src ([int])。各要素を [-INF, INF] へクランプした新しい [inf] を返す。
void asm_emit_rt_widen_int_array(void) {
    int header = layout_array_header_bytes();
    int word = layout_word_bytes();
    int loop = cg_new_label();
    int done = cg_new_label();
    int saved_depth = cg_set_stack_depth(4); // 戻りアドレスと24バイトの作業領域
    printf("%s:\n", builtin_rt_name(BUILTIN_WIDEN_INT_ARRAY));
    printf("sub rsp, 24\n");
    printf("mov [rsp], rdi\n");
    printf("mov rcx, [rdi-%d]\n", word);
    printf("mov [rsp+8], rcx\n");
    printf("lea rdi, [rcx*%d+%d]\n", word, header);
    cg_emit_rt_call("malloc");
    printf("mov rsi, [rsp]\n");
    printf("mov rcx, [rsp+8]\n");
    asm_emit_array_alloc_check("rcx");
    printf("add rsp, 24\n");
    cg_set_stack_depth(saved_depth);
    emit_array_header_init("rax", "rcx", "rcx");
    printf("add rax, %d\n", header);
    printf("test rcx, rcx\n");
    printf("jz .L%d\n", done);
    printf("mov r8, %ld\n", SPELL_INF_VALUE);
    printf("mov r9, %ld\n", -SPELL_INF_VALUE);
    printf("xor edi, edi\n");
    printf(".L%d:\n", loop);
    printf("mov rdx, [rsi+rdi*%d]\n", word);
    printf("cmp rdx, r8\n");
    printf("cmovg rdx, r8\n");
    printf("cmp rdx, r9\n");
    printf("cmovl rdx, r9\n");
    printf("mov [rax+rdi*%d], rdx\n", word);
    printf("inc rdi\n");
    printf("cmp rdi, rcx\n");
    printf("jb .L%d\n", loop);
    printf(".L%d:\nret\n", done);
}

// rdi = self ([int]), rsi = v (int)。含まれていれば 1、無ければ 0。
void asm_emit_rt_int_array_contains(void) {
    int loop4 = cg_new_label();
    int tail2 = cg_new_label();
    int tail1 = cg_new_label();
    int found = cg_new_label();
    int not_found = cg_new_label();
    int word = layout_word_bytes();
    printf("%s:\n", builtin_rt_name(BUILTIN_INT_ARRAY_CONTAINS));
    printf("mov rcx, [rdi-%d]\n", word);
    printf("mov rdx, rcx\n");
    printf("shr rdx, 2\n");
    printf("movq xmm2, rsi\n");
    printf("pshufd xmm2, xmm2, 0x44\n");
    printf("jz .L%d\n", tail2);
    printf(".L%d:\n", loop4);
    printf("movdqu xmm0, [rdi]\n");
    printf("movdqu xmm3, [rdi+%d]\n", 2 * word);
    printf("pcmpeqd xmm0, xmm2\n");
    printf("pcmpeqd xmm3, xmm2\n");
    printf("movdqa xmm1, xmm0\n");
    printf("movdqa xmm4, xmm3\n");
    printf("pshufd xmm1, xmm1, 0xb1\n");
    printf("pshufd xmm4, xmm4, 0xb1\n");
    printf("pand xmm0, xmm1\n");
    printf("pand xmm3, xmm4\n");
    printf("por xmm0, xmm3\n");
    printf("movmskpd eax, xmm0\n");
    printf("test eax, eax\n");
    printf("jnz .L%d\n", found);
    printf("add rdi, %d\n", 4 * word);
    printf("dec rdx\n");
    printf("jnz .L%d\n", loop4);
    printf(".L%d:\n", tail2);
    printf("test cl, 2\n");
    printf("jz .L%d\n", tail1);
    printf("movdqu xmm0, [rdi]\n");
    printf("pcmpeqd xmm0, xmm2\n");
    printf("movdqa xmm1, xmm0\n");
    printf("pshufd xmm1, xmm1, 0xb1\n");
    printf("pand xmm0, xmm1\n");
    printf("movmskpd eax, xmm0\n");
    printf("test eax, eax\n");
    printf("jnz .L%d\n", found);
    printf("add rdi, %d\n", 2 * word);
    printf(".L%d:\n", tail1);
    printf("test cl, 1\n");
    printf("jz .L%d\n", not_found);
    printf("cmp [rdi], rsi\n");
    printf("je .L%d\n", found);
    printf(".L%d:\n", not_found);
    printf("xor eax, eax\n");
    printf("ret\n");
    printf(".L%d:\n", found);
    printf("mov eax, 1\n");
    printf("ret\n");
}

// rdi = self ([int]), rsi = o ([int])。連結した新しい [int] を返す。
void asm_emit_rt_int_array_add(void) {
    int header = layout_array_header_bytes();
    int word = layout_word_bytes();
    int l_copy_o = cg_new_label();
    int l_done = cg_new_label();
    int saved_depth = cg_set_stack_depth(6); // 戻りアドレスと40バイトの作業領域
    printf("%s:\n", builtin_rt_name(BUILTIN_INT_ARRAY_ADD));
    printf("sub rsp, 40\n");
    printf("mov [rsp], rdi\n");
    printf("mov [rsp+8], rsi\n");
    printf("mov rcx, [rdi-%d]\n", word);
    printf("mov rdx, [rsi-%d]\n", word);
    printf("mov [rsp+16], rcx\n");
    printf("mov [rsp+24], rdx\n");
    printf("add rcx, rdx\n");
    printf("mov [rsp+32], rcx\n");
    printf("lea rdi, [rcx*%d+%d]\n", word, header);
    cg_emit_rt_call("malloc");
    printf("mov rcx, [rsp+32]\n");
    asm_emit_array_alloc_check("rcx");
    emit_array_header_init("rax", "rcx", "rcx");
    printf("add rax, %d\n", header);
    printf("mov [rsp+32], rax\n");
    printf("mov rdx, [rsp+16]\n");
    printf("test rdx, rdx\n");
    printf("jz .L%d\n", l_copy_o);
    printf("mov rdi, rax\n");
    printf("mov rsi, [rsp]\n");
    printf("lea rdx, [rdx*%d]\n", word);
    cg_emit_rt_call("memcpy");
    printf(".L%d:\n", l_copy_o);
    printf("mov rdx, [rsp+24]\n");
    printf("test rdx, rdx\n");
    printf("jz .L%d\n", l_done);
    printf("mov rax, [rsp+32]\n");
    printf("mov rcx, [rsp+16]\n");
    printf("lea rdi, [rax+rcx*%d]\n", word);
    printf("mov rsi, [rsp+8]\n");
    printf("lea rdx, [rdx*%d]\n", word);
    cg_emit_rt_call("memcpy");
    printf(".L%d:\n", l_done);
    printf("mov rax, [rsp+32]\n");
    printf("add rsp, 40\n");
    printf("ret\n");
    cg_set_stack_depth(saved_depth);
}

// rdi = self ([int]), rsi = n (int)。
// n <= 0 または self が空なら空配列。1要素は rep stosq、複数要素は倍加 memcpy。
void asm_emit_rt_int_array_mul(void) {
    int header = layout_array_header_bytes();
    int word = layout_word_bytes();
    int l_empty = cg_new_label();
    int l_alloc = cg_new_label();
    int l_big = cg_new_label();
    int l_multi = cg_new_label();
    int l_loop = cg_new_label();
    int l_done = cg_new_label();
    int saved_depth = cg_set_stack_depth(1);
    printf("%s:\n", builtin_rt_name(BUILTIN_INT_ARRAY_MUL));
    cg_emit_push("rbx");
    cg_emit_push("r12");
    cg_emit_push("r13");
    cg_emit_push("r14");
    cg_emit_push("r15");
    printf("mov r12, rdi\n");
    printf("mov r13, [rdi-%d]\n", word);
    printf("mov r14, rsi\n");
    printf("test r14, r14\n");
    printf("jle .L%d\n", l_empty);
    printf("test r13, r13\n");
    printf("jz .L%d\n", l_empty);
    printf("mov r15, r13\n");
    printf("imul r15, r14\n");
    printf("jo .L%d\n", l_big);
    printf("jmp .L%d\n", l_alloc);
    printf(".L%d:\n", l_empty);
    printf("xor r15d, r15d\n");
    printf(".L%d:\n", l_alloc);
    asm_emit_array_limit_check(word, "r15");
    printf("lea rdi, [r15*%d+%d]\n", word, header);
    cg_emit_rt_call("malloc");
    asm_emit_array_alloc_check("r15");
    emit_array_header_init("rax", "r15", "r15");
    printf("lea rbx, [rax+%d]\n", header);
    printf("test r15, r15\n");
    printf("jz .L%d\n", l_done);
    printf("cmp r13, 1\n");
    printf("jne .L%d\n", l_multi);
    printf("mov rax, [r12]\n");
    printf("mov rdi, rbx\n");
    printf("mov rcx, r14\n");
    printf("rep stosq\n");
    printf("jmp .L%d\n", l_done);
    printf(".L%d:\n", l_multi);
    printf("shl r13, 3\n");
    printf("shl r15, 3\n");
    printf("mov rdi, rbx\n");
    printf("mov rsi, r12\n");
    printf("mov rdx, r13\n");
    cg_emit_rt_call("memcpy");
    printf("mov r12, r13\n");
    printf(".L%d:\n", l_loop);
    printf("cmp r12, r15\n");
    printf("jae .L%d\n", l_done);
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
    printf(".L%d:\n", l_done);
    printf("mov rax, rbx\n");
    cg_emit_pop("r15");
    cg_emit_pop("r14");
    cg_emit_pop("r13");
    cg_emit_pop("r12");
    cg_emit_pop("rbx");
    printf("ret\n");
    printf(".L%d:\n", l_big);
    asm_emit_array_size_fail("r13", "r14");
    cg_set_stack_depth(saved_depth);
}

// rdi = self ([int]), rsi = o ([int])。辞書順で self < o なら 1、そうでなければ 0。
void asm_emit_rt_int_array_lt(void) {
    int word = layout_word_bytes();
    int l_sse4 = cg_new_label();
    int l_diff4 = cg_new_label();
    int l_diff2 = cg_new_label();
    int l_tail2 = cg_new_label();
    int l_tail1 = cg_new_label();
    int l_cmp_len = cg_new_label();
    int l_lt = cg_new_label();
    int l_gt = cg_new_label();
    printf("%s:\n", builtin_rt_name(BUILTIN_INT_ARRAY_LT));
    printf("mov r8, [rdi-%d]\n", word);
    printf("mov r9, [rsi-%d]\n", word);
    printf("mov rcx, r8\n");
    printf("cmp rcx, r9\n");
    printf("cmova rcx, r9\n");
    printf("mov rdx, rcx\n");
    printf("shr rdx, 2\n");
    printf("jz .L%d\n", l_tail2);
    printf(".L%d:\n", l_sse4);
    printf("movdqu xmm0, [rdi]\n");
    printf("movdqu xmm1, [rsi]\n");
    printf("movdqu xmm2, [rdi+%d]\n", 2 * word);
    printf("movdqu xmm3, [rsi+%d]\n", 2 * word);
    printf("pcmpeqd xmm0, xmm1\n");
    printf("pcmpeqd xmm2, xmm3\n");
    printf("pand xmm0, xmm2\n");
    printf("movmskps eax, xmm0\n");
    printf("cmp eax, 15\n");
    printf("jne .L%d\n", l_diff4);
    printf("add rdi, %d\n", 4 * word);
    printf("add rsi, %d\n", 4 * word);
    printf("dec rdx\n");
    printf("jnz .L%d\n", l_sse4);
    printf(".L%d:\n", l_tail2);
    printf("test cl, 2\n");
    printf("jz .L%d\n", l_tail1);
    printf("movdqu xmm0, [rdi]\n");
    printf("movdqu xmm1, [rsi]\n");
    printf("pcmpeqd xmm0, xmm1\n");
    printf("movmskps eax, xmm0\n");
    printf("cmp eax, 15\n");
    printf("jne .L%d\n", l_diff2);
    printf("add rdi, %d\n", 2 * word);
    printf("add rsi, %d\n", 2 * word);
    printf(".L%d:\n", l_tail1);
    printf("test cl, 1\n");
    printf("jz .L%d\n", l_cmp_len);
    printf("mov rax, [rdi]\n");
    printf("cmp rax, [rsi]\n");
    printf("jl .L%d\n", l_lt);
    printf("jg .L%d\n", l_gt);
    printf(".L%d:\n", l_cmp_len);
    printf("cmp r8, r9\n");
    printf("setl al\n");
    printf("movzx eax, al\n");
    printf("ret\n");
    printf(".L%d:\n", l_diff4);
    printf("mov rax, [rdi]\n");
    printf("cmp rax, [rsi]\n");
    printf("jl .L%d\n", l_lt);
    printf("jg .L%d\n", l_gt);
    printf("mov rax, [rdi+%d]\n", word);
    printf("cmp rax, [rsi+%d]\n", word);
    printf("jl .L%d\n", l_lt);
    printf("jg .L%d\n", l_gt);
    printf("add rdi, %d\n", 2 * word);
    printf("add rsi, %d\n", 2 * word);
    printf(".L%d:\n", l_diff2);
    printf("mov rax, [rdi]\n");
    printf("cmp rax, [rsi]\n");
    printf("jl .L%d\n", l_lt);
    printf("jg .L%d\n", l_gt);
    printf("mov rax, [rdi+%d]\n", word);
    printf("cmp rax, [rsi+%d]\n", word);
    printf("jl .L%d\n", l_lt);
    printf(".L%d:\n", l_gt);
    printf("xor eax, eax\n");
    printf("ret\n");
    printf(".L%d:\n", l_lt);
    printf("mov eax, 1\n");
    printf("ret\n");
}

// rdi = self ([int])。5381 から h = h *% 1000000007 +% self[i] を計算して返す。
// 4要素ずつ展開し、h * K^4 と ((a0*K+a1)*K^2 + (a2*K+a3)) を並列実行して imul 依存鎖を縮める。
// Dict の衝突攻撃対策に混ぜる値（llvm/runtime.c の spell_hash_seed と同じ）
void asm_emit_rt_hash_seed(void) {
    printf("%s:\n", builtin_rt_name(BUILTIN_HASH_SEED));
    printf("sub rsp, 8\n");
    printf("mov edi, 25\n"); // AT_RANDOM
    printf("call getauxval\n");
    printf("add rsp, 8\n");
    printf("mov rax, [rax+8]\n");
    printf("ret\n");
}

void asm_emit_rt_int_array_hash(void) {
    int word = layout_word_bytes();
    int loop4 = cg_new_label();
    int tail2 = cg_new_label();
    int tail1 = cg_new_label();
    int done = cg_new_label();
    printf("%s:\n", builtin_rt_name(BUILTIN_INT_ARRAY_HASH));
    printf("mov eax, 5381\n");
    printf("mov rcx, [rdi-%d]\n", word);
    printf("mov rdx, rcx\n");
    printf("mov rsi, 1000000014000000049\n");
    printf("shr rdx, 2\n");
    printf("jz .L%d\n", tail2);
    printf("mov r8, 2173964608407773537\n");
    printf(".L%d:\n", loop4);
    printf("imul r9, [rdi], 1000000007\n");
    printf("imul r10, [rdi+%d], 1000000007\n", 2 * word);
    printf("add r9, [rdi+%d]\n", word);
    printf("add r10, [rdi+%d]\n", 3 * word);
    printf("imul r9, rsi\n");
    printf("imul rax, r8\n");
    printf("add r9, r10\n");
    printf("add rax, r9\n");
    printf("add rdi, %d\n", 4 * word);
    printf("dec rdx\n");
    printf("jnz .L%d\n", loop4);
    printf(".L%d:\n", tail2);
    printf("test cl, 2\n");
    printf("jz .L%d\n", tail1);
    printf("imul r9, [rdi], 1000000007\n");
    printf("imul rax, rsi\n");
    printf("add r9, [rdi+%d]\n", word);
    printf("add rax, r9\n");
    printf("add rdi, %d\n", 2 * word);
    printf(".L%d:\n", tail1);
    printf("test cl, 1\n");
    printf("jz .L%d\n", done);
    printf("imul rax, rax, 1000000007\n");
    printf("add rax, [rdi]\n");
    printf(".L%d:\n", done);
    printf("ret\n");
}

// ---- キャッシュ付き区間和の構造記述子・ランタイム本体 ----

typedef struct RsDesc {
    int label;
    unsigned char* bytes;
    int len;
    struct RsDesc* next;
} RsDesc;

static RsDesc* rs_descs;
static int rs_desc_count;
static unsigned char* rs_buf;
static int rs_buf_len;
static int rs_buf_cap;

void asm_rt_rs_reset(void) {
    rs_descs = NULL;
    rs_desc_count = 0;
}

static void rs_put(int b) {
    if (rs_buf_len == rs_buf_cap) {
        rs_buf_cap = rs_buf_cap ? rs_buf_cap * 2 : 64;
        rs_buf = realloc(rs_buf, (size_t)rs_buf_cap);
    }
    rs_buf[rs_buf_len++] = (unsigned char)b;
}

static bool rs_contains_rec(Type* t, Class** seen, int nseen) {
    if (!t) return false;
    switch (t->kind) {
        case TY_ARRAY:
            if (!t->elem) return false;
            if (t->elem->kind == TY_INT || t->elem->kind == TY_UNKNOWN
                    || t->elem->kind == TY_VAR) return true;
            return rs_contains_rec(t->elem, seen, nseen);
        case TY_TUPLE:
            for (int i = 0; i < t->count; i++) {
                if (rs_contains_rec(t->elems[i], seen, nseen)) return true;
            }
            return false;
        case TY_CLASS: {
            if (!t->klass) return false;
            for (int i = 0; i < nseen; i++) {
                if (seen[i] == t->klass) return false;
            }
            if (nseen >= 16) return false;
            seen[nseen] = t->klass;
            for (Field* f = layout_class(t)->fields; f; f = f->next) {
                if (rs_contains_rec(f->type, seen, nseen + 1)) return true;
            }
            return false;
        }
        case TY_ADDR:
            return rs_contains_rec(t->elem, seen, nseen);
        default:
            return false;
    }
}

static void rs_build_rec(Type* t, Class** seen, int nseen) {
    if (!t || !rs_contains_rec(t, seen, nseen)) {
        rs_put('.');
        return;
    }
    switch (t->kind) {
        case TY_ARRAY:
            if (t->elem->kind == TY_INT || t->elem->kind == TY_UNKNOWN
                    || t->elem->kind == TY_VAR) {
                rs_put('I');
            } else {
                rs_put('A');
                rs_build_rec(t->elem, seen, nseen);
            }
            return;
        case TY_TUPLE: {
            int at = rs_buf_len;
            rs_put('T');
            rs_put(0);
            int n = 0;
            for (int i = 0; i < t->count; i++) {
                if (!rs_contains_rec(t->elems[i], seen, nseen)) continue;
                rs_put(i);
                rs_build_rec(t->elems[i], seen, nseen);
                n++;
            }
            rs_buf[at + 1] = (unsigned char)n;
            return;
        }
        case TY_CLASS: {
            seen[nseen] = t->klass;
            int at = rs_buf_len;
            rs_put('T');
            rs_put(0);
            int n = 0;
            for (Field* f = layout_class(t)->fields; f; f = f->next) {
                if (!rs_contains_rec(f->type, seen, nseen + 1)) continue;
                rs_put(f->offset / layout_word_bytes());
                rs_build_rec(f->type, seen, nseen + 1);
                n++;
            }
            rs_buf[at + 1] = (unsigned char)n;
            return;
        }
        case TY_ADDR:
            rs_put('D');
            rs_build_rec(t->elem, seen, nseen);
            return;
        default:
            rs_put('.');
            return;
    }
}

int asm_rt_rs_desc_label(Type* t) {
    rs_buf_len = 0;
    Class* seen[16];
    rs_build_rec(t, seen, 0);
    RsDesc* d = calloc(1, sizeof(RsDesc));
    d->label = ++rs_desc_count;
    d->len = rs_buf_len;
    d->bytes = malloc((size_t)d->len);
    memcpy(d->bytes, rs_buf, (size_t)d->len);
    d->next = rs_descs;
    rs_descs = d;
    return d->label;
}

static void emit_rs_descs(void) {
    if (!rs_descs) return;
    printf(".data\n");
    for (RsDesc* d = rs_descs; d; d = d->next) {
        printf("__spell_rs_desc_%d:\n", d->label);
        asm_emit_byte_list((const char*)d->bytes, d->len);
    }
}

// キャッシュ付き区間和の実体: rdi = 配列（要素0の
// 位置）、rsi = 下限、rdx = 上限、rcx = 終端を含むか。
// 範囲の正規化はスライスと同じ規約: 負数は末尾から数え、
// [0, 長さ] へ丸め、上限が下限以下なら空で 0（キャッシュは
// 作らない）。終端を含む形は上限を添え字として [-1, 長さ-1] へ
// 丸めてから +1 する。キャッシュ未構築（ヘッダ先頭ワードが 0）
// なら累積和を構築して格納し、以降は差分で O(1)。番兵 1
// （要素アドレスが逃げた配列）ではキャッシュせず直接足す
static void emit_rt_rangesum(void) {
    printf("__rt_spell_rangesum:\n");
    printf("push rbx\n");
    printf("push r12\n");
    printf("push r13\n");
    printf("push r14\n");
    printf("push r15\n");
    printf("mov rbx, rdi\n");
    printf("mov r12, rsi\n");
    printf("mov r13, rdx\n");
    printf("mov r14, [rbx-%d]\n", layout_word_bytes());
    // 下限の正規化（分岐を減らすため cmov でクランプ）
    printf("xor eax, eax\n");
    printf("test r12, r12\n");
    printf("jns .Lrs_lo_hi\n");
    printf("add r12, r14\n");
    printf("test r12, r12\n");
    printf("cmovs r12, rax\n");
    printf(".Lrs_lo_hi:\n");
    printf("cmp r12, r14\n");
    printf("cmovg r12, r14\n");
    // 上限の正規化
    printf("test rcx, rcx\n");
    printf("je .Lrs_hi_excl\n");
    printf("test r13, r13\n");
    printf("jns .Lrs_hi_i_hi\n");
    printf("add r13, r14\n");
    printf("lea rdx, [rax-1]\n");
    printf("cmp r13, rdx\n");
    printf("cmovl r13, rdx\n");
    printf(".Lrs_hi_i_hi:\n");
    printf("lea rdx, [r14-1]\n");
    printf("cmp r13, rdx\n");
    printf("cmovg r13, rdx\n");
    printf("inc r13\n");
    printf("jmp .Lrs_range\n");
    printf(".Lrs_hi_excl:\n");
    printf("test r13, r13\n");
    printf("jns .Lrs_hi_hi\n");
    printf("add r13, r14\n");
    printf("test r13, r13\n");
    printf("cmovs r13, rax\n");
    printf(".Lrs_hi_hi:\n");
    printf("cmp r13, r14\n");
    printf("cmovg r13, r14\n");
    printf(".Lrs_range:\n");
    printf("cmp r13, r12\n");
    printf("jle .Lrs_empty\n");
    printf("mov r15, [rbx-%d]\n", layout_array_header_bytes());
    printf("cmp r15, 1\n");
    printf("je .Lrs_direct\n");
    printf("test r15, r15\n");
    printf("jne .Lrs_have\n");
    // 累積和の構築（0 <= r12 < r13 <= r14 なので r14 >= 1）
    printf("lea rdi, [r14*%d+%d]\n", layout_word_bytes(), layout_word_bytes());
    printf("call malloc\n");
    asm_emit_array_alloc_check("r14");
    printf("mov r15, rax\n");
    printf("mov qword ptr [r15], 0\n");
    printf("xor eax, eax\n");
    printf("xor ecx, ecx\n");
    printf(".Lrs_build:\n");
    printf("add rax, [rbx+rcx*%d]\n", layout_word_bytes());
    printf("mov [r15+rcx*%d+%d], rax\n", layout_word_bytes(), layout_word_bytes());
    printf("inc rcx\n");
    printf("cmp rcx, r14\n");
    printf("jb .Lrs_build\n");
    printf("mov [rbx-%d], r15\n", layout_array_header_bytes());
    printf(".Lrs_have:\n");
    printf("mov rax, [r15+r13*%d]\n", layout_word_bytes());
    printf("sub rax, [r15+r12*%d]\n", layout_word_bytes());
    printf("jmp .Lrs_ret\n");
    printf(".Lrs_direct:\n");
    printf("xor eax, eax\n");
    printf("mov rcx, r12\n");
    printf(".Lrs_dloop:\n");
    printf("add rax, [rbx+rcx*%d]\n", layout_word_bytes());
    printf("inc rcx\n");
    printf("cmp rcx, r13\n");
    printf("jb .Lrs_dloop\n");
    printf("jmp .Lrs_ret\n");
    printf(".Lrs_empty:\n");
    printf("xor rax, rax\n");
    printf(".Lrs_ret:\n");
    printf("pop r15\n");
    printf("pop r14\n");
    printf("pop r13\n");
    printf("pop r12\n");
    printf("pop rbx\n");
    printf("ret\n");
}

// 区間和キャッシュの番兵化: rdi = 対象の値、
// rsi = 構造記述子（rs_build_rec が作るバイト列）。記述子を
// 辿って、含まれる [int] 全てのヘッダへ番兵 1 を打つ（既存の
// キャッシュは解放）。戻り値は記述子の終端の次（呼び出し側は
// 捨てる）。rdi = 0 は記述子の読み飛ばしだけを行う
static void emit_rt_rangesum_disable(void) {
    printf("__rt_spell_rs_disable:\n");
    printf("push rbx\n");
    printf("push r12\n");
    printf("push r13\n");
    printf("push r14\n");
    printf("sub rsp, 8\n");
    printf("mov rbx, rdi\n");
    printf("mov r12, rsi\n");
    printf("movzx eax, byte ptr [r12]\n");
    printf("cmp al, %d\n", 'I');
    printf("je .Lrsd_i\n");
    printf("cmp al, %d\n", 'A');
    printf("je .Lrsd_a\n");
    printf("cmp al, %d\n", 'T');
    printf("je .Lrsd_t\n");
    printf("cmp al, %d\n", 'D');
    printf("je .Lrsd_d\n");
    printf("lea rax, [r12+1]\n");
    printf("jmp .Lrsd_ret\n");
    printf(".Lrsd_i:\n");
    printf("lea rax, [r12+1]\n");
    printf("test rbx, rbx\n");
    printf("je .Lrsd_ret\n");
    printf("cmp qword ptr [rbx-%d], 1\n", layout_array_header_bytes());
    printf("jbe .Lrsd_ret\n");
    printf("mov rdi, [rbx-%d]\n", layout_array_header_bytes());
    printf("mov qword ptr [rbx-%d], 1\n", layout_array_header_bytes());
    printf("mov r13, rax\n");
    printf("call free\n");
    printf("mov rax, r13\n");
    printf("jmp .Lrsd_ret\n");
    printf(".Lrsd_a:\n");
    printf("test rbx, rbx\n");
    printf("jne .Lrsd_a_live\n");
    printf("xor edi, edi\n");
    printf("lea rsi, [r12+1]\n");
    printf("call __rt_spell_rs_disable\n");
    printf("jmp .Lrsd_ret\n");
    printf(".Lrsd_a_live:\n");
    printf("mov r13, [rbx-%d]\n", layout_word_bytes());
    printf("xor r14, r14\n");
    printf(".Lrsd_a_loop:\n");
    printf("cmp r14, r13\n");
    printf("jae .Lrsd_a_done\n");
    printf("mov rdi, [rbx+r14*%d]\n", layout_word_bytes());
    printf("lea rsi, [r12+1]\n");
    printf("call __rt_spell_rs_disable\n");
    printf("inc r14\n");
    printf("jmp .Lrsd_a_loop\n");
    printf(".Lrsd_a_done:\n");
    printf("xor edi, edi\n");
    printf("lea rsi, [r12+1]\n");
    printf("call __rt_spell_rs_disable\n");
    printf("jmp .Lrsd_ret\n");
    printf(".Lrsd_t:\n");
    printf("movzx r13, byte ptr [r12+1]\n");
    printf("lea r12, [r12+2]\n");
    printf("xor r14, r14\n");
    printf(".Lrsd_t_loop:\n");
    printf("cmp r14, r13\n");
    printf("jae .Lrsd_t_done\n");
    printf("movzx eax, byte ptr [r12]\n");
    printf("inc r12\n");
    printf("test rbx, rbx\n");
    printf("jne .Lrsd_t_live\n");
    printf("xor edi, edi\n");
    printf("jmp .Lrsd_t_call\n");
    printf(".Lrsd_t_live:\n");
    printf("mov rdi, [rbx+rax*%d]\n", layout_word_bytes());
    printf(".Lrsd_t_call:\n");
    printf("mov rsi, r12\n");
    printf("call __rt_spell_rs_disable\n");
    printf("mov r12, rax\n");
    printf("inc r14\n");
    printf("jmp .Lrsd_t_loop\n");
    printf(".Lrsd_t_done:\n");
    printf("mov rax, r12\n");
    printf("jmp .Lrsd_ret\n");
    printf(".Lrsd_d:\n");
    printf("test rbx, rbx\n");
    printf("jne .Lrsd_d_live\n");
    printf("xor edi, edi\n");
    printf("jmp .Lrsd_d_call\n");
    printf(".Lrsd_d_live:\n");
    printf("mov rdi, [rbx]\n");
    printf(".Lrsd_d_call:\n");
    printf("lea rsi, [r12+1]\n");
    printf("call __rt_spell_rs_disable\n");
    printf(".Lrsd_ret:\n");
    printf("add rsp, 8\n");
    printf("pop r14\n");
    printf("pop r13\n");
    printf("pop r12\n");
    printf("pop rbx\n");
    printf("ret\n");
}

void asm_emit_rt_array_shrink(void) {
    int word = layout_word_bytes();
    int header = layout_array_header_bytes();
    int done = cg_new_label();
    int nocache = cg_new_label();
    printf("%s:\n", builtin_rt_name(BUILTIN_ARRAY_SHRINK));
    printf("mov rax, [rdi-%d]\n", word);
    printf("test rax, rax\n");
    printf("jz .L%d\n", done);
    printf("dec rax\n");
    printf("mov [rdi-%d], rax\n", word);
    if (layout_rangesum_cache_active()) {
        printf("cmp qword ptr [rdi-%d], 1\n", header);
        printf("jbe .L%d\n", nocache);
        printf("push rdi\n");
        printf("mov rdi, [rdi-%d]\n", header);
        printf("call free\n");
        printf("pop rdi\n");
        printf("mov qword ptr [rdi-%d], 0\n", header);
        printf(".L%d:\n", nocache);
    }
    printf(".L%d:\n", done);
    printf("ret\n");
}

void asm_emit_rangesum_runtime_helpers(bool used_rangesum,
        bool used_rangesum_disable) {
    if (used_rangesum) {
        emit_rt_rangesum();
        if (used_rangesum_disable) {
            emit_rt_rangesum_disable();
        }
    }
    emit_rs_descs();
}

// `[T] += [T]` の追記: rdi = 左辺の配列（要素0の位置）、rsi = 右辺、
// rdx = 要素の幅、rcx = 成長時に古いブロックを解放するか。戻り値は
// 追記後の配列。容量が足りなければ倍に広げた新しいブロックへ移すので、
// 呼び出し側は格納先へ書き戻す。右辺が左辺と同じ配列なら、長さは
// 追記前の値で、写し元は移動後のブロックになる
void asm_emit_rt_array_extend(void) {
    bool cache = layout_rangesum_cache_active();
    int header = layout_array_header_bytes();
    int word = layout_word_bytes();
    int grow = cg_new_label();
    int copy = cg_new_label();
    int cap_ready = cg_new_label();
    int cap_min = cg_new_label();
    int keep = cg_new_label();
    int moved = cg_new_label();
    int done = cg_new_label();
    printf("__rt_spell_array_extend:\n");
    printf("mov rax, rdi\n");
    printf("cmp qword ptr [rsi-%d], 0\n", word);
    printf("je .L%d\n", done);
    // 5本の退避で rsp は 16 バイト境界になる
    printf("push rbx\n");
    printf("push r12\n");
    printf("push r13\n");
    printf("push r14\n");
    printf("push r15\n");
    int saved_depth = cg_set_stack_depth(6);
    printf("mov rbx, rdi\n");           // 左辺
    printf("mov r12, rsi\n");           // 写し元
    printf("mov r13, rdx\n");           // 要素の幅
    printf("mov r14, [rdi-%d]\n", word); // 追記前の長さ
    printf("mov r15, rcx\n");           // 古いブロックを解放するか
    printf("mov rax, [rsi-%d]\n", word);
    printf("sub rsp, 16\n");
    cg_set_stack_depth(8);
    printf("mov [rsp], rax\n");         // 追記する要素数
    printf("add rax, r14\n");
    printf("cmp rax, [rbx-%d]\n", 2 * word);
    printf("ja .L%d\n", grow);
    if (cache) {
        printf("cmp qword ptr [rbx-%d], 1\n", header);
        printf("jbe .L%d\n", copy);
        printf("mov rdi, [rbx-%d]\n", header);
        printf("mov qword ptr [rbx-%d], 0\n", header);
        cg_emit_rt_call("free");
    }
    printf("jmp .L%d\n", copy);

    // 新しい容量は max(2 * cap, 必要な長さ, 8)
    printf(".L%d:\n", grow);
    printf("mov rcx, [rbx-%d]\n", 2 * word);
    printf("add rcx, rcx\n");
    printf("cmp rcx, rax\n");
    printf("cmovb rcx, rax\n");
    printf("cmp rcx, 8\n");
    printf("jae .L%d\n", cap_min);
    printf("mov rcx, 8\n");
    printf(".L%d:\n", cap_min);
    printf("mov [rsp+8], rcx\n");
    printf("mov rdi, rcx\n");
    printf("imul rdi, r13\n");
    printf("add rdi, %d\n", header);
    cg_emit_rt_call("malloc");
    printf("mov rcx, [rsp+8]\n");
    asm_emit_array_alloc_check("rcx");
    emit_array_header_init("rax", "rcx", "r14");
    printf("add rax, %d\n", header);
    if (cache) {
        // 区間和のキャッシュ禁止は新しいブロックへ引き継ぐ
        printf("cmp qword ptr [rbx-%d], 1\n", header);
        printf("jne .L%d\n", cap_ready);
        printf("mov qword ptr [rax-%d], 1\n", header);
        printf(".L%d:\n", cap_ready);
    }
    printf("mov [rsp+8], rax\n");
    printf("mov rdi, rax\n");
    printf("mov rsi, rbx\n");
    printf("mov rdx, r14\n");
    printf("imul rdx, r13\n");
    cg_emit_rt_call("memcpy");
    printf("cmp r12, rbx\n");
    printf("cmove r12, [rsp+8]\n");
    if (cache) {
        printf("cmp qword ptr [rbx-%d], 1\n", header);
        printf("jbe .L%d\n", keep);
        printf("mov rdi, [rbx-%d]\n", header);
        printf("mov qword ptr [rbx-%d], 0\n", header);
        cg_emit_rt_call("free");
        printf(".L%d:\n", keep);
    }
    printf("test r15, r15\n");
    printf("jz .L%d\n", moved);
    printf("lea rdi, [rbx-%d]\n", header);
    cg_emit_rt_call("free");
    printf(".L%d:\n", moved);
    printf("mov rbx, [rsp+8]\n");

    printf(".L%d:\n", copy);
    printf("mov rdi, r14\n");
    printf("imul rdi, r13\n");
    printf("add rdi, rbx\n");
    printf("mov rsi, r12\n");
    printf("mov rdx, [rsp]\n");
    printf("imul rdx, r13\n");
    cg_emit_rt_call("memcpy");
    printf("add r14, [rsp]\n");
    printf("mov [rbx-%d], r14\n", word);
    printf("mov rax, rbx\n");
    printf("add rsp, 16\n");
    printf("pop r15\n");
    printf("pop r14\n");
    printf("pop r13\n");
    printf("pop r12\n");
    printf("pop rbx\n");
    printf(".L%d:\n", done);
    printf("ret\n");
    cg_set_stack_depth(saved_depth);
}
