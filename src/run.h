#ifndef SPELL_RUN_H
#define SPELL_RUN_H

#include <time.h>

#define SPELL_RUN_LOCATION_FD 198
#define SPELL_RUN_PRELUDE_BIT 0x80000000u
#define SPELL_RUN_LOCATION_SIZE 4

extern bool spell_run_mode;

typedef struct {
    char* path;
    char* text;
    size_t size;
} RunSource;

RunSource run_read_source(char* path);
int run_cached_binary(RunSource input, RunSource prelude,
    void (*compile)(RunSource input, RunSource prelude, const char* output));
int run_program(int binary, char** argv, struct timespec timeout);

#endif
