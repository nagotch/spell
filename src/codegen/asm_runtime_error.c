#include "codegen_internal.h"
#include "run.h"
#include <sys/mman.h>
#include <stddef.h>

bool spell_run_mode;

// ---- 実行時エラースタブ・debug 位置情報 ----

typedef struct DbgSite DbgSite;
struct DbgSite {
    int label;
    int line;
    bool from_prelude;
    const char* file;
    DbgSiteKind kind;
    DbgSite* next;
};

static DbgSite* dbg_sites;
static DbgSite* dbg_sites_tail;
static int dbg_nsites;

// 位置表示の断片（地点スタブ・エラースタブ共用）
static const char DBG_LOC_OPEN[] = "（";
static const char DBG_LOC_COLON[] = ": ";
static const char DBG_LOC_TAIL[] = "行目）\n";

static bool used_array_size_error;
static const char* array_size_count_regs[] = {"rax", "rcx", "rdx", "r12", "r14", "r15"};
static bool used_array_size_count_reg[sizeof(array_size_count_regs) / sizeof(*array_size_count_regs)];

// 確保する要素の総バイト数の上限（llvm/runtime.c の ARRAY_MAX_BYTES と同じ）
#define ARRAY_MAX_BYTES (1ll << 47)

void asm_emit_array_size_fail(const char* count_reg, const char* times_reg) {
    used_array_size_error = true;
    printf("mov rdi, %s\n", count_reg);
    printf("mov rsi, %s\n", times_reg);
    printf("jmp __rt_spell_array_size_error\n");
}

// 失敗側だけ分岐し、要素数を渡す命令も共通のエラー処理側に置く。
static void emit_array_size_branch(const char* opcode, const char* count_reg) {
    for (size_t i = 0; i < sizeof(array_size_count_regs) / sizeof(*array_size_count_regs); i++) {
        if (!strcmp(count_reg, array_size_count_regs[i])) {
            used_array_size_count_reg[i] = true;
            used_array_size_error = true;
            printf("%s __rt_spell_array_size_from_%s\n", opcode, count_reg);
            return;
        }
    }
    error_internal("配列の要素数を渡せないレジスタです: %s", count_reg);
}

void asm_emit_array_limit_check(int es, const char* count_reg) {
    printf("mov rcx, %lld\n", ARRAY_MAX_BYTES / es);
    printf("cmp %s, rcx\n", count_reg);
    emit_array_size_branch("ja", count_reg);
}

void asm_emit_array_alloc_check(const char* count_reg) {
    printf("test rax, rax\n");
    emit_array_size_branch("jz", count_reg);
}

// rdi = 要素数、rsi = 回数（1 でなければ「要素数×回数」と出す）。debug では
// 実行中の利用者の行を添える
static void emit_rt_array_size_error(void) {
    int times = cg_new_label();
    int tail = cg_new_label();
    int newline = cg_new_label();
    int pair = cg_new_label();
    for (size_t i = 0; i < sizeof(array_size_count_regs) / sizeof(*array_size_count_regs); i++) {
        if (used_array_size_count_reg[i]) {
            printf("__rt_spell_array_size_from_%s:\n", array_size_count_regs[i]);
            asm_emit_array_size_fail(array_size_count_regs[i], "1");
        }
    }
    printf("__rt_spell_array_size_error:\n");
    printf("and rsp, -16\n");
    // 長さ 1 の繰り返しは回数がそのまま要素数
    printf("cmp rdi, 1\n");
    printf("jne .L%d\n", pair);
    printf("mov rdi, rsi\n");
    printf("mov esi, 1\n");
    printf(".L%d:\n", pair);
    printf("mov rdx, rdi\n");
    printf("cmp rsi, 1\n");
    printf("jne .L%d\n", times);
    printf("lea rsi, [rip + __spell_array_size_msg]\n");
    printf("jmp .L%d\n", tail);
    printf(".L%d:\n", times);
    printf("mov rcx, rsi\n");
    printf("lea rsi, [rip + __spell_array_times_msg]\n");
    printf(".L%d:\n", tail);
    printf("mov edi, 2\n");
    printf("xor eax, eax\n");
    printf("call dprintf\n");
    if (spell_debug_mode) {
        if (spell_run_mode) {
            printf("mov rax, [rip + __spell_run_location]\n");
            printf("mov ecx, [rax + %zu]\n", offsetof(RunLocation, user_line));
        } else {
            printf("mov ecx, [rip + __spell_user_line]\n");
        }
        printf("test ecx, ecx\n");
        printf("jz .L%d\n", newline);
        printf("mov edi, 2\n");
        printf("lea rsi, [rip + __spell_array_line_msg]\n");
        printf("lea rdx, [rip + __spell_array_file]\n");
        printf("xor eax, eax\n");
        printf("call dprintf\n");
    }
    printf(".L%d:\n", newline);
    printf("mov edi, 2\n");
    printf("lea rsi, [rip + __spell_array_newline]\n");
    printf("xor eax, eax\n");
    printf("call dprintf\n");
    printf("mov rdi, 1\n");
    printf("call exit\n");
    static const char count_msg[] = "エラー: 配列が大きすぎます（要素数 %ld）";
    static const char times_msg[] = "エラー: 配列が大きすぎます（要素数 %ld×%ld）";
    static const char line_msg[] = "（%s: %u行目）";
    printf("__spell_array_size_msg:\n");
    asm_emit_byte_list(count_msg, sizeof(count_msg));
    printf("__spell_array_times_msg:\n");
    asm_emit_byte_list(times_msg, sizeof(times_msg));
    printf("__spell_array_newline:\n");
    asm_emit_byte_list("\n", 2);
    if (spell_debug_mode) {
        const char* user_name = src_name ? src_name : "";
        printf("__spell_array_line_msg:\n");
        asm_emit_byte_list(line_msg, sizeof(line_msg));
        printf("__spell_array_file:\n");
        asm_emit_byte_list(user_name, (int)strlen(user_name) + 1);
    }
}

void asm_rt_dbg_reset(void) {
    used_array_size_error = false;
    memset(used_array_size_count_reg, 0, sizeof(used_array_size_count_reg));
    dbg_sites = NULL;
    dbg_sites_tail = NULL;
    dbg_nsites = 0;
}

// エラー地点と同じトークンの行番号・prelude 区分を使う。
void asm_emit_run_location(Token* tok, bool from_prelude, const char* file) {
    if (!spell_debug_mode || !tok || tok->line <= 0 || (from_prelude && !spell_run_mode)) {
        return;
    }
    unsigned site = (unsigned)tok->line;
    if (from_prelude) {
        site |= SPELL_RUN_PRELUDE_BIT | (spell_run_module_index(file) << SPELL_RUN_MODULE_SHIFT);
    }
    // 文と関数の境界では r11 は空いている。間接呼び出しは引数
    // 評価を終えてから r11 に呼び出し先をロードする。
    if (spell_run_mode) {
        printf("mov r11, [rip + __spell_run_location]\n");
        if (!from_prelude) {
            printf("mov dword ptr [r11 + %zu], %d\n", offsetof(RunLocation, user_line), tok->line);
        }
        printf("mov dword ptr [r11], 0x%08x\n", site);
    } else {
        printf("mov dword ptr [rip + __spell_user_line], %d\n", tok->line);
    }
}

// prelude が利用者のコールバックを呼ぶ場合も、復帰時に元の位置へ戻す。
void asm_emit_location_frame(int offset, bool restore) {
    const char* addr = "[rip + __spell_user_line]";
    const char* reg = "r10d";
    if (spell_run_mode) {
        printf("mov r11, [rip + __spell_run_location]\n");
        addr = "[r11]";
        reg = "r10";
    }
    if (restore) {
        printf("mov %s, [rbp-%d]\n", reg, offset);
        printf("mov %s, %s\n", addr, reg);
    } else {
        printf("mov %s, %s\n", reg, addr);
        printf("mov [rbp-%d], %s\n", offset, reg);
    }
}

int asm_rt_new_dbg_site(Node* node, bool from_prelude, const char* file, DbgSiteKind kind) {
    DbgSite* s = calloc(1, sizeof(DbgSite));
    s->label = ++dbg_nsites;
    s->line = node && node->tok ? node->tok->line : 0;
    s->from_prelude = from_prelude;
    s->file = file;
    s->kind = kind;
    if (dbg_sites_tail) {
        dbg_sites_tail->next = s;
    } else {
        dbg_sites = s;
    }
    dbg_sites_tail = s;
    return s->label;
}

// バイト列を `.byte` として出す
void asm_emit_byte_list(const char* bytes, int len) {
    if (len <= 0) {
        printf(".byte 0\n");
        return;
    }
    printf(".byte ");
    for (int i = 0; i < len; i++) {
        if (i) {
            printf(", ");
        }
        printf("%d", (unsigned char)bytes[i]);
    }
    printf("\n");
}

// submit モードおよび内部エラー用の異常終了スタブ共通本体。
// stderr へメッセージを出して終了コード 1 で終わる。戻らないため、
// rsp は libc 呼び出しの整列に合わせて切り捨てるだけでよい。
static void emit_rt_error_body(const char* fn_label, const char* msg_label,
        const char* msg, int msg_len) {
    printf("%s:\n", fn_label);
    printf("and rsp, -16\n");
    printf("mov rdi, 2\n");
    printf("lea rsi, [rip + %s]\n", msg_label);
    printf("mov rdx, %d\n", msg_len);
    printf("call write\n");
    printf("mov rdi, 1\n");
    printf("call exit\n");
    printf("%s:\n", msg_label);
    asm_emit_byte_list(msg, msg_len);
}

static void emit_run_location_runtime(void) {
    printf("__spell_run_map_location:\n");
    printf("cmp qword ptr [rip + __spell_run_location], 0\n");
    printf("jne .Lspell_run_mapped\n");
    printf("sub rsp, 8\n");
    printf("xor edi, edi\n");
    printf("mov esi, %zu\n", sizeof(RunLocation));
    printf("mov edx, %d\n", PROT_WRITE);
    printf("mov ecx, %d\n", MAP_SHARED);
    printf("mov r8d, %d\n", SPELL_RUN_LOCATION_FD);
    printf("xor r9d, r9d\n");
    printf("call mmap\n");
    printf("cmp rax, -1\n");
    printf("je __spell_run_map_failed\n");
    printf("mov [rip + __spell_run_location], rax\n");
    printf("mov edi, %d\n", SPELL_RUN_LOCATION_FD);
    printf("call close\n");
    printf("add rsp, 8\n");
    printf(".Lspell_run_mapped:\n");
    printf("ret\n");
    static const char msg[] = "実行位置を共有できません\n";
    emit_rt_error_body("__spell_run_map_failed", "__spell_run_map_msg",
        msg, (int)(sizeof(msg) - 1));
}

// debug モードのエラースタブ本体。地点スタブが運んだ
// 位置（ebx = 行番号、r12 = ファイル名、r13 = その長さ）を、基本
// メッセージの後ろへ「（ファイル名: 行行目）」の形で続けて出す。
static void emit_rt_error_debug_body(const char* fn_label, const char* msg_label,
        const char* msg, int msg_len) {
    printf("%s:\n", fn_label);
    printf("and rsp, -16\n");
    printf("sub rsp, 32\n");
    printf("mov rdi, 2\n");
    printf("lea rsi, [rip + %s]\n", msg_label);
    printf("mov rdx, %d\n", msg_len);
    printf("call write\n");
    printf("mov rdi, 2\n");
    printf("lea rsi, [rip + __spell_dbg_open]\n");
    printf("mov rdx, %d\n", (int)(sizeof(DBG_LOC_OPEN) - 1));
    printf("call write\n");
    printf("mov rdi, 2\n");
    printf("mov rsi, r12\n");
    printf("mov rdx, r13\n");
    printf("call write\n");
    printf("mov rdi, 2\n");
    printf("lea rsi, [rip + __spell_dbg_colon]\n");
    printf("mov rdx, %d\n", (int)(sizeof(DBG_LOC_COLON) - 1));
    printf("call write\n");
    int digit_label = cg_new_label();
    printf("lea rcx, [rsp + 32]\n");
    printf("mov eax, ebx\n");
    printf("mov r8, 10\n");
    printf(".Ldbgdigit%d:\n", digit_label);
    printf("xor edx, edx\n");
    printf("div r8\n");
    printf("add rdx, 48\n");
    printf("dec rcx\n");
    printf("mov [rcx], dl\n");
    printf("test rax, rax\n");
    printf("jne .Ldbgdigit%d\n", digit_label);
    printf("mov rdi, 2\n");
    printf("mov rsi, rcx\n");
    printf("lea rdx, [rsp + 32]\n");
    printf("sub rdx, rcx\n");
    printf("call write\n");
    printf("mov rdi, 2\n");
    printf("lea rsi, [rip + __spell_dbg_tail]\n");
    printf("mov rdx, %d\n", (int)(sizeof(DBG_LOC_TAIL) - 1));
    printf("call write\n");
    printf("lea rax, [rip + __spell_file_user]\n");
    printf("cmp r12, rax\n");
    printf("je .Ldbg_no_caller%d\n", digit_label);
    if (spell_run_mode) {
        printf("mov rax, [rip + __spell_run_location]\n");
        printf("mov r8d, [rax + %zu]\n", offsetof(RunLocation, user_line));
    } else {
        printf("mov r8d, [rip + __spell_user_line]\n");
    }
    printf("test r8d, r8d\n");
    printf("je .Ldbg_no_caller%d\n", digit_label);
    printf("mov edi, 2\n");
    printf("lea rsi, [rip + __spell_dbg_caller]\n");
    printf("mov edx, %zu\n", src_name ? strlen(src_name) : 0);
    printf("lea rcx, [rip + __spell_file_user]\n");
    printf("xor eax, eax\n");
    printf("call dprintf\n");
    printf(".Ldbg_no_caller%d:\n", digit_label);
    printf("mov rdi, 1\n");
    printf("call exit\n");
    printf("%s:\n", msg_label);
    asm_emit_byte_list(msg, msg_len);
}

static void emit_rt_user_error(const char* fn_label, const char* msg_label,
        const char* base_msg) {
    int base_len = (int)strlen(base_msg);
    if (spell_debug_mode) {
        emit_rt_error_debug_body(fn_label, msg_label, base_msg, base_len);
    } else {
        char buf[256];
        int len = snprintf(buf, sizeof(buf), "%s\n", base_msg);
        emit_rt_error_body(fn_label, msg_label, buf, len);
    }
}

static const char* dbg_site_target(DbgSiteKind kind) {
    switch (kind) {
        case DBG_SITE_INF:         return "__rt_spell_inf_error";
        case DBG_SITE_UNPACK:      return "__rt_spell_unpack_error";
        case DBG_SITE_SHIFT:       return "__rt_spell_shift_error";
        case DBG_SITE_EMPTY_HEAP:  return "__rt_spell_empty_heap_error";
        case DBG_SITE_EMPTY_DEQUE: return "__rt_spell_empty_deque_error";
        case DBG_SITE_EMPTY_ARRAY_MIN: return "__rt_spell_empty_array_min_error";
        case DBG_SITE_EMPTY_ARRAY_MAX: return "__rt_spell_empty_array_max_error";
        case DBG_SITE_EMPTY_ARRAY_POP: return "__rt_spell_empty_array_pop_error";
        case DBG_SITE_RANGE_STEP:  return "__rt_spell_range_step_error";
        case DBG_SITE_GRID_RAGGED: return "__rt_spell_grid_ragged_error";
        case DBG_SITE_OVERFLOW:    return "__rt_spell_overflow_error";
        case DBG_SITE_DIV_ZERO:    return "__rt_spell_div_zero_error";
        case DBG_SITE_ASSERT:      return "__rt_spell_assert_error";
        case DBG_SITE_RANGE:       return "__rt_spell_range_error";
        default:                   return "__rt_spell_index_error";
    }
}

// prelude 側の地点が指すファイル名（モジュール不明なら prelude の表示名）
static const char* dbg_site_file(const DbgSite* s) {
    return s->file ? s->file : spell_prelude_src_name;
}

// 地点スタブと、位置表示の断片・ファイル名の実体を出す（
// debug モード専用）。地点スタブは位置レジスタを積んで共通スタブ
// へ飛ぶだけのもの
static void emit_dbg_sites(void) {
    const char* user_name = src_name ? src_name : "";
    // prelude 側のファイル名は重複を除いて番号を振る
    const char* mods[64];
    int nmods = 0;
    for (DbgSite* s = dbg_sites; s; s = s->next) {
        const char* file = s->from_prelude ? dbg_site_file(s) : user_name;
        int mod = -1;
        if (s->from_prelude) {
            for (int i = 0; i < nmods; i++) {
                if (!strcmp(mods[i], file)) {
                    mod = i;
                    break;
                }
            }
            if (mod < 0) {
                if (nmods == 64) {
                    mod = 0;
                    file = mods[0];
                } else {
                    mod = nmods;
                    mods[nmods++] = file;
                }
            }
        }
        printf("__spell_dbgerr%d:\n", s->label);
        printf("mov ebx, %d\n", s->line);
        if (s->from_prelude) {
            printf("lea r12, [rip + __spell_file_mod%d]\n", mod);
        } else {
            printf("lea r12, [rip + __spell_file_user]\n");
        }
        printf("mov r13, %d\n", (int)strlen(file));
        printf("jmp %s\n", dbg_site_target(s->kind));
    }
    printf("__spell_dbg_open:\n");
    asm_emit_byte_list(DBG_LOC_OPEN, (int)(sizeof(DBG_LOC_OPEN) - 1));
    printf("__spell_dbg_colon:\n");
    asm_emit_byte_list(DBG_LOC_COLON, (int)(sizeof(DBG_LOC_COLON) - 1));
    printf("__spell_dbg_tail:\n");
    asm_emit_byte_list(DBG_LOC_TAIL, (int)(sizeof(DBG_LOC_TAIL) - 1));
    static const char caller[] = "呼び出し元: %.*s: %u行目\n";
    printf("__spell_dbg_caller:\n");
    asm_emit_byte_list(caller, sizeof(caller));
    printf("__spell_file_user:\n");
    asm_emit_byte_list(user_name, (int)strlen(user_name));
    for (int i = 0; i < nmods; i++) {
        printf("__spell_file_mod%d:\n", i);
        asm_emit_byte_list(mods[i], (int)strlen(mods[i]));
    }
}

void asm_emit_error_runtime_helpers(bool used_inf, bool used_index,
        bool used_unpack, bool used_shift, bool used_align) {
    if (spell_run_mode) {
        emit_run_location_runtime();
    }
    if (used_inf) {
        emit_rt_user_error("__rt_spell_inf_error", "__spell_inf_err_msg",
            "エラー: inf の未定義演算です（inf - inf、inf * 0 など）");
    }
    if (used_index) {
        emit_rt_user_error("__rt_spell_index_error", "__spell_index_err_msg",
            "エラー: 添え字が範囲外です");
    }
    if (used_unpack) {
        emit_rt_user_error("__rt_spell_unpack_error", "__spell_unpack_err_msg",
            "エラー: 分解代入の個数が一致しません");
    }
    if (used_shift) {
        emit_rt_user_error("__rt_spell_shift_error", "__spell_shift_err_msg",
            "エラー: シフト量が負です");
    }
    if (spell_debug_mode && dbg_sites) {
        emit_rt_user_error("__rt_spell_empty_heap_error", "__spell_empty_heap_msg",
            "エラー: 空の Heap は取り出し・参照できません");
        emit_rt_user_error("__rt_spell_empty_deque_error", "__spell_empty_deque_msg",
            "エラー: 空の Deque は取り出し・参照できません");
        emit_rt_user_error("__rt_spell_empty_array_min_error", "__spell_empty_array_min_msg",
            "エラー: 空の配列の min は取れません");
        emit_rt_user_error("__rt_spell_empty_array_max_error", "__spell_empty_array_max_msg",
            "エラー: 空の配列の max は取れません");
        emit_rt_user_error("__rt_spell_empty_array_pop_error", "__spell_empty_array_pop_msg",
            "エラー: 空の配列の pop はできません");
        emit_rt_user_error("__rt_spell_range_step_error", "__spell_range_step_msg",
            "エラー: Range.step の幅は正の整数でなければなりません");
        emit_rt_user_error("__rt_spell_grid_ragged_error", "__spell_grid_ragged_msg",
            "エラー: 行の長さがそろっていません");
        emit_rt_user_error("__rt_spell_overflow_error", "__spell_overflow_msg",
            "エラー: 整数がオーバーフローしました");
        emit_rt_user_error("__rt_spell_div_zero_error", "__spell_div_zero_msg",
            "エラー: 0 で割れません");
        emit_rt_user_error("__rt_spell_assert_error", "__spell_assert_msg",
            "エラー: assert に失敗しました");
        emit_rt_user_error("__rt_spell_range_error", "__spell_range_msg",
            "エラー: 配列要素の範囲外です");
        emit_dbg_sites();
    }
    if (used_array_size_error) {
        emit_rt_array_size_error();
    }
    if (used_align) {
        static const char msg[] = "内部エラー: 呼び出し地点のスタック整列がずれています\n";
        emit_rt_error_body("__rt_spell_align_error", "__spell_align_err_msg",
            msg, (int)(sizeof(msg) - 1));
    }
}
