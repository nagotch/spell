#include "codegen_internal.h"

// ---- I/O・CLI ランタイムヘルパ（step 59 / step 235 分離） ----
//
// 組み込みプリミティブの実体。到達可能なコードが使うプリミティブに
// 対応するものだけを出す（step 63）。配列のレイアウトは
// コンパイラが作るものと同一（要素の16バイト手前に容量、8バイト手前に
// 長さ。生成時は cap = len）で、[int] の
// [char] 配列と int だけを相手にする。libc のデータシンボルには
// 触らない（stderr へは fd 2 への write で出す）。一時バッファは
// 解放しない（生成コードは全体にそういう方針）
// ponytail: 一時バッファはリークする。ドライバ用途では問題にならない

// [char]（1バイト/要素の文字コード列、step 104）を NUL 終端の
// バイト列へ変換する。要素は既にバイトなので、そのまま写す。
// 入力 rdi = [char] 配列、出力 rax = バイト列、rdx = 長さ
static void emit_rt_chars_to_bytes(void) {
    printf("__rt_spell_chars_to_bytes:\n");
    printf("push rbp\n");
    printf("mov rbp, rsp\n");
    printf("push rbx\n");
    printf("push r12\n");
    printf("mov rbx, rdi\n");
    printf("mov r12, [rdi-%d]\n", layout_word_bytes());
    printf("lea rdi, [r12+1]\n");
    printf("call malloc\n");
    printf("xor rcx, rcx\n");
    printf(".Lrt_c2b_loop:\n");
    printf("cmp rcx, r12\n");
    printf("jae .Lrt_c2b_done\n");
    printf("mov dl, byte ptr [rbx+rcx]\n");
    printf("mov byte ptr [rax+rcx], dl\n");
    printf("inc rcx\n");
    printf("jmp .Lrt_c2b_loop\n");
    printf(".Lrt_c2b_done:\n");
    printf("mov byte ptr [rax+r12], 0\n");
    printf("mov rdx, r12\n");
    printf("pop r12\n");
    printf("pop rbx\n");
    printf("pop rbp\n");
    printf("ret\n");
}

static void emit_rt_argc(void) {
    printf("__rt_spell_argc:\n");
    printf("mov rax, [rip + __spell_argc]\n");
    printf("ret\n");
}

// argv[i] を [char] 配列として返す。範囲外は空配列
static void emit_rt_argv_chars(void) {
    printf("__rt_spell_argv_chars:\n");
    printf("push rbp\n");
    printf("mov rbp, rsp\n");
    printf("push rbx\n");
    printf("push r12\n");
    printf("push r13\n");
    printf("push r14\n");
    printf("mov rax, [rip + __spell_argv]\n");
    printf("test rax, rax\n");
    printf("je .Lrt_argv_empty\n");
    printf("cmp rdi, 0\n");
    printf("jl .Lrt_argv_empty\n");
    printf("cmp rdi, [rip + __spell_argc]\n");
    printf("jae .Lrt_argv_empty\n");
    printf("mov rbx, [rax+rdi*%d]\n", layout_word_bytes());
    printf("xor r12, r12\n");
    printf(".Lrt_argv_len:\n");
    printf("cmp byte ptr [rbx+r12], 0\n");
    printf("je .Lrt_argv_alloc\n");
    printf("inc r12\n");
    printf("jmp .Lrt_argv_len\n");
    printf(".Lrt_argv_alloc:\n");
    printf("mov rdi, r12\n");
    printf("add rdi, %d\n", layout_array_header_bytes());
    printf("call malloc\n");
    printf("mov r13, rax\n");
    emit_array_header_init("r13", "r12", "r12");
    printf("xor r14, r14\n");
    printf(".Lrt_argv_fill:\n");
    printf("cmp r14, r12\n");
    printf("jae .Lrt_argv_ret\n");
    printf("movzx rcx, byte ptr [rbx+r14]\n");
    printf("mov byte ptr [r13+r14+%d], cl\n", layout_array_header_bytes());
    printf("inc r14\n");
    printf("jmp .Lrt_argv_fill\n");
    printf(".Lrt_argv_ret:\n");
    printf("lea rax, [r13+%d]\n", layout_array_header_bytes());
    printf("jmp .Lrt_argv_epilogue\n");
    printf(".Lrt_argv_empty:\n");
    printf("mov rdi, %d\n", layout_array_header_bytes());
    printf("call malloc\n");
    emit_array_header_init_zero("rax");
    printf("add rax, %d\n", layout_array_header_bytes());
    printf(".Lrt_argv_epilogue:\n");
    printf("pop r14\n");
    printf("pop r13\n");
    printf("pop r12\n");
    printf("pop rbx\n");
    printf("pop rbp\n");
    printf("ret\n");
}

// ファイル全体を [char] 配列として読む。成否は __spell_io_status へ
// （1 = 読めた、0 = 開けない・読み取りエラー）。失敗時は空配列を返す
static void emit_rt_read_file_chars(void) {
    printf("__rt_spell_read_file_chars:\n");
    printf("push rbp\n");
    printf("mov rbp, rsp\n");
    printf("push rbx\n");
    printf("push r12\n");
    printf("push r13\n");
    printf("sub rsp, 24\n");
    printf("call __rt_spell_chars_to_bytes\n");
    printf("mov [rsp], rax\n");
    printf("mov word ptr [rsp+8], 0x6272\n");
    printf("mov byte ptr [rsp+10], 0\n");
    printf("mov rdi, [rsp]\n");
    printf("lea rsi, [rsp+8]\n");
    printf("call fopen\n");
    printf("test rax, rax\n");
    printf("je .Lrt_read_fail\n");
    printf("mov [rsp], rax\n");
    printf("xor rbx, rbx\n");
    printf("xor r12, r12\n");
    printf("xor r13, r13\n");
    printf(".Lrt_read_loop:\n");
    printf("mov rdi, [rsp]\n");
    printf("call fgetc\n");
    printf("cmp eax, -1\n");
    printf("je .Lrt_read_eof\n");
    printf("mov [rsp+8], eax\n");
    printf("cmp r12, r13\n");
    printf("jb .Lrt_read_store\n");
    printf("cmp r13, 0\n");
    printf("jne .Lrt_read_double\n");
    printf("mov r13, 256\n");
    printf("jmp .Lrt_read_grow\n");
    printf(".Lrt_read_double:\n");
    printf("add r13, r13\n");
    printf(".Lrt_read_grow:\n");
    printf("mov rdi, rbx\n");
    printf("mov rsi, r13\n");
    printf("call realloc\n");
    printf("test rax, rax\n");
    printf("je .Lrt_read_oom\n");
    printf("mov rbx, rax\n");
    printf(".Lrt_read_store:\n");
    printf("mov eax, [rsp+8]\n");
    printf("mov [rbx+r12], al\n");
    printf("inc r12\n");
    printf("jmp .Lrt_read_loop\n");
    printf(".Lrt_read_eof:\n");
    printf("mov rdi, [rsp]\n");
    printf("call ferror\n");
    printf("mov [rsp+16], rax\n");
    printf("mov rdi, [rsp]\n");
    printf("call fclose\n");
    printf("mov rax, [rsp+16]\n");
    printf("test rax, rax\n");
    printf("jne .Lrt_read_fail\n");
    printf("mov qword ptr [rip + __spell_io_status], 1\n");
    printf("mov rdi, r12\n");
    printf("add rdi, %d\n", layout_array_header_bytes());
    printf("call malloc\n");
    emit_array_header_init("rax", "r12", "r12");
    printf("xor rcx, rcx\n");
    printf(".Lrt_read_fill:\n");
    printf("cmp rcx, r12\n");
    printf("jae .Lrt_read_ret\n");
    printf("movzx rdx, byte ptr [rbx+rcx]\n");
    printf("mov byte ptr [rax+rcx+%d], dl\n", layout_array_header_bytes());
    printf("inc rcx\n");
    printf("jmp .Lrt_read_fill\n");
    printf(".Lrt_read_ret:\n");
    printf("add rax, %d\n", layout_array_header_bytes());
    printf("jmp .Lrt_read_epilogue\n");
    printf(".Lrt_read_oom:\n");
    printf("mov rdi, [rsp]\n");
    printf("call fclose\n");
    printf(".Lrt_read_fail:\n");
    printf("mov qword ptr [rip + __spell_io_status], 0\n");
    printf("mov rdi, %d\n", layout_array_header_bytes());
    printf("call malloc\n");
    emit_array_header_init_zero("rax");
    printf("add rax, %d\n", layout_array_header_bytes());
    printf(".Lrt_read_epilogue:\n");
    printf("add rsp, 24\n");
    printf("pop r13\n");
    printf("pop r12\n");
    printf("pop rbx\n");
    printf("pop rbp\n");
    printf("ret\n");
}

// 標準入力（fd 0）の全内容を [char] 配列として読む（step 107 の
// 一括読み用）。read が 0（EOF）か負（エラー）を返したら、そこまで
// 読めた内容を返す。stderr への書き出し（fd 2 への write）と同じく、
// stdio の FILE* には触らない
static void emit_rt_read_stdin_chars(void) {
    printf("__rt_spell_read_stdin_chars:\n");
    printf("push rbp\n");
    printf("mov rbp, rsp\n");
    printf("push rbx\n");
    printf("push r12\n");
    printf("push r13\n");
    printf("sub rsp, 8\n");
    printf("xor rbx, rbx\n");
    printf("xor r12, r12\n");
    printf("xor r13, r13\n");
    printf(".Lrt_stdin_loop:\n");
    printf("cmp r12, r13\n");
    printf("jb .Lrt_stdin_read\n");
    printf("cmp r13, 0\n");
    printf("jne .Lrt_stdin_double\n");
    printf("mov r13, 65536\n");
    printf("jmp .Lrt_stdin_grow\n");
    printf(".Lrt_stdin_double:\n");
    printf("add r13, r13\n");
    printf(".Lrt_stdin_grow:\n");
    printf("mov rdi, rbx\n");
    printf("mov rsi, r13\n");
    printf("call realloc\n");
    printf("test rax, rax\n");
    printf("je .Lrt_stdin_done\n");
    printf("mov rbx, rax\n");
    printf(".Lrt_stdin_read:\n");
    printf("xor rdi, rdi\n");
    printf("lea rsi, [rbx+r12]\n");
    printf("mov rdx, r13\n");
    printf("sub rdx, r12\n");
    printf("call read\n");
    printf("cmp rax, 0\n");
    printf("jle .Lrt_stdin_done\n");
    printf("add r12, rax\n");
    printf("jmp .Lrt_stdin_loop\n");
    printf(".Lrt_stdin_done:\n");
    printf("mov rdi, r12\n");
    printf("add rdi, %d\n", layout_array_header_bytes());
    printf("call malloc\n");
    emit_array_header_init("rax", "r12", "r12");
    printf("mov [rsp], rax\n");
    printf("test r12, r12\n");
    printf("je .Lrt_stdin_ret\n");
    printf("lea rdi, [rax+%d]\n", layout_array_header_bytes());
    printf("mov rsi, rbx\n");
    printf("mov rdx, r12\n");
    printf("call memcpy\n");
    printf(".Lrt_stdin_ret:\n");
    printf("mov rax, [rsp]\n");
    printf("add rax, %d\n", layout_array_header_bytes());
    printf("add rsp, 8\n");
    printf("pop r13\n");
    printf("pop r12\n");
    printf("pop rbx\n");
    printf("pop rbp\n");
    printf("ret\n");
}

static void emit_rt_io_ok(void) {
    printf("__rt_spell_io_ok:\n");
    printf("mov rax, [rip + __spell_io_status]\n");
    printf("ret\n");
}

// 文字コード列をファイルへ書く。戻り値と __spell_io_status に成否
// （1 = 全部書けて閉じられた、0 = 失敗）
static void emit_rt_write_file_chars(void) {
    printf("__rt_spell_write_file_chars:\n");
    printf("push rbp\n");
    printf("mov rbp, rsp\n");
    printf("push rbx\n");
    printf("push r12\n");
    printf("push r13\n");
    printf("push r14\n");
    printf("push r15\n");
    printf("sub rsp, 8\n");
    printf("mov r15, rsi\n");
    printf("call __rt_spell_chars_to_bytes\n");
    printf("mov r14, rax\n");
    printf("mov rdi, r15\n");
    printf("call __rt_spell_chars_to_bytes\n");
    printf("mov r12, rax\n");
    printf("mov r13, rdx\n");
    printf("mov word ptr [rsp], 0x6277\n");
    printf("mov byte ptr [rsp+2], 0\n");
    printf("mov rdi, r14\n");
    printf("lea rsi, [rsp]\n");
    printf("call fopen\n");
    printf("mov rbx, rax\n");
    printf("test rax, rax\n");
    printf("je .Lrt_write_fail\n");
    printf("mov rdi, r12\n");
    printf("mov rsi, 1\n");
    printf("mov rdx, r13\n");
    printf("mov rcx, rbx\n");
    printf("call fwrite\n");
    printf("cmp rax, r13\n");
    printf("jne .Lrt_write_bad\n");
    printf("mov rdi, rbx\n");
    printf("call fclose\n");
    printf("cmp eax, 0\n");
    printf("jne .Lrt_write_fail\n");
    printf("mov qword ptr [rip + __spell_io_status], 1\n");
    printf("mov rax, 1\n");
    printf("jmp .Lrt_write_epilogue\n");
    printf(".Lrt_write_bad:\n");
    printf("mov rdi, rbx\n");
    printf("call fclose\n");
    printf(".Lrt_write_fail:\n");
    printf("mov qword ptr [rip + __spell_io_status], 0\n");
    printf("xor rax, rax\n");
    printf(".Lrt_write_epilogue:\n");
    printf("add rsp, 8\n");
    printf("pop r15\n");
    printf("pop r14\n");
    printf("pop r13\n");
    printf("pop r12\n");
    printf("pop rbx\n");
    printf("pop rbp\n");
    printf("ret\n");
}

// 文字コード列を fd 2（stderr）へ書く。write は部分的にしか書けない
// ことがあるので、全部書けるまで繰り返す。戻り値は書けたバイト数
static void emit_rt_stderr_chars(void) {
    printf("__rt_spell_stderr_chars:\n");
    printf("push rbp\n");
    printf("mov rbp, rsp\n");
    printf("push rbx\n");
    printf("push r12\n");
    printf("push r13\n");
    printf("sub rsp, 8\n");
    printf("call __rt_spell_chars_to_bytes\n");
    printf("mov rbx, rax\n");
    printf("mov r12, rdx\n");
    printf("xor r13, r13\n");
    printf(".Lrt_stderr_loop:\n");
    printf("test r12, r12\n");
    printf("je .Lrt_stderr_done\n");
    printf("mov rdi, 2\n");
    printf("mov rsi, rbx\n");
    printf("mov rdx, r12\n");
    printf("call write\n");
    printf("cmp rax, 0\n");
    printf("jle .Lrt_stderr_done\n");
    printf("add rbx, rax\n");
    printf("add r13, rax\n");
    printf("sub r12, rax\n");
    printf("jmp .Lrt_stderr_loop\n");
    printf(".Lrt_stderr_done:\n");
    printf("mov rax, r13\n");
    printf("add rsp, 8\n");
    printf("pop r13\n");
    printf("pop r12\n");
    printf("pop rbx\n");
    printf("pop rbp\n");
    printf("ret\n");
}

// 終了コードは rdi。libc の exit を名前で呼ぶと、利用者が同名の関数を
// 定義していた場合にそちらへ束縛されてしまうため、fflush(NULL) で
// stdio を流してから _exit で終わる（生成コードは atexit を登録しない
// ので、観測できる挙動は exit と同じ）
static void emit_rt_exit(bool tuple_alloc_count) {
    printf("__rt_spell_exit:\n");
    printf("push rdi\n");
    printf("xor edi, edi\n");
    printf("call fflush\n");
    printf("pop rdi\n");
    if (tuple_alloc_count) {
        // _exit は atexit を通らないため、カウンタ有効時だけ直接報告する
        printf("push rdi\n");
        printf("call __spell_tuple_alloc_report\n");
        printf("pop rdi\n");
    }
    printf("sub rsp, 8\n");
    printf("call _exit\n");
}

// used は SpellBuiltin を添字とする使用ビット（到達可能性の走査で集める）。
// chars_to_bytes は3つのヘルパから呼ばれる部品で、それ自体は
// プリミティブではないため、呼び手の使用ビットから出すかどうかを決める
void asm_emit_io_runtime_helpers(int used, bool tuple_alloc_count) {
    if (used & ((1 << BUILTIN_READ_FILE_CHARS) | (1 << BUILTIN_WRITE_FILE_CHARS) | (1 << BUILTIN_STDERR_CHARS))) {
        emit_rt_chars_to_bytes();
    }
    if (used & (1 << BUILTIN_ARGC)) {
        emit_rt_argc();
    }
    if (used & (1 << BUILTIN_ARGV_CHARS)) {
        emit_rt_argv_chars();
    }
    if (used & (1 << BUILTIN_READ_FILE_CHARS)) {
        emit_rt_read_file_chars();
    }
    if (used & (1 << BUILTIN_STDIN_CHAR)) {
        printf("__rt_spell_stdin_char:\n");
        printf("sub rsp, 8\n");
        printf("call getchar\n");
        printf("add rsp, 8\n");
        printf("movsxd rax, eax\n");
        printf("ret\n");
    }
    if (used & (1 << BUILTIN_READ_STDIN_CHARS)) {
        emit_rt_read_stdin_chars();
    }
    if (used & (1 << BUILTIN_IO_OK)) {
        emit_rt_io_ok();
    }
    if (used & (1 << BUILTIN_WRITE_FILE_CHARS)) {
        emit_rt_write_file_chars();
    }
    if (used & (1 << BUILTIN_STDERR_CHARS)) {
        emit_rt_stderr_chars();
    }
    if (used & (1 << BUILTIN_EXIT)) {
        emit_rt_exit(tuple_alloc_count);
    }
}
