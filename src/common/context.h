#ifndef SPELL_COMMON_CONTEXT_H
#define SPELL_COMMON_CONTEXT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <setjmp.h>

#ifndef ERROR_DIAG_MAX
#define ERROR_DIAG_MAX 50
#endif

typedef struct ArenaChunk ArenaChunk;
struct ArenaChunk {
    ArenaChunk* next;
    size_t cap;
    size_t used;
    unsigned char data[];
};

typedef struct CompileArena {
    ArenaChunk* head;
} CompileArena;

typedef struct CompileContext CompileContext;
struct CompileContext {
    // Source currently being processed
    char* src;
    char* src_name;
    char* prelude_src_name;

    // Output stream for generated assembly (defaults to stdout when NULL)
    FILE* asm_out;

    // Compilation mode flags
    bool loading_prelude;
    bool debug_mode;
    bool rangesum_used;
    bool run_mode;

    // IR dump flags (diagnostic/testing)
    bool dump_hir;
    bool dump_mir;
    bool dump_mir_opt;
    bool dump_mir_analysis;
    bool dump_lir;

    // Optimization controls
    bool enable_ir_backend;
    bool enable_inlining;
    bool enable_ra;
    // 所有一時値の配列を使い回すように木を書き換える。LLVM
    // バックエンドのコード生成のときだけ立てる（asm の出力器と
    // 計算量の推定は、書き換え後の形を知らない）
    bool reuse_temps;
    // --backend=asm。計算量の推定で [int] の整列を比較ソートとして数える
    // （既定の LLVM バックエンドは基数ソート）
    bool asm_backend;

    // Diagnostics capture state (for LSP / reentrant compilation)
    bool capture_enabled;
    jmp_buf capture_jmp;
    jmp_buf* capture_recover;
    bool capture_continue;

    // Compiler arena for IR nodes and temporary analyses
    CompileArena arena;
};

// Active compilation context (transitional global bridge while legacy
// modules migrate from globals to explicit CompileContext* parameters).
extern CompileContext* spell_ctx;

void ctx_init(CompileContext* ctx);
void ctx_reset(CompileContext* ctx);
void ctx_destroy(CompileContext* ctx);
CompileContext* ctx_current(void);
void ctx_set_current(CompileContext* ctx);

FILE* ctx_asm_out(CompileContext* ctx);
void ctx_emit(CompileContext* ctx, const char* fmt, ...);

void* arena_alloc(CompileArena* arena, size_t size, size_t align);
void* arena_calloc(CompileArena* arena, size_t count, size_t size);
char* arena_strndup(CompileArena* arena, const char* s, size_t len);
void arena_free(CompileArena* arena);

#endif
