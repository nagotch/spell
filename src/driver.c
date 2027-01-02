// コンパイルのパイプラインの入口。ファイルを読み、字句解析して
// 構文木（関数リスト）を返すところまで。CLI（main.c）と LSP
// サーバー（lsp.c）の両方から使う
#define _POSIX_C_SOURCE 200809L
#define _XOPEN_SOURCE 700
#include "spell.h"
#include <limits.h>
#include <unistd.h>

static char* read_file(char* src_name);
static Function* load_program_with(char* text, char* name, bool is_prelude);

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

static void spell_exe_dir(char* buf, size_t size) {
    ssize_t path_len = readlink("/proc/self/exe", buf, (ssize_t)size - 1);
    if (path_len < 0) {
        error_plain("コンパイラの実行ファイルの場所を特定できませんでした");
    }
    buf[path_len] = '\0';
    char* slash = strrchr(buf, '/');
    if (slash) {
        *slash = '\0';
    }
}

// spell_loading_prelude is stored in CompileContext.loading_prelude

// ---- モジュールローダ状態 ----
typedef struct LoadedMod LoadedMod;
struct LoadedMod {
    char* path;
    LoadedMod* next;
};

static LoadedMod* loaded_mods = NULL;
static ImportDecl* pending_imports = NULL;
static ImportDecl** pending_imports_tail = &pending_imports;
static const char* user_source_hint = NULL;

void spell_reset_modules(void) {
    loaded_mods = NULL;
    pending_imports = NULL;
    pending_imports_tail = &pending_imports;
}

void spell_set_user_source_hint(const char* text) {
    user_source_hint = text;
}

// ---- LSP 用: 標準モジュールの本文の差し替え ----
// 標準ライブラリのファイル（src/std/core.sp など）を編集中の文書は、prelude が
// 読み込む同じモジュールと二重定義にならないよう、ディスク上の内容の代わりに
// 文書の本文でそのモジュールを読む。module は "std.core" のような import 名
static const char* override_module = NULL;
static char* override_text = NULL;
static bool override_used = false;

void spell_set_module_override(const char* module, char* text) {
    override_module = module;
    override_text = text;
    override_used = false;
}

bool spell_module_override_used(void) {
    return override_used;
}

// ---- LSP 用: 読み込んだ本文の控え ----
// トークンは本文を直接指すので、本文とファイル名の組を控えておけば、
// 定義位置のトークンがどのファイルのどこにあるかを引ける
typedef struct LoadedSource LoadedSource;
struct LoadedSource {
    const char* path;
    const char* text;
    long len;
    LoadedSource* next;
};
static LoadedSource* loaded_sources;

static void record_source(const char* path, const char* text) {
    LoadedSource* s = calloc(1, sizeof(LoadedSource));
    s->path = strdup(path);
    s->text = text;
    s->len = (long)strlen(text);
    s->next = loaded_sources;
    loaded_sources = s;
}

const char* spell_source_of(const char* p, const char** text) {
    uintptr_t at = (uintptr_t)p;
    for (LoadedSource* s = loaded_sources; s; s = s->next) {
        uintptr_t lo = (uintptr_t)s->text;
        if (at >= lo && at < lo + (uintptr_t)s->len) {
            *text = s->text;
            return s->path;
        }
    }
    return NULL;
}

static char* read_module_source(const char* module, const char* path) {
    if (override_module && !strcmp(module, override_module)) {
        override_used = true;
        return override_text;
    }
    return read_file((char*)path);
}

static bool mod_already_loaded(const char* canon_path) {
    for (LoadedMod* m = loaded_mods; m; m = m->next) {
        if (!strcmp(m->path, canon_path)) {
            return true;
        }
    }
    return false;
}

static void mark_mod_loaded(const char* canon_path) {
    LoadedMod* m = calloc(1, sizeof(LoadedMod));
    m->path = strdup(canon_path);
    m->next = loaded_mods;
    loaded_mods = m;
}

void spell_record_import(const char* module, bool is_star, ImportName* names, Token* tok) {
    ImportDecl* decl = calloc(1, sizeof(ImportDecl));
    decl->module = strdup(module);
    decl->is_star = is_star;
    decl->names = names;
    decl->tok = tok;
    *pending_imports_tail = decl;
    pending_imports_tail = &decl->next;
}

static ImportDecl* take_pending_imports(void) {
    ImportDecl* list = pending_imports;
    pending_imports = NULL;
    pending_imports_tail = &pending_imports;
    return list;
}

static bool is_ident_char(unsigned char c) {
    return isalnum(c) || c == '_';
}

static bool hint_contains_word(const char* text, const char* word) {
    size_t wlen = strlen(word);
    for (const char* p = text; (p = strstr(p, word)) != NULL; p += wlen) {
        bool left_ok = (p == text) || !is_ident_char((unsigned char)p[-1]);
        bool right_ok = !is_ident_char((unsigned char)p[wlen]);
        if (left_ok && right_ok) {
            return true;
        }
    }
    return false;
}

// 遅延ロード判定: prelude.sp の暗黙 import で重い std/* モジュールを
// ユーザーコードが参照しているときだけ読み込む。
// hint が無い場合（LSP 等）は全標準モジュールを読み込む。
static bool should_lazy_load_std(const char* module) {
    if (!user_source_hint) {
        return true;
    }
    if (!strcmp(module, "std.core") || !strcmp(module, "std.io")
            || !strcmp(module, "std.math") || !strcmp(module, "std.collections")) {
        return true;
    }
    if (!strcmp(module, "std.collections")) {
        static const char* const syms[] = {
            "Dict", "DictIter", "Set", "Deque", "Heap", NULL
        };
        for (int i = 0; syms[i]; i++) {
            if (hint_contains_word(user_source_hint, syms[i])) return true;
        }
        return false;
    }
    if (!strcmp(module, "std.ds")) {
        static const char* const syms[] = {
            "SegTree", "LazySegTree", "SegTreeBeats", "Act", "DSU", "Compress", NULL
        };
        for (int i = 0; syms[i]; i++) {
            if (hint_contains_word(user_source_hint, syms[i])) return true;
        }
        return false;
    }
    if (!strcmp(module, "std.math")) {
        static const char* const syms[] = {
            "mint99", "mint17", "frac", "gcd", "lcm", "ceil_div",
            "zero_mint99", "zero_mint17", "zero_frac", "__powmod", NULL
        };
        for (int i = 0; syms[i]; i++) {
            if (hint_contains_word(user_source_hint, syms[i])) return true;
        }
        if (strstr(user_source_hint, "//")) return true;
        return false;
    }
    if (!strcmp(module, "std.geom")) {
        static const char* const syms[] = {
            "Pos", "Pos2", "Pos3", "zero_pos2", "zero_pos3", NULL
        };
        for (int i = 0; syms[i]; i++) {
            if (hint_contains_word(user_source_hint, syms[i])) return true;
        }
        if (strchr(user_source_hint, '{')) return true;
        return false;
    }
    if (!strcmp(module, "std.algo")) {
        static const char* const syms[] = {
            "first_true", "last_true", NULL
        };
        for (int i = 0; syms[i]; i++) {
            if (hint_contains_word(user_source_hint, syms[i])) return true;
        }
        return false;
    }
    return true;
}

static bool resolve_module_path(const char* current_file, const char* mod_name, char* out, size_t out_size) {
    char rel[PATH_MAX];
    size_t rlen = 0;
    for (const char* p = mod_name; *p && rlen + 4 < sizeof(rel); p++) {
        rel[rlen++] = (*p == '.') ? '/' : *p;
    }
    rel[rlen] = '\0';
    strncat(rel, ".sp", sizeof(rel) - rlen - 1);

    // 1. 現在のファイルのディレクトリ相対
    if (current_file && strchr(current_file, '/')) {
        char base[PATH_MAX];
        strncpy(base, current_file, sizeof(base) - 1);
        base[sizeof(base) - 1] = '\0';
        char* slash = strrchr(base, '/');
        if (slash) {
            *slash = '\0';
            int n = snprintf(out, out_size, "%s/%s", base, rel);
            if (n > 0 && (size_t)n < out_size && access(out, R_OK) == 0) {
                return true;
            }
        }
    } else {
        int n = snprintf(out, out_size, "%s", rel);
        if (n > 0 && (size_t)n < out_size && access(out, R_OK) == 0) {
            return true;
        }
    }

    // 2. 実行ファイルディレクトリ相対（std.core -> <exe_dir>/std/core.sp）
    char exe_dir[PATH_MAX];
    spell_exe_dir(exe_dir, sizeof(exe_dir));
    int n = snprintf(out, out_size, "%s/%s", exe_dir, rel);
    if (n > 0 && (size_t)n < out_size && access(out, R_OK) == 0) {
        return true;
    }

    // 3. <exe_dir>/std/ 相対（import ds -> <exe_dir>/std/ds.sp）
    n = snprintf(out, out_size, "%s/std/%s", exe_dir, rel);
    if (n > 0 && (size_t)n < out_size && access(out, R_OK) == 0) {
        return true;
    }
    return false;
}

static Function* append_funcs(Function* a, Function* b) {
    if (!a) return b;
    if (!b) return a;
    Function* tail = a;
    while (tail->next) {
        tail = tail->next;
    }
    tail->next = b;
    return a;
}

// 複数の prelude モジュールが持つ __spell_prelude_init を1つに統合する
static Function* merge_prelude_inits(Function* prog) {
    Function* first = NULL;
    for (Function** link = &prog; *link;) {
        Function* fn = *link;
        if (!fn->klass && fn->len == 20 && !memcmp(fn->name, "__spell_prelude_init", 20)) {
            if (!first) {
                first = fn;
                link = &fn->next;
                continue;
            }
            // first の末尾の return 0 を外して fn の本体を連結する
            if (first->body && first->body->kind == ND_BLOCK
                    && fn->body && fn->body->kind == ND_BLOCK) {
                Node** tail = &first->body->body;
                while (*tail && (*tail)->next) {
                    tail = &(*tail)->next;
                }
                if (*tail && (*tail)->kind == ND_RETURN) {
                    *tail = fn->body->body;
                } else if (*tail) {
                    (*tail)->next = fn->body->body;
                } else {
                    first->body->body = fn->body->body;
                }
            }
            if (fn->stack_size > first->stack_size) {
                first->stack_size = fn->stack_size;
            }
            *link = fn->next;
            continue;
        }
        link = &fn->next;
    }
    return prog;
}

static bool module_exports_symbol(Function* mod_prog, const char* name) {
    size_t nlen = strlen(name);
    for (Function* fn = mod_prog; fn; fn = fn->next) {
        if (!fn->klass && fn->len == (int)nlen && !memcmp(fn->name, name, nlen)) {
            return true;
        }
        if (fn->klass && fn->klass->len == (int)nlen && !memcmp(fn->klass->name, name, nlen)) {
            return true;
        }
    }
    return false;
}

// import の解決失敗を報告する。LSP（キャプチャ中）で、import 文が text 自身に
// あるときは、その行を指す範囲つきで出す。それ以外（CLI など）は従来どおり
static void import_error(const ImportDecl* imp, char* text, char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    long text_len = (long)strlen(text);
    if (error_capture_enabled() && imp->tok && imp->tok->str >= text
            && imp->tok->str < text + text_len) {
        long start = (long)(imp->tok->str - text);
        long end = start;
        while (end < text_len && text[end] != '\n') {
            end++;
        }
        // 読み込みの最後で呼び出し元の src に戻っているので、診断が本文を指すようにする
        src = text;
        error_at_v(start, end, fmt, ap);
    } else {
        error_plain_v(fmt, ap);
    }
    va_end(ap);
}

static Function* load_program_with(char* text, char* name, bool is_prelude) {
    // 呼び出し元のグローバル解析状態を保存（再帰 import 対応）
    char* saved_src_name = src_name;
    char* saved_src = src;
    Token* saved_token = token;
    bool saved_prelude = spell_loading_prelude;

    spell_loading_prelude = is_prelude;
    src_name = name;
    src = text;
    ctx_current()->src_name = name;
    ctx_current()->src = text;
    record_source(name, text);
    token = tokenize(src);
    Function* self_prog = program();
    ImportDecl* imports = take_pending_imports();

    spell_loading_prelude = saved_prelude;
    src_name = saved_src_name;
    src = saved_src;
    token = saved_token;

    // 相互参照する標準モジュール（core <-> math 等）のクラス名・型エイリアスを先に登録する
    if (is_prelude && imports) {
        typedef struct PreMod PreMod;
        struct PreMod {
            ImportDecl* imp;
            char path[PATH_MAX];
            char canon[PATH_MAX];
            char* text;
            Token* tokens;
            PreMod* next;
        };
        PreMod* pre_head = NULL;
        PreMod** pre_tail = &pre_head;
        for (ImportDecl* imp = imports; imp; imp = imp->next) {
            if (!should_lazy_load_std(imp->module)) {
                continue;
            }
            char mod_path[PATH_MAX];
            if (!resolve_module_path(name, imp->module, mod_path, sizeof(mod_path))) {
                import_error(imp, text, "モジュール`%s`が見つかりません", imp->module);
            }
            char canon[PATH_MAX];
            if (!realpath(mod_path, canon)) {
                strncpy(canon, mod_path, sizeof(canon) - 1);
                canon[sizeof(canon) - 1] = '\0';
            }
            if (mod_already_loaded(canon)) {
                continue;
            }
            mark_mod_loaded(canon);
            PreMod* pm = calloc(1, sizeof(PreMod));
            pm->imp = imp;
            strncpy(pm->path, mod_path, sizeof(pm->path) - 1);
            strncpy(pm->canon, canon, sizeof(pm->canon) - 1);
            pm->text = read_module_source(imp->module, pm->path);
            record_source(pm->path, pm->text);
            char* saved_sn = src_name;
            char* saved_s = src;
            Token* saved_t = token;
            bool saved_p = spell_loading_prelude;
            spell_loading_prelude = true;
            src_name = pm->path;
            src = pm->text;
            pm->tokens = tokenize(pm->text);
            spell_prescan_classes(pm->tokens);
            spell_loading_prelude = saved_p;
            src_name = saved_sn;
            src = saved_s;
            token = saved_t;
            *pre_tail = pm;
            pre_tail = &pm->next;
        }
        Function* deps = NULL;
        for (PreMod* pm = pre_head; pm; pm = pm->next) {
            char* saved_sn = src_name;
            char* saved_s = src;
            Token* saved_t = token;
            bool saved_p = spell_loading_prelude;
            spell_loading_prelude = true;
            src_name = strdup(pm->path);
            src = pm->text;
            token = pm->tokens;
            Function* mod_prog = program();
            (void)take_pending_imports();
            spell_loading_prelude = saved_p;
            src_name = saved_sn;
            src = saved_s;
            token = saved_t;
            deps = append_funcs(deps, mod_prog);
        }
        Function* combined = append_funcs(deps, self_prog);
        return merge_prelude_inits(combined);
    }

    Function* deps = NULL;
    for (ImportDecl* imp = imports; imp; imp = imp->next) {
        if (is_prelude && !should_lazy_load_std(imp->module)) {
            continue;
        }
        char mod_path[PATH_MAX];
        if (!resolve_module_path(name, imp->module, mod_path, sizeof(mod_path))) {
            import_error(imp, text, "モジュール`%s`が見つかりません", imp->module);
        }
        char canon[PATH_MAX];
        if (!realpath(mod_path, canon)) {
            strncpy(canon, mod_path, sizeof(canon) - 1);
            canon[sizeof(canon) - 1] = '\0';
        }
        if (mod_already_loaded(canon)) {
            continue;
        }
        mark_mod_loaded(canon);
        bool mod_is_prelude = is_prelude || (strncmp(imp->module, "std.", 4) == 0);
        Function* mod_prog = load_program_with(read_module_source(imp->module, mod_path), strdup(mod_path), mod_is_prelude);
        if (!imp->is_star && imp->names) {
            for (ImportName* item = imp->names; item; item = item->next) {
                if (!module_exports_symbol(mod_prog, item->name)) {
                    import_error(imp, text, "モジュール`%s`に`%s`が見つかりません", imp->module, item->name);
                }
            }
        }
        deps = append_funcs(deps, mod_prog);
    }

    Function* combined = append_funcs(deps, self_prog);
    if (is_prelude) {
        combined = merge_prelude_inits(combined);
    } else {
        // typecheck / エラー表示が利用者のソースとファイル名を参照できるように戻す
        src_name = name;
        src = text;
    }
    return combined;
}

Function* load_program(char* path) {
    case_reset_vars = NULL;
    char canon[PATH_MAX];
    if (realpath(path, canon)) {
        mark_mod_loaded(canon);
    }
    return load_program_with(read_file(path), path, false);
}

// prelude 専用の読み込み。prelude のトップレベル文は利用者の
// main とは別に __spell_prelude_init へ包まれる
Function* load_program_prelude(char* path) {
    return load_program_prelude_text(read_file(path), path);
}

Function* load_program_prelude_text(char* text, char* path) {
    spell_reset_modules();
    return load_program_with(text, path, true);
}

// ファイルではなく、メモリ上のソース文字列から読み込む（LSP サーバー用）
Function* load_program_text(char* text, char* name) {
    case_reset_vars = NULL;
    return load_program_with(text, name, false);
}

// 実在するファイル path の本文 text（エディタで編集中の内容）を読み込む。
// 相対 import は path のあるディレクトリを基準に解決する。load_program と同じく、
// 自分自身を循環 import で二重に読み込まないよう path を読み込み済みにする
Function* load_program_text_at(char* text, char* path) {
    case_reset_vars = NULL;
    char canon[PATH_MAX];
    if (realpath(path, canon)) {
        mark_mod_loaded(canon);
    }
    return load_program_with(text, path, false);
}

// ---- 単一ファイルバンドル（提出用 --bundle） ----
static void bundle_file(const char* path, LoadedMod** seen, char** out, size_t* out_len, size_t* out_cap) {
    char canon[PATH_MAX];
    if (realpath(path, canon)) {
        for (LoadedMod* m = *seen; m; m = m->next) {
            if (!strcmp(m->path, canon)) return;
        }
        LoadedMod* entry = calloc(1, sizeof(LoadedMod));
        entry->path = strdup(canon);
        entry->next = *seen;
        *seen = entry;
    }
    char* text = read_file((char*)path);
    // doc の本文にある import の例は展開しない。文字列の範囲は字句解析器から得る。
    Token* tokens = NULL;
    if (strstr(text, "\"\"\"")) {
        char* saved_src = src;
        char* saved_name = src_name;
        src = text;
        src_name = (char*)path;
        tokens = tokenize(text);
        src = saved_src;
        src_name = saved_name;
    }
    const char* string_end = text;
    // 1行ずつ走査し、import / from ... import 行を再帰展開して除去する
    char* p = text;
    char* body = calloc(1, strlen(text) + 1);
    size_t blen = 0;
    while (*p) {
        char* nl = strchr(p, '\n');
        size_t llen = nl ? (size_t)(nl - p + 1) : strlen(p);
        while (tokens) {
            const char* start = tokens->kind == TK_STR ? text + tokens->val - 1 : tokens->str;
            if (start >= p) break;
            Token* consumed = tokens;
            tokens = tokens->next;
            if (consumed->kind == TK_STR) {
                string_end = start + consumed->src_len;
                free(consumed->str);
            }
            free(consumed);
        }
        if (p < string_end) {
            memcpy(body + blen, p, llen);
            blen += llen;
            p += llen;
            continue;
        }
        char* line = strndup(p, llen);
        char* trim = line;
        while (*trim == ' ' || *trim == '\t') trim++;
        bool is_import = false;
        char mod_name[256] = {0};
        if (!strncmp(trim, "import ", 7)) {
            sscanf(trim + 7, "%255[A-Za-z0-9_.]", mod_name);
            if (mod_name[0]) is_import = true;
        } else if (!strncmp(trim, "from ", 5)) {
            if (strstr(trim + 5, " import ")) {
                sscanf(trim + 5, "%255[A-Za-z0-9_.]", mod_name);
                if (mod_name[0]) is_import = true;
            }
        }
        if (is_import) {
            char mod_path[PATH_MAX];
            if (resolve_module_path(path, mod_name, mod_path, sizeof(mod_path))) {
                bundle_file(mod_path, seen, out, out_len, out_cap);
            }
        } else {
            memcpy(body + blen, p, llen);
            blen += llen;
        }
        free(line);
        p += llen;
    }
    while (tokens) {
        Token* next = tokens->next;
        if (tokens->kind == TK_STR) free(tokens->str);
        free(tokens);
        tokens = next;
    }
    body[blen] = '\0';
    size_t need = *out_len + blen + 64;
    if (need > *out_cap) {
        *out_cap = need * 2 + 1024;
        *out = realloc(*out, *out_cap);
    }
    memcpy(*out + *out_len, body, blen);
    *out_len += blen;
    (*out)[*out_len] = '\0';
    free(body);
    free(text);
}

char* spell_bundle_program(const char* path) {
    LoadedMod* seen = NULL;
    char* out = calloc(1, 1024);
    size_t out_len = 0;
    size_t out_cap = 1024;
    bundle_file(path, &seen, &out, &out_len, &out_cap);
    return out;
}

static char* read_file(char* src_name) {
    FILE *fp = fopen(src_name, "r");
    if (!fp) {
        error_plain("ファイル`%s`を開けませんでした", src_name);
    }
    if (fseek(fp, 0, SEEK_END) == 0) {
        long size = ftell(fp);
        if (size >= 0) {
            rewind(fp);
            char* src = malloc((size_t)size + 1);
            if (!src) {
                fclose(fp);
                error_plain("ファイル`%s`用のメモリを確保できませんでした", src_name);
            }
            size_t read_size = fread(src, 1, (size_t)size, fp);
            if (read_size != (size_t)size) {
                fclose(fp);
                error_plain("ファイル`%s`から%ldバイト読み取る予定でしたが、%zuバイトを読み取りました", src_name, size, read_size);
            }
            src[size] = '\0';
            fclose(fp);
            return src;
        }
    }
    size_t cap = 4096;
    size_t len = 0;
    char* src = malloc(cap);
    if (!src) {
        fclose(fp);
        error_plain("ファイル`%s`用のメモリを確保できませんでした", src_name);
    }
    for (;;) {
        if (len + 1 >= cap) {
            cap *= 2;
            char* next = realloc(src, cap);
            if (!next) {
                free(src);
                fclose(fp);
                error_plain("ファイル`%s`用のメモリを確保できませんでした", src_name);
            }
            src = next;
        }
        size_t n = fread(src + len, 1, cap - len - 1, fp);
        len += n;
        if (n == 0) {
            if (ferror(fp)) {
                free(src);
                fclose(fp);
                error_plain("ファイル`%s`の読み取り中にエラーが発生しました", src_name);
            }
            break;
        }
    }
    src[len] = '\0';
    fclose(fp);
    return src;
}
