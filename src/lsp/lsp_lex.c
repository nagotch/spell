// 本文の字句状態の走査。補完・シグネチャヘルプ・ホバーが、ある位置が
// コードか（文字列やコメントの中ではないか）と、そこで開いている括弧を調べる。
// 入力途中の壊れた本文を扱うので、コンパイラの字句解析は使わない
#include "lsp_internal.h"

static bool ident_char(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
}

static void push(LspLexState* st, long pos, char kind) {
    if (st->depth < LSP_LEX_MAX) {
        st->open[st->depth] = pos;
        st->kind[st->depth] = kind;
        st->depth++;
    }
}

long lsp_doc_triple_end(const char* text, long i) {
    if (strncmp(text + i, "\"\"\"", 3)) return 0;
    long p = i;
    while (p > 0 && isspace((unsigned char)text[p - 1])) p--;
    if (!p || text[--p] != '(') return 0;
    while (p > 0 && isspace((unsigned char)text[p - 1])) p--;
    if (p < 3 || memcmp(text + p - 3, "doc", 3) || (p > 3 && ident_char(text[p - 4]))) return 0;
    const char* end = strstr(text + i + 3, "\"\"\"");
    return end ? end + 3 - text : i + (long)strlen(text + i);
}

void lsp_lex(const char* text, long upto, char* code, LspLexState* st) {
    memset(st, 0, sizeof(*st));
    long i = 0;
    while (i < upto && text[i]) {
        char top = st->depth ? st->kind[st->depth - 1] : 0;
        char c = text[i];
        if (top == '"' || top == '\'') { // f-string の地の文
            if (c == '\\' && text[i + 1]) {
                i += 2;
            } else if (c == '{') {
                if (code) code[i] = 1;
                push(st, i, '$');
                i++;
            } else if (c == top || c == '\n') {
                st->depth--;
                i++;
            } else {
                i++;
            }
            continue;
        }
        // `#[` は属性でコメントではない（コンパイラの字句解析と同じ）
        if (c == '#' && text[i + 1] != '[') {
            while (i < upto && text[i] && text[i] != '\n') i++;
            if (i >= upto) st->in_literal = true;
            continue;
        }
        if (c == '/' && text[i + 1] == '*') {
            i += 2;
            while (i < upto && text[i] && !(text[i] == '*' && text[i + 1] == '/')) i++;
            if (i >= upto) {
                st->in_literal = true;
            } else if (text[i]) {
                i += 2;
            }
            continue;
        }
        if (c == 'f' && (text[i + 1] == '"' || text[i + 1] == '\'') && (i == 0 || !ident_char(text[i - 1]))) {
            if (i + 2 <= upto) push(st, i, text[i + 1]);
            i += 2;
            continue;
        }
        long doc_end = c == '"' ? lsp_doc_triple_end(text, i) : 0;
        if (doc_end) {
            if (doc_end > upto) st->in_literal = true;
            i = doc_end;
            continue;
        }
        if (c == '"' || c == '\'') {
            i++;
            while (i < upto && text[i] && text[i] != c && text[i] != '\n') {
                i += text[i] == '\\' && text[i + 1] ? 2 : 1;
            }
            if (i >= upto) {
                st->in_literal = true;
            } else if (text[i] == c) {
                i++;
            }
            continue;
        }
        if (code) code[i] = 1;
        if (c == '(' || c == '[' || c == '{') {
            push(st, i, c);
        } else if (c == ')' && top == '(') {
            st->depth--;
        } else if (c == ']' && top == '[') {
            st->depth--;
        } else if (c == '}' && (top == '{' || top == '$')) {
            st->depth--;
        }
        i++;
    }
    char top = st->depth ? st->kind[st->depth - 1] : 0;
    if (top == '"' || top == '\'') st->in_literal = true;
}
