#ifndef CODEGEN_INTERNAL_H
#define CODEGEN_INTERNAL_H

#include "spell.h"

enum { FSTR_PART_BYTES = 40 };

typedef enum {
    DBG_SITE_INDEX,
    DBG_SITE_INF,
    DBG_SITE_UNPACK,
    DBG_SITE_SHIFT,
    DBG_SITE_EMPTY_HEAP,
    DBG_SITE_EMPTY_DEQUE,
    DBG_SITE_EMPTY_ARRAY_MIN,
    DBG_SITE_EMPTY_ARRAY_MAX,
    DBG_SITE_EMPTY_ARRAY_POP,
    DBG_SITE_RANGE_STEP,
    DBG_SITE_GRID_RAGGED,
    DBG_SITE_OVERFLOW,
    DBG_SITE_DIV_ZERO,
    DBG_SITE_ASSERT,
    DBG_SITE_RANGE,
} DbgSiteKind;


// codegen.c が提供する低レベル出力・状態操作
int cg_new_label(void);
int cg_set_stack_depth(int depth);
void cg_emit_push(const char* reg);
void cg_emit_pop(const char* reg);
bool cg_emit_call_pre(bool need_al);
void cg_emit_call_post(bool adjusted);
void cg_emit_rt_call(const char* name);
bool cg_tuple_alloc_count_enabled(void);
void cg_print_klass_label(Class* klass);
void cg_emit_str_literal_ref(int id);
void cg_emit_copy_tuple_words(const char* dst, const char* src, int count,
    const char* tmp);
void emit_array_header_init(const char* base, const char* cap,
    const char* len);
void emit_array_header_init_zero(const char* base);
char* builtin_rt_name(int builtin);

// asm_runtime_io.c
void asm_emit_io_runtime_helpers(uint64_t used, bool tuple_alloc_count);

// asm_runtime_str.c
void asm_rt_str_reset(void);
void asm_emit_str_alloc(void);
void asm_emit_str_release(void);
void asm_emit_rt_str_array_shrink(void);
void asm_emit_rt_str_alloc(void);
void asm_emit_rt_str_own(void);
void asm_emit_rt_str_append(void);
void asm_emit_rt_str_pin(void);
void asm_emit_rt_str_writeback(void);
void asm_emit_rt_str_upper(void);
void asm_emit_rt_str_lower(void);
void asm_emit_rt_str_strip(void);
void asm_emit_rt_str_rev(void);
void asm_emit_rt_str_to_int(void);
void asm_emit_rt_str_hash(void);
void asm_emit_rt_str_mul(void);
void asm_emit_rt_str_replace(void);
void asm_emit_rt_str_join(void);
void asm_emit_rt_str_add(void);
void asm_emit_rt_str_starts_with(void);
void asm_emit_rt_str_ends_with(void);
void asm_emit_rt_str_count(void);
void asm_emit_rt_str_slice(void);
void asm_emit_rt_str_lt(void);
void asm_emit_rt_print_str(void);
void asm_emit_rt_str_find(void);
void asm_emit_rt_print_int(void);
void asm_emit_rt_print_int_nonl(void);
void asm_emit_rt_int_to_str(void);
void asm_emit_rt_float_to_str(void);
void asm_emit_rt_str_to_float(void);
void asm_emit_rt_fstr(int zero_lit);

// asm_runtime_array.c
void asm_emit_rt_int_array_slice(void);
void asm_emit_int_array_cumsum(void);
void asm_emit_rt_array_eq(SpellBuiltin builtin);
void asm_emit_rt_int_array_count(void);
void asm_emit_rt_int_array_max(void);
void asm_emit_rt_int_array_min(void);
void asm_emit_rt_int_array_rev(void);
void asm_emit_rt_int_array_add(void);
void asm_emit_rt_array_extend(void);
void asm_emit_rt_int_array_mul(void);
void asm_emit_rt_int_array_lt(void);
void asm_emit_rt_int_array_hash(void);
void asm_emit_rt_hash_seed(void);
void asm_emit_rt_int_array_contains(void);
void asm_emit_rt_int_array_sum(void);
void asm_emit_rt_widen_int_array(void);
void asm_emit_rt_array_shrink(void);
void asm_rt_rs_reset(void);
int asm_rt_rs_desc_label(Type* t);
void asm_emit_rangesum_runtime_helpers(bool used_rangesum,
    bool used_rangesum_disable);

// asm_runtime_mem.c
void asm_rt_mem_reset(void);
void asm_rt_mark_copy_array(void);
void asm_rt_mark_free_array(void);
void asm_rt_mark_arena_alloc(void);
bool asm_rt_used_arena_alloc(void);
void emit_free_array_call(int depth);
void emit_free_inst_call(Class* klass);
void emit_copy_tuple_call(Type* t, int category);
void emit_free_tuple_call(Type* t);
void emit_copy_vclass_call(Type* t);
void emit_free_vclass_call(Type* t);
void asm_rt_mark_pins(void);
void emit_copy_array_typed_call(Type* t);
void emit_free_value_call(Type* t, int depth);
void emit_copy_tuple_components(Type* type, int dst, bool deep);
void asm_rt_prepare_free_inst_tuples(void);
void asm_emit_copy_free_runtime_helpers(void);
void asm_emit_tuple_alloc_report(void);

// asm_runtime_error.c
void asm_emit_byte_list(const char* bytes, int len);
void asm_rt_dbg_reset(void);
// 配列の確保の検査。失敗したら「配列が大きすぎます」で終了する。
// limit は rax の要素数（幅 es）の上限（rcx を壊す）、alloc は直前の確保が返した
// rax が 0 でないこと、fail は要素数 count_reg × times_reg の失敗の分岐先
void asm_emit_array_limit_check(int es, const char* count_reg);
void asm_emit_array_alloc_check(const char* count_reg);
void asm_emit_array_size_fail(const char* count_reg, const char* times_reg);
void asm_emit_run_location(Token* tok, bool from_prelude, const char* file);
void asm_emit_location_frame(int offset, bool restore);
int asm_rt_new_dbg_site(Node* node, bool from_prelude, const char* file, DbgSiteKind kind);
void asm_emit_error_runtime_helpers(bool used_inf, bool used_index,
    bool used_unpack, bool used_shift, bool used_align);

#endif
