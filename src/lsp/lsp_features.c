// 解析結果のキャッシュから答える要求（親プロセス側）。インレイヒントなど。
// どれも fork せず、版ごとに持っている表を引いて result の JSON を作る。
#define _POSIX_C_SOURCE 200809L
#include "lsp_diagnostics.h"
#include "lsp_internal.h"

// ===== 位置の変換 =====

LineIndex lsp_line_index(const char* text, bool utf8) {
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

void lsp_add_range(Buf* b, const LineIndex* ix, long start, long end) {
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

static void add_edit(Buf* b, const LineIndex* ix, long start, long end, const char* text) {
    buf_adds(b, "{\"range\":");
    lsp_add_range(b, ix, start, end);
    buf_adds(b, ",\"newText\":");
    lsp_add_json_string(b, text);
    buf_adds(b, "}");
}

// ===== ナビゲーション =====

// off を含む出現。識別子の直後（`foo|`）も、その識別子とみなす
static const LspOcc* occ_at_offset(const LspAnalysis* a, long off) {
    const LspOcc* after = NULL;
    for (long i = 0; i < a->noccs && a->occs[i].start <= off; i++) {
        if (off < a->occs[i].end) return &a->occs[i];
        if (off == a->occs[i].end) after = &a->occs[i];
    }
    return after;
}

// パスを file: の URI にする（LSP はパーセントエンコードを求める）
static void add_file_uri(Buf* b, const char* path) {
    Buf uri = {0};
    buf_adds(&uri, "file://");
    for (const unsigned char* p = (const unsigned char*)path; *p; p++) {
        if (ident_byte((char)*p) || strchr("/-.~", *p)) buf_addn(&uri, (const char*)p, 1);
        else buf_addf(&uri, "%%%02X", *p);
    }
    lsp_add_json_string(b, uri.data);
    free(uri.data);
}

static void add_location(Buf* b, const LineIndex* ix, const char* uri, long start, long end) {
    buf_adds(b, "{\"uri\":");
    lsp_add_json_string(b, uri);
    buf_adds(b, ",\"range\":");
    lsp_add_range(b, ix, start, end);
    buf_adds(b, "}");
}

char* lsp_definition(const char* text, const LspAnalysis* a, const char* uri, long off, bool utf8) {
    const LspOcc* o = occ_at_offset(a, off);
    const LspDef* d = o && o->sym < a->ndefs ? &a->defs[o->sym] : NULL;
    Buf b = {0};
    if (d && d->def_start >= 0) {
        LineIndex ix = lsp_line_index(text, utf8);
        add_location(&b, &ix, uri, d->def_start, d->def_start + (o->end - o->start));
        free(ix.starts);
    } else if (d && d->file >= 0 && d->file < a->nfiles) {
        long column = utf8 ? d->col8 : d->col16;
        buf_adds(&b, "{\"uri\":");
        add_file_uri(&b, a->files[d->file]);
        buf_addf(&b, ",\"range\":{\"start\":{\"line\":%ld,\"character\":%ld},"
                 "\"end\":{\"line\":%ld,\"character\":%ld}}}",
                 d->line, column, d->line, column + (utf8 ? d->len8 : d->len16));
    } else {
        buf_adds(&b, "null");
    }
    return b.data;
}

char* lsp_document_highlight(const char* text, const LspAnalysis* a, long off, bool utf8) {
    const LspOcc* at = occ_at_offset(a, off);
    Buf b = {0};
    buf_adds(&b, "[");
    if (at) {
        LineIndex ix = lsp_line_index(text, utf8);
        bool first = true;
        for (long i = 0; i < a->noccs; i++) {
            const LspOcc* o = &a->occs[i];
            if (o->sym != at->sym) continue;
            buf_adds(&b, first ? "{\"range\":" : ",{\"range\":");
            first = false;
            lsp_add_range(&b, &ix, o->start, o->end);
            // kind: 2 = Read、3 = Write
            buf_adds(&b, o->flags & (LSP_OCC_DECL | LSP_OCC_WRITE) ? ",\"kind\":3}" : ",\"kind\":2}");
        }
        free(ix.starts);
    }
    buf_adds(&b, "]");
    return b.data;
}

char* lsp_references(const char* text, const LspAnalysis* a, const char* uri, long off,
                     bool declaration, bool utf8) {
    const LspOcc* at = occ_at_offset(a, off);
    Buf b = {0};
    buf_adds(&b, "[");
    if (at && at->sym < a->ndefs) {
        LineIndex ix = lsp_line_index(text, utf8);
        long def = a->defs[at->sym].def_start;
        bool first = true;
        for (long i = 0; i < a->noccs; i++) {
            const LspOcc* o = &a->occs[i];
            if (o->sym != at->sym || (!declaration && o->start == def)) continue;
            if (!first) buf_adds(&b, ",");
            first = false;
            add_location(&b, &ix, uri, o->start, o->end);
        }
        free(ix.starts);
    }
    buf_adds(&b, "]");
    return b.data;
}

// ===== 改名 =====

// 改名する出現を引く。できないときは NULL で、理由があれば error に書く
static const LspOcc* renamable(const char* text, const LspAnalysis* a, long off, char* error,
                               size_t size) {
    error[0] = '\0';
    const LspOcc* o = occ_at_offset(a, off);
    if (!o || o->sym >= a->ndefs) return NULL;
    const LspDef* d = &a->defs[o->sym];
    if (d->keep == LSP_KEEP_LIBRARY) {
        snprintf(error, size, "標準ライブラリのシンボルは改名できません");
    } else if (d->keep == LSP_KEEP_OTHER_FILE) {
        snprintf(error, size, "別のファイルで定義されたシンボルは改名できません");
    } else if (d->keep == LSP_KEEP_SPECIAL) {
        snprintf(error, size, "`%.*s` は言語が名前で扱うので改名できません",
                 (int)(o->end - o->start), text + o->start);
    } else if (d->def_start < 0) {
        return NULL;
    } else {
        return o;
    }
    return NULL;
}

char* lsp_prepare_rename(const char* text, const LspAnalysis* a, long off, bool utf8,
                         char* error, size_t size) {
    const LspOcc* o = renamable(text, a, off, error, size);
    if (!o) return NULL;
    LineIndex ix = lsp_line_index(text, utf8);
    Buf b = {0};
    buf_adds(&b, "{\"range\":");
    lsp_add_range(&b, &ix, o->start, o->end);
    buf_adds(&b, ",\"placeholder\":");
    char name[256];
    snprintf(name, sizeof(name), "%.*s", (int)(o->end - o->start), text + o->start);
    lsp_add_json_string(&b, name);
    buf_adds(&b, "}");
    free(ix.starts);
    return b.data;
}

static bool valid_name(const char* name) {
    static const char* words[] = {
        "def", "class", "if", "elif", "else", "while", "for", "break", "continue", "return",
        "in", "in_str", "in_line", "yn", "fn", "and", "or", "not", "assert", "T", "F", "INF",
        "true", "false", "inf", "self", "main",
    };
    if (!(isalpha((unsigned char)name[0]) || name[0] == '_') || strlen(name) > 200) return false;
    for (const char* p = name; *p; p++) {
        if (!ident_byte(*p)) return false;
    }
    for (size_t i = 0; i < sizeof(words) / sizeof(*words); i++) {
        if (!strcmp(name, words[i])) return false;
    }
    // `_` と `_1` はプレースホルダ、`__` は処理系の名前
    if (name[0] == '_' && (name[1] == '_' || !name[1 + strspn(name + 1, "0123456789")])) return false;
    return true;
}

// 改名の前後で、出現の並び・解決先の対応・診断の位置が変わらないか。
// 名前が衝突して別の定義を指すようになれば、ここで分かる
static bool same_meaning(const LspAnalysis* before, const LspAnalysis* after,
                         const LspOcc* at, long delta) {
    if (before->noccs != after->noccs || before->ndiags != after->ndiags) return false;
    // 置き換えより後ろの位置は、長さの差だけずれる
    long* starts = malloc((size_t)(before->noccs + 1) * sizeof(long));
    long* ends = malloc((size_t)(before->noccs + 1) * sizeof(long));
    long n = 0;
    for (long i = 0; i < before->noccs; i++) {
        if (before->occs[i].sym == at->sym) {
            starts[n] = before->occs[i].start;
            ends[n++] = before->occs[i].end;
        }
    }
#define MOVED(off) ({ long p_ = (off), k_ = 0; while (k_ < n && ends[k_] <= p_) k_++; p_ + k_ * delta; })
    long* forward = malloc((size_t)(before->ndefs + 1) * sizeof(long));
    long* backward = malloc((size_t)(after->ndefs + 1) * sizeof(long));
    for (long i = 0; i < before->ndefs; i++) forward[i] = -1;
    for (long i = 0; i < after->ndefs; i++) backward[i] = -1;
    bool same = true;
    for (long i = 0; same && i < before->noccs; i++) {
        const LspOcc* x = &before->occs[i];
        const LspOcc* y = &after->occs[i];
        if (y->start != MOVED(x->start) || x->sym >= before->ndefs || y->sym >= after->ndefs) {
            same = false;
            break;
        }
        if (forward[x->sym] < 0 && backward[y->sym] < 0) {
            forward[x->sym] = y->sym;
            backward[y->sym] = x->sym;
            const LspDef* p = &before->defs[x->sym];
            const LspDef* q = &after->defs[y->sym];
            same = (p->def_start < 0 ? q->def_start < 0 : q->def_start == MOVED(p->def_start))
                && (p->file < 0 ? q->file < 0
                    : q->file >= 0 && !strcmp(before->files[p->file], after->files[q->file])
                      && p->line == q->line);
        } else {
            same = forward[x->sym] == y->sym && backward[y->sym] == x->sym;
        }
    }
    for (int i = 0; same && i < before->ndiags; i++) {
        const OneDiag* d = &before->diags[i];
        long start = MOVED(d->start_off);
        bool found = false;
        for (int j = 0; j < after->ndiags && !found; j++) {
            found = after->diags[j].start_off == start && after->diags[j].severity == d->severity;
        }
        same = found;
    }
#undef MOVED
    free(starts);
    free(ends);
    free(forward);
    free(backward);
    return same;
}

char* lsp_rename(const char* text, const LspAnalysis* a, const LspDocInfo* info, const char* uri,
                 long off, const char* name, bool utf8, char* error, size_t size) {
    const LspOcc* at = renamable(text, a, off, error, size);
    if (!at) {
        if (!error[0]) snprintf(error, size, "改名できる名前がありません");
        return NULL;
    }
    char old[256];
    long len = at->end - at->start;
    snprintf(old, sizeof(old), "%.*s", (int)len, text + at->start);
    if (!valid_name(name)) {
        snprintf(error, size, "`%s` は名前に使えません", name);
        return NULL;
    }
    int kind = a->defs[at->sym].kind;
    if (has_untracked(text, a, old, len, kind == LSP_SYM_METHOD || kind == LSP_SYM_FIELD)) {
        snprintf(error, size, "解決先の分からない `%s` があるので、改名すると参照が取り残されます", old);
        return NULL;
    }
    Buf renamed = {0};
    long copied = 0;
    buf_adds(&renamed, "");
    for (long i = 0; i < a->noccs; i++) {
        if (a->occs[i].sym != at->sym) continue;
        buf_addn(&renamed, text + copied, a->occs[i].start - copied);
        buf_adds(&renamed, name);
        copied = a->occs[i].end;
    }
    buf_adds(&renamed, text + copied);
    static CheckResult check;
    LspAnalysis after = {0};
    lsp_analyze(renamed.data, info, &check, &after);
    bool same = same_meaning(a, &after, at, (long)strlen(name) - len);
    lsp_analysis_free(&after);
    free(renamed.data);
    if (!same) {
        snprintf(error, size, "`%s` に改名すると別のものを指すか診断が変わるので、改名できません", name);
        return NULL;
    }
    LineIndex ix = lsp_line_index(text, utf8);
    Buf b = {0};
    buf_adds(&b, "{\"changes\":{");
    lsp_add_json_string(&b, uri);
    buf_adds(&b, ":[");
    bool first = true;
    for (long i = 0; i < a->noccs; i++) {
        if (a->occs[i].sym != at->sym) continue;
        if (!first) buf_adds(&b, ",");
        first = false;
        add_edit(&b, &ix, a->occs[i].start, a->occs[i].end, name);
    }
    buf_adds(&b, "]}}");
    free(ix.starts);
    return b.data;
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
    Actions out = { {0}, 0, text, uri, lsp_line_index(text, utf8) };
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
    LineIndex ix = lsp_line_index(text, utf8);
    Buf b = {0};
    buf_adds(&b, "[");
    long len = (long)strlen(text);
    bool first = true;
    for (long i = 0; i < a->nlenses; i++) {
        const LspLens* l = &a->lenses[i];
        if (l->start < 0 || l->end > len) continue;
        buf_adds(&b, first ? "{\"range\":" : ",{\"range\":");
        first = false;
        lsp_add_range(&b, &ix, l->start, l->end);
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
    LineIndex ix = lsp_line_index(text, utf8);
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
        // kind: 1 = Type、2 = Parameter
        buf_adds(&b, h->kind == LSP_HINT_RW ? ",\"kind\":2" : ",\"kind\":1");
        if (h->pad & LSP_PAD_LEFT) buf_adds(&b, ",\"paddingLeft\":true");
        if (h->pad & LSP_PAD_RIGHT) buf_adds(&b, ",\"paddingRight\":true");
        buf_adds(&b, "}");
    }
    buf_adds(&b, "]");
    free(ix.starts);
    return b.data;
}
