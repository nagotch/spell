// シンボル表とホバー。解析用の子が、型検査後の AST から識別子の出現ごとの
// 範囲と表示テキスト（markdown）を作り（lsp_symbols_emit）、親はカーソル位置を
// 引くだけでホバーに答える（lsp_hover_lookup）。
#define _POSIX_C_SOURCE 200809L
#include "lsp_internal.h"
#include "lsp_builtins.h"
#include <stdint.h>

// ===== 表示の部品 =====

const char* lsp_type_name(Type* type) {
    if (!type || type->kind == TY_UNKNOWN || type->kind == TY_VOID) return NULL;
    return type_text(type);
}

static const Class* origin_class(const Class* k) {
    return k && k->origin ? k->origin : k;
}

const char* lsp_type_owner(Type* type, char* buf, size_t size) {
    if (!type) return NULL;
    switch (type->kind) {
    case TY_ARRAY: return "array";
    case TY_INT: return "int";
    case TY_CLASS: {
        const Class* k = origin_class(type->klass);
        if (!k) return NULL;
        snprintf(buf, size, "%.*s", k->len, k->name);
        return buf;
    }
    default: return NULL;
    }
}

void lsp_print_signature(FILE* out, const Function* fn, int flags, const char* name, int name_len) {
    fputs("def ", out);
    if (fn->klass && (flags & LSP_SIG_OWNER)) {
        // 配列の高階メソッドを持つ内部クラスは、配列として見せる
        if (fn->klass->len == 11 && !memcmp(fn->klass->name, "__array_ext", 11)) fputs("array.", out);
        else fprintf(out, "%.*s.", fn->klass->len, fn->klass->name);
    }
    fprintf(out, "%.*s(", name ? name_len : fn->len, name ? name : fn->name);
    bool first = true;
    for (int i = 0; i < fn->nparams && i < MAX_PARAMS; i++) {
        bool self = i == 0 && fn->klass;
        if (self && !(flags & (LSP_SIG_SELF | LSP_SIG_SELF_SHORT))) continue;
        if (!first) fputs(", ", out);
        first = false;
        if (fn->param_borrow[i] == BORROW_RO) fputs("ro ", out);
        if (fn->param_borrow[i] == BORROW_RW) fputs("rw ", out);
        Token* param = fn->param_tokens[i];
        const char* type = self && (flags & LSP_SIG_SELF_SHORT) ? NULL : lsp_type_name(fn->param_types[i]);
        if (param) {
            fprintf(out, "%.*s", param->len, param->str);
            if (type) fprintf(out, ": %s", type);
        } else {
            fputs(type ? type : "_", out);
        }
    }
    fputc(')', out);
    // `__init__` の戻り値は spell では書かない
    const char* ret = lsp_type_name(fn->return_type);
    if (ret && !(fn->len == 8 && !memcmp(fn->name, "__init__", 8))) fprintf(out, " -> %s", ret);
}

// 組み込みの説明表を引く。owner が "" なら関数・クラスなど
static const LspBuiltin* builtin_find(const char* owner, const char* name, int len, long from) {
    for (long i = from; i < LSP_BUILTIN_COUNT; i++) {
        const LspBuiltin* b = &lsp_builtins[i];
        if (!strcmp(b->owner, owner) && (int)strlen(b->name) == len && !memcmp(b->name, name, (size_t)len)) {
            return b;
        }
    }
    return NULL;
}

// (owner, name) の署名（複数あれば全部）と説明を書く。無ければ false
static bool print_builtin(FILE* out, const char* owner, const char* name, int len) {
    const LspBuiltin* first = builtin_find(owner, name, len, 0);
    if (!first) return false;
    fputs("```spell\n", out);
    for (const LspBuiltin* b = first; b; b = builtin_find(owner, name, len, b - lsp_builtins + 1)) {
        if (*owner && strcmp(b->name, "__init__")) fprintf(out, "%s%s.", strchr(b->signature, '(') ? "def " : "", owner);
        fprintf(out, "%s\n", b->signature);
    }
    fputs("```", out);
    const char* last = "";
    for (const LspBuiltin* b = first; b; b = builtin_find(owner, name, len, b - lsp_builtins + 1)) {
        if (!strcmp(last, b->doc)) continue;
        fprintf(out, "\n\n%s", b->doc);
        last = b->doc;
    }
    return true;
}

// ===== シンボル表の収集（子プロセス側） =====

static const char* sym_text; // 利用者の文書（子側の copy）
static long sym_text_len;

static LspSymbol* syms;
static long sym_count;
static long sym_cap;
static char* covered; // バイト位置にシンボルがあるか

// 表示テキスト。同じ内容は 1 つにまとめ、出現側は番号で指す
typedef struct {
    Function* func; // 計算量を追記する関数。無ければ NULL
    char* data;
} TextEntry;
static TextEntry* texts;
static long text_count;
static long text_cap;
static PtrMap text_of_func;  // Function* → 番号 + 1
static PtrMap text_of_class; // Class* → 番号 + 1
static int sym_fd;

static bool ptr_in_text(const char* p) {
    uintptr_t base = (uintptr_t)sym_text, pos = (uintptr_t)p;
    return pos >= base && pos < base + (uintptr_t)sym_text_len;
}

// トークンが利用者の文書内の識別子なら、その開始位置を返す。違えば -1
static long token_offset(const Token* t) {
    if (!t || t->kind != TK_IDENT || !ptr_in_text(t->str)) return -1;
    return (long)((uintptr_t)t->str - (uintptr_t)sym_text);
}

static void add_symbol(long start, long len, long text_id) {
    if (start < 0 || text_id < 0 || covered[start]) return;
    covered[start] = 1;
    if (sym_count == sym_cap) {
        sym_cap = sym_cap ? sym_cap * 2 : 256;
        syms = realloc(syms, (size_t)sym_cap * sizeof(LspSymbol));
    }
    syms[sym_count].start = start;
    syms[sym_count].end = start + len;
    syms[sym_count].text = text_id;
    sym_count++;
}

// 表示テキストを 1 つ書き出して番号を返す。data は取り込む（呼び出し側は解放しない）
static long emit_text(Function* func, char* data) {
    if (!func) {
        for (long i = 0; i < text_count; i++) {
            if (!texts[i].func && !strcmp(texts[i].data, data)) {
                free(data);
                return i;
            }
        }
    }
    if (text_count == text_cap) {
        text_cap = text_cap ? text_cap * 2 : 64;
        texts = realloc(texts, (size_t)text_cap * sizeof(TextEntry));
    }
    texts[text_count].func = func;
    texts[text_count].data = data;
    lsp_write_section(sym_fd, LSP_SEC_TEXT, data, (long)strlen(data));
    return text_count++;
}

// 組み込みの説明を表示テキストにする。表に無ければ -1
static long builtin_text(const char* owner, const char* name, int len) {
    char* data = NULL;
    size_t size = 0;
    FILE* out = open_memstream(&data, &size);
    bool found = print_builtin(out, owner, name, len);
    fclose(out);
    if (!found) {
        free(data);
        return -1;
    }
    return emit_text(NULL, data);
}

static long function_text(Function* fn) {
    long id = (long)(intptr_t)ptr_map_get(&text_of_func, fn);
    if (id) return id - 1;
    char* data = NULL;
    size_t len = 0;
    FILE* out = open_memstream(&data, &len);
    fputs("```spell\n", out);
    lsp_print_signature(out, fn, LSP_SIG_OWNER | LSP_SIG_SELF, NULL, 0);
    fputs("\n```", out);
    if (fn->attr_doc && *fn->attr_doc) {
        fprintf(out, "\n\n%s", fn->attr_doc);
    } else if (fn->from_prelude) {
        char owner[128] = "";
        if (fn->klass) {
            const Class* k = origin_class(fn->klass);
            snprintf(owner, sizeof(owner), "%.*s", k->len, k->name);
        }
        const LspBuiltin* b = builtin_find(owner, fn->name, fn->len, 0);
        if (b) fprintf(out, "\n\n%s", b->doc);
    }
    fclose(out);
    id = emit_text(fn, data);
    ptr_map_put(&text_of_func, fn, (void*)(intptr_t)(id + 1));
    return id;
}

static bool user_class(const Class* k) {
    return k && k->decl_tok && ptr_in_text(k->decl_tok->str);
}

#define SUMMARY_MAX_LINES 24

// 利用者のクラスのメソッドは、収集対象の関数の並びから拾う
static Function* sym_user;

static long class_text(Class* klass, const char* written, int written_len) {
    Class* k = (Class*)origin_class(klass);
    if (!k) return -1;
    if (!user_class(k)) {
        // 組み込み・標準ライブラリのクラス。書いた名前（別名）の説明を優先する
        const char* name = written;
        int len = written_len;
        if (!name || !builtin_find("", name, len, 0)) {
            name = k->name;
            len = k->len;
        }
        char* data = NULL;
        size_t size = 0;
        FILE* out = open_memstream(&data, &size);
        if (!print_builtin(out, "", name, len)) {
            fprintf(out, "```spell\nclass %.*s\n```", k->len, k->name);
        }
        char owner[128];
        snprintf(owner, sizeof(owner), "%.*s", k->len, k->name);
        const char* last = "";
        bool any = false;
        for (long i = 0; i < LSP_BUILTIN_COUNT; i++) {
            const LspBuiltin* b = &lsp_builtins[i];
            if (strcmp(b->owner, owner) || b->name[0] == '_' || !strcmp(b->name, last)) continue;
            fprintf(out, "%s`%s`", any ? ", " : "\n\nメソッド: ", b->name);
            any = true;
            last = b->name;
        }
        fclose(out);
        return emit_text(NULL, data);
    }
    long id = (long)(intptr_t)ptr_map_get(&text_of_class, k);
    if (id) return id - 1;
    char* data = NULL;
    size_t size = 0;
    FILE* out = open_memstream(&data, &size);
    fprintf(out, "```spell\nclass %.*s\n", k->len, k->name);
    int lines = 0;
    // Field の並びは宣言順とは限らないので、本文の位置順に並べる
    uintptr_t last = 0;
    while (lines < SUMMARY_MAX_LINES) {
        const Field* next = NULL;
        for (const Field* f = k->fields; f; f = f->next) {
            if ((uintptr_t)f->name > last && (!next || (uintptr_t)f->name < (uintptr_t)next->name)) {
                next = f;
            }
        }
        if (!next) break;
        last = (uintptr_t)next->name;
        const char* type = lsp_type_name(next->type);
        fprintf(out, "    %s%.*s%s%s\n", next->is_private ? "private " : "", next->len, next->name,
                type ? ": " : "", type ? type : "");
        lines++;
    }
    for (Function* fn = sym_user; fn && lines < SUMMARY_MAX_LINES; fn = fn->next) {
        if (fn->klass != k || fn->is_auto_method || !fn->name_tok || !ptr_in_text(fn->name_tok->str)) continue;
        fputs("    ", out);
        lsp_print_signature(out, fn, 0, NULL, 0);
        fputc('\n', out);
        lines++;
    }
    if (lines >= SUMMARY_MAX_LINES) fputs("    # …\n", out);
    fputs("```", out);
    fclose(out);
    id = emit_text(NULL, data);
    ptr_map_put(&text_of_class, k, (void*)(intptr_t)(id + 1));
    return id;
}

static long field_text(Class* klass, const Field* f) {
    char* data = NULL;
    size_t size = 0;
    FILE* out = open_memstream(&data, &size);
    const char* type = lsp_type_name(f->type);
    fprintf(out, "```spell\n%.*s%s%s\n```\n\n%.*s の%sフィールド", f->len, f->name,
            type ? ": " : "", type ? type : "", klass->len, klass->name, f->is_private ? " private " : "");
    fclose(out);
    return emit_text(NULL, data);
}

// 型検査が書き換えた呼び出し（print → __println、引数の __str__ 化など）は
// 綴りが違うので出さない
static void add_function_symbol(const Token* tok, Function* fn) {
    long start = token_offset(tok);
    fn = lsp_written_method(fn);
    if (start < 0 || !fn || fn->len != tok->len || memcmp(fn->name, tok->str, (size_t)tok->len)) return;
    add_symbol(start, tok->len, function_text(fn));
}

// `x.popcount` / `x.ctz` は型検査が単項演算（popcnt / bsf）へ書き換えるため、
// ノードに func が残らない。メンバ名から prelude の int のメソッドを引き直す
static Function* bit_intrinsic_method(const Node* n) {
    bool unary = n->kind == ND_UNARY && (n->op.unop == OP_POPCOUNT || n->op.unop == OP_CTZ);
    // `x.bit(i)` は `(x >> i & 1) == 1` へ書き換わる（メンバ名だけが残る）
    bool bit = n->kind == ND_BINOP && n->op.binop == OP_EQ && n->len == 3 && n->name
        && !memcmp(n->name, "bit", 3);
    if ((!unary && !bit) || !n->name) {
        return NULL;
    }
    Class* int_class = find_class_by_lang("int");
    for (Function* fn = fn_index_bucket(n->name, n->len); int_class && fn; fn = fn->name_next) {
        if (fn->klass == int_class && fn->len == n->len && !memcmp(fn->name, n->name, (size_t)n->len)) {
            return fn;
        }
    }
    return NULL;
}

// ---- 変数 ----

// 変数の出現 1 件。型は同じ変数の別の出現から補う
typedef struct {
    long start;
    int len;
    const Function* func; // ローカルの持ち主。グローバルは NULL
    int offset;           // ローカルのスロット
    Type* type;
    int borrow;           // 引数なら BORROW_*
} VarUse;

static VarUse* var_uses;
static long var_count;
static long var_cap;

static void add_var(const Token* tok, const Function* func, int offset, Type* type, int borrow) {
    long start = token_offset(tok);
    if (start < 0) return;
    if (var_count == var_cap) {
        var_cap = var_cap ? var_cap * 2 : 256;
        var_uses = realloc(var_uses, (size_t)var_cap * sizeof(VarUse));
    }
    VarUse v = { start, tok->len, func, offset, lsp_type_name(type) ? type : NULL, borrow };
    var_uses[var_count++] = v;
}

static void add_params(const Function* fn) {
    for (int i = 0; i < fn->nparams && i < MAX_PARAMS; i++) {
        add_var(fn->param_tokens[i], fn, layout_param_offset(i), fn->param_types[i], fn->param_borrow[i]);
    }
}

static void add_var_node(const Node* n, const Function* fn) {
    // 型検査が合成するノードは、位置のためにトークンを借りるだけで name が違う
    if (!n->tok || !n->name || n->name != n->tok->str || n->len != n->tok->len) return;
    if (n->kind == ND_GVAR) {
        add_var(n->tok, NULL, 0, n->type, 0);
        return;
    }
    int borrow = 0;
    if (n->kind == ND_LVAR) {
        for (int i = 0; i < fn->nparams && i < MAX_PARAMS; i++) {
            if (n->offset == layout_param_offset(i)) borrow = fn->param_borrow[i];
        }
        add_var(n->tok, fn, n->offset, n->type, borrow);
    } else {
        add_var(n->tok, fn, -1, n->type, 0);
    }
}

static bool same_var(const VarUse* a, const VarUse* b) {
    if (a->func != b->func) return false;
    if (a->func && a->offset >= 0 && b->offset >= 0) return a->offset == b->offset;
    return a->len == b->len && !memcmp(sym_text + a->start, sym_text + b->start, (size_t)a->len);
}

static int var_cmp(const void* a, const void* b) {
    const VarUse* x = a;
    const VarUse* y = b;
    return x->start < y->start ? -1 : x->start > y->start;
}

static void emit_vars(void) {
    // 型の分からない出現は、同じ変数の別の出現の型を使う
    for (long i = 0; i < var_count; i++) {
        for (long j = 0; !var_uses[i].type && j < var_count; j++) {
            if (var_uses[j].type && same_var(&var_uses[i], &var_uses[j])) {
                var_uses[i].type = var_uses[j].type;
            }
        }
    }
    if (var_count) qsort(var_uses, (size_t)var_count, sizeof(VarUse), var_cmp);
    for (long i = 0; i < var_count;) {
        long start = var_uses[i].start;
        const VarUse* v = &var_uses[i];
        // 注釈の無い引数を持つ関数は呼び出しの型ごとに実体化され、
        // 同じ位置が複数の型を持つことがある
        char* type = NULL;
        bool mixed = false;
        int borrow = 0;
        for (; i < var_count && var_uses[i].start == start; i++) {
            if (var_uses[i].borrow) borrow = var_uses[i].borrow;
            const char* t = var_uses[i].type ? lsp_type_name(var_uses[i].type) : NULL;
            if (!t) continue;
            if (!type) type = strdup(t);
            else if (strcmp(type, t)) mixed = true;
        }
        char* data = NULL;
        size_t size = 0;
        FILE* out = open_memstream(&data, &size);
        fprintf(out, "```spell\n%s%.*s", borrow == BORROW_RO ? "ro " : borrow == BORROW_RW ? "rw " : "",
                v->len, sym_text + start);
        if (type && !mixed) fprintf(out, ": %s", type);
        fputs("\n```", out);
        if (mixed) fputs("\n\n型は呼び出しごとに異なります", out);
        fclose(out);
        free(type);
        add_symbol(start, v->len, emit_text(NULL, data));
    }
}

// ---- AST の走査 ----

static unsigned walk_budget;

static void walk_symbols(Node* list, const Function* fn, unsigned depth) {
    if (depth >= 128) return;
    for (Node* n = list; n && walk_budget; n = n->next) {
        --walk_budget;
        long start = token_offset(n->tok);
        if (n->kind == ND_FUNCALL || n->kind == ND_MCALL || n->kind == ND_MEMBER
                || n->kind == ND_FUNCREF) {
            if (n->kind == ND_FUNCALL && n->klass && start >= 0) {
                add_symbol(start, n->tok->len, class_text(n->klass, n->tok->str, n->tok->len));
            }
            add_function_symbol(n->tok, n->func);
            if (n->kind == ND_MEMBER && !n->func && n->klass && start >= 0) {
                for (const Field* f = n->klass->fields; f; f = f->next) {
                    if (f->len == n->tok->len && !memcmp(f->name, n->tok->str, (size_t)f->len)) {
                        add_symbol(start, n->tok->len, field_text(n->klass, f));
                        break;
                    }
                }
            }
        } else if (n->kind == ND_VCALL) {
            add_function_symbol(n->tok, n->vcall_target);
        } else if (n->kind == ND_UNARY || n->kind == ND_BINOP) {
            add_function_symbol(n->tok, bit_intrinsic_method(n));
        } else if (n->kind == ND_LAMBDA && n->func) {
            add_params(n->func);
            // 単一引数の `x => ...` は、ノードのトークンが引数名
            if (n->func->nparams == 1 && !n->func->is_placeholder) {
                add_var(n->tok, n->func, layout_param_offset(0), n->func->param_types[0], 0);
            }
            walk_symbols(n->func->body, n->func, depth + 1);
        } else if (n->kind == ND_LVAR || n->kind == ND_GVAR || n->kind == ND_CAPVAR) {
            add_var_node(n, fn);
        } else if ((n->kind == ND_LEN || n->kind == ND_APPEND || n->kind == ND_RANGESUM)
                && start >= 0 && n->left_child) {
            // 組み込みノードへ書き換わったメンバは、受け手の型で説明を引く
            char buf[128];
            // 配列と int の名前は buf へ書かれないので、戻り値を使う
            const char* owner = lsp_type_owner(n->left_child->type, buf, sizeof(buf));
            if (owner) {
                add_symbol(start, n->tok->len, builtin_text(owner, n->tok->str, n->tok->len));
            }
        }
        Node* children[] = {n->left_child, n->right_child, n->cond, n->then,
            n->els, n->init, n->inc, n->body,
            n->args == n->right_child ? NULL : n->args, n->named_args};
        for (size_t i = 0; i < sizeof(children) / sizeof(*children); i++) {
            walk_symbols(children[i], fn, depth + 1);
        }
    }
}

// クラス定義の中の名前（クラス名とフィールド）
static void add_class_definitions(void) {
    for (Class* k = spell_all_classes(); k; k = k->next) {
        if (!user_class(k)) continue;
        long start = token_offset(k->decl_tok);
        if (start >= 0) add_symbol(start, k->decl_tok->len, class_text(k, NULL, 0));
        for (const Field* f = k->fields; f; f = f->next) {
            if (ptr_in_text(f->name)) {
                add_symbol((long)((uintptr_t)f->name - (uintptr_t)sym_text), f->len, field_text(k, f));
            }
        }
    }
}

// 型注釈の中の型名・クラス名は、意味トークンから引く
static void add_type_symbols(const LspSemToken* tokens, long ntokens) {
    for (long i = 0; i < ntokens; i++) {
        const LspSemToken* t = &tokens[i];
        if ((t->type != ST_CLASS && t->type != ST_TYPE) || t->offset < 0
                || t->offset >= sym_text_len || covered[t->offset]) continue;
        char* name = (char*)sym_text + t->offset;
        int len = (int)t->len;
        long id;
        Type* alias = find_type_alias(name, len);
        Class* k = find_class(name, len);
        if (k) {
            id = class_text(k, name, len);
        } else if (alias && !builtin_find("", name, len, 0)) {
            char* data = NULL;
            size_t size = 0;
            FILE* out = open_memstream(&data, &size);
            fprintf(out, "```spell\ntype %.*s = %s\n```", len, name, type_text(alias));
            fclose(out);
            id = emit_text(NULL, data);
        } else {
            id = builtin_text("", name, len);
        }
        add_symbol((long)t->offset, len, id);
    }
}

// AST から引けなかった組み込み（融合や書き換えで呼び出しノードが消えたもの）は、
// 綴りから説明を引く。`.` の後はメソッド、後ろに `(` があれば関数
static void add_builtin_symbols(void) {
    char* code = calloc((size_t)sym_text_len + 1, 1);
    LspLexState st;
    lsp_lex(sym_text, sym_text_len, code, &st);
    for (long i = 0; i < sym_text_len;) {
        if (!code[i] || !(isalpha((unsigned char)sym_text[i]) || sym_text[i] == '_')) {
            i++;
            continue;
        }
        long start = i;
        while (i < sym_text_len && (isalnum((unsigned char)sym_text[i]) || sym_text[i] == '_')) i++;
        if (covered[start] || (start && isalnum((unsigned char)sym_text[start - 1]))) continue;
        const char* name = sym_text + start;
        int len = (int)(i - start);
        long prev = start;
        while (prev && sym_text[prev - 1] == ' ') prev--;
        long next = i;
        while (sym_text[next] == ' ') next++;
        long id = -1;
        if (prev && sym_text[prev - 1] == '.') {
            id = builtin_text("array", name, len);
            if (id < 0) id = builtin_text("str", name, len);
        } else if (sym_text[next] == '(') {
            id = builtin_text("", name, len);
        }
        add_symbol(start, len, id);
    }
    free(code);
}

// ---- 計算量 ----

// Function* → 要約の文字列。codeLens で見積もった関数は、ホバーで使い回す
static PtrMap summary_of_func;

// fn の計算量の報告。*summary に見出しの要約（`最悪 O(...)` など）を指させる
static char* complexity_report(Function* whole, Function* fn, const char** summary, long* summary_len) {
    char* report = NULL;
    size_t len = 0;
    FILE* out = open_memstream(&report, &len);
    report_complexity_to(out, whole, fn);
    fclose(out);
    // 2 行目が「名前（N行）  最悪 O(...)」
    char* line = report ? strchr(report, '\n') : NULL;
    char* found = line ? strstr(line + 1, "  ") : NULL;
    if (!found) {
        free(report);
        return NULL;
    }
    found += 2;
    char* end = strchr(found, '\n');
    *summary = found;
    *summary_len = end ? end - found : (long)strlen(found);
    return report;
}

// 利用者の関数のホバーに、計算量の 1 行要約を足す。内訳は長いので出さない
static void emit_complexity(Function* whole) {
    for (long i = 0; i < text_count; i++) {
        Function* fn = texts[i].func;
        if (!fn || fn->from_prelude || !fn->body) continue;
        const char* summary = ptr_map_get(&summary_of_func, fn);
        long len = summary ? (long)strlen(summary) : 0;
        char* report = summary ? NULL : complexity_report(whole, fn, &summary, &len);
        if (!summary) continue;
        Buf b = {0};
        int64_t id = i;
        buf_addn(&b, (const char*)&id, sizeof(id));
        buf_adds(&b, "\n\n計算量: ");
        buf_addn(&b, summary, len);
        lsp_write_section(sym_fd, LSP_SEC_APPEND, b.data, b.len);
        free(b.data);
        free(report);
    }
}

static bool checked(const Function* fn) {
    return fn->is_lambda ? fn->lambda_checked : fn->tc_done;
}

static void write_lens(long start, long len, const char* title, long title_len, const char* detail) {
    Buf b = {0};
    int64_t range[2] = { start, start + len };
    buf_addn(&b, (const char*)range, sizeof(range));
    buf_addn(&b, title, title_len);
    buf_addn(&b, "", 1);
    buf_adds(&b, detail);
    lsp_write_section(sym_fd, LSP_SEC_LENS, b.data, b.len);
    free(b.data);
}

// `def` ごとの codeLens（名前の範囲、要約、内訳）。汎用関数は本体を
// 型検査した実体で見積もる。呼ばれない汎用関数は型が決まらず、関数の
// 並びに残らないので、定義の意味トークンから拾う
static void emit_lenses(Function* whole, Function* user, const LspSemToken* tokens, long ntokens) {
    char* done = calloc((size_t)sym_text_len + 1, 1);
    for (Function* f = user; f; f = f->next) {
        if (f->from_prelude || f->is_auto_method || f->instance_of || !f->body || !f->name_tok
                || !ptr_in_text(f->name_tok->str)) continue;
        long start = (long)((uintptr_t)f->name_tok->str - (uintptr_t)sym_text);
        if (done[start]) continue;
        Function* target = f;
        for (Function* g = user; g && !checked(target); g = g->next) {
            if (g->instance_of == f && checked(g)) target = g;
        }
        // ローカル def の内部名（`__lambda_N`）は、書いた名前にして報告する
        char* name = target->name;
        int len = target->len;
        target->name = f->name_tok->str;
        target->len = f->name_tok->len;
        const char* summary;
        long summary_len;
        char* report = complexity_report(whole, target, &summary, &summary_len);
        target->name = name;
        target->len = len;
        if (!report) continue;
        done[start] = 1;
        ptr_map_put(&summary_of_func, target, strndup(summary, (size_t)summary_len));
        // `@@` の上の見積もりは 1 ケース分。ファイル全体の lens と区別する
        Buf title = {0};
        if (f->len == 16 && !memcmp(f->name, "__spell_testcase", 16)) buf_adds(&title, "ケースごと: ");
        buf_addn(&title, summary, summary_len);
        write_lens(start, f->name_tok->len, title.data, title.len, report);
        free(title.data);
        free(report);
    }
    const char* unknown = "計算量は未推定（呼び出しがなく引数の型が決まりません）";
    for (long i = 0; i < ntokens; i++) {
        const LspSemToken* t = &tokens[i];
        if ((t->type != ST_FUNCTION && t->type != ST_METHOD) || !(t->mods & SM_DECLARATION)
                || t->offset < 0 || t->offset + t->len > sym_text_len || done[t->offset]) continue;
        write_lens((long)t->offset, t->len, unknown, (long)strlen(unknown), unknown);
    }
    free(done);
}

// ---- ファイル全体の codeLens ----

static unsigned find_budget;

// list の中で、文書内を指すトークンの最も前の位置を *first に入れる
static void first_offset(const Node* list, long* first, unsigned depth) {
    if (depth >= 128) return;
    for (const Node* n = list; n && find_budget; n = n->next) {
        --find_budget;
        if (n->tok && ptr_in_text(n->tok->str)) {
            long at = (long)((uintptr_t)n->tok->str - (uintptr_t)sym_text);
            if (*first < 0 || at < *first) *first = at;
        }
        const Node* children[] = {n->left_child, n->right_child, n->cond, n->then,
            n->els, n->init, n->inc, n->body,
            n->args == n->right_child ? NULL : n->args, n->named_args};
        for (size_t i = 0; i < sizeof(children) / sizeof(*children); i++) {
            first_offset(children[i], first, depth + 1);
        }
    }
}

// この文書のトップレベル実行文のうち、最初のものがある位置。定義だけなら -1。
// トップレベル文は、`def main` の有無で main か __spell_init にまとまる
static long first_statement(Function* user) {
    long first = -1;
    find_budget = 100000;
    for (Function* f = user; f; f = f->next) {
        bool entry = (f->len == 4 && !memcmp(f->name, "main", 4))
            || (f->len == 12 && !memcmp(f->name, "__spell_init", 12));
        if (f->is_script && entry && f->body && f->body->kind == ND_BLOCK) {
            first_offset(f->body->body, &first, 0);
        }
    }
    return first;
}

// トップレベル実行文があれば、その最初の行にファイル全体の見積もりを出す
static void emit_file_lens(Function* whole, long at) {
    if (at < 0) return;
    char summary[1024] = "";
    char* report = NULL;
    size_t len = 0;
    FILE* out = open_memstream(&report, &len);
    fputs("ファイル全体の計算量（トップレベル文と、そこから呼ぶ関数）\n", out);
    report_program_complexity_to(out, whole, summary, sizeof(summary));
    fclose(out);
    if (*summary) {
        while (at && sym_text[at - 1] != '\n') at--;
        while (sym_text[at] == ' ' || sym_text[at] == '\t') at++;
        write_lens(at, utf8_seq_len(sym_text + at), summary, (long)strlen(summary), report);
    }
    free(report);
}

void lsp_symbols_emit(int fd, Function* whole, Function* user, const char* text,
                      const LspSemToken* tokens, long ntokens) {
    sym_fd = fd;
    sym_text = text;
    sym_text_len = (long)strlen(text);
    sym_user = user;
    covered = calloc((size_t)sym_text_len + 1, 1);
    walk_budget = 4000000;
    for (Function* f = user; f; f = f->next) {
        add_function_symbol(f->name_tok, f);
        if (f->name_tok && ptr_in_text(f->name_tok->str)) add_params(f);
        walk_symbols(f->body, f, 0);
    }
    add_class_definitions();
    emit_vars();
    add_type_symbols(tokens, ntokens);
    add_builtin_symbols();
    lsp_write_section(fd, LSP_SEC_SYMBOLS, syms, sym_count * (long)sizeof(LspSymbol));
    // 型エラーの残る AST の計算量見積もりで子が落ちても、署名と説明は
    // 返せるよう、最後に 1 関数ずつ書き足す
    emit_lenses(whole, user, tokens, ntokens);
    emit_complexity(whole);
    emit_file_lens(whole, first_statement(user));
}

// ===== ホバー（親プロセス側） =====

long lsp_pos_to_offset(const char* text, long line, long column, bool utf8) {
    if (!text || line < 0 || column < 0) return -1;
    long off = 0;
    for (long i = 0; i < line; i++) {
        while (text[off] && text[off] != '\n') off++;
        if (!text[off]) return -1;
        off++;
    }
    long units = 0;
    while (text[off] && text[off] != '\n' && units < column) {
        long step = utf8_seq_len(text + off);
        units += utf8 ? step : step == 4 ? 2 : 1;
        off += step;
    }
    return units == column ? off : -1;
}

const char* lsp_hover_lookup(const LspAnalysis* a, const char* text, long line, long column,
        bool utf8, long* start, long* end) {
    long off = lsp_pos_to_offset(text, line, column, utf8);
    if (off < 0) return NULL;
    for (long i = 0; i < a->nsymbols; i++) {
        const LspSymbol* s = &a->symbols[i];
        if (off >= s->start && off < s->end && s->text >= 0 && s->text < a->ntexts) {
            *start = s->start;
            *end = s->end;
            return a->texts[s->text];
        }
    }
    return NULL;
}
