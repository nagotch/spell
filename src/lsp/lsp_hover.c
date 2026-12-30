// シンボル表とホバー。解析用の子が、型検査後の AST から識別子の出現ごとの
// 範囲と表示テキストを作り（lsp_symbols_emit）、親はカーソル位置を引くだけで
// ホバーに答える（lsp_hover_lookup）。
#define _POSIX_C_SOURCE 200809L
#include "lsp_internal.h"
#include <stdint.h>

// ===== シンボル表の収集（子プロセス側） =====

static const char* sym_text; // 利用者の文書（子側の copy）
static long sym_text_len;

static LspSymbol* syms;
static long sym_count;
static long sym_cap;

// 表示テキスト。関数ごとに 1 つ作り、出現側は番号で指す
typedef struct {
    Function* func;
} TextEntry;
static TextEntry* texts;
static long text_count;
static long text_cap;
static PtrMap text_of_func; // Function* → 番号 + 1
static int sym_fd;

// トークンが利用者の文書内の識別子なら、その開始位置を返す。違えば -1
static long token_offset(const Token* t) {
    if (!t || t->kind != TK_IDENT) return -1;
    uintptr_t base = (uintptr_t)sym_text, pos = (uintptr_t)t->str;
    if (pos < base || pos >= base + (uintptr_t)sym_text_len) return -1;
    return (long)(pos - base);
}

static void add_symbol(long start, long len, long text_id) {
    if (sym_count == sym_cap) {
        sym_cap = sym_cap ? sym_cap * 2 : 256;
        syms = realloc(syms, (size_t)sym_cap * sizeof(LspSymbol));
    }
    syms[sym_count].start = start;
    syms[sym_count].end = start + len;
    syms[sym_count].text = text_id;
    sym_count++;
}

static void print_signature(FILE* out, Function* fn) {
    fputs("def ", out);
    if (fn->klass) fprintf(out, "%.*s.", fn->klass->len, fn->klass->name);
    fprintf(out, "%.*s(", fn->len, fn->name);
    for (int i = 0; i < fn->nparams; i++) {
        if (i) fputs(", ", out);
        if (fn->param_borrow[i] == BORROW_RO) fputs("ro ", out);
        if (fn->param_borrow[i] == BORROW_RW) fputs("rw ", out);
        Token* param = fn->param_tokens[i];
        if (param) fprintf(out, "%.*s: ", param->len, param->str);
        fputs(fn->param_types[i] ? type_text(fn->param_types[i]) : "unknown", out);
    }
    fprintf(out, ") -> %s\n", fn->return_type ? type_text(fn->return_type) : "unknown");
}

// 表示テキストを 1 つ書き出して番号を返す
static long emit_text(Function* func, const char* data, long len) {
    if (text_count == text_cap) {
        text_cap = text_cap ? text_cap * 2 : 64;
        texts = realloc(texts, (size_t)text_cap * sizeof(TextEntry));
    }
    texts[text_count].func = func;
    lsp_write_section(sym_fd, LSP_SEC_TEXT, data, len);
    return text_count++;
}

static long function_text(Function* fn) {
    long id = (long)(intptr_t)ptr_map_get(&text_of_func, fn);
    if (id) return id - 1;
    char* data = NULL;
    size_t len = 0;
    FILE* out = open_memstream(&data, &len);
    print_signature(out, fn);
    if (fn->attr_doc && *fn->attr_doc) fprintf(out, "\n%s\n", fn->attr_doc);
    fclose(out);
    id = emit_text(fn, data, (long)len);
    free(data);
    ptr_map_put(&text_of_func, fn, (void*)(intptr_t)(id + 1));
    return id;
}

static void add_function_symbol(const Token* tok, Function* fn) {
    long start = token_offset(tok);
    // prelude の関数は説明があるときだけ出す
    if (start < 0 || !fn || (fn->from_prelude && !fn->attr_doc)) return;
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

static unsigned walk_budget;

static void walk_symbols(Node* list, unsigned depth) {
    if (depth >= 128) return;
    for (Node* n = list; n && walk_budget; n = n->next) {
        --walk_budget;
        if (n->kind == ND_FUNCALL || n->kind == ND_MCALL || n->kind == ND_MEMBER
                || n->kind == ND_FUNCREF) {
            add_function_symbol(n->tok, n->func);
        } else if (n->kind == ND_VCALL) {
            add_function_symbol(n->tok, n->vcall_target);
        } else if (n->kind == ND_UNARY || n->kind == ND_BINOP) {
            add_function_symbol(n->tok, bit_intrinsic_method(n));
        } else if (n->kind == ND_LAMBDA && n->func) {
            walk_symbols(n->func->body, depth + 1);
        }
        Node* children[] = {n->left_child, n->right_child, n->cond, n->then,
            n->els, n->init, n->inc, n->body,
            n->args == n->right_child ? NULL : n->args, n->named_args};
        for (size_t i = 0; i < sizeof(children) / sizeof(*children); i++) {
            walk_symbols(children[i], depth + 1);
        }
    }
}

static void emit_complexity(Function* whole) {
    for (long i = 0; i < text_count; i++) {
        Function* fn = texts[i].func;
        if (!fn || fn->from_prelude) continue;
        char* data = NULL;
        size_t len = 0;
        FILE* out = open_memstream(&data, &len);
        int64_t id = i;
        fwrite(&id, sizeof(id), 1, out);
        fputc('\n', out);
        report_complexity_to(out, whole, fn);
        fclose(out);
        lsp_write_section(sym_fd, LSP_SEC_APPEND, data, (long)len);
        free(data);
    }
}

void lsp_symbols_emit(int fd, Function* whole, Function* user, const char* text) {
    sym_fd = fd;
    sym_text = text;
    sym_text_len = (long)strlen(text);
    walk_budget = 4000000;
    for (Function* f = user; f; f = f->next) {
        add_function_symbol(f->name_tok, f);
        walk_symbols(f->body, 0);
    }
    lsp_write_section(fd, LSP_SEC_SYMBOLS, syms, sym_count * (long)sizeof(LspSymbol));
    // 型エラーの残る AST の計算量見積もりで子が落ちても、署名と説明は
    // 返せるよう、最後に 1 関数ずつ書き足す
    emit_complexity(whole);
}

// ===== ホバー（親プロセス側） =====

const char* lsp_hover_lookup(const LspAnalysis* a, const char* text, long line, long column,
        bool utf8, long* start, long* end) {
    if (!text || line < 0 || column < 0) return NULL;
    long off = 0;
    for (long i = 0; i < line; i++) {
        while (text[off] && text[off] != '\n') off++;
        if (!text[off]) return NULL;
        off++;
    }
    long units = 0;
    while (text[off] && text[off] != '\n' && units < column) {
        long step = utf8_seq_len(text + off);
        units += utf8 ? step : step == 4 ? 2 : 1;
        off += step;
    }
    if (units != column) return NULL;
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
