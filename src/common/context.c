#include "context.h"
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>

static CompileContext default_ctx = {
    .prelude_src_name = "prelude.sp",
    .enable_ir_backend = true,
    .enable_inlining = true,
    .enable_ra = true,
};

CompileContext* spell_ctx = &default_ctx;

void ctx_init(CompileContext* ctx) {
    memset(ctx, 0, sizeof(*ctx));
    ctx->prelude_src_name = "prelude.sp";
    ctx->enable_ir_backend = true;
    ctx->enable_inlining = true;
    ctx->enable_ra = true;
}

void ctx_reset(CompileContext* ctx) {
    arena_free(&ctx->arena);
    FILE* out = ctx->asm_out;
    bool dump_hir = ctx->dump_hir;
    bool dump_mir = ctx->dump_mir;
    bool dump_mir_opt = ctx->dump_mir_opt;
    bool dump_lir = ctx->dump_lir;
    bool enable_ir = ctx->enable_ir_backend;
    bool enable_inline = ctx->enable_inlining;
    bool enable_ra = ctx->enable_ra;
    ctx_init(ctx);
    ctx->asm_out = out;
    ctx->dump_hir = dump_hir;
    ctx->dump_mir = dump_mir;
    ctx->dump_mir_opt = dump_mir_opt;
    ctx->dump_lir = dump_lir;
    ctx->enable_ir_backend = enable_ir;
    ctx->enable_inlining = enable_inline;
    ctx->enable_ra = enable_ra;
}

void ctx_destroy(CompileContext* ctx) {
    arena_free(&ctx->arena);
    if (spell_ctx == ctx) {
        spell_ctx = &default_ctx;
    }
}

CompileContext* ctx_current(void) {
    return spell_ctx ? spell_ctx : &default_ctx;
}

void ctx_set_current(CompileContext* ctx) {
    spell_ctx = ctx ? ctx : &default_ctx;
}

FILE* ctx_asm_out(CompileContext* ctx) {
    if (ctx && ctx->asm_out) {
        return ctx->asm_out;
    }
    if (spell_ctx && spell_ctx->asm_out) {
        return spell_ctx->asm_out;
    }
    return stdout;
}

void ctx_emit(CompileContext* ctx, const char* fmt, ...) {
    FILE* out = ctx_asm_out(ctx);
    va_list ap;
    va_start(ap, fmt);
    vfprintf(out, fmt, ap);
    va_end(ap);
}

#define ARENA_DEFAULT_CHUNK (64 * 1024)

void* arena_alloc(CompileArena* arena, size_t size, size_t align) {
    if (align < sizeof(void*)) {
        align = sizeof(void*);
    }
    if (size == 0) {
        size = 1;
    }
    ArenaChunk* c = arena->head;
    if (c) {
        size_t mask = align - 1;
        size_t off = (c->used + mask) & ~mask;
        if (off + size <= c->cap) {
            c->used = off + size;
            return c->data + off;
        }
    }
    size_t cap = ARENA_DEFAULT_CHUNK;
    if (size + align > cap) {
        cap = size + align;
    }
    ArenaChunk* nc = malloc(sizeof(ArenaChunk) + cap);
    if (!nc) {
        fprintf(stderr, "内部エラー: メモリ確保に失敗しました\n");
        exit(1);
    }
    nc->next = arena->head;
    nc->cap = cap;
    size_t mask = align - 1;
    size_t off = (0 + mask) & ~mask;
    nc->used = off + size;
    arena->head = nc;
    return nc->data + off;
}

void* arena_calloc(CompileArena* arena, size_t count, size_t size) {
    size_t total = count * size;
    void* p = arena_alloc(arena, total, 8);
    memset(p, 0, total);
    return p;
}

char* arena_strndup(CompileArena* arena, const char* s, size_t len) {
    char* p = arena_alloc(arena, len + 1, 1);
    if (len > 0) {
        memcpy(p, s, len);
    }
    p[len] = '\0';
    return p;
}

void arena_free(CompileArena* arena) {
    ArenaChunk* c = arena->head;
    while (c) {
        ArenaChunk* next = c->next;
        free(c);
        c = next;
    }
    arena->head = NULL;
}
