#ifndef CODEGEN_INTERNAL_H
#define CODEGEN_INTERNAL_H

#include "spell.h"

void emit_array_header_init(const char* base, const char* cap,
    const char* len);
void emit_array_header_init_zero(const char* base);
void asm_emit_io_runtime_helpers(int used, bool tuple_alloc_count);

#endif
