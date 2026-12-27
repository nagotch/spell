#ifndef SPELL_LLVM_RUNTIME_ABI_H
#define SPELL_LLVM_RUNTIME_ABI_H

#include <stdint.h>

typedef enum {
    FSTR_LITERAL,
    FSTR_INTEGER,
    FSTR_OWNED_STR,
} FstrKind;

typedef struct {
    int64_t value;
    int64_t kind;
    char digits[24];
} FstrPart;

// --debug と実行モードの実行時エラー。文言は runtime.c が持つ
typedef enum {
    SPELL_ERR_INDEX,
    SPELL_ERR_INF,
    SPELL_ERR_UNPACK,
    SPELL_ERR_SHIFT,
    SPELL_ERR_EMPTY_HEAP,
    SPELL_ERR_EMPTY_DEQUE,
    SPELL_ERR_EMPTY_ARRAY_MIN,
    SPELL_ERR_EMPTY_ARRAY_MAX,
    SPELL_ERR_EMPTY_ARRAY_POP,
    SPELL_ERR_RANGE_STEP,
    SPELL_ERR_GRID_RAGGED,
    SPELL_ERR_OVERFLOW,
    SPELL_ERR_DIV_ZERO,
    SPELL_ERR_ASSERT,
    SPELL_ERR_RANGE,
    SPELL_ERR_COUNT,
} SpellErrorKind;

typedef enum {
    SPELL_INF_ADD,
    SPELL_INF_SUB,
    SPELL_INF_MUL,
    SPELL_INF_DIV,
    SPELL_INF_MOD,
} SpellInfOp;

typedef enum {
    RS_INT_ARRAY,
    RS_ARRAY,
    RS_ADDR,
    RS_RECORD,
} RangeSumShape;

#endif
