// 提出用 LLVM IR の縮小器（--submit -S）。
//
// 入力は clang -Oz -S -emit-llvm が印字した IR だけを想定する（1 命令 1 行。複数行に
// なるのは switch の表だけ）。意味を変えずに次を行う:
//  - コメント、字下げ、空行、メタデータを落とす。-Oz が付ける「ループを展開しない」
//    指示が残るとジャッジの -O2 でも展開されないので、速度のためにも落とす
//  - ジャッジの -O2 が推論し直す属性を落とす（ABI を決める signext などと、
//    noreturn / cold などは残す）
//  - 型の自然な整列と同じ align を落とす
//  - ローカル値、ラベル、モジュール内に閉じた大域名を、よく出る順に短い名前へ替える

#define _GNU_SOURCE
#include "spell.h"

typedef struct {
    const char* p;
    int len;
    long uses;
    bool defined;
    char name[8];
} Sym;

// 名前の表。slots は開番地法のハッシュで、syms の添字 + 1 を持つ
typedef struct {
    Sym* syms;
    int n, cap;
    int* slots;
    int nslots;
} SymTab;

static void* shrink_alloc(void* old, size_t size) {
    void* p = realloc(old, size);
    if (!p) {
        error_plain("メモリを確保できませんでした");
    }
    return p;
}

static size_t sym_hash(const char* p, int len) {
    size_t h = 14695981039346656037UL;
    for (int i = 0; i < len; i++) {
        h = (h ^ (unsigned char)p[i]) * 1099511628211UL;
    }
    return h;
}

static int* sym_slot(SymTab* t, const char* p, int len) {
    size_t mask = (size_t)t->nslots - 1;
    for (size_t i = sym_hash(p, len) & mask;; i = (i + 1) & mask) {
        int* slot = &t->slots[i];
        if (!*slot || (t->syms[*slot - 1].len == len && !memcmp(t->syms[*slot - 1].p, p, (size_t)len))) {
            return slot;
        }
    }
}

static Sym* sym_find(SymTab* t, const char* p, int len) {
    if (!t->nslots) {
        return NULL;
    }
    int* slot = sym_slot(t, p, len);
    return *slot ? &t->syms[*slot - 1] : NULL;
}

static Sym* sym_add(SymTab* t, const char* p, int len) {
    Sym* found = sym_find(t, p, len);
    if (found) {
        return found;
    }
    if (t->n == t->cap) {
        t->cap = t->cap ? t->cap * 2 : 64;
        t->syms = shrink_alloc(t->syms, sizeof(Sym) * (size_t)t->cap);
    }
    t->syms[t->n++] = (Sym){.p = p, .len = len};
    if (t->n * 2 >= t->nslots) {
        t->nslots = t->nslots ? t->nslots * 2 : 256;
        t->slots = shrink_alloc(t->slots, sizeof(int) * (size_t)t->nslots);
        memset(t->slots, 0, sizeof(int) * (size_t)t->nslots);
        for (int i = 0; i < t->n; i++) {
            *sym_slot(t, t->syms[i].p, t->syms[i].len) = i + 1;
        }
    } else {
        *sym_slot(t, p, len) = t->n;
    }
    return &t->syms[t->n - 1];
}

static void sym_clear(SymTab* t) {
    t->n = 0;
    if (t->nslots) {
        memset(t->slots, 0, sizeof(int) * (size_t)t->nslots);
    }
}

static void sym_free(SymTab* t) {
    free(t->syms);
    free(t->slots);
}

// k 番目の短い名前。先頭は英字、2 文字目からは数字と _ も使う
static void short_name(int k, char* out) {
    static const char chars[] = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_";
    int n = 0;
    out[n++] = chars[k % 52];
    for (k /= 52; k; k /= 63) {
        k--;
        out[n++] = chars[k % 63];
    }
    out[n] = 0;
}

static int by_uses(const void* a, const void* b) {
    const Sym* x = *(const Sym* const*)a;
    const Sym* y = *(const Sym* const*)b;
    if (x->uses != y->uses) {
        return x->uses < y->uses ? 1 : -1;
    }
    return (x > y) - (x < y); // 同数なら出現順にして出力を決定的にする
}

// 大域名に使ってはいけない C の記号。ジャッジの -O2 やリンカが名前で参照しうる
static bool is_libc_name(const char* name) {
    static const char* const names[] = {
        "abs", "cos", "sin", "tan", "exp", "log", "pow", "fma", "erf", "ffs", "div", "dup",
        "nan", "err", "end", "tee", "brk", "j0", "j1", "jn", "y0", "y1", "yn",
    };
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
        if (!strcmp(name, names[i])) {
            return true;
        }
    }
    return false;
}

// reserved にある名前を避けて、よく出る順に短い名前を割り当てる
static void assign_names(SymTab* t, SymTab* reserved) {
    Sym** order = shrink_alloc(NULL, sizeof(Sym*) * (size_t)(t->n + 1));
    for (int i = 0; i < t->n; i++) {
        order[i] = &t->syms[i];
    }
    qsort(order, (size_t)t->n, sizeof(Sym*), by_uses);
    int k = 0;
    for (int i = 0; i < t->n; i++) {
        do {
            short_name(k++, order[i]->name);
        } while (reserved && (sym_find(reserved, order[i]->name, (int)strlen(order[i]->name))
                || is_libc_name(order[i]->name)));
    }
    free(order);
}

typedef struct {
    char* p;
    size_t n, cap;
} Text;

static void put(Text* t, const char* s, size_t len) {
    if (t->n + len + 1 > t->cap) {
        t->cap = (t->n + len + 1) * 2;
        t->p = shrink_alloc(t->p, t->cap);
    }
    memcpy(t->p + t->n, s, len);
    t->n += len;
    t->p[t->n] = 0;
}

static void chop(Text* t, char c) {
    if (t->n && t->p[t->n - 1] == c) {
        t->p[--t->n] = 0;
    }
}

typedef struct {
    const char* p;
    int len;
} Line;

typedef struct {
    SymTab globals;  // 改名する大域名
    SymTab reserved; // そのまま残す大域名
    SymTab locals;   // 処理中の関数のローカル値とラベル
    SymTab types;    // 型名（% で始まるがローカル値ではない）
    int* group;      // 属性グループの番号 → 出力の番号（残す属性が無ければ -1）
    int ngroup;
    SymTab kept;     // 出力する属性グループの中身
    Text line;       // 組み立て中の行
} Shrink;

typedef enum {
    WALK_GLOBALS, // 大域名を数える
    WALK_LOCALS,  // ローカル値とラベルを数える
    WALK_WRITE,   // 短い名前で書き出す
} Walk;

static bool is_name_char(char c) {
    return isalnum((unsigned char)c) || c == '_' || c == '.' || c == '$' || c == '-';
}

static bool starts_with(const char* p, int len, const char* head) {
    size_t n = strlen(head);
    return (size_t)len >= n && !memcmp(p, head, n);
}

static bool contains(const char* p, int len, const char* needle) {
    return memmem(p, (size_t)len, needle, strlen(needle)) != NULL;
}

static bool word_in(const char* p, int len, const char* const* words, size_t count) {
    for (size_t i = 0; i < count; i++) {
        if ((int)strlen(words[i]) == len && !memcmp(words[i], p, (size_t)len)) {
            return true;
        }
    }
    return false;
}

// 落としても意味が変わらない（最適化の手掛かりだけの）引数・戻り値・関数の指定
static bool is_droppable(const char* p, int len) {
    static const char* const words[] = {
        "noundef", "nonnull", "dso_local", "local_unnamed_addr", "unnamed_addr", "immarg",
        "writeonly", "readonly", "readnone", "returned", "noalias", "nofree", "captures",
        "range", "initializes", "nofpclass", "dereferenceable", "dereferenceable_or_null",
        "allocptr", "allocalign", "writable", "dead_on_unwind",
    };
    return word_in(p, len, words, sizeof(words) / sizeof(words[0]));
}

// 開き括弧の位置から、対応する閉じ括弧の次の位置を返す
static int skip_group(const char* p, int len, int i) {
    int depth = 0;
    do {
        depth += p[i] == '(' || p[i] == '{';
        depth -= p[i] == ')' || p[i] == '}';
        i++;
    } while (i < len && depth);
    return i;
}

// 文字列リテラルの次の位置。引用符は \22 と書かれるので、次の " が終わり
static int skip_string(const char* p, int len, int i) {
    for (i++; i < len && p[i] != '"'; i++) {
    }
    return i < len ? i + 1 : len;
}

// 行頭がラベルの定義なら名前の長さを返す
static int label_len(const char* p, int len) {
    int i = 0;
    while (i < len && is_name_char(p[i])) {
        i++;
    }
    return i && i < len && p[i] == ':' ? i : 0;
}

static void walk_name(Shrink* s, const char* p, int len, char sigil, Walk walk) {
    Sym* sym = NULL;
    if (sigil == '@') {
        sym = sym_find(&s->globals, p, len);
        if (walk == WALK_GLOBALS) {
            if (sym) {
                sym->uses++;
            } else {
                sym_add(&s->reserved, p, len);
            }
        }
    } else if (!sym_find(&s->types, p, len)) {
        if (walk == WALK_LOCALS) {
            sym_add(&s->locals, p, len)->uses++;
        } else if (walk == WALK_WRITE) {
            sym = sym_find(&s->locals, p, len);
        }
    }
    if (walk == WALK_WRITE) {
        put(&s->line, &sigil, 1);
        if (sym) {
            put(&s->line, sym->name, strlen(sym->name));
        } else {
            put(&s->line, p, (size_t)len);
        }
    }
}

// 1 行を読み、数えるか、縮めた形を s->line に組み立てる
static void walk_line(Shrink* s, const char* p, int len, Walk walk) {
    Text* out = &s->line;
    out->n = 0;
    put(out, "", 0);
    int i = 0;
    int label = label_len(p, len);
    if (label) {
        if (walk == WALK_LOCALS) {
            Sym* sym = sym_add(&s->locals, p, label);
            sym->uses++;
            sym->defined = true;
        } else if (walk == WALK_WRITE) {
            Sym* sym = sym_find(&s->locals, p, label);
            put(out, sym->name, strlen(sym->name));
            put(out, ":", 1);
        }
        return; // ラベルの行の残りはコメントだけ
    }
    while (i < len && p[i] == ' ') {
        i++;
    }
    while (i < len) {
        char c = p[i];
        if (c == ';') {
            break;
        }
        if (c == '"') {
            int end = skip_string(p, len, i);
            put(out, p + i, (size_t)(end - i));
            i = end;
        } else if (c == '!') {
            // 命令や define に付くメタデータ: "!名前 !番号" か "!名前 !{...}"
            for (i++; i < len && is_name_char(p[i]); i++) {
            }
            while (i < len && p[i] == ' ') {
                i++;
            }
            if (i < len && p[i] == '!') {
                i++;
                if (i < len && p[i] == '{') {
                    i = skip_group(p, len, i);
                } else {
                    while (i < len && isdigit((unsigned char)p[i])) {
                        i++;
                    }
                }
            }
            chop(out, ' ');
            chop(out, ',');
        } else if (c == '#' && i + 1 < len && isdigit((unsigned char)p[i + 1])) {
            int group = 0;
            for (i++; i < len && isdigit((unsigned char)p[i]); i++) {
                group = group * 10 + (p[i] - '0');
            }
            int mapped = group < s->ngroup ? s->group[group] : -1;
            if (mapped < 0) {
                chop(out, ' ');
            } else {
                char ref[16];
                put(out, ref, (size_t)snprintf(ref, sizeof(ref), "#%d", mapped));
            }
        } else if (c == '%' || c == '@') {
            int start = ++i;
            if (i < len && p[i] == '"') {
                i = skip_string(p, len, i);
            } else {
                while (i < len && is_name_char(p[i])) {
                    i++;
                }
            }
            walk_name(s, p + start, i - start, c, walk);
        } else if (isalnum((unsigned char)c) || c == '_') {
            int start = i;
            while (i < len && (isalnum((unsigned char)p[i]) || p[i] == '_' || p[i] == '.')) {
                i++;
            }
            int n = i - start;
            if (n == 8 && !memcmp(p + start, "metadata", 8)) {
                error_plain("LLVM IR を縮小できません（メタデータを引数に取る命令があります）");
            }
            bool drop = is_droppable(p + start, n)
                || (n == 4 && !memcmp(p + start, "tail", 4));
            if (!drop) {
                put(out, p + start, (size_t)n);
                continue;
            }
            if (i < len && p[i] == '(') {
                i = skip_group(p, len, i);
            }
            if (i < len && p[i] == ' ') {
                i++;
            } else {
                chop(out, ' ');
            }
        } else {
            put(out, p + i, 1);
            i++;
        }
    }
    while (out->n && out->p[out->n - 1] == ' ') {
        chop(out, ' ');
    }
}

// load / store / alloca の align が型の自然な整列と同じなら落とす。
// 自然な整列は出力に残す target datalayout で決まる
static void drop_natural_align(Text* line) {
    char* align = NULL;
    for (char* p = line->p; (p = strstr(p, ", align ")); p++) {
        align = p;
    }
    if (!align) {
        return;
    }
    char* end;
    long n = strtol(align + 8, &end, 10);
    if (*end) {
        return;
    }
    const char* op = line->p;
    if (*op == '%') {
        const char* eq = strstr(op, " = ");
        op = eq ? eq + 3 : op;
    }
    if (!strncmp(op, "load ", 5)) {
        op += 5;
    } else if (!strncmp(op, "store ", 6)) {
        op += 6;
    } else if (!strncmp(op, "alloca ", 7)) {
        op += 7;
    } else {
        return;
    }
    if (!strncmp(op, "volatile ", 9)) {
        op += 9;
    }
    static const struct { const char* type; long align; } natural[] = {
        {"i64", 8}, {"ptr", 8}, {"double", 8}, {"i32", 4}, {"float", 4}, {"i16", 2},
        {"i8", 1}, {"i1", 1},
    };
    for (size_t i = 0; i < sizeof(natural) / sizeof(natural[0]); i++) {
        size_t len = strlen(natural[i].type);
        if (!strncmp(op, natural[i].type, len) && (op[len] == ',' || op[len] == ' ')) {
            if (n == natural[i].align) {
                *align = 0;
                line->n = (size_t)(align - line->p);
            }
            return;
        }
    }
}

// 属性グループのうち、意味や配置の最適化に効く属性だけを残す。
// ほか（memory、nounwind、mustprogress など）はジャッジの -O2 が推論し直す
static void read_attribute_group(Shrink* s, const char* p, int len) {
    static const char* const keep[] = {
        "noreturn", "cold", "noinline", "returns_twice", "null_pointer_is_valid",
        "nobuiltin", "strictfp", "noduplicate", "convergent",
        "\"no-builtins\"", "\"disable-tail-calls\"",
    };
    const char* open = memchr(p, '{', (size_t)len);
    const char* hash = memchr(p, '#', (size_t)len);
    if (!open || !hash) {
        return;
    }
    int group = atoi(hash + 1);
    if (group >= s->ngroup) {
        s->group = shrink_alloc(s->group, sizeof(int) * (size_t)(group + 1));
        while (s->ngroup <= group) {
            s->group[s->ngroup++] = -1;
        }
    }
    Text body = {0};
    put(&body, "", 0);
    for (int i = (int)(open - p) + 1; i < len && p[i] != '}';) {
        if (p[i] == ' ') {
            i++;
            continue;
        }
        int start = i;
        int name_end = 0;
        while (i < len && p[i] != ' ' && p[i] != '}') {
            if (p[i] == '=' && !name_end) {
                name_end = i;
            }
            if (p[i] == '"') {
                i = skip_string(p, len, i);
            } else if (p[i] == '(') {
                if (!name_end) {
                    name_end = i;
                }
                i = skip_group(p, len, i);
            } else {
                i++;
            }
        }
        int n = (name_end ? name_end : i) - start;
        if (word_in(p + start, n, keep, sizeof(keep) / sizeof(keep[0]))) {
            if (body.n) {
                put(&body, " ", 1);
            }
            put(&body, p + start, (size_t)(i - start));
        }
    }
    if (!body.n) {
        free(body.p);
        return;
    }
    // 中身が同じグループはまとめる。表が本文を指すので、本文は最後まで解放しない
    Sym* found = sym_find(&s->kept, body.p, (int)body.n);
    if (found) {
        free(body.p);
    } else {
        found = sym_add(&s->kept, body.p, (int)body.n);
    }
    s->group[group] = (int)(found - s->kept.syms);
}

// 出力しない行
static bool is_dropped_line(const char* p, int len) {
    return !len || *p == ';' || *p == '!' || starts_with(p, len, "attributes ")
        || starts_with(p, len, "source_filename ") || starts_with(p, len, "target triple ")
        || contains(p, len, "@llvm.experimental.noalias.scope.decl(");
}

static void write_line(Shrink* s, Line line, FILE* out) {
    walk_line(s, line.p, line.len, WALK_WRITE);
    drop_natural_align(&s->line);
    if (s->line.n) {
        fwrite(s->line.p, 1, s->line.n, out);
        fputc('\n', out);
    }
}

// define から } までを 1 つの名前空間として書き出す
static void write_function(Shrink* s, Line* lines, int count, FILE* out) {
    sym_clear(&s->locals);
    for (int i = 0; i < count; i++) {
        if (is_dropped_line(lines[i].p, lines[i].len)) {
            continue;
        }
        walk_line(s, lines[i].p, lines[i].len, WALK_LOCALS);
        const char* p = lines[i].p;
        const char* end = p + lines[i].len;
        while (p < end && *p == ' ') {
            p++;
        }
        if (i && p < end && *p == '%') {
            const char* e = ++p;
            while (e < end && is_name_char(*e)) {
                e++;
            }
            if (starts_with(e, (int)(end - e), " = ")) {
                sym_find(&s->locals, p, (int)(e - p))->defined = true;
            }
        }
        if (!i) {
            for (int k = 0; k < s->locals.n; k++) {
                s->locals.syms[k].defined = true; // 引数
            }
        }
    }
    // 定義の無い名前は、ラベルが印字されない入口ブロック（phi の引き元）
    Sym* entry = NULL;
    for (int i = 0; i < s->locals.n; i++) {
        if (!s->locals.syms[i].defined) {
            if (entry) {
                error_plain("LLVM IR を縮小できません（定義の無い値があります）");
            }
            entry = &s->locals.syms[i];
        }
    }
    assign_names(&s->locals, NULL);
    for (int i = 0; i < count; i++) {
        if (is_dropped_line(lines[i].p, lines[i].len)) {
            continue;
        }
        write_line(s, lines[i], out);
        if (!i && entry) {
            fprintf(out, "%s:\n", entry->name);
        }
    }
}

// @name = private ... / define internal ... の名前は、モジュールの外から見えない
static void collect_definition(Shrink* s, const char* p, int len) {
    const char* at = memchr(p, '@', (size_t)len);
    if (!at) {
        return;
    }
    const char* e = at + 1;
    while (e < p + len && is_name_char(*e)) {
        e++;
    }
    int rest = (int)(p + len - e);
    bool local = *p == '@'
        ? starts_with(e, rest, " = private ") || starts_with(e, rest, " = internal ")
        : starts_with(p, len, "define internal ") || starts_with(p, len, "define private ");
    if (local) {
        sym_add(&s->globals, at + 1, (int)(e - at - 1));
    }
}

void llvm_shrink_ir(const char* ir, size_t ir_len, FILE* out) {
    Shrink s = {0};
    Line* lines = NULL;
    int count = 0, cap = 0;
    for (const char* p = ir; p < ir + ir_len;) {
        const char* eol = memchr(p, '\n', (size_t)(ir + ir_len - p));
        const char* end = eol ? eol : ir + ir_len;
        if (count == cap) {
            cap = cap ? cap * 2 : 1024;
            lines = shrink_alloc(lines, sizeof(Line) * (size_t)cap);
        }
        lines[count++] = (Line){p, (int)(end - p)};
        p = end + 1;
    }
    for (int i = 0; i < count; i++) {
        const char* p = lines[i].p;
        int len = lines[i].len;
        if (starts_with(p, len, "attributes ")) {
            read_attribute_group(&s, p, len);
        } else if (starts_with(p, len, "define ") || (len && *p == '@')) {
            collect_definition(&s, p, len);
        } else if (len && *p == '%') {
            const char* e = p + 1;
            while (e < p + len && is_name_char(*e)) {
                e++;
            }
            if (starts_with(e, (int)(p + len - e), " = type ")) {
                sym_add(&s.types, p + 1, (int)(e - p - 1));
            }
        }
    }
    for (int i = 0; i < count; i++) {
        if (!is_dropped_line(lines[i].p, lines[i].len)) {
            walk_line(&s, lines[i].p, lines[i].len, WALK_GLOBALS);
        }
    }
    assign_names(&s.globals, &s.reserved);
    for (int i = 0; i < count; i++) {
        if (is_dropped_line(lines[i].p, lines[i].len)) {
            continue;
        }
        if (starts_with(lines[i].p, lines[i].len, "define ")) {
            int end = i;
            while (end < count - 1 && !(lines[end].len == 1 && *lines[end].p == '}')) {
                end++;
            }
            write_function(&s, lines + i, end - i + 1, out);
            i = end;
        } else {
            sym_clear(&s.locals);
            write_line(&s, lines[i], out);
        }
    }
    for (int i = 0; i < s.kept.n; i++) {
        fprintf(out, "attributes #%d = { %.*s }\n", i, s.kept.syms[i].len, s.kept.syms[i].p);
        free((char*)s.kept.syms[i].p);
    }
    free(lines);
    free(s.group);
    free(s.line.p);
    sym_free(&s.globals);
    sym_free(&s.reserved);
    sym_free(&s.locals);
    sym_free(&s.types);
    sym_free(&s.kept);
}
