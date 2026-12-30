#define _GNU_SOURCE
#include "spell.h"
#include "run.h"
#include <errno.h>
#include <sys/wait.h>
#include <unistd.h>

// 子プロセスでツールを起動し、正常終了したかを返す。native なら Nix の clang wrapper にも
// -march=native を通す（NIX_ENFORCE_NO_NATIVE が立っていると除かれる）。環境変数は
// 子だけに設定し、実行モードで起動する利用者のプログラムへは持ち越さない。
// input / output は標準入出力に割り当てるファイル（NULL なら引き継ぐ）
static bool run_tool(char* const argv[], FILE* input, FILE* output, bool native) {
    pid_t child = fork();
    if (child < 0) {
        return false;
    }
    if (child == 0) {
        if ((!native || setenv("NIX_ENFORCE_NO_NATIVE", "0", 1) == 0)
                && (!input || dup2(fileno(input), STDIN_FILENO) >= 0)
                && (!output || dup2(fileno(output), STDOUT_FILENO) >= 0)) {
            execvp(argv[0], argv);
        }
        fprintf(stderr, "%s: %s\n", argv[0], strerror(errno));
        if (!strcmp(argv[0], "clang") && errno == ENOENT) {
            fprintf(stderr, "clang と lld を PATH に入れるか、--backend=asm を指定してください\n");
        }
        _exit(1);
    }
    int status;
    pid_t result;
    do {
        result = waitpid(child, &status, 0);
    } while (result < 0 && errno == EINTR);
    return result >= 0 && WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

static void link_binary(const char* output, const char* assembly, FILE* input) {
    char* argv[] = {"cc", "-o", (char*)output, "-x", "assembler", (char*)assembly, NULL};
    if (!run_tool(argv, input, NULL, false)) {
        error_plain("実行ファイルを作成できませんでした");
    }
}

// 実行ファイルと同じ場所にある後処理器 asm-post のパスを buf へ書く
static void asm_post_path(char* buf, long size) {
    spell_prelude_path(buf, size);
    strcpy(strrchr(buf, '/') + 1, "asm-post");
}

// 実行ファイルと同じ場所にある LLVM ランタイム runtime.ll のパスを buf へ書く
static void runtime_ll_path(char* buf, long size) {
    spell_prelude_path(buf, size);
    strcpy(strrchr(buf, '/') + 1, "runtime.ll");
}

// 生アセンブリを asm-post (src/asm_post.sp) に通して output へ書く。
// どちらも開いたままのファイルを /proc 経由で渡す
static void post_process(const char* raw_asm, size_t len, FILE* output) {
    FILE* raw = tmpfile();
    if (!raw || fwrite(raw_asm, 1, len, raw) != len || fflush(raw) == EOF) {
        error_plain("アセンブリを書き込めませんでした");
    }
    char tool[4096];
    char input_path[32];
    char output_path[32];
    asm_post_path(tool, sizeof(tool));
    snprintf(input_path, sizeof(input_path), "/proc/self/fd/%d", fileno(raw));
    snprintf(output_path, sizeof(output_path), "/proc/self/fd/%d", fileno(output));
    char* argv[] = {tool, input_path, output_path, NULL};
    if (!run_tool(argv, NULL, NULL, false)) {
        error_plain("アセンブリの後処理に失敗しました");
    }
    fclose(raw);
}

// 後処理を省く。asm-post 自身のブートストラップと照合テスト専用
static bool raw_asm;

// 既定は LLVM。--backend=asm で x86-64 アセンブリを直接出すバックエンドに切り替える
static bool llvm_backend;

static const char USAGE[] =
    "使い方: spell [オプション] 入力.sp [-- プログラム引数]\n"
    "\n"
    "  spell main.sp            コンパイルしてすぐ実行する（debug 有効）\n"
    "  spell -o main main.sp    実行ファイルを作る（提出モード）\n"
    "  spell -S main.sp         LLVM IR（main.ll）を出力する\n"
    "  spell --submit -S main.sp\n"
    "                           小さくした提出用の main.ll を出力する\n"
    "\n"
    "オプション:\n"
    "  -o 出力先                実行ファイル、または -S / --bundle の出力先\n"
    "  -S                       実行ファイルを作らず LLVM IR（.ll）を出力する\n"
    "                           （--backend=asm ではアセンブリ .s）\n"
    "  --backend=llvm|asm       バックエンドを選ぶ（既定は llvm。asm は x86-64 アセンブリを直接出す）\n"
    "  --emit-llvm              LLVM バックエンドで -S と同じ出力をする\n"
    "  --debug                  -o / -S で debug モードにする（実行モードは常に debug）\n"
    "  --submit                 提出モードにする（-o / -S の既定）。-S と併せて指定すると\n"
    "                           .ll を小さくする（読めなくなる。clang が必要）\n"
    "  --timeout 秒数           実行モードの制限時間（既定 5、0 で無制限）\n"
    "  --complexity             計算量と AtCoder 向けの目安を表示する\n"
    "  --bundle                 import 先をまとめた 1 ファイルのソースを出力する\n"
    "  -h, --help               この説明を表示する\n";

// --submit -S は .ll を提出用に小さくする
static bool shrink_ir;

// IR を clang -Oz に通してから縮め、元のソースのコメントを付けて返す。ジャッジ側の
// -O2 が改めて最適化するので実行速度はほぼ同じだが、数 % 遅くなるプログラムもある
// （-O1 は遅くならないが、大きいプログラムがほとんど縮まない）。-march を付けないので、
// 手元の CPU に依存する命令は入らない。IR の入力には minsize 属性が付かず、-Oz でも
// ループが展開されるので、展開とベクトル化は止める（ジャッジの -O2 が行う）
static void shrink_llvm(FILE* ir, const char* source_text, char** out, size_t* out_len) {
    FILE* optimized = tmpfile();
    if (!optimized || fseek(ir, 0, SEEK_SET) < 0) {
        error_plain("LLVM IR を読み戻せませんでした");
    }
    char* argv[] = {"clang", "-Oz", "-fno-unroll-loops", "-fno-vectorize", "-fno-slp-vectorize",
        "-S", "-emit-llvm", "-Wno-override-module", "-Wno-unused-command-line-argument",
        "-o", "-", "-x", "ir", "-", NULL};
    if (!run_tool(argv, ir, optimized, false)) {
        error_plain("提出用の LLVM IR を作れませんでした");
    }
    if (fseek(optimized, 0, SEEK_END) < 0) {
        error_plain("LLVM IR を読み戻せませんでした");
    }
    long size = ftell(optimized);
    char* text = size < 0 ? NULL : malloc((size_t)size + 1);
    if (!text || fseek(optimized, 0, SEEK_SET) < 0
            || fread(text, 1, (size_t)size, optimized) != (size_t)size) {
        error_plain("LLVM IR を読み戻せませんでした");
    }
    text[size] = 0;
    fclose(optimized);
    FILE* mem = open_memstream(out, out_len);
    if (!mem) {
        error_plain("LLVM IR を書き込めませんでした");
    }
    llvm_write_source_comment(mem, source_text);
    llvm_shrink_ir(text, (size_t)size, mem);
    if (ferror(mem) || fclose(mem) == EOF) {
        error_plain("LLVM IR を書き込めませんでした");
    }
    free(text);
}

// LLVM IR を書き出す。-S なら .ll を残し、そうでなければ clang に渡して実行ファイルにする
static void compile_llvm(Function* prog, const char* source_text, const char* output_name,
        bool only_ir) {
    char* ir_text = NULL;
    size_t ir_len = 0;
    FILE* ir = only_ir && !shrink_ir ? open_memstream(&ir_text, &ir_len) : tmpfile();
    if (!ir) {
        error_plain("LLVM IR を書き込めませんでした");
    }
    // 縮める場合はソースのコメントが消えるので、縮めた後に付ける
    codegen_llvm(prog, ir, shrink_ir ? NULL : source_text);
    if (ferror(ir) || fflush(ir) == EOF) {
        error_plain("LLVM IR を書き込めませんでした");
    }
    if (only_ir) {
        if (shrink_ir) {
            shrink_llvm(ir, source_text, &ir_text, &ir_len);
        }
        if (fclose(ir) == EOF) {
            error_plain("LLVM IR を書き込めませんでした");
        }
        FILE* output = fopen(output_name, "w");
        if (!output || fwrite(ir_text, 1, ir_len, output) != ir_len || fclose(output) == EOF) {
            error_plain("LLVM IR を %s に書き込めませんでした", output_name);
        }
        free(ir_text);
        return;
    }
    if (fseek(ir, 0, SEEK_SET) < 0) {
        error_plain("LLVM IR を読み戻せませんでした");
    }
    // 提出モードはジャッジ（AtCoder の LLVM IR）と同じ最適化で作る。debug と実行モードは
    // -O1 にする。実行速度は -O2 とほぼ同じで、大きいプログラムのコンパイルは約 2 割速い
    // （-O0 はコンパイルが速いが、実行が最大 3 倍遅い）
    char* level = spell_debug_mode ? "-O1" : "-O2";
    char* argv[] = {"clang", level, "-march=native", "-Wno-override-module",
        "-Wno-unused-command-line-argument", "-fuse-ld=lld", "-o", (char*)output_name,
        "-x", "ir", "-", "-lm", NULL};
    if (!run_tool(argv, ir, NULL, true)) {
        error_plain("実行ファイルを作成できませんでした");
    }
    fclose(ir);
}

static void compile(RunSource input, RunSource prelude, const char* output_name,
        bool complexity, bool only_assembly) {
    if (!input.text) {
        input.text = run_read_source(input.path).text;
    }
    spell_set_user_source_hint(input.text);
    Function* prog = prelude.text ? load_program_prelude_text(prelude.text, prelude.path)
                                  : load_program_prelude(prelude.path);
    Function* user_prog = load_program_text(input.text, input.path);
    spell_set_user_source_hint(NULL);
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
    ctx_current()->reuse_temps = llvm_backend && !complexity;
    ctx_current()->asm_backend = !llvm_backend;
    typecheck(prog);
    if (complexity) {
        report_complexity(prog);
        return;
    }
    if (llvm_backend) {
        compile_llvm(prog, input.text, output_name, only_assembly);
        return;
    }

    // 生成テキストをメモリに集め、後処理器を通してファイルへ書く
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

    // -S のときだけ .s をファイルに残す。実行ファイルを作るときは一時ファイルを
    // リンカへパイプで渡し、作業ディレクトリに中間ファイルを残さない
    FILE* assembly = only_assembly ? fopen(output_name, "w") : tmpfile();
    if (!assembly) {
        error_plain("アセンブリを書き込めませんでした");
    }
    if (!raw_asm) {
        post_process(asm_buf, asm_len, assembly);
    } else if (fwrite(asm_buf, 1, asm_len, assembly) != asm_len || fflush(assembly) == EOF) {
        error_plain("アセンブリを書き込めませんでした");
    }
    if (!only_assembly) {
        if (fseek(assembly, 0, SEEK_SET) < 0) {
            error_plain("アセンブリを読み戻せませんでした");
        }
        link_binary(output_name, "-", assembly);
    }
    fclose(assembly);
}

typedef struct {
    RunSource input;
    RunSource prelude;
    const char* output_name;
    bool complexity;
    bool only_assembly;
} CompileJob;

static void compile_job(void* arg) {
    CompileJob* job = arg;
    compile(job->input, job->prelude, job->output_name, job->complexity, job->only_assembly);
}

static void compile_for_run(RunSource input, RunSource prelude, const char* output) {
    CompileJob job = {input, prelude, output, false, false};
    spell_run_deep(compile_job, &job);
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
    const char* backend = NULL;
    bool emit_llvm = false;
    int separator = argc;
    for (int i = 1; i < argc; i++) {
        const char* arg = argv[i];
        if (!strcmp(arg, "-h") || !strcmp(arg, "--help")) {
            fputs(USAGE, stdout);
            return 0;
        } else if (!strcmp(arg, "-S")) {
            only_assembly = true;
        } else if (!strcmp(arg, "-o")) {
            if (++i == argc || !*argv[i] || !strcmp(argv[i], "--")) {
                error_plain("-o には出力先を指定してください");
            }
            output_name = argv[i];
        } else if (!strcmp(arg, "--raw-asm")) {
            raw_asm = true;
        } else if (!strncmp(arg, "--backend=", 10)) {
            backend = arg + 10;
        } else if (!strcmp(arg, "--backend")) {
            if (++i == argc) {
                error_plain("--backend には asm か llvm を指定してください");
            }
            backend = argv[i];
        } else if (!strcmp(arg, "--emit-llvm")) {
            emit_llvm = true;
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
    if (backend && strcmp(backend, "asm") && strcmp(backend, "llvm")) {
        error_plain("--backend には asm か llvm を指定してください: %s", backend);
    }
    if (emit_llvm) {
        // --emit-llvm は「LLVM バックエンドで .ll を出して止める」
        if (backend && !strcmp(backend, "asm")) {
            error_plain("--emit-llvm と --backend=asm は同時に指定できません");
        }
        if (complexity) {
            error_plain("--complexity は --emit-llvm と同時に指定できません");
        }
        only_assembly = true;
    }
    llvm_backend = !backend || !strcmp(backend, "llvm");
    shrink_ir = llvm_backend && seen_submit && only_assembly;
    CompileContext* cc = ctx_current();
    if (llvm_backend && (raw_asm || cc->dump_hir || cc->dump_mir || cc->dump_mir_opt
            || cc->dump_mir_analysis || cc->dump_lir)) {
        error_plain("--raw-asm と --dump-* は --backend=asm と併用してください");
    }
    spell_run_mode = !output_name && !only_assembly && !complexity;
    if (spell_run_mode && seen_submit) {
        error_plain("--submit は実行モードでは使えません。出力には -o、-S を指定してください");
    }
    if (!spell_run_mode && (seen_timeout || separator < argc)) {
        error_plain("--timeout と -- は実行モード専用です");
    }
    if (spell_run_mode && raw_asm) {
        error_plain("--raw-asm は -o か -S と併用してください");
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
        // 生成物を決めるコンパイラ以外の部品もキャッシュのキーにする
        char part[4096];
        if (llvm_backend) {
            runtime_ll_path(part, sizeof(part));
        } else {
            asm_post_path(part, sizeof(part));
        }
        int binary = run_cached_binary(input, prelude, llvm_backend ? "llvm" : "asm", part,
            compile_for_run);
        free(input.text);
        free(prelude.text);
        // -- のスロットを argv[0] に使う。末尾の NULL は共通。
        char** program_args = argv + (separator < argc ? separator : argc - 1);
        program_args[0] = input_name;
        return run_program(binary, program_args, timeout);
    }

    if (only_assembly) {
        // -S の出力名: -o があれば末尾の拡張子を補い、なければ入力名の .sp を置き換える。
        // 拡張子は LLVM バックエンドなら .ll、それ以外は .s
        const char* ext = llvm_backend ? ".ll" : ".s";
        size_t ext_len = strlen(ext);
        const char* base = output_name;
        size_t stem_len;
        if (!base) {
            base = strrchr(input_name, '/');
            base = base ? base + 1 : input_name;
            stem_len = strlen(base);
            if (stem_len > 3 && !strcmp(base + stem_len - 3, ".sp")) {
                stem_len -= 3;
            }
        } else {
            stem_len = strlen(base);
            if (stem_len > ext_len && !strcmp(base + stem_len - ext_len, ext)) {
                stem_len -= ext_len;
            }
        }
        char* assembly_name;
        if (asprintf(&assembly_name, "%s%.*s%s", base[0] == '-' ? "./" : "",
                (int)stem_len, base, ext) < 0) {
            error_plain("出力先のパスを作成できませんでした");
        }
        if (!strcmp(assembly_name, input_name)) {
            error_plain("出力先が入力ファイルと同じです: %s", input_name);
        }
        output_name = assembly_name;
    } else if (!output_name) {
        output_name = "a.out";
    }
    if (output_name[0] == '-') {
        char* relative;
        if (asprintf(&relative, "./%s", output_name) < 0) {
            error_plain("出力先のパスを作成できませんでした");
        }
        output_name = relative;
    }
    CompileJob job = {{.path = input_name}, {.path = prelude_path},
        output_name, complexity, only_assembly};
    spell_run_deep(compile_job, &job);
    return 0;
}
