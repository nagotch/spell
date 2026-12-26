#define _POSIX_C_SOURCE 200809L
#include "lsp_internal.h"
#include <stdint.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/wait.h>
#include <errno.h>

static bool at_token(const Token* t, const char* text, long offset) {
    if (!t || t->kind != TK_IDENT) return false;
    uintptr_t base = (uintptr_t)text, pos = (uintptr_t)t->str;
    uintptr_t cursor = (uintptr_t)(text + offset);
    return pos >= base && pos <= cursor && cursor - pos < (uintptr_t)t->len;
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

static void hover_child(const char* text, long offset, bool prelude, int fd) {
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
        Function* prog = NULL;
        if (!prelude) {
            char path[4096];
            spell_prelude_path(path, sizeof(path));
            prog = load_program_prelude(path);
        }
        Function* loaded = load_program_text(copy, (char*)"spell-lsp");
        if (prog) {
            Function* tail = prog;
            while (tail->next) tail = tail->next;
            tail->next = loaded;
        } else prog = loaded;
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
    _exit(0);
}

char* lsp_hover(const char* text, long line, long column,
        bool utf8, bool prelude) {
    if (!text || line < 0 || column < 0) return NULL;
    long off = 0;
    for (long i = 0; i < line; i++) {
        while (text[off] && text[off] != '\n') off++;
        if (!text[off]) return NULL;
        off++;
    }
    long units = 0;
    while (text[off] && text[off] != '\n' && units < column) {
        long step = utf8_len_at(text, off);
        units += utf8 ? step : step == 4 ? 2 : 1;
        off += step;
    }
    if (units != column) return NULL;
    int pipefd[2];
    if (pipe(pipefd)) return NULL;
    pid_t child = fork();
    if (child == 0) {
        close(pipefd[0]);
        hover_child(text, off, prelude, pipefd[1]);
    }
    close(pipefd[1]);
    if (child < 0) { close(pipefd[0]); return NULL; }
    Buf b = {0};
    char chunk[4096];
    for (;;) {
        ssize_t n = read(pipefd[0], chunk, sizeof(chunk));
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        buf_addn(&b, chunk, n);
    }
    close(pipefd[0]);
    int status = 0;
    while (waitpid(child, &status, 0) < 0 && errno == EINTR) {}
    // 子が計算量の見積もり中に落ちても、それまでに書いた署名は使う
    if (b.len == 0 && (!WIFEXITED(status) || WEXITSTATUS(status))) {
        free(b.data);
        return NULL;
    }
    return b.data;
}
