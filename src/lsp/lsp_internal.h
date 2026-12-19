#ifndef LSP_INTERNAL_H
#define LSP_INTERNAL_H

#include "spell.h"

typedef struct {
    char* data;
    long len;
    long cap;
} Buf;

static inline void buf_addn(Buf* b, const char* s, long n) {
    if (b->len + n + 1 > b->cap) {
        long cap = b->cap ? b->cap : 256;
        while (b->len + n + 1 > cap) {
            cap *= 2;
        }
        b->cap = cap;
        b->data = realloc(b->data, cap);
    }
    memcpy(b->data + b->len, s, n);
    b->len += n;
    b->data[b->len] = '\0';
}

static inline void buf_adds(Buf* b, const char* s) {
    buf_addn(b, s, (long)strlen(s));
}

static inline void buf_addf(Buf* b, const char* fmt, ...) {
    char tmp[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(tmp, sizeof(tmp), fmt, ap);
    va_end(ap);
    buf_adds(b, tmp);
}

static inline long utf8_len_at(const char* text, long off) {
    unsigned char c = (unsigned char)text[off];
    if (c < 0x80) return 1;
    if ((c & 0xE0) == 0xC0) return 2;
    if ((c & 0xF0) == 0xE0) return 3;
    if ((c & 0xF8) == 0xF0) return 4;
    return 1;
}

extern const char lsp_semantic_tokens_capability[];
char* lsp_complexity_hover(const char* text, long line, long column, bool utf8, bool prelude);
// text が NULL のときは空のトークン列を返す。戻り値は呼び出し側で解放する。
char* lsp_semantic_tokens_result(const char* text, int is_prelude, bool client_prefers_utf8);
// 診断側も引数名の収集にセマンティックトークンの定義走査を使う。
void lsp_check_variable_diagnostics(Function* user_prog, const char* text, bool is_prelude);

#endif
