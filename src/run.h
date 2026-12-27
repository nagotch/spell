#ifndef SPELL_RUN_H
#define SPELL_RUN_H

#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include <time.h>

#define SPELL_RUN_LOCATION_FD 198
#define SPELL_RUN_PRELUDE_BIT 0x80000000u
// site の上位ビット: 31 = prelude、24..30 = 標準モジュールの番号（0 は不明）、0..23 = 行番号
#define SPELL_RUN_LINE_MASK 0x00ffffffu
#define SPELL_RUN_MODULE_SHIFT 24
static const char* const SPELL_RUN_MODULES[] = {
    "prelude.sp", "std/core.sp", "std/io.sp", "std/collections.sp", "std/ds.sp",
    "std/math.sp", "std/geom.sp", "std/algo.sp",
};
#define SPELL_RUN_NMODULES ((int)(sizeof(SPELL_RUN_MODULES) / sizeof(SPELL_RUN_MODULES[0])))
static inline unsigned spell_run_module_index(const char* name) {
    for (int i = 1; name && i < SPELL_RUN_NMODULES; i++) {
        if (!strcmp(name, SPELL_RUN_MODULES[i])) return (unsigned)i;
    }
    return 0;
}
typedef struct {
    uint32_t site;
    uint32_t user_line;
} RunLocation;

extern bool spell_run_mode;

typedef struct {
    char* path;
    char* text;
    size_t size;
} RunSource;

RunSource run_read_source(char* path);
// backend は "asm" か "llvm"。part はコンパイラ以外で生成物を決めるファイル
// （asm は後処理器 asm-post、llvm は runtime.ll）
int run_cached_binary(RunSource input, RunSource prelude, const char* backend, const char* part,
    void (*compile)(RunSource input, RunSource prelude, const char* output));
int run_program(int binary, char** argv, struct timespec timeout);

#endif
