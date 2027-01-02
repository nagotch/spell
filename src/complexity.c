#include "spell.h"
#include "typecheck/typecheck_internal.h"
#include <stddef.h>
#include <inttypes.h>
#include <limits.h>

/* The estimates use the checked ASM tree. Bounds describe magnitudes (for
 * integers) or lengths, and NULL means that no bound is known. */
// BLOCKS は n / 256（left が n）。ブロック分割の走査回数
typedef enum { ATOM, SUM, PRODUCT, MAXIMUM, BLOCKS, LOGARITHM } BoundKind;
/* Saturate rather than wrap when composing large estimates. A partial
 * quantity retains the contributions we could estimate. */
typedef struct {
    uint64_t value;
    bool partial;
} Quantity;

static Quantity quantity(BoundKind kind, Quantity x, Quantity y) {
    uint64_t value;
    if (kind == PRODUCT) {
        if ((!x.partial && !x.value) || (!y.partial && !y.value)) return (Quantity){0};
        value = y.value && x.value > UINT64_MAX / y.value ? UINT64_MAX : x.value * y.value;
    } else if (kind == SUM) {
        value = x.value > UINT64_MAX - y.value ? UINT64_MAX : x.value + y.value;
    } else {
        value = x.value > y.value ? x.value : y.value;
    }
    return (Quantity){value, x.partial || y.partial};
}

typedef struct Bound Bound;
struct Bound {
    BoundKind kind;
    const char* text;
    const Bound* left;
    const Bound* right;
    Quantity numeric;
};

static const Bound zero = {ATOM, "0", NULL, NULL};
static const Bound one = {ATOM, "1", NULL, NULL, {1}};
static const Bound operand = {ATOM, "1", NULL, NULL, {0}};

typedef enum { SCALAR, ARRAY, RANGE, HEAP, DICT, TREE, DSU, STRING } SizeKind;
typedef struct Size Size;
struct Size {
    const Bound* bound;
    const Bound* iterations; // Range only
    SizeKind kind;
    bool exact;
    long number;
    bool nonneg; // 整数の値、または range の要素がすべて 0 以上
    // 整数の値（配列・文字列は長さ）が bound の記号 ± 定数に収まる。
    // O 記法は定数倍を落とすので、指数の中身にはこの形だけを使う
    bool unit;
    bool aliased; // 配列の要素として取り出した配列（書き込みが元へ届き得る）
    const Node* borrowed; // 一時変数だけ: 写し元の変数（反復や複合代入の借用）
    const Bound* exponent; // 値がちょうど 2^k のときの k
    const Bound* mask_bits; // 0..2^k を 1 回ずつ回るループ変数の値のときの k
    const Bound* stepped_total; // 親の範囲ループ全体で消費する .step(i) の反復回数
    const Node* stepped_in;
    const Node* mask_loop; // そのループ
    bool constrained;
    long lower, upper;
    bool pure_factory; // Dict with known O(1) side-effect-free factory
    const Size* element; // maximum size of any element (ragged arrays included)
    const Bound* total; // [str] only: sum of element lengths, when tighter than count * max
    bool growing; // bound covers a whole append loop: charge appends as amortized O(1)
    // 一時変数と反復子: 写し元の式（`g` や `g[v]`）。行の合計長で数えるときに使う
    const Node* origin;
    // 配列の長さ・整数の値が max(0, V[tag]) + off 以下。V はタグを付けた時点の値で
    // 後から変わらない。O 記法の bound と違って定数差まで正しいので、代入で
    // 長さが伸びないことの確認に使う。tag 0 は無し、1 は V = 0
    unsigned tag;
    long off;
    // 区間木: 結合・作用・合成を 1 回ずつ呼ぶ費用。本体が分からなければ NULL
    const Bound* op_cost;
};

typedef struct Binding Binding;
struct Binding {
    const Binding* next;
    Node key;
    Size size;
};

typedef struct Allocation Allocation;
struct Allocation {
    Allocation* next;
    max_align_t alignment;
};

typedef struct Note Note;
struct Note {
    Note* next;
    int line;
    const char* text;
};

typedef struct UsedSymbol UsedSymbol;
struct UsedSymbol {
    const UsedSymbol* next;
    const char* name;
};

/* The variables whose contents an unnamed concatenation temporary holds. */
#define STR_OPERANDS 32
typedef struct Alias Alias;
struct Alias {
    const Alias* next;
    Node temp;
    const Node* parts[STR_OPERANDS];
    int count;
};

/* ループで増える str・配列の大きさ。本体を 1 回空回しして 1 周の増分を集める。
 * `_once` は直下の内側ループを行の合計長で数えた分で、周回数を掛けない。 */
typedef struct Growth Growth;
struct Growth {
    Growth* next;
    Node key;
    const Bound* count; // str のバイト数、または追記する要素数
    const Bound* total; // [str]・配列の配列: 追記・置換する行の長さの合計
    const Bound* element; // その行の最大長
    const Bound* inner; // 行への追記の数（行の最大長がこれだけ伸びる）
    const Bound* count_once;
    const Bound* total_once;
    const Bound* inner_once;
};

/* 値セマンティクスでは `b = a` は複製なので、別名になるのはコンパイラが作る借用の
 * 一時変数、for の要素の束縛、rw などの共有だけ。本体を 1 回走査して「どの変数が
 * どの変数の中を指し得るか」を集める（流れは見ないので、実際より広く結び付ける）。 */
typedef struct View View;
struct View {
    View* next;
    Node key;
    View* group; // union-find の親。代表は自分自身
    bool wild; // 別名の行き先が分からない
    int rel; // 書き込みを反映するときの作業用: 書いた値がこの変数の何段内側か
};

typedef struct ViewEdge ViewEdge;
struct ViewEdge {
    ViewEdge* next;
    View* view;
    View* source;
    int depth; // 0 は同じ実体、k は source の k 段内側、-1 は不明
};

/* 書き込み先。root の変数から添字を depth 段辿った値。root が NULL なら特定できない */
typedef struct {
    const Node* root;
    int depth;
} Path;

// ループ本体で長さが伸び得る書き込み先（反復中の配列が伸びるかの判定に使う）
typedef struct Resized Resized;
struct Resized {
    const Resized* next;
    const Node* root; // NULL はどの配列もあり得る
};

/* 直下の内側ループを行の合計長で数えるための、いま回っているループの情報 */
typedef struct {
    const Node* index; // 範囲ループの変数（各周回で値が異なり 0 以上）
    const Node* element; // 配列ループの要素の束縛
    const Node* source; // element が指す配列
    const Node* body; // ループの本体
    const Node* inc; // C 形式 for の update
    const Node* cond;
    const Binding* entry; // 親ループの全周回で共有するカウンタの初期状態
    const Bound* trips;
    const Node* loop;
    const Node* dfs_call;
    const Node* graph_scan;
    const Bound* graph_edges;
    const Node* positive_index; // 1 以上の各値を高々 1 回取る範囲変数
} LoopContext;

typedef enum {
    NONNEGATIVE_RANGE_START = 1u << 0,
    NONNEGATIVE_EDGE_WEIGHTS = 1u << 1,
} Assumption;

typedef struct Analysis Analysis;
struct Analysis {
    Function* fn;
    Function* program;
    Allocation* allocations;
    const Binding* state;
    const UsedSymbol* used_symbols;
    const char* pending_input_name;
    int pending_input_len;
    Note* notes;
    Note** note_tail;
    unsigned unknowns;
    const char* first_unknown;
    unsigned input_count;
    bool custom_putchar;
    bool reads_stdin;
    bool has_expected;
    unsigned assumptions;
    bool address_taken;
    unsigned mutation_epoch;
    Analysis* parent;
    const Function* memo_wrapper; // 解析中の状態が呼ぶキャッシュ付き入口
    const Node* recursive_call;
    const Bound* recursive_count;
    Size returns;
    bool has_return;
    unsigned* fuel;
    unsigned* tags; // 発行したタグの数
    Quantity array_bytes;
    Growth* growth; // non-NULL only while probing a loop
    const Alias* aliases;
    const Node* statement_list; // 現在の文と同じブロックにある先頭の文
    const Node* current_loop; // 本体を解析中の最も内側のループ
    const Bound* amortized; // そのループの全周回の合計として一度だけ足す費用
    const LoopContext* loop_context;
    View* views;
    ViewEdge* view_edges;
    const Resized* resized;
    bool impure_callbacks; // 何かを書き換える演算を持つ区間木がある
    bool escaped_ranges; // 区間和のキャッシュを作らせない参照の持ち出しがある
};

typedef struct {
    const Bound* cost;
    Size size;
    bool stops;
} Estimate;

static void* allocate(Analysis* a, size_t size) {
    Allocation* p = malloc(sizeof(*p) + size);
    if (!p) error_plain("計算量推定用のメモリを確保できませんでした");
    p->next = a->allocations;
    a->allocations = p;
    return p + 1;
}

static const char* format(Analysis* a, const char* fmt, ...) {
    va_list args, copy;
    va_start(args, fmt);
    va_copy(copy, args);
    int size = vsnprintf(NULL, 0, fmt, copy);
    va_end(copy);
    char* s = allocate(a, (size_t)size + 1);
    vsnprintf(s, (size_t)size + 1, fmt, args);
    va_end(args);
    return s;
}

static const Bound* bound(Analysis* a, BoundKind kind, const char* text,
        const Bound* left, const Bound* right) {
    Bound* b = allocate(a, sizeof(*b));
    *b = (Bound){kind, text, left, right, {0, true}};
    return b;
}

static const Bound* atom(Analysis* a, const char* text) {
    return bound(a, ATOM, text, NULL, NULL);
}

static const Bound* with_numeric(Analysis* a, const Bound* b, Quantity numeric) {
    if (b->numeric.value == numeric.value && b->numeric.partial == numeric.partial) return b;
    Bound* copy = allocate(a, sizeof(*copy));
    *copy = *b;
    copy->numeric = numeric;
    return copy;
}

/* Numeric weights in simple-integer-addition units (~2.1e9 ops/s on WSL i5-14400F, submit mode).
 * Safety factor 0.25 is applied to the 2 sec AtCoder ceiling (4.2e9 * 0.25 ≈ 1e9). */
#define TIME_WARN_THRESHOLD  1000000000ULL  /* 1e9: > 1e9 warns */
#define TIME_CHECK_THRESHOLD  200000000ULL  /* 2e8: 2e8..1e9 needs measurement */
#define COST_ARRAY_RW    2ULL   /* array r/w / scan / fill (safe 5e8 / 2s) */
#define COST_STR_BYTE    1ULL   /* str += in a loop, n=4e4: 0.58s for 1.6e9 result bytes */
#define COST_DIV_MOD     7ULL   /* integer div / mod (safe 1.5e8 / 2s) */
#define COST_DSU_LOG     6ULL   /* DSU 11ms @ n=2e5 -> ~6 * log2_bits(n) */
#define COST_SORT_NLOGN 10ULL   /* sort 16ms @ n=2e5 -> ~10 * n * log2_bits(n) */
#define COST_RADIX_SORT 30ULL   /* [int] sort 14ms @ n=1e6 (64-bit random) -> ~30 * n */
#define COST_HEAP_LOG   20ULL   /* Heap 35ms @ n=2e5 -> ~20 * log2_bits(n) */
#define COST_SEARCH_LOG 10ULL   /* Compress.id: 二分探索の 1 段あたり */
#define COST_TREE_LOG   22ULL   /* SegTree 38ms @ n=2e5 -> ~22 * log2_bits(n) */
#define COST_BEATS_BUILD 50ULL  /* SegTreeBeats の構築 4.7ms @ n=2e5 -> ~50 * n */
#define COST_BEATS_LOG  120ULL  /* SegTreeBeats.add 1.1us @ n=2e5 -> ~120 * log2_bits(n) */
#define COST_BEATS_QUERY 65ULL  /* SegTreeBeats.sum 0.56us @ n=2e5 -> ~65 * log2_bits(n) */
#define COST_BEATS_LOG2   6ULL  /* add と混ぜた chmin 0.6us @ n=2e5 -> ~6 * log2_bits(n)^2 */
#define COST_DICT_GET   60ULL   /* Dict lookup 5.4ms @ n=2e5 -> ~60 */
#define COST_DICT_SET  200ULL   /* Dict insert 19ms @ n=2e5 -> ~200 */

static const Bound* scale_numeric(Analysis* a, const Bound* b, uint64_t factor) {
    if (!b || factor == 1) return b;
    return with_numeric(a, b, quantity(PRODUCT, b->numeric, (Quantity){factor}));
}

static const Bound* unit_cost(Analysis* a, uint64_t weight) {
    return weight == 1 ? &one : with_numeric(a, &one, (Quantity){weight});
}

static const Bound* same_as_constant(Analysis* a, uint64_t value) {
    return with_numeric(a, value ? &one : &zero, (Quantity){value});
}

static bool same(const Bound* x, const Bound* y) {
    return x == y || (x && y && !strcmp(x->text, y->text));
}

// 表示の整理に使う。大きな式は木のまま結合する。
#define DISPLAY_TERMS 24

static bool flatten(const Bound* b, BoundKind kind, const Bound** terms, unsigned* count) {
    if (b->kind == kind) {
        return flatten(b->left, kind, terms, count) && flatten(b->right, kind, terms, count);
    }
    if (*count == DISPLAY_TERMS) return false;
    terms[(*count)++] = b;
    return true;
}

static bool contains_factors(const Bound* x, const Bound* y) {
    const Bound* factors[DISPLAY_TERMS], *required[DISPLAY_TERMS];
    unsigned n = 0, m = 0;
    if (!flatten(x, PRODUCT, factors, &n) || !flatten(y, PRODUCT, required, &m) || n < m) return false;
    for (unsigned j = 0; j < m; j++) {
        unsigned i = 0;
        for (; i < n; i++) {
            if (same(factors[i], required[j])) break;
        }
        if (i == n) return false;
        factors[i] = NULL; // 各因子は 1 回だけ使う
    }
    return true;
}

/* This comparison is only used for asymptotic expressions. Each nonzero
 * variable is interpreted with a constant floor of one. Exact zero is kept
 * separately so an empty range can skip the body. */
static bool dominates(const Bound* x, const Bound* y) {
    if (same(x, y) || same(y, &zero)) return true;
    if (same(x, &zero)) return false;
    if (same(y, &one)) return true;
    if (y->kind == SUM || y->kind == MAXIMUM) {
        return dominates(x, y->left) && dominates(x, y->right);
    }
    if (y->kind == BLOCKS && dominates(x, y->left)) return true;
    if (y->kind == LOGARITHM && dominates(x, y->left)) return true;
    if (x->kind == BLOCKS || x->kind == LOGARITHM) return false;
    if (x->kind == PRODUCT && y->kind == PRODUCT &&
            (contains_factors(x, y) ||
             (dominates(x->left, y->left) && dominates(x->right, y->right)) ||
             (dominates(x->left, y->right) && dominates(x->right, y->left)))) return true;
    return x->kind != ATOM && (dominates(x->left, y) || dominates(x->right, y));
}

static const Bound* symbolic_sum(Analysis* a, const Bound* x, const Bound* y) {
    const Bound* terms[DISPLAY_TERMS];
    unsigned count = 0;
    if (!flatten(x, SUM, terms, &count) || !flatten(y, SUM, terms, &count)) {
        return bound(a, SUM, format(a, "%s + %s", x->text, y->text), x, y);
    }
    const Bound* sum = NULL;
    for (unsigned i = 0; i < count; i++) {
        bool covered = false;
        for (unsigned j = 0; j < count && !covered; j++) {
            if (i != j && dominates(terms[j], terms[i])) {
                covered = j < i || !dominates(terms[i], terms[j]);
            }
        }
        if (!covered) {
            sum = sum ? bound(a, SUM, format(a, "%s + %s", sum->text, terms[i]->text),
                    sum, terms[i]) : terms[i];
        }
    }
    return sum;
}

static const char* factor_text(Analysis* a, const Bound* b, unsigned exponent) {
    bool group = b->kind == SUM || b->kind == BLOCKS
        || (exponent > 1 && (b->kind == PRODUCT || (b->kind == ATOM && strchr(b->text, '^'))));
    const char* text = group ? format(a, "(%s)", b->text) : b->text;
    return exponent == 1 ? text : format(a, "%s^%u", text, exponent);
}

static const char* product_text(Analysis* a, const Bound* x, const Bound* y) {
    const Bound* factors[DISPLAY_TERMS];
    unsigned count = 0;
    if (!flatten(x, PRODUCT, factors, &count) || !flatten(y, PRODUCT, factors, &count)) {
        return same(x, y) ? factor_text(a, x, 2)
            : format(a, "%s * %s", factor_text(a, x, 1), factor_text(a, y, 1));
    }
    const char* product = NULL;
    for (unsigned i = 0; i < count; i++) {
        if (!factors[i]) continue;
        unsigned exponent = 1;
        for (unsigned j = i + 1; j < count; j++) {
            if (same(factors[i], factors[j])) {
                factors[j] = NULL;
                exponent++;
            }
        }
        const char* factor = factor_text(a, factors[i], exponent);
        product = product ? format(a, "%s * %s", product, factor) : factor;
    }
    return product;
}

static const Bound* symbolic_combine(Analysis* a, BoundKind kind, const Bound* x, const Bound* y) {
    if (kind != PRODUCT) {
        if (dominates(x, y)) return x;
        if (dominates(y, x)) return y;
        if (kind == MAXIMUM) {
            return bound(a, kind, format(a, "max(%s, %s)", x->text, y->text), x, y);
        }
        return symbolic_sum(a, x, y);
    }
    if (same(x, &zero) || same(y, &zero)) return &zero;
    if (same(x, &one)) return y;
    if (same(y, &one)) return x;
    return bound(a, kind, product_text(a, x, y), x, y);
}

static const Bound* combine(Analysis* a, BoundKind kind, const Bound* x, const Bound* y) {
    if (!x || !y) return NULL;
    return with_numeric(a, symbolic_combine(a, kind, x, y), quantity(kind, x->numeric, y->numeric));
}

static const Bound* logarithm(Analysis* a, const Bound* n) {
    if (!n) return NULL;
    const Bound* b = same(n, &zero) || same(n, &one) ? &one
        : bound(a, LOGARITHM, format(a, "log(%s)", n->text), n, NULL);
    uint64_t value = n->numeric.value;
    unsigned bits = 0;
    for (; value; value >>= 1) bits++;
    return with_numeric(a, b, (Quantity){bits ? bits : 1, n->numeric.partial});
}

#define BLOCK_LEN 256

static const Bound* blocks(Analysis* a, const Bound* n) {
    if (!n || same(n, &zero) || same(n, &one)) return n ? &one : NULL;
    const char* text = format(a, strpbrk(n->text, " +*^") ? "(%s) / %d" : "%s / %d",
        n->text, BLOCK_LEN);
    const Bound* b = bound(a, BLOCKS, text, n, NULL);
    uint64_t count = n->numeric.value / BLOCK_LEN;
    return with_numeric(a, b, (Quantity){count ? count : 1, n->numeric.partial});
}

static int note_line(const Analysis* a, const Node* n) {
    return n && n->tok ? n->tok->line : a->fn->name_tok ? a->fn->name_tok->line : 0;
}

static void note(Analysis* a, const Node* n, const char* text) {
    int line = note_line(a, n);
    for (Note* p = a->notes; p; p = p->next) {
        if (p->line == line && !strcmp(p->text, text)) return;
    }
    Note* p = allocate(a, sizeof(*p));
    *p = (Note){NULL, line, text};
    *a->note_tail = p;
    a->note_tail = &p->next;
}

static void note_unknown(Analysis* a, const Node* n, const char* reason, const char* brief) {
    if (!a->first_unknown) {
        int line = note_line(a, n);
        a->first_unknown = line > 0 ? format(a, "%d行 %s", line, brief) : brief;
    }
    a->unknowns++;
    note(a, n, format(a, "未推定: %s", reason));
}

static void unknown(Analysis* a, const Node* n, const char* reason) {
    a->array_bytes.partial = true;
    note_unknown(a, n, reason, reason);
}

static const Bound* require_size(Analysis* a, const Node* n, const Bound* b, const char* reason) {
    if (b) return b;
    unknown(a, n, reason);
    return &one;
}

static bool named(const char* name, int len, const char* expected) {
    return name && len == (int)strlen(expected) && !memcmp(name, expected, len);
}

// 既定の LLVM バックエンドで基数ソートになる [int] の sort / sorted / compress か
static bool radix_sorted(const Function* f) {
    if (ctx_current()->asm_backend || !f || !f->klass || !f->klass->type
            || f->klass->type->kind != TY_ARRAY || !f->klass->type->elem
            || f->klass->type->elem->kind != TY_INT) {
        return false;
    }
    return named(f->name, f->len, "sort") || named(f->name, f->len, "sorted")
        || named(f->name, f->len, "compress");
}

static bool class_named(const Class* c, const char* name) {
    if (c && c->origin) c = c->origin;
    return c && named(c->name, c->len, name);
}

static bool scalar_element(const Type* t) {
    return t && (t->kind == TY_INT || t->kind == TY_CHAR || t->kind == TY_INF
        || (t->kind == TY_CLASS && class_has_lang(t->klass, "bool")));
}

// 組み込みの値クラスで、フィールドが数値・真偽値だけのもの（mint99 や Pos2）
static bool scalar_class(const Type* t) {
    if (t->kind != TY_CLASS || !t->klass) return false;
    const Class* c = t->klass->origin ? t->klass->origin : t->klass;
    return c->from_prelude && type_is_scalar_value_class((Type*)t);
}

// 複製・比較・ハッシュが O(1) の値
static bool scalar_value(const Type* t) {
    if (!t) return false;
    if (t->kind == TY_TUPLE) {
        for (int i = 0; i < t->count; i++) {
            if (!scalar_value(t->elems[i])) return false;
        }
        return true;
    }
    return scalar_element(t) || t->kind == TY_FLOAT || t->kind == TY_I32 || t->kind == TY_U8
        || scalar_class(t);
}

static bool flat_array(const Type* t) {
    return t && t->kind == TY_ARRAY && scalar_value(t->elem);
}

static bool str_type(const Type* t) {
    return t && t->kind == TY_CLASS && class_has_lang(t->klass, "str");
}

static bool str_array(const Type* t) {
    return t && t->kind == TY_ARRAY && str_type(t->elem);
}

// 要素数を追う組み込みの容器
typedef enum {
    NOT_CONTAINER, IN_HEAP, IN_DEQUE, IN_SET, IN_DICT, IN_ORDERED_SET, IN_ORDERED_MAP,
    IN_COMPRESS
} Container;

static Container container_kind(const Class* c) {
    if (!c) return NOT_CONTAINER;
    const Class* origin = c->origin ? c->origin : c;
    if (!origin->from_prelude) return NOT_CONTAINER;
    if (class_has_lang(c, "heap")) return IN_HEAP;
    if (class_has_lang(c, "deque")) return IN_DEQUE;
    if (class_has_lang(c, "set")) return IN_SET;
    if (class_has_lang(c, "dict")) return IN_DICT;
    if (class_named(c, "OrderedSet")) return IN_ORDERED_SET;
    if (class_has_lang(c, "ordered_map")) return IN_ORDERED_MAP;
    if (class_has_lang(c, "compress")) return IN_COMPRESS;
    return NOT_CONTAINER;
}

static SizeKind size_kind(const Type* t) {
    if (!t) return SCALAR;
    if (t->kind == TY_ARRAY) return ARRAY;
    if (t->kind != TY_CLASS) return SCALAR;
    if (class_has_lang(t->klass, "range")) return RANGE;
    Container container = container_kind(t->klass);
    if (container) return container == IN_HEAP ? HEAP : DICT;
    if (class_has_lang(t->klass, "segtree") || class_has_lang(t->klass, "lazy_segtree")
            || class_has_lang(t->klass, "segtree_beats")) return TREE;
    if (class_has_lang(t->klass, "dsu")) return DSU;
    if (class_has_lang(t->klass, "str")) return STRING;
    return SCALAR;
}

static uint64_t magnitude(long n) {
    return n < 0 ? -(uint64_t)n : (uint64_t)n;
}

static bool nonnegative(Size s) {
    if (s.exact) return s.number >= 0;
    return s.nonneg || (s.constrained && s.lower >= 0);
}

static bool nonpositive(Size s) {
    if (s.exact) return s.number <= 0;
    return s.constrained && s.upper <= 0;
}

static long endpoint(Size s, bool upper) {
    if (s.exact) return s.number;
    if (upper) return s.constrained ? s.upper : LONG_MAX;
    long low = s.constrained ? s.lower : LONG_MIN;
    return s.nonneg && low < 0 ? 0 : low;
}

#define CONSTANT_TAG 1
#define TAG_OFF_LIMIT (1L << 40)

// from のタグを、差を delta 足して写す
static void copy_tag(Size* to, Size from, long delta) {
    if (!from.tag || delta > TAG_OFF_LIMIT || delta < -TAG_OFF_LIMIT
            || from.off > TAG_OFF_LIMIT || from.off < -TAG_OFF_LIMIT) return;
    to->tag = from.tag;
    to->off = from.off + delta;
}

// 長さは 0 以上なので、差が負のタグはそのまま使えない
static void length_tag(Size* to, Size from) {
    copy_tag(to, from, 0);
    if (to->off < 0) to->off = 0;
}

static Size constant(Analysis* a, long n) {
    Size result = (Size){.bound = same_as_constant(a, magnitude(n)), .exact = true, .number = n};
    if (n <= TAG_OFF_LIMIT && n >= -TAG_OFF_LIMIT) {
        result.tag = CONSTANT_TAG;
        result.off = n;
    }
    return result;
}

static const Bound* extent(Analysis* a, Size s) {
    if (!s.bound) return NULL;
    if (s.exact) return same_as_constant(a, s.number > 0 ? (uint64_t)s.number : 0);
    if (s.constrained && s.upper != LONG_MAX) {
        return with_numeric(a, s.bound, (Quantity){s.upper > 0 ? (uint64_t)s.upper : 0});
    }
    return s.bound;
}

// 指数や根号の中に置く記号。複合式は括弧で囲む
static const char* operand_text(Analysis* a, const Bound* b) {
    return strpbrk(b->text, " +*^") ? format(a, "(%s)", b->text) : b->text;
}

static uint64_t saturating_power(uint64_t base, uint64_t exponent) {
    uint64_t value = 1;
    while (exponent-- && value != UINT64_MAX) {
        value = base && value > UINT64_MAX / base ? UINT64_MAX : value * base;
    }
    return value;
}

// base^k を表す記号。k の値の上限が分かれば数値も持つ
static const Bound* exponential(Analysis* a, uint64_t base, const Bound* k, Quantity top) {
    Quantity value = {saturating_power(base, top.value < 64 ? top.value : 64), top.partial};
    if (same(k, &one) && !top.partial) return with_numeric(a, &one, value);
    return with_numeric(a, atom(a, format(a, "%" PRIu64 "^%s", base, operand_text(a, k))), value);
}

// k! を表す記号。k の値の上限が分かれば数値も持つ
static const Bound* factorial(Analysis* a, const Bound* k) {
    uint64_t value = 1;
    for (uint64_t i = 2; i <= k->numeric.value && value != UINT64_MAX; i++) {
        value = value > UINT64_MAX / i ? UINT64_MAX : value * i;
    }
    Quantity count = {value, k->numeric.partial};
    if ((same(k, &one) || same(k, &zero)) && !count.partial) return with_numeric(a, &one, count);
    return with_numeric(a, atom(a, format(a, "%s!", operand_text(a, k))), count);
}

static uint64_t square_root(uint64_t n) {
    uint64_t low = 0, high = 1ULL << 32;
    while (low + 1 < high) {
        uint64_t mid = low + (high - low) / 2;
        if (mid <= n / mid) low = mid;
        else high = mid;
    }
    return low;
}

static bool variable(const Node* n) {
    return n && (n->kind == ND_LVAR || n->kind == ND_GVAR || n->kind == ND_CAPVAR);
}

static bool same_slot(const Node* x, const Node* y) {
    if (x->kind != y->kind) return false;
    if (x->kind == ND_LVAR || x->kind == ND_CAPVAR) return x->offset == y->offset;
    return x->len == y->len && !memcmp(x->name, y->name, x->len);
}

static Size lookup(const Binding* state, const Node* key) {
    if (!variable(key)) return (Size){0};
    for (; state; state = state->next) {
        if (same_slot(&state->key, key)) return state->size;
    }
    return (Size){.kind = size_kind(key->type)};
}

static Size local(const Binding* state, int offset) {
    Node key = {.kind = ND_LVAR, .offset = offset};
    return lookup(state, &key);
}

static void store(Analysis* a, const Node* key, Size size) {
    if (!variable(key)) return;
    Binding* b = allocate(a, sizeof(*b));
    b->key = (Node){.kind = key->kind, .offset = key->offset, .name = key->name, .len = key->len};
    b->size = size;
    b->next = a->state;
    a->state = b;
}

static bool symbol_used(const Analysis* a, const char* name, int len) {
    for (const UsedSymbol* u = a->used_symbols; u; u = u->next) {
        if ((int)strlen(u->name) == len && !memcmp(u->name, name, len)) return true;
    }
    return false;
}

static void mark_symbol_used(Analysis* a, const char* name) {
    UsedSymbol* u = allocate(a, sizeof(*u));
    u->name = name;
    u->next = a->used_symbols;
    a->used_symbols = u;
}

/* ---- 別名 ---- */

// 中身を共有し得る型（数値・真偽値・str は値そのもの）
static bool aggregate_type(const Type* t) {
    if (!t) return true;
    if (t->kind == TY_CLASS) {
        return !class_has_lang(t->klass, "bool") && !class_has_lang(t->klass, "str");
    }
    return t->kind == TY_ARRAY || t->kind == TY_TUPLE || t->kind == TY_ADDR
        || t->kind == TY_UNKNOWN || t->kind == TY_VAR;
}

static View* find_view(const Analysis* a, const Node* key) {
    for (View* v = a->views; v; v = v->next) {
        if (same_slot(&v->key, key)) return v;
    }
    return NULL;
}

static View* view_of(Analysis* a, const Node* key) {
    View* v = find_view(a, key);
    if (v) return v;
    v = allocate(a, sizeof(*v));
    *v = (View){.next = a->views, .key = {.kind = key->kind, .offset = key->offset,
        .name = key->name, .len = key->len, .type = key->type}};
    v->group = v;
    a->views = v;
    return v;
}

static View* view_group(View* v) {
    while (v->group != v) {
        v->group = v->group->group;
        v = v->group;
    }
    return v;
}

// 添字を辿る先の値が、値クラス（Dict などの内部配列を含む）か
static bool value_field(const Node* n) {
    return n->left_child && n->left_child->type && type_is_value_class(n->left_child->type);
}

static void link_view(Analysis* a, const Node* view, const Node* source, int depth) {
    View* v = view_of(a, view);
    View* s = view_of(a, source);
    if (v == s && depth == 0) return;
    for (ViewEdge* e = a->view_edges; e; e = e->next) {
        if (e->view == v && e->source == s && e->depth == depth) return;
    }
    ViewEdge* e = allocate(a, sizeof(*e));
    *e = (ViewEdge){a->view_edges, v, s, depth};
    a->view_edges = e;
    view_group(v)->group = view_group(s);
}

// view へ代入する value が、どの変数の実体を指し得るか。複製や新しい値は何も指さない
static void view_sources(Analysis* a, const Node* view, const Node* value, int depth) {
    if (!value) return;
    int inside = depth < 0 ? -1 : depth + 1;
    switch (value->kind) {
        case ND_LVAR: case ND_GVAR: case ND_CAPVAR:
            if (aggregate_type(value->type)) link_view(a, view, value, depth);
            return;
        case ND_INDEX: case ND_TINDEX:
            view_sources(a, view, value->left_child, inside);
            return;
        case ND_MEMBER:
            if (value->func) break; // プロパティは関数の呼び出し
            if (value_field(value)) view_sources(a, view, value->left_child, inside);
            else view_of(a, view)->wild = true;
            return;
        case ND_ASSIGN:
            view_sources(a, view, value->left_child, depth);
            return;
        case ND_UNARY:
            if (value->op.unop == OP_ADDR) view_sources(a, view, value->left_child, depth);
            else if (value->op.unop == OP_DEREF) view_of(a, view)->wild = true;
            return;
        case ND_BLOCK: {
            const Node* last = value->body;
            while (last && last->next) last = last->next;
            view_sources(a, view, last, depth);
            return;
        }
        case ND_IF: case ND_CONDITIONAL: {
            const Node* branches[] = {value->then, value->els};
            for (int i = 0; i < 2; i++) {
                const Node* last = branches[i];
                while (last && last->next) last = last->next;
                view_sources(a, view, last, depth);
            }
            return;
        }
        case ND_TCOPY: case ND_TBOX:
            view_sources(a, view, value->left_child, depth);
            return;
        case ND_FUNCALL: case ND_MCALL: case ND_VCALL:
            break;
        default:
            return;
    }
    // 値を返す呼び出しは新しい値。`__at__` は受け手の中を指し、
    // 参照クラスは引数のどれかの実体を返し得る
    const Function* f = value->kind == ND_VCALL ? value->vcall_target : value->func;
    if (f && f->klass && named(f->name, f->len, "__at__")) {
        if (f->from_prelude) view_sources(a, view, value->left_child, inside);
        else view_of(a, view)->wild = true;
    } else if (value->type && value->type->kind == TY_CLASS
            && !type_is_owned_class(value->type)) {
        view_of(a, view)->wild = true;
    }
}

static void collect_views(Analysis* a, const Node* list) {
    for (const Node* n = list; n; n = n->next) {
        if (n->kind == ND_ASSIGN) {
            // 分割代入の各変数は右辺の中のどこかを受け取る
            int depth = n->left_child && variable(n->left_child) && n->left_child->next ? -1 : 0;
            for (const Node* t = n->left_child; t && variable(t); t = t->next) {
                if (aggregate_type(t->type)) view_sources(a, t, n->right_child, depth);
            }
        }
        if (n->kind == ND_EXCHANGE_SLOTS && variable(n->left_child) && variable(n->right_child)
                && aggregate_type(n->left_child->type)) {
            link_view(a, n->left_child, n->right_child, 0);
            link_view(a, n->right_child, n->left_child, 0);
        }
        const Node* children[] = {n->left_child, n->right_child, n->cond, n->then, n->els,
            n->init, n->inc, n->body, n->args == n->right_child ? NULL : n->args, n->named_args};
        for (size_t i = 0; i < sizeof(children) / sizeof(*children); i++) {
            collect_views(a, children[i]);
        }
    }
}

static bool same_group(const Analysis* a, const Node* x, const Node* y) {
    if (same_slot(x, y)) return true;
    View* vx = find_view(a, x);
    View* vy = find_view(a, y);
    return vx && vy && view_group(vx) == view_group(vy);
}

// 借用の一時変数を、同じ実体を指す元の変数まで辿る
static const Node* canonical(const Analysis* a, const Node* key) {
    for (int step = 0; step < 16 && (!key->name || !key->len); step++) {
        View* v = find_view(a, key);
        const ViewEdge* only = NULL;
        int count = 0;
        for (const ViewEdge* e = a->view_edges; v && e; e = e->next) {
            if (e->view != v) continue;
            only = e;
            count++;
        }
        if (count != 1 || only->depth != 0) break;
        key = &only->source->key;
    }
    return key;
}

// 忘れる対象になる情報を持つか
static bool informative(Size s) {
    return s.tag || s.bound || s.iterations || s.nonneg || s.constrained || s.element;
}

static void invalidate(Analysis* a, unsigned kinds, bool globals, bool all) {
    if (kinds || all || globals) a->mutation_epoch++;
    const Binding* state = a->state;
    for (const Binding* b = state; b; b = b->next) {
        if (all || (globals && b->key.kind == ND_GVAR) || (kinds & (1u << b->size.kind))) {
            Size current = lookup(a->state, &b->key);
            if (informative(current)) {
                store(a, &b->key, (Size){.kind = current.kind,
                    .pure_factory = current.kind == DICT && current.pure_factory});
            }
        }
    }
}

static const Size* save_size(Analysis* a, Size value) {
    Size* p = allocate(a, sizeof(*p));
    *p = value;
    return p;
}

static const Bound* total_bytes(Analysis* a, Size s);

static Size join_size(Analysis* a, Size x, Size y) {
    if (x.kind != y.kind) return (Size){0};
    if (x.exact && y.exact && x.number == y.number) return x;
    const Bound* joined = combine(a, MAXIMUM, x.bound, y.bound);
    return (Size){
        .bound = joined,
        .unit = (x.exact || (x.unit && same(x.bound, joined)))
            && (y.exact || (y.unit && same(y.bound, joined))),
        .aliased = x.aliased || y.aliased,
        .iterations = combine(a, MAXIMUM, x.iterations, y.iterations),
        .kind = x.kind,
        .nonneg = nonnegative(x) && nonnegative(y),
        .pure_factory = x.pure_factory && y.pure_factory,
        .element = x.element && y.element
            ? save_size(a, join_size(a, *x.element, *y.element)) : NULL,
        .total = x.total || y.total ? combine(a, MAXIMUM, total_bytes(a, x), total_bytes(a, y)) : NULL,
        .growing = x.growing && y.growing,
        .tag = x.tag == y.tag ? x.tag : 0,
        .off = x.off > y.off ? x.off : y.off,
        .op_cost = combine(a, MAXIMUM, x.op_cost, y.op_cost),
    };
}

// s に rhs との大小関係を足す。rhs の上下限が分からなければ何もしない
static bool constrain_size(Analysis* a, Size* s, const Node* rhs, bool upper, bool strict) {
    if (!s->bound || s->exact || !rhs) return false;
    Size limit = rhs->kind == ND_NUM ? constant(a, rhs->val) : lookup(a->state, rhs);
    if (!limit.exact && !limit.constrained) return false;
    long value = limit.exact ? limit.number : upper ? limit.upper : limit.lower;
    if ((!limit.exact && value == (upper ? LONG_MAX : LONG_MIN)) ||
            (strict && value == (upper ? LONG_MIN : LONG_MAX))) return false;
    if (strict) value += upper ? -1 : 1;
    if (!s->constrained) {
        s->constrained = true;
        s->lower = LONG_MIN;
        s->upper = LONG_MAX;
    }
    if (upper && value < s->upper) s->upper = value;
    if (!upper && value > s->lower) s->lower = value;
    if (s->lower != LONG_MIN && s->upper != LONG_MAX) {
        uint64_t lo = magnitude(s->lower), hi = magnitude(s->upper);
        s->bound = with_numeric(a, s->bound, (Quantity){lo > hi ? lo : hi});
    }
    return true;
}

static void constrain(Analysis* a, const Node* key, const Node* rhs, bool upper, bool strict) {
    if (!variable(key) || !key->type || key->type->kind != TY_INT) return;
    Size s = lookup(a->state, key);
    if (constrain_size(a, &s, rhs, upper, strict)) store(a, key, s);
}

// `all(... for v in array)` の比較を、配列の要素の上下限にする
static void apply_element_constraint(Analysis* a, const Node* n) {
    const Node* array = n->left_child;
    if (!variable(array)) return;
    Size s = lookup(a->state, array);
    if (!s.element || s.element->kind != SCALAR) return;
    Size element = *s.element;
    bool changed = false;
    for (const Node* cmp = n->body; cmp; cmp = cmp->next) {
        BinOp op = cmp->op.binop;
        const Node* lhs = cmp->left_child;
        const Node* rhs = cmp->right_child;
        if (op == OP_NE) continue;
        bool strict = op == OP_LT;
        if (lhs && lhs->kind == ND_CONSTRAINT_VALUE) {
            changed |= constrain_size(a, &element, rhs, true, strict);
            if (op == OP_EQ) changed |= constrain_size(a, &element, rhs, false, false);
        }
        if (rhs && rhs->kind == ND_CONSTRAINT_VALUE) {
            changed |= constrain_size(a, &element, lhs, false, strict);
            if (op == OP_EQ) changed |= constrain_size(a, &element, lhs, true, false);
        }
    }
    if (!changed) return;
    s.element = save_size(a, element);
    store(a, array, s);
}

// only が NULL でなければ、その変数に触れる比較だけを使う
static void apply_constraint(Analysis* a, const Node* n, const Node* only) {
    if (n->left_child) {
        if (!only || (variable(n->left_child) && same_slot(n->left_child, only))) {
            apply_element_constraint(a, n);
        }
        return; // element constraints do not bound the array length
    }
    for (const Node* cmp = n->body; cmp; cmp = cmp->next) {
        BinOp op = cmp->op.binop;
        if (op == OP_NE) continue;
        const Node* sides[] = {cmp->left_child, cmp->right_child};
        if (only && !(variable(sides[0]) && same_slot(sides[0], only))
                && !(variable(sides[1]) && same_slot(sides[1], only))) continue;
        constrain(a, sides[0], sides[1], true, op == OP_LT);
        constrain(a, sides[1], sides[0], false, op == OP_LT);
        if (op == OP_EQ) {
            constrain(a, sides[0], sides[1], false, false);
            constrain(a, sides[1], sides[0], true, false);
        }
    }
}

// 入力文の `where` をまとめたブロック
static bool constraint_list(const Node* n) {
    if (!n || n->kind != ND_BLOCK || n->constraint_debug) return false;
    for (const Node* p = n->body; p; p = p->next) {
        if (p->kind == ND_INPUT_CONSTRAINT) return true;
    }
    return false;
}

static bool assigned_between(const Node* n, const Node* end, const Node* var) {
    for (; n && n != end; n = n->next) {
        if (n->kind == ND_ASSIGN && variable(n->left_child) && same_slot(n->left_child, var)) return true;
    }
    return false;
}

/* `>>n a[n] where(...)` は読み取りの後で検査するが、正常な入力なら読んだ時点で
 * 成り立つので、先に使う。var が NULL なら、この文で代入しない変数の制約。 */
static void apply_constraints_early(Analysis* a, const Node* list, const Node* checks, const Node* var) {
    for (const Node* clause = checks->body; clause; clause = clause->next) {
        if (clause->kind != ND_INPUT_CONSTRAINT) continue;
        if (var) {
            apply_constraint(a, clause, var);
            continue;
        }
        if (clause->left_child) continue;
        for (const Node* cmp = clause->body; cmp; cmp = cmp->next) {
            const Node* sides[] = {cmp->left_child, cmp->right_child};
            for (int i = 0; i < 2; i++) {
                if (variable(sides[i]) && !assigned_between(list, checks, sides[i])) {
                    apply_constraint(a, clause, sides[i]);
                }
            }
        }
    }
}

static void join_states(Analysis* a, const Binding* before, const Binding* lhs,
        const Binding* rhs) {
    a->state = before;
    const Binding* branches[] = {lhs, rhs};
    for (int i = 0; i < 2; i++) {
        for (const Binding* b = branches[i]; b != before; b = b->next) {
            store(a, &b->key, join_size(a, lookup(lhs, &b->key), lookup(rhs, &b->key)));
        }
    }
}

typedef enum {
    UNMODELED, STR_UNIT, STR_CHAR, STR_CONCAT, STR_REPEAT, STR_SEARCH, STR_COMPARE, STR_SPLIT,
    STR_JOIN, STR_MAP, STR_SCAN, STRARR_SEARCH, READ_STR, READ_STR_ARRAY, UNIT, LENGTH, LINEAR, ARRAY_RESULT, UNIQUE, CONCAT, REPEAT, SLICE, SORT,
    SORT_COPY, SORT_CALLBACK, SORT_KEY, READ_INT, READ_ARRAY, PRINT_INT, PRINT_ARRAY, PRINT_STRING, COUNT_RANGE, TO_STRING, STRING_NEW,
    RANGE_NEW, SIZE_PRESERVING, ABSOLUTE, EMPTY, HEAP_PUSH, HEAP_POP, DICT_SEARCH, DICT_INSERT, DICT_LOOKUP,
    TREE_NEW, TREE_LOG, DSU_NEW, DSU_LOG,
    // 引数の関数を呼ぶ prelude の操作（配列の高階メソッドと区間の二分探索）
    HIGHER_ORDER, RANGE_SEARCH,
    ARRAY_POP, ITER_NEW, ITER_NEXT,
    // 容器。C_INSERT は要素数を 1 増やす。DICT_ENTRY は欠けたキーを登録する
    DICT_ENTRY, C_INSERT, C_REMOVE, C_QUERY, C_RANK, C_COPY, C_SCAN, C_FROM, C_SETOP,
    // 数値の組み込み型
    M_UNIT, M_GCD, M_POW, M_INV, M_BOOLS, M_BITS, M_DECIMAL, READ_ARRAY2, READ_FLOAT,
    STR_COUNT, STR_REPLACE, PRINTABLE_INF_ARRAY,
    // 座標圧縮。a.compress、Compress(xs)、add_all、build、二分探索、map
    ARRAY_COMPRESS, COMPRESS_FROM, COMPRESS_EXTEND, COMPRESS_BUILD, COMPRESS_SEARCH, COMPRESS_MAP,
    // 連番の配列。iota(n)・iota(l, r) と r.to_array
    IOTA, RANGE_TO_ARRAY,
    // 順列。perms(n)・a.perms・その反復子と next_perm / prev_perm
    PERMS_NEW, PERMS_OF, PERMS_ITER, PERMS_NEXT, NEXT_PERM,
    // 進数変換。x.digits(b[, len])・x.to_base(b)
    DIGITS, TO_BASE,
    // SegTreeBeats。構築、O(log n) の更新と問い合わせ、償却 O(log^2 n) の chmin / chmax
    BEATS_NEW, BEATS_UPDATE, BEATS_QUERY, BEATS_AMORTIZED
} Operation;

typedef struct {
    const char* name;
    Operation op;
} Rule;

static Operation find_rule(const Function* f, const Rule* rules, size_t count) {
    for (size_t i = 0; i < count; i++) {
        if (named(f->name, f->len, rules[i].name)) return rules[i].op;
    }
    return UNMODELED;
}

#define RULES(f, rules) find_rule(f, rules, sizeof(rules) / sizeof(*rules))

// `a.sum(f)`（int / inf の和は __sum_int / __sum_inf が選ばれる）
static bool sum_method(const Function* f) {
    return f && f->klass && class_named(f->klass, "__array_ext")
        && (named(f->name, f->len, "sum") || named(f->name, f->len, "__sum_int")
            || named(f->name, f->len, "__sum_inf"));
}

static bool fixed_size_elements(const Function* f) {
    const Class* c = f->klass;
    if (!c || !c->targ_count) return false;
    for (int i = 0; i < c->targ_count; i++) {
        if (!scalar_value(c->targs[i])) return false;
    }
    return true;
}

static Operation container_operation(const Function* f, Container kind) {
    static const Rule heap[] = {
        {"__init__", EMPTY}, {"len", LENGTH}, {"__bool__", UNIT}, {"peek", UNIT},
        {"push", HEAP_PUSH}, {"__push_back__", HEAP_PUSH},
        {"pop", HEAP_POP}, {"__pop_front__", HEAP_POP},
    };
    static const Rule deque[] = {
        {"__init__", EMPTY}, {"len", LENGTH}, {"__bool__", UNIT},
        {"push_back", C_INSERT}, {"push_front", C_INSERT},
        {"__push_back__", C_INSERT}, {"__push_front__", C_INSERT},
        {"pop_back", C_REMOVE}, {"pop_front", C_REMOVE},
        {"__pop_back__", C_REMOVE}, {"__pop_front__", C_REMOVE},
        {"front", C_QUERY}, {"back", C_QUERY}, {"__getitem__", C_QUERY}, {"__at__", C_QUERY},
        {"to_array", C_COPY},
    };
    static const Rule set[] = {
        {"len", LENGTH}, {"__bool__", UNIT}, {"add", C_INSERT},
        {"remove", C_REMOVE}, {"erase", C_REMOVE}, {"__contains__", C_QUERY},
        {"union", C_SETOP}, {"intersection", C_SETOP}, {"diff", C_SETOP},
    };
    static const Rule dict[] = {
        {"__init__", EMPTY}, {"len", LENGTH}, {"__bool__", UNIT}, {"keys", ARRAY_RESULT},
        {"has", DICT_SEARCH}, {"__contains__", DICT_SEARCH}, {"get", DICT_SEARCH},
        {"__probe_view__", DICT_SEARCH}, {"__getitem__", DICT_LOOKUP},
        {"__at__", DICT_ENTRY}, {"__probe_update__", DICT_ENTRY}, {"__get_or_insert__", DICT_ENTRY},
        {"__entry__", UNIT}, {"__set_entry__", UNIT},
        {"__setitem__", DICT_INSERT}, {"remove", C_REMOVE}, {"erase", C_REMOVE},
    };
    static const Rule ordered_set[] = {
        {"len", LENGTH}, {"__bool__", UNIT}, {"add", C_INSERT},
        {"remove", C_REMOVE}, {"erase", C_REMOVE}, {"has", C_QUERY}, {"__contains__", C_QUERY},
        {"min", UNIT}, {"max", UNIT}, {"lower_bound", C_RANK}, {"upper_bound", C_RANK},
        {"kth", C_RANK}, {"to_array", C_COPY}, {"__eq__", C_SCAN}, {"__hash__", C_SCAN},
    };
    static const Rule ordered_map[] = {
        {"__init__", EMPTY}, {"len", LENGTH}, {"__bool__", UNIT}, {"keys", C_COPY},
        {"has", C_QUERY}, {"__contains__", C_QUERY}, {"get", C_QUERY},
        {"__getitem__", DICT_LOOKUP}, {"__at__", DICT_ENTRY}, {"__get_or_insert__", DICT_ENTRY},
        {"__setitem__", DICT_INSERT}, {"remove", C_REMOVE}, {"erase", C_REMOVE},
        {"min_key", UNIT}, {"max_key", UNIT},
    };
    static const Rule compress[] = {
        {"add", C_INSERT}, {"add_all", COMPRESS_EXTEND}, {"build", COMPRESS_BUILD},
        {"vals", C_COPY}, {"id", COMPRESS_SEARCH}, {"lower_bound", COMPRESS_SEARCH},
        {"upper_bound", COMPRESS_SEARCH}, {"has", COMPRESS_SEARCH}, {"map", COMPRESS_MAP},
    };
    if (kind == IN_COMPRESS) {
        // 個数と番号から値を引く操作は、要素の型に依らない
        if (named(f->name, f->len, "len")) return LENGTH;
        if (named(f->name, f->len, "val") || named(f->name, f->len, "__getitem__")) return UNIT;
        if (named(f->name, f->len, "__init__") && f->nparams == 1) return EMPTY;
        // 比較が O(1) でない要素は、配列の sorted と同じく数えない
        if (!fixed_size_elements(f)) return UNMODELED;
        if (named(f->name, f->len, "__init__")) return COMPRESS_FROM;
        return RULES(f, compress);
    }
    // `Set(a)` と `OrderedSet(a)` は要素を 1 つずつ追加する
    if ((kind == IN_SET || kind == IN_ORDERED_SET) && named(f->name, f->len, "__init__")) {
        return f->nparams == 1 ? EMPTY : C_FROM;
    }
    switch (kind) {
        case IN_HEAP: return RULES(f, heap);
        case IN_DEQUE: return RULES(f, deque);
        case IN_SET: return RULES(f, set);
        case IN_DICT: return RULES(f, dict);
        case IN_ORDERED_SET: return RULES(f, ordered_set);
        case IN_ORDERED_MAP: return RULES(f, ordered_map);
        case IN_COMPRESS: case NOT_CONTAINER: break;
    }
    return UNMODELED;
}

// 数値の組み込み型のメソッド
static Operation number_operation(const Function* f) {
    const Class* c = f->klass;
    bool mint = class_named(c, "ModInt"), fraction = class_named(c, "frac");
    if (class_has_lang(c, "pos")) {
        return named(f->name, f->len, "__str__") ? TO_STRING : M_UNIT;
    }
    if (mint || fraction) {
        if (named(f->name, f->len, "__str__")) return TO_STRING;
        if (named(f->name, f->len, "__pow__")) return M_POW;
        if (named(f->name, f->len, "decimal")) return M_DECIMAL;
        if (mint && (named(f->name, f->len, "inv") || named(f->name, f->len, "__div__"))) return M_INV;
        return fraction ? M_GCD : M_UNIT;
    }
    if (class_has_lang(c, "int") || class_has_lang(c, "bool")) {
        static const Rule integer[] = {
            {"__str__", TO_STRING}, {"__bool__", UNIT}, {"__hash__", UNIT},
            {"__char_add", STR_CHAR}, {"bools", M_BOOLS}, {"bits", M_BITS},
            {"popcount", M_UNIT}, {"bit", M_UNIT}, {"ctz", M_UNIT},
            {"digits", DIGITS}, {"to_base", TO_BASE},
            {"__add__", M_UNIT}, {"__sub__", M_UNIT}, {"__mul__", M_UNIT}, {"__div__", M_INV},
            {"__mod__", M_UNIT}, {"__eq__", M_UNIT}, {"__ne__", M_UNIT},
            {"__lt__", M_UNIT}, {"__le__", M_UNIT},
        };
        return RULES(f, integer);
    }
    return UNMODELED;
}

static bool iterator_class(const Class* c) {
    static const char* const names[] = {"RangeIter", "ArrayIter", "StrIter", "DictIter", "OrderedSetIter"};
    for (size_t i = 0; i < sizeof(names) / sizeof(*names); i++) {
        if (class_named(c, names[i])) return true;
    }
    return false;
}

static const Function* call_target(const Analysis* a, const Node* n) {
    if (n->kind == ND_VCALL) return n->vcall_target;
    if (n->func) return n->func;
    // Synthesized output calls can use the ASM backend's plain label path.
    if (n->kind == ND_FUNCALL && n->name) return find_plain_function(a->program, n->name, n->len);
    return NULL;
}

static Operation operation(const Analysis* a, const Node* n) {
    switch (n->builtin) {
        case BUILTIN_INT_ARRAY_EQ:
        case BUILTIN_CHAR_ARRAY_EQ:
        case BUILTIN_INT_ARRAY_COUNT:
        case BUILTIN_INT_ARRAY_SUM:
        case BUILTIN_INT_ARRAY_MAX:
        case BUILTIN_INT_ARRAY_MIN:
        case BUILTIN_INT_ARRAY_REV:
        case BUILTIN_INT_ARRAY_ADD:
        case BUILTIN_INT_ARRAY_MUL:
        case BUILTIN_INT_ARRAY_LT:
        case BUILTIN_INT_ARRAY_HASH:
        case BUILTIN_INT_ARRAY_CONTAINS:
        case BUILTIN_WIDEN_INT_ARRAY: return LINEAR;
        case BUILTIN_INT_ARRAY_SLICE:
        case BUILTIN_STR_SLICE: return SLICE;
        case BUILTIN_PRINT_INT:
        case BUILTIN_PRINT_INT_NONL: return PRINT_INT;
        case BUILTIN_PRINT_STR: return PRINT_STRING;
        case BUILTIN_INT_TO_STR:
        case BUILTIN_FLOAT_TO_STR: return TO_STRING;
        case BUILTIN_STR_TO_FLOAT: return STR_SCAN;
        // 追記も最悪（共有中）は `s + t` と同じく全体のコピー
        case BUILTIN_STR_APPEND: return STR_CONCAT;
        case BUILTIN_HASH_SEED:
        case BUILTIN_EXIT:
        case BUILTIN_STR_PIN:
        case BUILTIN_STR_ARRAY_SHRINK:
        case BUILTIN_ARRAY_SHRINK: return UNIT;
        default: break;
    }
    const Function* f = call_target(a, n);
    // Synthesized print separators can reach libc without a Function.
    // A user-defined putchar is checked separately before using this rule.
    if (!f && n->kind == ND_FUNCALL && named(n->name, n->len, "putchar")) return PRINT_INT;
    if (!f || !f->from_prelude) return UNMODELED;
    static const Rule plain[] = {
        {"read_int", READ_INT}, {"read_ints", READ_ARRAY}, {"read_ints_dec", READ_ARRAY},
        {"__count_range", COUNT_RANGE}, {"iota", IOTA}, {"perms", PERMS_NEW},
        {"print_int", PRINT_INT}, {"__print_int_array", PRINT_ARRAY},
        {"__print_int_array_no_newline", PRINT_ARRAY}, {"print_yn", PRINT_INT},
        {"print_str", PRINT_STRING}, {"__println", PRINT_STRING}, {"__eprintln", PRINT_STRING},
        {"__inf_str", TO_STRING},
        {"read_token", READ_STR}, {"read_line", READ_STR}, {"read_str", READ_STR},
        {"read_tokens", READ_STR_ARRAY}, {"chr", STR_CHAR}, {"__ensure_char_strs", STR_UNIT},
        {"abs", ABSOLUTE}, {"first_true", RANGE_SEARCH}, {"last_true", RANGE_SEARCH},
        {"__copy_str", STR_MAP},
        {"gcd", M_GCD}, {"lcm", M_GCD}, {"ceil_div", M_UNIT}, {"read_ints2", READ_ARRAY2},
        {"__read_float", READ_FLOAT}, {"zero_mint99", M_UNIT}, {"zero_mint17", M_UNIT},
        {"zero_frac", M_UNIT}, {"zero_pos2", M_UNIT}, {"zero_pos3", M_UNIT},
    };
    static const Rule array[] = {
        {"__bool__", UNIT}, {"__add__", CONCAT}, {"__mul__", REPEAT},
        {"__eq__", LINEAR}, {"__ne__", LINEAR}, {"__hash__", LINEAR}, {"__slice__", SLICE},
        {"rev", ARRAY_RESULT}, {"cumsum", ARRAY_RESULT}, {"unique", UNIQUE},
        {"sum", LINEAR}, {"min", LINEAR}, {"max", LINEAR},
        {"count", LINEAR}, {"__contains__", LINEAR}, {"sort", SORT}, {"sorted", SORT_COPY},
        {"__sort_range", SORT}, {"sort_with", SORT_CALLBACK}, {"sorted_with", SORT_CALLBACK},
        {"compress", ARRAY_COMPRESS}, {"perms", PERMS_OF}, {"from_digits", LINEAR},
        {"next_perm", NEXT_PERM}, {"prev_perm", NEXT_PERM},
    };
    static const Rule tree[] = {
        {"__init__", TREE_NEW}, {"len", LENGTH}, {"all_prod", UNIT},
        {"set", TREE_LOG}, {"prod", TREE_LOG}, {"apply", TREE_LOG},
        {"max_right", TREE_LOG}, {"min_left", TREE_LOG},
        // `t[i]` は get、`t[i] = x` は set と同じ（LazySegTree には無い）
        {"__getitem__", UNIT}, {"__setitem__", TREE_LOG},
    };
    static const Rule beats[] = {
        {"__init__", BEATS_NEW}, {"len", LENGTH},
        {"all_sum", UNIT}, {"all_min", UNIT}, {"all_max", UNIT},
        {"chmin", BEATS_AMORTIZED}, {"chmax", BEATS_AMORTIZED},
        {"add", BEATS_UPDATE}, {"assign", BEATS_UPDATE},
        {"set", BEATS_UPDATE}, {"__setitem__", BEATS_UPDATE},
        {"sum", BEATS_QUERY}, {"min", BEATS_QUERY}, {"max", BEATS_QUERY},
        {"get", BEATS_QUERY}, {"__getitem__", BEATS_QUERY},
    };
    static const Rule dsu[] = {
        {"__init__", DSU_NEW}, {"find", DSU_LOG}, {"merge", DSU_LOG},
        {"same", DSU_LOG}, {"size", DSU_LOG},
    };
    if (!f->klass) {
        // `in<T>[n]` / `in<T>[h][w]`。型ごとに具体化した名前になる
        if (f->len >= 13 && !strncmp(f->name, "__read_array", 12)) {
            const Type* t = n->type;
            bool grid = !strncmp(f->name, "__read_array2", 13);
            if (t && t->kind == TY_ARRAY && grid) t = t->elem;
            return t && t->kind == TY_ARRAY && scalar_value(t->elem)
                ? grid ? READ_ARRAY2 : READ_ARRAY : UNMODELED;
        }
        return RULES(f, plain);
    }
    // 順列は要素がスカラーのときだけ数える（複製と比較が O(1)）
    if (class_named(f->klass, "Permutations") || class_named(f->klass, "PermutationIter")) {
        if (!fixed_size_elements(f)) return UNMODELED;
        if (named(f->name, f->len, "__iter__")) return PERMS_ITER;
        if (named(f->name, f->len, "__next__")) return PERMS_NEXT;
        return named(f->name, f->len, "__has_next__") ? UNIT : UNMODELED;
    }
    // 組み込みの反復子。内包表記と、配列でない値の for はこの形で回る
    if (named(f->name, f->len, "__iter__")) return ITER_NEW;
    if (iterator_class(f->klass)) {
        if (named(f->name, f->len, "__next__")) return ITER_NEXT;
        if (named(f->name, f->len, "__has_next__") || named(f->name, f->len, "__set_current__")) return UNIT;
    }
    if (class_has_lang(f->klass, "range")) {
        if (named(f->name, f->len, "__init__")) return RANGE_NEW;
        // step は同じ区間から飛び飛びに取るので、回数は元の区間以下
        if (named(f->name, f->len, "rev") || named(f->name, f->len, "step")) return SIZE_PRESERVING;
        if (named(f->name, f->len, "to_array")) return RANGE_TO_ARRAY;
        return UNMODELED;
    }
    if (class_has_lang(f->klass, "str")) {
        if (named(f->name, f->len, "__init__")) return STRING_NEW;
        if (named(f->name, f->len, "__str__")) return SIZE_PRESERVING;
        if (named(f->name, f->len, "len")) return LENGTH;
        static const Rule str[] = {
            {"__getitem__", STR_CHAR}, {"__char_add", STR_CHAR}, {"__char_sub", STR_CHAR},
            {"__char_diff", STR_UNIT}, {"__setitem__", STR_UNIT}, {"__bool__", STR_UNIT},
            {"__add__", STR_CONCAT}, {"__mul__", STR_REPEAT},
            {"find", STR_SEARCH}, {"contains", STR_SEARCH}, {"__contains__", STR_SEARCH},
            {"__eq__", STR_COMPARE}, {"__ne__", STR_COMPARE}, {"__lt__", STR_COMPARE},
            {"__le__", STR_COMPARE}, {"starts_with", STR_COMPARE}, {"ends_with", STR_COMPARE},
            {"split", STR_SPLIT}, {"join", STR_JOIN}, {"__slice__", SLICE},
            {"rev", STR_MAP}, {"upper", STR_MAP}, {"lower", STR_MAP}, {"strip", STR_MAP},
            {"to_int", STR_SCAN}, {"from_base", STR_SCAN}, {"count", STR_COUNT},
            {"replace", STR_REPLACE},
        };
        return RULES(f, str);
    }
    Operation number = number_operation(f);
    if (number != UNMODELED) return number;
    if (class_has_lang(f->klass, "array") && f->klass->targ_count == 1 && str_type(f->klass->targs[0])
            && (named(f->name, f->len, "__contains__") || named(f->name, f->len, "count"))) {
        return STRARR_SEARCH;
    }
    // 行が値の配列の配列を繰り返す（`>> g[h][w]` の初期値 `[[0]] * h`）
    if (class_has_lang(f->klass, "array") && named(f->name, f->len, "__mul__")
            && f->klass->targ_count == 1 && flat_array(f->klass->targs[0])) return REPEAT;
    // 末尾を返して縮めるだけなので、要素の型を問わず、長さの上限は変わらない
    if (class_has_lang(f->klass, "array") && named(f->name, f->len, "pop")) return ARRAY_POP;
    // 述語や比較関数を取る形は、要素の型を問わず同じように数える
    if (class_has_lang(f->klass, "array") && f->nparams == 2) {
        static const Rule higher[] = {
            {"any", HIGHER_ORDER}, {"all", HIGHER_ORDER}, {"count_if", HIGHER_ORDER},
            {"find_if", HIGHER_ORDER}, {"filter", HIGHER_ORDER}, {"scan", HIGHER_ORDER},
            {"sorted_with", SORT_CALLBACK}, {"sort_with", SORT_CALLBACK},
        };
        Operation op = RULES(f, higher);
        if (op != UNMODELED) return op;
    }
    // `a.sum(f)` の和の型はスカラーだけ扱う（str や配列の連結は要素の大きさに依存する）
    if (sum_method(f) && f->klass->targ_count == 2 && scalar_element(f->klass->targs[1])) {
        return HIGHER_ORDER;
    }
    if (class_named(f->klass, "__array_ext")) {
        static const Rule ext[] = {
            {"map", HIGHER_ORDER}, {"min_by", HIGHER_ORDER}, {"max_by", HIGHER_ORDER},
            {"sort_by", SORT_KEY}, {"sorted_by", SORT_KEY},
        };
        return RULES(f, ext);
    }
    if (class_has_lang(f->klass, "array") && f->klass->targ_count == 1
            && f->klass->targs[0]->kind == TY_INF && named(f->name, f->len, "__str__")) {
        return PRINTABLE_INF_ARRAY;
    }
    if (container_kind(f->klass) == IN_COMPRESS) return container_operation(f, IN_COMPRESS);
    // 型引数が無いので、下の要素の大きさの判定より前に扱う
    if (class_has_lang(f->klass, "segtree_beats")) return RULES(f, beats);
    if (!fixed_size_elements(f) && !class_has_lang(f->klass, "dsu")) return UNMODELED;
    if (class_has_lang(f->klass, "array")) return RULES(f, array);
    if (container_kind(f->klass)) return container_operation(f, container_kind(f->klass));
    if (class_has_lang(f->klass, "segtree") || class_has_lang(f->klass, "lazy_segtree")) {
        if (named(f->name, f->len, "get")) return class_has_lang(f->klass, "segtree") ? UNIT : TREE_LOG;
        return RULES(f, tree);
    }
    if (class_has_lang(f->klass, "dsu")) return RULES(f, dsu);
    return UNMODELED;
}

static bool is_call(const Node* n) {
    return n && (n->kind == ND_FUNCALL || n->kind == ND_MCALL || n->kind == ND_VCALL
        || (n->kind == ND_MEMBER && n->func));
}

#define AGGREGATES (~(1u << SCALAR))

/* Only effects that can invalidate an abstract size are needed here. Sizes
 * for Heap pop and DSU operations are upper bounds and cannot increase. */
// 受け手の要素数を増やし得る演算。反映は mutate が受け手の組にだけ行う
static bool inserts(Operation op) {
    return op == HEAP_PUSH || op == DICT_INSERT || op == DICT_ENTRY || op == C_INSERT
        || op == COMPRESS_EXTEND;
}

// 欠けたキーの値を factory で作る演算
static bool calls_factory(Operation op) {
    return op == DICT_LOOKUP || op == DICT_ENTRY;
}

static unsigned call_effects(Operation op) {
    switch (op) {
        case UNMODELED: case SORT_CALLBACK: case SORT_KEY: case TREE_NEW: case TREE_LOG:
        case HIGHER_ORDER: case RANGE_SEARCH:
            return AGGREGATES; // 引数の関数が何も書き換えなければ node_effects が 0 にする
        case DICT_LOOKUP: case DICT_ENTRY:
            return AGGREGATES; // a missing key can call a factory
        case RANGE_NEW: return 0;
        default: return 0;
    }
}

static bool may_call_user(Operation op) {
    return op == UNMODELED || op == SORT_CALLBACK || op == SORT_KEY
        || op == TREE_NEW || op == TREE_LOG || calls_factory(op)
        || op == HIGHER_ORDER || op == RANGE_SEARCH;
}

static bool takes_functions(Operation op) {
    return op == SORT_CALLBACK || op == SORT_KEY || op == TREE_NEW || op == TREE_LOG
        || op == HIGHER_ORDER || op == RANGE_SEARCH;
}

static bool modeled_node(NodeKind kind) {
    switch (kind) {
        case ND_NUM: case ND_BOOL: case ND_INFLIT:
        case ND_LVAR: case ND_GVAR: case ND_CAPVAR: case ND_FUNCREF: case ND_LAMBDA:
        case ND_BLOCK: case ND_IF: case ND_CONDITIONAL: case ND_WHILE:
        case ND_BINOP: case ND_UNARY: case ND_POW: case ND_SATOP: case ND_MINMAX:
        case ND_INDEX: case ND_TINDEX: case ND_LEN: case ND_RETURN: case ND_MEMBER:
        case ND_WIDEN: case ND_TOINT: case ND_ASSIGN: case ND_ARRAY: case ND_NEWARRAY:
        case ND_COPY: case ND_VCOPY: case ND_APPEND: case ND_RANGESUM: case ND_BREAK: case ND_CONTINUE:
        case ND_FUNCALL: case ND_MCALL: case ND_VCALL:
        case ND_FLOAT: case ND_FLOP: case ND_TOFLOAT: case ND_TUPLE: case ND_TCOPY: case ND_TBOX:
            return true;
        default: return false;
    }
}

static bool preserves_function(Analysis* a, const Function* f, unsigned depth, unsigned* budget);
static bool node_has_pure_dict_lookup(const Analysis* a, const Node* n);
static unsigned function_effects(Analysis* a, const Node* n, Operation op,
        unsigned depth, unsigned* budget);

// captures: ラムダの本体では、捕捉した値を読める
static bool preserves_nodes(Analysis* a, const Node* list, bool captures,
        unsigned depth, unsigned* budget) {
    for (const Node* n = list; n; n = n->next) {
        if (!*budget || !modeled_node(n->kind)) return false;
        --*budget;
        if ((n->kind == ND_CAPVAR && !captures) || (n->kind == ND_UNARY
                && n->op.unop == OP_ADDR && !n->borrow_addr)) return false;
        if (n->kind == ND_ASSIGN || n->kind == ND_APPEND) {
            const Node* target = n->left_child;
            if (!target || (target->kind != ND_LVAR && target->kind != ND_INDEX)) return false;
            const Node* root = target;
            while (root && root->kind == ND_INDEX) root = root->left_child;
            if (!root || root->kind != ND_LVAR) return false;
            // Index writes to value parameters/local arrays cannot escape.
        }
        if (is_call(n)) {
            Operation op = operation(a, n);
            if (takes_functions(op)) {
                if (function_effects(a, n, op, depth + 1, budget)) return false;
            } else if (op == UNMODELED) {
                if (!preserves_function(a, call_target(a, n), depth + 1, budget)) return false;
            } else if (op == DICT_LOOKUP && n->left_child && n->left_child->kind == ND_GVAR
                    && node_has_pure_dict_lookup(a, n)) {
                // 大域の辞書の読み取りは、何も書き換えない
            } else if (call_effects(op) || inserts(op) || (a->custom_putchar
                    && (op == PRINT_INT || op == PRINT_ARRAY || op == PRINT_STRING))) return false;
        }
        const Node* children[] = {n->left_child, n->right_child, n->cond, n->then,
            n->els, n->body, n->init, n->inc,
            n->args == n->right_child ? NULL : n->args, n->named_args};
        for (size_t i = 0; i < sizeof(children) / sizeof(*children); i++) {
            if (!preserves_nodes(a, children[i], captures, depth, budget)) return false;
        }
    }
    return true;
}

static bool preserves_function(Analysis* a, const Function* f, unsigned depth, unsigned* budget) {
    if (!f || !f->body || f->from_prelude || f->klass || f->is_lambda || depth >= 8
            || !f->tc_done || function_is_main(f)) return false;
    for (int i = 0; i < f->nparams; i++) {
        const Type* t = f->param_types[i];
        if (f->param_borrow[i] == BORROW_RW || !t
                || (t->kind != TY_ARRAY && !scalar_element(t))) return false;
    }
    return preserves_nodes(a, f->body, false, depth, budget);
}

static bool function_value(const Node* n) {
    return n->type && n->type->kind == TY_FUNC;
}

/* call の引数に渡した関数が、呼んでも外の大きさを変えないか。ラムダや関数名でなく
 * 変数に入れた関数は、本体が分からないので認めない。 */
static bool pure_callback(Analysis* a, const Node* arg, unsigned depth, unsigned* budget) {
    const Function* f = arg->kind == ND_LAMBDA || arg->kind == ND_FUNCREF ? arg->func : NULL;
    if (!f || !f->body || f->klass || depth >= 8 || function_is_main(f)
            || !(f->is_lambda ? f->lambda_checked : f->tc_done)) return false;
    for (const Capture* c = arg->kind == ND_LAMBDA ? arg->captures : f->captures; c; c = c->next) {
        if (c->by_ref) return false;
    }
    for (int i = 0; i < f->nparams; i++) {
        if (f->param_borrow[i] == BORROW_RW) return false;
    }
    if (preserves_nodes(a, f->body, true, depth, budget)) return true;
    // 何も書き換えないと型検査の副作用解析で分かれば足りる
    return effect_fn_writes_nothing((Function*)f);
}

// 引数の関数を呼ぶ操作の副作用。区間木の演算は構築時に確かめる
static unsigned function_effects(Analysis* a, const Node* n, Operation op,
        unsigned depth, unsigned* budget) {
    if (op == TREE_LOG && a->impure_callbacks) return AGGREGATES;
    for (const Node* p = n->args; p; p = p->next) {
        if (function_value(p) && !pure_callback(a, p, depth, budget)) {
            if (op == TREE_NEW) a->impure_callbacks = true;
            return AGGREGATES;
        }
    }
    return 0;
}

// factory が O(1) で副作用が無いと分かっている辞書への参照
static bool node_has_pure_dict_lookup(const Analysis* a, const Node* n) {
    return calls_factory(operation(a, n)) && n->left_child && variable(n->left_child)
        && lookup(a->state, canonical(a, n->left_child)).pure_factory;
}

static bool is_pure_o1_factory(Analysis* a, const Node* arg) {
    if (!arg) return false;
    if (arg->kind == ND_FUNCREF && arg->func) {
        const Function* f = arg->func;
        if (f->from_prelude && !f->klass && f->len >= 5 && !memcmp(f->name, "zero_", 5)) return true;
        unsigned budget = 256;
        return preserves_function(a, f, 0, &budget);
    }
    if (arg->kind == ND_LAMBDA && arg->func && arg->func->body) {
        const Node* body = arg->func->body;
        if (body->kind == ND_BLOCK) body = body->body;
        if (body && body->kind == ND_RETURN && !body->next && body->left_child) {
            NodeKind k = body->left_child->kind;
            return k == ND_NUM || k == ND_BOOL || k == ND_INFLIT;
        }
    }
    return false;
}

static const Node* dfs_written(Analysis* a, const Node* n);
static const Bound* dfs_call_work(Analysis* a, const Node* call, const Function* f);

static unsigned node_effects(Analysis* a, const Node* n) {
    // 追記になった `+=` の `__add__` は呼ばれない。書き込み先は代入の側で扱う
    if (n->iadd_inplace) return 0;
    Operation op = operation(a, n);
    if (node_has_pure_dict_lookup(a, n)) return 0;
    unsigned budget = 4096;
    if (takes_functions(op)) return function_effects(a, n, op, 0, &budget);
    if (op == UNMODELED && a->memo_wrapper && call_target(a, n) == a->memo_wrapper) return 0;
    if (op == UNMODELED && (dfs_written(a, n)
            || preserves_function(a, call_target(a, n), 0, &budget))) return 0;
    return call_effects(op);
}

static bool prints(Operation op) {
    return op == PRINT_INT || op == PRINT_ARRAY || op == PRINT_STRING;
}

static bool ignored_debug(const Node* n) {
    return n->kind == ND_FUNCALL && n->debug_call && !spell_debug_mode;
}

static bool rw_slot(const Analysis* a, const Node* target) {
    if (!target || target->kind != ND_LVAR) return false;
    for (int i = 0; i < a->fn->nparams; i++) {
        if (target->offset == layout_param_offset(i)) return a->fn->param_borrow[i] == BORROW_RW;
    }
    return false;
}

/* s の中の、種類が written の要素の要約を落とす。配列の長さは変わらないので残す。 */
static bool drop_elements(Analysis* a, Size* s, SizeKind written) {
    if (!s->element) return false;
    if (s->element->kind == written) {
        s->element = NULL;
        s->total = NULL;
        return true;
    }
    Size child = *s->element;
    if (!drop_elements(a, &child, written)) return false;
    s->element = save_size(a, child);
    return true;
}

// 2 段以上内側の要素の要約だけを落とす。配列自身の要素は残す
static bool drop_nested(Analysis* a, Size* s, SizeKind written) {
    if (!s->element) return false;
    Size child = *s->element;
    if (!drop_elements(a, &child, written)) return false;
    s->element = save_size(a, child);
    return true;
}

static bool unnamed(const Node* key) {
    return !key->name || !key->len;
}

/* 要素の大きさは `[0; n]` なら 0 のように覚えている。要素への書き込みは別名
 * （借用した行、反復の書き戻し）を通ることがあるので、影響し得る配列から
 * 同じ種類の要素の要約を落とす。名前のある配列 root の直下への書き込みなら、
 * 他の名前のある配列の直下の要素（入力の max(a) など）は残せる。root が
 * NULL のときはすべて落とす。 */
static void forget_elements(Analysis* a, SizeKind written, const Node* root) {
    for (const Binding* b = a->state; b; b = b->next) {
        Size current = lookup(a->state, &b->key);
        // 一時変数は写し元が分からなければ、書き込みが届くとみなす
        bool all = !root || current.aliased || same_slot(&b->key, root)
            || (current.borrowed ? same_slot(current.borrowed, root) : unnamed(&b->key));
        if (all ? drop_elements(a, &current, written) : drop_nested(a, &current, written)) {
            a->mutation_epoch++;
            store(a, &b->key, current);
        }
    }
}

// 要素の書き込み先が、名前のある配列の直下なら、その配列
static const Node* written_root(const Analysis* a, const Node* target) {
    unsigned depth = 0;
    while (target && (target->kind == ND_INDEX || target->kind == ND_ASSIGN)) {
        if (target->kind == ND_INDEX) {
            depth++;
            target = target->left_child;
        } else target = target->right_child;
    }
    if (depth != 1 || !variable(target) || unnamed(target) || rw_slot(a, target)) return NULL;
    return target;
}

static Path place_path(const Node* target) {
    Path p = {0};
    while (target) {
        if (variable(target)) {
            p.root = target;
            return p;
        }
        if (target->kind == ND_INDEX || target->kind == ND_TINDEX) {
            p.depth++;
            target = target->left_child;
        } else if (target->kind == ND_MEMBER && !target->func && value_field(target)) {
            p.depth++;
            target = target->left_child;
        } else if (target->kind == ND_ASSIGN || (target->kind == ND_UNARY && target->op.unop == OP_ADDR)) {
            target = target->left_child;
        } else break;
    }
    return p;
}

// rw 引数と参照捕捉、rw 引数を持つ関数が直接書く大域は、別の名前の実体と同じになり得る
static bool shared_slot(const Analysis* a, const Node* key) {
    if (key->kind == ND_CAPVAR || rw_slot(a, key)) return true;
    for (int i = 0; key->kind == ND_GVAR && i < a->fn->nparams; i++) {
        if (a->fn->param_borrow[i] == BORROW_RW) return true;
    }
    return false;
}

static bool wild_root(const Analysis* a, const Node* root) {
    if (!root || shared_slot(a, root)) return true;
    View* v = find_view(a, root);
    if (!v) return false;
    View* group = view_group(v);
    for (View* p = a->views; p; p = p->next) {
        if (view_group(p) == group && (p->wild || shared_slot(a, &p->key))) return true;
    }
    return false;
}

#define NOT_ANCESTOR (-2)

static int merge_depth(int old, int new) {
    if (old == NOT_ANCESTOR || old == new) return new;
    return old <= 0 || new <= 0 ? -1 : 2;
}

/* path の値（長さや中身）が変わる書き込みを別名へ反映する。path が根なら根の長さが、
 * それより深ければ根の何段か内側の長さが変わる。根を中に含む（指し元の）変数は
 * 長さを保ち、内側の要約だけを落とす。ほかの別名は長さも忘れる。
 * straight なら本体の 1 回の書き込みとして、行の要約を伸ばす。replaced は置き換えた
 * 値で、NULL なら 1 要素の追記。straight でなければ（ループ入口の忘却）落とす。 */
// straight で置き換えが無い書き込みは、長さを added だけ伸ばす
static void mutate(Analysis* a, Path path, bool straight, const Size* replaced,
        const Bound* added) {
    if (wild_root(a, path.root)) {
        unsigned kinds = 1u << ARRAY;
        if (path.root) kinds |= (1u << lookup(a->state, path.root).kind) & AGGREGATES;
        invalidate(a, kinds, false, false);
        return;
    }
    for (View* v = a->views; v; v = v->next) v->rel = NOT_ANCESTOR;
    View* start = view_of(a, path.root);
    start->rel = path.depth < 3 ? path.depth : 2;
    for (bool changed = true; changed;) {
        changed = false;
        for (const ViewEdge* e = a->view_edges; e; e = e->next) {
            if (e->view->rel == NOT_ANCESTOR) continue;
            int depth = e->view->rel < 0 || e->depth < 0 ? -1 : e->view->rel + e->depth;
            int merged = merge_depth(e->source->rel, depth > 3 ? 2 : depth);
            if (merged != e->source->rel) {
                e->source->rel = merged;
                changed = true;
            }
        }
    }
    View* group = view_group(start);
    for (View* v = a->views; v; v = v->next) {
        if (view_group(v) != group) continue;
        Size s = lookup(a->state, &v->key);
        if (!informative(s)) continue;
        Size kept = {.kind = s.kind, .pure_factory = s.kind == DICT && s.pure_factory};
        if (v->rel == 0 && straight && !replaced) {
            kept.bound = combine(a, SUM, s.bound, added);
            kept.growing = s.growing;
        } else if (v->rel >= 1) {
            kept = s;
            kept.element = NULL;
            kept.total = NULL;
            if (straight && v->rel == 1 && s.element) {
                const Bound* row = replaced ? replaced->bound : added;
                Size element = {.kind = s.element->kind, .growing = s.element->growing,
                    .bound = combine(a, replaced ? MAXIMUM : SUM, s.element->bound, row)};
                kept.element = save_size(a, element);
                kept.total = combine(a, SUM, total_bytes(a, s), row);
            }
        }
        a->mutation_epoch++;
        store(a, &v->key, kept);
    }
}

// Deque や辞書の要素への参照 `*c.__at__(i)`。要素は値だけなので長さは変わらない
static bool element_ref_write(const Analysis* a, const Node* target) {
    if (!target || target->kind != ND_UNARY || target->op.unop != OP_DEREF) return false;
    const Node* call = target->left_child;
    if (!call || call->kind != ND_MCALL) return false;
    const Function* f = call_target(a, call);
    return f && f->from_prelude && f->klass && container_kind(f->klass)
        && named(f->name, f->len, "__at__") && operation(a, call) != UNMODELED;
}

static void forget_write(Analysis* a, const Node* target) {
    if (element_ref_write(a, target)) return;
    if (variable(target)) {
        Size value = lookup(a->state, target);
        if (informative(value)) store(a, target, (Size){.kind = value.kind});
    } else if (target && target->kind == ND_INDEX && target->type && target->type->kind == TY_ARRAY) {
        mutate(a, place_path(target), false, NULL, &one);
    } else if (target && target->kind == ND_INDEX && str_type(target->type)) {
        // The array keeps its length, but its longest string may have changed.
        forget_elements(a, STRING, written_root(a, target));
        while (target->kind == ND_INDEX) target = target->left_child;
        Size array = lookup(a->state, target);
        array.element = NULL;
        array.total = NULL;
        if (variable(target)) store(a, target, array);
    } else if (target && target->kind == ND_INDEX) {
        forget_elements(a, SCALAR, written_root(a, target));
    } else if (target) {
        invalidate(a, AGGREGATES, true, target->kind != ND_MEMBER);
    }
}

// `>>a[n]` の整数の要素を読む代入。書くのは max(a) が上限を表す値そのもの
static bool input_element(const Node* n) {
    return n->input_fill && n->left_child && n->left_child->type
        && n->left_child->type->kind == TY_INT;
}

static void resize(Analysis* a, const Node* root) {
    Resized* r = allocate(a, sizeof(*r));
    *r = (Resized){a->resized, root && !wild_root(a, root) ? root : NULL};
    a->resized = r;
}

static bool may_resize(const Analysis* a, const Node* source) {
    for (const Resized* r = a->resized; r; r = r->next) {
        if (!r->root || same_group(a, r->root, source)) return true;
    }
    return false;
}

static unsigned loop_effects(Analysis* a, const Node* list) {
    unsigned effects = 0;
    for (const Node* n = list; n; n = n->next) {
        if (ignored_debug(n) || n->constraint_debug || n->kind == ND_INPUT_CONSTRAINT) continue;
        if (n->kind == ND_ASSIGN || n->kind == ND_APPEND) {
            if (n->kind == ND_APPEND || n->iadd_inplace) {
                Path path = place_path(n->left_child);
                resize(a, path.root);
                mutate(a, path, false, NULL, &one);
            } else if (!input_element(n)) forget_write(a, n->left_child);
            if (rw_slot(a, n->left_child) ||
                    (!variable(n->left_child) && n->left_child && n->left_child->kind != ND_INDEX
                        && !element_ref_write(a, n->left_child))) {
                effects |= AGGREGATES;
            }
        } else if (is_call(n)) {
            Operation op = operation(a, n);
            if (inserts(op)) {
                mutate(a, place_path(n->left_child), false, NULL,
                        op == COMPRESS_EXTEND ? NULL : &one);
            }
            const Node* seen = op == UNMODELED ? dfs_written(a, n) : NULL;
            if (seen) forget_elements(a, SCALAR, seen);
            unsigned call_changes = node_effects(a, n);
            effects |= call_changes;
            if (call_changes & (1u << ARRAY)) resize(a, NULL);
            if ((n->kind == ND_MCALL || n->kind == ND_MEMBER)
                    && (op == EMPTY || op == DSU_NEW || op == RANGE_NEW || op == STRING_NEW)) {
                effects |= AGGREGATES;
            }
            if (((may_call_user(op) && !node_has_pure_dict_lookup(a, n)) && call_changes)
                    || (a->custom_putchar && prints(op))) {
                invalidate(a, AGGREGATES, true, a->address_taken);
                effects |= AGGREGATES;
                resize(a, NULL);
            }
        } else if (n->kind == ND_UNARY && n->op.unop == OP_ADDR) {
            forget_write(a, n->left_child);
            a->address_taken = true;
        } else if (n->kind == ND_EXCHANGE_SLOTS) {
            forget_write(a, n->left_child);
            forget_write(a, n->right_child);
            resize(a, NULL);
        }
        const Node* children[] = {n->left_child, n->right_child, n->cond, n->then, n->els,
            n->init, n->inc, n->body, n->args == n->right_child ? NULL : n->args, n->named_args};
        for (size_t i = 0; i < sizeof(children) / sizeof(*children); i++) {
            effects |= loop_effects(a, children[i]);
        }
    }
    return effects;
}

static Estimate estimate(Analysis* a, const Node* n);
static const Bound* harmonic_sum(Analysis* a, const Bound* span, const Bound* trips);
static Estimate analyze_call(Analysis* a, const Node* n, Function* fn, Size* args, int argc,
        Size receiver, bool method, const Node* callback, bool globals);

static bool vclass_has_dynamic_fields(const Type* t, int depth) {
    if (!t || !type_is_value_class((Type*)t) || depth >= 16) return false;
    Class* c = layout_class((Type*)t);
    for (Field* f = c->fields; f; f = f->next) {
        if (!f->type) continue;
        if (f->type->kind == TY_ARRAY || f->type->kind == TY_TUPLE) return true;
        if (type_is_value_class(f->type) && vclass_has_dynamic_fields(f->type, depth + 1)) return true;
    }
    return false;
}

// 行の長さの合計を「行数 × 最長の行」より細かく追えている、1 段の配列の配列
static bool summed_rows(Analysis* a, const Type* type, Size size) {
    return type && type->kind == TY_ARRAY && type->elem->kind == TY_ARRAY
        && (scalar_value(type->elem->elem) || str_type(type->elem->elem))
        && size.bound && size.total && size.element
        && !same(size.total, combine(a, PRODUCT, size.bound, size.element->bound));
}

static const Bound* volume(Analysis* a, const Type* type, Size size) {
    if (!type) return NULL;
    if (type_is_value_class((Type*)type)) {
        if (!vclass_has_dynamic_fields(type, 0)) return &one;
        if (size.bound) return size.bound == &zero ? &one : size.bound;
        return NULL;
    }
    if (type->kind != TY_ARRAY) return scalar_value(type) || str_type(type) ? &one : NULL;
    if (!size.bound) return NULL;
    if (size.bound == &zero) return &one;
    if (summed_rows(a, type, size)) return combine(a, SUM, size.bound, size.total);
    const Bound* child = scalar_value(type->elem) || str_type(type->elem) ? &one
        : size.element ? volume(a, type->elem, *size.element) : NULL;
    return combine(a, PRODUCT, size.bound, child);
}

static Quantity array_storage(Analysis* a, const Type* type, Size size) {
    if (!type || type->kind != TY_ARRAY || !size.bound) return (Quantity){0, true};
    Quantity len = size.bound->numeric;
    Quantity element = {layout_array_elem_stride((Type*)type)};
    if (summed_rows(a, type, size)) {
        Quantity header = {layout_array_header_bytes()};
        Quantity rows = quantity(PRODUCT, len, quantity(SUM, element, header));
        Quantity cells = quantity(PRODUCT, size.total->numeric,
            (Quantity){layout_array_elem_stride((Type*)type->elem)});
        return quantity(SUM, header, quantity(SUM, rows, cells));
    }
    if (type->elem->kind == TY_ARRAY) {
        Quantity child = size.element ? array_storage(a, type->elem, *size.element) : (Quantity){0, true};
        element = quantity(SUM, element, child);
    } else if (!scalar_value(type->elem) && !str_type(type->elem)) {
        element.partial = true;
    }
    return quantity(SUM, (Quantity){layout_array_header_bytes()}, quantity(PRODUCT, len, element));
}

static void allocate_array(Analysis* a, const Type* type, Size size) {
    a->array_bytes = quantity(SUM, a->array_bytes, array_storage(a, type, size));
}

// 要素がスカラーの配列を 1 本確保する分（要素型の Type が手元に無いとき）
static void allocate_scalars(Analysis* a, const Bound* length) {
    a->array_bytes = quantity(SUM, a->array_bytes,
        quantity(PRODUCT, length->numeric, (Quantity){8}));
}

// 整数配列の要素の絶対値の上限を表す記号
static const Size* largest_element(Analysis* a, const Node* n, const char* array) {
    const char* name = format(a, "max(%s)", array);
    if (symbol_used(a, name, (int)strlen(name))) name = format(a, "max(in@%u)", ++a->input_count);
    mark_symbol_used(a, name);
    note(a, n, format(a, "%s = 配列 %s の要素の絶対値の上限", name, array));
    return save_size(a, (Size){.bound = atom(a, name), .unit = true});
}

/* 解放の費用。値は一度だけ解放し、解放量はその値を作った費用を超えない。
 * 作った費用は生成の式で数えている（数えられなければそこで未推定になる）ので、
 * ループで大きさを忘れて解放量が分からなくても、合計の上界は変わらない。 */
static const Bound* release_cost(Analysis* a, const Type* type, Size size) {
    const Bound* b = volume(a, type, size);
    return b ? b : &zero;
}

static const Bound* check_drops(Analysis* a, const DropVar* drops) {
    const Bound* cost = &zero;
    for (const DropVar* d = drops; d; d = d->next) {
        if (copy_depth(d->type) > 0) {
            cost = combine(a, SUM, cost, release_cost(a, d->type, local(a->state, d->offset)));
        }
    }
    return cost;
}

static Estimate estimate_list(Analysis* a, const Node* n) {
    Estimate result = {&zero, {0}};
    const Node* list = n;
    const Node* enclosing_list = a->statement_list;
    a->statement_list = list;
    const Node* checks = NULL;
    for (const Node* p = n; p && !checks; p = p->next) {
        if (constraint_list(p)) checks = p;
    }
    if (checks) apply_constraints_early(a, list, checks, NULL);
    for (; n; n = n->next) {
        Estimate item = estimate(a, n);
        if (n == checks) checks = NULL;
        else if (checks && n->kind == ND_ASSIGN && variable(n->left_child)
                && !assigned_between(n->next, checks, n->left_child)) {
            apply_constraints_early(a, list, checks, n->left_child);
        }
        result.cost = combine(a, SUM, result.cost, item.cost);
        result.size = item.size;
        result.stops = item.stops;
        if (item.stops) break;
    }
    a->statement_list = enclosing_list;
    return result;
}

static const Bound* copy_cost(Analysis* a, const Node* n, const Type* type, Size size,
        const char* detail) {
    allocate_array(a, type, size);
    const Bound* total = volume(a, type, size);
    const Bound* b = require_size(a, n, total, "コピーする値のディープコピー量が不明");
    if (total) note(a, n, format(a, "%s O(%s)", detail, b == &zero ? "1" : b->text));
    return total ? scale_numeric(a, b, COST_ARRAY_RW) : b;
}

// 長さ size の整列の費用。radix は [int] の基数ソート
static const Bound* sort_work(Analysis* a, const Node* n, const Bound* size, bool radix) {
    const char* reason = "ソートする配列の長さが不明";
    if (radix) return scale_numeric(a, require_size(a, n, size, reason), COST_RADIX_SORT);
    const Bound* work = require_size(a, n, combine(a, PRODUCT, size, logarithm(a, size)), reason);
    return scale_numeric(a, work, COST_SORT_NLOGN);
}

// Compress<int> の整列は、既定の LLVM バックエンドでは基数ソート
static bool int_compress(const Function* f) {
    return !ctx_current()->asm_backend && f->klass->targ_count == 1
        && f->klass->targs[0]->kind == TY_INT;
}

static Size range_size(Analysis* a, Size lo, Size hi, Size inclusive) {
    Size range = {.kind = RANGE, .bound = combine(a, MAXIMUM, lo.bound, hi.bound),
        .nonneg = nonnegative(lo)};
    const Bound* distance = combine(a, SUM, lo.bound, hi.bound);
    if (distance && range.bound) {
        Quantity trips = quantity(SUM, distance->numeric, (Quantity){1});
        range.iterations = with_numeric(a, range.bound, trips);
    }
    if (lo.exact && hi.exact && inclusive.exact && lo.number == hi.number && !inclusive.number) {
        range.iterations = &zero;
    } else if (range.iterations == &zero) {
        range.iterations = &one;
    }
    return range;
}

static void conditional_cost(Analysis* a, const Node* n, const char* operation_name,
        const char* category, const Bound* cost, const char* condition) {
    if (cost) {
        note(a, n, format(a, "%s %s（1回） O(%s) / %s",
                operation_name, category, cost == &zero ? "1" : cost->text, condition));
    }
}

/* str is a shared pointer in arrays: copying or dropping an element is O(1).
 * Each new str allocates a [char] block and the object around it. */
static void allocate_strs(Analysis* a, const Bound* count, const Bound* bytes, uint64_t copies) {
    Quantity n = count ? count->numeric : (Quantity){0, true};
    Quantity len = bytes ? bytes->numeric : (Quantity){0, true};
    Quantity headers = quantity(PRODUCT, n, (Quantity){layout_array_header_bytes() + layout_word_bytes()});
    a->array_bytes = quantity(SUM, a->array_bytes,
        quantity(SUM, headers, quantity(PRODUCT, len, (Quantity){copies})));
}

/* min(x, y) is bounded by either side, so prefer a constant, then any known one. */
static const Bound* shorter(const Bound* x, const Bound* y) {
    if (!x) return y;
    if (!y) return x;
    if (!y->numeric.partial && (x->numeric.partial || y->numeric.value < x->numeric.value)) return y;
    return x;
}

static const Bound* element_bound(Size s) {
    return s.element ? s.element->bound : NULL;
}

static const Bound* total_bytes(Analysis* a, Size s) {
    if (s.total) return s.total;
    return s.bound == &zero ? &zero : combine(a, PRODUCT, s.bound, element_bound(s));
}

static Size string_array(Analysis* a, const Bound* count, const Bound* longest, const Bound* total) {
    return (Size){.kind = ARRAY, .bound = count, .total = total,
        .element = save_size(a, (Size){.kind = STRING, .bound = longest})};
}

/* Name the value being read after the variable receiving it, when possible. */
static const char* input_name(Analysis* a) {
    const char* name = NULL;
    if (a->pending_input_name && a->pending_input_len > 0
            && !symbol_used(a, a->pending_input_name, a->pending_input_len)) {
        name = format(a, "%.*s", a->pending_input_len, a->pending_input_name);
    } else {
        name = format(a, "in@%u", ++a->input_count);
    }
    a->pending_input_name = NULL;
    a->pending_input_len = 0;
    mark_symbol_used(a, name);
    return name;
}

/* 引数の関数へ渡す値の大きさ。要素の要約は「どの要素もこれ以下」なので、
 * ちょうどの値や 2 の冪としては扱わない。 */
static Size argument_size(const Size* element, const Type* type) {
    if (!element || element->kind != size_kind(type)) return (Size){.kind = size_kind(type)};
    Size s = *element;
    s.nonneg = nonnegative(s);
    s.exact = false;
    s.exponent = s.mask_bits = NULL;
    s.mask_loop = s.borrowed = NULL;
    s.aliased = s.growing = false;
    return s;
}

typedef struct {
    const Bound* cost; // 1 回の呼び出しの費用の分かる部分。本体が分からなければ NULL
    bool complete; // 費用がすべて分かった
    Size returns;
    Quantity memory; // 1 回の呼び出しの確保量
} Callback;

/* arg の関数を 1 回呼ぶ費用。params は各引数の大きさの上限。 */
static Callback callback_call(Analysis* a, const Node* n, const Node* arg, const Size* params,
        bool globals) {
    Callback result = {0};
    result.memory.partial = true;
    unsigned budget = 4096;
    if (arg->kind != ND_LAMBDA && arg->kind != ND_FUNCREF) {
        unknown(a, n, "変数に入れた関数の呼び出し費");
        return result;
    }
    if (!pure_callback(a, arg, 0, &budget)) {
        unknown(a, n, "引数の関数が外の値を書き換える可能性があり、呼び出し費が不明");
        return result;
    }
    Function* fn = (Function*)arg->func;
    Size args[MAX_PARAMS] = {0};
    int argc = fn->nparams < MAX_PARAMS ? fn->nparams : MAX_PARAMS;
    for (int i = 0; i < argc; i++) {
        args[i] = params ? params[i] : (Size){.kind = size_kind(fn->param_types[i])};
    }
    Quantity before = a->array_bytes;
    a->array_bytes = (Quantity){0};
    unsigned unknowns = a->unknowns;
    Estimate call = analyze_call(a, n, fn, args, argc, (Size){0}, false, arg, globals);
    result.memory = a->array_bytes;
    a->array_bytes = before;
    result.cost = call.cost;
    result.complete = a->unknowns == unknowns;
    result.returns = call.size;
    return result;
}

static const Node* function_argument(const Node* n) {
    for (const Node* p = n->args; p; p = p->next) {
        if (function_value(p)) return p;
    }
    return NULL;
}

// 呼び出しを times 回繰り返す費用と確保量
static const Bound* repeated(Analysis* a, const Node* n, const Bound* times, Callback call,
        uint64_t weight, const char* reason) {
    a->array_bytes = quantity(SUM, a->array_bytes, quantity(PRODUCT,
        times ? times->numeric : (Quantity){0, true}, call.memory));
    const Bound* each = unit_cost(a, weight);
    if (call.cost) each = combine(a, SUM, each, call.cost);
    return require_size(a, n, combine(a, PRODUCT, times, each), reason);
}


/* 配列の高階メソッド。関数の引数には要素の大きさの上限を渡し、本体の費用に
 * 呼び出し回数を掛ける。 */
static const Bound* higher_order(Analysis* a, const Node* n, Operation op, const Function* f,
        Size first, Size* result) {
    const Bound* size = first.bound;
    const Type* array = n->left_child ? n->left_child->type : NULL;
    const Type* elem = array && array->kind == TY_ARRAY ? array->elem : NULL;
    const Node* arg = function_argument(n);
    const char* name = f->name;
    int len = f->len;
    const char* reason = "操作対象の要素数が不明";
    bool compare = op == SORT_CALLBACK;
    bool keyed = op == SORT_KEY || named(name, len, "min_by") || named(name, len, "max_by");
    if (!elem || !arg) {
        unknown(a, n, "呼び出し先の本体費（未対応の prelude 操作）");
        return &one;
    }
    Size params[MAX_PARAMS] = {0};
    // scan の累積値は呼ぶたびに大きくなり得るので、大きさを渡さない
    const Size* element = named(name, len, "scan") ? NULL : first.element;
    for (int i = 0; i < 2; i++) params[i] = argument_size(element, elem);
    // `(添え字, 要素)` を受ける形。添え字は配列の長さ未満の非負整数
    const Type* taken = !compare && !named(name, len, "scan") && f->nparams == 2
        ? f->param_types[1] : NULL;
    if (taken && taken->kind == TY_FUNC && taken->func_nparams == 2) {
        params[0] = (Size){.kind = SCALAR, .bound = size, .nonneg = true};
    }
    Callback call = callback_call(a, n, arg, params, true);

    const Bound* times = size;
    if (compare) {
        times = combine(a, PRODUCT, size, logarithm(a, size));
        reason = "ソートする配列の長さが不明";
    }
    const Bound* work = repeated(a, n, times, call, compare ? COST_SORT_NLOGN : COST_ARRAY_RW, reason);
    // キーの比較。int などは 1 回、str は長さに比例する
    if (keyed) {
        const Type* key = arg->type ? arg->type->func_ret : NULL;
        const Bound* each = scalar_value(key) ? &one
            : str_type(key) && call.complete ? call.returns.bound : NULL;
        const Bound* comparisons = size;
        if (op == SORT_KEY) comparisons = combine(a, PRODUCT, size, logarithm(a, size));
        const Bound* total = require_size(a, n, combine(a, PRODUCT, comparisons, each),
            each ? reason : "キーの比較費用が不明");
        work = combine(a, SUM, work, scale_numeric(a, total,
            op == SORT_KEY ? COST_SORT_NLOGN : COST_ARRAY_RW));
    }

    bool keeps = op == SORT_CALLBACK || op == SORT_KEY || named(name, len, "filter");
    if (keeps) {
        // 並べ替えと filter は、要素をそのまま集める
        result->bound = size;
        result->element = first.element;
        result->total = first.total;
        result->unit = first.unit;
        if (result->kind == ARRAY && !scalar_value(elem) && !str_type(elem)) {
            work = combine(a, SUM, work, copy_cost(a, n, array, first, "要素のコピー"));
        }
    } else if (named(name, len, "map") || named(name, len, "scan")) {
        result->bound = size;
        result->unit = first.unit;
        const Type* made = n->type && n->type->kind == TY_ARRAY ? n->type->elem : NULL;
        if (made && named(name, len, "map") && call.complete && call.returns.bound
                && call.returns.kind == size_kind(made)) {
            result->element = save_size(a, argument_size(&call.returns, made));
        }
        // 配列を返す map は、最初の結果を要素数だけ複製してから埋める
        if (made && !scalar_value(made) && !str_type(made)) {
            work = combine(a, SUM, work, copy_cost(a, n, n->type, *result, "結果のコピー"));
        }
    } else if (sum_method(f)) {
        // 和の絶対値は、要素数 × f の戻り値の上限以下（`a.map(f).sum` と同じ）
        if (result->kind == SCALAR && call.complete && call.returns.kind == SCALAR) {
            result->bound = combine(a, PRODUCT, size, call.returns.bound);
            result->nonneg = nonnegative(call.returns);
        }
    } else if (named(name, len, "min_by") || named(name, len, "max_by")) {
        Size item = argument_size(first.element, elem);
        if (!scalar_value(elem) && !str_type(elem)) {
            work = combine(a, SUM, work, copy_cost(a, n, elem, item, "要素のコピー"));
        }
        *result = item;
    } else if (named(name, len, "count_if") || named(name, len, "find_if")) {
        result->bound = size;
        result->unit = first.unit;
        result->nonneg = named(name, len, "count_if");
    }
    // 要素をコピーする形の確保量は copy_cost で数えた
    if (result->kind == ARRAY && (scalar_value(elem) || str_type(elem))) {
        allocate_array(a, n->type, *result);
    }
    return work;
}

// first_true / last_true は範囲の長さの対数回だけ述語を呼ぶ
static const Bound* range_search(Analysis* a, const Node* n, Size range, Size* result) {
    const Node* arg = function_argument(n);
    if (!arg) {
        unknown(a, n, "呼び出し先の本体費（未対応の prelude 操作）");
        return &one;
    }
    // 下端の符号が分からなくても、長さは両端の絶対値の和を超えない
    Size position = {.bound = range.bound, .nonneg = range.nonneg};
    Size params[MAX_PARAMS] = {position};
    Callback call = callback_call(a, n, arg, params, true);
    result->bound = range.bound;
    if (range.iterations == &zero) return &one;
    return repeated(a, n, logarithm(a, range.bound), call, 1, "二分探索する範囲の大きさが不明");
}

/* 区間木の構築。演算の費用を木の大きさに持たせ、以後の操作で掛ける。演算は
 * 後の時点の大域を読むので、構築時の大域の大きさは渡さない。 */
static const Bound* tree_build(Analysis* a, const Node* n, const Bound* size, bool from_array,
        bool ctor, Size* result) {
    const Bound* each = &one;
    Callback combining = {0};
    bool first = true;
    for (const Node* p = n->args; p; p = p->next) {
        if (!function_value(p)) continue;
        Callback call = callback_call(a, n, p, NULL, false);
        if (first) combining = call;
        first = false;
        each = combine(a, SUM, each, call.complete ? call.cost : NULL);
    }
    const Bound* work = scale_numeric(a, require_size(a, n, size, "木の論理サイズが不明"), COST_ARRAY_RW);
    // 配列からの構築だけが、結合を要素数回呼ぶ
    if (from_array && size) {
        if (combining.cost) {
            work = combine(a, SUM, work, combine(a, PRODUCT, size, combining.cost));
        }
    }
    if (ctor) {
        result->bound = size;
        result->op_cost = first ? NULL : each;
    }
    return work;
}

static const Bound* tree_query(Analysis* a, const Node* n, const Function* f, Size tree) {
    const Bound* depth = require_size(a, n, logarithm(a, tree.bound), "木の論理サイズが不明");
    const Bound* each = unit_cost(a, COST_TREE_LOG);
    if (tree.op_cost) each = combine(a, SUM, each, tree.op_cost);
    const Node* pred = function_argument(n);
    if (pred && (named(f->name, f->len, "max_right") || named(f->name, f->len, "min_left"))) {
        Callback call = callback_call(a, n, pred, NULL, true);
        a->array_bytes = quantity(SUM, a->array_bytes,
            quantity(PRODUCT, depth->numeric, call.memory));
        if (call.cost) each = combine(a, SUM, each, call.cost);
    }
    const Bound* work = combine(a, PRODUCT, depth, each);
    if (!tree.op_cost) {
        conditional_cost(a, n, "区間木", "条件付き最悪", work, "結合・作用・合成 O(1)");
        unknown(a, n, "区間木の結合・作用・合成の費用");
    }
    return work;
}

static const Bound* range_trips(Analysis* a, Size lo, Size hi, bool inclusive);

static Estimate estimate_call(Analysis* a, const Node* n) {
    if (ignored_debug(n)) return (Estimate){&one, {0}};
    if (n->lit_id > 0) {
        char* bytes;
        int len;
        str_lit_get(n->lit_id, &bytes, &len);
        return (Estimate){&one, {.kind = STRING, .bound = same_as_constant(a, (uint64_t)len)}};
    }

    Operation op = operation(a, n);
    const Function* f = call_target(a, n);
    bool method = n->kind == ND_MCALL || n->kind == ND_MEMBER;
    bool ctor = n->kind == ND_FUNCALL && n->klass && f && f->klass
        && named(f->name, f->len, "__init__");
    Estimate receiver = estimate(a, method || n->kind == ND_VCALL ? n->left_child : NULL);
    const Bound* cost = receiver.cost;
    Size args[MAX_PARAMS] = {0};
    unsigned receiver_epoch = a->mutation_epoch;
    unsigned arg_epochs[MAX_PARAMS] = {0};
    int argc = 0;
    for (const Node* p = n->args; p; p = p->next) {
        Estimate arg = estimate(a, p);
        cost = combine(a, SUM, cost, arg.cost);
        if (argc < MAX_PARAMS) {
            arg_epochs[argc] = a->mutation_epoch;
            args[argc++] = arg.size;
        }
    }
    if (a->mutation_epoch != receiver_epoch && receiver.size.kind != SCALAR) {
        receiver.size.bound = NULL;
        receiver.size.iterations = NULL;
    }
    for (int i = 0; i < argc; i++) {
        if (a->mutation_epoch != arg_epochs[i] && args[i].kind != SCALAR) {
            args[i].bound = NULL;
            args[i].iterations = NULL;
        }
    }
    Size first = method ? receiver.size : args[0];
    const Bound* size = first.bound;
    const Bound* work = &one;
    Size result = {.kind = size_kind(n->type)};

    bool has_receiver = method || ctor;
    if (f && !f->from_prelude) {
        for (int i = has_receiver ? 1 : 0; i < f->nparams && i - (int)has_receiver < argc; i++) {
            if (f->param_types[i] && f->param_types[i]->kind == TY_TUPLE
                    && !scalar_value(f->param_types[i])) {
                unknown(a, n, "タプル引数の受け渡し");
            }
            Type* pt = f->param_types[i];
            if (!pt || (pt->kind != TY_ARRAY && !(type_is_value_class(pt) && vclass_has_dynamic_fields(pt, 0))) || f->param_borrow[i]) continue;
            if (f->implicit_ro_params & (1ULL << i)) {
                note(a, n, format(a, "引数%dの入口コピー省略（証明済み暗黙 ro）", i + 1));
            } else {
                const Bound* copy = copy_cost(a, n, pt, args[i - (int)has_receiver],
                        "呼び出し先の入口コピー");
                cost = combine(a, SUM, cost, copy);
            }
        }
    }

    Size second = method ? args[0] : args[1];
    switch (op) {
        case STR_UNIT: break;
        case STR_CHAR: result = (Size){.kind = STRING, .bound = &one}; break;
        case STR_CONCAT:
            result.bound = combine(a, SUM, size, second.bound);
            work = scale_numeric(a, require_size(a, n, result.bound, "連結する文字列の長さが不明"), COST_STR_BYTE);
            // copy of self, doubling growth while appending, then str()'s own copy
            allocate_strs(a, &one, result.bound, 4);
            break;
        case STR_REPEAT:
            result.bound = combine(a, PRODUCT, size, extent(a, args[0]));
            work = scale_numeric(a, require_size(a, n, result.bound, "文字列の繰り返し後の長さが不明"), COST_ARRAY_RW);
            allocate_strs(a, &one, result.bound, 2);
            break;
        case STR_SEARCH:
            // glibc memchr / memmem: linear in both lengths even in the worst case
            work = scale_numeric(a, require_size(a, n, combine(a, SUM, size, second.bound),
                    "部分文字列を探す文字列の長さが不明"), COST_STR_BYTE);
            break;
        case STR_COMPARE:
            work = scale_numeric(a, require_size(a, n, shorter(size, second.bound),
                    "比較する文字列の長さが不明"), COST_STR_BYTE);
            break;
        case STR_MAP: case STR_SCAN:
            work = scale_numeric(a, require_size(a, n, size, "操作する文字列の長さが不明"), COST_ARRAY_RW);
            if (op == STR_MAP) {
                result = (Size){.kind = STRING, .bound = size};
                allocate_strs(a, &one, size, 2);
            }
            break;
        case STR_COUNT: case STR_REPLACE: {
            // 素朴な照合なので、最悪は本文の長さ × 探す文字列の長さ
            const Bound* pattern = second.bound == &zero ? &one : second.bound;
            const Bound* scan = combine(a, PRODUCT, size, pattern);
            work = scale_numeric(a, require_size(a, n, scan, "探す文字列の長さが不明"), COST_STR_BYTE);
            if (op == STR_COUNT) {
                result = (Size){.bound = combine(a, SUM, size, &one), .nonneg = true};
                break;
            }
            const Bound* added = args[1].bound == &zero ? &one : args[1].bound;
            const Bound* length = combine(a, PRODUCT, combine(a, SUM, size, &one), added);
            result = (Size){.kind = STRING, .bound = length};
            work = combine(a, SUM, work, scale_numeric(a,
                    require_size(a, n, length, "置き換え後の長さが不明"), COST_ARRAY_RW));
            allocate_strs(a, &one, length, 2);
            break;
        }
        case STR_SPLIT: {
            // A multi-byte separator slices the string at every position.
            const Bound* sep = second.bound;
            bool single = sep && !sep->numeric.partial && sep->numeric.value <= 1;
            const Bound* bytes = single ? size : combine(a, PRODUCT, size, sep);
            work = scale_numeric(a, require_size(a, n, bytes, "分割する文字列の長さが不明"), COST_ARRAY_RW);
            const Bound* count = combine(a, SUM, size, &one);
            result = string_array(a, count, size, size);
            allocate_strs(a, count, bytes, 2);
            break;
        }
        case PRINTABLE_INF_ARRAY:
            // Parts are fixed-width integer/INF strings, joined in one allocation.
            result.bound = scale_numeric(a, size, 22);
            work = scale_numeric(a, require_size(a, n, size, "出力する配列の長さが不明"),
                COST_ARRAY_RW + 32 * COST_STR_BYTE);
            allocate_strs(a, size, same_as_constant(a, 21), 3);
            allocate_strs(a, &one, result.bound, 1);
            break;
        case STR_JOIN: {
            const Bound* separators = combine(a, PRODUCT, size, second.bound);
            const Bound* length = combine(a, SUM, total_bytes(a, second), separators);
            work = require_size(a, n, combine(a, SUM, second.bound, length), "join する文字列の長さが不明");
            work = scale_numeric(a, work, COST_ARRAY_RW);
            result = (Size){.kind = STRING, .bound = length};
            allocate_strs(a, &one, length, 2);
            break;
        }
        case STRARR_SEARCH: {
            const Bound* each = combine(a, SUM, &one, shorter(element_bound(first), second.bound));
            work = scale_numeric(a, require_size(a, n, combine(a, PRODUCT, size, each),
                    "検索する文字列配列の長さが不明"), COST_ARRAY_RW);
            break;
        }
        case READ_STR: {
            a->reads_stdin = true;
            const char* name = input_name(a);
            result = (Size){.kind = STRING, .bound = atom(a, format(a, "%s.len", name)), .unit = true};
            note(a, n, format(a, "%s.len = この読み取り位置で得る文字列のバイト数の上限", name));
            allocate_strs(a, &one, result.bound, 2);
            break;
        }
        case READ_STR_ARRAY: {
            a->reads_stdin = true;
            const char* name = input_name(a);
            const Bound* count = require_size(a, n, extent(a, first), "読み込む要素数が不明");
            const Bound* longest = atom(a, format(a, "%s[].len", name));
            const Bound* bytes = atom(a, "B(stdin)");
            result = string_array(a, extent(a, first), longest, bytes);
            work = count;
            note(a, n, format(a, "%s[].len = 読み取る各文字列のバイト数の上限", name));
            allocate_strs(a, count, bytes, 2);
            break;
        }
        case UNIT: break;
        case LENGTH:
            if (first.kind == ARRAY) copy_tag(&result, first, 0);
            result.bound = size;
            result.nonneg = true;
            result.unit = first.unit;
            break;
        case LINEAR: case ARRAY_RESULT: case UNIQUE: case PRINT_ARRAY: case PRINT_STRING: case STRING_NEW:
            if (op == ARRAY_RESULT || op == UNIQUE || op == STRING_NEW) result.bound = size;
            // 並べ直しや重複除去は、元の要素をそのまま集める
            if ((op == UNIQUE || (op == ARRAY_RESULT && named(f->name, f->len, "rev")))
                    && result.kind == ARRAY) {
                result.element = first.element;
                result.total = first.total;
                copy_tag(&result, first, 0);
            }
            work = require_size(a, n, size, op == PRINT_STRING
                    ? "出力する文字列のバイト数が不明" : "操作対象の要素数が不明");
            if (op == UNIQUE) {
                a->has_expected = true;
                conditional_cost(a, n, "unique", "期待", size, "ハッシュが十分に分散");
                if (size) {
                    // Internal Dict<T, bool> hash table overhead (~48 bytes per unique element).
                    a->array_bytes = quantity(SUM, a->array_bytes,
                        quantity(PRODUCT, size->numeric, (Quantity){48}));
                }
            }
            if (op == LINEAR || op == ARRAY_RESULT || op == UNIQUE) {
                work = scale_numeric(a, work, COST_ARRAY_RW);
            }
            break;
        case ITER_NEW:
            // 反復対象を写し取る型は、その長さぶんの費用がかかる
            if (first.kind == RANGE) {
                result.iterations = first.iterations;
                result.stepped_total = first.stepped_total;
                result.stepped_in = first.stepped_in;
                result.element = save_size(a, (Size){.bound = first.bound, .nonneg = first.nonneg});
            } else if (n->left_child && n->left_child->type && n->left_child->type->kind == TY_INT) {
                result.iterations = extent(a, first);
                result.element = save_size(a, (Size){.bound = first.bound, .nonneg = true});
            } else if (first.kind == STRING) {
                result.iterations = size;
                result.element = save_size(a, (Size){.kind = STRING, .bound = &one});
            } else {
                result.iterations = size;
                result.element = first.element;
                work = scale_numeric(a, require_size(a, n, size, "反復対象のサイズが不明"), COST_ARRAY_RW);
            }
            result.origin = n->left_child;
            break;
        case ITER_NEXT:
            if (first.element && first.element->kind == result.kind) {
                result = *first.element;
                result.growing = false;
                result.aliased |= result.kind == ARRAY;
            }
            break;
        case ARRAY_POP:
            if (first.element && first.element->kind == result.kind) {
                result = *first.element;
                result.growing = result.aliased = false;
            }
            break;
        case CONCAT:
            result.bound = combine(a, SUM, size, args[0].bound);
            work = scale_numeric(a, require_size(a, n, result.bound, "連結する配列の長さが不明"), COST_ARRAY_RW);
            break;
        case REPEAT:
            // 長さ 1 の配列を n 回繰り返すと長さ n
            if (first.tag == CONSTANT_TAG && first.off == 1) length_tag(&result, args[0]);
            result.bound = combine(a, PRODUCT, size, extent(a, args[0]));
            // The general prelude loop can still visit n iterations for a
            // nonempty receiver whose length is bounded by a constant.
            result.unit = size && !size->numeric.partial && size->numeric.value == 1
                && args[0].unit;
            work = require_size(a, n, result.bound, "配列の繰り返し後の長さが不明");
            if (n->type && n->type->kind == TY_ARRAY && n->type->elem->kind == TY_ARRAY) {
                // 行も値として複製する
                result.element = first.element;
                result.total = combine(a, PRODUCT, total_bytes(a, first), extent(a, args[0]));
                work = require_size(a, n, combine(a, SUM, result.bound, result.total),
                        "繰り返す行の長さが不明");
            }
            work = scale_numeric(a, work, COST_ARRAY_RW);
            break;
        case SLICE:
            if (result.kind == ARRAY) copy_tag(&result, first, 0);
            result.bound = size; // normalized slice length is at most the source length
            result.element = first.element; // any subset of the elements
            result.total = first.total;
            result.unit = first.unit;
            work = scale_numeric(a, require_size(a, n, size, "スライス元の配列の長さが不明"), COST_ARRAY_RW);
            if (result.kind == STRING) allocate_strs(a, &one, size, 1);
            break;
        case SORT: case SORT_COPY:
            if (radix_sorted(call_target(a, n))) {
                work = scale_numeric(a, require_size(a, n, size, "ソートする配列の長さが不明"), COST_RADIX_SORT);
            } else {
                work = require_size(a, n, combine(a, PRODUCT, size, logarithm(a, size)), "ソートする配列の長さが不明");
                work = scale_numeric(a, work, COST_SORT_NLOGN);
            }
            if (op == SORT_COPY) {
                copy_tag(&result, first, 0);
                result.bound = size;
                result.unit = first.unit;
                result.element = first.element;
                work = combine(a, SUM, work, copy_cost(a, n, n->type, first, "sorted 内の配列コピー"));
            }
            break;
        case SORT_CALLBACK: case SORT_KEY: case HIGHER_ORDER:
            work = higher_order(a, n, op, f, first, &result);
            if (op == HIGHER_ORDER && result.kind == ARRAY
                    && (named(f->name, f->len, "map") || named(f->name, f->len, "filter"))) {
                copy_tag(&result, first, 0);
            }
            break;
        case RANGE_SEARCH:
            work = range_search(a, n, args[0], &result);
            break;
        case READ_INT: case READ_ARRAY: {
            a->reads_stdin = true;
            work = &one;
            if (op == READ_INT) {
                const char* name = input_name(a);
                result.bound = atom(a, name);
                result.unit = true;
                note(a, n, format(a, "%s = この読み取り位置で得る整数の絶対値の上限", name));
            } else {
                result.bound = extent(a, first);
                result.unit = first.unit;
                length_tag(&result, first);
                work = combine(a, SUM, work, require_size(a, n, result.bound, "読み込む要素数が不明"));
            }
            break;
        }
        case PRINT_INT:
            // A fixed-width integer has at most 20 output bytes plus delimiters.
            break;
        case TO_STRING:
            result = (Size){.kind = STRING, .bound = &one};
            allocate_strs(a, &one, same_as_constant(a, 20), 1);
            break;
        case RANGE_NEW:
            result = range_size(a, args[0], args[1], args[2]);
            // 下端の符号が分からない範囲は、回数を決めない
            if (!nonnegative(args[0]) && !nonpositive(args[0])) result.iterations = NULL;
            break;
        case COUNT_RANGE:
            result.kind = RANGE;
            result.nonneg = true;
            result.bound = result.iterations = extent(a, first);
            break;
        case IOTA: case RANGE_TO_ARRAY: {
            // 要素数と値の大きさは範囲と同じ規則で決める。r.to_array は範囲の回数をそのまま使う
            const Bound* count = first.iterations;
            Size element = {.bound = first.bound, .nonneg = first.nonneg};
            if (op == IOTA) {
                Size lo = f->nparams == 2 ? args[0] : constant(a, 0);
                Size hi = f->nparams == 2 ? args[1] : args[0];
                count = range_trips(a, lo, hi, false);
                element.nonneg = nonnegative(lo);
                element.bound = element.nonneg ? extent(a, hi) : combine(a, MAXIMUM, lo.bound, hi.bound);
                // 下端が 0 以上なら、長さは上端を超えない
                if (element.nonneg) {
                    length_tag(&result, hi);
                    result.unit = hi.unit;
                }
            }
            result.bound = count;
            result.element = save_size(a, element);
            work = scale_numeric(a, require_size(a, n, count, "連番の配列の要素数が不明"), COST_ARRAY_RW);
            break;
        }
        case SIZE_PRESERVING:
            result = first;
            if (first.kind == RANGE && named(f->name, f->len, "step")) {
                const LoopContext* outer = a->loop_context;
                result.stepped_total = NULL;
                result.stepped_in = NULL;
                if (outer && outer->positive_index && variable(n->args)
                        && same_slot(n->args, outer->positive_index)) {
                    result.stepped_total = harmonic_sum(a, first.iterations, outer->trips);
                    result.stepped_in = outer->loop;
                }
            }
            break;
        case ABSOLUTE:
            result = (Size){.bound = first.bound, .nonneg = true, .unit = first.unit};
            break;
        case EMPTY:
            if (ctor) {
                result.bound = &zero;
                if (result.kind == DICT) {
                    result.pure_factory = is_pure_o1_factory(a, n->args);
                    a->array_bytes = quantity(SUM, a->array_bytes, (Quantity){64});
                }
            } else unknown(a, n, "初期化メソッドの直接呼び出し後のサイズ");
            break;
        case HEAP_PUSH:
            // ループで伸びる Heap の配列の作り直しは、全周回で最後の大きさの分だけ
            if (first.growing) {
                work = scale_numeric(a, require_size(a, n, logarithm(a, size),
                        "push 前の Heap の要素数が不明"), COST_HEAP_LOG);
            } else work = require_size(a, n, size, "push 前の Heap の要素数が不明");
            conditional_cost(a, n, "Heap.push", "償却", logarithm(a, size),
                    "空からの操作列、要素比較 O(1)");
            break;
        case HEAP_POP:
            work = scale_numeric(a, require_size(a, n, logarithm(a, size), "pop 前の Heap の要素数が不明"), COST_HEAP_LOG);
            break;
        case DICT_SEARCH: case DICT_INSERT: case DICT_LOOKUP: case DICT_ENTRY:
            if (container_kind(f->klass) == IN_ORDERED_MAP) {
                work = scale_numeric(a, require_size(a, n, logarithm(a, size),
                        "OrderedMap の要素数が不明"), COST_TREE_LOG);
                if (calls_factory(op) && !node_has_pure_dict_lookup(a, n)) {
                    unknown(a, n, "欠損キーの factory の費用");
                }
                if (op != DICT_SEARCH && op != DICT_LOOKUP) {
                    a->array_bytes = quantity(SUM, a->array_bytes, (Quantity){24});
                }
                break;
            }
            a->has_expected = true;
            work = unit_cost(a, op == DICT_INSERT ? COST_DICT_SET : COST_DICT_GET);
            if (op == DICT_SEARCH) {
                conditional_cost(a, n, "Dict.has", "期待", &one, "キーのハッシュが十分に分散");
            } else if (op == DICT_INSERT) {
                conditional_cost(a, n, "Dict の挿入", "期待償却", &one,
                        "空からの操作列、ハッシュが十分に分散");
                // Amortized per-entry hash table storage (ks, vs, hs, slots with growth).
                a->array_bytes = quantity(SUM, a->array_bytes, (Quantity){64});
            } else {
                conditional_cost(a, n, "Dict の参照", "期待償却", &one,
                        "空からの操作列、ハッシュが十分に分散し factory O(1)");
                if (!node_has_pure_dict_lookup(a, n)) unknown(a, n, "欠損キーの factory の費用");
                // d[k] の読み取りはキーを登録しない
                else if (op == DICT_ENTRY)
                    a->array_bytes = quantity(SUM, a->array_bytes, (Quantity){64});
            }
            break;
        case C_INSERT: case C_REMOVE: case C_QUERY: {
            Container kind = container_kind(f->klass);
            if (kind == IN_ORDERED_SET) {
                work = scale_numeric(a, require_size(a, n, logarithm(a, size),
                        "OrderedSet の要素数が不明"), COST_TREE_LOG);
            } else if (kind == IN_ORDERED_MAP) {
                work = scale_numeric(a, require_size(a, n, logarithm(a, size),
                        "OrderedMap の要素数が不明"), COST_TREE_LOG);
            } else if (kind == IN_COMPRESS) {
                work = unit_cost(a, COST_ARRAY_RW);
                conditional_cost(a, n, "Compress への追加", "償却", &one, "空からの操作列");
            } else if (kind == IN_DEQUE) {
                work = unit_cost(a, COST_ARRAY_RW);
                if (op == C_INSERT) {
                    conditional_cost(a, n, "Deque への追加", "償却", &one, "空からの操作列");
                }
            } else {
                a->has_expected = true;
                work = unit_cost(a, op == C_INSERT ? COST_DICT_SET : COST_DICT_GET);
                conditional_cost(a, n, kind == IN_DICT ? "Dict の削除" : "Set の操作",
                        "期待償却", &one, "空からの操作列、ハッシュが十分に分散");
            }
            if (op == C_INSERT) {
                a->array_bytes = quantity(SUM, a->array_bytes,
                    (Quantity){kind == IN_DEQUE || kind == IN_COMPRESS ? 16
                        : kind == IN_ORDERED_SET ? 24 : 64});
            }
            break;
        }
        case C_RANK:
            work = require_size(a, n, blocks(a, size), "OrderedSet の要素数が不明");
            if (named(f->name, f->len, "lower_bound") || named(f->name, f->len, "upper_bound")) {
                result = (Size){.bound = size, .nonneg = true};
            }
            break;
        case C_COPY: case C_SCAN:
            if (op == C_COPY) result.bound = size;
            work = scale_numeric(a, require_size(a, n, size, "容器の要素数が不明"), COST_ARRAY_RW);
            break;
        case C_FROM: {
            const Bound* count = args[0].bound;
            Container kind = container_kind(f->klass);
            if (kind == IN_SET) {
                a->has_expected = true;
                conditional_cost(a, n, "Set の生成", "期待", count, "ハッシュが十分に分散");
                work = scale_numeric(a, require_size(a, n, count, "Set にする配列の長さが不明"),
                        COST_DICT_SET);
            } else {
                work = scale_numeric(a, require_size(a, n,
                        combine(a, PRODUCT, count, logarithm(a, count)),
                        "OrderedSet にする配列の長さが不明"), COST_TREE_LOG);
            }
            result.bound = count;
            a->array_bytes.partial = true;
            break;
        }
        case C_SETOP: {
            const Bound* other = args[0].bound;
            const Bound* both = combine(a, SUM, size, other);
            work = scale_numeric(a, require_size(a, n, both, "Set の要素数が不明"), COST_DICT_SET);
            a->has_expected = true;
            conditional_cost(a, n, "Set の集合演算", "期待", both, "ハッシュが十分に分散");
            result.bound = named(f->name, f->len, "union") ? both
                : named(f->name, f->len, "diff") ? size : shorter(size, other);
            a->array_bytes.partial = true;
            break;
        }
        case ARRAY_COMPRESS: {
            work = sort_work(a, n, size, radix_sorted(call_target(a, n)));
            work = combine(a, SUM, work, scale_numeric(a, work ? size : NULL, COST_ARRAY_RW));
            result.bound = size;
            result.nonneg = true;
            // 順位は長さより小さい
            result.element = save_size(a, (Size){.bound = size, .nonneg = true});
            allocate_array(a, n->type, result); // 値の順に並べた添字
            break;
        }
        case COMPRESS_FROM: {
            Size from = args[0];
            work = sort_work(a, n, from.bound, int_compress(f));
            work = combine(a, SUM, work, copy_cost(a, n, n->args->type, from, "Compress 内の配列コピー"));
            result.bound = from.bound;
            break;
        }
        case COMPRESS_EXTEND: {
            const Bound* added = args[0].bound;
            work = scale_numeric(a, require_size(a, n, added, "追加する配列の長さが不明"), COST_ARRAY_RW);
            if (added) {
                a->array_bytes = quantity(SUM, a->array_bytes,
                    quantity(PRODUCT, added->numeric, (Quantity){16}));
            } else a->array_bytes.partial = true;
            break;
        }
        case COMPRESS_BUILD:
            work = sort_work(a, n, size, int_compress(f));
            break;
        case COMPRESS_SEARCH:
            work = scale_numeric(a, require_size(a, n, logarithm(a, size),
                    "Compress の要素数が不明"), COST_SEARCH_LOG);
            if (!named(f->name, f->len, "has")) result = (Size){.bound = size, .nonneg = true};
            break;
        case COMPRESS_MAP: {
            const Bound* count = args[0].bound;
            const Bound* total = combine(a, PRODUCT, count, logarithm(a, size));
            work = scale_numeric(a, require_size(a, n, total,
                    "Compress.map の配列の長さか要素数が不明"), COST_SEARCH_LOG);
            result.bound = count;
            result.nonneg = true;
            result.element = save_size(a, (Size){.bound = size, .nonneg = true});
            break;
        }
        case M_UNIT:
            if (ctor) result = (Size){.kind = result.kind};
            break;
        case M_GCD:
            // 64 ビット整数の互除法は最大でも 90 回程度
            work = unit_cost(a, 20 * COST_DIV_MOD);
            break;
        case M_INV:
            // 法が 2^31 未満の累乗は 31 回、1 回につき剰余 2 回
            work = unit_cost(a, n->func && class_named(n->func->klass, "ModInt")
                    ? 62 * COST_DIV_MOD : COST_DIV_MOD);
            break;
        case M_POW: {
            const Bound* exponent = args[0].bound;
            work = exponent ? scale_numeric(a, logarithm(a, exponent), 2 * COST_DIV_MOD)
                : unit_cost(a, 128 * COST_DIV_MOD);
            break;
        }
        case M_BOOLS:
            result = (Size){.kind = ARRAY, .bound = extent(a, args[0]), .unit = args[0].unit};
            work = scale_numeric(a, require_size(a, n, result.bound, "bools の長さが不明"), COST_ARRAY_RW);
            break;
        case PERMS_NEW: case PERMS_OF: {
            // 長さ n の順列は高々 n! 通り。長さが分からなければ回数も決めない
            const Bound* length = op == PERMS_NEW ? extent(a, first) : size;
            Size element = {.bound = op == PERMS_NEW ? length : NULL, .nonneg = true};
            Size row = {.kind = ARRAY, .bound = length,
                .element = op == PERMS_NEW ? save_size(a, element) : first.element};
            result.bound = length;
            result.iterations = length ? factorial(a, length) : NULL;
            result.element = save_size(a, row);
            if (op == PERMS_NEW) {
                work = require_size(a, n, length, "順列の長さが不明");
            } else {
                work = require_size(a, n, combine(a, PRODUCT, length, logarithm(a, length)),
                        "順列にする配列の長さが不明");
                work = scale_numeric(a, work, COST_SORT_NLOGN);
            }
            work = scale_numeric(a, work, op == PERMS_NEW ? COST_ARRAY_RW : 1);
            if (length) allocate_scalars(a, length);
            break;
        }
        case PERMS_ITER:
            result.iterations = first.iterations;
            result.element = first.element;
            work = scale_numeric(a, require_size(a, n, size, "順列の長さが不明"), COST_ARRAY_RW);
            result.bound = size;
            result.origin = n->left_child;
            if (size) allocate_scalars(a, size);
            break;
        case PERMS_NEXT:
            // 順列 1 つ分の複製と、作業用の配列を次へ進める分
            if (first.element && first.element->kind == result.kind) {
                result = *first.element;
                result.growing = result.aliased = false;
            }
            work = scale_numeric(a, require_size(a, n, size, "順列の長さが不明"), 2 * COST_ARRAY_RW);
            break;
        case NEXT_PERM:
            work = scale_numeric(a, require_size(a, n, size, "並べ替える配列の長さが不明"),
                    COST_ARRAY_RW);
            break;
        case DIGITS: case TO_BASE: {
            // 進数は 2 以上なので、値の大きさが分からなくても桁数は 64 以下
            const Bound* length = first.bound ? logarithm(a, extent(a, first))
                : same_as_constant(a, 64);
            if (op == DIGITS && f->nparams == 3) {
                length = combine(a, SUM, length,
                        require_size(a, n, extent(a, args[1]), "digits の長さが不明"));
            }
            result = (Size){.kind = op == DIGITS ? ARRAY : STRING, .bound = length};
            work = scale_numeric(a, length, COST_DIV_MOD);
            if (op == DIGITS) {
                result.element = save_size(a, (Size){.bound = args[0].bound, .nonneg = true});
                if (length) allocate_array(a, n->type, result);
            } else if (length) {
                allocate_strs(a, &one, length, 2);
            }
            break;
        }
        case M_BITS:
            result = (Size){.kind = ARRAY, .bound = same_as_constant(a, 64)};
            work = unit_cost(a, 64 * COST_ARRAY_RW);
            break;
        case M_DECIMAL:
            result = (Size){.kind = STRING, .bound = extent(a, args[0])};
            work = scale_numeric(a, require_size(a, n, result.bound, "decimal の桁数が不明"), COST_DIV_MOD);
            if (result.bound) allocate_strs(a, &one, result.bound, 2);
            break;
        case READ_ARRAY2: {
            a->reads_stdin = true;
            const Bound* rows = extent(a, first);
            const Bound* columns = extent(a, args[1]);
            const Bound* cells = combine(a, PRODUCT, rows, columns);
            work = require_size(a, n, combine(a, SUM, rows, cells), "読み込む要素数が不明");
            Size row = {.kind = ARRAY, .bound = columns};
            length_tag(&row, args[1]);
            result = (Size){.kind = ARRAY, .bound = rows, .total = cells,
                .element = save_size(a, row)};
            length_tag(&result, first);
            break;
        }
        case READ_FLOAT:
            a->reads_stdin = true;
            result = (Size){0};
            break;
        case TREE_NEW:
            work = tree_build(a, n, size, args[0].kind == ARRAY, ctor, &result);
            break;
        case TREE_LOG:
            work = tree_query(a, n, f, first);
            break;
        case BEATS_NEW:
            work = scale_numeric(a, require_size(a, n, size, "SegTreeBeats の要素数が不明"),
                    COST_BEATS_BUILD);
            if (ctor) result.bound = size;
            break;
        case BEATS_UPDATE: case BEATS_QUERY:
            work = scale_numeric(a, require_size(a, n, logarithm(a, size),
                    "SegTreeBeats の要素数が不明"),
                    op == BEATS_UPDATE ? COST_BEATS_LOG : COST_BEATS_QUERY);
            break;
        case BEATS_AMORTIZED: {
            const Bound* depth = require_size(a, n, logarithm(a, size), "SegTreeBeats の要素数が不明");
            const Bound* squared = combine(a, PRODUCT, depth, depth);
            work = scale_numeric(a, squared, COST_BEATS_LOG2);
            conditional_cost(a, n, "SegTreeBeats", "償却", size ? squared : NULL,
                    "構築からの操作列全体で均した値");
            break;
        }
        case DSU_NEW:
            work = scale_numeric(a, require_size(a, n, size, "DSU の要素数が不明"), COST_ARRAY_RW);
            if (ctor) result.bound = size;
            break;
        case DSU_LOG:
            work = scale_numeric(a, require_size(a, n, logarithm(a, size), "DSU の要素数が不明"), COST_DSU_LOG);
            conditional_cost(a, n, "DSU", "償却", size ? atom(a, format(a, "α(%s)", size->text)) : NULL,
                    "初期化からのサイズ併合と経路半減の操作列");
            break;
        case UNMODELED:
            if (n == a->recursive_call) break;
            if (f && f == a->memo_wrapper) {
                work = unit_cost(a, COST_DICT_GET);
                break;
            }
            const Bound* dfs_cost = dfs_call_work(a, n, f);
            if (dfs_cost) {
                work = dfs_cost;
                break;
            }
            if (f && !f->from_prelude) {
                Estimate callee = analyze_call(a, n, (Function*)f, args, argc, receiver.size,
                        has_receiver, NULL, true);
                work = callee.cost;
                if (!ctor) result = callee.size;
            } else if (f) unknown(a, n, format(a, "呼び出し先 %.*s の本体費（未対応の prelude 操作）", f->len, f->name));
            else if (n->name) unknown(a, n, format(a, "外部呼び出し %.*s または組み込み操作の費用",
                        n->len, n->name));
            else unknown(a, n, "呼び出し先または組み込み操作の費用");
            break;
    }
    // a.max / a.min / a.sum の値の上限は、要素の上限から決まる
    bool array_method = f && f->klass && class_has_lang(f->klass, "array");
    bool extreme = n->builtin == BUILTIN_INT_ARRAY_MAX || n->builtin == BUILTIN_INT_ARRAY_MIN
        || (array_method && (named(f->name, f->len, "max") || named(f->name, f->len, "min")));
    bool total = n->builtin == BUILTIN_INT_ARRAY_SUM
        || (array_method && named(f->name, f->len, "sum"));
    if (op == LINEAR && first.element && first.element->kind == result.kind) {
        if (extreme) {
            result = *first.element;
        } else if (total && result.kind == SCALAR) {
            result.bound = combine(a, PRODUCT, size, first.element->bound);
            result.nonneg = nonnegative(*first.element);
        }
    }
    unsigned effects = node_effects(a, n);
    const Node* seen = op == UNMODELED ? dfs_written(a, n) : NULL;
    if (seen) forget_elements(a, SCALAR, seen);
    if (a->custom_putchar && prints(op)) {
        unknown(a, n, "利用者定義 putchar の呼び出し費");
        effects = AGGREGATES;
    }
    if (effects) invalidate(a, effects, effects == AGGREGATES,
            effects == AGGREGATES && a->address_taken);
    if (inserts(op)) {
        mutate(a, place_path(n->left_child), true, NULL,
                op == COMPRESS_EXTEND ? args[0].bound : &one);
    }
    if ((op == EMPTY || op == DSU_NEW || op == RANGE_NEW || op == STRING_NEW) && method) {
        invalidate(a, AGGREGATES, false, false);
    }
    if (result.kind == ARRAY && op != UNMODELED && op != SORT_COPY && op != ARRAY_POP
            && op != HIGHER_ORDER && op != SORT_KEY && op != SORT_CALLBACK) {
        allocate_array(a, n->type, result);
    }
    if (op == STRING_NEW) allocate_strs(a, &one, result.bound, 1);
    if (result.kind == HEAP ||
            result.kind == TREE || result.kind == DSU || op == HEAP_PUSH ||
            (result.kind == DICT && op != EMPTY && op != COMPRESS_FROM) ||
            (calls_factory(op) && !node_has_pure_dict_lookup(a, n))) a->array_bytes.partial = true;
    return (Estimate){combine(a, SUM, cost, work), result};
}

static bool is_binop(const Node* n, BinOp op) {
    return n && n->kind == ND_BINOP && n->op.binop == op;
}

static bool is_slot(const Node* n, const Node* key) {
    return key && variable(n) && same_slot(n, key);
}

static bool assigns(const Node* n, const Node* key) {
    return n && n->kind == ND_ASSIGN && is_slot(n->left_child, key) && !n->left_child->next;
}

static bool updates_by(const Node* expr, const Node* key, BinOp op) {
    return is_binop(expr, op) && is_slot(expr->left_child, key) && expr->right_child;
}

static bool increment(const Node* n, const Node* key) {
    if (!assigns(n, key) || !updates_by(n->right_child, key, OP_ADD)) return false;
    const Node* step = n->right_child->right_child;
    return step->kind == ND_NUM && step->val > 0;
}

/* 同じスロットに届く隠れた更新と、周回末尾の更新を飛ばす経路を除く。
 * 長さだけを使うときは配列の要素への代入や、容器から取り出す操作を許す。 */
enum { ALLOW_CONTINUE = 1, LENGTH_ONLY = 2, MONOTONE = 4 };

static bool stable_progress(Analysis* a, const Node* list, const Node* key, const Node* write,
        const Node* call, unsigned flags) {
    bool length = flags & LENGTH_ONLY;
    for (const Node* n = list; n; n = n->next) {
        if (ignored_debug(n) || n->constraint_debug || n->kind == ND_INPUT_CONSTRAINT) continue;
        if (!modeled_node(n->kind) || n->kind == ND_CAPVAR
                || (n->kind == ND_CONTINUE && !(flags & ALLOW_CONTINUE))
                || (n->kind == ND_UNARY && n->op.unop == OP_ADDR)) return false;
        if ((n->kind == ND_ASSIGN || n->kind == ND_APPEND) && n != write
                && !((flags & MONOTONE) && increment(n, key))) {
            for (const Node* t = n->left_child; t; t = variable(t) ? t->next : NULL) {
                Path path = place_path(t);
                if (!path.root && !element_ref_write(a, t)) return false;
                if (path.root && (length ? same_group(a, path.root, key) : is_slot(path.root, key))
                        && (!length || n->kind == ND_APPEND || path.depth == 0)) return false;
            }
        }
        if (is_call(n) && n != call) {
            Operation op = operation(a, n);
            if (may_call_user(op) || (a->custom_putchar && prints(op))) return false;
            Path recv = place_path(n->left_child);
            if (length && recv.root && same_group(a, key, recv.root)
                    && (inserts(op) || op == EMPTY)) return false;
        }
        const Node* children[] = {n->left_child, n->right_child, n->cond, n->then,
            n->els, n->body, n->init, n->inc,
            n->args == n->right_child ? NULL : n->args, n->named_args};
        for (size_t i = 0; i < sizeof(children) / sizeof(*children); i++) {
            if (!stable_progress(a, children[i], key, write, call,
                    flags | (n->kind == ND_WHILE ? ALLOW_CONTINUE : 0))) return false;
        }
    }
    return true;
}

static const Node* statements(const Node* n) {
    return n && n->kind == ND_BLOCK ? n->body : n;
}

static const Node* last_statement(const Node* body) {
    const Node* last = statements(body);
    while (last && last->next) last = last->next;
    return last;
}

static bool decreasing(const Node* expr, const Node* key, bool* logarithmic) {
    if (!expr || expr->kind != ND_BINOP || !is_slot(expr->left_child, key) || !expr->right_child
            || expr->right_child->kind != ND_NUM) return false;
    long step = expr->right_child->val;
    *logarithmic = (expr->op.binop == OP_DIV && step >= 2)
        || (expr->op.binop == OP_SHR && step > 0 && step < 64);
    return *logarithmic || (expr->op.binop == OP_SUB && step > 0);
}

typedef struct {
    const Node* counter;
    Size inside;
    const Node* limit;
    Size limit_inside;
    const Bound* shared; // 親ループ全体での反復上限
} LoopProof;

static const Bound* square_root_bound(Analysis* a, const Bound* top) {
    if (!top) return NULL;
    return with_numeric(a, same(top, &one) || same(top, &zero) ? &one
            : atom(a, format(a, "√%s", operand_text(a, top))),
        (Quantity){square_root(top->numeric.value) + 1, top->numeric.partial});
}

/* 幅が 2 以上のとき、両端の間にある mid で一方を置き換える。 */
static const Bound* bisection_count(Analysis* a, const Node* loop, const Node* c, LoopProof* proof) {
    const Node* diff = c->right_child;
    if (loop->inc || c->left_child->kind != ND_NUM
            || c->left_child->val < (c->op.binop == OP_LT ? 1 : 2)
            || !is_binop(diff, OP_SUB) || !variable(diff->left_child)
            || !variable(diff->right_child)) return NULL;
    const Node* hi = diff->left_child;
    const Node* lo = diff->right_child;
    if (same_slot(hi, lo) || shared_slot(a, hi) || shared_slot(a, lo)) return NULL;
    const Node* first = statements(loop->then);
    if (!first || first->kind != ND_ASSIGN || !variable(first->left_child)
            || first->left_child->next || shared_slot(a, first->left_child)) return NULL;
    const Node* mid = first->left_child;
    if (same_slot(mid, hi) || same_slot(mid, lo)) return NULL;
    const Node* average = first->right_child;
    if (!is_binop(average, OP_DIV) || !average->right_child || average->right_child->kind != ND_NUM
            || average->right_child->val != 2 || !is_binop(average->left_child, OP_ADD)) return NULL;
    const Node* sum = average->left_child;
    if (!((is_slot(sum->left_child, hi) && is_slot(sum->right_child, lo))
            || (is_slot(sum->left_child, lo) && is_slot(sum->right_child, hi)))) return NULL;
    const Node* branch = last_statement(loop->then);
    if (branch->kind != ND_IF) return NULL;
    const Node* x = statements(branch->then);
    const Node* y = statements(branch->els);
    if (!x || !y || x->next || y->next || !is_slot(x->right_child, mid) || !is_slot(y->right_child, mid)) return NULL;
    if (assigns(x, lo) && assigns(y, hi)) {
        const Node* tmp = x;
        x = y;
        y = tmp;
    }
    if (!assigns(x, hi) || !assigns(y, lo)) return NULL;
    if (!stable_progress(a, loop->then, hi, x, NULL, 0)
            || !stable_progress(a, loop->then, lo, y, NULL, ALLOW_CONTINUE)
            || !stable_progress(a, loop->then, mid, first, NULL, ALLOW_CONTINUE)) return NULL;
    Size high = lookup(a->state, hi), low = lookup(a->state, lo);
    const Bound* width = combine(a, SUM, high.bound, low.bound);
    if (!width) return NULL;
    Size inside = {.bound = combine(a, MAXIMUM, high.bound, low.bound),
        .nonneg = nonnegative(high) && nonnegative(low)};
    *proof = (LoopProof){.counter = hi, .inside = inside, .limit = lo, .limit_inside = inside};
    return logarithm(a, width);
}

/* while x % p == 0: x /= p。0 から始まらず、割り切れるときだけ割る。 */
static const Bound* dividing_count(Analysis* a, const Node* loop, const Node* c,
        LoopProof* proof, const Node** write) {
    if (loop->inc || !is_binop(c, OP_EQ) || !is_binop(c->left_child, OP_MOD)
            || c->right_child->kind != ND_NUM || c->right_child->val != 0) return NULL;
    const Node* key = c->left_child->left_child;
    const Node* divisor = c->left_child->right_child;
    if (!variable(key) || shared_slot(a, key)) return NULL;
    const Node* update = statements(loop->then);
    while (update && (!assigns(update, key) || !updates_by(update->right_child, key, OP_DIV))) {
        update = update->next;
    }
    if (!update) return NULL;
    const Node* step = update->right_child->right_child;
    if (divisor->kind == ND_NUM) {
        if (step->kind != ND_NUM || step->val != divisor->val || magnitude(step->val) < 2) return NULL;
    } else if (variable(divisor) && is_slot(step, divisor) && !shared_slot(a, divisor)) {
        Size size = lookup(a->state, divisor);
        if (endpoint(size, false) < 2 && endpoint(size, true) > -2) return NULL;
        if (!stable_progress(a, loop->then, divisor, NULL, NULL, ALLOW_CONTINUE)) return NULL;
    } else return NULL;
    Size size = lookup(a->state, key);
    if ((endpoint(size, false) <= 0 && endpoint(size, true) >= 0)
            || !stable_progress(a, loop->then, key, update, NULL, 0)) return NULL;
    const Bound* count = logarithm(a, size.bound);
    if (count) {
        if (write) *write = update;
        Size by = divisor->kind == ND_NUM ? constant(a, divisor->val) : lookup(a->state, divisor);
        proof->counter = key;
        proof->inside = (Size){.bound = size.bound, .nonneg = nonnegative(size) && endpoint(by, false) >= 2};
    }
    return count;
}

static bool removal(const Analysis* a, const Node* value, const Node* key) {
    if (!value || !is_call(value) || !is_slot(value->left_child, key)) return false;
    Operation op = operation(a, value);
    return op == ARRAY_POP || op == HEAP_POP
        || (op == C_REMOVE && container_kind(value->func->klass) == IN_DEQUE);
}

static const Node* drain_source(const Node* c) {
    if (!c) return NULL;
    if (is_call(c) && c->func && c->func->from_prelude
            && named(c->func->name, c->func->len, "__bool__")) {
        Container kind = container_kind(c->func->klass);
        if (kind == IN_HEAP || kind == IN_DEQUE || class_has_lang(c->func->klass, "array")) {
            return c->left_child;
        }
    }
    if (is_binop(c, OP_LT) && c->left_child->kind == ND_NUM && c->left_child->val == 0
            && c->right_child->kind == ND_LEN) return c->right_child->left_child;
    return NULL;
}

static const Bound* drain_count(Analysis* a, const Node* loop, const Node* c) {
    const Node* key = drain_source(c);
    if (loop->inc || !variable(key) || wild_root(a, key)) return NULL;
    for (const Node* n = statements(loop->then); n; n = n->next) {
        const Node* value = n->kind == ND_ASSIGN ? n->right_child : n;
        if (removal(a, value, key) || (value && value->kind == ND_BINOP
                && value->op.binop != OP_AND && value->op.binop != OP_OR
                && (removal(a, value->left_child, key) || removal(a, value->right_child, key)))) {
            return stable_progress(a, loop->then, key, NULL, NULL, LENGTH_ONLY)
                ? lookup(a->state, key).bound : NULL;
        }
    }
    return NULL;
}

static const Bound* harmonic_sum(Analysis* a, const Bound* span, const Bound* trips) {
    // 各項は span / i + 1 以下。異なる正の i を trips 個選ぶと最大は 1..=trips。
    return combine(a, SUM, combine(a, PRODUCT, span, logarithm(a, trips)), trips);
}

// 試し割りでは d を増やしながら、割り切れるときだけ正の n を d で割る。
static const Node* shrinking_limit(Analysis* a, const Node* body, const Node* limit, const Node* d) {
    if (endpoint(lookup(a->state, limit), false) < 1 || endpoint(lookup(a->state, d), false) < 2) return NULL;
    for (const Node* inner = statements(body); inner; inner = inner->next) {
        if (inner->kind != ND_WHILE || !is_binop(inner->cond, OP_EQ)
                || !is_binop(inner->cond->left_child, OP_MOD)) continue;
        const Node* mod = inner->cond->left_child;
        if (!is_slot(mod->left_child, limit) || !is_slot(mod->right_child, d)) continue;
        LoopProof proof = {0};
        const Node* write = NULL;
        if (dividing_count(a, inner, inner->cond, &proof, &write)) return write;
    }
    return NULL;
}

static const Bound* rising_count(Analysis* a, const Node* loop, const Node* c,
        const Node* update, LoopProof* proof) {
    const Node* key = c->left_child;
    bool square = is_binop(key, OP_MUL) && variable(key->left_child)
        && is_slot(key->right_child, key->left_child);
    if (square) key = key->left_child;
    if (!variable(key) || shared_slot(a, key) || (loop->inc && key->kind != ND_LVAR)) return NULL;
    if (!loop->inc && !assigns(update, key)) {
        for (update = statements(loop->then); update && !increment(update, key); update = update->next) {}
    }
    if (!assigns(update, key)) return NULL;
    const Node* expr = update->right_child;
    if (!expr || !expr->right_child) return NULL;
    const Node* step = expr->right_child;
    bool log = updates_by(expr, key, OP_MUL) && step->kind == ND_NUM && step->val >= 2;
    const LoopContext* outer = a->loop_context;
    bool harmonic = !square && outer && outer->positive_index && is_slot(step, outer->positive_index)
        && updates_by(expr, key, OP_ADD);
    if (!log && !harmonic && !increment(update, key)) return NULL;
    const Node* limit = c->right_child;
    const Node* root = limit->kind == ND_LEN ? limit->left_child : limit;
    bool length = limit->kind == ND_LEN;
    if (limit->kind != ND_NUM && (!variable(root) || wild_root(a, root) || same_slot(root, key)
            || (loop->inc && root->kind != ND_LVAR && !harmonic))) return NULL;
    if (!stable_progress(a, loop->then, key, update, NULL, loop->inc ? ALLOW_CONTINUE : 0)
            || !stable_progress(a, loop->cond, key, NULL, NULL, ALLOW_CONTINUE)) return NULL;
    const Node* shrink = square && !loop->inc && !length && variable(root)
        ? shrinking_limit(a, loop->then, root, key) : NULL;
    unsigned flags = ALLOW_CONTINUE | (length ? LENGTH_ONLY : 0);
    if (variable(root) && (!stable_progress(a, loop->then, root, shrink, NULL, flags)
            || !stable_progress(a, loop->cond, root, NULL, NULL, flags)
            || !stable_progress(a, loop->inc, root, NULL, NULL, flags))) return NULL;
    Size lo = lookup(a->state, key);
    Size hi = estimate(a, limit).size;
    bool shared = false;
    if (!lo.bound && !loop->inc && !square && !log && !harmonic && outer && outer->trips) {
        // カウンタは親ループの途中で単調増加し、上限も親全体で保たれる。
        lo = lookup(outer->entry, key);
        shared = lo.bound
            && stable_progress(a, outer->body, key, NULL, NULL, ALLOW_CONTINUE | MONOTONE)
            && stable_progress(a, outer->inc, key, NULL, NULL, ALLOW_CONTINUE | MONOTONE)
            && stable_progress(a, outer->cond, key, NULL, NULL, ALLOW_CONTINUE);
        if (shared && variable(root)) {
            shared = stable_progress(a, outer->body, root, NULL, NULL, ALLOW_CONTINUE | (length ? LENGTH_ONLY : 0))
                && stable_progress(a, outer->inc, root, NULL, NULL, ALLOW_CONTINUE | (length ? LENGTH_ONLY : 0))
                && stable_progress(a, outer->cond, root, NULL, NULL, ALLOW_CONTINUE | (length ? LENGTH_ONLY : 0));
        }
        if (!shared) return NULL;
    }
    if (log && endpoint(lo, false) < 1) return NULL;
    const Bound* top = square ? square_root_bound(a, extent(a, hi)) : extent(a, hi);
    if (!top) return NULL;
    const Bound* count;
    if (square) count = nonnegative(lo) ? top : combine(a, SUM, lo.bound, top);
    else count = range_trips(a, lo, hi, c->op.binop == OP_LE);
    if (!count) return NULL;
    if (harmonic) {
        if (!nonnegative(lo) || !stable_progress(a, loop->then, step, NULL, NULL, ALLOW_CONTINUE)
                || !stable_progress(a, loop->cond, step, NULL, NULL, ALLOW_CONTINUE)) return NULL;
        proof->shared = harmonic_sum(a, count, outer->trips);
    }
    if (shared) proof->shared = count;
    if (shrink) {
        proof->limit = root;
        proof->limit_inside = (Size){.bound = hi.bound, .nonneg = true, .constrained = true,
            .lower = 1, .upper = endpoint(hi, true)};
    }
    if (log) count = logarithm(a, top);
    if (count != &zero && lo.bound) {
        // 加算や乗算の後の値を読む文があっても、更新 1 回分を含む。
        const Bound* step_size = harmonic ? lookup(a->state, step).bound
            : same_as_constant(a, step->val);
        const Bound* before = nonnegative(lo) ? top : combine(a, MAXIMUM, lo.bound, top);
        const Bound* after = combine(a, log ? PRODUCT : SUM, before, step_size);
        if (after) {
            proof->counter = key;
            proof->inside = (Size){.bound = after, .nonneg = nonnegative(lo),
                .constrained = nonnegative(lo), .lower = endpoint(lo, false), .upper = LONG_MAX};
        }
    }
    return count;
}

/* 尺取りの左端。各周回で a[l] を読んでから l を進めるので、配列の長さで
 * 親ループ全体の回数を抑えられる。条件の値と配列の中身には依存しない。 */
static const Bound* indexed_cursor_count(Analysis* a, const Node* loop, const Node* update,
        LoopProof* proof) {
    const LoopContext* outer = a->loop_context;
    if (!outer || !outer->trips || loop->inc || !update || update->kind != ND_ASSIGN
            || !variable(update->left_child)) return NULL;
    const Node* key = update->left_child;
    if (!increment(update, key) || shared_slot(a, key)
            || !nonnegative(lookup(outer->entry, key))) return NULL;
    const Node* source = NULL;
    for (const Node* n = statements(loop->then); n && n != update; n = n->next) {
        if (n->kind != ND_ASSIGN || !n->right_child || n->right_child->kind != ND_BINOP) continue;
        const Node* access = n->right_child->right_child;
        if (access && access->kind == ND_INDEX && variable(access->left_child)
                && is_slot(access->right_child, key) && access->left_child->type->kind == TY_ARRAY
                && n->right_child->op.binop != OP_AND && n->right_child->op.binop != OP_OR) {
            source = access->left_child;
            break;
        }
    }
    if (!source || wild_root(a, source) ||
            !stable_progress(a, loop->then, key, update, NULL, 0) ||
            !stable_progress(a, loop->cond, key, NULL, NULL, ALLOW_CONTINUE) ||
            !stable_progress(a, outer->body, key, NULL, NULL, ALLOW_CONTINUE | MONOTONE) ||
            !stable_progress(a, outer->inc, key, NULL, NULL, ALLOW_CONTINUE | MONOTONE) ||
            !stable_progress(a, outer->cond, key, NULL, NULL, ALLOW_CONTINUE) ||
            !stable_progress(a, outer->body, source, NULL, NULL, ALLOW_CONTINUE | LENGTH_ONLY) ||
            !stable_progress(a, outer->inc, source, NULL, NULL, ALLOW_CONTINUE | LENGTH_ONLY) ||
            !stable_progress(a, outer->cond, source, NULL, NULL, ALLOW_CONTINUE | LENGTH_ONLY)) return NULL;
    const Bound* length = lookup(a->state, source).bound;
    if (length) {
        proof->shared = length;
        proof->counter = key;
        proof->inside = (Size){.bound = length, .nonneg = true};
    }
    return length;
}

static const Bound* while_count(Analysis* a, const Node* loop, LoopProof* proof) {
    if (a->address_taken || !loop->cond) return NULL;
    const Node* c = loop->cond;
    const Node* update = loop->inc ? loop->inc : last_statement(loop->then);
    if (!update || (loop->inc && update->next)) return NULL;
    const Bound* drain = drain_count(a, loop, c);
    if (drain) return drain;
    if (is_binop(c, OP_AND) && !loop->inc) c = c->left_child;
    if (!is_binop(c, OP_LT) && !is_binop(c, OP_LE)) {
        const Bound* division = dividing_count(a, loop, c, proof, NULL);
        return division ? division : indexed_cursor_count(a, loop, update, proof);
    }
    const Bound* rising = rising_count(a, loop, c, update, proof);
    if (rising) return rising;
    if (c == loop->cond) {
        const Bound* bisect = bisection_count(a, loop, c, proof);
        if (bisect) return bisect;
    }
    const Node* key = c->right_child;
    if (!c->left_child || !c->right_child || !variable(key) || shared_slot(a, key)
            || (loop->inc && key->kind != ND_LVAR) || !assigns(update, key)) {
        return indexed_cursor_count(a, loop, update, proof);
    }
    const Node* lower = c->left_child;
    Size limit;
    if (lower->kind == ND_NUM) limit = constant(a, lower->val);
    else if (variable(lower) && !same_slot(key, lower) && !shared_slot(a, lower)
            && stable_progress(a, loop->then, lower, NULL, NULL, ALLOW_CONTINUE)
            && stable_progress(a, loop->cond, lower, NULL, NULL, ALLOW_CONTINUE)) {
        limit = lookup(a->state, lower);
    } else return NULL;
    bool inclusive = c->op.binop == OP_LE;
    bool log = false;
    if (!limit.bound || !decreasing(update->right_child, key, &log)
            || (log && endpoint(limit, false) < (inclusive ? 1 : 0))
            || !stable_progress(a, loop->cond, key, NULL, NULL, ALLOW_CONTINUE)
            || !stable_progress(a, loop->then, key, update, NULL, loop->inc ? ALLOW_CONTINUE : 0)) return NULL;
    Size start = lookup(a->state, key);
    const Bound* span = nonnegative(limit) ? extent(a, start) : combine(a, SUM, start.bound, limit.bound);
    if (!span) return NULL;
    const Bound* count = log ? logarithm(a, span) : inclusive ? combine(a, SUM, span, &one) : span;
    proof->counter = key;
    proof->inside = (Size){.bound = nonnegative(limit) ? start.bound
        : combine(a, MAXIMUM, start.bound, limit.bound), .nonneg = nonnegative(limit)};
    return count;
}

static void prove_recursion(Analysis* a) {
    Function* f = a->fn;
    if (f->nparams != 1 || !f->param_types[0] || f->param_types[0]->kind != TY_INT
            || f->param_borrow[0]) return;
    Node key = {.kind = ND_LVAR, .offset = layout_param_offset(0)};
    const Node* body = statements(f->body);
    const Node* guard = NULL;
    const Node* last = NULL;
    for (const Node* p = body; p; p = p->next) {
        last = p;
        if (p->kind != ND_IF || p->els) continue;
        const Node* c = p->cond;
        const Node* ret = statements(p->then);
        if (c && c->kind == ND_BINOP && (c->op.binop == OP_LE || c->op.binop == OP_LT)
                && variable(c->left_child) && same_slot(c->left_child, &key)
                && c->right_child && c->right_child->kind == ND_NUM
                && c->right_child->val >= (c->op.binop == OP_LT ? 1 : 0)
                && ret && ret->kind == ND_RETURN && !ret->next) guard = p;
    }
    if (!guard || !last || last->kind != ND_RETURN) return;
    const Node* call = last->left_child;
    bool log = false;
    if (!call || call_target(a, call) != f || !call->args || call->args->next
            || !decreasing(call->args, &key, &log)) return;
    if (!stable_progress(a, body, &key, NULL, call, 0)) return;
    a->recursive_call = call;
    const Bound* b = lookup(a->state, &key).bound;
    a->recursive_count = log ? logarithm(a, b) : b == &zero ? &one : b;
    note(a, call, format(a, "減少引数で再帰段数 O(%s)", a->recursive_count ? a->recursive_count->text : "不明"));
}

/* `s = s + x + y` or `s = x + s`: the operands other than the one s itself. */
static bool str_concat_call(const Analysis* a, const Node* n) {
    if (!n || !is_call(n) || operation(a, n) != STR_CONCAT || !n->args) return false;
    // `__rt_spell_str_append(s, t)` passes s as the first argument.
    return n->builtin == BUILTIN_STR_APPEND || !n->args->next;
}

static Growth* growth_of(Growth* g, const Node* key) {
    for (; g; g = g->next) {
        if (same_slot(&g->key, key)) return g;
    }
    return NULL;
}

/* The operands of `x + y + z`, left to right in no particular order.
 * Returns -1 when value is not a concatenation or has too many operands. */
static int concat_operands(const Analysis* a, const Node* value, const Node** parts) {
    if (!str_concat_call(a, value)) return -1;
    int count = 0;
    while (str_concat_call(a, value)) {
        if (count >= STR_OPERANDS - 1) return -1;
        bool append = value->builtin == BUILTIN_STR_APPEND;
        parts[count++] = append ? value->args->next : value->args;
        value = append ? value->args : value->left_child;
    }
    parts[count++] = value;
    return count;
}

/* The operand that is `var` itself, or a temporary that already contains it. */
static int self_operand(const Alias* aliases, const Node** parts, int count, const Node* var) {
    for (int i = 0; i < count; i++) {
        if (!variable(parts[i])) continue;
        if (same_slot(parts[i], var)) return i;
        const Alias* p = aliases;
        while (p && !same_slot(&p->temp, parts[i])) p = p->next;
        for (int j = 0; p && j < p->count; j++) {
            if (variable(p->parts[j]) && same_slot(p->parts[j], var)) return i;
        }
    }
    return -1;
}

static bool temporary(const Node* n) {
    return variable(n) && (!n->name || !n->len);
}

/* A long `+` chain is split into `$t = a + b; v = $t + c`. */
static void track_temporary(Analysis* a, const Node* n) {
    if (n->kind != ND_ASSIGN || !temporary(n->left_child)) return;
    Alias* alias = allocate(a, sizeof(*alias));
    *alias = (Alias){.next = a->aliases, .temp = *n->left_child};
    const Node* parts[STR_OPERANDS];
    int count = concat_operands(a, n->right_child, parts);
    for (int i = 0; i < count; i++) {
        const Alias* p = a->aliases;
        while (variable(parts[i]) && p && !same_slot(&p->temp, parts[i])) p = p->next;
        bool nested = variable(parts[i]) && p;
        for (int j = 0; j < (nested ? p->count : 1) && alias->count < STR_OPERANDS; j++) {
            alias->parts[alias->count++] = nested ? p->parts[j] : parts[i];
        }
    }
    a->aliases = alias;
}

/* `v = v + x + y` or `v = x + v`. */
static bool accumulates(const Analysis* a, const Node* n) {
    const Node* target = n->left_child;
    if (!variable(target) || !str_type(target->type)) return false;
    const Node* parts[STR_OPERANDS];
    int count = concat_operands(a, n->right_child, parts);
    return count > 0 && self_operand(a->aliases, parts, count, target) >= 0;
}

static Growth* new_growth(Analysis* a, Growth* next, const Node* key) {
    Growth* g = allocate(a, sizeof(*g));
    *g = (Growth){next, {.kind = key->kind, .offset = key->offset, .name = key->name,
        .len = key->len, .type = key->type}, &zero, &zero, &zero, &zero, &zero, &zero, &zero};
    return g;
}

// 要素の長さも追う配列（[str] と配列の配列）
static bool sized_elements(const Type* t) {
    return t && t->kind == TY_ARRAY && t->elem
        && (str_type(t->elem) || t->elem->kind == TY_ARRAY);
}

/* `v += x` は x の要素を末尾へ足す。足す量は x の大きさで決まる。 */
static void record_extension(Analysis* a, const Node* n) {
    Path path = place_path(n->left_child);
    if (!path.root) return;
    const Node* key = canonical(a, path.root);
    Analysis probe = *a; // size the operand again without reporting it twice
    probe.growth = NULL;
    probe.notes = NULL;
    probe.note_tail = &probe.notes;
    for (Growth* g = a->growth; g; g = g->next) {
        if (!same_slot(&g->key, key)) continue;
        Size added = estimate(&probe, n->right_child->args).size;
        if (path.depth) {
            g->inner = combine(a, SUM, g->inner, added.bound);
            g->total = combine(a, SUM, g->total, added.bound);
        } else {
            g->count = combine(a, SUM, g->count, added.bound);
            if (sized_elements(g->key.type)) {
                g->total = combine(a, SUM, g->total, total_bytes(a, added));
                g->element = combine(a, MAXIMUM, g->element, element_bound(added));
            }
        }
    }
    a->allocations = probe.allocations;
}

/* Record the size added by one `v = v + x`, `v <- x`, `v[i] <- x` or `v[i] = row`
 * while probing. */
static void record_growth(Analysis* a, const Node* n) {
    if (!a->growth) return;
    if (is_call(n)) {
        Operation op = operation(a, n);
        if (!inserts(op)) return;
        Path receiver = place_path(n->left_child);
        if (!receiver.root || receiver.depth) return;
        const Node* key = canonical(a, receiver.root);
        const Bound* count = &one;
        if (op == COMPRESS_EXTEND) {
            Analysis probe = *a; // size the operand again without reporting it twice
            probe.growth = NULL;
            probe.notes = NULL;
            probe.note_tail = &probe.notes;
            count = estimate(&probe, n->args).size.bound;
            a->allocations = probe.allocations;
        }
        for (Growth* g = a->growth; g; g = g->next) {
            if (same_slot(&g->key, key)) g->count = combine(a, SUM, g->count, count);
        }
        return;
    }
    if (n->kind != ND_ASSIGN && n->kind != ND_APPEND) return;
    if (n->kind == ND_ASSIGN && n->iadd_inplace) {
        record_extension(a, n);
        return;
    }
    const Node* target = n->left_child;
    if (!target) return;
    Path path = place_path(target);
    bool row = n->kind == ND_ASSIGN && target->kind == ND_INDEX && target->type
        && target->type->kind == TY_ARRAY && path.depth == 1;
    if (!variable(target) && n->kind != ND_APPEND && !row) return;
    if (!path.root) return;
    const Node* key = canonical(a, path.root);
    Analysis probe = *a; // size the operands again without reporting them twice
    probe.growth = NULL;
    probe.notes = NULL;
    probe.note_tail = &probe.notes;
    const Node* parts[STR_OPERANDS];
    int operands = n->kind == ND_ASSIGN && !row ? concat_operands(a, n->right_child, parts) : -1;
    for (Growth* g = a->growth; g; g = g->next) {
        const Bound* count = &zero;
        const Bound* total = &zero;
        const Bound* element = &zero;
        const Bound* inner = &zero;
        if (n->kind == ND_APPEND) {
            if (!same_slot(&g->key, key)) continue;
            if (path.depth) {
                inner = &one;
                total = &one;
            } else {
                for (const Node* p = n->args; p; p = p->next) {
                    const Bound* len = sized_elements(g->key.type)
                        ? estimate(&probe, p).size.bound : &zero;
                    count = combine(&probe, SUM, count, &one);
                    total = combine(&probe, SUM, total, len);
                    element = combine(&probe, MAXIMUM, element, len);
                }
            }
        } else if (row) {
            if (!same_slot(&g->key, key)) continue;
            total = element = estimate(&probe, n->right_child).size.bound;
        } else {
            // A temporary counts toward every variable it was built from.
            if (!temporary(target) && !same_slot(&g->key, target)) continue;
            int self = operands > 0 ? self_operand(a->aliases, parts, operands, &g->key) : -1;
            if (self < 0) continue;
            for (int i = 0; i < operands; i++) {
                if (i != self) count = combine(&probe, SUM, count, estimate(&probe, parts[i]).size.bound);
            }
        }
        a->allocations = probe.allocations;
        g->count = combine(a, SUM, g->count, count);
        g->total = combine(a, SUM, g->total, total);
        g->element = combine(a, MAXIMUM, g->element, element);
        g->inner = combine(a, SUM, g->inner, inner);
        probe.allocations = a->allocations;
    }
    a->allocations = probe.allocations;
    track_temporary(a, n);
}

// ループ内の書き込み。root が NULL の書き込みは、どの配列にも届き得る
typedef struct Mutated Mutated;
struct Mutated {
    const Mutated* next;
    const Node* root;
};

static void mutated(Analysis* a, const Mutated** list, const Node* root) {
    Mutated* m = allocate(a, sizeof(*m));
    *m = (Mutated){*list, root && !wild_root(a, root) ? root : NULL};
    *list = m;
}

static void candidate(Analysis* a, Growth** into, const Node* key) {
    if (!growth_of(*into, key)) *into = new_growth(a, *into, key);
}

/* Collect variables written in the loop only by accumulation. `bad` holds
 * those with any other write that can change a length. */
static void find_accumulators(Analysis* a, const Node* list, Growth** found, Growth** bad,
        const Mutated** writes) {
    for (const Node* n = list; n; n = n->next) {
        if (ignored_debug(n) || n->constraint_debug) continue;
        const Node* target = n->left_child;
        if (n->kind == ND_EXCHANGE_SLOTS) {
            if (variable(n->left_child)) candidate(a, bad, n->left_child);
            if (variable(n->right_child)) candidate(a, bad, n->right_child);
        } else if (n->kind == ND_ASSIGN && temporary(target)) {
            track_temporary(a, n);
        } else if (n->kind == ND_ASSIGN && n->iadd_inplace) {
            Path path = place_path(target);
            mutated(a, writes, path.root);
            // 行への追記は、行の長さも追う配列だけが累積になる
            bool grows = !path.depth || (path.depth == 1 && path.root
                && sized_elements(path.root->type) && path.root->type->elem->kind == TY_ARRAY);
            if (path.root) candidate(a, grows ? found : bad, canonical(a, path.root));
        } else if (n->kind == ND_ASSIGN && variable(target)) {
            candidate(a, accumulates(a, n) ? found : bad, target);
        } else if (is_call(n) && inserts(operation(a, n))) {
            Path path = place_path(target);
            mutated(a, writes, path.root);
            if (path.root) candidate(a, path.depth ? bad : found, canonical(a, path.root));
        } else if (n->kind == ND_ASSIGN && element_ref_write(a, target)) {
            // 容器の要素の書き換えは、どの長さも変えない
        } else if (n->kind == ND_APPEND || n->kind == ND_ASSIGN
                || (n->kind == ND_UNARY && n->op.unop == OP_ADDR)) {
            Path path = place_path(target);
            bool str = target && str_type(target->type);
            bool row = n->kind == ND_ASSIGN && target && target->kind == ND_INDEX && target->type
                && target->type->kind == TY_ARRAY && path.depth == 1;
            if (n->kind == ND_ASSIGN && !input_element(n) && !row && !str && target
                    && !aggregate_type(target->type)) {
                // 要素の値を書くだけなら、どの長さも変わらない
            } else if (n->kind == ND_UNARY && target && !variable(target) && !aggregate_type(target->type)
                    && !str) {
                // 数値の要素の参照（交換や rw 引数）も長さを変えない
            } else if (n->kind == ND_ASSIGN && input_element(n)) {
                if (path.root) candidate(a, bad, path.root);
            } else {
                mutated(a, writes, path.root);
                bool grows = path.root && (row || (n->kind == ND_APPEND && (!path.depth
                    || (path.depth == 1 && sized_elements(path.root->type)
                        && path.root->type->elem->kind == TY_ARRAY))));
                if (path.root) candidate(a, grows ? found : bad, canonical(a, path.root));
            }
        }
        const Node* children[] = {n->left_child, n->right_child, n->cond, n->then, n->els,
            n->init, n->inc, n->body, n->args == n->right_child ? NULL : n->args, n->named_args};
        for (size_t i = 0; i < sizeof(children) / sizeof(*children); i++) {
            find_accumulators(a, children[i], found, bad, writes);
        }
    }
}

// 候補のうち、ほかの書き込みや別名を通した書き込みがあるものを除く
static Growth* accumulators(Analysis* a, Growth* found, Growth* bad, const Mutated* writes,
        unsigned effects) {
    // An unmodeled call may also write a global or a captured variable.
    if (effects == AGGREGATES) return NULL;
    Growth** link = &found;
    while (*link) {
        const Node* key = &(*link)->key;
        bool drop = growth_of(bad, key) != NULL;
        for (const Mutated* m = writes; m && !drop; m = m->next) {
            drop = !m->root || (same_group(a, key, m->root) && !same_slot(canonical(a, m->root), key));
        }
        if (drop) *link = (*link)->next;
        else link = &(*link)->next;
    }
    return found;
}

/* Run the body once with the accumulators unknown, so that an added size that
 * depends on any of them stays unknown, and bound each one by
 * entry + trips * growth for every iteration. */
static Growth* probe_growth(Analysis* a, const Node* n, Growth* found) {
    unsigned fuel = *a->fuel;
    Analysis probe = *a;
    probe.fuel = &fuel;
    probe.notes = NULL;
    probe.note_tail = &probe.notes;
    probe.growth = found;
    probe.aliases = NULL;
    Bound const* amortized = &zero;
    probe.amortized = amortized;
    for (Growth* g = found; g; g = g->next) {
        store(&probe, &g->key, (Size){.kind = size_kind(g->key.type),
            .pure_factory = lookup(a->state, &g->key).pure_factory});
    }
    estimate(&probe, n->cond);
    estimate_list(&probe, n->then);
    estimate_list(&probe, n->inc);
    a->allocations = probe.allocations;
    return found;
}

// 1 周の増分を trips 周して、全周回で一度の分を足す
static const Bound* grown_by(Analysis* a, const Bound* trips, const Bound* each, const Bound* once) {
    // 何も足さないループは、回数が分からなくても結果を変えない
    if (each == &zero) return once;
    return combine(a, SUM, combine(a, PRODUCT, trips, each), once);
}

// ループの入口の大きさと 1 周の増分から、ループ全体での大きさを決める
static void store_growth(Analysis* a, const Node* n, const Binding* entry, const Bound* trips,
        Growth* found) {
    for (Growth* g = found; g; g = g->next) {
        Size start = lookup(entry, &g->key);
        const Bound* length = combine(a, SUM, start.bound,
            grown_by(a, trips, g->count, g->count_once));
        if (!length) continue;
        Size grown = {.kind = size_kind(g->key.type), .bound = length,
            .pure_factory = start.pure_factory};
        if (grown.kind == HEAP || grown.kind == DICT) grown.growing = true;
        if (grown.kind == ARRAY) {
            if (sized_elements(g->key.type)) {
                const Bound* inner = grown_by(a, trips, g->inner, g->inner_once);
                const Bound* longest = combine(a, SUM, combine(a, MAXIMUM,
                    start.bound == &zero ? &zero : element_bound(start), g->element), inner);
                const Bound* total = combine(a, SUM, total_bytes(a, start),
                    grown_by(a, trips, g->total, g->total_once));
                if (str_type(g->key.type->elem)) {
                    grown = string_array(a, length, longest, total);
                } else {
                    grown.element = save_size(a, (Size){.kind = ARRAY, .bound = longest, .growing = true});
                    grown.total = total;
                }
            }
            grown.growing = true;
        } else if (grown.kind == STRING && g->count != &zero) {
            note(a, n, format(a, "蓄積: %.*s の長さ O(%s)、ループ内の連結は毎回全体をコピーする上界で数える",
                    g->key.len, g->key.name, length->text));
        }
        store(a, &g->key, grown);
    }
}

/* ---- 直下の内側ループを行の合計長で数える ---- */

// var への代入が本体の中でちょうど once の 1 回だけか
static bool only_written_by(const Node* list, const Node* var, const Node* once) {
    for (const Node* n = list; n; n = n->next) {
        if (n->kind == ND_EXCHANGE_SLOTS && (same_slot(n->left_child, var)
                || same_slot(n->right_child, var))) return false;
        if (n != once && (n->kind == ND_ASSIGN || n->kind == ND_APPEND
                || (n->kind == ND_UNARY && n->op.unop == OP_ADDR))) {
            for (const Node* t = n->left_child; t; t = variable(t) ? t->next : NULL) {
                Path path = place_path(t);
                if (path.root && same_slot(path.root, var)) return false;
            }
        }
        const Node* children[] = {n->left_child, n->right_child, n->cond, n->then, n->els,
            n->init, n->inc, n->body, n->args == n->right_child ? NULL : n->args, n->named_args};
        for (size_t i = 0; i < sizeof(children) / sizeof(*children); i++) {
            if (!only_written_by(children[i], var, once)) return false;
        }
    }
    return true;
}

// 配列ループの本体の先頭にある、要素の束縛 `v = 反復対象[i]`
static const Node* element_binding(const Node* list, int source) {
    for (const Node* n = list; n; n = n->next) {
        if (n->kind == ND_BLOCK) {
            const Node* found = element_binding(n->body, source);
            if (found) return found;
        }
        if (n->kind == ND_ASSIGN && variable(n->left_child) && n->right_child
                && n->right_child->kind == ND_INDEX && variable(n->right_child->left_child)
                && n->right_child->left_child->kind == ND_LVAR
                && n->right_child->left_child->offset == source) return n;
    }
    return NULL;
}

// 本体の中の `v = w` で、w が element の値そのものなら v もそうなる
static const Node* follow_element(const Analysis* a, const Node* v, const Node* element,
        const Node* body) {
    for (int step = 0; step < 4; step++) {
        if (same_slot(v, element)) return element;
        View* view = find_view(a, v);
        const ViewEdge* only = NULL;
        int count = 0;
        for (const ViewEdge* e = a->view_edges; view && e; e = e->next) {
            if (e->view != view) continue;
            only = e;
            count++;
        }
        if (count != 1 || only->depth != 0) return NULL;
        const Node* write = NULL;
        for (const Node* n = body; n && !write; n = n->next) {
            if (n->kind == ND_BLOCK) n = n->body;
            if (!n) break;
            for (const Node* t = n->kind == ND_ASSIGN ? n->left_child : NULL; t && variable(t); t = t->next) {
                if (same_slot(t, v)) write = n;
            }
        }
        if (!only_written_by(body, v, write)) return NULL;
        v = &only->source->key;
    }
    return NULL;
}

/* 本体を回る間、source の行が入れ替わったり伸びたりしないか。合計長が全周回で
 * 同じ行の集まりを表すときだけ、行を一度ずつたどる費用に使える。 */
static bool stable_rows(Analysis* a, const Node* list, const Node* source) {
    for (const Node* n = list; n; n = n->next) {
        if (ignored_debug(n) || n->constraint_debug) continue;
        const Node* target = n->left_child;
        if (n->kind == ND_ASSIGN && target && variable(target)) {
            for (const Node* t = target; t && variable(t); t = t->next) {
                if (same_slot(t, source) || same_slot(t, canonical(a, source))) return false;
            }
        } else if (n->kind == ND_APPEND || (target && (n->kind == ND_ASSIGN
                || (n->kind == ND_UNARY && n->op.unop == OP_ADDR))
                && aggregate_type(target->type))) {
            Path path = place_path(target);
            if (!path.root || wild_root(a, path.root) || same_group(a, path.root, source)) return false;
        } else if (n->kind == ND_EXCHANGE_SLOTS
                || (is_call(n) && (node_effects(a, n) & (1u << ARRAY)))) {
            return false;
        }
        const Node* children[] = {n->left_child, n->right_child, n->cond, n->then, n->els,
            n->init, n->inc, n->body, n->args == n->right_child ? NULL : n->args, n->named_args};
        for (size_t i = 0; i < sizeof(children) / sizeof(*children); i++) {
            if (!stable_rows(a, children[i], source)) return false;
        }
    }
    return true;
}

static const Bound* rows_total(Analysis* a, const Node* source) {
    const LoopContext* loop = a->loop_context;
    Size rows = lookup(a->state, source);
    if (!rows.element || rows.element->kind != ARRAY || !rows.total) return NULL;
    if (!stable_rows(a, loop->body, source) || !stable_rows(a, loop->inc, source)) return NULL;
    return rows.total;
}

/* ループを回る間、配列 source の中身が変わらないか。区間和のキャッシュは
 * 書き換えた後の最初の問い合わせで作り直す。利用者の関数は何を書くか追わない。 */
static bool unwritten(Analysis* a, const Node* list, const Node* source) {
    for (const Node* n = list; n; n = n->next) {
        if (ignored_debug(n) || n->constraint_debug) continue;
        const Node* target = n->left_child;
        if (n->kind == ND_ASSIGN && target && variable(target)) {
            for (const Node* t = target; t && variable(t); t = t->next) {
                if (same_slot(t, source) || same_slot(t, canonical(a, source))) return false;
            }
        } else if (n->kind == ND_ASSIGN || n->kind == ND_APPEND
                || (n->kind == ND_UNARY && n->op.unop == OP_ADDR)) {
            Path path = place_path(target);
            if (!path.root || wild_root(a, path.root) || same_group(a, path.root, source)) return false;
        } else if (is_call(n)) {
            Operation op = operation(a, n);
            if (op == UNMODELED || takes_functions(op)) return false;
            Path receiver = place_path(n->kind == ND_MCALL ? target : NULL);
            bool reads = op == LENGTH || op == LINEAR || op == ARRAY_RESULT || op == SLICE
                || op == SORT_COPY || op == UNIQUE || op == CONCAT || op == REPEAT || op == UNIT;
            if (!reads && receiver.root && same_group(a, receiver.root, source)) return false;
        } else if (n->kind == ND_EXCHANGE_SLOTS) {
            return false;
        }
        const Node* children[] = {n->left_child, n->right_child, n->cond, n->then, n->els,
            n->init, n->inc, n->body, n->args == n->right_child ? NULL : n->args, n->named_args};
        for (size_t i = 0; i < sizeof(children) / sizeof(*children); i++) {
            if (!unwritten(a, children[i], source)) return false;
        }
    }
    return true;
}

static bool escapes_ranges(const Node* list) {
    for (const Node* n = list; n; n = n->next) {
        if (n->kind == ND_RANGESUM && n->val >= 3) return true;
        const Node* children[] = {n->left_child, n->right_child, n->cond, n->then, n->els,
            n->init, n->inc, n->body, n->args == n->right_child ? NULL : n->args, n->named_args};
        for (size_t i = 0; i < sizeof(children) / sizeof(*children); i++) {
            if (escapes_ranges(children[i])) return true;
        }
    }
    return false;
}

/* 内側の反復対象が「外側の各周回で一度ずつ現れる行」なら、全周回の合計長を返す。
 * 形は、範囲の変数 v の `g[v]` か、配列ループの要素そのもの。 */
static const Bound* row_total(Analysis* a, const Node* origin) {
    const LoopContext* loop = a->loop_context;
    if (!loop || !origin) return NULL;
    if (loop->index && origin->kind == ND_INDEX && variable(origin->left_child)
            && variable(origin->right_child) && same_slot(origin->right_child, loop->index)) {
        return rows_total(a, origin->left_child);
    }
    if (loop->element && variable(origin)
            && follow_element(a, origin, loop->element, loop->body)) {
        return rows_total(a, loop->source);
    }
    return NULL;
}

// このループの直下の内側ループが行の合計長を使えるかを調べる
static void enter_loop(Analysis* a, const Node* n, const Node* counter, bool range_nonneg,
        LoopContext* context) {
    *context = (LoopContext){.body = n->then, .inc = n->inc, .cond = n->cond};
    const Node* bind = n->range_bind;
    if (bind && range_nonneg && variable(bind->left_child)
            && only_written_by(n->then, bind->left_child, bind)) {
        context->index = bind->left_child;
    } else if (!bind && counter && n->inc && only_written_by(n->then, counter, NULL)) {
        context->index = counter;
    }
    if (n->complexity_array_loop) {
        const Node* element = element_binding(n->then, n->complexity_iter_off);
        if (element && only_written_by(n->then, element->left_child, element)) {
            context->element = element->left_child;
            context->source = element->right_child->left_child;
        }
    }
}

// zip の回数は、本体で伸びない反復対象のうち短いものの長さ以下
static const Bound* zip_count(Analysis* a, const Node* cond) {
    if (!cond || cond->kind != ND_BINOP) return NULL;
    if (cond->op.binop == OP_AND) {
        return shorter(zip_count(a, cond->left_child), zip_count(a, cond->right_child));
    }
    const Node* limit = cond->right_child;
    if (cond->op.binop != OP_LT || !limit) return NULL;
    if (limit->kind == ND_LEN && variable(limit->left_child)) {
        if (may_resize(a, limit->left_child)) return NULL;
        return lookup(a->state, limit->left_child).bound;
    }
    return variable(limit) ? lookup(a->state, limit).bound : NULL;
}

// 内包表記などの `while it.__has_next__()`。反復子は一時変数だけ
static const Node* iterator_condition(const Analysis* a, const Node* cond) {
    if (!cond || cond->kind != ND_MCALL || !cond->func || !cond->func->from_prelude
            || !named(cond->func->name, cond->func->len, "__has_next__")
            || !temporary(cond->left_child)
            || operation(a, cond) != UNIT) return NULL;
    return cond->left_child;
}

/* 範囲ループの回数の上界。下端が 0 以上と分かれば上端、0 以下と分かれば両端の
 * 絶対値の和。下端の符号が分からないか、必要な端の大きさが分からなければ NULL。 */
static const Bound* range_trips(Analysis* a, Size lo, Size hi, bool inclusive) {
    if (lo.exact && hi.exact) {
        if (hi.number < lo.number || (!inclusive && hi.number == lo.number)) return &zero;
        uint64_t distance = (uint64_t)hi.number - (uint64_t)lo.number;
        if (inclusive && distance != UINT64_MAX) distance++;
        return same_as_constant(a, distance);
    }
    const Bound* trips = nonnegative(lo) ? extent(a, hi)
        : nonpositive(lo) ? combine(a, SUM, lo.bound, hi.bound) : NULL;
    if (trips && inclusive) {
        trips = with_numeric(a, trips == &zero ? &one : trips,
            quantity(SUM, trips->numeric, (Quantity){1}));
    }
    return trips;
}

// ループを飛ばさず通る `for s in mask.submasks` の回数。mask は 0 以上
static const Bound* submask_count(Analysis* a, Size mask) {
    if (!nonnegative(mask)) return NULL;
    const Bound* top = extent(a, mask);
    if (!top) return NULL;
    if (same(top, &zero)) top = &one;
    return with_numeric(a, top, quantity(SUM, top->numeric, (Quantity){1}));
}

/* ---- 長さが変わらない代入 ---- */

// ループを途中で抜ける・次の周回へ飛ぶ経路は、本体の末尾の状態に現れない
static bool leaves_early(const Node* list, bool nested) {
    for (const Node* n = list; n; n = n->next) {
        if (n->kind == ND_RETURN || (!nested && (n->kind == ND_BREAK || n->kind == ND_CONTINUE))) {
            return true;
        }
        const Node* children[] = {n->left_child, n->right_child, n->cond, n->then, n->els,
            n->init, n->inc, n->body, n->args == n->right_child ? NULL : n->args, n->named_args};
        for (size_t i = 0; i < sizeof(children) / sizeof(*children); i++) {
            if (leaves_early(children[i], nested || n->kind == ND_WHILE)) return true;
        }
    }
    return false;
}

typedef struct Kept Kept;
struct Kept {
    Kept* next;
    Node key;
    Size entry;
};

// 長さだけを残した形。行の長さも追えていれば残し、要素の値の上限は捨てる
static Size length_shape(Analysis* a, Size s) {
    Size shape = {.kind = ARRAY, .bound = s.bound, .unit = s.unit, .tag = s.tag, .off = s.off};
    if (s.element && s.element->kind == ARRAY && s.element->bound && s.element->tag) {
        shape.element = save_size(a, length_shape(a, *s.element));
    }
    return shape;
}

static bool same_length(Size entry, Size end) {
    if (end.kind != ARRAY || !end.bound || !end.tag || end.tag != entry.tag || end.off > entry.off
            || end.growing) return false;
    return !entry.element || (end.element && same_length(*entry.element, *end.element));
}

// ループ内で配列を丸ごと代入・入れ替えする変数のうち、入口の長さが分かるもの
static void assigned_arrays(Analysis* a, const Node* list, const Binding* entry, Kept** kept) {
    for (const Node* n = list; n; n = n->next) {
        const Node* targets[2] = {NULL, NULL};
        if (n->kind == ND_ASSIGN) targets[0] = n->left_child;
        if (n->kind == ND_EXCHANGE_SLOTS) {
            targets[0] = n->left_child;
            targets[1] = n->right_child;
        }
        for (int i = 0; i < 2; i++) {
            const Node* t = targets[i];
            if (!t || !variable(t) || !t->name || !t->len || !t->type || t->type->kind != TY_ARRAY
                    || wild_root(a, t)) continue;
            Size before = lookup(entry, t);
            if (!before.bound || !before.tag) continue;
            bool listed = false;
            for (const Kept* k = *kept; k && !listed; k = k->next) listed = same_slot(&k->key, t);
            if (listed) continue;
            Kept* k = allocate(a, sizeof(*k));
            *k = (Kept){*kept, {.kind = t->kind, .offset = t->offset, .name = t->name,
                .len = t->len, .type = t->type}, length_shape(a, before)};
            *kept = k;
        }
        const Node* children[] = {n->left_child, n->right_child, n->cond, n->then, n->els,
            n->init, n->inc, n->body, n->args == n->right_child ? NULL : n->args, n->named_args};
        for (size_t i = 0; i < sizeof(children) / sizeof(*children); i++) {
            assigned_arrays(a, children[i], entry, kept);
        }
    }
}

/* 長さが入口以下だと仮定して本体を 1 周解析し、終わりでも同じなら帰納的に
 * 全周回で成り立つ。成り立たない変数を除いてやり直し、残りの長さを保つ。 */
static void keep_lengths(Analysis* a, const Node* n, const Binding* entry) {
    Kept* kept = NULL;
    assigned_arrays(a, n->then, entry, &kept);
    assigned_arrays(a, n->inc, entry, &kept);
    if (!kept || leaves_early(n->then, false)) return;
    for (bool changed = true; changed && kept;) {
        changed = false;
        unsigned fuel = *a->fuel;
        Analysis probe = *a;
        probe.fuel = &fuel;
        probe.notes = NULL;
        probe.note_tail = &probe.notes;
        probe.growth = NULL;
        probe.aliases = NULL;
        probe.current_loop = n;
        probe.loop_context = NULL;
        probe.amortized = &zero;
        for (const Kept* k = kept; k; k = k->next) store(&probe, &k->key, k->entry);
        estimate(&probe, n->cond);
        estimate_list(&probe, n->then);
        estimate_list(&probe, n->inc);
        a->allocations = probe.allocations;
        Kept** link = &kept;
        while (*link) {
            if (same_length((*link)->entry, lookup(probe.state, &(*link)->key))) {
                link = &(*link)->next;
            } else {
                *link = (*link)->next;
                changed = true;
            }
        }
    }
    for (const Kept* k = kept; k; k = k->next) store(a, &k->key, k->entry);
}

/* 型検査後の配列 for から、借用した g[v] と要素の束縛を取り出す。 */
typedef struct {
    const Node* loop;
    const Node* graph;
    const Node* element;
    const Node* body;
} RowScan;

static const Node* single_statement(const Node* n) {
    while (n && n->kind == ND_BLOCK && !n->next) n = n->body;
    return n && !n->next ? n : NULL;
}

static bool integer(const Node* n) {
    return n && n->type && n->type->kind == TY_INT;
}

static bool number_is(const Node* n, long value) {
    return n && n->kind == ND_NUM && n->val == value;
}

static bool minus_one(const Node* n) {
    return number_is(n, -1) || (is_binop(n, OP_SUB)
        && number_is(n->left_child, 0) && number_is(n->right_child, 1));
}

static bool bool_is(const Node* n, bool value) {
    return n && n->kind == ND_BOOL && n->val == value;
}

static const Node* indexed_by(const Node* n, const Node* index) {
    return n && n->kind == ND_INDEX && variable(n->left_child) && is_slot(n->right_child, index)
        ? n->left_child : NULL;
}

static RowScan adjacency_scan(const Node* block, const Node* vertex) {
    if (!block || block->kind != ND_BLOCK) return (RowScan){0};
    const Node* bind = block->body;
    const Node* init = bind ? bind->next : NULL;
    const Node* loop = init ? init->next : NULL;
    if (!loop || loop->kind != ND_WHILE || loop->next || !loop->complexity_array_loop
            || loop->inc || bind->kind != ND_ASSIGN || !variable(bind->left_child)
            || bind->left_child->kind != ND_LVAR
            || bind->left_child->offset != loop->complexity_iter_off) return (RowScan){0};
    const Node* graph = indexed_by(bind->right_child, vertex);
    const Node* item = element_binding(loop->then, loop->complexity_iter_off);
    if (!graph || !item || item != statements(loop->then) || !item->next) return (RowScan){0};
    const Node* body = item->next->next;
    if (body && body->kind == ND_BLOCK && !body->next) body = body->body;
    return (RowScan){loop, graph, item->left_child, body};
}

static const Node* unvisited(const Node* cond, const Node* vertex, bool marked) {
    if (cond && cond->kind == ND_UNARY && cond->op.unop == OP_NOT && !marked) {
        return indexed_by(cond->left_child, vertex);
    }
    if (is_binop(cond, OP_EQ)) {
        if (bool_is(cond->right_child, marked) || (!marked && minus_one(cond->right_child))) {
            return indexed_by(cond->left_child, vertex);
        }
        if (bool_is(cond->left_child, marked) || (!marked && minus_one(cond->left_child))) {
            return indexed_by(cond->right_child, vertex);
        }
    }
    return marked ? indexed_by(cond, vertex) : NULL;
}

static const Node* push_value(Analysis* a, const Node* push, const Node* queue) {
    if (!push || !is_slot(push->left_child, queue) || !push->args || push->args->next) return NULL;
    Operation op = operation(a, push);
    return push->kind == ND_APPEND || (push->kind == ND_MCALL && (op == C_INSERT || op == HEAP_PUSH))
        ? push->args : NULL;
}

static const Node* initialization(const Node* from, const Node* before, const Node* key) {
    const Node* init = NULL;
    for (const Node* p = from; p && p != before; p = p->next) {
        if (assigns(p, key)) init = p;
    }
    return init;
}

static bool unwritten_in_statement(Analysis* a, const Node* n, const Node* key) {
    Node stmt = *n;
    stmt.next = NULL;
    return unwritten(a, &stmt, key);
}

static bool distance_floor(Analysis* a, const Node* loop, const Node* dist) {
    const Node* init = initialization(a->statement_list, loop, dist);
    if (!init || init->right_child->kind != ND_NEWARRAY
            || !minus_one(init->right_child->left_child)) return false;
    for (const Node* p = init->next; p && p != loop; p = p->next) {
        const Node* t = p->left_child;
        const Node* val = p->right_child;
        if (p->kind == ND_ASSIGN && t && t->kind == ND_INDEX && is_slot(t->left_child, dist)
                && t->right_child->kind == ND_NUM && val && val->kind == ND_NUM && val->val >= 0) {
            continue;
        }
        if (!unwritten_in_statement(a, p, dist)) return false;
    }
    return true;
}

static const Node* zero_test(const Node* cond, const Node* vertex) {
    if (!is_binop(cond, OP_EQ)) return NULL;
    if (number_is(cond->right_child, 0)) return indexed_by(cond->left_child, vertex);
    if (number_is(cond->left_child, 0)) return indexed_by(cond->right_child, vertex);
    return NULL;
}

static bool decrement_degree(const Node* n, const Node* deg, const Node* vertex) {
    if (!n || n->kind != ND_ASSIGN || !is_binop(n->right_child, OP_SUB)
            || !number_is(n->right_child->right_child, 1)) return false;
    const Node* lhs = n->left_child;
    const Node* rhs = n->right_child->left_child;
    if (is_slot(indexed_by(lhs, vertex), deg)) return is_slot(indexed_by(rhs, vertex), deg);
    // 複合代入では配列と添字を一度だけ評価する。
    return lhs && lhs->kind == ND_INDEX && rhs && rhs->kind == ND_INDEX
        && assigns(lhs->left_child, rhs->left_child) && is_slot(lhs->left_child->right_child, deg)
        && assigns(lhs->right_child, rhs->right_child) && is_slot(lhs->right_child->right_child, vertex);
}

static bool empty_queue(Analysis* a, const Node* init, bool heap) {
    if (!init) return false;
    const Node* expr = init->right_child;
    if (expr->kind == ND_ARRAY) return !heap && expr->array_len == 0;
    return expr->kind == ND_FUNCALL && operation(a, expr) == EMPTY && (!heap || !expr->args);
}

static bool distinct_seeds(Analysis* a, const Node* loop, const Node* queue) {
    const Node* init = initialization(a->statement_list, loop, queue);
    if (!empty_queue(a, init, false)) return false;
    bool found = false;
    for (const Node* p = init->next; p && p != loop; p = p->next) {
        if (unwritten_in_statement(a, p, queue)) continue;
        // 0 始まりの範囲ループで、範囲変数そのものを高々 1 度ずつ追加する。
        const Node* b = statements(p);
        const Node* lower = b ? b->next : NULL;
        const Node* range = lower ? lower->next : NULL;
        if (found || !range || range->next || !range->range_bind || range->inc
                || !lower->left_child || lower->left_child->offset != range->range_lo_off
                || !number_is(lower->right_child, 0)) return false;
        const Node* prefix = statements(range->then);
        const Node* test = prefix ? single_statement(prefix->next) : NULL;
        const Node* vertex = range->range_bind->left_child;
        if (!prefix || prefix->kind != ND_BLOCK || prefix->body != range->range_bind
                || !test || test->kind != ND_IF || test->els
                || !is_slot(push_value(a, single_statement(test->then), queue), vertex)
                || !stable_progress(a, test->cond, queue, NULL, NULL, 0)
                || !stable_progress(a, test->cond, vertex, NULL, NULL, 0)
                || !unwritten_in_statement(a, b, queue)) return false;
        found = true;
    }
    return found;
}

static const Node* widen_source(const Node* n) {
    return n && n->kind == ND_WIDEN ? n->left_child : n;
}

static bool pair_type(const Type* t) {
    return t && t->kind == TY_TUPLE && t->count == 2 && t->elems[1]->kind == TY_INT
        && (t->elems[0]->kind == TY_INT || t->elems[0]->kind == TY_INF);
}

static bool tuple_slot(const Node* n, const Node* base, long field) {
    return n && n->kind == ND_TINDEX && n->val == field && is_slot(n->left_child, base);
}

static const Node* unpack_pair(const Node* block, const Node** first, const Node** second) {
    const Node* save = block && block->kind == ND_BLOCK ? block->body : NULL;
    const Node* x = save ? save->next : NULL;
    const Node* y = x ? x->next : NULL;
    if (!y || y->next || save->kind != ND_ASSIGN || !variable(save->left_child)
            || !save->right_child || !pair_type(save->right_child->type) || x->kind != ND_ASSIGN || y->kind != ND_ASSIGN
            || !variable(x->left_child) || !variable(y->left_child)
            || !tuple_slot(x->right_child, save->left_child, 0)
            || !tuple_slot(y->right_child, save->left_child, 1)
            || same_slot(x->left_child, y->left_child)) return NULL;
    *first = x->left_child;
    *second = y->left_child;
    return save->right_child;
}

static bool distance_sum(const Node* n, const Node* distance, const Node* weight) {
    n = widen_source(n);
    return n && (is_binop(n, OP_ADD) || (n->kind == ND_SATOP && n->op.binop == OP_ADD))
        && is_slot(widen_source(n->left_child), distance) && is_slot(widen_source(n->right_child), weight);
}

static bool relax_chmin(const Node* n, const Node* dist, const Node* to,
        const Node* distance, const Node* weight) {
    if (!n || n->kind != ND_BLOCK || !named(n->name, n->len, "chmin")) return false;
    const Node* old = n->body;
    const Node* cand = old ? old->next : NULL;
    const Node* test = cand ? cand->next : NULL;
    if (!test || test->next || test->kind != ND_IF || test->els || old->kind != ND_ASSIGN
            || cand->kind != ND_ASSIGN || !distance_sum(cand->right_child, distance, weight)
            || !is_binop(test->cond, OP_LT) || !is_slot(test->cond->left_child, cand->left_child)
            || !is_slot(test->cond->right_child, old->left_child)) return false;
    const Node* read = old->right_child;
    const Node* write = statements(test->then);
    return read && read->kind == ND_INDEX && is_slot(read->left_child, dist)
        && read->right_child && read->right_child->kind == ND_ASSIGN
        && is_slot(read->right_child->right_child, to)
        && write && write->kind == ND_ASSIGN && write->next && !write->next->next
        && bool_is(write->next, true)
        && is_slot(indexed_by(write->left_child, read->right_child->left_child), dist)
        && is_slot(write->right_child, cand->left_child);
}

static const Node* relaxed_push(Analysis* a, const Node* step, const Node* test,
        const Node* queue, const Node* dist, const Node* to, const Node* distance,
        const Node* weight) {
    const Node* then = statements(test->then);
    if (step == test && relax_chmin(test->cond, dist, to, distance, weight)) {
        const Node* pair = push_value(a, single_statement(test->then), queue);
        return pair && pair->kind == ND_TUPLE && distance_sum(pair->args, distance, weight)
            ? pair : NULL;
    }
    if (!then || then->kind != ND_ASSIGN || !then->next || then->next->next
            || !is_slot(indexed_by(then->left_child, to), dist) || !is_binop(test->cond, OP_LT)
            || !is_slot(indexed_by(widen_source(test->cond->right_child), to), dist)) return NULL;
    const Node* pair = push_value(a, then->next, queue);
    if (!pair || pair->kind != ND_TUPLE || !pair->args) return NULL;
    if (step == test) {
        if (distance_sum(test->cond->left_child, distance, weight)
                && distance_sum(then->right_child, distance, weight)
                && distance_sum(pair->args, distance, weight)) return pair;
    } else if (step->kind == ND_ASSIGN && variable(step->left_child) && !step->left_child->next
            && !same_slot(step->left_child, to) && !same_slot(step->left_child, weight)
            && !same_slot(step->left_child, distance)
            && distance_sum(step->right_child, distance, weight)
            && is_slot(widen_source(test->cond->left_child), step->left_child)
            && is_slot(widen_source(then->right_child), step->left_child)
            && is_slot(widen_source(pair->args), step->left_child)) {
        return pair;
    }
    return NULL;
}

static bool dijkstra_seed(Analysis* a, const Node* loop, const Node* queue, const Node* dist) {
    const Node* init = initialization(a->statement_list, loop, queue);
    const Node* push = init ? init->next : NULL;
    const Node* pair = push_value(a, push, queue);
    if (!empty_queue(a, init, true) || !pair || pair->kind != ND_TUPLE || !pair->args
            || !pair->args->next || pair->args->next->next
            || !number_is(widen_source(pair->args), 0) || pair->args->next->kind != ND_NUM) return false;
    bool seeded = false;
    bool queue_ready = false;
    for (const Node* p = a->statement_list; p && p != loop; p = p->next) {
        if (p == init) queue_ready = true;
        if (p == init || p == push) continue;
        if (queue_ready && !unwritten_in_statement(a, p, queue)) return false;
        if (p->kind == ND_ASSIGN && p->left_child && p->left_child->kind == ND_INDEX
                && is_slot(p->left_child->left_child, dist)
                && number_is(p->left_child->right_child, pair->args->next->val)
                && number_is(widen_source(p->right_child), 0)) {
            seeded = true;
        } else if (seeded && !unwritten_in_statement(a, p, dist)) {
            return false;
        }
    }
    return seeded;
}

typedef struct {
    const Node* scan;
    const Node* heap;
    const Bound* vertices;
    const Bound* edges;
} GraphLoop;

static bool distinct_places(Analysis* a, const Node* x, const Node* y) {
    return variable(x) && variable(y) && !wild_root(a, x) && !wild_root(a, y)
        && !same_group(a, x, y);
}

static GraphLoop graph_loop(Analysis* a, const Node* loop) {
    const Node* queue = drain_source(loop->cond);
    const Node* pop = statements(loop->then);
    if (loop->inc || !pop || !variable(queue) || wild_root(a, queue)) return (GraphLoop){0};
    const Node* vertex = NULL;
    const Node* distance = NULL;
    const Node* value = unpack_pair(pop, &distance, &vertex);
    bool heap = value != NULL;
    const Node* tail = pop->next;
    const Node* dist = NULL;
    const Node* output = NULL;
    if (heap) {
        const Node* skip = tail ? single_statement(tail->then) : NULL;
        if (!is_call(value) || operation(a, value) != HEAP_POP
                || !tail || tail->kind != ND_IF || tail->els
                || !(is_binop(tail->cond, OP_LT) || is_binop(tail->cond, OP_NE))
                || !skip || skip->kind != ND_CONTINUE) return (GraphLoop){0};
        if (is_slot(widen_source(tail->cond->right_child), distance)) {
            dist = indexed_by(widen_source(tail->cond->left_child), vertex);
        } else if (is_binop(tail->cond, OP_NE) && is_slot(widen_source(tail->cond->left_child), distance)) {
            dist = indexed_by(widen_source(tail->cond->right_child), vertex);
        }
        tail = tail->next;
    } else if (pop->kind == ND_ASSIGN && variable(pop->left_child) && !pop->left_child->next) {
        vertex = pop->left_child;
        value = pop->right_child;
        if (!is_call(value) || operation(a, value) == HEAP_POP) return (GraphLoop){0};
        if (tail && tail->kind == ND_APPEND && is_slot(tail->args, vertex) && !tail->args->next) {
            output = tail->left_child;
            tail = tail->next;
        }
    }
    RowScan row = adjacency_scan(tail, vertex);
    if (!integer(vertex) || !removal(a, value, queue) || !row.loop || tail->next
            || !distinct_places(a, queue, row.graph)) return (GraphLoop){0};
    const Bound* edges = lookup(a->state, row.graph).total;
    if (!edges) return (GraphLoop){0};
    const Node* step = row.body;
    const Node* to = row.element;
    const Node* weight = NULL;
    if (heap) {
        const Node* pair = unpack_pair(step, &to, &weight);
        if (!is_slot(pair, row.element) || !integer(to) || !integer(weight)
                || same_slot(distance, to) || same_slot(distance, weight)) return (GraphLoop){0};
        step = step->next;
        if (step && step->kind == ND_BLOCK && !step->next) step = step->body;
    }
    const Node* test = step && step->kind == ND_IF ? step : step ? step->next : NULL;
    if (!test || test->kind != ND_IF || test->next || test->els) return (GraphLoop){0};
    const Node* update = statements(test->then);
    const Node* mark;
    if (heap) {
        if (!dist) return (GraphLoop){0};
        const Node* pair = relaxed_push(a, step, test, queue, dist, to, distance, weight);
        if (!pair || pair->kind != ND_TUPLE || !pair->args || !is_slot(pair->args->next, to)
                || pair->args->next->next || !dijkstra_seed(a, loop, queue, dist)) {
            return (GraphLoop){0};
        }
        mark = dist;
    } else if (step == test) {
        mark = unvisited(test->cond, to, false);
        if (!mark || !update || update->kind != ND_ASSIGN || !update->next || update->next->next
                || !is_slot(indexed_by(update->left_child, to), mark)
                || !is_slot(push_value(a, update->next, queue), to)) return (GraphLoop){0};
        const Node* rhs = update->right_child;
        if (integer(update->left_child)) {
            bool constant_mark = rhs && rhs->kind == ND_NUM && rhs->val >= 0;
            if (!constant_mark && (!is_binop(rhs, OP_ADD) || !number_is(rhs->right_child, 1)
                    || !is_slot(indexed_by(rhs->left_child, vertex), mark)
                    || !distance_floor(a, loop, mark))) return (GraphLoop){0};
        } else if (!bool_is(rhs, true)) return (GraphLoop){0};
    } else {
        mark = zero_test(test->cond, to);
        if (!mark || !decrement_degree(step, mark, to)
                || !is_slot(push_value(a, single_statement(test->then), queue), to)) {
            return (GraphLoop){0};
        }
    }
    if (!distinct_places(a, mark, row.graph) || !distinct_places(a, mark, queue)
            || (output && (!distinct_places(a, output, queue) || !distinct_places(a, output, mark)
                            || !distinct_places(a, output, row.graph)))) return (GraphLoop){0};
    const Bound* start = lookup(a->state, queue).bound;
    const Bound* vertices = lookup(a->state, mark).bound;
    if ((!heap && !start) || !vertices) return (GraphLoop){0};
    if (heap) {
        // 非負辺なら、最小の古くないエントリを取り出した後にその距離は改善しない。
        a->assumptions |= NONNEGATIVE_EDGE_WEIGHTS;
        edges = scale_numeric(a, edges, 2);
        vertices = combine(a, SUM, combine(a, SUM, vertices, edges), &one);
    } else {
        // 一つの行を指す正負の添字があり得る。初期要素の訪問は別に加算する。
        uint64_t repeats = 2;
        if (same(start, &one) && !start->numeric.partial) {
            repeats = quantity(SUM, (Quantity){repeats}, start->numeric).value;
        } else if (start != &zero && !distinct_seeds(a, loop, queue)) {
            return (GraphLoop){0};
        } else {
            repeats++;
        }
        vertices = combine(a, SUM, vertices, start);
        edges = scale_numeric(a, edges, repeats);
    }
    note(a, loop, heap ? "最短路: 緩和と古い Heap 要素の読み飛ばしを確認"
                        : "グラフ探索: 追加回数と隣接行の走査の合計を確認");
    return (GraphLoop){row.loop, heap ? queue : NULL, vertices, edges};
}

typedef struct {
    const Node* seen;
    const Node* graph;
    bool entry_guard;
} Dfs;

static const Node* function_statements(const Function* fn) {
    const Node* n = fn->body;
    if (n && !n->next) n = statements(n);
    while (n && n->kind == ND_BLOCK && !n->body && !n->args) n = n->next;
    return n;
}

static Dfs dfs_function(Analysis* a, const Function* f) {
    if (!f || f->from_prelude || f->klass || f->is_lambda || !f->tc_done
            || f->nparams != 1 || f->param_borrow[0] || !f->return_type
            || f->return_type->kind != TY_VOID) return (Dfs){0};
    Node vertex = {.kind = ND_LVAR, .offset = layout_param_offset(0)};
    const Node* mark = function_statements(f);
    const Node* already_seen = NULL;
    if (mark && mark->kind == ND_IF && !mark->els) {
        const Node* ret = single_statement(mark->then);
        if (!ret || ret->kind != ND_RETURN || ret->left_child) return (Dfs){0};
        already_seen = unvisited(mark->cond, &vertex, true);
        if (!already_seen) return (Dfs){0};
        mark = mark->next;
    }
    if (!mark || mark->kind != ND_ASSIGN || !bool_is(mark->right_child, true)) return (Dfs){0};
    const Node* seen = indexed_by(mark->left_child, &vertex);
    RowScan row = adjacency_scan(mark->next, &vertex);
    if (!seen || seen->kind != ND_GVAR || !row.loop || mark->next->next
            || row.graph->kind != ND_GVAR || same_slot(seen, row.graph)
            || (already_seen && !same_slot(already_seen, seen))) return (Dfs){0};
    const Node* call = single_statement(row.body);
    if (call && call->kind == ND_IF && !call->els
            && is_slot(unvisited(call->cond, row.element, false), seen)) {
        call = single_statement(call->then);
    } else if (!already_seen) return (Dfs){0};
    if (!call || call->kind != ND_FUNCALL || call_target(a, call) != f
            || !is_slot(call->args, row.element) || call->args->next
            || !integer(row.element)) return (Dfs){0};
    return (Dfs){seen, row.graph, already_seen != NULL};
}

// 唯一の副作用は seen の bool 要素に true を書くこと。長さは保たれる。
static const Node* dfs_written(Analysis* a, const Node* n) {
    return n->kind == ND_FUNCALL ? dfs_function(a, call_target(a, n)).seen : NULL;
}

static const Bound* dfs_work(Analysis* a, const Node* call, Dfs dfs, bool entry) {
    const Bound* vertices = lookup(a->state, dfs.seen).bound;
    const Bound* edges = lookup(a->state, dfs.graph).total;
    if (entry && !vertices) {
        vertices = atom(a, format(a, "%.*s.len", dfs.seen->len, dfs.seen->name));
        note(a, call, format(a, "%s = 訪問済み配列の入口の長さ", vertices->text));
    }
    if (entry && !edges) {
        edges = atom(a, format(a, "sum_len(%.*s)", dfs.graph->len, dfs.graph->name));
        note(a, call, format(a, "%s = 隣接リストの入口の合計長", edges->text));
    }
    const Bound* count = combine(a, SUM, combine(a, SUM, vertices, edges), &one);
    if (!count) return NULL;
    // 初回の根と、正負のどちらでも同じ行を指せる添字、辺あたりの再帰呼び出しを含む。
    return scale_numeric(a, count, 32 * COST_ARRAY_RW);
}

static const Bound* dfs_call_work(Analysis* a, const Node* call, const Function* f) {
    if (call->kind != ND_FUNCALL) return NULL;
    Dfs dfs = dfs_function(a, f);
    if (!dfs.seen || !distinct_places(a, dfs.graph, dfs.seen)) return NULL;
    const Bound* work = dfs_work(a, call, dfs, false);
    if (!work) return NULL;
    note(a, call, "深さ優先探索: 訪問済み判定と隣接行の走査の合計を確認");
    if (a->loop_context && call == a->loop_context->dfs_call) {
        a->amortized = combine(a, SUM, a->amortized, work);
        return &one;
    }
    return work;
}

// 複数の根から呼ぶループでは、各呼出しが未訪問の根だけを展開し、
// 呼出し以外に訪問済み配列と隣接リストを書かないときに限り、合計で数える。
static bool dfs_loop_stable(Analysis* a, const Node* list, const Node* call, Dfs dfs) {
    for (const Node* n = list; n; n = n->next) {
        if (n == call) continue;
        if (n->kind == ND_BLOCK) {
            if (!dfs_loop_stable(a, n->body, call, dfs)) return false;
        } else if (n->kind == ND_IF) {
            if (!unwritten(a, n->cond, dfs.seen) || !unwritten(a, n->cond, dfs.graph)
                    || !dfs_loop_stable(a, n->then, call, dfs)
                    || !dfs_loop_stable(a, n->els, call, dfs)) return false;
        } else if (!unwritten_in_statement(a, n, dfs.seen)
                || !unwritten_in_statement(a, n, dfs.graph)) return false;
    }
    return true;
}

static const Node* forest_call(Analysis* a, const Node* loop) {
    const Node* head = statements(loop->then);
    if (loop->range_bind && head && head->kind == ND_BLOCK) head = head->next;
    if (!head) return NULL;
    const Node* stmt = single_statement(head);
    if (!stmt) return NULL;
    const Node* cond = stmt->kind == ND_IF ? stmt->cond : NULL;
    const Node* call = cond ? last_statement(stmt->then) : stmt;
    if (!call || call->kind != ND_FUNCALL || !variable(call->args) || call->args->next) return NULL;
    Dfs dfs = dfs_function(a, call_target(a, call));
    if (!dfs.seen || !distinct_places(a, dfs.seen, dfs.graph)) return NULL;
    if (!dfs.entry_guard && (!cond || !is_slot(unvisited(cond, call->args, false), dfs.seen)
                || !only_written_by(stmt->then, call->args, NULL))) return NULL;
    if (!dfs_loop_stable(a, loop->then, call, dfs)
            || !dfs_loop_stable(a, loop->inc, call, dfs)
            || !dfs_loop_stable(a, loop->cond, call, dfs)) return NULL;
    return call;
}

static Estimate estimate_loop(Analysis* a, const Node* n) {
    LoopProof proof = {0};
    GraphLoop graph = n->complexity_iter_off ? (GraphLoop){0} : graph_loop(a, n);
    const Bound* proven = graph.vertices;
    if (!proven && !n->complexity_iter_off) proven = while_count(a, n, &proof);
    Size iter = local(a->state, n->complexity_iter_off);
    const Bound* count = iter.kind == RANGE ? iter.iterations : extent(a, iter);
    if (!n->complexity_iter_off) count = proven;
    const Node* origin = n->complexity_array_loop ? iter.origin : NULL;
    const Node* iterator = n->complexity_iter_off ? NULL : iterator_condition(a, n->cond);
    const Bound* stepped_total = a->loop_context && a->loop_context->loop == iter.stepped_in
        ? iter.stepped_total : NULL;
    if (iterator) {
        Size source = lookup(a->state, iterator);
        count = source.iterations;
        origin = source.origin;
        if (a->loop_context && a->loop_context->loop == source.stepped_in) {
            stepped_total = source.stepped_total;
        }
    }
    // `for c in s` counts up to the string length saved before the loop.
    if (n->proof_string_scan_body) count = lookup(a->state, n->cond->right_child).bound;
    // int と直接の Range の for は、隠しスロットに両端がある
    Size range_lo = {0}, range_hi = {0};
    // 0..2^k の各マスクを 1 回ずつ渡すループの直下なら、全部で 3^k 回
    const Bound* submask_total = NULL;
    if (n->complexity_submask_off) {
        Size mask = local(a->state, n->complexity_submask_off);
        count = submask_count(a, mask);
        if (count && mask.mask_bits && mask.mask_loop == a->current_loop) {
            submask_total = exponential(a, 3, mask.mask_bits, mask.mask_bits->numeric);
        }
    }
    if (n->range_bind) {
        range_lo = local(a->state, n->range_lo_off);
        range_hi = local(a->state, n->range_hi_off);
        count = range_trips(a, range_lo, range_hi, !n->range_hi_open);
        if (!count && !nonnegative(range_lo) && !nonpositive(range_lo)) {
            count = range_trips(a, constant(a, 0), range_hi, !n->range_hi_open);
            if (count) a->assumptions |= NONNEGATIVE_RANGE_START;
        }
    } else if (!n->complexity_array_loop && iter.exact && iter.number <= 0) count = &zero;
    // 直下の内側ループは、外側の全周回で行の合計長ぶんだけ回る
    const Bound* shared_total = proof.shared ? proof.shared : stepped_total;
    if (a->loop_context && n == a->loop_context->graph_scan) {
        count = shared_total = a->loop_context->graph_edges;
    }
    if (!shared_total) shared_total = row_total(a, origin);
    if (count == &zero) {
        note(a, n, "反復上限 0 回");
        return (Estimate){estimate(a, n->cond).cost, {0}};
    }

    // Loop-carried assignments lose their entry bound. Preserve the
    // separately captured trip count and the magnitude of a range cursor.
    const Binding* entry = a->state;
    const Resized* outer_resized = a->resized;
    a->resized = NULL;
    unsigned effects = loop_effects(a, n->cond);
    effects |= loop_effects(a, n->then);
    effects |= loop_effects(a, n->inc);
    invalidate(a, effects, false, false);
    Growth* found = NULL;
    Growth* bad = NULL;
    const Mutated* writes = NULL;
    const Alias* aliases = a->aliases;
    find_accumulators(a, n->then, &found, &bad, &writes);
    find_accumulators(a, n->inc, &found, &bad, &writes);
    a->aliases = aliases;
    found = accumulators(a, found, bad, writes, effects);
    if (n->complexity_zip) count = zip_count(a, n->cond);
    bool resized = false;
    if (n->complexity_live_length) {
        Node source = {.kind = ND_LVAR, .offset = n->complexity_iter_off};
        resized = may_resize(a, &source);
        if (resized) count = NULL;
    }
    a->resized = outer_resized;
    keep_lengths(a, n, entry);
    const Binding* exit = a->state;
    if (n->complexity_cursor_off) {
        Node cursor = {.kind = ND_LVAR, .offset = n->complexity_cursor_off};
        // Even after the synthesized increment, |cursor| <= max(|ends|)+1.
        Size position = {.bound = iter.bound, .nonneg = n->complexity_array_loop || iter.nonneg};
        if (n->range_bind) {
            position.nonneg = nonnegative(range_lo);
            position.bound = position.nonneg ? extent(a, range_hi)
                : combine(a, MAXIMUM, range_lo.bound, range_hi.bound);
            if (position.nonneg) {
                // `for i in 1..n` の i - 1 も 0 以上と分かるように下端を持たせる
                long low = endpoint(range_lo, false);
                position.constrained = true;
                position.lower = low > 0 ? low : 0;
                position.upper = LONG_MAX;
            }
            position.unit = (range_hi.unit || range_hi.exact)
                && (position.nonneg || range_lo.exact);
            const Bound* exponent = range_hi.exponent;
            if (range_hi.exact && range_hi.number > 1 && !(range_hi.number & (range_hi.number - 1))) {
                exponent = with_numeric(a, &one,
                    (Quantity){(uint64_t)__builtin_ctzl((unsigned long)range_hi.number)});
            }
            if (position.nonneg && exponent && n->range_hi_open) {
                position.mask_bits = exponent;
                position.mask_loop = n;
            }
        }
        position.bound = combine(a, SUM, position.bound, &one);
        store(a, &cursor, position);
    }
    if (proof.counter) store(a, proof.counter, proof.inside);
    if (proof.limit) store(a, proof.limit, proof.limit_inside);
    if (n->proof_enum_counter && count) {
        Node index = {.kind = ND_LVAR, .offset = n->proof_enum_counter};
        store(a, &index, (Size){.bound = count, .nonneg = true});
    }
    const LoopContext* outer_context = a->loop_context;
    LoopContext context;
    enter_loop(a, n, proof.counter, n->range_bind && nonnegative(range_lo), &context);
    context.entry = entry;
    context.trips = count;
    context.loop = n;
    context.dfs_call = count ? forest_call(a, n) : NULL;
    context.graph_scan = graph.scan;
    context.graph_edges = graph.edges;
    if (context.index && count && n->range_bind
            && endpoint(range_lo, false) >= 1 && endpoint(range_hi, false) >= 1
            && !a->address_taken && !shared_slot(a, context.index)
            && stable_progress(a, n->then, context.index, n->range_bind, NULL, ALLOW_CONTINUE)) {
        context.positive_index = context.index;
    }
    a->loop_context = &context;
    if (found && count) store_growth(a, n, entry, count, probe_growth(a, n, found));
    if (graph.heap) {
        store(a, graph.heap, (Size){.kind = HEAP, .bound = graph.vertices, .growing = true});
    }
    const Binding* grown_state = a->state;
    // Growth inside this loop is collected apart, then multiplied by its trips.
    Growth* outer = a->growth;
    Growth* inner = NULL;
    for (Growth* g = outer; g; g = g->next) inner = new_growth(a, inner, &g->key);
    a->growth = inner;
    Quantity before = a->array_bytes;
    a->array_bytes = (Quantity){0};
    const Node* outer_loop = a->current_loop;
    const Bound* outer_amortized = a->amortized;
    a->current_loop = n;
    a->amortized = &zero;
    Estimate condition = estimate(a, n->cond);
    Quantity condition_memory = a->array_bytes;
    a->array_bytes = (Quantity){0};
    Estimate body = estimate_list(a, n->then);
    // C 形式 for の update も毎周回の費用に入れる
    Estimate update = estimate_list(a, n->inc);
    body.cost = combine(a, SUM, body.cost, update.cost);
    for (Growth* g = outer; g; g = g->next) {
        Growth* added = growth_of(a->growth, &g->key);
        if (shared_total) {
            // 合計長で数える分は外側ループの全周回で一度、残りは毎周回
            g->count_once = grown_by(a, shared_total, added->count, g->count_once);
            g->total_once = grown_by(a, shared_total, added->total, g->total_once);
            g->inner_once = grown_by(a, shared_total, added->inner, g->inner_once);
            g->count = combine(a, SUM, g->count, added->count_once);
            g->total = combine(a, SUM, g->total, added->total_once);
            g->inner = combine(a, SUM, g->inner, added->inner_once);
        } else {
            g->count = combine(a, SUM, g->count, grown_by(a, count, added->count, added->count_once));
            g->total = combine(a, SUM, g->total, grown_by(a, count, added->total, added->total_once));
            g->inner = combine(a, SUM, g->inner, grown_by(a, count, added->inner, added->inner_once));
        }
        g->element = combine(a, MAXIMUM, g->element, added->element);
    }
    a->growth = outer;
    Quantity trips = count ? count->numeric : (Quantity){0, true};
    Quantity per_iteration = quantity(SUM, condition_memory, a->array_bytes);
    a->array_bytes = quantity(SUM, quantity(SUM, before, condition_memory),
        quantity(PRODUCT, trips, per_iteration));
    a->state = exit;
    // Keep the accumulated bounds after the loop.
    for (const Binding* b = grown_state; b && b != exit; b = b->next) {
        for (Growth* g = found; g; g = g->next) {
            if (same_slot(&g->key, &b->key)) {
                store(a, &g->key, lookup(grown_state, &g->key));
                break;
            }
        }
    }
    const Bound* iteration = combine(a, SUM, condition.cost, body.cost);
    const Bound* amortized = a->amortized;
    a->current_loop = outer_loop;
    a->amortized = outer_amortized;
    a->loop_context = outer_context;
    if (!count) {
        if (n->range_bind && !nonnegative(range_lo) && !nonpositive(range_lo)) {
            unknown(a, n, "範囲の反復回数の上界が不明");
        }
        else if (resized) unknown(a, n, "配列の長さが反復中に変わり得る");
        else if (n->complexity_iter_off) unknown(a, n, "for の反復対象のサイズが不明");
        else {
            a->array_bytes.partial = true;
            note_unknown(a, n, "while の反復上限が不明", n->inc ? "C 形式 for の回数" : "while の回数");
        }
        note(a, n, format(a, "ループ1回の既知部分 O(%s)", iteration->text));
        return (Estimate){condition.cost, {0}};
    }
    const Bound* total = combine(a, SUM, combine(a, PRODUCT, count, iteration), amortized);
    if (!shared_total) shared_total = submask_total;
    if (shared_total) {
        // 親のループの 1 周分には数えず、親の全周回の合計として足す
        a->amortized = combine(a, SUM, a->amortized,
            combine(a, PRODUCT, shared_total, iteration));
        return (Estimate){combine(a, SUM, condition.cost, amortized), {0}};
    }
    return (Estimate){combine(a, SUM, condition.cost, total), {0}};
}

static Estimate estimate_branch(Analysis* a, const Node* n) {
    Estimate condition = estimate(a, n->cond);
    const Binding* before = a->state;
    Quantity before_memory = a->array_bytes;
    a->array_bytes = (Quantity){0};
    Estimate lhs = estimate_list(a, n->then);
    Quantity left_memory = a->array_bytes;
    a->array_bytes = (Quantity){0};
    const Binding* left = a->state;
    a->state = before;
    Estimate rhs = estimate_list(a, n->els);
    a->array_bytes = quantity(SUM, before_memory, quantity(MAXIMUM, left_memory, a->array_bytes));
    if (rhs.stops) a->state = left;
    else if (!lhs.stops) join_states(a, before, left, a->state);
    return (Estimate){combine(a, SUM, condition.cost, combine(a, MAXIMUM, lhs.cost, rhs.cost)),
        join_size(a, lhs.size, rhs.size), lhs.stops && rhs.stops};
}

// x << y と x ** y。指数の中身は記号 ± 定数の形だけを使う
static Size power_of(Analysis* a, Size base, Size exponent) {
    Size result = {0};
    if (exponent.exact) {
        if (exponent.number == 0) return constant(a, 1);
        if (exponent.number == 1) return base;
        if (exponent.number < 0 || exponent.number > (base.exact ? 62 : 8) || !base.bound) return result;
        if (base.exact) {
            long value = 1;
            for (long i = 0; i < exponent.number; i++) {
                if (__builtin_mul_overflow(value, base.number, &value)) return result;
            }
            return constant(a, value);
        }
        result.bound = base.bound;
        for (long i = 1; i < exponent.number; i++) {
            result.bound = combine(a, PRODUCT, result.bound, base.bound);
        }
        result.nonneg = nonnegative(base) || !(exponent.number & 1);
        return result;
    }
    if (!base.exact || base.number < 0) return result;
    if (base.number < 2) {
        result.bound = &one;
        result.nonneg = true;
        return result;
    }
    if (!exponent.unit || !exponent.bound) return result;
    const Bound* top = extent(a, exponent);
    result.bound = exponential(a, (uint64_t)base.number, exponent.bound, top->numeric);
    result.nonneg = true;
    result.unit = true;
    result.constrained = true;
    result.lower = 1;
    result.upper = !result.bound->numeric.partial && result.bound->numeric.value < LONG_MAX
        ? (long)result.bound->numeric.value : LONG_MAX;
    if (base.number == 2) result.exponent = with_numeric(a, exponent.bound, top->numeric);
    return result;
}

static Size shift_left(Analysis* a, Size x, Size y) {
    if (y.exact) {
        if (y.number == 0) return x;
        if (y.number < 0 || y.number > 62) return (Size){0};
        if (x.exact) {
            long value;
            return __builtin_mul_overflow(x.number, 1L << y.number, &value)
                ? (Size){0} : constant(a, value);
        }
        return (Size){.bound = scale_numeric(a, x.bound, 1ULL << y.number),
            .nonneg = nonnegative(x)};
    }
    Size power = power_of(a, constant(a, 2), y);
    if (!power.bound || (x.exact && x.number == 1)) return power;
    return (Size){.bound = combine(a, PRODUCT, x.bound, power.bound), .nonneg = nonnegative(x)};
}

// min / max の値の上限。絶対値の上限は両方の大きい方で抑える
static Size pick_size(Analysis* a, Size x, Size y, bool minimum) {
    if (x.exact && y.exact) {
        return constant(a, (x.number < y.number) == minimum ? x.number : y.number);
    }
    Size result = {.nonneg = minimum ? nonnegative(x) && nonnegative(y)
            : nonnegative(x) || nonnegative(y)};
    if (minimum && result.nonneg) {
        // 0 以上どうしの小さい方は、どちらの上限でも抑えられる
        result.bound = shorter(x.bound, y.bound);
        result.unit = result.bound == x.bound ? x.unit || x.exact : y.unit || y.exact;
    } else {
        result.bound = combine(a, MAXIMUM, x.bound, y.bound);
        result.unit = (x.exact || (x.unit && same(x.bound, result.bound)))
            && (y.exact || (y.unit && same(y.bound, result.bound)));
    }
    long xl = endpoint(x, false), xu = endpoint(x, true);
    long yl = endpoint(y, false), yu = endpoint(y, true);
    result.constrained = true;
    result.lower = (xl < yl) == minimum ? xl : yl;
    result.upper = (xu < yu) == minimum ? xu : yu;
    return result;
}

static Size binary_size(Analysis* a, BinOp op, Size x, Size y) {
    const Bound* b;
    switch (op) {
        case OP_EQ: case OP_NE: case OP_LT: case OP_LE: case OP_AND: case OP_OR:
            return (Size){.bound = &one, .nonneg = true};
        case OP_ADD: case OP_SUB:
            b = combine(a, SUM, x.bound, y.bound);
            break;
        case OP_MUL:
            b = combine(a, PRODUCT, x.bound, y.bound);
            break;
        case OP_DIV: case OP_SHR:
            b = x.bound;
            break;
        case OP_SHL:
            return shift_left(a, x, y);
        case OP_BITAND:
            // 0 以上の側を超えない
            b = nonnegative(x) && nonnegative(y) ? shorter(x.bound, y.bound)
                : nonnegative(x) ? x.bound : nonnegative(y) ? y.bound : NULL;
            break;
        case OP_MOD:
            // 床剰余は除数より小さい。除数が不明なら、両方 0 以上のときだけ被除数以下
            b = y.bound ? y.bound : nonnegative(x) && nonnegative(y) ? x.bound : NULL;
            break;
        default: b = NULL; break;
    }
    if (x.exact && y.exact) {
        long value;
        if ((op == OP_ADD && !__builtin_add_overflow(x.number, y.number, &value)) ||
                (op == OP_SUB && !__builtin_sub_overflow(x.number, y.number, &value)) ||
                (op == OP_MUL && !__builtin_mul_overflow(x.number, y.number, &value))) {
            return constant(a, value);
        }
    }
    Size result = {.bound = b};
    // 定数を足す・引く・割る形は、記号 ± 定数のまま
    result.unit = ((op == OP_ADD || op == OP_SUB || op == OP_DIV || op == OP_SHR)
            && x.unit && y.exact)
        || ((op == OP_ADD || op == OP_SUB) && y.unit && x.exact)
        || (op == OP_MOD && y.unit);
    result.nonneg = op == OP_MOD ? nonnegative(y)
        : op == OP_SHR ? nonnegative(x)
        : op == OP_BITAND ? nonnegative(x) || nonnegative(y)
        : (op == OP_MUL || op == OP_DIV) && nonnegative(x) && nonnegative(y);
    if (op == OP_ADD || op == OP_SUB) {
        long xl = endpoint(x, false), xu = endpoint(x, true);
        long yl = endpoint(y, op == OP_SUB), yu = endpoint(y, op == OP_ADD);
        result.constrained = true;
        result.lower = LONG_MIN;
        result.upper = LONG_MAX;
        long v;
        if (xl != LONG_MIN && yl != (op == OP_ADD ? LONG_MIN : LONG_MAX)
                && !(op == OP_ADD ? __builtin_add_overflow(xl, yl, &v) : __builtin_sub_overflow(xl, yl, &v))) {
            result.lower = v;
        }
        if (xu != LONG_MAX && yu != (op == OP_ADD ? LONG_MAX : LONG_MIN)
                && !(op == OP_ADD ? __builtin_add_overflow(xu, yu, &v) : __builtin_sub_overflow(xu, yu, &v))) {
            result.upper = v;
        }
    }
    return result;
}

/* 配列の `+=`。右辺の要素だけを末尾へ写す。容量は倍々に広げるので、再確保の
 * 費用はループ全体で最終の長さに比例する。 */
static Estimate estimate_extension(Analysis* a, const Node* n) {
    const Node* left = n->left_child;
    const Node* source = n->right_child->args;
    Estimate target = estimate(a, left);
    unsigned epoch = a->mutation_epoch;
    Estimate rhs = estimate(a, source);
    Path path = place_path(left);
    bool wild = wild_root(a, path.root);
    Size before = variable(left) ? lookup(a->state, left)
        : a->mutation_epoch == epoch ? target.size : (Size){0};
    bool growing = before.growing;
    if (!variable(left) && !wild && path.depth == 1) {
        Size root = lookup(a->state, path.root);
        growing = root.element && root.element->growing;
    }
    const Type* elem = left->type->elem;
    const Bound* size = before.bound;
    const Bound* added = rhs.size.bound;
    const Bound* work;
    // 所有物を持つ要素は、右辺を複製してから移す
    if (elem->kind == TY_ARRAY || type_is_owned_class((Type*)elem)
            || (elem->kind == TY_TUPLE && !type_inline_eligible((Type*)elem))) {
        work = copy_cost(a, n, left->type, rhs.size, "追記する要素の複製");
    } else {
        work = scale_numeric(a, require_size(a, n, added, "追記する配列の長さが不明"), COST_ARRAY_RW);
    }
    if (!growing && work) {
        work = combine(a, SUM, work, require_size(a, n, size, "追記先の配列の長さが不明"));
    }
    conditional_cost(a, n, "配列の +=", "償却", added, "右辺の要素数分、空からの追加列");
    Size appended = {.kind = ARRAY, .bound = combine(a, SUM, size, added),
        .unit = variable(left) && before.unit && rhs.size.unit, .growing = growing};
    if (appended.bound && str_type(elem)) {
        appended = string_array(a, appended.bound,
            combine(a, MAXIMUM, size == &zero ? &zero : element_bound(before), element_bound(rhs.size)),
            combine(a, SUM, total_bytes(a, before), total_bytes(a, rhs.size)));
        appended.growing = growing;
    } else if (appended.bound && elem->kind == TY_ARRAY) {
        Size row = argument_size(rhs.size.element, elem);
        if (size != &zero) {
            row = before.element ? join_size(a, *before.element, row) : (Size){.kind = ARRAY};
        }
        appended.element = save_size(a, row);
        appended.total = combine(a, SUM, total_bytes(a, before), total_bytes(a, rhs.size));
    }
    if (wild) invalidate(a, 1u << ARRAY, false, false);
    else mutate(a, path, true, NULL, added);
    store(a, left, appended);
    a->array_bytes.partial = true; // append capacity and reallocation
    Estimate result = {combine(a, SUM, &one,
        combine(a, SUM, work, combine(a, SUM, target.cost, rhs.cost))), appended};
    return result;
}

static Estimate estimate_node(Analysis* a, const Node* n) {
    Estimate unit = {&one, {0}};
    if (!n) return (Estimate){&zero, {0}};
    if (n->constraint_debug) return (Estimate){&zero, {0}};
    if (is_call(n)) return estimate_call(a, n);
    switch (n->kind) {
        case ND_INPUT_CONSTRAINT:
            apply_constraint(a, n, NULL);
            return (Estimate){&zero, {0}};
        case ND_CASE_RESET: {
            const Bound* cost = &zero;
            for (const CaseResetVar* v = case_reset_vars; v; v = v->next) {
                Node key = {.kind = ND_GVAR, .name = v->name, .len = v->len};
                Type* type = find_global_type(&key);
                store(a, &key, (Size){.kind = size_kind(type)});
                cost = combine(a, SUM, cost, &one);
                if (v->free_it && ((type->kind == TY_TUPLE && !scalar_value(type))
                        || vclass_has_dynamic_fields(type, 0)
                        || (type->kind == TY_ARRAY && (copy_depth(type) > 0
                            || type->elem->kind == TY_TUPLE || type_is_owned_class(type->elem))))) {
                    // The caller has no size bound for the case's final value.
                    // Releasing it does not contribute to cumulative allocation.
                    const char* reason = format(a, "ケース終了時の変数 `%.*s` の解放量が不明", v->len, v->name);
                    note_unknown(a, n, reason, reason);
                }
            }
            return (Estimate){cost, {0}};
        }
        case ND_NUM: case ND_BOOL: case ND_INFLIT:
            return (Estimate){&operand, constant(a, n->val)};
        case ND_LVAR: case ND_GVAR:
            return (Estimate){&operand, lookup(a->state, n)};
        case ND_FUNCREF:
            return unit;
        case ND_CAPVAR:
            return (Estimate){&operand, lookup(a->state, n)};
        case ND_EXCHANGE_SLOTS: {
            if (!variable(n->left_child) || !variable(n->right_child)) {
                unknown(a, n, "対象外の構文・型の費用");
                invalidate(a, AGGREGATES, true, true);
                return unit;
            }
            Size left = lookup(a->state, n->left_child);
            store(a, n->left_child, lookup(a->state, n->right_child));
            store(a, n->right_child, left);
            return unit;
        }
        case ND_LAMBDA:
            for (const Capture* c = n->captures; c; c = c->next) {
                if (!c->type || c->by_ref) continue;
                if (c->type->kind == TY_ARRAY) {
                    Node source = {.kind = c->src_is_env ? ND_CAPVAR : ND_LVAR,
                        .offset = c->src_offset, .type = c->type};
                    Size size = lookup(a->state, &source);
                    const Bound* copy = copy_cost(a, n, c->type, size, "捕捉の値コピー");
                    unit.cost = combine(a, SUM, unit.cost, copy);
                } else if (c->type->kind == TY_TUPLE && !scalar_value(c->type)) {
                    unknown(a, n, "タプルの捕捉コピー");
                }
            }
            return unit;
        case ND_BREAK: case ND_CONTINUE:
            unit.stops = true;
            return unit;
        case ND_BLOCK: {
            Estimate block = estimate_list(a, n->body);
            // 脱糖で式を包んだブロック（`[int].sum` など）は、末尾の変数が値
            const Node* last = n->body;
            while (last && last->next) last = last->next;
            bool value = n->type && n->type->kind != TY_VOID && last && last->kind == ND_LVAR;
            if (!n->comp_block && !value) block.size = (Size){0};
            return block;
        }
        case ND_IF: case ND_CONDITIONAL:
            return estimate_branch(a, n);
        case ND_WHILE:
            return estimate_loop(a, n);
        case ND_BINOP: {
            Estimate lhs = estimate(a, n->left_child);
            const Binding* before = a->state;
            Estimate rhs = estimate(a, n->right_child);
            if (n->op.binop == OP_AND || n->op.binop == OP_OR) {
                join_states(a, before, before, a->state);
            }
            const Bound* op_cost = (n->op.binop == OP_DIV || n->op.binop == OP_MOD)
                ? unit_cost(a, COST_DIV_MOD) : &one;
            Size value = binary_size(a, n->op.binop, lhs.size, rhs.size);
            if (n->type && n->type->kind == TY_INT) {
                value.tag = 0;
                if (n->op.binop == OP_ADD && rhs.size.exact) {
                    copy_tag(&value, lhs.size, rhs.size.number);
                } else if (n->op.binop == OP_ADD && lhs.size.exact) {
                    copy_tag(&value, rhs.size, lhs.size.number);
                } else if (n->op.binop == OP_SUB && rhs.size.exact
                        && rhs.size.number > LONG_MIN) {
                    copy_tag(&value, lhs.size, -rhs.size.number);
                }
            }
            return (Estimate){combine(a, SUM, op_cost, combine(a, SUM, lhs.cost, rhs.cost)), value};
        }
        case ND_POW: {
            Estimate base = estimate(a, n->left_child);
            Estimate exponent = estimate(a, n->right_child);
            return (Estimate){combine(a, SUM, &one, combine(a, SUM, base.cost, exponent.cost)),
                power_of(a, base.size, exponent.size)};
        }
        case ND_SATOP: case ND_INDEX: case ND_TINDEX: {
            Estimate lhs = estimate(a, n->left_child);
            unsigned epoch = a->mutation_epoch;
            Estimate rhs = estimate(a, n->right_child);
            const Bound* op_cost = n->kind == ND_INDEX ? unit_cost(a, COST_ARRAY_RW) : &one;
            Size element = n->kind == ND_INDEX && a->mutation_epoch == epoch && lhs.size.element
                ? *lhs.size.element : (Size){0};
            if (element.kind == ARRAY) element.aliased = true;
            // The shared one-character strings behind s[i] and `for c in s`.
            const Node* base = n->left_child;
            if (base && base->kind == ND_GVAR && named(base->name, base->len, "__char_strs")) {
                element = (Size){.kind = STRING, .bound = &one};
            }
            return (Estimate){combine(a, SUM, op_cost, combine(a, SUM, lhs.cost, rhs.cost)), element};
        }
        case ND_MINMAX: {
            Estimate result = {&zero, {0}};
            bool number = n->type && n->type->kind == TY_INT;
            Size picked = {0};
            for (const Node* p = n->args; p; p = p->next) {
                Estimate item = estimate(a, p);
                result.cost = combine(a, SUM, result.cost, item.cost);
                picked = p == n->args ? item.size : pick_size(a, picked, item.size, n->val == 1);
            }
            if (number) result.size = picked;
            return result;
        }
        case ND_LEN: {
            Estimate target = estimate(a, n->left_child);
            Size length = {.bound = target.size.bound, .nonneg = true, .unit = target.size.unit};
            if (target.size.kind == ARRAY) copy_tag(&length, target.size, 0);
            return (Estimate){combine(a, SUM, &one, target.cost), length};
        }
        case ND_RETURN: {
            Estimate value = estimate(a, n->left_child);
            a->returns = a->has_return ? join_size(a, a->returns, value.size) : value.size;
            a->has_return = true;
            value.stops = true;
            return value;
        }
        case ND_WIDEN: case ND_TOINT:
            return estimate(a, n->left_child);
        case ND_UNARY: {
            Estimate child = estimate(a, n->left_child);
            if (n->op.unop == OP_ADDR) {
                a->address_taken = true;
                if (!n->borrow_addr) forget_write(a, n->left_child);
                if (!n->borrow_addr) child.size = (Size){0};
            } else if (n->op.unop == OP_DEREF) {
                child.size = (Size){.kind = size_kind(n->type)};
            } else if (n->op.unop == OP_NOT) {
                child.size = (Size){.bound = &one, .nonneg = true};
            } else if (n->op.unop == OP_POPCOUNT || n->op.unop == OP_CTZ || n->op.unop == OP_CTZNZ) {
                child.size = (Size){.bound = same_as_constant(a, 64), .nonneg = true};
            } else {
                child.size = (Size){0};
            }
            return child;
        }
        case ND_FLOAT: case ND_FLOP: case ND_TOFLOAT: {
            // float の値は大きさを持たない
            Estimate lhs = estimate(a, n->left_child);
            Estimate rhs = estimate(a, n->right_child);
            return (Estimate){combine(a, SUM, &one, combine(a, SUM, lhs.cost, rhs.cost)), {0}};
        }
        case ND_TUPLE: {
            // 要素の複製は各要素の式が数える
            const Bound* cost = &one;
            for (const Node* p = n->args; p; p = p->next) {
                cost = combine(a, SUM, cost, estimate(a, p).cost);
            }
            return (Estimate){cost, {0}};
        }
        case ND_TCOPY: case ND_TBOX: {
            Estimate child = estimate(a, n->left_child);
            if (!scalar_value(n->type)) unknown(a, n, "タプルの複製・箱詰め");
            return (Estimate){combine(a, SUM, &one, child.cost), {0}};
        }
        case ND_MEMBER: {
            Estimate recv = estimate(a, n->left_child);
            Size field = {.kind = size_kind(n->type)};
            if (recv.size.kind == STRING && named(n->name, n->len, "_chars")) field.bound = recv.size.bound;
            return (Estimate){recv.cost, field};
        }
        case ND_ASSIGN: {
            if (n->iadd_inplace) return estimate_extension(a, n);
            const Node* target = n->left_child;
            if (variable(target) && target->name && target->len > 0
                    && !(target->len >= 2 && target->name[0] == '_' && target->name[1] == '_')
                    && n->right_child && is_call(n->right_child)
                    && (operation(a, n->right_child) == READ_INT
                        || operation(a, n->right_child) == READ_STR
                        || operation(a, n->right_child) == READ_STR_ARRAY)) {
                a->pending_input_name = target->name;
                a->pending_input_len = target->len;
            }
            Estimate value = estimate(a, n->right_child);
            a->pending_input_name = NULL;
            a->pending_input_len = 0;
            Estimate addr = estimate(a, target);
            if (n->drop_old && n->drop_depth > 1) {
                addr.cost = combine(a, SUM, addr.cost, release_cost(a, target->type, addr.size));
            }
            if (variable(target) && !n->multi_free) {
                if (rw_slot(a, target)) invalidate(a, 1u << ARRAY, false, false);
                if (target->name && target->len > 0 && value.size.bound && is_call(n->right_child)
                        && operation(a, n->right_child) == READ_ARRAY && target->type
                        && target->type->kind == TY_ARRAY && target->type->elem->kind == TY_INT) {
                    value.size.element = largest_element(a, n,
                        format(a, "%.*s", target->len, target->name));
                }
                value.size.borrowed = unnamed(target) && variable(n->right_child)
                    && !unnamed(n->right_child) ? n->right_child : NULL;
                const Node* source = n->right_child && n->right_child->kind == ND_COPY
                    ? n->right_child->left_child : n->right_child;
                if (unnamed(target) && source && (source->kind == ND_INDEX || variable(source))) {
                    value.size.origin = source;
                }
                if (n->input_fill && target->name && target->len > 0 && target->type
                        && target->type->kind == TY_ARRAY && target->type->elem->kind == TY_INT) {
                    value.size.element = largest_element(a, n,
                        format(a, "%.*s", target->len, target->name));
                }
                if (!value.size.tag && target->type
                        && (target->type->kind == TY_ARRAY || target->type->kind == TY_INT)) {
                    value.size.tag = ++*a->tags;
                    value.size.off = 0;
                }
                if (!unnamed(target)) {
                    value.size.stepped_total = NULL;
                    value.size.stepped_in = NULL;
                }
                store(a, target, value.size);
                if (target->name && value.size.bound && is_call(n->right_child)) {
                    Operation op = operation(a, n->right_child);
                    if (op == READ_INT) {
                        note(a, n, format(a, "|%.*s| の上限 = %s",
                                target->len, target->name, value.size.bound->text));
                    } else if (op == READ_ARRAY) {
                        note(a, n, format(a, "%.*s.len の上限 = %s",
                                target->len, target->name, value.size.bound->text));
                    }
                }
            } else if (target && !variable(target) && !input_element(n)) {
                if (target->kind == ND_INDEX && target->type && target->type->kind == TY_ARRAY) {
                    mutate(a, place_path(target), true, &value.size, &one);
                } else forget_write(a, target);
            }
            return (Estimate){combine(a, SUM, &one, combine(a, SUM, addr.cost, value.cost)), value.size};
        }
        case ND_ARRAY: {
            Estimate items = {&one, {0}};
            Size child = {0};
            const Bound* total = &zero;
            bool first = true;
            for (const Node* p = n->body; p; p = p->next) {
                Estimate item = estimate(a, p);
                items.cost = combine(a, SUM, items.cost, item.cost);
                child = first ? item.size : join_size(a, child, item.size);
                total = combine(a, SUM, total, item.size.bound);
                first = false;
            }
            items.size = (Size){.kind = ARRAY, .bound = same_as_constant(a, n->array_len),
                .tag = CONSTANT_TAG, .off = n->array_len,
                .element = save_size(a, child),
                .total = str_array(n->type) || n->type->elem->kind == TY_ARRAY ? total : NULL};
            if (n->type->elem->kind == TY_ARRAY) {
                // Nested literal items were already evaluated and counted.
                a->array_bytes = quantity(SUM, a->array_bytes,
                    (Quantity){layout_array_block_bytes(n->array_len, layout_array_elem_stride(n->type))});
            } else allocate_array(a, n->type, items.size);
            return items;
        }
        case ND_NEWARRAY: {
            Estimate fill = estimate(a, n->left_child);
            unsigned epoch = a->mutation_epoch;
            Estimate count = estimate(a, n->right_child);
            if (a->mutation_epoch != epoch && fill.size.kind == ARRAY) {
                fill.size = (Size){.kind = ARRAY};
            }
            const Bound* len = extent(a, count.size);
            const Bound* b = require_size(a, n, len, "生成する配列の長さが不明");
            const Bound* per = scalar_value(n->type->elem) || str_type(n->type->elem)
                ? unit_cost(a, COST_ARRAY_RW)
                : require_size(a, n, volume(a, n->type->elem, fill.size), "配列初期値のディープコピー量が不明");
            Size result = {.kind = ARRAY, .bound = len, .element = save_size(a, fill.size),
                .unit = count.size.unit};
            length_tag(&result, count.size);
            allocate_array(a, n->type, result);
            return (Estimate){combine(a, SUM, combine(a, PRODUCT, b, per), combine(a, SUM, fill.cost, count.cost)),
                result};
        }
        case ND_COPY:
        case ND_VCOPY: {
            Estimate child = estimate(a, n->left_child);
            if (n->kind == ND_VCOPY && !vclass_has_dynamic_fields(n->type, 0)) {
                return child;
            }
            const Bound* copy = copy_cost(a, n, n->type, child.size, "値コピー");
            child.cost = combine(a, SUM, child.cost, copy);
            return child;
        }
        case ND_APPEND: {
            const Node* left = n->left_child;
            Estimate target = estimate(a, left);
            unsigned epoch = a->mutation_epoch;
            Estimate args = estimate_list(a, n->args);
            Path path = place_path(left);
            bool wild = wild_root(a, path.root);
            Size before = variable(left) ? lookup(a->state, left)
                : a->mutation_epoch == epoch ? target.size : (Size){0};
            bool growing = before.growing;
            if (!variable(left) && !wild && path.depth == 1) {
                Size root = lookup(a->state, path.root);
                growing = root.element && root.element->growing;
            }
            const Type* elem = left->type && left->type->kind == TY_ARRAY ? left->type->elem : NULL;
            const Bound* size = before.bound;
            if (!elem) {
                unknown(a, n, "配列以外への append");
                size = NULL;
            }
            // Reallocations over the whole loop add up to the final length.
            const Bound* work = growing ? &one : require_size(a, n, size, "append 前の配列の長さが不明");
            conditional_cost(a, n, "append", "償却", &one, "空からの追加列、固定サイズ要素");
            Size appended = {.kind = ARRAY, .bound = combine(a, SUM, size, &one),
                .unit = variable(left) && before.unit, .growing = growing};
            if (elem && size && str_type(elem)) {
                const Bound* len = args.size.bound;
                appended = string_array(a, appended.bound,
                    combine(a, MAXIMUM, size == &zero ? &zero : element_bound(before), len),
                    combine(a, SUM, total_bytes(a, before), len));
                appended.growing = growing;
            } else if (elem && size && elem->kind == TY_ARRAY) {
                Size row = argument_size(&args.size, elem);
                if (size != &zero) {
                    row = before.element ? join_size(a, *before.element, row) : (Size){.kind = ARRAY};
                }
                appended.element = save_size(a, row);
                appended.total = combine(a, SUM, total_bytes(a, before), args.size.bound);
            }
            if (wild) invalidate(a, 1u << ARRAY, false, false);
            else mutate(a, path, true, NULL, &one);
            store(a, left, appended);
            a->array_bytes.partial = true; // append capacity and reallocation
            return (Estimate){combine(a, SUM, work, combine(a, SUM, target.cost, args.cost)), {0}};
        }
        case ND_RANGESUM: {
            Estimate recv = estimate(a, n->left_child);
            if (n->val >= 3) return recv;
            Estimate lo = estimate(a, n->args);
            Estimate hi = estimate(a, n->right_child);
            const Bound* work = require_size(a, n, recv.size.bound, "区間和の配列の長さが不明");
            // ループ中に配列が変わらなければ、累積和を作るのは全周回で一度
            const LoopContext* loop = a->loop_context;
            const Node* source = n->left_child;
            if (loop && !a->escaped_ranges && source && variable(source)
                    && !wild_root(a, source) && unwritten(a, loop->cond, source)
                    && unwritten(a, loop->body, source) && unwritten(a, loop->inc, source)) {
                a->amortized = combine(a, SUM, a->amortized, work);
                conditional_cost(a, n, "区間和", "償却", &one, "ループ中に配列が変わらない");
                work = unit_cost(a, COST_ARRAY_RW);
            }
            return (Estimate){combine(a, SUM, work, combine(a, SUM, recv.cost,
                        combine(a, SUM, lo.cost, hi.cost))), {0}};
        }
        default: {
            const char* reason = "対象外の構文・型の費用";
            if (n->kind == ND_TCOPY || n->kind == ND_TBOX) reason = "タプルの複製・箱詰め";
            unknown(a, n, reason);
            const Node* children[] = {n->left_child, n->right_child, n->cond, n->then,
                n->els, n->init, n->inc, n->body, n->args == n->right_child ? NULL : n->args, n->named_args};
            for (size_t i = 0; i < sizeof(children) / sizeof(*children); i++) {
                unit.cost = combine(a, SUM, unit.cost, estimate_list(a, children[i]).cost);
            }
            invalidate(a, AGGREGATES, true, true);
            return unit;
        }
    }
}

static Estimate estimate(Analysis* a, const Node* n) {
    if (n) record_growth(a, n); // before the node updates the state
    Estimate e = estimate_node(a, n);
    if (n) e.cost = combine(a, SUM, e.cost, check_drops(a, n->scope_drops));
    return e;
}

static Size entry_shape(Analysis* a, const Type* t, const char* name) {
    Size s = {.kind = size_kind(t)};
    if (s.kind == STRING) s.bound = atom(a, format(a, "%s.len", name));
    if (t && t->kind == TY_ARRAY) {
        s.bound = atom(a, format(a, "%s.len", name));
        s.unit = true;
        if (t->elem->kind == TY_INT) {
            s.element = largest_element(a, NULL, name);
        } else if (!scalar_value(t->elem)) {
            const char* child = format(a, "%s[]", name);
            s.element = save_size(a, entry_shape(a, t->elem, child));
            if (s.element->bound) note(a, NULL, format(a, "%s = 入口の各要素の最大サイズ", s.element->bound->text));
        }
    }
    return s;
}

static void bind_parameters(Analysis* a, const Bound** entry) {
    Function* fn = a->fn;
    for (int i = 0; i < fn->nparams; i++) {
        Type* t = fn->param_types[i];
        Token* tok = fn->param_tokens[i];
        const char* name = tok ? format(a, "%.*s", tok->len, tok->str)
            : format(a, "arg%d", i + 1);
        Node key = {.kind = ND_LVAR, .offset = layout_param_offset(i), .tok = tok, .type = t};
        Size size = {.kind = size_kind(t)};
        const char* symbol = name;
        const char* meaning = NULL;
        switch (size.kind) {
            case SCALAR:
                if (t && t->kind == TY_INT) meaning = format(a, "入口の整数 %s の絶対値（桁数とは独立）", name);
                break;
            case ARRAY:
                symbol = format(a, "%s.len", name);
                meaning = format(a, "入口の配列 %s の要素数", name);
                break;
            case RANGE: break;
            case STRING:
                symbol = format(a, "%s.bytes", name);
                meaning = format(a, "入口の文字列 %s のバイト数", name);
                break;
            case HEAP: case DICT: case TREE: case DSU:
                symbol = format(a, "%s.size", name);
                meaning = format(a, "入口の %s の論理サイズ", name);
                break;
        }
        if (meaning) {
            mark_symbol_used(a, symbol);
            size.bound = atom(a, symbol);
            size.unit = true;
            note(a, &key, format(a, "%s = %s", symbol, meaning));
        }
        if (size.kind == ARRAY) size = entry_shape(a, t, name);
        if (t && (t->kind == TY_ARRAY || t->kind == TY_INT)) size.tag = ++*a->tags;
        store(a, &key, size);
        if (!t || (fn->klass && i == 0)) continue;
        if (t->kind == TY_ARRAY || (type_is_value_class(t) && vclass_has_dynamic_fields(t, 0))) {
            if (fn->implicit_ro_params & (1ULL << i)) {
                note(a, &key, format(a, "%s: 入口コピー省略（証明済み暗黙 ro）", name));
            } else if (fn->param_borrow[i] != BORROW_NONE) {
                note(a, &key, format(a, "%s: 入口コピーなし（明示 %s）", name,
                        fn->param_borrow[i] == BORROW_RO ? "ro" : "rw"));
            } else {
                const Bound* copy = copy_cost(a, &key, t, size, "入口の値コピー");
                *entry = combine(a, SUM, *entry, copy);
            }
        } else if (t->kind == TY_TUPLE && !scalar_value(t)) {
            unknown(a, &key, "タプル引数の受け渡し");
        }
    }
}

typedef struct {
    Node slot;
    int direction;
    long stride;
    const Bound* states;
} MemoDimension;

static int memo_dimension(const MemoDimension* dims, int count, const Node* n) {
    for (int i = 0; i < count; i++) {
        if (is_slot(n, &dims[i].slot)) return i;
    }
    return -1;
}

static bool memo_transition(const Node* args, MemoDimension* dims, int count) {
    bool advances = false;
    for (int i = 0; i < count; i++, args = args->next) {
        const Node* param = &dims[i].slot;
        if (is_slot(args, param)) continue;
        int sign = is_binop(args, OP_SUB) ? -1 : is_binop(args, OP_ADD) ? 1 : 0;
        if (!sign || !is_slot(args->left_child, param) || !args->right_child
                || args->right_child->kind != ND_NUM || args->right_child->val <= 0
                || (dims[i].direction && dims[i].direction != sign)) return false;
        dims[i].direction = sign;
        if (args->right_child->val > dims[i].stride) dims[i].stride = args->right_child->val;
        advances = true;
    }
    // 同じキーを結果の格納前にもう一度呼ぶ形にはメモ化が効かない。
    return advances && !args;
}

static bool memo_transitions(Analysis* a, const Node* list, const Function* wrapper,
        MemoDimension* dims, bool allow_recursion, unsigned* budget) {
    for (const Node* n = list; n; n = n->next) {
        if (!*budget || !modeled_node(n->kind)) return false;
        --*budget;
        if (n->kind == ND_ASSIGN) {
            for (const Node* place = n->left_child; place; place = place->next) {
                if (place->kind != ND_LVAR || memo_dimension(dims, wrapper->nparams, place) >= 0) {
                    return false;
                }
            }
        }
        if (n->kind == ND_CAPVAR || n->kind == ND_APPEND
                || (n->kind == ND_RANGESUM && n->val >= 3)
                || (n->kind == ND_UNARY && n->op.unop == OP_ADDR)) return false;
        if (is_call(n)) {
            const Function* target = call_target(a, n);
            Operation op = operation(a, n);
            if (target == wrapper) {
                if (!allow_recursion || n->kind != ND_FUNCALL
                        || !memo_transition(n->args, dims, wrapper->nparams)) return false;
            } else {
                // 境界値や引数を書き換える呼び出しと、隠れた再帰を除く。
                if (n->kind == ND_VCALL || !target || inserts(op) || op == ARRAY_POP
                        || op == HEAP_POP || op == C_REMOVE || (a->custom_putchar && prints(op))) return false;
                for (int i = 0; i < target->nparams; i++) {
                    if (target->param_borrow[i] == BORROW_RW) return false;
                }
                if (node_effects(a, n) || (op == UNMODELED && dfs_written(a, n))) return false;
            }
        }
        const Node* children[] = {n->left_child, n->right_child, n->cond, n->then, n->els,
            n->body, n->init, n->inc, n->args == n->right_child ? NULL : n->args, n->named_args};
        for (size_t i = 0; i < sizeof(children) / sizeof(*children); i++) {
            if (!memo_transitions(a, children[i], wrapper, dims, allow_recursion, budget)) return false;
        }
    }
    return true;
}

static Size memo_limit(Analysis* a, const Node* n, const MemoDimension* dims, int count) {
    if (integer(n) && n->kind == ND_NUM) return constant(a, n->val);
    if (minus_one(n)) return constant(a, -1);
    int i = memo_dimension(dims, count, n);
    if (integer(n) && (n->kind == ND_GVAR || (i >= 0 && !dims[i].direction))) {
        return lookup(a->state, n);
    }
    return (Size){0};
}

static void memo_guard(Analysis* a, const Node* guard, MemoDimension* dims, int count) {
    if (is_binop(guard, OP_OR)) {
        memo_guard(a, guard->left_child, dims, count);
        memo_guard(a, guard->right_child, dims, count);
        return;
    }
    if (!guard || guard->kind != ND_BINOP) return;
    BinOp op = guard->op.binop;
    if (op != OP_LT && op != OP_LE && op != OP_EQ) return;
    for (int side = 0; side < 2; side++) {
        const Node* arg = side ? guard->right_child : guard->left_child;
        const Node* endpoint_expr = side ? guard->left_child : guard->right_child;
        int i = memo_dimension(dims, count, arg);
        if (i < 0 || !dims[i].direction || dims[i].states) continue;
        bool increasing = dims[i].direction > 0;
        if (op != OP_EQ && increasing != (bool)side) continue;
        Size start = lookup(a->state, &dims[i].slot);
        Size limit = memo_limit(a, endpoint_expr, dims, count);
        if (!start.bound || !limit.bound) continue;
        if (op == OP_EQ) {
            // 等号は境界を飛び越せない 1 刻みで、入口が境界の手前にある場合だけ。
            if (dims[i].stride != 1 || (increasing
                    ? endpoint(start, true) > endpoint(limit, false)
                    : endpoint(start, false) < endpoint(limit, true))) continue;
        }
        const Bound* span = combine(a, SUM, start.bound, limit.bound);
        const Bound* padding = same_as_constant(a, (uint64_t)dims[i].stride + 2);
        dims[i].states = combine(a, SUM, span, padding);
    }
}

static const Bound* memo_body(Analysis* a, Function* impl, const Bound* entry) {
    Function* wrapper = a->fn;
    MemoDimension dims[MAX_PARAMS] = {0};
    if (!impl->tc_done || !impl->body || !wrapper->return_type
            || !(wrapper->return_type->kind == TY_VOID || scalar_value(wrapper->return_type))) {
        goto unproven;
    }
    int count = impl->nparams;
    for (int i = 0; i < count; i++) {
        if (!impl->param_types[i] || impl->param_types[i]->kind != TY_INT
                || impl->param_borrow[i]) goto unproven;
        dims[i].slot = (Node){.kind = ND_LVAR, .offset = layout_param_offset(i)};
    }
    unsigned budget = 4096;
    if (!memo_transitions(a, impl->body, wrapper, dims, true, &budget)) goto unproven;
    for (const Node* p = function_statements(impl); p && p->kind == ND_IF && !p->els; p = p->next) {
        const Node* ret = single_statement(p->then);
        if (!ret || ret->kind != ND_RETURN
                || !memo_transitions(a, p->cond, wrapper, dims, false, &budget)
                || !memo_transitions(a, ret->left_child, wrapper, dims, false, &budget)) break;
        memo_guard(a, p->cond, dims, count);
    }
    const Bound* states = &one;
    for (int i = 0; i < count; i++) {
        if (!dims[i].direction) continue;
        if (!dims[i].states) goto unproven;
        states = combine(a, PRODUCT, states, dims[i].states);
    }

    a->fn = impl;
    a->memo_wrapper = wrapper;
    for (int i = 0; i < count; i++) {
        if (!dims[i].direction) continue;
        store(a, &dims[i].slot, (Size){.bound = dims[i].states});
    }
    collect_views(a, impl->body);
    a->escaped_ranges = escapes_ranges(impl->body);
    const Bound* transition = estimate_list(a, impl->body).cost;
    transition = combine(a, SUM, transition, check_drops(a, impl->drop_vars));
    a->fn = wrapper;
    a->memo_wrapper = NULL;
    a->has_return = false;
    a->has_expected = true;
    uint64_t key_bytes = 64 + 32 * (uint64_t)count;
    a->array_bytes = quantity(PRODUCT, states->numeric, quantity(SUM, a->array_bytes, (Quantity){key_bytes}));
    const Bound* hash = unit_cost(a, COST_DICT_GET + COST_DICT_SET);
    transition = combine(a, SUM, transition, hash);
    note(a, impl->body, format(a, "メモ化: 状態数 O(%s) × 1 状態あたり O(%s)（キャッシュ操作は期待償却）",
        states->text, transition->text));
    return combine(a, SUM, entry, combine(a, PRODUCT, states, transition));

unproven:
    unknown(a, impl->body, "メモ化の状態空間またはキャッシュ費用の上界が不明");
    return entry;
}

static const Bound* analyze_body(Analysis* a, const Bound* entry) {
    Function* impl = memo_cached_impl(a->fn);
    if (impl) return memo_body(a, impl, entry);
    collect_views(a, a->fn->body);
    a->escaped_ranges = escapes_ranges(a->fn->body);
    Dfs dfs = dfs_function(a, a->fn);
    if (dfs.seen && !a->parent) {
        return combine(a, SUM, entry, dfs_work(a, a->fn->body, dfs, true));
    }
    prove_recursion(a);
    if (a->recursive_call) {
        // 本体の 1 回の解析で全段を表すので、入口の引数の値そのものは使わない
        // （段を進める再帰は大域と利用者関数の呼び出しを持たないので、変わるのは引数だけ）
        Node key = {.kind = ND_LVAR, .offset = layout_param_offset(0)};
        Size param = lookup(a->state, &key);
        store(a, &key, (Size){.bound = param.bound, .kind = param.kind});
    }
    const Bound* cost = estimate_list(a, a->fn->body).cost;
    cost = combine(a, SUM, cost, check_drops(a, a->fn->drop_vars));
    cost = combine(a, SUM, entry, cost);
    if (a->recursive_call) {
        const Bound* count = require_size(a, a->recursive_call,
            a->recursive_count, "再帰入口の引数サイズが不明");
        count = with_numeric(a, count, quantity(SUM, count->numeric, (Quantity){1}));
        cost = combine(a, PRODUCT, count, cost);
        a->array_bytes = quantity(PRODUCT, a->array_bytes,
            a->recursive_count ? count->numeric : (Quantity){0, true});
    }
    return cost;
}

// callback は引数に渡した関数を呼ぶときのその式、globals は呼び出し時点の大域を見せるか
static Estimate analyze_call(Analysis* a, const Node* n, Function* fn, Size* args,
        int argc, Size receiver, bool method, const Node* callback, bool globals) {
    if (!*a->fuel) {
        unknown(a, n, "関数間解析の作業量上限");
        return (Estimate){&one, {0}};
    }
    --*a->fuel;
    if (function_is_main(fn)) {
        unknown(a, n, "main 呼び出しによる初期化処理の再入");
        return (Estimate){&one, {0}};
    }
    unsigned depth = 0;
    for (Analysis* p = a; p; p = p->parent) {
        if (p->fn == fn || ++depth >= 64) {
            unknown(a, n, "再帰サイクルまたは解析深さの上限（停止を証明できない）");
            return (Estimate){&one, {0}};
        }
    }
    if (!(fn->is_lambda ? fn->lambda_checked : fn->tc_done) || !fn->body) {
        unknown(a, n, "呼び出し先が未検査または本体なし");
        return (Estimate){&one, {0}};
    }
    Analysis child = {.fn = fn, .program = a->program, .parent = a,
        .custom_putchar = a->custom_putchar, .allocations = a->allocations,
        .used_symbols = a->used_symbols, .input_count = a->input_count, .fuel = a->fuel,
        .tags = a->tags,
        .impure_callbacks = a->impure_callbacks};
    child.note_tail = &child.notes;
    // Global bindings are visible at this call boundary; frame locals are not.
    for (const Binding* b = a->state; globals && b; b = b->next) {
        if (b->key.kind == ND_GVAR) store(&child, &b->key, lookup(a->state, &b->key));
    }
    // 値で捕捉した変数の大きさは、関数値を作った時点のもの
    for (const Capture* c = callback && callback->kind == ND_LAMBDA ? callback->captures : NULL;
            c; c = c->next) {
        if (c->by_ref) continue;
        Node source = {.kind = c->src_is_env ? ND_CAPVAR : ND_LVAR, .offset = c->src_offset,
            .type = c->type};
        Node key = {.kind = ND_CAPVAR, .offset = c->env_offset, .type = c->type};
        store(&child, &key, lookup(a->state, &source));
    }
    for (int i = 0; i < fn->nparams; i++) {
        int j = i - (int)method;
        Size size = method && i == 0 ? receiver : j >= 0 && j < argc ? args[j] : (Size){0};
        Node key = {.kind = ND_LVAR, .offset = layout_param_offset(i)};
        store(&child, &key, size);
    }
    const Bound* entry = &one;
    for (int i = 0; callback && i < fn->nparams && i < argc; i++) {
        Type* pt = fn->param_types[i];
        if (!pt || (pt->kind != TY_ARRAY
                    && !(type_is_value_class(pt) && vclass_has_dynamic_fields(pt, 0)))
                || fn->param_borrow[i] || (fn->implicit_ro_params & (1ULL << i))) continue;
        entry = combine(a, SUM, entry, copy_cost(&child, n, pt, args[i], "ラムダ引数の入口コピー"));
    }
    const Bound* work = analyze_body(&child, entry);
    a->impure_callbacks |= child.impure_callbacks;
    a->array_bytes = quantity(SUM, a->array_bytes, child.array_bytes);
    a->reads_stdin |= child.reads_stdin;
    a->has_expected |= child.has_expected;
    a->assumptions |= child.assumptions;
    a->allocations = child.allocations;
    a->used_symbols = child.used_symbols;
    a->input_count = child.input_count;
    a->unknowns += child.unknowns;
    const char* callee = callback && callback->kind == ND_LAMBDA ? "ラムダ"
        : format(a, "呼び出し先 %.*s ", fn->len, fn->name);
    if (!a->first_unknown && child.first_unknown) {
        a->first_unknown = format(a, "%sの%s", callee, child.first_unknown);
    }
    // 定数で済むラムダは、表示を増やさない
    if (!callback || child.unknowns || !same(work, &one)) {
        note(a, n, format(a, "%sの本体: %s O(%s)%s", callee,
            child.unknowns ? "既知部分" : child.has_expected ? "期待" :
                child.assumptions ? "仮定付き" : "最悪", work->text,
            child.assumptions ? "（仮定あり）" : ""));
    }
    for (Note* p = child.notes; p; p = p->next) note(a, NULL,
        format(a, "%sの%d行: %s", callee, p->line, p->text));
    return (Estimate){work, child.has_return ? child.returns : (Size){0}};
}

static void print_quantity(FILE* out, Quantity amount, const char* unit) {
    if (amount.partial) fputs("未推定あり / 既知部分 ", out);
    if (amount.value == UINT64_MAX) fputs("≥", out);
    fprintf(out, "%" PRIu64 " %s", amount.value, unit);
}

static void print_limits(FILE* out, const Analysis* a, const Bound* cost) {
    Quantity work = cost->numeric;
    work.partial |= a->unknowns != 0;
    fputs("時間 (2 sec、安全係数 0.25 適用): ", out);
    print_quantity(out, work, "回相当");
    if (work.value > TIME_WARN_THRESHOLD) fputs(" / 【警告】目安の上限 1e9 回を超過", out);
    else if (work.partial) fputs(" / 判定未推定", out);
    else if (work.value > TIME_CHECK_THRESHOLD) fputs(" / 2e8〜1e9 回の範囲、要計測", out);
    else fputs(" / 2e8 回以内、収まりそう", out);
    fputc('\n', out);

    Quantity memory = a->array_bytes;
    fputs("メモリ (1024 MiB、目安): 配列等の累積確保量 ", out);
    print_quantity(out, memory, "bytes");
    if (memory.value > 1024ULL * 1024 * 1024) fputs(" / 【警告】1024 MiB を超過、ピーク使用量を要確認", out);
    else if (memory.partial) fputs(" / 判定未推定", out);
    else fputs(" / 収まりそう", out);
    fputs("\n  時間は WSL (i5-14400F、提出モード) 実測を基準とした単純加算換算（安全係数 0.25、AtCoder 環境はより遅い可能性あり）。\n", out);
    fputs("  2 sec 安全目安: 単純加算 1e9 / 配列読み書き 5e8 / 添字計算・DP 遷移 2e8 / 剰余 1.5e8 / ランダムアクセス 3e7 / log 構造・Dict 挿入 1〜2e6 回。stdin のバイト処理・I/O 待ち・入力制約のデバッグ検査を除く。\n", out);
    fputs("  メモリは配列・辞書の実行中の確保量を合算（[0]*n の 1024 MiB 上限は n≈1.34e8、安全上限 n<=1.0e8。解放、スタック、I/O バッファは計算外）。\n", out);
}

static void print_notes(FILE* out, const Analysis* a) {
    for (Note* p = a->notes; p; p = p->next) {
        if (p->line > 0) fprintf(out, "  %d行 ", p->line);
        else fprintf(out, "  ");
        fprintf(out, "%s\n", p->text);
    }
}

static const char* assumptions_text(Analysis* a) {
    static const struct {
        Assumption flag;
        const char* text;
    } conditions[] = {
        {NONNEGATIVE_RANGE_START, "範囲の下端が 0 以上"},
        {NONNEGATIVE_EDGE_WEIGHTS, "辺の重みが 0 以上"},
    };
    const char* text = NULL;
    for (size_t i = 0; i < sizeof(conditions) / sizeof(*conditions); i++) {
        if (a->assumptions & conditions[i].flag) {
            text = text ? format(a, "%s、%s", text, conditions[i].text) : conditions[i].text;
        }
    }
    return text ? format(a, "（仮定: %s）", text) : "";
}

static const char* complexity_summary(Analysis* a, const char* cost) {
    const char* suffix = a->assumptions ? "（仮定あり）" : "";
    if (a->unknowns) {
        return format(a, "未推定（%s%s）/ それ以外 O(%s)%s", a->first_unknown,
            a->unknowns > 1 ? " ほか" : "", cost, suffix);
    }
    const char* label = a->has_expected ? "期待" : a->assumptions ? "仮定付き" : "最悪";
    return format(a, "%s O(%s)%s", label, cost, suffix);
}

// only が NULL ならプログラム全体。summary があれば、全体の要約を 1 行で書き、
// out の内訳には記録した項目を省かず出す（言語サーバー向け）
static void report(FILE* out, Function* prog, Function* only, char* summary, size_t size) {
    bool custom_putchar = false;
    for (Function* fn = prog; fn; fn = fn->next) {
        if (!fn->from_prelude && !fn->klass && named(fn->name, fn->len, "putchar")) {
            custom_putchar = true;
        }
    }
    if (only) fputs("ASM 時間計算量（正常入力・範囲内の演算・メモリ確保成功を仮定。O 記法のサイズと対数は最低1）\n", out);
    for (Function* fn = prog; fn; fn = fn->next) {
        bool main = function_is_main(fn);
        if ((only ? fn != only : !main) || fn->from_prelude || !fn->body) continue;
        unsigned fuel = 4096;
        unsigned tags = CONSTANT_TAG;
        Analysis a = {.fn = fn, .program = prog, .custom_putchar = custom_putchar, .fuel = &fuel,
            .tags = &tags};
        a.note_tail = &a.notes;
        const Bound* cost = &one;
        if (main) {
            for (Function* init = prog; init; init = init->next) {
                if (init->klass || !named(init->name, init->len, "__spell_init")) continue;
                a.fn = init;
                if (init->tc_done) cost = analyze_body(&a, cost);
                else unknown(&a, init->body, "トップレベルの初期化本体が未検査");
                const Binding* initial = a.state;
                a.state = NULL;
                for (const Binding* b = initial; b; b = b->next) {
                    if (b->key.kind == ND_GVAR) store(&a, &b->key, lookup(initial, &b->key));
                }
                a.fn = fn;
                a.has_return = false;
                a.recursive_call = NULL;
                a.recursive_count = NULL;
            }
        }
        if (fn->is_lambda ? fn->lambda_checked : fn->tc_done) {
            bind_parameters(&a, &cost);
            cost = analyze_body(&a, cost);
        } else {
            unknown(&a, fn->body, "未検査の型具体化または関数本体");
        }
        if (a.reads_stdin) {
            const Bound* bytes = with_numeric(&a, atom(&a, "B(stdin)"), (Quantity){0});
            cost = combine(&a, SUM, bytes, cost);
            note(&a, NULL, "B(stdin) = 標準入力全体のバイト数（初回バッファ読み込みと読み取りを含む）");
        }
        if (!only) {
            const char* label = a.unknowns
                ? "プログラム全体の時間計算量は未推定（既知部分）"
                : a.has_expected
                    ? "プログラム全体の期待時間計算量"
                    : a.assumptions ? "プログラム全体の仮定付き時間計算量"
                        : "プログラム全体の最悪時間計算量";
            const char* total = same(cost, &zero) ? "1" : cost->text;
            fprintf(out, "O(%s) %s%s\n", total, label, assumptions_text(&a));
            print_limits(out, &a, cost);
            if (summary) {
                snprintf(summary, size, "全体: %s", complexity_summary(&a, total));
                print_notes(out, &a);
            } else {
                // 合計に出る max(a) は、記号の意味を添える
                for (const UsedSymbol* u = a.used_symbols; u; u = u->next) {
                    if (!strncmp(u->name, "max(", 4) && strstr(total, u->name)) {
                        fprintf(out, "  %s = 配列 %.*s の要素の絶対値の上限\n", u->name,
                            (int)strlen(u->name) - 5, u->name + 4);
                    }
                }
                for (Note* p = a.notes; p; p = p->next) {
                    if (!strstr(p->text, "蓄積:")) continue;
                    if (p->line > 0) fprintf(out, "  %d行 %s\n", p->line, p->text);
                    else fprintf(out, "  %s\n", p->text);
                }
            }
            if (a.unknowns && !summary) {
                unsigned shown = 0, hidden = 0;
                for (Note* p = a.notes; p; p = p->next) {
                    if (!strstr(p->text, "未推定:")) continue;
                    if (shown < 8) {
                        if (p->line > 0) fprintf(out, "  %d行 ", p->line);
                        else fprintf(out, "  ");
                        fprintf(out, "%s\n", p->text);
                        shown++;
                    } else {
                        hidden++;
                    }
                }
                if (hidden) fprintf(out, "  ... 他 %u 件の未推定\n", hidden);
            }
        } else {
            if (fn->klass) fprintf(out, "%.*s.", fn->klass->len, fn->klass->name);
            fprintf(out, "%.*s", fn->len, fn->name);
            if (fn->name_tok) fprintf(out, "（%d行）", fn->name_tok->line);
            fprintf(out, "  %s\n", complexity_summary(&a, cost->text));
            if (a.assumptions) fprintf(out, "  %s\n", assumptions_text(&a));
            print_notes(out, &a);
        }
        while (a.allocations) {
            Allocation* p = a.allocations;
            a.allocations = p->next;
            free(p);
        }
    }
}

void report_complexity_to(FILE* out, Function* prog, Function* only) {
    report(out, prog, only, NULL, 0);
}

void report_program_complexity_to(FILE* out, Function* prog, char* summary, size_t size) {
    report(out, prog, NULL, summary, size);
}

void report_complexity(Function* prog) {
    report_complexity_to(stdout, prog, NULL);
}
