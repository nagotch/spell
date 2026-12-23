#include "../../src/spell.h"

int main(void) {
    char input[] =
        ".global main\n"
        "main:\n"
        ".L90:\n"
        "jmp .L901\n"
        ".L901:\n"
        "lea rax, [rip + .L92]\n"
        ".L92:\n"
        "ret\n"
        ".data\n"
        ".L93:\n"
        ".quad .L93 + 8\n"
        ".L94:\n"
        ".ascii \".L94\"\n"
        ".L95: .byte 0\n"
        ".Lnamed:\n"
        "other:\n"
        ".global .Lpublic\n"
        ".Lpublic:\n";
    const char* expected =
        ".global main\n"
        "main:\n"
        "jmp .L2\n"
        ".L2:\n"
        "lea rax, [rip + .L3]\n"
        ".L3:\n"
        "ret\n"
        ".data\n"
        ".L4:\n"
        ".quad .L4 + 8\n"
        ".ascii \".L94\"\n"
        ".L6: .byte 0\n"
        "L8:\n"
        ".global .Lpublic\n"
        ".Lpublic:\n";
    char* output = asm_shorten_labels(input);
    int failed = strcmp(output, expected) != 0;
    if (failed) {
        fprintf(stderr, "Unexpected label trim output:\n%s", output);
    }
    free(output);
    return failed;
}
