#define _POSIX_C_SOURCE 200809L
#include "lsp_internal.h"
#include <stdint.h>
#include <unistd.h>
#include <fcntl.h>

static bool at_token(const Token* t, const char* text, long offset) {
    if (!t || t->kind != TK_IDENT) return false;
    uintptr_t base = (uintptr_t)text, pos = (uintptr_t)t->str;
    uintptr_t cursor = (uintptr_t)(text + offset);
    return pos >= base && pos <= cursor && cursor - pos < (uintptr_t)t->len;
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

static Function* hover_target(Node* list, const char* text, long offset,
        unsigned* budget, unsigned depth) {
    if (depth >= 128) return NULL;
    for (Node* n = list; n && *budget; n = n->next) {
        --*budget;
        if (at_token(n->tok, text, offset)) {
            if (n->kind == ND_FUNCALL || n->kind == ND_MCALL || n->kind == ND_MEMBER
                    || n->kind == ND_FUNCREF) {
                if (n->func) return n->func;
            } else if (n->kind == ND_VCALL && n->vcall_target) return n->vcall_target;
            else if (n->kind == ND_UNARY || n->kind == ND_BINOP) {
                Function* f = bit_intrinsic_method(n);
                if (f) return f;
            }
        }
        Node* children[] = {n->left_child, n->right_child, n->cond, n->then,
            n->els, n->init, n->inc, n->body,
            n->args == n->right_child ? NULL : n->args, n->named_args};
        for (size_t i = 0; i < sizeof(children) / sizeof(*children); i++) {
            Function* f = hover_target(children[i], text, offset, budget, depth + 1);
            if (f) return f;
        }
    }
    return NULL;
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

typedef struct {
    const char* text;
    long offset;
    const LspDocInfo* info;
} HoverArg;

static void hover_child(const void* arg, int fd) {
    const char* text = ((const HoverArg*)arg)->text;
    long offset = ((const HoverArg*)arg)->offset;
    const LspDocInfo* info = ((const HoverArg*)arg)->info;
    int devnull = open("/dev/null", O_WRONLY);
    if (devnull >= 0) {
        dup2(devnull, STDOUT_FILENO);
        dup2(devnull, STDERR_FILENO);
        close(devnull);
    }
    char* copy = strdup(text);
    // longjmp をまたいで使うので volatile にする。typecheck が途中で打ち切られた
    // ときも、それまでに型の付いた AST でホバーを探せるよう、探索は setjmp の外で行う
    Function* volatile user = NULL;
    Function* volatile whole = NULL;
    if (setjmp(*error_capture_begin()) == 0) {
        Function* loaded = NULL;
        Function* prog = lsp_load_document(copy, info, &loaded);
        user = loaded;
        whole = prog;
        prog = ensure_entry_point(prog);
        whole = prog;
        desugar(prog);
        // 型エラーがあっても止めず、診断と同じく続行モードで最後まで型を付ける
        error_capture_set_continue(true);
        typecheck(prog);
        error_capture_set_continue(false);
    }
    // 型エラー・構文エラーは続行モードと文単位の回復で最後まで進む。
    // 字句エラー・上限到達で longjmp されたときも、user が分かっていれば
    // 集まった範囲で探す
    error_capture_end();
    if (user) {
        Function* selected = NULL;
        unsigned budget = 4000000;
        for (Function* f = user; f && !selected; f = f->next) {
            if (at_token(f->name_tok, copy, offset)) selected = f;
            if (!selected) selected = hover_target(f->body, copy, offset, &budget, 0);
        }
        if (selected && (selected->attr_doc || !selected->from_prelude)) {
            FILE* out = fdopen(fd, "w");
            if (out) {
                print_signature(out, selected);
                if (selected->attr_doc && *selected->attr_doc)
                    fprintf(out, "\n%s\n", selected->attr_doc);
                if (!selected->from_prelude) {
                    // 型エラーの残る AST の計算量見積もりで子が落ちても、
                    // 署名と説明は返せるよう、先に書き出しておく
                    fflush(out);
                    fputc('\n', out);
                    report_complexity_to(out, whole, selected);
                }
                fclose(out);
            }
        }
    }
}

char* lsp_hover(const char* text, long line, long column,
        bool utf8, const LspDocInfo* info) {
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
    HoverArg arg = { text, off, info };
    LspChildResult res = lsp_run_child(hover_child, &arg);
    // 子が計算量の見積もり中に落ちたり時間切れになっても、
    // それまでに書いた署名は使う
    if (res.len == 0 && res.status != LSP_CHILD_OK) {
        free(res.data);
        return NULL;
    }
    return res.data;
}
