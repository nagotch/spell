// ドキュメントシンボル（親プロセス側）。宣言の行を本文から直接拾う。
// 型エラーや入力途中の構文エラーがあっても返したいので、コンパイラの
// 構文解析は使わない。対象は関数・クラス・enum・型の別名と、その中の
// メソッド・フィールド・変種・ローカル def、そしてグローバル変数。
//
// ブロックの範囲は、`{` なら対応する `}` まで、そうでなければ見出しより
// 深く字下げされた行が続くあいだ。
#define _POSIX_C_SOURCE 200809L
#include "lsp_internal.h"

enum {
    SYMBOL_CLASS = 5, SYMBOL_METHOD = 6, SYMBOL_FIELD = 8, SYMBOL_CONSTRUCTOR = 9,
    SYMBOL_ENUM = 10, SYMBOL_FUNCTION = 12, SYMBOL_VARIABLE = 13, SYMBOL_ENUM_MEMBER = 22,
    SYMBOL_STRUCT = 23, SYMBOL_TYPE_PARAMETER = 26,
};

typedef struct {
    int kind;
    long start, end;             // 宣言全体
    long name, name_len;
    long detail, detail_end;     // シグネチャや型。無ければ両方 0
    long parent;                 // 外側の宣言。無ければ -1
} OutSym;

typedef struct {
    const char* text;
    long len;
    char* code; // コードのバイトに 1
    OutSym* syms;
    long n, cap;
} Outline;

static bool word_byte(char c) {
    return isalnum((unsigned char)c) || c == '_';
}

// 次のコードの文字の位置。same_line なら改行を越えない（無ければ len）
static long next_code(const Outline* o, long i, bool same_line) {
    for (; i < o->len; i++) {
        if (same_line && o->text[i] == '\n') break;
        if (o->code[i] && !isspace((unsigned char)o->text[i])) return i;
    }
    return o->len;
}

static long word_len(const Outline* o, long i) {
    long n = 0;
    while (i + n < o->len && o->code[i + n] && word_byte(o->text[i + n])) n++;
    return n && !isdigit((unsigned char)o->text[i]) ? n : 0;
}

static bool word_is(const Outline* o, long i, const char* word) {
    long n = (long)strlen(word);
    return word_len(o, i) == n && !memcmp(o->text + i, word, (size_t)n);
}

static char at(const Outline* o, long i) {
    return i < o->len ? o->text[i] : '\0';
}

static long line_start(const Outline* o, long i) {
    while (i > 0 && o->text[i - 1] != '\n') i--;
    return i;
}

static long indent_of(const Outline* o, long i) {
    long s = line_start(o, i), p = s;
    while (at(o, p) == ' ' || at(o, p) == '\t') p++;
    return p - s;
}

// 末尾の空白を除いた行末
static long line_end(const Outline* o, long i) {
    while (i < o->len && o->text[i] != '\n') i++;
    while (i > 0 && isspace((unsigned char)o->text[i - 1]) && o->text[i - 1] != '\n') i--;
    return i;
}

static int paren_step(char c) {
    return c == '(' || c == '[' ? 1 : c == ')' || c == ']' ? -1 : 0;
}

// 行頭から始まる宣言の語。括弧を閉じ忘れた入力途中でも、ここからは数え直す
static bool top_declaration(const Outline* o, long i) {
    return word_is(o, i, "def") || word_is(o, i, "class") || word_is(o, i, "enum")
        || word_is(o, i, "value");
}

// open の `{` に対応する `}` の直後。閉じていなければ本文の末尾
static long brace_end(const Outline* o, long open) {
    int depth = 0;
    for (long i = open; i < o->len; i++) {
        if (!o->code[i]) continue;
        if (o->text[i] == '{') depth++;
        else if (o->text[i] == '}' && !--depth) return i + 1;
    }
    return o->len;
}

// 見出しの終わり（深さ 0 の `:` か `{`）。無ければ行末
static long header_end(const Outline* o, long i) {
    int depth = 0;
    for (; i < o->len; i++) {
        if (o->text[i] == '\n' && (depth <= 0 || top_declaration(o, i + 1))) break;
        if (!o->code[i]) continue;
        depth += paren_step(o->text[i]);
        if (!depth && (o->text[i] == ':' || o->text[i] == '{')) break;
    }
    return i;
}

// 型引数 `<...>` を飛ばした位置
static long skip_tparams(const Outline* o, long i) {
    long p = next_code(o, i, true);
    if (at(o, p) != '<') return i;
    int depth = 0;
    for (; p < o->len; p++) {
        if (!o->code[p]) continue;
        if (o->text[p] == '<') depth++;
        else if (o->text[p] == '>' && !--depth) return p + 1;
    }
    return i;
}

// 見出しの行より深く字下げされた行が続くあいだの末尾
static long indent_block_end(const Outline* o, long start) {
    long indent = indent_of(o, start), end = line_end(o, start);
    int depth = 0;
    for (long i = start; i < o->len;) {
        long stop = i;
        while (stop < o->len && o->text[stop] != '\n') stop++;
        long p = i;
        while (p < stop && isspace((unsigned char)o->text[p])) p++;
        // コメントと空行は数えない
        bool content = at(o, p) == '"' || at(o, p) == '\'';
        for (long q = p; q < stop; q++) content |= o->code[q] && !isspace((unsigned char)o->text[q]);
        if (content) {
            if (i > start && (depth <= 0 || (p == i && top_declaration(o, p)))
                    && indent_of(o, p) <= indent) {
                break;
            }
            end = line_end(o, p);
        }
        for (long q = i; q < stop; q++) {
            if (o->code[q]) depth += paren_step(o->text[q]);
        }
        i = stop + 1;
    }
    return end;
}

static long add(Outline* o, OutSym s) {
    if (o->n == o->cap) {
        o->cap = o->cap ? o->cap * 2 : 64;
        o->syms = realloc(o->syms, (size_t)o->cap * sizeof(OutSym));
    }
    o->syms[o->n] = s;
    return o->n++;
}

// p の語を名前に持つブロックの宣言。見出しの終わりを返す
static long add_block(Outline* o, int kind, long start, long p, long parent) {
    long len = word_len(o, p);
    if (!len) return start;
    long after = skip_tparams(o, p + len);
    long head = header_end(o, after);
    OutSym s = { kind, start, 0, p, len, 0, 0, parent };
    s.end = at(o, head) == '{' ? brace_end(o, head) : indent_block_end(o, start);
    if (kind == SYMBOL_FUNCTION || kind == SYMBOL_METHOD || kind == SYMBOL_CONSTRUCTOR) {
        s.detail = after;
        s.detail_end = head;
    }
    add(o, s);
    return head;
}

static void add_variants(Outline* o, long index, long head) {
    long end = o->syms[index].end;
    int depth = 0;
    bool expect = true; // 直前が `:` `{` `|`
    for (long i = head + 1; i < end; i++) {
        if (!o->code[i] || isspace((unsigned char)o->text[i])) continue;
        char c = o->text[i];
        if (paren_step(c)) {
            depth += paren_step(c);
            expect = false;
        } else if (!depth && c == '|') {
            expect = true;
        } else if (!depth && expect && word_len(o, i)) {
            long len = word_len(o, i), stop = i + len;
            long open = next_code(o, stop, true);
            if (at(o, open) == '(') {
                int d = 0;
                for (long q = open; q < end; q++) {
                    if (!o->code[q]) continue;
                    d += paren_step(o->text[q]);
                    if (!d) {
                        stop = q + 1;
                        break;
                    }
                }
            }
            add(o, (OutSym){ SYMBOL_ENUM_MEMBER, i, stop, i, len, 0, 0, index });
            i += len - 1;
            expect = false;
        } else {
            expect = false;
        }
    }
}

static bool keyword_at(const Outline* o, long i) {
    static const char* const words[] = {
        "if", "elif", "else", "for", "while", "match", "case", "return", "break", "continue",
        "pass", "from", "import", "rw", "ro", "not", "in", "yn", "print",
    };
    for (size_t k = 0; k < sizeof(words) / sizeof(*words); k++) {
        if (word_is(o, i, words[k])) return true;
    }
    return false;
}

// 同じ行の p 以降に、深さ 0 の代入の `=` があるか。あればその位置
static long assign_on_line(const Outline* o, long p) {
    int depth = 0;
    for (; p < o->len && o->text[p] != '\n'; p++) {
        if (!o->code[p]) continue;
        depth += paren_step(o->text[p]);
        if (!depth && o->text[p] == '=' && at(o, p + 1) != '='
                && !(p && strchr("=!<>+-*/%&|^", o->text[p - 1]))) {
            return p;
        }
    }
    return o->len;
}

static bool known_global(const Outline* o, long p, long len) {
    for (long i = 0; i < o->n; i++) {
        const OutSym* s = &o->syms[i];
        if (s->parent < 0 && s->kind == SYMBOL_VARIABLE && s->name_len == len
                && !memcmp(o->text + s->name, o->text + p, (size_t)len)) {
            return true;
        }
    }
    return false;
}

// 一番外の `x = v` `x := v` `x: T = v` `a, b = v` `a- = in[n]`
static void add_globals(Outline* o, long start) {
    long names[16];
    int n = 0;
    long p = start;
    while (n < 16) {
        long len = word_len(o, p);
        if (!len || keyword_at(o, p)) return;
        names[n++] = p;
        p = next_code(o, p + len, true);
        // `a-` は読み込んだ値から 1 を引く束縛。`a -= 1` とは間の空白で分ける
        if (at(o, p) == '-' && at(o, p + 1) != '=') p = next_code(o, p + 1, true);
        if (at(o, p) != ',') break;
        p = next_code(o, p + 1, true);
    }
    bool assigns = (at(o, p) == '=' && at(o, p + 1) != '=')
        || (at(o, p) == ':' && (at(o, p + 1) == '=' || assign_on_line(o, p + 1) < o->len));
    if (!assigns) return;
    for (int i = 0; i < n; i++) {
        long len = word_len(o, names[i]);
        if (known_global(o, names[i], len) || (len == 1 && o->text[names[i]] == '_')) continue;
        add(o, (OutSym){ SYMBOL_VARIABLE, start, line_end(o, start), names[i], len, 0, 0, -1 });
    }
}

// p からの属性 `#[...]` の並びを飛ばした、同じ行の次の位置（無ければ len）
static long skip_attrs(const Outline* o, long p) {
    while (at(o, p) == '#' && at(o, p + 1) == '[') {
        int depth = 0;
        long q = p + 1;
        for (; q < o->len; q++) {
            if (!o->code[q]) continue;
            depth += paren_step(o->text[q]);
            if (!depth) break;
        }
        p = next_code(o, q + 1, true);
    }
    return p;
}

// i から始まる文が宣言なら控える。container は i を含む一番内側の宣言
static void statement(Outline* o, long i, long container, int braces) {
    int outer = container < 0 ? 0 : o->syms[container].kind;
    bool in_class = outer == SYMBOL_CLASS || outer == SYMBOL_STRUCT;
    long p = skip_attrs(o, i);
    // `: def 名前` は `def 名前` と同じ
    if (at(o, p) == ':' && word_is(o, next_code(o, p + 1, true), "def")) p = next_code(o, p + 1, true);
    int function_kind = in_class ? SYMBOL_METHOD : SYMBOL_FUNCTION;
    if (word_is(o, p, "def") || at(o, p) == ':') {
        long name = next_code(o, p + (at(o, p) == ':' ? 1 : 3), true);
        long len = word_len(o, name);
        // `:name(...)` は def を省いた定義
        if (at(o, p) == ':' && at(o, next_code(o, name + len, true)) != '(') return;
        if (in_class && word_is(o, name, "__init__")) function_kind = SYMBOL_CONSTRUCTOR;
        add_block(o, function_kind, i, name, container);
        return;
    }
    if (word_is(o, p, "value")) {
        long q = next_code(o, p + 5, true);
        if (word_is(o, q, "class")) {
            add_block(o, SYMBOL_STRUCT, i, next_code(o, q + 5, true), container);
            return;
        }
    }
    if (word_is(o, p, "class")) {
        add_block(o, SYMBOL_CLASS, i, next_code(o, p + 5, true), container);
        return;
    }
    if (word_is(o, p, "enum")) {
        long name = next_code(o, p + 4, true);
        if (word_len(o, name)) {
            long before = o->n;
            long head = add_block(o, SYMBOL_ENUM, i, name, container);
            if (o->n > before) add_variants(o, before, head);
            return;
        }
    }
    if (container < 0 && word_is(o, p, "type")) {
        long name = next_code(o, p + 4, true);
        long len = word_len(o, name);
        if (len && assign_on_line(o, skip_tparams(o, name + len)) < o->len) {
            add(o, (OutSym){ SYMBOL_TYPE_PARAMETER, i, line_end(o, i), name, len, 0, 0, -1 });
            return;
        }
    }
    if (in_class) {
        if (word_is(o, p, "private") || word_is(o, p, "public")) {
            long q = next_code(o, p + word_len(o, p), true);
            if (word_len(o, q)) p = q;
        }
        long len = word_len(o, p);
        if (!len || keyword_at(o, p)) return;
        long colon = next_code(o, p + len, true);
        if (at(o, colon) != ':' || at(o, colon + 1) == '=') return;
        long stop = colon + 1;
        for (int depth = 0; stop < o->len && o->text[stop] != '\n'; stop++) {
            if (!o->code[stop]) continue;
            depth += paren_step(o->text[stop]);
            if (!depth && (o->text[stop] == ';' || o->text[stop] == '}')) break;
        }
        while (stop > colon + 1 && isspace((unsigned char)o->text[stop - 1])) stop--;
        add(o, (OutSym){ SYMBOL_FIELD, i, stop, p, len, colon + 1, stop, container });
        return;
    }
    if (container < 0 && !braces && !indent_of(o, i)) add_globals(o, i);
}

static void scan(Outline* o) {
    int parens = 0, braces = 0;
    bool starts = true; // 次のコードの文字が文の始まり
    long container = -1;
    for (long i = 0; i < o->len; i++) {
        char c = o->text[i];
        if (c == '\n') {
            if (parens > 0 && top_declaration(o, i + 1)) parens = 0;
            if (parens <= 0) starts = true;
            continue;
        }
        if (!o->code[i] || isspace((unsigned char)c)) continue;
        if (starts) {
            starts = false;
            while (container >= 0 && o->syms[container].end <= i) container = o->syms[container].parent;
            long before = o->n;
            statement(o, i, container, braces);
            // 中に宣言を持てるのは関数とクラス
            for (long k = before; k < o->n; k++) {
                int kind = o->syms[k].kind;
                if (kind == SYMBOL_FUNCTION || kind == SYMBOL_METHOD || kind == SYMBOL_CONSTRUCTOR
                        || kind == SYMBOL_CLASS || kind == SYMBOL_STRUCT) {
                    container = k;
                }
            }
        }
        parens += paren_step(c);
        if (parens < 0) parens = 0;
        if (c == '{') braces++;
        else if (c == '}' && braces) braces--;
        if (!parens && (c == ';' || c == '{' || c == '}')) starts = true;
    }
}

// ===== JSON =====

static void add_text(Buf* b, const Outline* o, long start, long end) {
    char* s = malloc((size_t)(end - start) + 1);
    long n = 0;
    for (long i = start; i < end; i++) {
        bool space = isspace((unsigned char)o->text[i]);
        if (space && (!n || s[n - 1] == ' ')) continue;
        s[n++] = space ? ' ' : o->text[i];
    }
    while (n && s[n - 1] == ' ') n--;
    s[n] = '\0';
    lsp_add_json_string(b, s);
    free(s);
}

// index の宣言と子を書き、次の兄弟の位置を返す
static long add_tree(Buf* b, const Outline* o, const LineIndex* ix, long index) {
    const OutSym* s = &o->syms[index];
    buf_adds(b, "{\"name\":");
    add_text(b, o, s->name, s->name + s->name_len);
    buf_addf(b, ",\"kind\":%d", s->kind);
    if (s->detail_end > s->detail) {
        buf_adds(b, ",\"detail\":");
        add_text(b, o, s->detail, s->detail_end);
    }
    buf_adds(b, ",\"range\":");
    lsp_add_range(b, ix, s->start, s->end);
    buf_adds(b, ",\"selectionRange\":");
    lsp_add_range(b, ix, s->name, s->name + s->name_len);
    buf_adds(b, ",\"children\":[");
    long next = index + 1;
    for (bool first = true; next < o->n && o->syms[next].parent == index; first = false) {
        if (!first) buf_adds(b, ",");
        next = add_tree(b, o, ix, next);
    }
    buf_adds(b, "]}");
    return next;
}

char* lsp_document_symbols(const char* text, const char* uri, bool utf8, bool hierarchical) {
    Outline o = {0};
    o.text = text;
    o.len = (long)strlen(text);
    o.code = calloc((size_t)o.len + 1, 1);
    LspLexState st;
    lsp_lex(text, o.len, o.code, &st);
    scan(&o);
    LineIndex ix = lsp_line_index(text, utf8);
    Buf b = {0};
    buf_adds(&b, "[");
    if (hierarchical) {
        for (long i = 0; i < o.n;) {
            if (i) buf_adds(&b, ",");
            i = add_tree(&b, &o, &ix, i);
        }
    } else {
        for (long i = 0; i < o.n; i++) {
            const OutSym* s = &o.syms[i];
            if (i) buf_adds(&b, ",");
            buf_adds(&b, "{\"name\":");
            add_text(&b, &o, s->name, s->name + s->name_len);
            buf_addf(&b, ",\"kind\":%d,\"location\":{\"uri\":", s->kind);
            lsp_add_json_string(&b, uri);
            buf_adds(&b, ",\"range\":");
            lsp_add_range(&b, &ix, s->start, s->end);
            buf_adds(&b, "}");
            if (s->parent >= 0) {
                const OutSym* p = &o.syms[s->parent];
                buf_adds(&b, ",\"containerName\":");
                add_text(&b, &o, p->name, p->name + p->name_len);
            }
            buf_adds(&b, "}");
        }
    }
    buf_adds(&b, "]");
    free(ix.starts);
    free(o.code);
    free(o.syms);
    return b.data;
}
