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

#endif
