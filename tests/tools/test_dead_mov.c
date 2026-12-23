#include "../../src/spell.h"

int main(void) {
    static const struct {
        const char* instructions;
        const char* expected;
    } cases[] = {
        {"push rdi\npop rax\nmov rax, 5000000000\nmov rax, rbx\n",
         "mov rax, rbx\n"},
        {"mov r8, -1\nmov r8, 42\n",
         "mov r8, 42\n"},
        {"mov rbx, 1\nmov rbx, rbx\n",
         "mov rbx, 1\nmov rbx, rbx\n"},
        {"mov rcx, QWORD PTR [rdi]\nmov rcx, 2\n",
         "mov rcx, QWORD PTR [rdi]\nmov rcx, 2\n"},
        {"mov rdx, 3\nmov rdx, QWORD PTR [rdx]\n",
         "mov rdx, 3\nmov rdx, QWORD PTR [rdx]\n"},
        {"mov eax, 4\nmov rax, 5\nmov eax, 6\n",
         "mov eax, 4\nmov rax, 5\nmov eax, 6\n"},
        {"mov rsp, rdi\nmov rsp, rsi\n",
         "mov rsp, rdi\nmov rsp, rsi\n"},
        {"mov rbp, rsp\nmov rbp, rax\n",
         "mov rbp, rsp\nmov rbp, rax\n"},
        {"mov rdi, rbp\nmov rdi, 7\n",
         "mov rdi, rbp\nmov rdi, 7\n"},
        {"mov rsi, 8\nmov rsi, rsp\n",
         "mov rsi, 8\nmov rsi, rsp\n"},
        {"mov r9, 9\n.L1:\nmov r9, 10\n",
         "mov r9, 9\n.L1:\nmov r9, 10\n"},
        {"mov r10, 11\nxor r10, r10\n",
         "mov r10, 11\nxor r10, r10\n"},
        // step 224: 往復の復路だけを削除する。
        {"cmp r11, r12\nmov r11, r12\nmov r12, r11\ncmove rax, r11\n",
         "cmp r11, r12\nmov r11, r12\ncmove rax, r11\n"},
        {"push rax\npop r8\nmov rax, r8\n",
         "mov r8, rax\n"},
        {"mov r8, r9\nmov r9, 17\nmov r9, r8\n",
         "mov r8, r9\n"},
        {"mov eax, ebx\nmov ebx, eax\n",
         "mov eax, ebx\nmov ebx, eax\n"},
        {"mov rax, rsp\nmov rsp, rax\nmov rbp, r9\nmov r9, rbp\n",
         "mov rax, rsp\nmov rsp, rax\nmov rbp, r9\nmov r9, rbp\n"},
        {"mov rax, [rdi]\nmov [rdi], rax\n",
         "mov rax, [rdi]\nmov [rdi], rax\n"},
        {"mov r10, r11\n.L2:\nmov r11, r10\n",
         "mov r10, r11\n.L2:\nmov r11, r10\n"},
        {"mov r10, r11\ninc r10\nmov r11, r10\n",
         "mov r10, r11\ninc r10\nmov r11, r10\n"},
        {"mov r10, r11\nmov r11, r12\n",
         "mov r10, r11\nmov r11, r12\n"},
        {".data\nmov r8, r9\nmov r9, r8\n",
         ".data\nmov r8, r9\nmov r9, r8\n"},
        {".data\nmov r13, 12\nmov r13, 13\n",
         ".data\nmov r13, 12\nmov r13, 13\n"},
        {".text\nmov r14, 14\n.section .other\nmov r14, 15\nmov r15, 16\nmov r15, 17\n",
         ".text\nmov r14, 14\n.section .other\nmov r14, 15\nmov r15, 16\nmov r15, 17\n"},
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        char input[256];
        char expected[256];
        snprintf(input, sizeof(input), ".text\n%s", cases[i].instructions);
        snprintf(expected, sizeof(expected), ".text\n%s", cases[i].expected);
        char* output = peephole_asm(input);
        bool failed = strcmp(output, expected) != 0;
        if (failed) {
            fprintf(stderr, "Unexpected peephole output for:\n%sGot:\n%s",
                    input, output);
        }
        free(output);
        if (failed) {
            return 1;
        }
    }
    return 0;
}
