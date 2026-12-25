#define _POSIX_C_SOURCE 200809L
#include "lsp_internal.h"
#include "lsp_diagnostics.h"
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/types.h>
#include <sys/wait.h>

// ===== 意味ハイライト（semantic tokens） =====
//
// 対応表（先輩決定）: クラス名（定義・使用）→ class、組み込み型と
// 注釈位置の型名 → type、関数 → function、メソッド → method、
// 引数 → parameter、ローカル変数 → variable、フィールド → property、
// self → variable + 修飾子 selfRef、コメント → comment。
// キーワード・文字列・数値・演算子は対象外（従来の構文ハイライト）。
//
// 収集は診断と同じく fork した子プロセスで行う。定義位置はトークン
// 列だけから（型検査なしで）拾い、使用位置は型検査後の AST から
// 解決できた識別子だけを拾う。途中で打ち切られても、集まった分
// （最低でもコメントと定義位置）はそのまま返す。

const char lsp_semantic_tokens_capability[] =
    "\"semanticTokensProvider\":{\"legend\":{"
    "\"tokenTypes\":[\"class\",\"type\",\"function\",\"method\",\"parameter\",\"variable\",\"property\",\"comment\"],"
    "\"tokenModifiers\":[\"declaration\",\"selfRef\"]},\"full\":true}";

enum {
    ST_CLASS = 0,
    ST_TYPE,
    ST_FUNCTION,
    ST_METHOD,
    ST_PARAMETER,
    ST_VARIABLE,
    ST_PROPERTY,
    ST_COMMENT
};

enum {
    SM_DECLARATION = 1,
    SM_SELFREF = 2
};

typedef struct {
    long offset; // ユーザー文書内のバイトオフセット
    long len;    // バイト長
    int type;    // ST_*
    int mods;    // SM_* のビット
} SemRaw;

static SemRaw* sem_raws;
static long sem_raw_count;
static long sem_raw_cap;
static const char* sem_src; // ユーザー文書のテキスト（子側の copy）
static long sem_src_len;

static void sem_emit(long offset, long len, int type, int mods) {
    if (offset < 0 || len <= 0 || offset + len > sem_src_len) {
        return;
    }
    if (sem_raw_count == sem_raw_cap) {
        sem_raw_cap = sem_raw_cap ? sem_raw_cap * 2 : 512;
        sem_raws = realloc(sem_raws, sem_raw_cap * sizeof(SemRaw));
    }
    sem_raws[sem_raw_count].offset = offset;
    sem_raws[sem_raw_count].len = len;
    sem_raws[sem_raw_count].type = type;
    sem_raws[sem_raw_count].mods = mods;
    sem_raw_count++;
}

static bool sem_ptr_in_user(const char* p) {
    // 別アロケーション由来のポインタ同士の関係演算は C 標準では
    // 未定義動作のため、uintptr_t へ変換してから比較する
    uintptr_t u = (uintptr_t)p;
    uintptr_t lo = (uintptr_t)sem_src;
    return u >= lo && u < lo + (uintptr_t)sem_src_len;
}

// 識別子トークンなら、その位置へ出す。prelude 側のトークンや合成
// トークンは文書の範囲外なので、ここで落ちる
static void sem_emit_tok(Token* tok, int type, int mods) {
    if (!tok || tok->kind != TK_IDENT || !sem_ptr_in_user(tok->str)) {
        return;
    }
    sem_emit((long)((uintptr_t)tok->str - (uintptr_t)sem_src), tok->len, type, mods);
}

static bool sem_name_is(const char* s, long len, const char* lit) {
    return (long)strlen(lit) == len && !memcmp(s, lit, (size_t)len);
}

// トークンの文字列がノードの名前と一致するか。型検査が合成した
// ノード（名前は文字列リテラル、トークンは演算子等）は一致しない
// ため、使用位置の誤検出を防げる
static bool sem_tok_matches(Token* tok, const char* name, int len) {
    return tok && tok->kind == TK_IDENT && tok->len == len && name
            && !memcmp(tok->str, name, (size_t)len);
}

static bool sem_tok_is_sym(Token* t, const char* sym) {
    long len = (long)strlen(sym);
    return t && t->kind == TK_SYMBOL && t->len == len && !memcmp(t->str, sym, (size_t)len);
}

// ---- コメントの収集 ----
// コメントはトークン列に残らない（字句解析が読み飛ばす）ため、
// 本文テキストを直接走査して拾う。文字列の中の `#` は拾わない

static bool sem_is_ident_char(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')
            || (c >= '0' && c <= '9') || c == '_';
}

// 文字列リテラル（i は引用符の位置）を読み飛ばし、閉じ引用符の直後を返す
static long sem_skip_string(const char* text, long i, long n) {
    char quote = text[i];
    i++;
    while (i < n && text[i] != quote && text[i] != '\n') {
        if (text[i] == '\\' && i + 1 < n) {
            i++;
        }
        i++;
    }
    return i < n ? i + 1 : n;
}

// f-string（i は `f` の位置）を読み飛ばし、閉じ引用符の直後を返す。
// 字句解析（scan_fstr_literal）と同じ境界で読む: 波括弧のエスケープと、
// 式部の中の文字列・入れ子 f-string を数える
static long sem_skip_fstring(const char* text, long i, long n, int depth) {
    char quote = text[i + 1];
    i += 2;
    while (i < n && text[i] != quote) {
        char c = text[i];
        if (c == '\\' && i + 1 < n) {
            i += 2;
            continue;
        }
        if (c == '{') {
            i++;
            int brace = 1;
            while (i < n && brace > 0) {
                char d = text[i];
                if (d == '"' || d == '\'') {
                    i = sem_skip_string(text, i, n);
                    continue;
                }
                if (d == 'f' && i + 1 < n && (text[i + 1] == '"' || text[i + 1] == '\'')
                        && i > 0 && !sem_is_ident_char(text[i - 1]) && depth < 8) {
                    i = sem_skip_fstring(text, i, n, depth + 1);
                    continue;
                }
                if (d == '{') {
                    brace++;
                } else if (d == '}') {
                    brace--;
                }
                i++;
            }
            continue;
        }
        i++;
    }
    return i < n ? i + 1 : n;
}

static void sem_scan_comments(const char* text, long n) {
    long i = 0;
    while (i < n) {
        char c = text[i];
        if (c == '"' || c == '\'') {
            i = sem_skip_string(text, i, n);
            continue;
        }
        if (c == 'f' && i + 1 < n && (text[i + 1] == '"' || text[i + 1] == '\'')
                && (i == 0 || !sem_is_ident_char(text[i - 1]))) {
            i = sem_skip_fstring(text, i, n, 0);
            continue;
        }
        if (c == '#') {
            long j = i;
            while (j < n && text[j] != '\n') {
                j++;
            }
            sem_emit(i, j - i, ST_COMMENT, 0);
            i = j;
            continue;
        }
        if (c == '/' && i + 1 < n && text[i + 1] == '*') {
            long j = i + 2;
            while (j + 1 < n && !(text[j] == '*' && text[j + 1] == '/')) {
                j++;
            }
            long end = (j + 1 < n) ? j + 2 : n;
            // 意味トークンは1行に収まる必要があるため、複数行に
            // わたる場合は行ごとに分割して出す
            long seg = i;
            for (long k = i; k < end; k++) {
                if (text[k] == '\n') {
                    if (k > seg) {
                        sem_emit(seg, k - seg, ST_COMMENT, 0);
                    }
                    seg = k + 1;
                }
            }
            if (end > seg) {
                sem_emit(seg, end - seg, ST_COMMENT, 0);
            }
            i = end;
            continue;
        }
        i++;
    }
}

// ---- 型注釈のトークン走査 ----

// 注釈位置の識別子の分類: 組み込み型名と型引数は type、クラス名は
// class、それ以外（未定義の型名等）も type に寄せる
static int sem_classify_type_ident(Token* tok, Class* klass_ctx) {
    static const char* builtins[] = { "int", "bool", "str", "inf", "float", "char", "array" };
    for (int i = 0; i < (int)(sizeof(builtins) / sizeof(builtins[0])); i++) {
        if (sem_name_is(tok->str, tok->len, builtins[i])) {
            return ST_TYPE;
        }
    }
    if (klass_ctx) {
        for (int i = 0; i < klass_ctx->tparam_count; i++) {
            if (klass_ctx->tparam_lens[i] == tok->len
                    && !memcmp(klass_ctx->tparams[i], tok->str, (size_t)tok->len)) {
                return ST_TYPE;
            }
        }
    }
    if (find_class(tok->str, tok->len) || find_type_alias(tok->str, tok->len)) {
        return ST_CLASS;
    }
    return ST_TYPE;
}

// 型式のトークン列を歩き、識別子を分類して出す。型式の範囲を超えた
// トークン（引数区切り・代入の `=`・本体の `{`・呼び出しの `(` 等）で
// 止まり、そのトークンを返す。原子の直後に来た識別子は型式の続き
// ではないので、そこで終わる（次のフィールド名等を飲み込まないため）
static Token* sem_walk_type_span(Token* t, Class* klass_ctx) {
    int angle = 0, paren = 0, brack = 0;
    bool need_atom = true;
    while (t) {
        if (t->kind == TK_IDENT) {
            if (!need_atom) {
                break;
            }
            sem_emit_tok(t, sem_classify_type_ident(t, klass_ctx), 0);
            need_atom = false;
            t = t->next;
            continue;
        }
        if (t->kind == TK_KEYWORD && t->keyword == KW_FN) {
            need_atom = true;
            t = t->next;
            continue;
        }
        if (t->kind == TK_NUM && angle > 0 && need_atom) {
            // 数値の型引数
            need_atom = false;
            t = t->next;
            continue;
        }
        if (t->kind != TK_SYMBOL) {
            break;
        }
        char c0 = t->str[0];
        if (t->len == 1) {
            if (c0 == '[') {
                brack++;
                need_atom = true;
                t = t->next;
                continue;
            }
            if (c0 == ']') {
                if (brack == 0) break;
                brack--;
                need_atom = false;
                t = t->next;
                continue;
            }
            if (c0 == '(') {
                if (!need_atom && paren == 0) break;
                paren++;
                need_atom = true;
                t = t->next;
                continue;
            }
            if (c0 == ')') {
                if (paren == 0) break;
                paren--;
                need_atom = false;
                t = t->next;
                continue;
            }
            if (c0 == ',') {
                if (angle == 0 && paren == 0 && brack == 0) break;
                need_atom = true;
                t = t->next;
                continue;
            }
            if (c0 == '<') {
                angle++;
                need_atom = true;
                t = t->next;
                continue;
            }
            if (c0 == '>') {
                angle--;
                if (angle < 0) break;
                need_atom = false;
                t = t->next;
                continue;
            }
            break;
        }
        if (sem_tok_is_sym(t, "->")) {
            need_atom = true;
            t = t->next;
            continue;
        }
        if (c0 == '>') {
            // `>>` 等は閉じ括弧の連続として数える
            angle -= t->len;
            if (angle < 0) break;
            need_atom = false;
            t = t->next;
            continue;
        }
        break;
    }
    return t;
}

// ---- 定義位置の走査 ----

// 捕捉変数の分類用に、関数の仮引数名を控える（上限6個は Function と同じ）
static SemParams* sem_params_list;
static long sem_params_count;
static long sem_params_cap;

static SemParams* sem_params_for(Function* f) {
    for (long i = 0; i < sem_params_count; i++) {
        if (sem_params_list[i].func == f) {
            return &sem_params_list[i];
        }
    }
    if (sem_params_count == sem_params_cap) {
        sem_params_cap = sem_params_cap ? sem_params_cap * 2 : 64;
        sem_params_list = realloc(sem_params_list, sem_params_cap * sizeof(SemParams));
    }
    SemParams* sp = &sem_params_list[sem_params_count++];
    memset(sp, 0, sizeof(*sp));
    sp->func = f;
    return sp;
}

static SemParams* sem_params_find(Function* f) {
    for (long i = 0; i < sem_params_count; i++) {
        if (sem_params_list[i].func == f) {
            return &sem_params_list[i];
        }
    }
    return NULL;
}

static void sem_record_param(SemParams* sp, Token* tok) {
    if (sp && sp->count < MAX_PARAMS) {
        sp->names[sp->count] = tok->str;
        sp->lens[sp->count] = tok->len;
        sp->count++;
    }
}

// `(` のトークンから引数リストを歩く: 引数名（メソッドの先頭は
// self）と、コロンの後の型注釈を出す。`)` の次のトークンを返す
static Token* sem_walk_params(Token* lparen, Class* klass_ctx, bool is_method, SemParams* rec) {
    Token* t = lparen->next;
    int depth = 1;
    int idx = 0;
    bool seg_named = false;
    bool seg_colon = false;
    while (t && depth > 0) {
        if (sem_tok_is_sym(t, "(")) {
            depth++;
            t = t->next;
            continue;
        }
        if (sem_tok_is_sym(t, ")")) {
            depth--;
            t = t->next;
            continue;
        }
        if (depth != 1) {
            t = t->next;
            continue;
        }
        if (sem_tok_is_sym(t, ",")) {
            idx++;
            seg_named = false;
            seg_colon = false;
            t = t->next;
            continue;
        }
        if (seg_colon) {
            t = sem_walk_type_span(t, klass_ctx);
            seg_colon = false;
            continue;
        }
        if (sem_tok_is_sym(t, ":")) {
            seg_colon = true;
            t = t->next;
            continue;
        }
        if (!seg_named && t->kind == TK_IDENT) {
            // 借用マーカー ro / rw は、後ろに別の識別子が続けば名前ではない
            if ((sem_name_is(t->str, t->len, "ro") || sem_name_is(t->str, t->len, "rw"))
                    && t->next && t->next->kind == TK_IDENT) {
                t = t->next;
                continue;
            }
            if (is_method && idx == 0) {
                sem_emit_tok(t, ST_VARIABLE, SM_SELFREF);
            } else {
                sem_emit_tok(t, ST_PARAMETER, 0);
            }
            sem_record_param(rec, t);
            seg_named = true;
            t = t->next;
            continue;
        }
        t = t->next;
    }
    return t;
}

// 関数定義位置: 名前・引数・戻り値注釈
static void sem_walk_func_def(Function* f) {
    if (!f->name_tok || !sem_ptr_in_user(f->name_tok->str)) {
        return;
    }
    bool is_method = f->klass != NULL;
    sem_emit_tok(f->name_tok, is_method ? ST_METHOD : ST_FUNCTION, SM_DECLARATION);
    Token* t = f->name_tok->next;
    if (sem_tok_is_sym(t, "<")) {
        t = sem_walk_type_span(t, f->klass);
    }
    if (sem_tok_is_sym(t, "(")) {
        t = sem_walk_params(t, f->klass, is_method, sem_params_for(f));
        if (sem_tok_is_sym(t, "->")) {
            sem_walk_type_span(t->next, f->klass);
        }
    }
}

// ラムダの定義位置: node->tok が開始トークン（fn キーワード / `(` / 引数名）
static void sem_walk_lambda_def(Node* node) {
    Function* f = node->func;
    Token* kw = node->tok;
    if (!f || !kw || f->is_placeholder) {
        return;
    }
    if (kw->kind == TK_KEYWORD && kw->keyword == KW_DEF) {
        sem_walk_func_def(f);
        return;
    }
    SemParams* rec = sem_params_for(f);
    if (sem_tok_is_sym(kw, "(")) {
        Token* t = sem_walk_params(kw, NULL, false, rec);
        if (sem_tok_is_sym(t, "->")) {
            sem_walk_type_span(t->next, NULL);
        }
        return;
    }
    if (kw->kind == TK_IDENT) {
        // 単一引数 (`x =>`)
        sem_emit_tok(kw, ST_PARAMETER, 0);
        sem_record_param(rec, kw);
    }
}

// クラス定義位置: 名前・型引数・フィールド
static void sem_walk_class(Class* k) {
    if (!k->decl_tok || !sem_ptr_in_user(k->decl_tok->str)) {
        return;
    }
    sem_emit_tok(k->decl_tok, ST_CLASS, 0);
    // 型引数 `<T, ...>` の内側は型として出す
    Token* t = k->decl_tok->next;
    if (sem_tok_is_sym(t, "<")) {
        int angle = 0;
        for (t = t->next; t; t = t->next) {
            if (t->kind == TK_SYMBOL && t->str[0] == '>') {
                angle -= t->len;
                if (angle <= 0) {
                    break;
                }
                continue;
            }
            if (sem_tok_is_sym(t, "<")) {
                angle++;
                continue;
            }
            if (t->kind == TK_IDENT) {
                sem_emit_tok(t, ST_TYPE, 0);
            }
        }
    }
    // フィールド: Field.name は定義トークンの文字列そのものを指すので、
    // 宣言トークンからポインタ一致で辿れる。フィールドの並びは宣言順
    // とは限らないため、フィールドごとに先頭から探し直す
    for (Field* f = k->fields; f; f = f->next) {
        Token* scan = k->decl_tok;
        while (scan && scan->str != f->name) {
            scan = scan->next;
        }
        if (!scan) {
            continue;
        }
        sem_emit_tok(scan, ST_PROPERTY, 0);
        if (sem_tok_is_sym(scan->next, ":")) {
            sem_walk_type_span(scan->next->next, k);
        }
    }
}

static void sem_collect_defs(Function* user_prog) {
    for (Class* k = spell_all_classes(); k; k = k->next) {
        sem_walk_class(k);
    }
    Token* alias;
    for (int i = 0; (alias = type_alias_name_at(i)); i++) {
        sem_emit_tok(alias, ST_CLASS, SM_DECLARATION);
        if (sem_ptr_in_user(alias->str)) {
            sem_walk_type_span(alias->next->next, NULL);
        }
    }
    for (Function* f = user_prog; f; f = f->next) {
        if (!f->is_lambda) {
            sem_walk_func_def(f);
        }
    }
}

// ---- 使用位置の走査（型検査後の AST） ----

// 走査済みノードの集合。書き換えで共有された部分木や、ジェネリクス
// 実体化と元の本体のような重複を、二重に歩かないために使う
static Node** sem_seen;
static long sem_seen_cap;
static long sem_seen_count;

static bool sem_mark_seen(Node* n) {
    if (!sem_seen) {
        sem_seen_cap = 1 << 15;
        sem_seen = calloc((size_t)sem_seen_cap, sizeof(Node*));
    }
    if ((sem_seen_count + 1) * 2 > sem_seen_cap) {
        Node** old = sem_seen;
        long old_cap = sem_seen_cap;
        sem_seen_cap *= 2;
        sem_seen = calloc((size_t)sem_seen_cap, sizeof(Node*));
        for (long i = 0; i < old_cap; i++) {
            if (old[i]) {
                size_t h = ((uintptr_t)old[i] >> 4) & (size_t)(sem_seen_cap - 1);
                while (sem_seen[h]) {
                    h = (h + 1) & (size_t)(sem_seen_cap - 1);
                }
                sem_seen[h] = old[i];
            }
        }
        free(old);
    }
    size_t h = ((uintptr_t)n >> 4) & (size_t)(sem_seen_cap - 1);
    while (sem_seen[h]) {
        if (sem_seen[h] == n) {
            return false;
        }
        h = (h + 1) & (size_t)(sem_seen_cap - 1);
    }
    sem_seen[h] = n;
    sem_seen_count++;
    return true;
}

typedef struct SemCtx {
    Function* func;
    struct SemCtx* outer;
} SemCtx;

static long sem_budget;
static int sem_depth;
#define SEM_MAX_DEPTH 500

static void sem_walk_node(Node* n, SemCtx* ctx);

static void sem_walk_chain(Node* n, SemCtx* ctx) {
    for (; n; n = n->next) {
        sem_walk_node(n, ctx);
    }
}

// 本物の識別子ノードか。parse が作る識別子ノードは name が
// トークンの文字列そのものを指す。型検査が合成するスロットノードは
// 位置のためだけにトークンを借り、name を持たない（または別の
// 文字列を指す）ため、このポインタ一致で区別できる
static bool sem_is_ident_node(Node* n) {
    return n->tok && n->name && n->name == n->tok->str && n->len == n->tok->len;
}

// ローカル変数の使用位置。引数は parse の登録順どおり先頭スロットに
// 並ぶ（i 番目はオフセット layout_param_offset(i)）ため、オフセットで引数と判別
// できる。メソッドの先頭は self
static void sem_classify_lvar(Node* n, SemCtx* ctx) {
    if (!sem_is_ident_node(n)) {
        return;
    }
    Function* f = ctx ? ctx->func : NULL;
    if (f) {
        for (int i = 0; i < f->nparams && i < MAX_PARAMS; i++) {
            if (n->offset == layout_param_offset(i)) {
                if (f->klass && i == 0) {
                    sem_emit_tok(n->tok, ST_VARIABLE, SM_SELFREF);
                } else {
                    sem_emit_tok(n->tok, ST_PARAMETER, 0);
                }
                return;
            }
        }
    }
    sem_emit_tok(n->tok, ST_VARIABLE, 0);
}

// 捕捉変数はスロットでなく名前でしか辿れない。内側の関数から順に
// 仮引数名と照合し、引数なら parameter（メソッドの self なら
// selfRef）、それ以外はローカル変数として出す
static void sem_classify_capvar(Node* n, SemCtx* ctx) {
    if (!sem_is_ident_node(n)) {
        return;
    }
    for (SemCtx* c = ctx; c; c = c->outer) {
        SemParams* sp = c->func ? sem_params_find(c->func) : NULL;
        if (!sp) {
            continue;
        }
        for (int i = 0; i < sp->count; i++) {
            if (sp->lens[i] == n->len && !memcmp(sp->names[i], n->name, (size_t)n->len)) {
                if (c->func->klass && i == 0) {
                    sem_emit_tok(n->tok, ST_VARIABLE, SM_SELFREF);
                } else {
                    sem_emit_tok(n->tok, ST_PARAMETER, 0);
                }
                return;
            }
        }
    }
    sem_emit_tok(n->tok, ST_VARIABLE, 0);
}

static void sem_walk_node(Node* n, SemCtx* ctx) {
    if (!n || sem_budget-- <= 0 || sem_depth >= SEM_MAX_DEPTH) {
        return;
    }
    if (!sem_mark_seen(n)) {
        return;
    }
    sem_depth++;
    if (n->kind == ND_LAMBDA) {
        // 本体はラムダ自身を文脈にして歩く（捕捉の分類が外側を
        // 辿れるよう、文脈の鎖を積む）
        Function* lf = n->func;
        if (lf) {
            sem_walk_lambda_def(n);
            SemCtx inner = { lf, ctx };
            sem_walk_chain(lf->body, &inner);
        }
        sem_depth--;
        return;
    }
    switch (n->kind) {
    case ND_LVAR:
        sem_classify_lvar(n, ctx);
        break;
    case ND_GVAR:
        if (sem_is_ident_node(n)) {
            sem_emit_tok(n->tok, ST_VARIABLE, 0);
        }
        break;
    case ND_CAPVAR:
        sem_classify_capvar(n, ctx);
        break;
    case ND_TPARAM:
        sem_emit_tok(n->tok, ST_TYPE, 0);
        break;
    case ND_PLACEHOLDER:
        // 型検査が途中で止まり未リフトの ND_PLACEHOLDER が残った場合も
        // 引数トークンとしてハイライトする
        sem_emit_tok(n->tok, ST_PARAMETER, 0);
        break;
    case ND_FUNCREF:
        if (sem_tok_matches(n->tok, n->name, n->len)) {
            if (n->klass) {
                sem_emit_tok(n->tok, ST_CLASS, 0);
            } else if (n->func) {
                sem_emit_tok(n->tok, ST_FUNCTION, 0);
            }
        }
        break;
    case ND_FUNCALL:
        if (n->tok && n->tok->kind == TK_IDENT && sem_ptr_in_user(n->tok->str)) {
            // print / eprint は型検査で __println 等へ名前が書き換わる
            // ため、元の綴りで判定する
            bool is_print = sem_name_is(n->tok->str, n->tok->len, "print")
                    || sem_name_is(n->tok->str, n->tok->len, "eprint");
            if (is_print && (n->func || n->builtin
                    || sem_name_is(n->name, n->len, "__println")
                    || sem_name_is(n->name, n->len, "__eprintln")
                    || sem_name_is(n->name, n->len, "__print_int_array"))) {
                sem_emit_tok(n->tok, ST_FUNCTION, 0);
            } else if (sem_tok_matches(n->tok, n->name, n->len)) {
                if (n->klass) {
                    // 構築（コンストラクタの解決先が付いている）
                    sem_emit_tok(n->tok, ST_CLASS, 0);
                } else if (n->func || n->builtin) {
                    sem_emit_tok(n->tok, ST_FUNCTION, 0);
                }
            }
            // 構築の型引数 `Deque<str>(...)` と型渡し `Deque(Pos2)` の型名
            if (n->ctor_targ_count > 0) {
                Token* t = n->tok->next;
                if (sem_tok_is_sym(t, "<")) {
                    sem_walk_type_span(t, NULL);
                } else if (n->ctor_type_arg && sem_tok_is_sym(t, "(")) {
                    sem_walk_type_span(t->next, NULL);
                }
            }
        }
        break;
    case ND_MEMBER:
    case ND_MCALL:
        if (sem_tok_matches(n->tok, n->name, n->len)) {
            if (n->func) {
                sem_emit_tok(n->tok, ST_METHOD, 0);
            } else if (n->klass) {
                for (Field* f = n->klass->fields; f; f = f->next) {
                    if (f->len == n->len && !memcmp(f->name, n->name, (size_t)f->len)) {
                        sem_emit_tok(n->tok, ST_PROPERTY, 0);
                        break;
                    }
                }
            }
        }
        break;
    case ND_APPEND:
    case ND_RANGESUM:
        if (n->kind == ND_RANGESUM && n->val >= 3) {
            break;
        }
        // 配列への appendと区間和 sumは
        // 組み込みノードへ書き換えられる。メンバ名の位置は
        // メソッドとして出す
        if (sem_tok_matches(n->tok, n->name, n->len)) {
            sem_emit_tok(n->tok, ST_METHOD, 0);
        }
        break;
    case ND_LEN:
        // `.len` は ND_LEN へ書き換えられる。フィールドとして出す
        sem_emit_tok(n->tok, ST_PROPERTY, 0);
        break;
    case ND_MINMAX:
        if (sem_tok_matches(n->tok, n->name, n->len)) {
            sem_emit_tok(n->tok, ST_FUNCTION, 0);
        }
        break;
    case ND_ASSIGN:
        // 束縛への型注釈 `x: 型 = ...`
        if (n->anno && n->left_child
                && (n->left_child->kind == ND_LVAR || n->left_child->kind == ND_GVAR)) {
            Token* t = n->left_child->tok;
            if (t && sem_tok_is_sym(t->next, ":")) {
                sem_walk_type_span(t->next->next, ctx && ctx->func ? ctx->func->klass : NULL);
            }
        }
        break;
    default:
        break;
    }
    sem_walk_chain(n->left_child, ctx);
    sem_walk_chain(n->right_child, ctx);
    sem_walk_chain(n->cond, ctx);
    sem_walk_chain(n->then, ctx);
    sem_walk_chain(n->els, ctx);
    sem_walk_chain(n->init, ctx);
    sem_walk_chain(n->inc, ctx);
    sem_walk_chain(n->body, ctx);
    sem_walk_chain(n->args, ctx);
    sem_walk_chain(n->drop_frees, ctx);
    sem_walk_chain(n->proj_key, ctx);
    sem_walk_chain(n->reresolve, ctx);
    sem_depth--;
}

static void sem_collect_uses(Function* user_prog) {
    sem_budget = 4000000;
    for (Function* f = user_prog; f; f = f->next) {
        SemCtx ctx = { f, NULL };
        sem_walk_chain(f->body, &ctx);
    }
}

// 型検査前の形でしか残らない融合対象の呼び出しを先に拾う。
// 内包表記の直後の .sum() / .len() / .min() / .max() は、型検査の
// 融合で呼び出しノードごと蓄積ブロックへ置き換わり、
// メンバ名のトークンは合成ノードへ位置として借用されるだけになる
// ため、型検査後の木からは拾えない。融合しない形（クラス要素の
// sum 等）では型検査後の走査も同じトークンを出すので、重複は
// 最終段の除去で落ちる
static int sem_pre_depth;

static void sem_pre_walk(Node* n) {
    if (!n || sem_pre_depth >= SEM_MAX_DEPTH) {
        return;
    }
    sem_pre_depth++;
    for (Node* c = n; c; c = c->next) {
        if ((c->kind == ND_MCALL || c->kind == ND_MEMBER)
                && c->left_child && c->left_child->kind == ND_COMPREHENSION
                && sem_tok_matches(c->tok, c->name, c->len)) {
            if (c->kind == ND_MCALL
                    && (sem_name_is(c->name, c->len, "sum") || sem_name_is(c->name, c->len, "len")
                        || sem_name_is(c->name, c->len, "min") || sem_name_is(c->name, c->len, "max"))) {
                sem_emit_tok(c->tok, ST_METHOD, 0);
            } else if (c->kind == ND_MEMBER && sem_name_is(c->name, c->len, "len")) {
                sem_emit_tok(c->tok, ST_PROPERTY, 0);
            }
        }
        if (c->kind == ND_LAMBDA && c->func) {
            sem_pre_walk(c->func->body);
        }
        sem_pre_walk(c->left_child);
        sem_pre_walk(c->right_child);
        sem_pre_walk(c->cond);
        sem_pre_walk(c->then);
        sem_pre_walk(c->els);
        sem_pre_walk(c->init);
        sem_pre_walk(c->inc);
        sem_pre_walk(c->body);
        sem_pre_walk(c->args);
        sem_pre_walk(c->drop_frees);
        sem_pre_walk(c->proj_key);
        sem_pre_walk(c->reresolve);
    }
    sem_pre_depth--;
}

static void sem_collect_pre(Function* user_prog) {
    for (Function* f = user_prog; f; f = f->next) {
        sem_pre_depth = 0;
        sem_pre_walk(f->body);
    }
}

// ソートし、重複（同じ範囲）と重なりを取り除く。LSP は重なる
// トークンを許さない
static int sem_raw_cmp(const void* a, const void* b) {
    const SemRaw* x = a;
    const SemRaw* y = b;
    if (x->offset != y->offset) {
        return x->offset < y->offset ? -1 : 1;
    }
    if (x->len != y->len) {
        return x->len < y->len ? -1 : 1;
    }
    if (x->type != y->type) {
        return x->type - y->type;
    }
    return x->mods - y->mods;
}

static void sem_finalize(void) {
    if (sem_raw_count > 1) {
        qsort(sem_raws, (size_t)sem_raw_count, sizeof(SemRaw), sem_raw_cmp);
    }
    long w = 0;
    long prev_end = -1;
    for (long i = 0; i < sem_raw_count; i++) {
        SemRaw* r = &sem_raws[i];
        if (r->offset < prev_end) {
            continue;
        }
        sem_raws[w++] = *r;
        prev_end = r->offset + r->len;
    }
    sem_raw_count = w;
}

// 子から親へ渡す固定長レコード
typedef struct {
    int64_t offset;
    int64_t len;
    int32_t type;
    int32_t mods;
} SemWire;

// 子プロセス側: 診断の run_check_child と同じ流儀でパイプラインを
// 回し、意味トークンの素データをパイプへ書いて _exit する
static void run_semantic_child(const char* text, int out_fd, int is_prelude) {
    int devnull = open("/dev/null", O_WRONLY);
    if (devnull >= 0) {
        dup2(devnull, STDOUT_FILENO);
        dup2(devnull, STDERR_FILENO);
    }
    char* copy = strdup(text);
    sem_src = copy;
    sem_src_len = (long)strlen(copy);
    sem_scan_comments(copy, sem_src_len);
    if (setjmp(*error_capture_begin()) == 0) {
        Function* prog = NULL;
        if (!is_prelude) {
            char prelude_path[4096];
            spell_prelude_path(prelude_path, sizeof(prelude_path));
            prog = load_program_prelude(prelude_path);
        }
        Function* user_prog = load_program_text(copy, (char*)"spell-lsp");
        if (prog) {
            Function* tail = prog;
            while (tail->next) {
                tail = tail->next;
            }
            tail->next = user_prog;
        } else {
            prog = user_prog;
        }
        desugar(prog);
        // 定義位置は型検査なしで拾える。型エラーで打ち切られても残る
        sem_collect_defs(user_prog);
        // 融合で消える呼び出しは、型検査前の形のうちに拾う
        sem_collect_pre(user_prog);
        error_capture_set_continue(true);
        typecheck(prog);
        error_capture_set_continue(false);
        sem_collect_uses(user_prog);
    }
    error_capture_end();
    sem_finalize();
    int64_t count = sem_raw_count;
    const char* p = (const char*)&count;
    long left = (long)sizeof(count);
    while (left > 0) {
        ssize_t n = write(out_fd, p, (size_t)left);
        if (n <= 0) {
            break;
        }
        p += n;
        left -= n;
    }
    for (long i = 0; i < sem_raw_count; i++) {
        SemWire w;
        w.offset = sem_raws[i].offset;
        w.len = sem_raws[i].len;
        w.type = sem_raws[i].type;
        w.mods = sem_raws[i].mods;
        const char* q = (const char*)&w;
        long l = (long)sizeof(w);
        while (l > 0) {
            ssize_t n = write(out_fd, q, (size_t)l);
            if (n <= 0) {
                break;
            }
            q += n;
            l -= n;
        }
    }
    _exit(0);
}

// バイト範囲 [start, end) の列幅を、交渉したエンコーディング単位で数える
static long sem_col_units(const char* text, long start, long end, bool utf16) {
    if (!utf16) {
        // UTF-8 の位置はバイト単位（文字数ではない）
        return end - start;
    }
    long units = 0;
    long i = start;
    while (i < end) {
        long step = utf8_len_at(text, i);
        if (i + step > end) {
            step = end - i;
        }
        if (step <= 0) {
            step = 1;
        }
        // BMP 外の文字は UTF-16 ではサロゲートペアで2単位
        units += (step == 4) ? 2 : 1;
        i += step;
    }
    return units;
}

void lsp_check_variable_diagnostics(Function* user_prog, const char* text, bool is_prelude) {
    sem_src = text;
    sem_src_len = (long)strlen(text);
    // 捕捉の照合に使う引数名を既存の定義走査で控える。
    sem_collect_defs(user_prog);
    lsp_collect_variable_diagnostics(user_prog, text, is_prelude,
                                     sem_params_find, sem_walk_lambda_def);
}

// textDocument/semanticTokens/full の result JSON を作る（malloc 済み）
char* lsp_semantic_tokens_result(const char* text, int is_prelude, bool client_prefers_utf8) {
    Buf b = {0};
    buf_adds(&b, "{\"data\":[");
    if (text) {
        int fds[2];
        if (pipe(fds) == 0) {
            pid_t pid = fork();
            if (pid == 0) {
                close(fds[0]);
                run_semantic_child(text, fds[1], is_prelude);
                _exit(1);
            }
            if (pid > 0) {
                close(fds[1]);
                // EOF まで読む（子は書きながら進むので詰まらない）。
                // レコードは可変長なので、完全な分だけを使う
                char* raw = NULL;
                long raw_len = 0, raw_cap = 0;
                char chunk[16384];
                ssize_t n;
                while ((n = read(fds[0], chunk, sizeof(chunk))) > 0) {
                    if (raw_len + n > raw_cap) {
                        raw_cap = (raw_len + n) * 2 + 64;
                        raw = realloc(raw, (size_t)raw_cap);
                    }
                    memcpy(raw + raw_len, chunk, (size_t)n);
                    raw_len += n;
                }
                close(fds[0]);
                int status;
                while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
                    // シグナルで中断されたら待ち直す
                }
                long count = 0;
                if (raw && raw_len >= (long)sizeof(int64_t)) {
                    int64_t c;
                    memcpy(&c, raw, sizeof(c));
                    long avail = (raw_len - (long)sizeof(int64_t)) / (long)sizeof(SemWire);
                    count = c < avail ? (long)c : avail;
                    if (count < 0) {
                        count = 0;
                    }
                }
                long text_len = (long)strlen(text);
                bool utf16 = !client_prefers_utf8;
                long cur = 0;
                long line = 0;
                long line_start = 0;
                long prev_line = 0, prev_char = 0;
                bool first = true;
                for (long i = 0; i < count; i++) {
                    SemWire w;
                    memcpy(&w, raw + sizeof(int64_t) + (size_t)i * sizeof(SemWire), sizeof(w));
                    if (w.offset < 0 || w.len <= 0 || w.offset + w.len > text_len) {
                        continue;
                    }
                    while (cur < w.offset) {
                        if (text[cur] == '\n') {
                            line++;
                            line_start = cur + 1;
                        }
                        cur++;
                    }
                    long start_char = sem_col_units(text, line_start, w.offset, utf16);
                    long tok_len = sem_col_units(text, w.offset, w.offset + w.len, utf16);
                    long dline = line - prev_line;
                    long dchar = (dline == 0) ? start_char - prev_char : start_char;
                    if (!first) {
                        buf_adds(&b, ",");
                    }
                    first = false;
                    buf_addf(&b, "%ld,%ld,%ld,%d,%d", dline, dchar, tok_len, (int)w.type, (int)w.mods);
                    prev_line = line;
                    prev_char = start_char;
                }
                free(raw);
            } else {
                close(fds[0]);
                close(fds[1]);
            }
        }
    }
    buf_adds(&b, "]}");
    if (!b.data) {
        return strdup("{\"data\":[]}");
    }
    return b.data;
}
