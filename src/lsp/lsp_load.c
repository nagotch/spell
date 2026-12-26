// 文書（エディタが開いている本文）をコンパイラへ読み込む処理。
// 診断・意味トークン・ホバーの子プロセスが同じ手順で読めるよう共通化している。
#define _POSIX_C_SOURCE 200809L
#include "lsp_internal.h"

static int hex_digit(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

// file: の URI をパーセントデコードしてパスへ戻す。file: 以外は false
bool lsp_uri_to_path(const char* uri, char* out, size_t size) {
    if (strncmp(uri, "file://", 7) != 0) {
        return false;
    }
    const char* p = uri + 7;
    if (*p != '/') {
        // file://localhost/... のように、権限部があれば読み飛ばす
        p = strchr(p, '/');
        if (!p) {
            return false;
        }
    }
    size_t n = 0;
    while (*p && n + 1 < size) {
        if (p[0] == '%' && hex_digit(p[1]) >= 0 && hex_digit(p[2]) >= 0) {
            out[n++] = (char)(hex_digit(p[1]) * 16 + hex_digit(p[2]));
            p += 3;
        } else {
            out[n++] = *p++;
        }
    }
    out[n] = '\0';
    return *p == '\0' && n > 0;
}

// 標準ライブラリのファイル名（<std ディレクトリ>/<名前>.sp）から、
// prelude が import する名前（std.<名前>）を作る
static void std_module_of(const char* path, char* out, size_t size) {
    out[0] = '\0';
    size_t len = strlen(path);
    if (len < 4 || strcmp(path + len - 3, ".sp") != 0) {
        return;
    }
    const char* base = strrchr(path, '/');
    if (!base || base == path) {
        return;
    }
    const char* dir_end = base;
    const char* dir = dir_end;
    while (dir > path && dir[-1] != '/') {
        dir--;
    }
    if (dir_end - dir != 3 || strncmp(dir, "std", 3) != 0) {
        return;
    }
    base++;
    long name_len = (long)strlen(base) - 3;
    if (name_len <= 0 || (size_t)name_len + 5 >= size) {
        return;
    }
    snprintf(out, size, "std.%.*s", (int)name_len, base);
}

void lsp_doc_info(const char* uri, LspDocInfo* info) {
    memset(info, 0, sizeof(*info));
    info->has_path = lsp_uri_to_path(uri, info->path, sizeof(info->path));
    const char* key = info->has_path ? info->path : uri;
    size_t klen = strlen(key);
    const char* suffix = "/prelude.sp";
    size_t slen = strlen(suffix);
    // 別ディレクトリの同名ファイルも prelude として扱う。
    // prelude は自己完結した入口なので、利用者の文書とは読み方が違う
    info->is_prelude = klen >= slen && !strcmp(key + klen - slen, suffix);
    if (!info->is_prelude && info->has_path) {
        std_module_of(info->path, info->std_module, sizeof(info->std_module));
    }
}

bool lsp_doc_is_library(const LspDocInfo* info) {
    return info && (info->is_prelude || info->std_module[0]);
}

// 型検査の診断が文書の本文を指すようにする。ふつうの文書は読み込みの最後に
// load_program_text が設定するが、prelude として読んだ文書では戻ってしまうため
static void lsp_point_errors_at(char* text, const char* name) {
    src = text;
    src_name = (char*)name;
}

// text（呼び出し側が確保。診断の位置照合のため以後も同じ領域を使う）を読み込み、
// 文書を含む全体のリストを返す。*user には、文書由来の関数を含む先頭を返す
Function* lsp_load_document(char* text, const LspDocInfo* info, Function** user) {
    const char* name = (info && info->has_path) ? info->path : "spell-lsp";
    Function* prog = NULL;
    if (info && info->is_prelude) {
        // prelude.sp 自身: 組み込みの prelude の代わりに、本文を prelude として読む
        prog = load_program_prelude_text(text, (char*)name);
        lsp_point_errors_at(text, name);
        *user = prog;
        return prog;
    }
    char prelude_path[4096];
    spell_prelude_path(prelude_path, sizeof(prelude_path));
    if (info && info->std_module[0]) {
        // 標準モジュール: prelude を読み、そのモジュールだけを本文に差し替える
        spell_set_module_override(info->std_module, text);
        prog = load_program_prelude(prelude_path);
        if (spell_module_override_used()) {
            lsp_point_errors_at(text, name);
            *user = prog;
            return prog;
        }
        // prelude が import しない名前（利用者の std ディレクトリなど）は、
        // ふつうの文書として読む
    } else {
        prog = load_program_prelude(prelude_path);
    }
    Function* loaded = (info && info->has_path)
        ? load_program_text_at(text, (char*)name)
        : load_program_text(text, (char*)name);
    Function* tail = prog;
    while (tail->next) {
        tail = tail->next;
    }
    tail->next = loaded;
    *user = loaded;
    return prog;
}
