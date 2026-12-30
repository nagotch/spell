// 診断の修正案の組み立て。LSP がエラーを回収している間だけ、メッセージの
// 文言ではなく構文木とトークンから、利用者の文書への編集を作る。
// 修正案は error.c が直後の診断へ付ける（CLI の出力は変わらない）。
#include "spell.h"
#include "parse/parse_internal.h"
#include "typecheck_internal.h"
#include <stdint.h>

// トークンが利用者の文書（現在の src）にあるか。prelude の関数は別のバッファを指す
static bool in_source(const Token* t) {
    if (!t || !t->str || !src) {
        return false;
    }
    uintptr_t p = (uintptr_t)t->str, lo = (uintptr_t)src;
    return p >= lo && p < lo + (uintptr_t)strlen(src);
}

static bool is_symbol(const Token* t, const char* s) {
    return t && t->kind == TK_SYMBOL && t->len == (int)strlen(s) && !memcmp(t->str, s, (size_t)t->len);
}

static bool is_word(const Token* t, const char* w) {
    return t && t->kind == TK_IDENT && t->len == (int)strlen(w) && !memcmp(t->str, w, (size_t)t->len);
}

// `def` で書かれた関数（ラムダは本体に文を足せない）
static bool written_as_def(const Function* fn) {
    return fn && in_source(fn->name_tok) && fn->name_tok->prev
        && fn->name_tok->prev->kind == TK_KEYWORD && fn->name_tok->prev->keyword == KW_DEF;
}

// 関数の頭を閉じる `:` か `{`
static Token* header_end(Token* name) {
    int depth = 0;
    bool params_done = false;
    for (Token* t = name->next; t && t->kind != TK_EOF; t = t->next) {
        if (is_symbol(t, "(")) {
            depth++;
        } else if (is_symbol(t, ")")) {
            params_done |= --depth == 0;
        } else if (depth == 0 && params_done && (is_symbol(t, ":") || is_symbol(t, "{"))) {
            return t;
        }
    }
    return NULL;
}

static long line_start(long off) {
    while (off > 0 && src[off - 1] != '\n') {
        off--;
    }
    return off;
}

static int blank_prefix(long from) {
    int n = 0;
    while (src[from + n] == ' ' || src[from + n] == '\t') {
        n++;
    }
    return n;
}

// 関数 fn の本体の先頭（`rw` 宣言の後）へ文 stmt を足す案を登録する。
// rw_name があり、`rw` 宣言がもうあるときは、その並びへ名前を足す
static void suggest_body_stmt(Function* fn, const char* title, const char* stmt, const char* rw_name) {
    Token* head = header_end(fn->name_tok);
    if (!head) {
        return;
    }
    Token* body = head->next;
    Token* last_rw = NULL;
    while (is_word(body, "rw") && body->next && body->next->kind == TK_IDENT && body->next->line == body->line) {
        Token* t = body->next;
        while (is_symbol(t->next, ",") && t->next->next && t->next->next->kind == TK_IDENT) {
            t = t->next->next;
        }
        last_rw = t;
        body = t->next;
        while (is_symbol(body, ";")) {
            body = body->next;
        }
    }
    char text[256];
    if (rw_name && last_rw) {
        if (snprintf(text, sizeof(text), ", %s", rw_name) < (int)sizeof(text)) {
            error_fix_add(title, token_end(last_rw), token_end(last_rw), text);
        }
        return;
    }
    if (!body || body->kind == TK_EOF) {
        return;
    }
    Token* before = last_rw ? last_rw : head;
    long at = token_start(body);
    long ls = line_start(at);
    int indent = blank_prefix(ls);
    if (body->line != before->line && ls + indent == at) {
        // 本体は次の行から: 同じ字下げの行を差し込む
        if (snprintf(text, sizeof(text), "%.*s%s\n", indent, src + ls, stmt) < (int)sizeof(text)) {
            error_fix_add(title, ls, ls, text);
        }
        return;
    }
    // 1 行で書いた本体: 頭の後で改行して、`def` の行より 1 段深く字下げする
    long def_line = line_start(token_start(fn->name_tok));
    int outer = blank_prefix(def_line);
    if (snprintf(text, sizeof(text), "\n%.*s    %s\n%.*s    ", outer, src + def_line, stmt,
                 outer, src + def_line) < (int)sizeof(text)) {
        error_fix_add(title, token_end(before), at, text);
    }
}

void fix_suggest_rw(Function* fn, Node* root) {
    if (!error_capture_enabled() || !written_as_def(fn) || !root || !root->name) {
        return;
    }
    char name[200], stmt[256], title[256];
    if (snprintf(name, sizeof(name), "%.*s", root->len, root->name) >= (int)sizeof(name)) {
        return;
    }
    snprintf(stmt, sizeof(stmt), "rw %s", name);
    snprintf(title, sizeof(title), "`rw %s` を関数の先頭に追加", name);
    suggest_body_stmt(fn, title, stmt, name);
}

void fix_suggest_param_write(Function* fn, Node* root) {
    if (!error_capture_enabled() || !fn || !root || root->kind != ND_LVAR || !root->name) {
        return;
    }
    int i = layout_param_index(root->offset);
    if (i < 0 || i >= fn->nparams || i >= MAX_PARAMS) {
        return;
    }
    char name[64], stmt[256], title[256];
    if (snprintf(name, sizeof(name), "%.*s", root->len, root->name) >= (int)sizeof(name)) {
        return;
    }
    // ラムダとローカル def の引数には `rw` を付けられない
    Token* param = fn->param_tokens[i];
    if (!fn->is_lambda && in_source(param)) {
        snprintf(title, sizeof(title), "仮引数を `rw %s` にする", name);
        error_fix_add(title, token_start(param), token_start(param), "rw ");
    }
    if (written_as_def(fn)) {
        Type* type = fn->param_types[i];
        bool shared = type && type->kind == TY_CLASS && !type_is_value_class(type)
            && !is_str_type(type);
        snprintf(stmt, sizeof(stmt), "%s := %s", name, name);
        snprintf(title, sizeof(title), shared
            ? "`%s := %s` を挿入（参照クラスなので、書き込みは呼び出し元にも届く）"
            : "`%s := %s` を挿入（手元のコピーを書き換える）", name, name);
        suggest_body_stmt(fn, title, stmt, NULL);
    }
}

void fix_suggest_name(Node* node, const char* name, int len) {
    if (!error_capture_enabled() || !node || !node->tok || node->tok->kind != TK_IDENT || !in_source(node->tok)) {
        return;
    }
    char text[200], title[256];
    if (snprintf(text, sizeof(text), "%.*s", len, name) >= (int)sizeof(text)) {
        return;
    }
    snprintf(title, sizeof(title), "`%s` に置換", text);
    error_fix_add(title, token_start(node->tok), token_end(node->tok), text);
}
