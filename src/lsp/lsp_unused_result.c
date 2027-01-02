#include "lsp_diagnostics.h"
#include "typecheck/typecheck_internal.h"

// ===== 使われない返り値の警告 =====
//
// 式だけの文のうち、値が `void` でなく、評価しても観測できる効果が
// 無いもの（`a.sorted` や `f(x)`、`a + b`）を severity Warning で出す
// （LSP だけ。コンパイラの診断と挙動は変えない）。
//
// 型検査の前に利用者が書いた式文を控え、型検査の後で呼び出し先が
// 決まった木を読んで効果の有無を調べる。効果は次のもの。
//   - 入出力と終了
//   - 呼び出し元から見える場所への書き込み（グローバル、`rw` 引数と
//     `self`、捕捉した変数、参照クラスのオブジェクト、文の外の変数）
//   - 呼び先が分からない関数値の呼び出し
// 分からないものは効果があると数え、警告しない（誤報を避ける）。
//
// 関数ごとの要約は「引数によらない効果があるか」「書き換える借用引数」
// 「呼ぶ関数値の引数」の3つで、固定点で求める。`a.map(f)` は map が
// f を呼ぶだけなので、f に効果が無ければ効果が無い。
// prelude の中の `exit` で終わる文の並びは実行時エラーの経路なので、
// 効果に数えない（`a.pop` の空配列の検査など）。

typedef struct FnInfo FnInfo;
struct FnInfo {
    Function* fn;
    FnInfo* next; // 見つけた順
    bool impure;
    uint64_t writes; // 書き換える借用引数
    uint64_t calls;  // 呼び出す関数値の引数
    bool prepared;
    PtrMap fresh;  // 名前つきローカル → 常に新しく作った実体か
    PtrMap bound;  // ローカル → 束縛された関数
    Type* discard_type; // この関数の `_` の型
    bool discard_mixed;
    int returns_fresh; // 0 未判定、1 はい、2 いいえ、3 判定中
};

typedef struct {
    FnInfo* info;
    bool summary; // 関数の要約を作っている（false は文1つの評価）
    bool effect;
    bool temp_write; // その場で作った値だけを書き換えた
    uint64_t writes;
    uint64_t calls;
    PtrMap seen;
    // 一時スロットは文ごとに使い回すので、走査の順に対応を更新する
    PtrMap alias;      // 場所を借りた一時スロット → 元の場所
    PtrMap temp_fresh; // 作ったばかりの実体を持つ一時スロット
} Scan;

// 利用者が書いた式文
typedef struct {
    Node* node;
    Token* first;
    Token* last;
    NodeKind kind; // 型検査前の種類
    const char* name; // 呼び出し・メソッド・変数の名前
    int name_len;
    const char* root; // メソッドの連鎖の根の変数名（無ければ NULL）
    int root_len;
    bool var_receiver; // 受け手が変数やフィールドそのもの
    // 型検査の後の判定。実体化した本体が複数あるときは全てで一致した場合だけ警告する
    int warned;
    int kept;
    bool temp;     // 一時値の書き換え
    bool funcref;  // 呼んでいない関数名
    bool method;   // 括弧を省いたメソッド呼び出し
    int nparams;
    bool assignable; // `根 = ...` の修正案を出せる
    bool discardable; // `_ = ...` の修正案を出せる
} ExprStmt;

static const char* src_text;
static long src_len;
static ExprStmt* stmts;
static long stmt_count;
static long stmt_cap;
static PtrMap stmt_by_node;  // 文の根 → 番号 + 1
static PtrMap stmt_by_first; // 先頭のトークン → 番号 + 1（実体化の複製用）
static PtrMap infos;
static FnInfo* info_head;
static FnInfo* info_tail;
static PtrMap parents; // ラムダ → 作った関数

// 利用者の関数が本文で占める範囲。型検査がエラーを出した関数は
// 効果が分からないので、呼び出しを警告しない
typedef struct {
    long start;
    long end;
} Span;
static Span* spans;
static long span_count; // 型検査の後は、エラーを含む範囲だけ
static long span_cap;

static char multi_marker; // 束縛が1つに決まらない印
static char not_fresh_marker;
static char fresh_marker;

static const void* slot_key(int offset) {
    return (const void*)((intptr_t)offset + 1);
}

static bool in_source(const char* p) {
    uintptr_t u = (uintptr_t)p;
    return u >= (uintptr_t)src_text && u < (uintptr_t)src_text + (uintptr_t)src_len;
}

// 利用者の本文でのトークンの範囲。本文のトークンでなければ false
static bool token_range(const Token* t, long* start, long* end) {
    if (!t) {
        return false;
    }
    if (t->kind == TK_STR) {
        if (t->val <= 0 || t->val > src_len) {
            return false;
        }
        *start = t->val - 1;
        *end = *start + t->src_len;
    } else {
        if (!t->str || !in_source(t->str)) {
            return false;
        }
        *start = (long)(t->str - src_text);
        *end = *start + t->len;
    }
    return *end <= src_len;
}

static bool name_is(const char* name, int len, const char* s) {
    return name && (int)strlen(s) == len && !memcmp(name, s, (size_t)len);
}

static bool name_in(const char* name, int len, const char* const* list) {
    for (; *list; list++) {
        if (name_is(name, len, *list)) {
            return true;
        }
    }
    return false;
}

// 副作用のために返り値を捨てて呼ぶことが多い名前
static bool is_side_effect_name(const char* name, int len) {
    static const char* const names[] = { "pop", "pop_front", "pop_back", "pop_min", "pop_max",
        "remove", "erase", "discard", "merge", "unite", "add", "insert", "chmin", "chmax", NULL };
    return name_in(name, len, names);
}

static bool is_nondestructive_name(const char* name, int len) {
    static const char* const names[] = { "sorted", "sorted_by", "sorted_with", "rev", "unique",
        "cumsum", "compress", "map", "filter", "scan", "upper", "lower", "strip", "replace", "split", "join",
        "slice", NULL };
    return name_in(name, len, names);
}

static bool is_reference_type(Type* t) {
    return t && t->kind == TY_CLASS && !type_is_value_class(t) && !is_str_type(t) && !type_is_enum_class(t);
}

// ---- 型検査の前: 式文を控える ----

static bool is_expression_kind(NodeKind kind) {
    switch (kind) {
    case ND_FUNCALL: case ND_MCALL: case ND_VCALL: case ND_MEMBER: case ND_BINOP:
    case ND_UNARY: case ND_INDEX: case ND_SAFEIDX: case ND_SLICE: case ND_LVAR:
    case ND_GVAR: case ND_CAPVAR: case ND_NUM: case ND_FLOAT: case ND_BOOL:
    case ND_INFLIT: case ND_FSTR: case ND_ARRAY: case ND_TUPLE: case ND_DICTLIT:
    case ND_COMPREHENSION: case ND_CONDITIONAL: case ND_CHAIN: case ND_LEN:
    case ND_MINMAX: case ND_FUNCREF: case ND_LAMBDA: case ND_PLACEHOLDER:
        return true;
    default:
        return false;
    }
}

static void collect_stmt(Node* n, void* ctx) {
    (void)ctx;
    long start, end, last_start, last_end;
    if (!n->stmt_first || !is_expression_kind(n->kind)
            || !token_range(n->stmt_first, &start, &end)
            || !token_range(n->stmt_last, &last_start, &last_end) || last_end <= start) {
        return;
    }
    // 文字列だけの文はコメント代わりに書かれる
    if (n->stmt_first == n->stmt_last && n->stmt_first->kind == TK_STR) {
        return;
    }
    if (ptr_map_get(&stmt_by_first, n->stmt_first)) {
        return;
    }
    if (stmt_count == stmt_cap) {
        stmt_cap = stmt_cap ? stmt_cap * 2 : 32;
        stmts = realloc(stmts, sizeof(ExprStmt) * (size_t)stmt_cap);
    }
    ExprStmt* s = &stmts[stmt_count++];
    memset(s, 0, sizeof(*s));
    s->node = n;
    s->first = n->stmt_first;
    s->last = n->stmt_last;
    s->kind = n->kind;
    s->name = n->name;
    s->name_len = n->len;
    if (n->kind == ND_VCALL && n->left_child) {
        s->name = n->left_child->name;
        s->name_len = n->left_child->len;
    }
    if (n->kind == ND_MCALL || n->kind == ND_MEMBER) {
        Node* recv = n->left_child;
        Node* place = recv;
        while (place && (place->kind == ND_MEMBER || place->kind == ND_INDEX)) {
            place = place->left_child;
        }
        s->var_receiver = place && (place->kind == ND_LVAR || place->kind == ND_GVAR || place->kind == ND_CAPVAR)
            && (recv->kind == place->kind || recv->kind == ND_INDEX);
        Node* root = n;
        while (root && (root->kind == ND_MCALL || root->kind == ND_MEMBER)) {
            root = root->left_child;
        }
        if (root && (root->kind == ND_LVAR || root->kind == ND_GVAR) && root->tok == n->stmt_first
                && root->name) {
            s->root = root->name;
            s->root_len = root->len;
        }
    }
    ptr_map_put(&stmt_by_node, n, (void*)(intptr_t)stmt_count);
    ptr_map_put(&stmt_by_first, n->stmt_first, (void*)(intptr_t)stmt_count);
}

static void extend_span(Span* s, const Token* t) {
    long start, end;
    if (token_range(t, &start, &end)) {
        s->start = start < s->start ? start : s->start;
        s->end = end > s->end ? end : s->end;
    }
}

static void span_node(Node* n, void* ctx) {
    extend_span(ctx, n->tok);
    extend_span(ctx, n->stmt_first);
    extend_span(ctx, n->stmt_last);
}

static void collect_span(Function* fn) {
    Span s = { LONG_MAX, -1 };
    extend_span(&s, fn->name_tok);
    ast_walk_once(fn->body, span_node, &s);
    if (s.end < 0) {
        return;
    }
    if (span_count == span_cap) {
        span_cap = span_cap ? span_cap * 2 : 32;
        spans = realloc(spans, sizeof(Span) * (size_t)span_cap);
    }
    spans[span_count++] = s;
}

static void keep_broken_spans(void) {
    long kept = 0;
    for (long i = 0; i < span_count; i++) {
        for (int j = 0; j < error_diag_count; j++) {
            const ErrorDiag* d = &error_diags[j];
            if (d->has_pos && d->src == src_text && d->start >= spans[i].start && d->start <= spans[i].end) {
                spans[kept++] = spans[i];
                break;
            }
        }
    }
    span_count = kept;
}

typedef struct {
    bool found;
} BrokenScan;

static void find_broken(Node* n, void* ctx) {
    BrokenScan* b = ctx;
    long start, end;
    if (b->found || !token_range(n->tok, &start, &end)) {
        return;
    }
    for (long i = 0; i < span_count; i++) {
        b->found |= start >= spans[i].start && start < spans[i].end;
    }
}

static bool has_type_error(Function* fn) {
    if (!span_count || fn->from_prelude || fn->is_script) {
        return false;
    }
    BrokenScan b = { false };
    ast_walk_once(fn->body, find_broken, &b);
    return b.found;
}

void lsp_collect_expression_statements(Function* user_prog, const char* text) {
    src_text = text;
    src_len = (long)strlen(text);
    stmt_count = 0;
    span_count = 0;
    for (Function* f = user_prog; f; f = f->next) {
        ast_walk_once(f->body, collect_stmt, NULL);
        if (!f->is_script) {
            collect_span(f);
        }
    }
}

// ---- 型検査の後: 効果を調べる ----

static FnInfo* info_of(Function* fn) {
    FnInfo* info = ptr_map_get(&infos, fn);
    if (info) {
        return info;
    }
    info = calloc(1, sizeof(FnInfo));
    info->fn = fn;
    // 本体を検査していない関数は中身が分からない
    info->impure = !fn_body_checked(fn) || has_type_error(fn);
    ptr_map_put(&infos, fn, info);
    if (info_tail) {
        info_tail->next = info;
    } else {
        info_head = info;
    }
    info_tail = info;
    return info;
}

static Node* last_of(Node* n) {
    while (n && n->next) {
        n = n->next;
    }
    return n;
}

// 値をそのまま届ける包みを外す
static Node* strip_value(Node* n) {
    while (n) {
        if (n->kind == ND_BLOCK && !n->comp_block) {
            n = last_of(n->body);
        } else if (n->kind == ND_COPY || n->kind == ND_TCOPY || n->kind == ND_VCOPY) {
            n = n->left_child;
        } else {
            break;
        }
    }
    return n;
}

static bool is_fresh_value(Node* v, int depth);

typedef struct {
    bool all;
    bool any;
    int depth;
} ReturnScan;

static void scan_return(Node* n, void* ctx) {
    ReturnScan* r = ctx;
    if (n->kind == ND_RETURN) {
        r->any = true;
        r->all = r->all && n->left_child && is_fresh_value(n->left_child, r->depth);
    }
}

static bool returns_fresh(Function* fn, int depth) {
    FnInfo* info = info_of(fn);
    if (info->returns_fresh == 0 && depth < 8) {
        info->returns_fresh = 3;
        ReturnScan r = { true, false, depth + 1 };
        if (fn_body_checked(fn)) {
            ast_walk_once(fn->body, scan_return, &r);
        }
        info->returns_fresh = r.any && r.all ? 1 : 2;
    }
    return info->returns_fresh == 1;
}

// どこからも参照されていない、作ったばかりの実体を返す式か
static bool is_fresh_value(Node* v, int depth) {
    while (v && v->kind == ND_BLOCK) {
        v = last_of(v->body);
    }
    if (!v) {
        return false;
    }
    if (v->kind == ND_CONDITIONAL) {
        return is_fresh_value(v->then, depth) && is_fresh_value(v->els, depth);
    }
    if (v->kind == ND_FUNCALL && v->klass && !v->builtin) {
        return true;
    }
    if ((v->kind == ND_FUNCALL || v->kind == ND_MCALL || v->kind == ND_MEMBER) && v->func) {
        return returns_fresh(v->func, depth);
    }
    return false;
}

static void bind_function(PtrMap* bound, int offset, Function* target) {
    void* value = target ? (void*)target : (void*)&multi_marker;
    void* old = ptr_map_get(bound, slot_key(offset));
    ptr_map_put(bound, slot_key(offset), old && old != value ? (void*)&multi_marker : value);
}

static void prepare_node(Node* n, void* ctx) {
    FnInfo* info = ctx;
    if ((n->kind == ND_LAMBDA || n->kind == ND_FUNCREF) && n->func && n->func->is_lambda
            && n->func != info->fn) {
        ptr_map_put(&parents, n->func, info->fn);
    }
    // `_` はふつうの変数なので、`_ = 式` は型が合うときだけ書ける
    if ((n->kind == ND_LVAR || n->kind == ND_GVAR || n->kind == ND_CAPVAR)
            && n->name && n->len == 1 && n->name[0] == '_' && n->type) {
        if (info->discard_type && !type_equals(info->discard_type, n->type)) {
            info->discard_mixed = true;
        }
        info->discard_type = n->type;
    }
    if (n->kind != ND_ASSIGN || n->multi_free || n->multi_save || !n->left_child) {
        return;
    }
    Node* left = n->left_child;
    if (left->kind != ND_LVAR) {
        return;
    }
    Node* value = strip_value(n->right_child);
    Function* target = value && (value->kind == ND_LAMBDA || value->kind == ND_FUNCREF) ? value->func : NULL;
    bind_function(&info->bound, left->offset, target);
    if (!left->name) {
        return;
    }
    bool fresh = n->right_child && is_fresh_value(n->right_child, 0)
        && ptr_map_get(&info->fresh, slot_key(left->offset)) != &not_fresh_marker;
    ptr_map_put(&info->fresh, slot_key(left->offset), fresh ? &fresh_marker : &not_fresh_marker);
}

// コンパイラが一時スロットへ退避した場所や、作ったばかりの実体を控える
static void note_temp(Scan* s, Node* n) {
    Node* left = n->left_child;
    if (left->kind != ND_LVAR || left->name) {
        return;
    }
    Node* value = strip_value(n->right_child);
    bool place = value && (n->no_bind_copy || n->transfer_kind == TRANSFER_BORROW)
        && (value->kind == ND_LVAR || value->kind == ND_GVAR || value->kind == ND_CAPVAR
            || value->kind == ND_INDEX || value->kind == ND_MEMBER || value->kind == ND_UNARY)
        && !(value->kind == ND_LVAR && value->offset == left->offset);
    ptr_map_put(&s->alias, slot_key(left->offset), place ? value : NULL);
    bool fresh = n->right_child && is_fresh_value(n->right_child, 0);
    ptr_map_put(&s->temp_fresh, slot_key(left->offset), fresh ? &fresh_marker : NULL);
}

static void prepare(FnInfo* info) {
    if (!info->prepared) {
        info->prepared = true;
        if (fn_body_checked(info->fn)) {
            ast_walk_once(info->fn->body, prepare_node, info);
        }
    }
}

static int param_index(const Function* fn, int offset) {
    int pi = layout_param_index(offset);
    return pi >= 0 && pi < fn->nparams && pi < MAX_PARAMS && offset == layout_param_offset(pi) ? pi : -1;
}

static Function* resolve_capture(FnInfo* info, Capture* c, int depth) {
    Function* parent = ptr_map_get(&parents, info->fn);
    if (!parent || !c || depth > 16) {
        return NULL;
    }
    FnInfo* up = info_of(parent);
    prepare(up);
    if (c->src_is_env) {
        return resolve_capture(up, c->src_cap, depth + 1);
    }
    if (parent->is_lambda && parent->local_def_self_offset && c->src_offset == parent->local_def_self_offset) {
        return parent;
    }
    void* bound = ptr_map_get(&up->bound, slot_key(c->src_offset));
    return bound && bound != &multi_marker ? bound : NULL;
}

// 関数値の式が指す関数。決まらなければ NULL
static Function* resolve_function(FnInfo* info, Node* v) {
    v = strip_value(v);
    if (!v) {
        return NULL;
    }
    if (v->kind == ND_LAMBDA || v->kind == ND_FUNCREF) {
        return v->func;
    }
    Function* fn = info->fn;
    prepare(info);
    if (v->kind == ND_LVAR) {
        if (fn->is_lambda && fn->local_def_self_offset && v->offset == fn->local_def_self_offset) {
            return fn;
        }
        void* bound = ptr_map_get(&info->bound, slot_key(v->offset));
        return bound && bound != &multi_marker ? bound : NULL;
    }
    if (v->kind == ND_CAPVAR) {
        for (Capture* c = fn->captures; c; c = c->next) {
            if (c->env_offset == v->offset) {
                return resolve_capture(info, c, 0);
            }
        }
    }
    return NULL;
}

static void write_place(Scan* s, Node* place, bool through_reference, int depth);

// 利用者の `*p` か。型検査が作る間接参照（交換の一時スロットと __at__ の
// 戻り値）への書き込みは、アドレスを取る地点（addr_written）で数える
static bool is_user_deref(const Node* place) {
    const Node* p = place->left_child;
    bool computed = false;
    while (p && p->kind == ND_BINOP) {
        p = p->left_child;
        computed = true;
    }
    return !p || computed || p->kind == ND_GVAR || p->kind == ND_CAPVAR || (p->kind == ND_LVAR && p->name);
}

// 一時値への書き込みかどうかを含めて、書き込み先の根を分類する
static void write_place(Scan* s, Node* place, bool through_reference, int depth) {
    Function* fn = s->info->fn;
    int shared = through_reference ? 1 : 0;
    // 参照クラスをたどるのが、根の直下の1回だけか
    bool last_shared = through_reference;
    prepare(s->info);
    for (int steps = 0; place && steps < 64; steps++) {
        if (place->kind == ND_ASSIGN) {
            place = place->right_child;
        } else if (place->kind == ND_BLOCK && !place->comp_block) {
            place = last_of(place->body);
        } else if (place->kind == ND_UNARY && place->op.unop == OP_ADDR) {
            place = place->left_child;
        } else if (place->kind == ND_INDEX || place->kind == ND_TINDEX
                || (place->kind == ND_RANGESUM && place->val >= 3)) {
            last_shared = false;
            place = place->left_child;
        } else if (place->kind == ND_MEMBER && !place->func) {
            Type* owner = place->left_child ? place->left_child->type : NULL;
            last_shared = !owner || is_reference_type(owner);
            shared += last_shared;
            place = place->left_child;
        } else if (place->kind == ND_LVAR && !place->name && ptr_map_get(&s->alias, slot_key(place->offset))
                && param_index(fn, place->offset) < 0) {
            place = ptr_map_get(&s->alias, slot_key(place->offset));
        } else {
            break;
        }
    }
    bool root_only = shared == 1 && last_shared;
    if (!place) {
        s->effect = true;
        return;
    }
    if (place->kind == ND_GVAR) {
        // 呼び出し先が 1文字 str のキャッシュを埋めても、呼び出し元から見た値は
        // 変わらない。`#[memo]` のキャッシュは、温めるために結果を捨てて呼ぶので数える
        if (!s->summary || !(place->len >= 11 && !memcmp(place->name, "__char_strs", 11))) {
            s->effect = true;
        }
        return;
    }
    if (place->kind == ND_UNARY && place->op.unop == OP_DEREF) {
        s->effect |= is_user_deref(place);
        return;
    }
    if (place->kind == ND_CAPVAR) {
        s->effect = true;
        return;
    }
    if (place->kind != ND_LVAR) {
        // 呼び出しの結果や演算の結果など
        if (shared == 0 || (root_only && is_fresh_value(place, 0))) {
            s->temp_write = true;
        } else {
            s->effect = true;
        }
        return;
    }
    int pi = param_index(fn, place->offset);
    if (pi >= 0 && (fn->param_borrow[pi] == BORROW_RW || (fn->klass && pi == 0))) {
        if (s->summary && (shared == 0 || root_only)) {
            s->writes |= 1ULL << pi;
        } else {
            s->effect = true;
        }
        return;
    }
    bool fresh = ptr_map_get(place->name ? &s->info->fresh : &s->temp_fresh, slot_key(place->offset))
        == &fresh_marker;
    if (!place->name) {
        if (shared == 0 || (root_only && fresh)) {
            s->temp_write = true;
        } else {
            s->effect = true;
        }
        return;
    }
    if (!s->summary || (shared > 0 && !(root_only && fresh && pi < 0))) {
        s->effect = true;
        return;
    }
    if (is_borrow_local(fn, place->offset)) {
        // ループ変数の中身への書き込みは、反復対象への書き込み
        if (depth >= 8) {
            s->effect = true;
            return;
        }
        void* it = NULL;
        Node* source;
        while ((source = next_borrow_source(fn, place, &it))) {
            write_place(s, source, false, depth + 1);
        }
    }
}

// 関数値の引数を呼び先が呼ぶ
static void call_argument(Scan* s, Node* arg) {
    Function* target = resolve_function(s->info, arg);
    if (target) {
        FnInfo* t = info_of(target);
        if (t->impure || t->writes || t->calls) {
            s->effect = true;
        }
        return;
    }
    Node* v = strip_value(arg);
    int pi = v && v->kind == ND_LVAR ? param_index(s->info->fn, v->offset) : -1;
    if (pi >= 0 && s->summary && !ptr_map_get(&s->info->bound, slot_key(v->offset))) {
        s->calls |= 1ULL << pi;
    } else {
        s->effect = true;
    }
}

// 辞書の読み取りの融合で使う探査は、使っていない末尾の枠を作業領域にするだけ
static bool is_read_probe(const Function* fn) {
    return fn->from_prelude && name_is(fn->name, fn->len, "__probe_read__");
}

// callee の要約を呼び出し地点の引数へ当てはめる。self はメソッドの受け手、
// first は args の先頭が対応する引数番号
static void apply_call(Scan* s, Function* callee, Node* self, Node* args, int first, bool construct) {
    if (is_read_probe(callee)) {
        return;
    }
    FnInfo* c = info_of(callee);
    if (c->impure) {
        s->effect = true;
        return;
    }
    uint64_t used = c->writes | c->calls;
    for (int i = 0; i < MAX_PARAMS && used >> i; i++) {
        if (!(used >> i & 1) || (construct && i == 0)) {
            continue;
        }
        Node* arg = NULL;
        if (i == 0 && self) {
            arg = self;
        } else if (i >= first) {
            arg = args;
            for (int k = first; k < i && arg; k++) {
                arg = arg->next;
            }
        }
        if (!arg) {
            s->effect = true;
            continue;
        }
        if (c->writes >> i & 1) {
            write_place(s, arg, is_reference_type(arg->type), 0);
        }
        if (c->calls >> i & 1) {
            call_argument(s, arg);
        }
    }
}

static void visit_builtin(Scan* s, Node* n) {
    switch (n->builtin) {
    case BUILTIN_WRITE_FILE_CHARS: case BUILTIN_STDERR_CHARS: case BUILTIN_EXIT:
    case BUILTIN_READ_STDIN_CHARS: case BUILTIN_STDIN_CHAR: case BUILTIN_PRINT_INT:
    case BUILTIN_PRINT_STR: case BUILTIN_PRINT_INT_NONL: case BUILTIN_READ_FILE_CHARS:
        s->effect = true;
        return;
    case BUILTIN_ARRAY_SHRINK: case BUILTIN_STR_ARRAY_SHRINK:
        write_place(s, n->args, false, 0);
        return;
    case BUILTIN_STR_PIN: case BUILTIN_STR_OWN:
        return;
    default:
        for (Node* a = n->args; a; a = a->next) {
            if (a->kind == ND_UNARY && a->op.unop == OP_ADDR) {
                write_place(s, a->left_child, false, 0);
            }
        }
    }
}

static void scan_list(Scan* s, Node* list);

static bool is_exit_call(const Node* n) {
    return n->kind == ND_FUNCALL && !n->klass
        && (n->builtin == BUILTIN_EXIT || name_is(n->name, n->len, "exit"));
}

// prelude の、戻らずに終了する関数（実行時エラーの報告）
static bool never_returns(Function* fn) {
    if (!fn->from_prelude || !fn_body_checked(fn)) {
        return false;
    }
    Node* body = fn->body;
    if (body && body->kind == ND_BLOCK && !body->next) {
        body = body->body;
    }
    for (Node* n = body; n; n = n->next) {
        if (is_exit_call(n)) {
            return true;
        }
    }
    return false;
}

static void scan_node(Scan* s, Node* n) {
    if (ptr_map_get(&s->seen, n)) {
        return;
    }
    ptr_map_put(&s->seen, n, n);
    switch (n->kind) {
    case ND_INPUT:
    case ND_CASE_RESET:
        s->effect = true;
        break;
    case ND_LAMBDA:
        if (n->func && n->func != s->info->fn) {
            ptr_map_put(&parents, n->func, s->info->fn);
        }
        break;
    case ND_ASSIGN:
        if (n->multi_free || n->multi_save || !n->left_child) {
            break;
        }
        note_temp(s, n);
        // 文の中の素の変数への代入は、コンパイラが足した一時スロットや
        // 内包表記の変数への束縛
        if (s->summary || (n->left_child->kind != ND_LVAR)) {
            write_place(s, n->left_child, false, 0);
        }
        break;
    case ND_APPEND:
        write_place(s, n->left_child, false, 0);
        break;
    case ND_EXCHANGE:
    case ND_EXCHANGE_SLOTS:
        write_place(s, n->left_child, false, 0);
        write_place(s, n->right_child, false, 0);
        break;
    case ND_UNARY:
        if (n->op.unop == OP_ADDR && n->addr_written) {
            write_place(s, n->left_child, false, 0);
        }
        break;
    case ND_FUNCALL:
        if (n->debug_call) {
            s->effect = true;
        } else if (n->builtin) {
            visit_builtin(s, n);
        } else if (n->klass) {
            // str の構築の書き込みは、新しい実体だけに及ぶ
            if (n->func && !is_str_type(n->type)) {
                apply_call(s, n->func, NULL, n->args, 1, true);
            }
        } else if (n->func) {
            // 文として直接呼ぶのは、終了させるため
            if (!s->summary && never_returns(n->func)) {
                s->effect = true;
            }
            apply_call(s, n->func, NULL, n->args, 0, false);
        } else {
            s->effect = true;
        }
        break;
    case ND_MCALL:
    case ND_MEMBER:
        if (n->builtin) {
            visit_builtin(s, n);
        } else if (n->func) {
            apply_call(s, n->func, n->left_child, n->kind == ND_MCALL ? n->args : NULL, 1, false);
        } else if (n->kind == ND_MCALL) {
            s->effect = true;
        }
        break;
    case ND_VCALL: {
        // prelude のコンテナが持つ関数（演算・比較・既定値）は、値を作るだけ
        if (s->info->fn->from_prelude && n->left_child && n->left_child->kind == ND_MEMBER) {
            break;
        }
        Function* target = n->vcall_target ? n->vcall_target : resolve_function(s->info, n->left_child);
        if (target) {
            apply_call(s, target, NULL, n->args, 0, false);
        } else {
            call_argument(s, n->left_child);
        }
        break;
    }
    case ND_FUNCREF:
        break;
    default:
        if (n->func) {
            FnInfo* c = info_of(n->func);
            if (c->impure || c->writes || c->calls) {
                s->effect = true;
            }
        }
        break;
    }
    if (n->extreme_store) {
        write_place(s, n->extreme_store, false, 0);
    }
    Node* children[] = { n->left_child, n->right_child, n->cond, n->then, n->els,
        n->init, n->inc, n->body, n->args, n->named_args, n->loop_wb };
    for (size_t i = 0; i < sizeof(children) / sizeof(*children); i++) {
        scan_list(s, children[i]);
    }
}

static void scan_list(Scan* s, Node* list) {
    // prelude の `exit` で終わる並びは実行時エラーの経路
    if (s->summary && s->info->fn->from_prelude) {
        for (Node* n = list; n; n = n->next) {
            if (is_exit_call(n)) {
                return;
            }
        }
    }
    for (Node* n = list; n; n = n->next) {
        scan_node(s, n);
    }
}

static void free_scan(Scan* s) {
    ptr_map_free(&s->seen);
    ptr_map_free(&s->alias);
    ptr_map_free(&s->temp_fresh);
}

static bool summarize(FnInfo* info) {
    if (!fn_body_checked(info->fn)) {
        return false;
    }
    Scan s = { .info = info, .summary = true };
    scan_list(&s, info->fn->body);
    free_scan(&s);
    bool changed = (s.effect && !info->impure) || (s.writes & ~info->writes) || (s.calls & ~info->calls);
    info->impure |= s.effect;
    info->writes |= s.writes;
    info->calls |= s.calls;
    return changed;
}

typedef struct {
    bool effect;
    bool temp_write;
} StmtEffect;

static StmtEffect statement_effect(FnInfo* info, Node* n) {
    Scan s = { .info = info };
    Node* next = n->next;
    n->next = NULL;
    scan_list(&s, n);
    n->next = next;
    free_scan(&s);
    return (StmtEffect){ s.effect, s.temp_write };
}

static ExprStmt* stmt_of(Node* n) {
    intptr_t index = (intptr_t)ptr_map_get(&stmt_by_node, n);
    if (!index && n->stmt_first) {
        index = (intptr_t)ptr_map_get(&stmt_by_first, n->stmt_first);
    }
    return index ? &stmts[index - 1] : NULL;
}

// `根 = 式` と書けるか（型が同じで、その関数から書き換えられる変数）
static bool root_assignable(const ExprStmt* e, Function* fn, Node* n) {
    if (!e->root) {
        return false;
    }
    Node* root = n;
    for (int steps = 0; root && steps < 64; steps++) {
        if (root->kind == ND_MCALL || root->kind == ND_MEMBER) {
            root = root->left_child;
        } else if (root->kind == ND_COPY || (root->kind == ND_UNARY && root->op.unop == OP_ADDR)) {
            root = root->left_child;
        } else {
            break;
        }
    }
    if (!root || !root->name || root->len != e->root_len || memcmp(root->name, e->root, (size_t)root->len)
            || !root->type || !n->type || !type_equals(root->type, n->type)) {
        return false;
    }
    if (root->kind == ND_LVAR) {
        int pi = param_index(fn, root->offset);
        return pi < 0 || fn->param_borrow[pi] == BORROW_RW;
    }
    return root->kind == ND_GVAR && fn->is_script;
}

static void judge(ExprStmt* e, FnInfo* info, Node* n) {
    Function* fn = info->fn;
    Type* type = n->type;
    if (!type && (n->kind == ND_FUNCALL || n->kind == ND_MCALL || n->kind == ND_MEMBER) && n->func) {
        type = n->func->return_type;
    }
    bool funcref = n->kind == ND_FUNCREF && (e->kind == ND_LVAR || e->kind == ND_GVAR
        || e->kind == ND_FUNCREF);
    // 副作用のために呼ぶ名前と、型の決まらない文は対象外
    bool call = e->kind == ND_FUNCALL || e->kind == ND_MCALL || e->kind == ND_MEMBER
        || e->kind == ND_VCALL;
    if (!type || type->kind == TY_UNKNOWN || (call && is_side_effect_name(e->name, e->name_len))) {
        e->kept++;
        return;
    }
    StmtEffect effect = statement_effect(info, n);
    bool temp = effect.temp_write && e->kind == ND_MCALL && !e->var_receiver;
    if (effect.effect || (type->kind == TY_VOID && !temp)) {
        e->kept++;
        return;
    }
    prepare(info);
    bool assignable = !temp && root_assignable(e, fn, n);
    bool discardable = !temp && !funcref && type->kind != TY_FUNC && !info->discard_mixed
        && (!info->discard_type || type_equals(info->discard_type, type));
    if (!e->warned) {
        e->method = e->kind == ND_MCALL
            || (e->kind == ND_MEMBER && !(n->kind == ND_MEMBER && !n->func) && n->kind != ND_TINDEX);
        e->temp = temp;
        e->funcref = funcref;
        e->nparams = funcref && n->func ? n->func->nparams : 0;
        e->assignable = assignable;
        e->discardable = discardable;
    } else {
        e->assignable &= assignable;
        e->discardable &= discardable;
    }
    e->warned++;
}

typedef struct {
    FnInfo* info;
    PtrMap seen;
} FindStmts;

static void find_statements(FindStmts* f, Node* list) {
    for (Node* n = list; n; n = n->next) {
        if (ptr_map_get(&f->seen, n)) {
            continue;
        }
        ptr_map_put(&f->seen, n, n);
        ExprStmt* e = stmt_of(n);
        if (e) {
            judge(e, f->info, n);
            continue;
        }
        Node* children[] = { n->left_child, n->right_child, n->cond, n->then, n->els,
            n->init, n->inc, n->body, n->args };
        for (size_t i = 0; i < sizeof(children) / sizeof(*children); i++) {
            find_statements(f, children[i]);
        }
    }
}

static void judge_all(Function* prog) {
    for (long i = 0; i < stmt_count; i++) {
        stmts[i].warned = 0;
        stmts[i].kept = 0;
    }
    for (Function* fn = prog; fn; fn = fn->next) {
        // prelude の関数は利用者の文を持たない（文書が prelude 自身の場合を除く）
        if (!fn_body_checked(fn)) {
            continue;
        }
        long start, end;
        if (fn->name_tok && !fn->is_script && !token_range(fn->name_tok, &start, &end) && !fn->is_lambda
                && !fn->instance_of) {
            continue;
        }
        FindStmts f = { .info = info_of(fn) };
        find_statements(&f, fn->body);
        ptr_map_free(&f.seen);
    }
}

void lsp_judge_expression_statements(Function* prog) {
    if (!stmt_count) {
        return;
    }
    keep_broken_spans();
    ptr_map_free(&infos);
    ptr_map_free(&parents);
    info_head = info_tail = NULL;
    for (Function* fn = prog; fn; fn = fn->next) {
        if (fn_body_checked(fn)) {
            FnInfo tmp = { .fn = fn };
            ast_walk_once(fn->body, prepare_node, &tmp);
            ptr_map_free(&tmp.fresh);
            ptr_map_free(&tmp.bound);
        }
    }
    // 1回目で呼び先を見つけ、要約が固まってから判定し直す
    judge_all(prog);
    for (int round = 0; round < 64; round++) {
        bool changed = false;
        for (FnInfo* info = info_head; info; info = info->next) {
            changed |= summarize(info);
        }
        if (!changed) {
            break;
        }
    }
    judge_all(prog);
}

static void add_fix(OneDiag* d, const char* title, long at, const char* text) {
    if (d->nfixes >= ERROR_FIX_MAX) {
        return;
    }
    ErrorFix* f = &d->fixes[d->nfixes++];
    snprintf(f->title, sizeof(f->title), "%s", title);
    snprintf(f->text, sizeof(f->text), "%s", text);
    f->start = f->end = at;
}

static int compare_stmt(const void* a, const void* b) {
    const ExprStmt* x = *(const ExprStmt* const*)a;
    const ExprStmt* y = *(const ExprStmt* const*)b;
    long xs = 0, ys = 0, end;
    token_range(x->first, &xs, &end);
    token_range(y->first, &ys, &end);
    return xs < ys ? -1 : xs > ys;
}

static void describe(const ExprStmt* e, OneDiag* d) {
    int len = e->name_len < 200 ? e->name_len : 200;
    char* out = d->message;
    size_t cap = sizeof(d->message);
    if (e->temp) {
        snprintf(out, cap, "一時的な値を書き換えているため、`%.*s`の結果はどこにも残りません", len, e->name);
    } else if (e->funcref) {
        snprintf(out, cap, "関数`%.*s`は呼び出されていません", len, e->name);
    } else if (e->method && is_nondestructive_name(e->name, e->name_len)) {
        snprintf(out, cap, "非破壊メソッド`%.*s`の返り値が使われていません", len, e->name);
    } else if (e->method) {
        snprintf(out, cap, "メソッド`%.*s`の返り値が使われていません", len, e->name);
    } else if ((e->kind == ND_FUNCALL || e->kind == ND_VCALL) && e->name && len > 0
            && !(len >= 2 && !memcmp(e->name, "__", 2))) {
        snprintf(out, cap, "関数`%.*s`の返り値が使われていません", len, e->name);
    } else {
        snprintf(out, cap, "式の値が使われていません");
    }
}

void lsp_merge_unused_results(CheckResult* res) {
    ExprStmt** order = malloc(sizeof(ExprStmt*) * (size_t)(stmt_count ? stmt_count : 1));
    long n = 0;
    for (long i = 0; i < stmt_count; i++) {
        if (stmts[i].warned && !stmts[i].kept) {
            order[n++] = &stmts[i];
        }
    }
    qsort(order, (size_t)n, sizeof(*order), compare_stmt);
    for (long i = 0; i < n && res->count < ERROR_DIAG_MAX; i++) {
        const ExprStmt* e = order[i];
        long start, end, last_start, last_end;
        if (!token_range(e->first, &start, &end) || !token_range(e->last, &last_start, &last_end)) {
            continue;
        }
        // エラーのある文には重ねない
        bool broken = false;
        for (int j = 0; j < res->count; j++) {
            const OneDiag* other = &res->diags[j];
            broken |= other->severity != 2 && other->start_off < last_end && other->end_off > start;
        }
        if (broken) {
            continue;
        }
        OneDiag* d = &res->diags[res->count++];
        memset(d, 0, sizeof(*d));
        d->severity = 2;
        d->start_off = start;
        d->end_off = last_end;
        describe(e, d);
        char title[256], text[256];
        if (e->assignable && e->root_len < 100) {
            snprintf(title, sizeof(title), "`%.*s = ` を付けて結果を代入する", e->root_len, e->root);
            snprintf(text, sizeof(text), "%.*s = ", e->root_len, e->root);
            add_fix(d, title, start, text);
        }
        if (e->funcref && e->nparams == 0) {
            add_fix(d, "`()` を付けて呼び出す", last_end, "()");
        }
        if (e->discardable) {
            add_fix(d, "`_ = ` を付けて明示的に捨てる", start, "_ = ");
        }
    }
    free(order);
}
