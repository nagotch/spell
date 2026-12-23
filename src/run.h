#ifndef SPELL_RUN_H
#define SPELL_RUN_H

#include <stdbool.h>
#include <stdint.h>
#include <time.h>

#define SPELL_RUN_LOCATION_FD 198
#define SPELL_RUN_PRELUDE_BIT 0x80000000u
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
int run_cached_binary(RunSource input, RunSource prelude, const char* asm_post,
    void (*compile)(RunSource input, RunSource prelude, const char* output));
int run_program(int binary, char** argv, struct timespec timeout);

#endif
