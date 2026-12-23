// コンパイルのパイプラインの入口。ファイルを読み、字句解析して
// 構文木（関数リスト）を返すところまで。CLI（main.c）と LSP
// サーバー（lsp.c）の両方から使う
#define _POSIX_C_SOURCE 200809L
#include "spell.h"
#include <unistd.h>

static char* read_file(char* src_name);
static Function* load_program_with(char* text, char* name);

// 実行ファイルと同じ場所にある prelude.sp のパスを buf へ書く
void spell_prelude_path(char* buf, long size) {
    ssize_t path_len = readlink("/proc/self/exe", buf, size - 16);
    if (path_len < 0) {
        error_plain("コンパイラの実行ファイルの場所を特定できませんでした");
    }
    buf[path_len] = '\0';
    char* slash = strrchr(buf, '/');
    strcpy(slash + 1, "prelude.sp");
}

// spell_loading_prelude is stored in CompileContext.loading_prelude

Function* load_program(char* path) {
    return load_program_with(read_file(path), path);
}

// prelude 専用の読み込み。prelude のトップレベル文は利用者の
// main とは別に __spell_prelude_init へ包まれる
Function* load_program_prelude(char* path) {
    return load_program_prelude_text(read_file(path), path);
}

Function* load_program_prelude_text(char* text, char* path) {
    spell_loading_prelude = true;
    Function* prog = load_program_with(text, path);
    spell_loading_prelude = false;

    // debug 用の定義を取り出し、元の関数とコンパイル時に差し替える。
    // 提出用の生成コードにはモード判定を入れない。
    static const char prefix[] = "__debug_read_";
    Function* debug_readers = NULL;
    for (Function** link = &prog; *link;) {
        Function* fn = *link;
        if (fn->klass || fn->len < sizeof(prefix) - 1
                || memcmp(fn->name, prefix, sizeof(prefix) - 1)) {
            link = &fn->next;
            continue;
        }
        *link = fn->next;
        fn->next = debug_readers;
        debug_readers = fn;
    }
    if (spell_debug_mode) {
        const int debug_len = sizeof("__debug_") - 1;
        for (Function* fn = debug_readers; fn;) {
            Function* next = fn->next;
            Function** original = &prog;
            while (*original && ((*original)->klass || (*original)->len != fn->len - debug_len
                    || memcmp((*original)->name, fn->name + debug_len, fn->len - debug_len))) {
                original = &(*original)->next;
            }
            if (!*original) {
                error_internal("debug 用入力関数に対応する prelude の定義がありません");
            }
            fn->name = (*original)->name;
            fn->len = (*original)->len;
            fn->next = (*original)->next;
            *original = fn;
            fn = next;
        }
    }
    return prog;
}

// ファイルではなく、メモリ上のソース文字列から読み込む（LSP サーバー用）
Function* load_program_text(char* text, char* name) {
    return load_program_with(text, name);
}

static Function* load_program_with(char* text, char* name) {
    CompileContext* ctx = ctx_current();
    src_name = name;
    src = text;
    ctx->src_name = name;
    ctx->src = text;
    token = tokenize(src);
    return program();
}

static char* read_file(char* src_name) {
    FILE *fp = fopen(src_name, "r");
    if (!fp) {
        error_plain("ファイル`%s`を開けませんでした", src_name);
    }
    fseek(fp, 0, SEEK_END);
    long size = ftell(fp);
    rewind(fp);
    char* src = malloc(size + 1);
    int read_size = fread(src, 1, size, fp);
    if (read_size != size) {
        error_plain("ファイル`%s`から%ldバイト読み取る予定でしたが、%ldバイトを読み取りました", src_name, size, read_size);
    }
    src[size] = '\0';
    fclose(fp);
    return src;
}
