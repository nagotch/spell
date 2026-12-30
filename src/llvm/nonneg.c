// 添え字の「0 以上」の証明（--backend=llvm）。
//
// int のローカル変数と定数 0 を頂点にした差の下限 x - y >= c を、出力器と同じ
// 評価順で前向きに追う。値域証明（typecheck/range_proof.c）と違って上限が
// 配列長に収まることは示さないので、診断にも範囲検査の有無にも関わらない。
//
// 健全性の前提:
//  - + - * の溢れは、提出モードでは未定義（LLVM の nsw）。巻き戻り演算
//    +% -% は、溢れないと示せる場合だけ通常の演算と同じに扱う。
//  - アドレスを取られる変数、参照で捕捉される変数、rw 引数、グローバル、
//    捕捉変数は追わない（どこから書き換わるか分からない）。
//  - 解析の知らない構文は、中で書かれる変数を先に忘れてから辿る。

#include "llvm/nonneg.h"
#include <limits.h>

bool const_int_value(Node* node, long* out);

#define NN_MAX 128        // 追う変数の上限（頂点 0 は定数 0）
#define NN_NONE LONG_MIN  // 下限が分からない
#define NN_BIG (1L << 61) // 下限の絶対値の上限。2 つ足しても long に収まる
#define NN_DEEP 5         // これより深い多重ループは、不動点を反復して探さない

typedef struct {
    bool live; // 到達しうる
    long* m;   // m[x * n + y]: x - y の下限
} State;

// 式の値 e と各頂点 v の関係。lo[v] は e - v、hi[v] は v - e の下限
typedef struct {
    long* lo;
    long* hi;
} Val;

typedef struct {
    bool w[NN_MAX];
} Writes;

typedef struct Loop Loop;
struct Loop {
    Node* node;
    State brk, cont;
    long bind_lo[NN_MAX]; // 範囲ループの変数 - v の下限
    long bind_hi[NN_MAX]; // v - 範囲ループの変数の下限
    Loop* up;
};

typedef struct {
    const Node* node;
    bool proven;
} Mark;

static int nvars;          // 頂点の数（0 を含む）
static int offs[NN_MAX];   // 頂点ごとのスロット
static Loop* loops;
static Mark* marks;
static int mark_count, mark_cap;

// ---- 収集 ----

typedef struct {
    int* v;
    int n, cap;
    PtrMap index;
} OffSet;

static const void* offset_key(int off) {
    return (const void*)((intptr_t)off * 2 + 1);
}

static bool offset_has(const OffSet* s, int off) {
    return ptr_map_get(&s->index, offset_key(off)) != NULL;
}

static void offset_add(OffSet* s, int off) {
    if (off == 0 || offset_has(s, off)) {
        return;
    }
    if (s->n == s->cap) {
        s->cap = s->cap ? s->cap * 2 : 32;
        s->v = realloc(s->v, sizeof(int) * (size_t)s->cap);
    }
    s->v[s->n++] = off;
    ptr_map_put(&s->index, offset_key(off), s);
}

typedef void (*Visit)(Node* n, void* ctx);

static void visit_list(Node* n, Visit f, void* ctx) {
    for (; n; n = n->next) {
        f(n, ctx);
    }
}

// ラムダの本体は別の関数なので辿らない
static void each_child(Node* n, Visit f, void* ctx) {
    if (n->kind == ND_LAMBDA || n->kind == ND_FUNCREF) {
        return;
    }
    Node* one[] = {n->left_child, n->right_child, n->cond, n->then, n->els, n->reresolve};
    for (size_t i = 0; i < sizeof(one) / sizeof(one[0]); i++) {
        if (one[i]) {
            f(one[i], ctx);
        }
    }
    visit_list(n->init, f, ctx);
    visit_list(n->inc, f, ctx);
    visit_list(n->body, f, ctx);
    visit_list(n->args, f, ctx);
    visit_list(n->drop_frees, f, ctx);
}

static bool is_int(const Type* t) { return t && t->kind == TY_INT; }

typedef struct {
    OffSet escaped;
    OffSet ints;
    OffSet relevant;
    bool has_index;
    bool changed;
} Scan;

// 場所の根のローカル変数を、アドレスが外へ出たものにする
static void escape_root(Node* n, OffSet* out) {
    while (n) {
        switch (n->kind) {
            case ND_LVAR: offset_add(out, n->offset); return;
            case ND_INDEX:
            case ND_MEMBER:
            case ND_TINDEX:
            case ND_UNARY: n = n->left_child; break;
            case ND_ASSIGN:
                escape_root(n->left_child, out);
                n = n->right_child;
                break;
            default: return;
        }
    }
}

// 添え字の式に現れる int 変数を relevant へ入れる
static void add_relevant(Node* n, void* ctx) {
    Scan* s = ctx;
    if (n->kind == ND_LVAR && is_int(n->type) && !offset_has(&s->relevant, n->offset)) {
        offset_add(&s->relevant, n->offset);
        s->changed = true;
    }
    each_child(n, add_relevant, ctx);
}

static void scan_refs(Node* n, void* ctx) {
    Scan* s = ctx;
    if (n->kind == ND_LVAR) {
        if (is_int(n->type)) {
            offset_add(&s->ints, n->offset);
        }
        if (n->gen_clear_off) {
            offset_add(&s->escaped, n->gen_clear_off);
        }
    }
    if ((n->kind == ND_UNARY && n->op.unop == OP_ADDR) || (n->kind == ND_RANGESUM && n->val == 4)) {
        escape_root(n->left_child, &s->escaped);
    }
    if (n->kind == ND_LAMBDA || n->kind == ND_FUNCREF) {
        for (Capture* c = n->captures; c; c = c->next) {
            if (c->by_ref && !c->src_is_env) {
                offset_add(&s->escaped, c->src_offset);
            }
        }
    }
    if (n->gen_flag_off) {
        offset_add(&s->escaped, n->gen_flag_off);
    }
    if (n->kind == ND_INDEX) {
        long c;
        if (!n->idx_trusted && !(const_int_value(n->right_child, &c) && c >= 0)) {
            s->has_index = true;
            add_relevant(n->right_child, s);
        }
    }
    unsigned char byte;
    const char* setcc;
    Field* chars;
    Node* get = n->kind == ND_MCALL && !n->fstr_parts
        ? str_char_compare_fusion(n, &byte, &setcc, &chars) : NULL;
    if (get && get->args) {
        s->has_index = true;
        add_relevant(get->args, s);
    }
    each_child(n, scan_refs, ctx);
}

static bool mentions_relevant(Node* n, const Scan* s);

typedef struct {
    const Scan* scan;
    bool found;
} Mention;

static void mention_visit(Node* n, void* ctx) {
    Mention* m = ctx;
    if (n->kind == ND_LVAR && offset_has(&m->scan->relevant, n->offset)) {
        m->found = true;
    }
    if (!m->found) {
        each_child(n, mention_visit, ctx);
    }
}

static bool mentions_relevant(Node* n, const Scan* s) {
    Mention m = {s, false};
    if (n) {
        mention_visit(n, &m);
    }
    return m.found;
}

// relevant な値へ流れ込む変数と、条件で比べる相手を足す
static void scan_flow(Node* n, void* ctx) {
    Scan* s = ctx;
    if (n->kind == ND_ASSIGN && n->left_child && n->left_child->kind == ND_LVAR
            && offset_has(&s->relevant, n->left_child->offset)) {
        add_relevant(n->right_child, s);
    }
    if (n->kind == ND_BINOP && (n->op.binop == OP_LT || n->op.binop == OP_LE
            || n->op.binop == OP_EQ || n->op.binop == OP_NE)
            && mentions_relevant(n, s)) {
        add_relevant(n, s);
    }
    if (n->kind == ND_EXCHANGE_SLOTS && mentions_relevant(n, s)) {
        add_relevant(n, s);
    }
    if (n->kind == ND_WHILE && n->range_bind
            && mentions_relevant(n->range_bind->left_child, s)) {
        int slots[] = {n->range_lo_off, n->range_hi_off};
        for (int i = 0; i < 2; i++) {
            if (!offset_has(&s->relevant, slots[i])) {
                offset_add(&s->relevant, slots[i]);
                s->changed = true;
            }
        }
    }
    each_child(n, scan_flow, ctx);
}

static int var_index(int off) {
    for (int i = 1; i < nvars; i++) {
        if (offs[i] == off) {
            return i;
        }
    }
    return -1;
}

static int node_var(const Node* n) {
    return n && n->kind == ND_LVAR ? var_index(n->offset) : -1;
}

// ---- 状態 ----

static long sat(long a, long b) {
    if (a == NN_NONE || b == NN_NONE) {
        return NN_NONE;
    }
    long s = a + b;
    if (s > NN_BIG) {
        return NN_BIG;
    }
    return s < -NN_BIG ? NN_NONE : s;
}

static long clamp(long k) {
    if (k > NN_BIG) {
        return NN_BIG;
    }
    return k < -NN_BIG ? NN_NONE : k;
}

static long max2(long a, long b) { return a > b ? a : b; }
static long min2(long a, long b) { return a < b ? a : b; }

static State state_new(void) {
    State s = {.live = false, .m = malloc(sizeof(long) * (size_t)(nvars * nvars))};
    for (int i = 0; i < nvars * nvars; i++) {
        s.m[i] = NN_NONE;
    }
    for (int i = 0; i < nvars; i++) {
        s.m[i * nvars + i] = 0;
    }
    return s;
}

static void state_copy(State* dst, const State* src) {
    dst->live = src->live;
    memcpy(dst->m, src->m, sizeof(long) * (size_t)(nvars * nvars));
}

static State state_dup(const State* src) {
    State s = state_new();
    state_copy(&s, src);
    return s;
}

static void state_join(State* into, const State* other) {
    if (!other->live) {
        return;
    }
    if (!into->live) {
        state_copy(into, other);
        return;
    }
    for (int i = 0; i < nvars * nvars; i++) {
        into->m[i] = min2(into->m[i], other->m[i]);
    }
}

static bool state_eq(const State* a, const State* b) {
    return a->live == b->live && !memcmp(a->m, b->m, sizeof(long) * (size_t)(nvars * nvars));
}

// 下がった下限は、小さい定数の段まで一気に落とす。数回で収まらなければ捨てる
static void state_widen(const State* old, State* next, int round) {
    if (!old->live || !next->live) {
        return;
    }
    for (int i = 0; i < nvars * nvars; i++) {
        long v = next->m[i];
        if (v >= old->m[i] || v == NN_NONE) {
            continue;
        }
        if (round >= 3 || v < -1) {
            next->m[i] = NN_NONE;
        } else {
            next->m[i] = v >= 2 ? 2 : v;
        }
    }
}

static void forget(State* s, int x) {
    for (int i = 0; i < nvars; i++) {
        if (i != x) {
            s->m[x * nvars + i] = NN_NONE;
            s->m[i * nvars + x] = NN_NONE;
        }
    }
}

// x - y >= c を加えて、この辺を通る経路で下限を締める
static void add_edge(State* s, int x, int y, long c) {
    if (!s->live || c == NN_NONE || c <= s->m[x * nvars + y]) {
        return;
    }
    long from[NN_MAX], to[NN_MAX];
    for (int i = 0; i < nvars; i++) {
        from[i] = s->m[i * nvars + x];
        to[i] = s->m[y * nvars + i];
    }
    for (int i = 0; i < nvars; i++) {
        long head = sat(from[i], c);
        for (int j = 0; j < nvars && head != NN_NONE; j++) {
            long t = sat(head, to[j]);
            if (i == j) {
                if (t > 0) {
                    s->live = false; // 条件が成り立たない
                }
            } else {
                s->m[i * nvars + j] = max2(s->m[i * nvars + j], t);
            }
        }
    }
}

// ---- 値 ----


static Val val_new(void) {
    long* p = malloc(sizeof(long) * (size_t)(2 * nvars));
    for (int i = 0; i < 2 * nvars; i++) {
        p[i] = NN_NONE;
    }
    return (Val){p, p + nvars};
}

static void val_free(Val v) { free(v.lo); }

static void val_unknown(Val v) {
    for (int i = 0; i < nvars; i++) {
        v.lo[i] = v.hi[i] = NN_NONE;
    }
}

static void val_copy(Val dst, Val src) {
    memcpy(dst.lo, src.lo, sizeof(long) * (size_t)nvars);
    memcpy(dst.hi, src.hi, sizeof(long) * (size_t)nvars);
}

// 定数との関係から、各変数との関係を補う
static void val_complete(const State* s, Val v) {
    for (int i = 0; i < nvars; i++) {
        v.lo[i] = max2(v.lo[i], sat(v.lo[0], s->m[i]));               // e - v = e + (0 - v)
        v.hi[i] = max2(v.hi[i], sat(v.hi[0], s->m[i * nvars]));       // v - e = (v - 0) - e
    }
}

// 下限 lo と上限（無ければ hi0 = NN_NONE）だけが分かる値
static void val_range(const State* s, Val v, long lo0, long hi0) {
    val_unknown(v);
    v.lo[0] = lo0;
    v.hi[0] = hi0;
    val_complete(s, v);
}

static void val_const(const State* s, Val v, long k) {
    val_range(s, v, clamp(k), k == LONG_MIN ? NN_NONE : clamp(-k));
}

static void val_var(const State* s, Val v, int x) {
    for (int i = 0; i < nvars; i++) {
        v.lo[i] = s->m[x * nvars + i];
        v.hi[i] = s->m[i * nvars + x];
    }
}

static void val_forget(Val v, const Writes* w) {
    for (int i = 1; i < nvars; i++) {
        if (w->w[i]) {
            v.lo[i] = v.hi[i] = NN_NONE;
        }
    }
}

static void assign_var(State* s, int x, Val v) {
    for (int i = 0; i < nvars; i++) {
        if (i != x) {
            s->m[x * nvars + i] = v.lo[i];
            s->m[i * nvars + x] = v.hi[i];
        }
    }
}

static void val_add(const State* s, Val out, Val a, Val b) {
    for (int i = 0; i < nvars; i++) {
        out.lo[i] = max2(sat(a.lo[i], b.lo[0]), sat(a.lo[0], b.lo[i]));
        out.hi[i] = max2(sat(a.hi[i], b.hi[0]), sat(a.hi[0], b.hi[i]));
    }
    val_complete(s, out);
}

static void val_sub(const State* s, Val out, Val a, Val b) {
    long lo0 = NN_NONE, hi0 = NN_NONE;
    for (int i = 0; i < nvars; i++) {
        lo0 = max2(lo0, sat(a.lo[i], b.hi[i])); // (a - v) + (v - b)
        hi0 = max2(hi0, sat(b.lo[i], a.hi[i])); // (b - v) + (v - a)
    }
    for (int i = 0; i < nvars; i++) {
        out.lo[i] = sat(a.lo[i], b.hi[0]);
        out.hi[i] = sat(a.hi[i], b.lo[0]);
    }
    out.lo[0] = max2(out.lo[0], lo0);
    out.hi[0] = max2(out.hi[0], hi0);
    val_complete(s, out);
}

static bool val_exact(Val v, long* k) {
    if (v.lo[0] == NN_NONE || v.hi[0] == NN_NONE || v.lo[0] != -v.hi[0]) {
        return false;
    }
    *k = v.lo[0];
    return true;
}

static void val_mul(const State* s, Val out, Val a, Val b) {
    long x, y, product;
    if (val_exact(a, &x) && val_exact(b, &y) && !__builtin_mul_overflow(x, y, &product)) {
        val_const(s, out, product);
        return;
    }
    val_unknown(out);
    if (a.lo[0] < 0 || b.lo[0] < 0) { // NN_NONE も負
        return;
    }
    if (__builtin_mul_overflow(a.lo[0], b.lo[0], &product)) {
        product = NN_BIG;
    }
    out.lo[0] = clamp(product);
    for (int i = 0; i < nvars; i++) {
        if (b.lo[0] >= 1) {
            out.lo[i] = max2(out.lo[i], a.lo[i]); // a * b >= a
        }
        if (a.lo[0] >= 1) {
            out.lo[i] = max2(out.lo[i], b.lo[i]);
        }
    }
    val_complete(s, out);
}

// big - small >= c を加える。x - y = (x - big) + (big - small) + (small - y)
static void refine(State* s, Val big, Val small, long c) {
    if (!s->live) {
        return;
    }
    for (int x = 0; x < nvars; x++) {
        long head = sat(big.hi[x], c);
        for (int y = 0; y < nvars && head != NN_NONE; y++) {
            long t = sat(head, small.lo[y]);
            if (x != y) {
                s->m[x * nvars + y] = max2(s->m[x * nvars + y], t);
            } else if (t > 0) {
                s->live = false; // 条件が成り立たない
            }
        }
    }
}

// ---- 解析 ----

static void eval(Node* n, State* s, Val out);
static void eval_cond(Node* n, const State* s, State* yes, State* no);

static void collect_writes(Node* n, void* ctx) {
    Writes* w = ctx;
    int x = -1;
    if (n->kind == ND_ASSIGN) {
        x = node_var(n->left_child);
        if (n->multi_move) {
            int src = node_var(n->right_child);
            if (src > 0) {
                w->w[src] = true;
            }
        }
    } else if (n->kind == ND_LVAR && n->move_read) {
        x = node_var(n);
    } else if (n->kind == ND_EXCHANGE_SLOTS) {
        int left = node_var(n->left_child);
        if (left > 0) {
            w->w[left] = true;
        }
        x = node_var(n->right_child);
    }
    if (x > 0) {
        w->w[x] = true;
    }
    each_child(n, collect_writes, ctx);
}

static Writes writes_of(Node* n) {
    Writes w = {0};
    if (n) {
        collect_writes(n, &w);
    }
    return w;
}

static void forget_writes(State* s, const Writes* w) {
    for (int i = 1; i < nvars; i++) {
        if (w->w[i]) {
            forget(s, i);
        }
    }
}

static void mark(const Node* node, const State* s, bool proven) {
    if (!s->live) {
        return; // 一度も到達しなければ証明なしのまま
    }
    for (int i = 0; i < mark_count; i++) {
        if (marks[i].node == node) {
            marks[i].proven &= proven;
            return;
        }
    }
    if (mark_count == mark_cap) {
        mark_cap = mark_cap ? mark_cap * 2 : 64;
        marks = realloc(marks, sizeof(*marks) * (size_t)mark_cap);
    }
    marks[mark_count++] = (Mark){node, proven};
}

// 値を使わない式・文を辿る
static void walk(Node* n, State* s) {
    if (!n) {
        return;
    }
    Val v = val_new();
    eval(n, s, v);
    val_free(v);
}

static void access_index(const Node* access, Node* base, Node* index, State* s) {
    walk(base, s);
    Val v = val_new();
    eval(index, s, v);
    mark(access, s, v.lo[0] >= 0);
    val_free(v);
}

// 代入先。読み出しはせず、場所を決める式だけを評価する
static void walk_place(Node* n, State* s) {
    switch (n->kind) {
        case ND_LVAR:
        case ND_GVAR:
        case ND_CAPVAR:
            return;
        case ND_INDEX:
            access_index(n, n->left_child, n->right_child, s);
            return;
        case ND_MEMBER:
        case ND_TINDEX:
        case ND_UNARY:
            walk(n->left_child, s);
            return;
        default:
            walk(n, s);
            return;
    }
}

static void eval_assign(Node* n, State* s, Val out) {
    Node* left = n->left_child;
    if (n->opassign_hoisted) {
        walk_place(left, s);
    }
    eval(n->right_child, s, out);
    if (!n->opassign_hoisted || n->reresolve) {
        Node* place = n->reresolve ? n->reresolve : left;
        Writes w = writes_of(place);
        walk_place(place, s);
        val_forget(out, &w);
    }
    int x = node_var(left);
    if (x > 0) {
        assign_var(s, x, out);
        for (Loop* loop = loops; loop; loop = loop->up) {
            if (loop->node->range_bind == n) {
                for (int i = 0; i < nvars; i++) {
                    if (i != x) {
                        add_edge(s, x, i, loop->bind_lo[i]);
                        add_edge(s, i, x, loop->bind_hi[i]);
                    }
                }
                break;
            }
        }
        val_var(s, out, x);
    }
    if (n->multi_move) {
        int src = node_var(n->right_child);
        if (src > 0) {
            Val zero = val_new();
            val_const(s, zero, 0);
            assign_var(s, src, zero);
            val_free(zero);
            Writes w = {0};
            w.w[src] = true;
            val_forget(out, &w);
        }
    }
}

static void eval_binop(Node* n, State* s, Val out) {
    BinOp op = n->op.binop;
    if (op == OP_AND || op == OP_OR) {
        State yes = state_new(), no = state_new();
        eval_cond(n, s, &yes, &no);
        state_copy(s, &yes);
        state_join(s, &no);
        val_range(s, out, 0, -1);
        free(yes.m);
        free(no.m);
        return;
    }
    Val a = val_new(), b = val_new();
    eval(n->left_child, s, a);
    Writes w = writes_of(n->right_child);
    eval(n->right_child, s, b);
    val_forget(a, &w);
    val_unknown(out);
    if (op == OP_EQ || op == OP_NE || op == OP_LT || op == OP_LE) {
        val_range(s, out, 0, -1);
    } else if (is_int(n->type)) {
        long alo = a.lo[0], blo = b.lo[0];
        switch (op) {
            case OP_ADD:
                val_add(s, out, a, b);
                break;
            case OP_SUB:
                val_sub(s, out, a, b);
                break;
            case OP_MUL:
                val_mul(s, out, a, b);
                break;
            case OP_WADD:
            case OP_WSUB: {
                // ±1 は、上（下）にもう 1 つ値があると分かれば溢れない
                long k;
                if (!val_exact(b, &k) || k != 1) {
                    break;
                }
                bool room = op == OP_WSUB ? alo != NN_NONE : a.hi[0] != NN_NONE;
                for (int i = 1; i < nvars && !room; i++) {
                    room = (op == OP_WADD ? a.hi[i] : a.lo[i]) >= 1;
                }
                if (!room) {
                    break;
                }
                if (op == OP_WADD) {
                    val_add(s, out, a, b);
                } else {
                    val_sub(s, out, a, b);
                }
                break;
            }
            case OP_DIV:
                // 除数 0 は未定義（debug は停止）なので、0 以上なら 1 以上
                if (blo >= 0) {
                    if (alo >= 0) {
                        val_range(s, out, 0, NN_NONE);
                        for (int i = 0; i < nvars; i++) {
                            out.hi[i] = max2(out.hi[i], a.hi[i]); // a / b <= a
                        }
                    } else {
                        val_copy(out, a); // 負の被除数は 0 に近づくだけ
                        for (int i = 0; i < nvars; i++) {
                            out.hi[i] = NN_NONE;
                        }
                    }
                }
                break;
            case OP_MOD:
                // 床剰余は除数の符号に従う。結果は 0 以上、除数未満
                if (blo >= 0) {
                    val_range(s, out, 0, NN_NONE);
                    for (int i = 0; i < nvars; i++) {
                        out.hi[i] = max2(out.hi[i], sat(b.hi[i], 1));
                        if (alo >= 0) {
                            out.hi[i] = max2(out.hi[i], a.hi[i]);
                        }
                    }
                }
                break;
            case OP_BITAND:
                if (alo >= 0 || blo >= 0) {
                    val_range(s, out, 0, NN_NONE);
                    for (int i = 0; i < nvars; i++) {
                        if (alo >= 0) {
                            out.hi[i] = max2(out.hi[i], a.hi[i]);
                        }
                        if (blo >= 0) {
                            out.hi[i] = max2(out.hi[i], b.hi[i]);
                        }
                    }
                }
                break;
            case OP_BITOR:
            case OP_BITXOR:
                if (alo >= 0 && blo >= 0) {
                    val_range(s, out, 0, NN_NONE);
                }
                break;
            case OP_SHR:
                if (alo >= 0) {
                    val_range(s, out, 0, NN_NONE);
                    for (int i = 0; i < nvars; i++) {
                        out.hi[i] = max2(out.hi[i], a.hi[i]);
                    }
                }
                break;
            default:
                break;
        }
    }
    val_free(a);
    val_free(b);
}

static void eval_minmax(Node* n, State* s, Val out) {
    Val arg = val_new();
    bool min = n->val != 0;
    for (Node* a = n->args; a; a = a->next) {
        Writes w = writes_of(a);
        eval(a, s, arg);
        if (a == n->args) {
            val_copy(out, arg);
            continue;
        }
        val_forget(out, &w);
        for (int i = 0; i < nvars; i++) {
            out.lo[i] = min ? min2(out.lo[i], arg.lo[i]) : max2(out.lo[i], arg.lo[i]);
            out.hi[i] = min ? max2(out.hi[i], arg.hi[i]) : min2(out.hi[i], arg.hi[i]);
        }
    }
    val_free(arg);
}

static void eval_if(Node* n, State* s, Val out) {
    State yes = state_new(), no = state_new();
    eval_cond(n->cond, s, &yes, &no);
    Val a = val_new(), b = val_new();
    if (n->then) {
        eval(n->then, &yes, a);
    }
    if (n->els) {
        eval(n->els, &no, b);
    }
    val_unknown(out);
    if (yes.live && no.live) {
        for (int i = 0; i < nvars; i++) {
            out.lo[i] = min2(a.lo[i], b.lo[i]);
            out.hi[i] = min2(a.hi[i], b.hi[i]);
        }
    } else if (yes.live || no.live) {
        val_copy(out, yes.live ? a : b);
    }
    state_copy(s, &yes);
    state_join(s, &no);
    val_free(a);
    val_free(b);
    free(yes.m);
    free(no.m);
}

static void eval_while(Node* n, State* s) {
    Loop* loop = calloc(1, sizeof(*loop));
    loop->node = n;
    loop->brk = state_new();
    loop->cont = state_new();
    loop->up = loops;
    for (int i = 0; i < nvars; i++) {
        loop->bind_lo[i] = loop->bind_hi[i] = NN_NONE;
    }
    if (n->range_bind) {
        // ループ中に書かれない v とは、端のスロットとの関係がループ変数にも成り立つ
        Writes w = writes_of(n);
        int lo = var_index(n->range_lo_off), hi = var_index(n->range_hi_off);
        for (int i = 0; i < nvars; i++) {
            if (w.w[i]) {
                continue;
            }
            if (lo > 0) {
                loop->bind_lo[i] = s->m[lo * nvars + i];
            }
            if (hi > 0) {
                loop->bind_hi[i] = sat(s->m[i * nvars + hi], n->range_hi_open ? 1 : 0);
            }
        }
    }
    State head = state_dup(s), yes = state_new(), no = state_new(), next = state_new();
    int depth = 0;
    for (Loop* up = loops; up; up = up->up) {
        depth++;
    }
    if (depth >= NN_DEEP) {
        // 反復は深さの指数で効くので、書かれる変数を初めから忘れて 1 周で収める
        Writes w = writes_of(n);
        forget_writes(&head, &w);
    }
    for (int round = 0;; round++) {
        loop->brk.live = false;
        loop->cont.live = false;
        eval_cond(n->cond, &head, &yes, &no);
        loops = loop;
        walk(n->then, &yes);
        state_join(&yes, &loop->cont);
        for (Node* u = n->inc; u; u = u->next) {
            walk(u, &yes);
        }
        loops = loop->up;
        state_copy(&next, &head);
        state_join(&next, &yes);
        state_widen(&head, &next, round);
        if (state_eq(&head, &next)) {
            break;
        }
        state_copy(&head, &next);
    }
    state_copy(s, &no);
    state_join(s, &loop->brk);
    free(head.m);
    free(yes.m);
    free(no.m);
    free(next.m);
    free(loop->brk.m);
    free(loop->cont.m);
    free(loop);
}

typedef struct {
    State* s;
    const Writes* w;
} Generic;

// 評価順を知らない構文の子。どの順でも成り立つよう、書かれる変数を忘れてから辿る
static void generic_child(Node* n, void* ctx) {
    Generic* g = ctx;
    forget_writes(g->s, g->w);
    walk(n, g->s);
}

static void eval(Node* n, State* s, Val out) {
    val_unknown(out);
    if (!n) {
        return;
    }
    switch (n->kind) {
        case ND_NUM:
            if (is_int(n->type)) {
                val_const(s, out, n->val);
            }
            return;
        case ND_BOOL:
            val_const(s, out, n->val ? 1 : 0);
            return;
        case ND_LVAR: {
            int x = node_var(n);
            if (x > 0 && is_int(n->type)) {
                val_var(s, out, x);
            }
            if (x > 0 && n->move_read) {
                Val zero = val_new();
                val_const(s, zero, 0);
                assign_var(s, x, zero);
                val_free(zero);
                out.lo[x] = out.hi[x] = NN_NONE;
            }
            return;
        }
        case ND_BINOP:
            eval_binop(n, s, out);
            return;
        case ND_UNARY:
            walk(n->left_child, s);
            if (n->op.unop == OP_POPCOUNT || n->op.unop == OP_CTZ || n->op.unop == OP_CTZNZ) {
                val_range(s, out, 0, -64);
            }
            return;
        case ND_LEN:
            walk(n->left_child, s);
            val_range(s, out, 0, NN_NONE);
            return;
        case ND_INDEX: {
            access_index(n, n->left_child, n->right_child, s);
            Type* base = n->left_child->type;
            if (base && base->kind == TY_ARRAY && base->elem && base->elem->kind == TY_U8) {
                val_range(s, out, 0, -255);
            }
            return;
        }
        case ND_ASSIGN:
            eval_assign(n, s, out);
            return;
        case ND_APPEND:
            walk_place(n->left_child, s);
            walk(n->args, s);
            return;
        case ND_MINMAX:
            if (!n->func && is_int(n->type) && n->args) {
                eval_minmax(n, s, out);
                return;
            }
            break;
        case ND_MCALL: {
            unsigned char byte;
            const char* setcc;
            Field* chars;
            Node* get = !n->fstr_parts
                ? str_char_compare_fusion(n, &byte, &setcc, &chars) : NULL;
            if (get) {
                access_index(get, get->left_child, get->args, s);
                return;
            }
            break;
        }
        case ND_FUNCALL:
            if (n->debug_call || n->lit_id > 0) {
                return; // 提出モードでは引数も評価しない
            }
            break;
        case ND_EXCHANGE_SLOTS: {
            walk_place(n->left_child, s);
            walk_place(n->right_child, s);
            int a = node_var(n->left_child), b = node_var(n->right_child);
            if (a > 0) {
                forget(s, a);
            }
            if (b > 0) {
                forget(s, b);
            }
            return;
        }
        case ND_IF:
        case ND_CONDITIONAL:
            eval_if(n, s, out);
            return;
        case ND_WHILE:
            eval_while(n, s);
            return;
        case ND_BLOCK:
            for (Node* t = n->body; t; t = t->next) {
                eval(t, s, out);
            }
            for (Node* f = n->drop_frees; f; f = f->next) {
                Writes w = writes_of(f);
                walk(f, s);
                val_forget(out, &w);
            }
            return;
        case ND_RETURN:
            walk(n->left_child, s);
            s->live = false;
            return;
        case ND_BREAK:
        case ND_CONTINUE: {
            Loop* loop = loops;
            for (int i = 1; i < n->exit_depth && loop; i++) {
                loop = loop->up;
            }
            if (loop) {
                state_join(n->kind == ND_BREAK ? &loop->brk : &loop->cont, s);
            }
            s->live = false;
            return;
        }
        case ND_ASSERT:
        case ND_INPUT_CONSTRAINT:
            return; // 提出モードでは評価しない
        case ND_LAMBDA:
        case ND_FUNCREF:
            return;
        default:
            break;
    }
    Writes w = writes_of(n);
    Generic g = {s, &w};
    each_child(n, generic_child, &g);
    forget_writes(s, &w);
}

static void eval_cond(Node* n, const State* s, State* yes, State* no) {
    if (n->kind == ND_UNARY && n->op.unop == OP_NOT) {
        eval_cond(n->left_child, s, no, yes);
        return;
    }
    if (n->kind == ND_BOOL) {
        state_copy(yes, s);
        state_copy(no, s);
        (n->val ? no : yes)->live = false;
        return;
    }
    if (n->kind == ND_BINOP && (n->op.binop == OP_AND || n->op.binop == OP_OR)) {
        bool is_and = n->op.binop == OP_AND;
        State left_yes = state_new(), left_no = state_new(), other = state_new();
        eval_cond(n->left_child, s, &left_yes, &left_no);
        if (is_and) {
            eval_cond(n->right_child, &left_yes, yes, &other);
            state_copy(no, &left_no);
            state_join(no, &other);
        } else {
            eval_cond(n->right_child, &left_no, &other, no);
            state_copy(yes, &left_yes);
            state_join(yes, &other);
        }
        free(left_yes.m);
        free(left_no.m);
        free(other.m);
        return;
    }
    State cur = state_dup(s);
    BinOp op = n->kind == ND_BINOP ? n->op.binop : OP_ADD;
    if (n->kind == ND_BINOP && (op == OP_EQ || op == OP_NE || op == OP_LT || op == OP_LE)
            && is_int(n->left_child->type) && is_int(n->right_child->type)) {
        Val a = val_new(), b = val_new();
        eval(n->left_child, &cur, a);
        Writes w = writes_of(n->right_child);
        eval(n->right_child, &cur, b);
        val_forget(a, &w);
        state_copy(yes, &cur);
        state_copy(no, &cur);
        if (op == OP_LT || op == OP_LE) {
            refine(yes, b, a, op == OP_LT ? 1 : 0);
            refine(no, a, b, op == OP_LT ? 0 : 1);
        } else {
            State* equal = op == OP_EQ ? yes : no;
            refine(equal, b, a, 0);
            refine(equal, a, b, 0);
        }
        val_free(a);
        val_free(b);
    } else {
        walk(n, &cur);
        state_copy(yes, &cur);
        state_copy(no, &cur);
    }
    free(cur.m);
}

void nonneg_analyze(Function* fn) {
    mark_count = 0;
    loops = NULL;
    if (!fn || !fn->body) {
        return;
    }
    Scan scan = {0};
    visit_list(fn->body, scan_refs, &scan);
    if (!scan.has_index) {
        goto done;
    }
    for (int i = 0; i < fn->nparams && i < MAX_PARAMS; i++) {
        if (fn->param_borrow[i] == BORROW_RW) {
            offset_add(&scan.escaped, layout_param_offset(i));
        }
    }
    do {
        scan.changed = false;
        visit_list(fn->body, scan_flow, &scan);
    } while (scan.changed);
    nvars = 1;
    for (int i = 0; i < scan.relevant.n && nvars < NN_MAX; i++) {
        int off = scan.relevant.v[i];
        if (offset_has(&scan.ints, off) && !offset_has(&scan.escaped, off)) {
            offs[nvars++] = off;
        }
    }
    State s = state_new();
    s.live = true;
    for (Node* stmt = fn->body; stmt; stmt = stmt->next) {
        walk(stmt, &s);
    }
    free(s.m);
done:
    free(scan.escaped.v);
    ptr_map_free(&scan.escaped.index);
    free(scan.ints.v);
    ptr_map_free(&scan.ints.index);
    free(scan.relevant.v);
    ptr_map_free(&scan.relevant.index);
}

bool nonneg_proven(const Node* access) {
    for (int i = 0; i < mark_count; i++) {
        if (marks[i].node == access) {
            return marks[i].proven;
        }
    }
    return false;
}
