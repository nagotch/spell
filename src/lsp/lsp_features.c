// 解析結果のキャッシュから答える要求（親プロセス側）。インレイヒントなど。
// どれも fork せず、版ごとに持っている表を引いて result の JSON を作る。
#define _POSIX_C_SOURCE 200809L
#include "lsp_diagnostics.h"
#include "lsp_internal.h"

// ===== 位置の変換 =====

// 本文の行頭の表。位置を何度も行・列へ直すので、要求ごとに 1 回作る
typedef struct {
    const char* text;
    long len;
    long* starts;
    long lines;
    bool utf8;
} LineIndex;

static LineIndex line_index(const char* text, bool utf8) {
    LineIndex ix = { text, (long)strlen(text), NULL, 1, utf8 };
    for (long i = 0; i < ix.len; i++) ix.lines += text[i] == '\n';
    ix.starts = malloc((size_t)ix.lines * sizeof(long));
    long n = 0;
    ix.starts[n++] = 0;
    for (long i = 0; i < ix.len; i++) {
        if (text[i] == '\n') ix.starts[n++] = i + 1;
    }
    return ix;
}

static long line_of(const LineIndex* ix, long off) {
    long lo = 0, hi = ix->lines - 1;
    while (lo < hi) {
        long mid = (lo + hi + 1) / 2;
        if (ix->starts[mid] <= off) lo = mid;
        else hi = mid - 1;
    }
    return lo;
}

static void add_position(Buf* b, const LineIndex* ix, long off) {
    if (off > ix->len) off = ix->len;
    long line = line_of(ix, off);
    buf_addf(b, "{\"line\":%ld,\"character\":%ld}", line,
             lsp_col_units(ix->text, ix->starts[line], off, ix->utf8));
}

static void add_range(Buf* b, const LineIndex* ix, long start, long end) {
    buf_adds(b, "{\"start\":");
    add_position(b, ix, start);
    buf_adds(b, ",\"end\":");
    add_position(b, ix, end);
    buf_adds(b, "}");
}

// ===== インレイヒント =====

char* lsp_inlay_hints(const char* text, const LspAnalysis* a, long start, long end, bool utf8,
                      bool rw, bool types) {
    LineIndex ix = line_index(text, utf8);
    Buf b = {0};
    buf_adds(&b, "[");
    bool first = true;
    for (long i = 0; i < a->nhints; i++) {
        const LspHint* h = &a->hints[i];
        if (h->offset < start || h->offset > end || !(h->kind == LSP_HINT_RW ? rw : types)) continue;
        buf_adds(&b, first ? "{\"position\":" : ",{\"position\":");
        first = false;
        add_position(&b, &ix, h->offset);
        buf_adds(&b, ",\"label\":");
        lsp_add_json_string(&b, h->label);
        // kind: 1 = Type、2 = Parameter。`rw` は実引数の前に空白を空けて置く
        buf_adds(&b, h->kind == LSP_HINT_RW ? ",\"kind\":2,\"paddingRight\":true}" : ",\"kind\":1}");
    }
    buf_adds(&b, "]");
    free(ix.starts);
    return b.data;
}
