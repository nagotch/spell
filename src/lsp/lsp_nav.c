// 識別子の表（解析用の子プロセス側）。識別子の出現ごとに解決先を控え、
// 定義ジャンプ・参照・改名・インレイヒントの元にする。
//
// 解決先は定義の位置で同一視する。ローカル変数は（関数, スロット）、
// グローバルは名前、関数・メソッド・フィールド・クラスは定義の名前の
// 本文上の位置（ジェネリクスの実体は同じ定義を指す）。
//
// 変数は型検査で書き換わる前の木から集める（束縛とスロットは構文解析が
// 決めている）。呼び出し・メンバの解決先は型検査の後の木から集める。
#define _POSIX_C_SOURCE 200809L
#define _XOPEN_SOURCE 700
#include "lsp_internal.h"
#include <limits.h>
#include <stdint.h>

#define NAV_MAX_DEPTH 200

typedef enum { KEY_LOCAL, KEY_GLOBAL, KEY_DEF } KeyKind;

typedef struct {
    KeyKind key;
    const void* owner; // KEY_LOCAL: 関数。KEY_DEF: 定義の名前の位置
    long slot;         // KEY_LOCAL: スロット
    const char* name;
    int len;
    LspDef def;
    char* type;  // 推論型。分からなければ NULL
    bool mixed;  // ジェネリクスの実体で型が違う
    bool param;  // 引数
} NavSym;

static const char* nav_text;
static long nav_len;
static bool nav_library; // 文書が prelude / 標準モジュール自身

static NavSym* syms;
static long nsyms, syms_cap;
static LspOcc* occs;
static long noccs, occs_cap;
static long* occ_at; // 位置 → 出現の番号 + 1
static unsigned nav_budget;

static LspHint* hints;
static long nhints, hints_cap;

// 型検査の前に見えた、名前だけの呼び出し。型検査の後で解決できなかった
// もの（呼ばれない汎用関数の本体など）を、名前が一意なら補う
typedef struct {
    const Token* tok;
} CallName;
static CallName* call_names;
static long ncall_names, call_names_cap;

static bool in_text(const char* p) {
    uintptr_t base = (uintptr_t)nav_text, pos = (uintptr_t)p;
    return pos >= base && pos < base + (uintptr_t)nav_len;
}

static long tok_offset(const Token* t) {
    if (!t || t->kind != TK_IDENT || !in_text(t->str)) return -1;
    return (long)((uintptr_t)t->str - (uintptr_t)nav_text);
}

// `_` とプレースホルダの `_1` は名前ではない
static bool throwaway(const char* name, int len) {
    if (len < 1 || name[0] != '_') return false;
    for (int i = 1; i < len; i++) {
        if (!isdigit((unsigned char)name[i])) return false;
    }
    return true;
}

static bool special_name(const char* name, int len) {
    return (len >= 2 && name[0] == '_' && name[1] == '_') || (len == 4 && !memcmp(name, "self", 4));
}

static long add_sym(KeyKind key, const void* owner, long slot, const char* name, int len, int kind) {
    for (long i = 0; i < nsyms; i++) {
        const NavSym* s = &syms[i];
        if (s->key != key) continue;
        if (key == KEY_GLOBAL ? (s->len == len && !memcmp(s->name, name, (size_t)len))
                              : (s->owner == owner && s->slot == slot)) {
            return i;
        }
    }
    if (nsyms == syms_cap) {
        syms_cap = syms_cap ? syms_cap * 2 : 128;
        syms = realloc(syms, (size_t)syms_cap * sizeof(NavSym));
    }
    NavSym s = {0};
    s.key = key;
    s.owner = owner;
    s.slot = slot;
    s.name = name;
    s.len = len;
    s.def.kind = kind;
    s.def.file = -1;
    s.def.def_start = -1;
    syms[nsyms] = s;
    return nsyms++;
}

static void add_occ(long start, long len, long sym, int flags) {
    if (start < 0 || sym < 0 || len <= 0 || start + len > nav_len) return;
    if (occ_at[start]) {
        LspOcc* o = &occs[occ_at[start] - 1];
        if (o->sym == sym) o->flags |= flags;
        return;
    }
    if (noccs == occs_cap) {
        occs_cap = occs_cap ? occs_cap * 2 : 512;
        occs = realloc(occs, (size_t)occs_cap * sizeof(LspOcc));
    }
    LspOcc o = { start, start + len, (int32_t)sym, flags };
    occs[noccs] = o;
    occ_at[start] = ++noccs;
}

// ===== 型検査の前: 束縛と変数 =====

typedef struct Scope Scope;
struct Scope {
    const Function* fn;
    const Scope* outer;
};

static bool user_print; // 利用者が print を定義している

static bool is_var_node(const Node* n) {
    return (n->kind == ND_LVAR || n->kind == ND_GVAR || n->kind == ND_CAPVAR)
        && n->tok && n->tok->kind == TK_IDENT && n->name == n->tok->str && n->len == n->tok->len;
}

// 再帰するローカル def は、本体では別のスロットで自分を呼ぶ。そのスロットは
// 外側の名前と同じ解決先にする
typedef struct {
    const Function* fn;
    int slot;
    long sym;
} SelfAlias;
static SelfAlias* self_aliases;
static long nself_aliases, self_aliases_cap;

static void add_self_alias(const Function* fn, int slot, long sym) {
    if (nself_aliases == self_aliases_cap) {
        self_aliases_cap = self_aliases_cap ? self_aliases_cap * 2 : 16;
        self_aliases = realloc(self_aliases, (size_t)self_aliases_cap * sizeof(SelfAlias));
    }
    SelfAlias a = { fn, slot, sym };
    self_aliases[nself_aliases++] = a;
}

static long local_sym(const Function* fn, int offset, const char* name, int len) {
    for (long i = 0; i < nself_aliases; i++) {
        if (self_aliases[i].fn == fn && self_aliases[i].slot == offset) return self_aliases[i].sym;
    }
    bool param = false;
    for (int i = 0; i < fn->nparams && i < MAX_PARAMS; i++) {
        param |= offset == layout_param_offset(i);
    }
    long id = add_sym(KEY_LOCAL, fn, offset, name, len, param ? LSP_SYM_PARAMETER : LSP_SYM_VARIABLE);
    syms[id].param |= param;
    return id;
}

static long global_sym(const char* name, int len) {
    return add_sym(KEY_GLOBAL, NULL, 0, name, len, LSP_SYM_VARIABLE);
}

// 捕捉の元をたどって、束縛している関数のローカルにする
static long capture_sym(const Scope* outer, const Capture* c) {
    while (outer && c) {
        if (!c->src_is_env) return local_sym(outer->fn, c->src_offset, c->name, c->len);
        c = c->src_cap;
        outer = outer->outer;
    }
    return -1;
}

static long var_sym(const Node* n, const Scope* s) {
    if (n->kind == ND_GVAR) return global_sym(n->name, n->len);
    if (n->kind == ND_LVAR) return local_sym(s->fn, n->offset, n->name, n->len);
    for (const Capture* c = s->fn->captures; c; c = c->next) {
        if (c->env_offset == n->offset && c->len == n->len && !memcmp(c->name, n->name, (size_t)n->len)) {
            return capture_sym(s->outer, c);
        }
    }
    return -1;
}

static long var_occ(const Node* n, const Scope* s, int flags) {
    if (!n || !is_var_node(n)) return -1;
    long start = tok_offset(n->tok);
    if (start < 0 || throwaway(n->name, n->len) || find_any_enum_variant(n->name, n->len, NULL)) return -1;
    long id = var_sym(n, s);
    add_occ(start, n->len, id, flags);
    return id;
}

// 代入先。分解の並びは葉まで、添字やメンバは根の変数への書き込みにする
static void bind_target(const Node* t, const Scope* s, int flags) {
    for (unsigned depth = 0; t && depth < NAV_MAX_DEPTH; depth++) {
        if (t->kind == ND_TGROUP) {
            for (const Node* c = t->body; c; c = c->next) bind_target(c, s, flags);
            return;
        }
        if (is_var_node(t)) {
            var_occ(t, s, flags);
            return;
        }
        flags &= ~LSP_OCC_DECL;
        t = t->left_child;
    }
}

static void param_occ(const Function* fn, int i, const Token* tok) {
    long start = tok_offset(tok);
    if (start < 0 || throwaway(tok->str, tok->len)) return;
    long id = local_sym(fn, layout_param_offset(i), tok->str, tok->len);
    add_occ(start, tok->len, id, LSP_OCC_DECL);
}

static void params_occ(const Function* fn) {
    for (int i = 0; i < fn->nparams && i < MAX_PARAMS; i++) {
        param_occ(fn, i, fn->param_tokens[i]);
    }
}

static bool is_symbol(const Token* t, const char* s) {
    return t && t->kind == TK_SYMBOL && t->len == (int)strlen(s) && !memcmp(t->str, s, (size_t)t->len);
}

static bool written_as_def(const Function* fn) {
    return fn && fn->name_tok && in_text(fn->name_tok->str) && fn->name_tok->prev
        && fn->name_tok->prev->kind == TK_KEYWORD && fn->name_tok->prev->keyword == KW_DEF;
}

// 本体の先頭の `rw 名前, ...` は木に残らないので、トークンから拾う
static void rw_decl_occs(const Scope* s) {
    const Function* fn = s->fn;
    if (!written_as_def(fn)) return;
    int depth = 0;
    bool params_done = false;
    const Token* t = fn->name_tok->next;
    for (; t && t->kind != TK_EOF; t = t->next) {
        if (is_symbol(t, "(")) depth++;
        else if (is_symbol(t, ")")) params_done |= --depth == 0;
        else if (!depth && params_done && (is_symbol(t, ":") || is_symbol(t, "{"))) break;
    }
    t = t ? t->next : NULL;
    while (t && t->kind == TK_IDENT && t->len == 2 && !memcmp(t->str, "rw", 2)
            && t->next && t->next->kind == TK_IDENT && t->next->line == t->line) {
        for (t = t->next; t && t->kind == TK_IDENT; t = t->next) {
            const Capture* cap = NULL;
            for (const Capture* c = fn->captures; c && !cap; c = c->next) {
                if (c->by_ref && c->len == t->len && !memcmp(c->name, t->str, (size_t)t->len)) cap = c;
            }
            long id = cap ? capture_sym(s->outer, cap) : global_sym(t->str, t->len);
            add_occ(tok_offset(t), t->len, id, 0);
            t = t->next;
            if (!is_symbol(t, ",")) break;
        }
        while (is_symbol(t, ";")) t = t->next;
    }
}

static void note_call_name(const Token* tok) {
    if (ncall_names == call_names_cap) {
        call_names_cap = call_names_cap ? call_names_cap * 2 : 128;
        call_names = realloc(call_names, (size_t)call_names_cap * sizeof(CallName));
    }
    call_names[ncall_names++].tok = tok;
}

static void pre_walk(const Node* list, const Scope* s, unsigned depth) {
    if (depth >= NAV_MAX_DEPTH) return;
    for (const Node* n = list; n && nav_budget; n = n->next) {
        --nav_budget;
        switch (n->kind) {
        case ND_ASSIGN: {
            int flags = LSP_OCC_WRITE | (n->from_opassign ? 0 : LSP_OCC_DECL);
            bind_target(n->left_child, s, flags);
            // `def` で書いたローカル関数は、名前の束縛を関数として扱う
            const Node* value = n->right_child;
            if (value && value->kind == ND_LAMBDA && written_as_def(value->func)
                    && n->left_child && is_var_node(n->left_child)) {
                long id = var_occ(n->left_child, s, flags);
                if (id >= 0) {
                    syms[id].def.kind = LSP_SYM_FUNCTION;
                    if (value->func->local_def_self_offset) {
                        add_self_alias(value->func, value->func->local_def_self_offset, id);
                    }
                }
            }
            break;
        }
        case ND_MULTIASSIGN:
            for (const Node* t = n->body; t; t = t->next) bind_target(t, s, LSP_OCC_DECL | LSP_OCC_WRITE);
            break;
        case ND_FOR:
        case ND_COMPREHENSION:
            bind_target(n->left_child, s, LSP_OCC_DECL | LSP_OCC_WRITE);
            for (const Node* t = n->unpack_stmt ? n->unpack_stmt->body : NULL; t; t = t->next) {
                bind_target(t, s, LSP_OCC_DECL | LSP_OCC_WRITE);
            }
            break;
        case ND_ARROW_L:
        case ND_APPEND:
            bind_target(n->left_child, s, LSP_OCC_WRITE);
            break;
        case ND_ARROW_R:
            bind_target(n->right_child, s, LSP_OCC_DECL | LSP_OCC_WRITE);
            break;
        case ND_EXCHANGE:
            bind_target(n->left_child, s, LSP_OCC_WRITE);
            bind_target(n->right_child, s, LSP_OCC_WRITE);
            break;
        case ND_MATCH:
            for (const Node* arm = n->body; arm; arm = arm->next) {
                for (const Node* b = arm->args; b; b = b->next) var_occ(b, s, LSP_OCC_DECL);
            }
            break;
        case ND_LVAR:
        case ND_GVAR:
        case ND_CAPVAR:
            var_occ(n, s, 0);
            break;
        case ND_FUNCALL:
        case ND_FUNCREF:
            if (n->tok && tok_offset(n->tok) >= 0 && n->name && n->len == n->tok->len
                    && !memcmp(n->name, n->tok->str, (size_t)n->len)) {
                note_call_name(n->tok);
            }
            break;
        case ND_LAMBDA:
            if (n->func) {
                Scope inner = { n->func, s };
                params_occ(n->func);
                // 単一引数の `x => ...` は、ノードのトークンが引数名
                if (n->func->nparams == 1 && !n->func->is_placeholder && !written_as_def(n->func)
                        && n->tok && n->tok->kind == TK_IDENT) {
                    param_occ(n->func, 0, n->tok);
                }
                rw_decl_occs(&inner);
                pre_walk(n->func->body, &inner, depth + 1);
            }
            continue;
        default:
            break;
        }
        const Node* children[] = { n->left_child, n->right_child, n->cond, n->then, n->els,
            n->init, n->inc, n->body, n->args == n->right_child ? NULL : n->args };
        for (size_t i = 0; i < sizeof(children) / sizeof(*children); i++) {
            pre_walk(children[i], s, depth + 1);
        }
        for (const Node* a = n->named_args; a; a = a->next) {
            // 組み込み print の `sep=` などは、値だけが式
            bool option = !user_print && a->kind == ND_ASSIGN && a->left_child && is_var_node(a->left_child);
            const Node* value = option ? a->right_child : a;
            Node one = *value;
            one.next = NULL;
            pre_walk(&one, s, depth + 1);
        }
    }
}

void lsp_nav_collect_pre(Function* user_prog, const char* text, const LspDocInfo* info) {
    nav_text = text;
    nav_len = (long)strlen(text);
    nav_library = lsp_doc_is_library(info);
    occ_at = calloc((size_t)nav_len + 1, sizeof(long));
    nav_budget = 4000000;
    user_print = find_class("print", 5) != NULL;
    for (Function* f = user_prog; f; f = f->next) {
        user_print |= !f->klass && f->len == 5 && !memcmp(f->name, "print", 5);
    }
    for (Function* f = user_prog; f; f = f->next) {
        if (f->is_lambda) continue;
        Scope scope = { f, NULL };
        if (f->name_tok && in_text(f->name_tok->str)) params_occ(f);
        rw_decl_occs(&scope);
        pre_walk(f->body, &scope, 0);
    }
}

// ===== 型検査の後: 呼び出し・メンバ・型の解決 =====

static const Class* origin_class(const Class* k) {
    return k && k->origin ? k->origin : k;
}

static char** files;
static long nfiles;

// 本文の外にある定義 [p, p+len) のファイルと位置を def に書く
static void external_def(LspDef* def, const char* p, int len) {
    const char* text = NULL;
    const char* path = spell_source_of(p, &text);
    if (!path) return;
    char canon[PATH_MAX];
    if (realpath(path, canon)) path = canon;
    long at = (long)(p - text);
    long line = 0, line_start = 0;
    for (long i = 0; i < at; i++) {
        if (text[i] == '\n') {
            line++;
            line_start = i + 1;
        }
    }
    def->line = line;
    def->col8 = lsp_col_units(text, line_start, at, true);
    def->col16 = lsp_col_units(text, line_start, at, false);
    def->len8 = len;
    def->len16 = lsp_col_units(text, at, at + len, false);
    for (long i = 0; i < nfiles; i++) {
        if (!strcmp(files[i], path)) {
            def->file = (int32_t)i;
            return;
        }
    }
    files = realloc(files, (size_t)(nfiles + 1) * sizeof(char*));
    files[nfiles] = strdup(path);
    def->file = (int32_t)nfiles++;
}

// 定義の名前 [p, p+len) で決まる解決先
static long def_sym(const char* p, const char* name, int len, int kind, bool library) {
    long before = nsyms;
    long id = add_sym(KEY_DEF, p, 0, name, len, kind);
    if (id < before) return id;
    NavSym* s = &syms[id];
    if (in_text(p)) {
        s->def.def_start = (long)((uintptr_t)p - (uintptr_t)nav_text);
    } else {
        external_def(&s->def, p, len);
        const char* text = NULL;
        const char* path = spell_source_of(p, &text);
        library |= path && strstr(path, "/std/");
    }
    s->def.keep = library ? LSP_KEEP_LIBRARY
        : !in_text(p) ? LSP_KEEP_OTHER_FILE
        : special_name(name, len) || (kind == LSP_SYM_FUNCTION && len == 4 && !memcmp(name, "main", 4))
            ? LSP_KEEP_SPECIAL : LSP_KEEP_NONE;
    return id;
}

static long function_sym(const Function* fn) {
    if (!fn || !fn->name_tok || !fn->name_tok->str) return -1;
    return def_sym(fn->name_tok->str, fn->name, fn->len, fn->klass ? LSP_SYM_METHOD : LSP_SYM_FUNCTION,
                   fn->from_prelude);
}

// 綴りが定義と同じ出現だけを採る（型検査の書き換えで別の関数を指すことがある）
static void function_occ(const Token* tok, const Function* fn) {
    long start = tok_offset(tok);
    if (start < 0 || !fn || fn->len != tok->len || memcmp(fn->name, tok->str, (size_t)tok->len)) return;
    add_occ(start, tok->len, function_sym(fn), 0);
}

static void class_occ(long start, int len, const Class* klass) {
    const Class* k = origin_class(klass);
    if (start < 0 || !k || !k->decl_tok || k->len != len || memcmp(k->name, nav_text + start, (size_t)len)) return;
    add_occ(start, len, def_sym(k->decl_tok->str, k->name, k->len, LSP_SYM_CLASS, false), 0);
}

static void field_occ(long start, int len, const Class* klass, int flags) {
    const Class* k = origin_class(klass);
    if (start < 0 || !klass) return;
    for (const Field* f = klass->fields; f; f = f->next) {
        if (f->len == len && !memcmp(f->name, nav_text + start, (size_t)len)) {
            // prelude のクラスのフィールドは、定義の本文が std にある
            bool library = nav_library && k && k->decl_tok && in_text(k->decl_tok->str);
            add_occ(start, len, def_sym(f->name, f->name, f->len, LSP_SYM_FIELD, library), flags);
            return;
        }
    }
}

static void add_hint(long offset, int kind, int pad, const char* label) {
    for (long i = 0; i < nhints; i++) {
        if (hints[i].offset == offset && hints[i].kind == kind) return;
    }
    if (nhints == hints_cap) {
        hints_cap = hints_cap ? hints_cap * 2 : 128;
        hints = realloc(hints, (size_t)hints_cap * sizeof(LspHint));
    }
    LspHint* h = &hints[nhints++];
    memset(h, 0, sizeof(*h));
    h->offset = offset;
    h->kind = kind;
    h->pad = pad;
    snprintf(h->label, sizeof(h->label), "%s", label);
}

static char* code_mask; // コードのバイトに 1

static long skip_blank(long i) {
    while (i < nav_len && (isspace((unsigned char)nav_text[i])
            || (!code_mask[i] && nav_text[i] != '"' && nav_text[i] != '\'' && nav_text[i] != 'f'))) {
        i++;
    }
    return i;
}

// 呼び出し callee(...) の実引数のうち、`rw` で渡るものに印を付ける。
// 木の上の引数は書き換わることがあるので、位置は本文の並びから取る
static void rw_hints(const Token* callee, const Function* fn) {
    long start = tok_offset(callee);
    if (start < 0 || !fn || fn->len != callee->len || memcmp(fn->name, callee->str, (size_t)callee->len)) return;
    int self = fn->klass ? 1 : 0;
    bool any = false;
    for (int i = self; i < fn->nparams && i < MAX_PARAMS; i++) any |= fn->param_borrow[i] == BORROW_RW;
    if (!any) return;
    long i = skip_blank(start + callee->len);
    if (nav_text[i] == '<') {
        for (int depth = 0; i < nav_len; i++) {
            if (nav_text[i] == '<') depth++;
            else if (nav_text[i] == '>' && --depth == 0) break;
        }
        i = skip_blank(i + 1);
    }
    if (nav_text[i] != '(') return;
    int depth = 0, arg = 0;
    bool at_start = true;
    for (i++; i < nav_len; i++) {
        if (at_start) {
            i = skip_blank(i);
            if (i >= nav_len || (nav_text[i] == ')' && !depth)) return;
            int p = arg + self;
            if (p < fn->nparams && p < MAX_PARAMS && fn->param_borrow[p] == BORROW_RW) {
                add_hint(i, LSP_HINT_RW, LSP_PAD_RIGHT, "rw");
            }
            at_start = false;
        }
        if (!code_mask[i]) continue;
        char c = nav_text[i];
        if (c == '(' || c == '[' || c == '{') {
            depth++;
        } else if (c == ')' || c == ']' || c == '}') {
            if (!depth--) return;
        } else if (c == ',' && !depth) {
            arg++;
            at_start = true;
        }
    }
}

// `.popcount` / `.len` / `.append` などは型検査が演算へ書き換える。
// std に定義があれば、受け手のクラスのメソッドとして引き直す
static void builtin_member_occ(const Node* n) {
    long start = tok_offset(n->tok);
    if (start < 0 || !start || nav_text[start - 1] != '.') return;
    char owner[128];
    const Type* recv = n->left_child ? n->left_child->type : NULL;
    const char* name = recv ? lsp_type_owner((Type*)recv, owner, sizeof(owner)) : "int";
    if (!name) return;
    Class* k = !strcmp(name, "array") ? find_class("__array_ext", 11)
        : find_class_by_lang((char*)name);
    if (!k) k = find_class((char*)name, (int)strlen(name));
    if (!k) return;
    for (Function* fn = fn_index_bucket(n->tok->str, n->tok->len); fn; fn = fn->name_next) {
        if (fn->klass == k && fn->len == n->tok->len && !memcmp(fn->name, n->tok->str, (size_t)fn->len)) {
            function_occ(n->tok, fn);
            return;
        }
    }
}

static void note_type(const Node* n) {
    long start = tok_offset(n->tok);
    if (start < 0 || !occ_at[start]) return;
    const char* t = lsp_type_name(n->type);
    if (!t) return;
    NavSym* s = &syms[occs[occ_at[start] - 1].sym];
    if (!s->type) s->type = strdup(t);
    else if (strcmp(s->type, t)) s->mixed = true;
}

static void post_walk(const Node* list, unsigned depth) {
    if (depth >= NAV_MAX_DEPTH) return;
    for (const Node* n = list; n && nav_budget; n = n->next) {
        --nav_budget;
        switch (n->kind) {
        case ND_FUNCALL:
        case ND_MCALL:
        case ND_MEMBER:
        case ND_FUNCREF:
            if (n->kind == ND_FUNCALL && n->klass && n->tok) class_occ(tok_offset(n->tok), n->tok->len, n->klass);
            if (n->func) {
                function_occ(n->tok, n->func);
                if (n->kind != ND_FUNCREF) {
                    // 構築は、クラス名の呼び出しに __init__ の引数が並ぶ
                    if (n->klass && n->kind == ND_FUNCALL && n->tok) {
                        Token init = *n->tok;
                        if (n->func->len == 8 && !memcmp(n->func->name, "__init__", 8)) {
                            Function shape = *n->func;
                            shape.name = init.str;
                            shape.len = init.len;
                            rw_hints(n->tok, &shape);
                        }
                    } else {
                        rw_hints(n->tok, n->func);
                    }
                }
            } else if (n->kind == ND_MEMBER && n->klass) {
                field_occ(tok_offset(n->tok), n->tok->len, n->klass, 0);
            }
            break;
        case ND_VCALL:
            function_occ(n->tok, n->vcall_target);
            if (n->vcall_target) rw_hints(n->tok, n->vcall_target);
            break;
        case ND_UNARY:
        case ND_BINOP:
        case ND_LEN:
        case ND_APPEND:
        case ND_RANGESUM:
            if (n->tok) builtin_member_occ(n);
            break;
        case ND_LVAR:
        case ND_GVAR:
        case ND_CAPVAR:
            if (is_var_node(n)) note_type(n);
            break;
        case ND_LAMBDA:
            if (n->func) post_walk(n->func->body, depth + 1);
            continue;
        default:
            break;
        }
        const Node* children[] = { n->left_child, n->right_child, n->cond, n->then, n->els,
            n->init, n->inc, n->body, n->args == n->right_child ? NULL : n->args, n->named_args };
        for (size_t i = 0; i < sizeof(children) / sizeof(*children); i++) {
            post_walk(children[i], depth + 1);
        }
    }
}

// 利用者のクラス名・フィールドの宣言
static void class_declarations(void) {
    for (Class* k = spell_all_classes(); k; k = k->next) {
        if (k->origin || !k->decl_tok || !in_text(k->decl_tok->str)) continue;
        long start = tok_offset(k->decl_tok);
        if (start >= 0) {
            add_occ(start, k->decl_tok->len,
                    def_sym(k->decl_tok->str, k->name, k->len, LSP_SYM_CLASS, nav_library), LSP_OCC_DECL);
        }
        for (const Field* f = k->fields; f; f = f->next) {
            if (in_text(f->name)) {
                add_occ((long)((uintptr_t)f->name - (uintptr_t)nav_text), f->len,
                        def_sym(f->name, f->name, f->len, LSP_SYM_FIELD, nav_library), LSP_OCC_DECL);
            }
        }
    }
}

// 型注釈と構築の型名は、意味トークンの位置から引く
static void type_names(const LspSemToken* tokens, long ntokens) {
    for (long i = 0; i < ntokens; i++) {
        const LspSemToken* t = &tokens[i];
        if ((t->type != ST_CLASS && t->type != ST_TYPE) || t->offset < 0 || t->offset + t->len > nav_len
                || occ_at[t->offset]) continue;
        char* name = (char*)nav_text + t->offset;
        int len = (int)t->len;
        Token* alias;
        bool found = false;
        for (int a = 0; (alias = type_alias_name_at(a)); a++) {
            if (alias->len == len && !memcmp(alias->str, name, (size_t)len)) {
                long id = def_sym(alias->str, alias->str, len, LSP_SYM_TYPE, nav_library);
                add_occ(t->offset, len, id, in_text(alias->str) && alias->str == name ? LSP_OCC_DECL : 0);
                found = true;
                break;
            }
        }
        if (!found) class_occ(t->offset, len, find_class(name, len));
    }
}

static void function_declarations(Function* user_prog) {
    for (Function* f = user_prog; f; f = f->next) {
        if (f->is_lambda || !f->name_tok || !in_text(f->name_tok->str)) continue;
        long start = tok_offset(f->name_tok);
        add_occ(start, f->name_tok->len, function_sym(f), LSP_OCC_DECL);
    }
}

// 型検査で解決できなかった呼び出し名は、同名の利用者の関数が 1 つなら結ぶ
static void unresolved_calls(Function* user_prog) {
    for (long i = 0; i < ncall_names; i++) {
        const Token* tok = call_names[i].tok;
        long start = tok_offset(tok);
        if (start < 0 || occ_at[start] || find_class(tok->str, tok->len)) continue;
        // 同じ定義の実体が複数あるので、定義の名前の位置で数える
        const Function* only = NULL;
        bool several = false;
        for (Function* f = user_prog; f; f = f->next) {
            if (f->is_lambda || f->klass || !f->name_tok || f->len != tok->len
                    || memcmp(f->name, tok->str, (size_t)tok->len)) continue;
            several |= only && only->name_tok->str != f->name_tok->str;
            only = f;
        }
        if (only && !several) add_occ(start, tok->len, function_sym(only), 0);
    }
}

// 融合などで呼び出しノードが消えた `a.map(..).sum` のようなメンバは、利用者の
// クラスに同じ名前が無ければ、配列のメソッドの定義へ結ぶ
static void fused_array_methods(void) {
    Class* array = find_class("array", 5);
    Class* ext = find_class("__array_ext", 11);
    for (long i = 1; i < nav_len; i++) {
        if (nav_text[i - 1] != '.' || !code_mask[i] || occ_at[i]
                || !(isalpha((unsigned char)nav_text[i]) || nav_text[i] == '_')) continue;
        int len = 1;
        while (isalnum((unsigned char)nav_text[i + len]) || nav_text[i + len] == '_') len++;
        bool user_member = false;
        Function* method = NULL;
        for (Function* fn = fn_index_bucket(nav_text + i, len); fn; fn = fn->name_next) {
            if (!fn->klass || fn->len != len || memcmp(fn->name, nav_text + i, (size_t)len)) continue;
            if (!fn->from_prelude) user_member = true;
            else if (fn->klass == array || fn->klass == ext) method = fn;
        }
        for (Class* k = spell_all_classes(); k; k = k->next) {
            if (!k->decl_tok || !in_text(k->decl_tok->str)) continue;
            for (const Field* f = k->fields; f; f = f->next) {
                user_member |= f->len == len && !memcmp(f->name, nav_text + i, (size_t)len);
            }
        }
        if (method && !user_member) add_occ(i, len, function_sym(method), 0);
    }
}

// 変数の定義位置（最初の束縛。無ければ最初の出現）と、改名できるか
static void finish_variables(void) {
    long* first = malloc((size_t)(nsyms ? nsyms : 1) * sizeof(long));
    bool* bound = calloc((size_t)(nsyms ? nsyms : 1), sizeof(bool));
    for (long i = 0; i < nsyms; i++) first[i] = -1;
    for (long i = 0; i < noccs; i++) {
        const LspOcc* o = &occs[i];
        bool decl = o->flags & LSP_OCC_DECL;
        long s = o->sym;
        if (first[s] < 0 || (decl && !bound[s]) || (decl == bound[s] && o->start < first[s])) {
            first[s] = o->start;
            bound[s] = decl;
        }
    }
    for (long i = 0; i < nsyms; i++) {
        NavSym* s = &syms[i];
        if (s->key == KEY_DEF) continue;
        s->def.def_start = first[i];
        bool self = s->param && s->len == 4 && !memcmp(s->name, "self", 4);
        s->def.keep = self ? LSP_KEEP_SPECIAL
            : nav_library && s->key == KEY_GLOBAL ? LSP_KEEP_LIBRARY : LSP_KEEP_NONE;
    }
    free(first);
    free(bound);
}

// ===== 推論型のヒント =====

// 型は名前の直後に置く。直後が `=` などのときは、詰まらないように空ける
static int pad_before(long offset) {
    char c = nav_text[offset];
    return c == '=' || c == '{' || (c == ':' && nav_text[offset + 1] == '=') ? LSP_PAD_RIGHT : 0;
}

// `prefix` と型を並べたラベルを offset に置く。長すぎる型は出さない
static void add_type_hint(long offset, int kind, int pad, const char* prefix, const char* type) {
    char label[sizeof(((LspHint*)0)->label)];
    if (snprintf(label, sizeof(label), "%s%s", prefix, type) >= (int)sizeof(label)) return;
    add_hint(offset, kind, pad | pad_before(offset), label);
}

// `>> a[n]` や `>> a- b-` は、個数と入力修飾子の後ろに型を置く
static long after_input_suffix(long pos) {
    if (nav_text[pos] == '-' && nav_text[pos + 1] != '=' && nav_text[pos + 1] != '>') pos++;
    while (nav_text[pos] == '[') {
        int depth = 0;
        long i = pos;
        for (; i < nav_len; i++) {
            if (!code_mask[i]) continue;
            if (nav_text[i] == '[') depth++;
            else if (nav_text[i] == ']' && !--depth) break;
        }
        if (i >= nav_len) break;
        pos = i + 1;
    }
    return pos;
}

// 注釈の無い束縛に推論型を出す
static void type_hints(void) {
    for (long i = 0; i < noccs; i++) {
        const LspOcc* o = &occs[i];
        const NavSym* s = &syms[o->sym];
        if (s->key == KEY_DEF || s->param || s->def.kind == LSP_SYM_FUNCTION || !(o->flags & LSP_OCC_DECL)
                || s->def.def_start != o->start || !s->type || s->mixed || s->name[0] == '_') continue;
        long at = after_input_suffix(o->end);
        long next = at;
        while (nav_text[next] == ' ' || nav_text[next] == '\t') next++;
        if (nav_text[next] == ':' && nav_text[next + 1] != '=') continue; // 注釈がある
        add_type_hint(at, LSP_HINT_TYPE, 0, ": ", s->type);
    }
}

// 注釈の無い引数と戻り値の型。同じ定義を呼び出しの型ごとに実体化するので、
// 位置ごとにすべての実体の型を集め、そろうものだけを出す
typedef struct {
    long offset;
    int kind;   // LSP_HINT_TYPE は引数、LSP_HINT_RETURN は戻り値
    char* type; // NULL は戻り値なし
    bool mixed;
} SigType;
static SigType* sig_types;
static long nsig_types, sig_types_cap;

static void note_sig_type(long offset, int kind, const char* type) {
    for (long i = 0; i < nsig_types; i++) {
        SigType* s = &sig_types[i];
        if (s->offset != offset || s->kind != kind) continue;
        s->mixed |= s->type && type ? strcmp(s->type, type) != 0 : s->type != type;
        return;
    }
    if (nsig_types == sig_types_cap) {
        sig_types_cap = sig_types_cap ? sig_types_cap * 2 : 64;
        sig_types = realloc(sig_types, (size_t)sig_types_cap * sizeof(SigType));
    }
    SigType s = { offset, kind, type ? strdup(type) : NULL, false };
    sig_types[nsig_types++] = s;
}

static void note_params(const Function* fn) {
    for (int i = 0; i < fn->nparams && i < MAX_PARAMS; i++) {
        const Token* t = fn->param_tokens[i];
        long start = tok_offset(t);
        if (start < 0 || throwaway(t->str, t->len) || is_symbol(t->next, ":")
                || (t->len == 4 && !memcmp(t->str, "self", 4))) continue;
        // テンプレート自身の引数は型を持たない
        const char* type = lsp_type_name(fn->param_types[i]);
        if (type) note_sig_type(start + t->len, LSP_HINT_TYPE, type);
    }
}

// `def 名前(...)` に `->` が無ければ、`)` の後ろに戻り値型を置く。
// `@@` の合成関数は、名前のトークンがマーカーで定義ではない
static void note_return(const Function* fn) {
    if (tok_offset(fn->name_tok) < 0 || (fn->len == 16 && !memcmp(fn->name, "__spell_testcase", 16))
            || (fn->klass && fn->len == 8 && !memcmp(fn->name, "__init__", 8))) return;
    const Token* t = fn->name_tok->next;
    while (t && t->kind != TK_EOF && !is_symbol(t, "(")) t = t->next;
    for (int depth = 0; t && t->kind != TK_EOF; t = t->next) {
        if (is_symbol(t, "(")) depth++;
        else if (is_symbol(t, ")") && !--depth) break;
    }
    if (!t || t->kind == TK_EOF || !in_text(t->str) || is_symbol(t->next, "->")) return;
    note_sig_type((long)(t->str - nav_text) + t->len, LSP_HINT_RETURN, lsp_type_name(fn->return_type));
}

static void signature_hints(Function* user_prog) {
    for (const Function* f = user_prog; f; f = f->next) {
        if (f->is_auto_method) continue;
        note_params(f);
        // 検査していない本体と、引数の型が欠けたままの定義（ジェネリクスの
        // 実体化が作る）の戻り値型は決まっていない
        if (!fn_is_template(f) && (f->is_lambda ? f->lambda_checked : f->tc_done)) note_return(f);
    }
    for (long i = 0; i < nsig_types; i++) {
        const SigType* s = &sig_types[i];
        if (s->mixed || !s->type) continue;
        bool ret = s->kind == LSP_HINT_RETURN;
        add_type_hint(s->offset, s->kind, ret ? LSP_PAD_LEFT : 0, ret ? "-> " : ": ", s->type);
    }
}

static int occ_cmp(const void* a, const void* b) {
    const LspOcc* x = a;
    const LspOcc* y = b;
    return x->start < y->start ? -1 : x->start > y->start;
}

static int hint_cmp(const void* a, const void* b) {
    const LspHint* x = a;
    const LspHint* y = b;
    return x->offset < y->offset ? -1 : x->offset > y->offset;
}

void lsp_nav_emit(int fd, Function* user_prog, const LspSemToken* tokens, long ntokens) {
    if (!occ_at) return; // 型検査の前の収集に届かなかった
    code_mask = calloc((size_t)nav_len + 1, 1);
    LspLexState st;
    lsp_lex(nav_text, nav_len, code_mask, &st);
    nav_budget = 4000000;
    class_declarations();
    function_declarations(user_prog);
    for (Function* f = user_prog; f; f = f->next) {
        post_walk(f->body, 0);
    }
    type_names(tokens, ntokens);
    unresolved_calls(user_prog);
    fused_array_methods();
    finish_variables();
    type_hints();
    signature_hints(user_prog);

    for (long i = 0; i < nfiles; i++) {
        lsp_write_section(fd, LSP_SEC_FILE, files[i], (long)strlen(files[i]));
    }
    LspDef* defs = calloc((size_t)(nsyms ? nsyms : 1), sizeof(LspDef));
    for (long i = 0; i < nsyms; i++) defs[i] = syms[i].def;
    lsp_write_section(fd, LSP_SEC_DEFS, defs, nsyms * (long)sizeof(LspDef));
    if (noccs) qsort(occs, (size_t)noccs, sizeof(LspOcc), occ_cmp);
    lsp_write_section(fd, LSP_SEC_OCCS, occs, noccs * (long)sizeof(LspOcc));
    if (nhints) qsort(hints, (size_t)nhints, sizeof(LspHint), hint_cmp);
    lsp_write_section(fd, LSP_SEC_HINTS, hints, nhints * (long)sizeof(LspHint));
    free(defs);
}
