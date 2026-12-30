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

// ===== 出現の表を引く =====

static bool ident_byte(char c) {
    return isalnum((unsigned char)c) || c == '_';
}

// pos に始まる出現。無ければ NULL
static const LspOcc* occ_starting_at(const LspAnalysis* a, long pos) {
    long lo = 0, hi = a->noccs;
    while (lo < hi) {
        long mid = (lo + hi) / 2;
        if (a->occs[mid].start < pos) lo = mid + 1;
        else hi = mid;
    }
    return lo < a->noccs && a->occs[lo].start == pos ? &a->occs[lo] : NULL;
}

// 本文のコードに名前 name がある位置のうち、表に無いものがあるか。
// member ならメンバ（`.` の後）だけ、そうでなければメンバ以外を調べる。
// 表に無い出現があると、名前の置き換えで参照が取り残される
static bool has_untracked(const char* text, const LspAnalysis* a, const char* name, long len,
                          bool member) {
    long size = (long)strlen(text);
    char* code = calloc((size_t)size + 1, 1);
    LspLexState st;
    lsp_lex(text, size, code, &st);
    bool found = false;
    for (long i = 0; i + len <= size && !found; i++) {
        if (!code[i] || memcmp(text + i, name, (size_t)len)
                || (i && ident_byte(text[i - 1])) || ident_byte(text[i + len])) continue;
        long prev = i;
        while (prev && text[prev - 1] == ' ') prev--;
        bool dotted = prev && text[prev - 1] == '.' && !(prev > 1 && text[prev - 2] == '.');
        if (dotted != member || occ_starting_at(a, i)) continue;
        // `print(x, sep="")` のような名前つき引数は、変数の参照ではない
        long next = i + len;
        while (text[next] == ' ') next++;
        if (!member && prev && (text[prev - 1] == ',' || text[prev - 1] == '(')
                && text[next] == '=' && text[next + 1] != '=') continue;
        found = true;
    }
    free(code);
    return found;
}

// 本文のコードに識別子 name があるか
static bool uses_name(const char* text, const char* name) {
    long size = (long)strlen(text), len = (long)strlen(name);
    char* code = calloc((size_t)size + 1, 1);
    LspLexState st;
    lsp_lex(text, size, code, &st);
    bool found = false;
    for (long i = 0; i + len <= size && !found; i++) {
        found = code[i] && !memcmp(text + i, name, (size_t)len)
            && !(i && ident_byte(text[i - 1])) && !ident_byte(text[i + len]);
    }
    free(code);
    return found;
}

// ===== CodeAction =====

void lsp_add_diagnostic(Buf* b, const char* text, const OneDiag* d, bool utf8) {
    long start_line, start_char, end_line, end_char;
    lsp_offset_to_pos(text, d->start_off, utf8, &start_line, &start_char);
    lsp_offset_to_pos(text, d->end_off, utf8, &end_line, &end_char);
    buf_addf(b, "{\"range\":{\"start\":{\"line\":%ld,\"character\":%ld},\"end\":{\"line\":%ld,\"character\":%ld}},\"severity\":%d,\"source\":\"spell\",\"message\":",
             start_line, start_char, end_line, end_char, d->severity ? d->severity : 1);
    lsp_add_json_string(b, d->message);
    buf_adds(b, "}");
}

typedef struct {
    Buf out;
    long count;
    const char* text;
    const char* uri;
    LineIndex ix;
} Actions;

static void add_edit(Buf* b, const LineIndex* ix, long start, long end, const char* text) {
    buf_adds(b, "{\"range\":");
    add_range(b, ix, start, end);
    buf_adds(b, ",\"newText\":");
    lsp_add_json_string(b, text);
    buf_adds(b, "}");
}

// 修正案 1 件を開く。続けて add_edit で編集を並べ、close_action で閉じる
static void open_action(Actions* out, const char* title, const OneDiag* d, bool preferred) {
    buf_adds(&out->out, out->count++ ? ",{\"title\":" : "{\"title\":");
    lsp_add_json_string(&out->out, title);
    buf_adds(&out->out, ",\"kind\":\"quickfix\",\"diagnostics\":[");
    lsp_add_diagnostic(&out->out, out->text, d, out->ix.utf8);
    buf_addf(&out->out, "],\"isPreferred\":%s,\"edit\":{\"changes\":{", preferred ? "true" : "false");
    lsp_add_json_string(&out->out, out->uri);
    buf_adds(&out->out, ":[");
}

static void close_action(Actions* out) {
    buf_adds(&out->out, "]}}}");
}

// 未使用変数を `_name` にする。代入などの出現もまとめて変える
static void unused_action(Actions* out, const LspAnalysis* a, const OneDiag* d) {
    const LspOcc* at = occ_starting_at(a, d->start_off);
    long len = d->end_off - d->start_off;
    if (!at || len <= 0 || len > 200) return;
    char name[256], renamed[258], title[600];
    snprintf(name, sizeof(name), "%.*s", (int)len, out->text + d->start_off);
    snprintf(renamed, sizeof(renamed), "_%s", name);
    if (uses_name(out->text, renamed) || has_untracked(out->text, a, name, len, false)) return;
    snprintf(title, sizeof(title), "`%s` を `%s` に改名（使わない変数）", name, renamed);
    open_action(out, title, d, true);
    bool first = true;
    for (long i = 0; i < a->noccs; i++) {
        if (a->occs[i].sym != at->sym) continue;
        if (!first) buf_adds(&out->out, ",");
        first = false;
        add_edit(&out->out, &out->ix, a->occs[i].start, a->occs[i].end, renamed);
    }
    close_action(out);
}

char* lsp_code_actions(const char* text, const LspAnalysis* a, const char* uri, long start, long end,
                       const long (*context)[2], int ncontext, bool utf8) {
    Actions out = { {0}, 0, text, uri, line_index(text, utf8) };
    buf_adds(&out.out, "[");
    for (int i = 0; i < a->ndiags; i++) {
        const OneDiag* d = &a->diags[i];
        bool wanted = d->start_off <= end && d->end_off >= start;
        for (int c = 0; c < ncontext && !wanted; c++) {
            wanted = context[c][0] == d->start_off && context[c][1] == d->end_off;
        }
        if (!wanted) continue;
        for (int k = 0; k < d->nfixes; k++) {
            const ErrorFix* f = &d->fixes[k];
            if (f->start < 0 || f->end < f->start || f->end > out.ix.len) continue;
            open_action(&out, f->title, d, d->nfixes == 1);
            add_edit(&out.out, &out.ix, f->start, f->end, f->text);
            close_action(&out);
        }
        if (d->unused_var) unused_action(&out, a, d);
    }
    buf_adds(&out.out, "]");
    free(out.ix.starts);
    return out.out.data;
}

// ===== codeLens =====

// 押すと内訳を見せる。クライアントがコマンドを持たなければ、
// workspace/executeCommand でサーバーに戻り、showMessage で見せる
char* lsp_code_lenses(const char* text, const LspAnalysis* a, const char* uri, bool utf8) {
    LineIndex ix = line_index(text, utf8);
    Buf b = {0};
    buf_adds(&b, "[");
    long len = (long)strlen(text);
    bool first = true;
    for (long i = 0; i < a->nlenses; i++) {
        const LspLens* l = &a->lenses[i];
        if (l->start < 0 || l->end > len) continue;
        buf_adds(&b, first ? "{\"range\":" : ",{\"range\":");
        first = false;
        add_range(&b, &ix, l->start, l->end);
        buf_adds(&b, ",\"command\":{\"title\":");
        lsp_add_json_string(&b, l->title);
        buf_adds(&b, ",\"command\":\"" LSP_SHOW_COMPLEXITY "\",\"arguments\":[");
        lsp_add_json_string(&b, uri);
        buf_addf(&b, ",%ld,", line_of(&ix, l->start));
        lsp_add_json_string(&b, l->detail);
        buf_adds(&b, "]}}");
    }
    buf_adds(&b, "]");
    free(ix.starts);
    return b.data;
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
