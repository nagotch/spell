#define _GNU_SOURCE
#include "spell.h"
#include "run.h"
#include <errno.h>
#include <sys/wait.h>
#include <unistd.h>

static void link_binary(const char* output, const char* assembly, FILE* input) {
    pid_t child = fork();
    if (child < 0) {
        error_plain("リンカーを起動できませんでした");
    }
    if (child == 0) {
        if (!input || dup2(fileno(input), STDIN_FILENO) >= 0) {
            execlp("cc", "cc", "-o", output, "-x", "assembler", assembly, (char*)NULL);
        }
        fprintf(stderr, "cc: %s\n", strerror(errno));
        _exit(1);
    }
    int status;
    pid_t result;
    do {
        result = waitpid(child, &status, 0);
    } while (result < 0 && errno == EINTR);
    if (result < 0 || !WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        error_plain("実行ファイルを作成できませんでした");
    }
}

static void compile(RunSource input, RunSource prelude, const char* output_name,
        bool complexity, bool only_assembly) {
    char* hint = input.text ? NULL : run_read_source(input.path).text;
    spell_set_user_source_hint(input.text ? input.text : hint);
    Function* prog = prelude.text ? load_program_prelude_text(prelude.text, prelude.path)
                                  : load_program_prelude(prelude.path);
    Function* user_prog = input.text ? load_program_text(input.text, input.path) : load_program(input.path);
    spell_set_user_source_hint(NULL);
    free(hint);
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
        return;
    }

    // 生成テキストをメモリに集め、ピープホール最適化を
    // 通してからファイルへ書く
    char* asm_buf = NULL;
    size_t asm_len = 0;
    FILE* asm_mem = open_memstream(&asm_buf, &asm_len);
    if (!asm_mem) {
        error_plain("アセンブリのバッファを作成できませんでした");
    }
    CompileContext* ctx = ctx_current();
    FILE* saved_asm_out = ctx->asm_out;
    ctx->asm_out = asm_mem;
    FILE* saved_stdout = stdout;
    stdout = asm_mem;

    ctx_emit(ctx, ".intel_syntax noprefix\n");

    codegen(prog);

    ctx_emit(ctx, ".section .note.GNU-stack,\"\",@progbits\n");

    stdout = saved_stdout;
    ctx->asm_out = saved_asm_out;
    if (ferror(asm_mem) || fclose(asm_mem) == EOF) {
        error_plain("アセンブリのバッファに書き込めませんでした");
    }

#ifdef SPELL_TEST_RAW_ASM
    const char* raw_path = getenv("SPELL_TEST_RAW_ASM");
    if (raw_path) {
        FILE* raw = fopen(raw_path, "wbx");
        if (!raw || fwrite(asm_buf, 1, asm_len, raw) != asm_len || fclose(raw) == EOF) {
            error_plain("生アセンブリを書き込めませんでした: %s", raw_path);
        }
    }
#endif

    // ピープホールの後段でラベル短縮を通す。
    // 最後にインデントを付ける。
    // カンマ直後の空白除去はバイト数だけの
    // 短縮なので外し、`mov rax, rbx` の空白を残す
    char* asm_opt = asm_add_indent(asm_shorten_labels(peephole_asm(asm_buf)));
    char* assembly_name = NULL;
    FILE* assembly;
    if (spell_run_mode) {
        assembly = tmpfile();
    } else {
        if (asprintf(&assembly_name, "%s.s", output_name) < 0) {
            error_plain("アセンブリのパスを作成できませんでした");
        }
        assembly = fopen(assembly_name, "w");
    }
    if (!assembly || fputs(asm_opt, assembly) == EOF || fflush(assembly) == EOF) {
        error_plain("アセンブリを書き込めませんでした");
    }
    if (spell_run_mode) {
        if (fseek(assembly, 0, SEEK_SET) < 0) {
            error_plain("アセンブリを読み戻せませんでした");
        }
        link_binary(output_name, "-", assembly);
    } else if (!only_assembly) {
        link_binary(output_name, assembly_name, NULL);
    }
    fclose(assembly);
    free(assembly_name);
}

static void compile_for_run(RunSource input, RunSource prelude, const char* output) {
    compile(input, prelude, output, false, false);
}

static struct timespec parse_timeout(const char* value) {
    char* end;
    errno = 0;
    double seconds = strtod(value, &end);
    if (!*value || strspn(value, "0123456789.") != strlen(value)
            || *end || errno || !(seconds >= 0 && seconds <= 2147483647)) {
        error_plain("--timeout には 0 以上 2147483647 以下の秒数を指定してください");
    }
    time_t whole = (time_t)seconds;
    long nanos = (long)((seconds - whole) * 1000000000);
    if (seconds > 0 && !whole && !nanos) {
        nanos = 1;
    }
    return (struct timespec){whole, nanos};
}

int main(int argc, char **argv) {
    bool only_assembly = false;
    bool complexity = false;
    bool seen_debug = false;
    bool seen_submit = false;
    bool seen_bundle = false;
    bool seen_timeout = false;
    struct timespec timeout = {.tv_sec = 5};
    char* output_name = NULL;
    char* input_name = NULL;
    int separator = argc;
    for (int i = 1; i < argc; i++) {
        const char* arg = argv[i];
        if (!strcmp(arg, "-S")) {
            only_assembly = true;
        } else if (!strcmp(arg, "-o")) {
            if (++i == argc || !*argv[i] || !strcmp(argv[i], "--")) {
                error_plain("-o には出力先を指定してください");
            }
            output_name = argv[i];
        } else if (!strcmp(arg, "--complexity")) {
            complexity = true;
        } else if (!strcmp(arg, "--dump-hir")) {
            ctx_current()->dump_hir = true;
        } else if (!strcmp(arg, "--dump-mir")) {
            ctx_current()->dump_mir = true;
        } else if (!strcmp(arg, "--dump-mir-opt")) {
            ctx_current()->dump_mir_opt = true;
        } else if (!strcmp(arg, "--dump-mir-analysis")) {
            ctx_current()->dump_mir_analysis = true;
        } else if (!strcmp(arg, "--dump-lir")) {
            ctx_current()->dump_lir = true;
        } else if (!strcmp(arg, "--no-ir-backend")) {
            ctx_current()->enable_ir_backend = false;
        } else if (!strcmp(arg, "--debug")) {
            seen_debug = true;
        } else if (!strcmp(arg, "--submit")) {
            seen_submit = true;
        } else if (!strcmp(arg, "--bundle")) {
            seen_bundle = true;
        } else if (!strcmp(arg, "--timeout")) {
            if (++i == argc) {
                error_plain("--timeout には秒数を指定してください");
            }
            seen_timeout = true;
            timeout = parse_timeout(argv[i]);
        } else if (!strcmp(arg, "--")) {
            separator = i;
            break;
        } else if (arg[0] == '-') {
            error_plain("不明なオプションです: %s", arg);
        } else if (input_name) {
            error_plain("入力ファイルは 1 個です。プログラム引数は -- の後に指定してください");
        } else {
            input_name = argv[i];
        }
    }
    if (!input_name) {
        error_plain("入力ファイルが指定されていません");
    }
    if (seen_debug && seen_submit) {
        error_plain("--debug と --submit は同時に指定できません");
    }
    if (complexity && only_assembly) {
        error_plain("--complexity は -S と同時に指定できません");
    }
    if (seen_bundle) {
        char* bundled = spell_bundle_program(input_name);
        if (output_name) {
            FILE* fp = fopen(output_name, "w");
            if (!fp || fputs(bundled, fp) == EOF || fclose(fp) == EOF) {
                error_plain("バンドル出力`%s`に書き込めませんでした", output_name);
            }
        } else {
            fputs(bundled, stdout);
        }
        free(bundled);
        return 0;
    }
    spell_run_mode = !output_name && !only_assembly && !complexity;
    if (spell_run_mode && seen_submit) {
        error_plain("--submit は実行モードでは使えません。出力には -o、-S を指定してください");
    }
    if (!spell_run_mode && (seen_timeout || separator < argc)) {
        error_plain("--timeout と -- は実行モード専用です");
    }
    spell_debug_mode = spell_run_mode || seen_debug;

    char prelude_path[4096];
    spell_prelude_path(prelude_path, sizeof(prelude_path));
    // debug モードの位置表示で使う prelude の表示名はファイル名部分
    // だけにする（フルパスはコンパイラの配置場所で変わり、冗長）
    char* prelude_base = strrchr(prelude_path, '/');
    spell_prelude_src_name = prelude_base ? prelude_base + 1 : prelude_path;

    if (spell_run_mode) {
        RunSource input = run_read_source(input_name);
        RunSource prelude = run_read_source(prelude_path);
        int binary = run_cached_binary(input, prelude, compile_for_run);
        free(input.text);
        free(prelude.text);
        // -- のスロットを argv[0] に使う。末尾の NULL は共通。
        char** program_args = argv + (separator < argc ? separator : argc - 1);
        program_args[0] = input_name;
        return run_program(binary, program_args, timeout);
    }

    if (!output_name) {
        output_name = "a.out";
    }
    if (output_name[0] == '-') {
        char* relative;
        if (asprintf(&relative, "./%s", output_name) < 0) {
            error_plain("出力先のパスを作成できませんでした");
        }
        output_name = relative;
    }
    compile((RunSource){.path = input_name}, (RunSource){.path = prelude_path},
        output_name, complexity, only_assembly);
    return 0;
}
