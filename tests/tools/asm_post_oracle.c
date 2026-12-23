#define _GNU_SOURCE
#include "spell.h"

int main(int argc, char **argv) {
    if (argc != 4 || (strcmp(argv[1], "peephole") && strcmp(argv[1], "labels")
                      && strcmp(argv[1], "indent") && strcmp(argv[1], "all"))) return 1;
    FILE *input = fopen(argv[2], "rb");
    if (!input || fseek(input, 0, SEEK_END)) return 1;
    long len = ftell(input);
    if (len < 0 || fseek(input, 0, SEEK_SET)) return 1;
    char *source = calloc(len + 1, 1);
    if (fread(source, 1, len, input) != (size_t)len || fclose(input)) return 1;
    char *out = source;
    if (!strcmp(argv[1], "peephole") || !strcmp(argv[1], "all")) out = peephole_asm(out);
    if (!strcmp(argv[1], "labels") || !strcmp(argv[1], "all")) out = asm_shorten_labels(out);
    if (!strcmp(argv[1], "indent") || !strcmp(argv[1], "all")) out = asm_add_indent(out);
    FILE *file = fopen(argv[3], "wb");
    return !file || fputs(out, file) == EOF || fclose(file);
}
