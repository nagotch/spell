#define _POSIX_C_SOURCE 200809L
#include "spell.h"
#include <unistd.h>

int main(int argc, char **argv) {
    bool only_assembly = false;
    bool emit_c = false;
    bool complexity = false;
    bool seen_debug = false;
    bool seen_submit = false;
    char* output_name = "a.out";
    src_name = NULL;
    char* input_name = NULL;
    for (int i=1; i<argc; i++) {
        if (strlen(argv[i]) == 2 && !memcmp(argv[i], "-S", 2)) {
            only_assembly = true;
        } else if (strlen(argv[i]) == 2 && !memcmp(argv[i], "-C", 2)) {
            emit_c = true;
        } else if (strlen(argv[i]) == 2 && !memcmp(argv[i], "-o", 2)) {
            output_name = argv[++i];
        } else if (!strcmp(argv[i], "--complexity")) {
            complexity = true;
        } else if (!strcmp(argv[i], "--debug")) {
            // debug モード（step 142）: 実行時エラーに位置を付け、
            // `debug()` を生成する
            seen_debug = true;
        } else if (!strcmp(argv[i], "--submit")) {
            // submit モード（step 142）: 従来どおりの生成。既定でもある
            seen_submit = true;
        } else {
            input_name = argv[i];
        }
    }

    if (!input_name) {
        error_plain("入力ファイルが指定されていません");
    }
    if (seen_debug && seen_submit) {
        error_plain("`--debug`と`--submit`は同時に指定できません");
    }
    if (complexity && (emit_c || only_assembly)) {
        error_plain("`--complexity`は`-C`や`-S`と同時に指定できません");
    }
    spell_debug_mode = seen_debug;
    spell_emit_c = emit_c;
    if (emit_c && spell_debug_mode) {
        // debug モードはアセンブリバックエンド専用。凍結中の C
        // バックエンド（step 103）には持ち込まない
        error_plain("`--debug`は C バックエンド（-C）では使えません");
    }

    char prelude_path[4096];
    spell_prelude_path(prelude_path, sizeof(prelude_path));
    // debug モードの位置表示で使う prelude の表示名はファイル名部分
    // だけにする（フルパスはコンパイラの配置場所で変わり、冗長）
    char* prelude_base = strrchr(prelude_path, '/');
    spell_prelude_src_name = prelude_base ? prelude_base + 1 : prelude_path;

    Function* prog = load_program_prelude(prelude_path);
    Function* user_prog = load_program(input_name);
    if (prog) {
        Function* tail = prog;
        while (tail->next) {
            tail = tail->next;
        }
        tail->next = user_prog;
    } else {
        prog = user_prog;
    }
    prog = ensure_entry_point(prog);
    desugar(prog);
    typecheck(prog);
    if (complexity) {
        report_complexity(prog);
        return 0;
    }

    if (emit_c) {
        // C バックエンド（step 103）: -o で指定されたファイルへ C
        // ソースを出す。アセンブリの -S と同じく、リンクはしない
        // （cc でコンパイルするのは利用者・テスト側の役目）
        if (!freopen(output_name, "w", stdout)) {
            error_plain("ファイル`%s`を開けませんでした", output_name);
        }
        codegen_c(prog);
        fflush(stdout);
        return 0;
    }

    char assembly_output_name[256];
    snprintf(assembly_output_name, 256, "%s.s", output_name);

    // step 122: 生成テキストをメモリに集め、ピープホール最適化を
    // 通してからファイルへ書く
    char* asm_buf = NULL;
    size_t asm_len = 0;
    FILE* asm_mem = open_memstream(&asm_buf, &asm_len);
    if (!asm_mem) {
        error_plain("アセンブリのバッファを作成できませんでした");
    }
    FILE* saved_stdout = stdout;
    stdout = asm_mem;

    printf(".intel_syntax noprefix\n");

    codegen(prog);

    printf(".section .note.GNU-stack,\"\",@progbits\n");

    fflush(asm_mem);
    stdout = saved_stdout;
    fclose(asm_mem);

    // step 123: ピープホールの後段でラベル短縮を通す。
    // step 165: 最後にインデントを付ける。
    // step 166: カンマ直後の空白除去（step 123）はバイト数だけの
    // 短縮なので外し、`mov rax, rbx` の空白を残す
    char* asm_opt = asm_add_indent(asm_shorten_labels(peephole_asm(asm_buf)));
    if (!freopen(assembly_output_name, "w", stdout)) {
        error_plain("ファイル`%s`を開けませんでした", assembly_output_name);
    }
    fputs(asm_opt, stdout);
    fflush(stdout);

    char command[512];
    snprintf(command, 512, "cc -o \"%s\" \"%s\"", output_name, assembly_output_name);
    if (!only_assembly) {
        if (system(command)) {
            error_plain("実行ファイルを作成できませんでした");
        }
    }

    return 0;
}
