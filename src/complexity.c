#include "spell.h"
#include <stddef.h>

/* The estimates use the checked ASM tree. Bounds describe magnitudes (for
 * integers) or lengths, and NULL means that no bound is known. */
typedef enum { ATOM, SUM, PRODUCT, MAXIMUM } BoundKind;
typedef struct Bound Bound;
struct Bound {
    BoundKind kind;
    const char* text;
    const Bound* left;
    const Bound* right;
};

static const Bound zero = {ATOM, "0", NULL, NULL};
static const Bound one = {ATOM, "1", NULL, NULL};

typedef enum { SCALAR, ARRAY, RANGE, HEAP, DICT, TREE, DSU, STRING } SizeKind;
typedef struct Size Size;
struct Size {
    const Bound* bound;
    const Bound* iterations; // Range only
    SizeKind kind;
    bool exact;
    long number;
    const Size* element; // maximum size of any element (ragged arrays included)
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

typedef struct Analysis Analysis;
struct Analysis {
    Function* fn;
    Function* program;
    Allocation* allocations;
    const Binding* state;
    Note* notes;
    Note** note_tail;
    unsigned unknowns;
    unsigned input_count;
    bool custom_putchar;
    bool address_taken;
    unsigned mutation_epoch;
    Analysis* parent;
    const Node* recursive_call;
    const Bound* recursive_count;
    Size returns;
    bool has_return;
    unsigned* fuel;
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
    *b = (Bound){kind, text, left, right};
    return b;
}

static const Bound* atom(Analysis* a, const char* text) {
    return bound(a, ATOM, text, NULL, NULL);
}

static bool same(const Bound* x, const Bound* y) {
    return x == y || (x && y && !strcmp(x->text, y->text));
}

/* This comparison is only used for asymptotic expressions. Each nonzero
 * variable is interpreted with a constant floor of one. Exact zero is kept
 * separately so an empty range can skip the body. */
static bool dominates(const Bound* x, const Bound* y) {
    if (same(x, y) || y == &zero) return true;
    if (x == &zero) return false;
    if (y == &one) return true;
    if (y->kind == SUM || y->kind == MAXIMUM) {
        return dominates(x, y->left) && dominates(x, y->right);
    }
    return x->kind != ATOM && (dominates(x->left, y) || dominates(x->right, y));
}

static const Bound* combine(Analysis* a, BoundKind kind, const Bound* x, const Bound* y) {
    if (!x || !y) return NULL;
    if (kind != PRODUCT) {
        if (dominates(x, y)) return x;
        if (dominates(y, x)) return y;
        if (kind == MAXIMUM) {
            return bound(a, kind, format(a, "max(%s, %s)", x->text, y->text), x, y);
        }
        return bound(a, kind, format(a, "%s + %s", x->text, y->text), x, y);
    }
    if (x == &zero || y == &zero) return &zero;
    if (x == &one) return y;
    if (y == &one) return x;
    const char* lhs = x->kind == SUM ? format(a, "(%s)", x->text) : x->text;
    const char* rhs = y->kind == SUM ? format(a, "(%s)", y->text) : y->text;
    const char* text;
    if (same(x, y)) {
        if (x->kind == PRODUCT) lhs = format(a, "(%s)", lhs);
        text = format(a, "%s^2", lhs);
    } else {
        text = format(a, "%s * %s", lhs, rhs);
    }
    return bound(a, kind, text, x, y);
}

static const Bound* logarithm(Analysis* a, const Bound* n) {
    if (!n || n == &zero || n == &one) return n ? &one : NULL;
    return atom(a, format(a, "log(%s)", n->text));
}

static void note(Analysis* a, const Node* n, const char* text) {
    int line = n && n->tok ? n->tok->line : a->fn->name_tok ? a->fn->name_tok->line : 0;
    for (Note* p = a->notes; p; p = p->next) {
        if (p->line == line && !strcmp(p->text, text)) return;
    }
    Note* p = allocate(a, sizeof(*p));
    *p = (Note){NULL, line, text};
    *a->note_tail = p;
    a->note_tail = &p->next;
}

static void unknown(Analysis* a, const Node* n, const char* reason) {
    a->unknowns++;
    note(a, n, format(a, "未推定: %s", reason));
}

static const Bound* require_size(Analysis* a, const Node* n, const Bound* b, const char* reason) {
    if (b) return b;
    unknown(a, n, reason);
    return &one;
}

static bool named(const char* name, int len, const char* expected) {
    return name && len == (int)strlen(expected) && !memcmp(name, expected, len);
}

static bool class_named(const Class* c, const char* name) {
    if (c && c->origin) c = c->origin;
    return c && named(c->name, c->len, name);
}

static bool scalar_element(const Type* t) {
    return t && (t->kind == TY_INT || t->kind == TY_CHAR || t->kind == TY_INF
        || (t->kind == TY_CLASS && class_named(t->klass, "bool")));
}

static bool flat_array(const Type* t) {
    return t && t->kind == TY_ARRAY && scalar_element(t->elem);
}

static SizeKind size_kind(const Type* t) {
    if (!t) return SCALAR;
    if (t->kind == TY_ARRAY) return ARRAY;
    if (t->kind != TY_CLASS) return SCALAR;
    if (class_named(t->klass, "Range")) return RANGE;
    if (class_named(t->klass, "Heap")) return HEAP;
    if (class_named(t->klass, "Dict")) return DICT;
    if (class_named(t->klass, "SegTree") || class_named(t->klass, "LazySegTree")) return TREE;
    if (class_named(t->klass, "DSU")) return DSU;
    if (class_named(t->klass, "str")) return STRING;
    return SCALAR;
}

static Size constant(long n) {
    return (Size){.bound = n ? &one : &zero, .exact = true, .number = n};
}

static bool variable(const Node* n) {
    return n && (n->kind == ND_LVAR || n->kind == ND_GVAR);
}

static bool same_slot(const Node* x, const Node* y) {
    if (x->kind != y->kind) return false;
    if (x->kind == ND_LVAR) return x->offset == y->offset;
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

static void invalidate(Analysis* a, unsigned kinds, bool globals, bool all) {
    if (kinds || all || globals) a->mutation_epoch++;
    const Binding* state = a->state;
    for (const Binding* b = state; b; b = b->next) {
        if (all || (globals && b->key.kind == ND_GVAR) || (kinds & (1u << b->size.kind))) {
            Size current = lookup(a->state, &b->key);
            if (current.bound || current.iterations) {
                store(a, &b->key, (Size){.kind = current.kind});
            }
        }
    }
}

static const Size* save_size(Analysis* a, Size value) {
    Size* p = allocate(a, sizeof(*p));
    *p = value;
    return p;
}

static Size join_size(Analysis* a, Size x, Size y) {
    if (x.kind != y.kind) return (Size){0};
    if (x.exact && y.exact && x.number == y.number) return x;
    return (Size){
        .bound = combine(a, MAXIMUM, x.bound, y.bound),
        .iterations = combine(a, MAXIMUM, x.iterations, y.iterations),
        .kind = x.kind,
        .element = x.element && y.element
            ? save_size(a, join_size(a, *x.element, *y.element)) : NULL,
    };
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
    UNMODELED, UNIT, LENGTH, LINEAR, ARRAY_RESULT, CONCAT, REPEAT, SLICE, SORT,
    SORT_COPY, SORT_CALLBACK, SORT_KEY, READ_INT, READ_ARRAY, PRINT_INT, PRINT_ARRAY, PRINT_STRING, TO_STRING, STRING_NEW,
    RANGE_NEW, SIZE_PRESERVING, EMPTY, HEAP_PUSH, HEAP_POP, DICT_SEARCH, DICT_INSERT, DICT_LOOKUP,
    TREE_NEW, TREE_LOG, DSU_NEW, DSU_LOG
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

static bool fixed_size_elements(const Function* f) {
    const Class* c = f->klass;
    if (!c || !c->targ_count) return false;
    for (int i = 0; i < c->targ_count; i++) {
        if (!scalar_element(c->targs[i])) return false;
    }
    return true;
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
        case BUILTIN_INT_ARRAY_MAX: return LINEAR;
        case BUILTIN_INT_ARRAY_SLICE: return SLICE;
        case BUILTIN_PRINT_INT: return PRINT_INT;
        case BUILTIN_PRINT_STR: return PRINT_STRING;
        case BUILTIN_INT_TO_STR: return TO_STRING;
        case BUILTIN_EXIT: return UNIT;
        default: break;
    }
    const Function* f = call_target(a, n);
    // Synthesized print separators can reach libc without a Function.
    // A user-defined putchar is checked separately before using this rule.
    if (!f && n->kind == ND_FUNCALL && named(n->name, n->len, "putchar")) return PRINT_INT;
    if (!f || !f->from_prelude) return UNMODELED;
    static const Rule plain[] = {
        {"read_int", READ_INT}, {"read_ints", READ_ARRAY}, {"read_ints_dec", READ_ARRAY},
        {"print_int", PRINT_INT}, {"__print_int_array", PRINT_ARRAY},
        {"__print_int_array_no_newline", PRINT_ARRAY}, {"print_yn", PRINT_INT},
        {"print_str", PRINT_STRING}, {"__println", PRINT_STRING}, {"__eprintln", PRINT_STRING},
        {"__inf_str", TO_STRING},
    };
    static const Rule array[] = {
        {"__bool__", UNIT}, {"__add__", CONCAT}, {"__mul__", REPEAT},
        {"__eq__", LINEAR}, {"__ne__", LINEAR}, {"__slice__", SLICE},
        {"rev", ARRAY_RESULT}, {"sum", LINEAR}, {"min", LINEAR}, {"max", LINEAR},
        {"count", LINEAR}, {"__contains__", LINEAR}, {"sort", SORT}, {"sorted", SORT_COPY},
        {"sort_range", SORT}, {"sort_with", SORT_CALLBACK}, {"sorted_with", SORT_CALLBACK},
    };
    static const Rule heap[] = {
        {"__init__", EMPTY}, {"len", LENGTH}, {"__bool__", UNIT}, {"peek", UNIT},
        {"push", HEAP_PUSH}, {"__push_back__", HEAP_PUSH},
        {"pop", HEAP_POP}, {"__pop_front__", HEAP_POP},
    };
    static const Rule dict[] = {
        {"__init__", EMPTY}, {"len", LENGTH}, {"__bool__", UNIT}, {"keys", ARRAY_RESULT},
        {"has", DICT_SEARCH}, {"__contains__", DICT_SEARCH}, {"__getitem__", DICT_LOOKUP}, {"__setitem__", DICT_INSERT},
    };
    static const Rule tree[] = {
        {"__init__", TREE_NEW}, {"len", LENGTH}, {"all_prod", UNIT},
        {"set", TREE_LOG}, {"prod", TREE_LOG}, {"apply", TREE_LOG},
    };
    static const Rule dsu[] = {
        {"__init__", DSU_NEW}, {"find", DSU_LOG}, {"union", DSU_LOG},
        {"same", DSU_LOG}, {"size", DSU_LOG},
    };
    if (!f->klass) return RULES(f, plain);
    if (class_named(f->klass, "Range")) {
        if (named(f->name, f->len, "__init__")) return RANGE_NEW;
        if (named(f->name, f->len, "rev")) return SIZE_PRESERVING;
        return UNMODELED;
    }
    if (class_named(f->klass, "str")) {
        if (named(f->name, f->len, "__init__")) return STRING_NEW;
        if (named(f->name, f->len, "__str__")) return SIZE_PRESERVING;
        if (named(f->name, f->len, "len")) return LENGTH;
    }
    if (class_named(f->klass, "int") || class_named(f->klass, "bool")) {
        if (named(f->name, f->len, "__str__")) return TO_STRING;
        if (named(f->name, f->len, "__bool__") || named(f->name, f->len, "__hash__")) return UNIT;
    }
    if (!fixed_size_elements(f) && !class_named(f->klass, "DSU")) return UNMODELED;
    if (class_named(f->klass, "array")) return RULES(f, array);
    if (class_named(f->klass, "__array_ext")) {
        if (named(f->name, f->len, "sort_by") || named(f->name, f->len, "sorted_by")) return SORT_KEY;
    }
    if (class_named(f->klass, "Heap")) return RULES(f, heap);
    if (class_named(f->klass, "Dict")) return RULES(f, dict);
    if (class_named(f->klass, "SegTree") || class_named(f->klass, "LazySegTree")) {
        if (named(f->name, f->len, "get")) return class_named(f->klass, "SegTree") ? UNIT : TREE_LOG;
        return RULES(f, tree);
    }
    if (class_named(f->klass, "DSU")) return RULES(f, dsu);
    return UNMODELED;
}

static bool is_call(const Node* n) {
    return n->kind == ND_FUNCALL || n->kind == ND_MCALL || n->kind == ND_VCALL
        || (n->kind == ND_MEMBER && n->func);
}

#define AGGREGATES (~(1u << SCALAR))

/* Only effects that can invalidate an abstract size are needed here. Sizes
 * for Heap pop and DSU operations are upper bounds and cannot increase. */
static unsigned call_effects(Operation op) {
    switch (op) {
        case UNMODELED: case SORT_CALLBACK: case SORT_KEY: case TREE_NEW: case TREE_LOG:
            return AGGREGATES;
        case HEAP_PUSH: return 1u << HEAP;
        case DICT_INSERT: return 1u << DICT;
        case DICT_LOOKUP: return AGGREGATES; // a missing key can call a factory
        case RANGE_NEW: return 0;
        default: return 0;
    }
}

static bool may_call_user(Operation op) {
    return op == UNMODELED || op == SORT_CALLBACK || op == SORT_KEY
        || op == TREE_NEW || op == TREE_LOG || op == DICT_LOOKUP;
}

static bool modeled_node(NodeKind kind) {
    switch (kind) {
        case ND_NUM: case ND_BOOL: case ND_INFLIT: case ND_STRLIT:
        case ND_LVAR: case ND_GVAR: case ND_CAPVAR: case ND_FUNCREF: case ND_LAMBDA:
        case ND_BLOCK: case ND_IF: case ND_CONDITIONAL: case ND_WHILE:
        case ND_BINOP: case ND_UNARY: case ND_POW: case ND_SATOP: case ND_MINMAX:
        case ND_INDEX: case ND_TINDEX: case ND_LEN: case ND_RETURN: case ND_MEMBER:
        case ND_WIDEN: case ND_TOINT: case ND_ASSIGN: case ND_ARRAY: case ND_NEWARRAY:
        case ND_COPY: case ND_APPEND: case ND_RANGESUM: case ND_BREAK: case ND_CONTINUE:
        case ND_FUNCALL: case ND_MCALL: case ND_VCALL:
            return true;
        default: return false;
    }
}

static bool preserves_function(Analysis* a, const Function* f, unsigned depth, unsigned* budget);

static bool preserves_nodes(Analysis* a, const Node* list, unsigned depth, unsigned* budget) {
    for (const Node* n = list; n; n = n->next) {
        if (!*budget || !modeled_node(n->kind)) return false;
        --*budget;
        if (n->kind == ND_CAPVAR || (n->kind == ND_UNARY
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
            if (op == UNMODELED) {
                if (!preserves_function(a, call_target(a, n), depth + 1, budget)) return false;
            } else if (call_effects(op) || (a->custom_putchar
                    && (op == PRINT_INT || op == PRINT_ARRAY || op == PRINT_STRING))) return false;
        }
        const Node* children[] = {n->left_child, n->right_child, n->cond, n->then,
            n->els, n->body, n->init, n->inc,
            n->args == n->right_child ? NULL : n->args, n->named_args};
        for (size_t i = 0; i < sizeof(children) / sizeof(*children); i++) {
            if (!preserves_nodes(a, children[i], depth, budget)) return false;
        }
    }
    return true;
}

static bool preserves_function(Analysis* a, const Function* f, unsigned depth, unsigned* budget) {
    if (!f || !f->body || f->from_prelude || f->klass || f->is_lambda || depth >= 8
            || !f->tc_done || named(f->name, f->len, "main")) return false;
    for (int i = 0; i < f->nparams; i++) {
        const Type* t = f->param_types[i];
        if (f->param_borrow[i] == BORROW_RW || !t
                || (t->kind != TY_ARRAY && !scalar_element(t))) return false;
    }
    return preserves_nodes(a, f->body, depth, budget);
}

static unsigned node_effects(Analysis* a, const Node* n) {
    Operation op = operation(a, n);
    unsigned budget = 4096;
    if (op == UNMODELED && preserves_function(a, call_target(a, n), 0, &budget)) return 0;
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

static void forget_write(Analysis* a, const Node* target) {
    if (variable(target)) {
        Size value = lookup(a->state, target);
        if (value.bound || value.iterations) store(a, target, (Size){.kind = value.kind});
    } else if (target && target->kind == ND_INDEX && target->type && target->type->kind == TY_ARRAY) {
        invalidate(a, 1u << ARRAY, false, false);
    } else if (target && target->kind != ND_INDEX) {
        invalidate(a, AGGREGATES, true, target->kind != ND_MEMBER);
    }
}

static unsigned loop_effects(Analysis* a, const Node* list) {
    unsigned effects = 0;
    for (const Node* n = list; n; n = n->next) {
        if (ignored_debug(n)) continue;
        if (n->kind == ND_ASSIGN || n->kind == ND_APPEND) {
            forget_write(a, n->left_child);
            if (n->kind == ND_APPEND || (n->left_child && n->left_child->kind == ND_INDEX
                    && n->left_child->type && n->left_child->type->kind == TY_ARRAY)) effects |= 1u << ARRAY;
            if (rw_slot(a, n->left_child) ||
                    (!variable(n->left_child) && n->left_child && n->left_child->kind != ND_INDEX)) {
                effects |= AGGREGATES;
            }
        } else if (is_call(n)) {
            Operation op = operation(a, n);
            unsigned call_changes = node_effects(a, n);
            effects |= call_changes;
            if ((n->kind == ND_MCALL || n->kind == ND_MEMBER)
                    && (op == EMPTY || op == DSU_NEW || op == RANGE_NEW || op == STRING_NEW)) {
                effects |= AGGREGATES;
            }
            if ((may_call_user(op) && call_changes) || (a->custom_putchar && prints(op))) {
                invalidate(a, AGGREGATES, true, a->address_taken);
                effects |= AGGREGATES;
            }
        } else if (n->kind == ND_UNARY && n->op.unop == OP_ADDR) {
            forget_write(a, n->left_child);
            a->address_taken = true;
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
static Estimate analyze_call(Analysis* a, const Node* n, Function* fn, Size* args, int argc, Size receiver, bool method);

static const Bound* volume(Analysis* a, const Type* type, Size size) {
    if (!type || type->kind != TY_ARRAY) return scalar_element(type) ? &one : NULL;
    if (!size.bound) return NULL;
    if (size.bound == &zero) return &one;
    const Bound* child = scalar_element(type->elem) ? &one
        : size.element ? volume(a, type->elem, *size.element) : NULL;
    return combine(a, PRODUCT, size.bound, child);
}

static const Bound* check_drops(Analysis* a, const Node* n, const DropVar* drops) {
    const Bound* cost = &one;
    for (const DropVar* d = drops; d; d = d->next) {
        if (copy_depth(d->type) > 0) {
            const Bound* b = volume(a, d->type, local(a->state, d->offset));
            cost = combine(a, SUM, cost, require_size(a, n, b, "入れ子の配列の解放量が不明"));
        }
    }
    return cost;
}

static Estimate estimate_list(Analysis* a, const Node* n) {
    Estimate result = {&zero, {0}};
    for (; n; n = n->next) {
        Estimate item = estimate(a, n);
        result.cost = combine(a, SUM, result.cost, item.cost);
        result.size = item.size;
        result.stops = item.stops;
        if (item.stops) break;
    }
    return result;
}

static const Bound* copy_cost(Analysis* a, const Node* n, const Type* type, Size size,
        const char* detail) {
    const Bound* total = volume(a, type, size);
    const Bound* b = require_size(a, n, total, "コピーする値のディープコピー量が不明");
    if (total) note(a, n, format(a, "%s O(%s)", detail, b == &zero ? "1" : b->text));
    return b;
}

static Size range_size(Analysis* a, Size lo, Size hi, Size inclusive) {
    Size range = {.kind = RANGE, .bound = combine(a, MAXIMUM, lo.bound, hi.bound)};
    range.iterations = range.bound;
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

static Estimate estimate_call(Analysis* a, const Node* n) {
    if (ignored_debug(n)) return (Estimate){&one, {0}};

    Operation op = operation(a, n);
    const Function* f = call_target(a, n);
    bool method = n->kind == ND_MCALL || n->kind == ND_MEMBER;
    bool ctor = n->kind == ND_FUNCALL && n->klass && f && f->klass
        && named(f->name, f->len, "__init__");
    Estimate receiver = estimate(a, method || n->kind == ND_VCALL ? n->left_child : NULL);
    const Bound* cost = receiver.cost;
    Size args[6] = {0};
    unsigned receiver_epoch = a->mutation_epoch;
    unsigned arg_epochs[6] = {0};
    int argc = 0;
    for (const Node* p = n->args; p; p = p->next) {
        Estimate arg = estimate(a, p);
        cost = combine(a, SUM, cost, arg.cost);
        if (argc < 6) {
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
            if (f->param_types[i] && f->param_types[i]->kind == TY_TUPLE) {
                unknown(a, n, "タプル引数の受け渡し");
            }
            if (!f->param_types[i] || f->param_types[i]->kind != TY_ARRAY || f->param_borrow[i]) continue;
            if (f->implicit_ro_params & (1u << i)) {
                note(a, n, format(a, "引数%dの入口コピー省略（証明済み暗黙 ro）", i + 1));
            } else {
                const Bound* copy = copy_cost(a, n, f->param_types[i], args[i - (int)has_receiver],
                        "呼び出し先の入口コピー");
                cost = combine(a, SUM, cost, copy);
            }
        }
    }

    switch (op) {
        case UNIT: break;
        case LENGTH: result.bound = size; break;
        case LINEAR: case ARRAY_RESULT: case PRINT_ARRAY: case PRINT_STRING: case STRING_NEW:
            if (op == ARRAY_RESULT || op == STRING_NEW) result.bound = size;
            work = require_size(a, n, size, op == PRINT_STRING
                    ? "出力する文字列のバイト数が不明" : "操作対象の要素数が不明");
            break;
        case CONCAT:
            result.bound = combine(a, SUM, size, args[0].bound);
            work = require_size(a, n, result.bound, "連結する配列の長さが不明");
            break;
        case REPEAT:
            result.bound = combine(a, PRODUCT, size, args[0].bound);
            // The general prelude loop can still visit n iterations for a
            // nonempty receiver whose length is bounded by a constant.
            work = require_size(a, n, result.bound, "配列の繰り返し後の長さが不明");
            break;
        case SLICE:
            result.bound = size; // normalized slice length is at most the source length
            work = require_size(a, n, size, "スライス元の配列の長さが不明");
            break;
        case SORT: case SORT_COPY:
            work = require_size(a, n, combine(a, PRODUCT, size, logarithm(a, size)), "ソートする配列の長さが不明");
            if (op == SORT_COPY) {
                result.bound = size;
                work = combine(a, SUM, work, copy_cost(a, n, n->type, first, "sorted 内の配列コピー"));
            }
            break;
        case SORT_CALLBACK: case SORT_KEY:
            {
                const Bound* comparisons = combine(a, PRODUCT, size, logarithm(a, size));
                work = require_size(a, n, comparisons, "ソートする配列の長さが不明");
                conditional_cost(a, n, "ソート", "条件付き最悪", comparisons,
                        "比較またはキー計算 O(1)");
            }
            unknown(a, n, "比較関数またはキー関数の費用");
            result.bound = size;
            break;
        case READ_INT: case READ_ARRAY: {
            const Bound* bytes = atom(a, "B(stdin)");
            note(a, NULL, "B(stdin) = 標準入力全体のバイト数（初回バッファ読み込みを含む）");
            work = bytes;
            if (op == READ_INT) {
                const char* name = format(a, "in@%u", ++a->input_count);
                result.bound = atom(a, name);
                note(a, n, format(a, "%s = この読み取り位置で得る整数の絶対値の上限", name));
            } else {
                result.bound = size;
                work = combine(a, SUM, work, require_size(a, n, size, "読み込む要素数が不明"));
            }
            break;
        }
        case PRINT_INT:
            // A fixed-width integer has at most 20 output bytes plus delimiters.
            break;
        case TO_STRING: result = (Size){.kind = STRING, .bound = &one}; break;
        case RANGE_NEW: result = range_size(a, args[0], args[1], args[2]); break;
        case SIZE_PRESERVING: result = first; break;
        case EMPTY:
            if (ctor) result.bound = &zero;
            else unknown(a, n, "初期化メソッドの直接呼び出し後のサイズ");
            break;
        case HEAP_PUSH:
            work = require_size(a, n, size, "push 前の Heap の要素数が不明");
            conditional_cost(a, n, "Heap.push", "償却", logarithm(a, size),
                    "空からの操作列、要素比較 O(1)");
            break;
        case HEAP_POP:
            work = require_size(a, n, logarithm(a, size), "pop 前の Heap の要素数が不明");
            break;
        case DICT_SEARCH: case DICT_INSERT: case DICT_LOOKUP:
            if (op == DICT_SEARCH) {
                work = require_size(a, n, size, "検索する Dict の登録数が不明");
                conditional_cost(a, n, "Dict.has", "期待", &one, "キーのハッシュが十分に分散");
            } else {
                work = require_size(a, n, combine(a, PRODUCT, size, size), "挿入前の Dict の登録数が不明");
                conditional_cost(a, n, "Dict の挿入", "期待償却", &one,
                        "空からの操作列、ハッシュが十分に分散し factory O(1)");
                if (op == DICT_LOOKUP) unknown(a, n, "欠損キーの factory の費用");
            }
            break;
        case TREE_NEW: case TREE_LOG:
            work = require_size(a, n, op == TREE_NEW ? size : logarithm(a, size), "木の論理サイズが不明");
            if (op == TREE_NEW && ctor) result.bound = size;
            if (op == TREE_LOG || args[0].kind == ARRAY) {
                conditional_cost(a, n, "区間木", "条件付き最悪", work, "結合・作用・合成 O(1)");
                unknown(a, n, "区間木の結合・作用・合成の費用");
            }
            break;
        case DSU_NEW:
            work = require_size(a, n, size, "DSU の要素数が不明");
            if (ctor) result.bound = size;
            break;
        case DSU_LOG:
            work = require_size(a, n, logarithm(a, size), "DSU の要素数が不明");
            conditional_cost(a, n, "DSU", "償却", size ? atom(a, format(a, "α(%s)", size->text)) : NULL,
                    "初期化からのサイズ併合と経路半減の操作列");
            break;
        case UNMODELED:
            if (n == a->recursive_call) break;
            if (f && !f->from_prelude) {
                Estimate callee = analyze_call(a, n, (Function*)f, args, argc, receiver.size, has_receiver);
                work = callee.cost;
                if (!ctor) result = callee.size;
            } else if (f) unknown(a, n, format(a, "呼び出し先 %.*s の本体費（未対応の prelude 操作）", f->len, f->name));
            else if (n->name) unknown(a, n, format(a, "外部呼び出し %.*s または組み込み操作の費用",
                        n->len, n->name));
            else unknown(a, n, "呼び出し先または組み込み操作の費用");
            break;
    }
    unsigned effects = node_effects(a, n);
    if (a->custom_putchar && prints(op)) {
        unknown(a, n, "利用者定義 putchar の呼び出し費");
        effects = AGGREGATES;
    }
    if (effects) invalidate(a, effects, effects == AGGREGATES,
            effects == AGGREGATES && a->address_taken);
    if (op == HEAP_PUSH && variable(n->left_child)) {
        first.bound = combine(a, SUM, size, &one);
        store(a, n->left_child, first);
    }
    if (op == DICT_INSERT && variable(n->left_child)) {
        first.bound = combine(a, SUM, size, &one);
        store(a, n->left_child, first);
    }
    if ((op == EMPTY || op == DSU_NEW || op == RANGE_NEW || op == STRING_NEW) && method) {
        invalidate(a, AGGREGATES, false, false);
    }
    return (Estimate){combine(a, SUM, cost, work), result};
}

/* Proofs deliberately accept a small syntactic subset. Any alias, hidden
 * write, skipped update, or unproved cycle keeps the unknown diagnostic. */
static bool stable_counter(Analysis* a, const Node* list, const Node* key,
        const Node* allowed_write, const Node* allowed_call) {
    for (const Node* n = list; n; n = n->next) {
        if (!modeled_node(n->kind) || n->kind == ND_GVAR || n->kind == ND_CAPVAR
                || n->kind == ND_CONTINUE
                || (n->kind == ND_UNARY && n->op.unop == OP_ADDR)) return false;
        if ((n->kind == ND_ASSIGN || n->kind == ND_APPEND) && n != allowed_write
                && variable(n->left_child) && same_slot(n->left_child, key)) return false;
        if (is_call(n) && n != allowed_call && may_call_user(operation(a, n))) return false;
        const Node* children[] = {n->left_child, n->right_child, n->cond, n->then,
            n->els, n->body, n->init, n->inc,
            n->args == n->right_child ? NULL : n->args, n->named_args};
        for (size_t i = 0; i < sizeof(children) / sizeof(*children); i++) {
            if (!stable_counter(a, children[i], key, allowed_write, allowed_call)) return false;
        }
    }
    return true;
}

static const Node* statements(const Node* n) {
    return n && n->kind == ND_BLOCK ? n->body : n;
}

static bool decreasing(const Node* expr, const Node* key, bool* logarithmic) {
    if (!expr || expr->kind != ND_BINOP || !variable(expr->left_child)
            || !same_slot(expr->left_child, key) || !expr->right_child
            || expr->right_child->kind != ND_NUM) return false;
    long step = expr->right_child->val;
    *logarithmic = expr->op.binop == OP_DIV && step >= 2;
    return *logarithmic || (expr->op.binop == OP_SUB && step > 0);
}

static const Bound* while_count(Analysis* a, const Node* n, const Node** counter) {
    const Node* c = n->cond;
    if (!c || c->kind != ND_BINOP || (c->op.binop != OP_LT && c->op.binop != OP_LE)
            || !c->left_child || c->left_child->kind != ND_NUM
            || !c->right_child || c->right_child->kind != ND_LVAR) return NULL;
    // c < i, or c <= i with c >= 1: the update starts strictly positive.
    if (c->left_child->val < (c->op.binop == OP_LE ? 1 : 0)) return NULL;
    const Node* key = c->right_child;
    const Node* last = statements(n->then);
    if (!last) return NULL;
    while (last->next) last = last->next;
    bool log = false;
    if (last->kind != ND_ASSIGN || !variable(last->left_child)
            || !same_slot(last->left_child, key) || !decreasing(last->right_child, key, &log)
            || !stable_counter(a, n->then, key, last, NULL)
            || a->address_taken || rw_slot(a, key)) return NULL;
    *counter = key;
    const Bound* b = lookup(a->state, key).bound;
    return log ? logarithm(a, b) : b;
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
    if (!stable_counter(a, body, &key, NULL, call)) return;
    a->recursive_call = call;
    const Bound* b = lookup(a->state, &key).bound;
    a->recursive_count = log ? logarithm(a, b) : b == &zero ? &one : b;
    note(a, call, format(a, "減少引数で再帰段数 O(%s)", a->recursive_count ? a->recursive_count->text : "不明"));
}

static Estimate estimate_loop(Analysis* a, const Node* n) {
    const Node* counter = NULL;
    const Bound* proven = !n->complexity_iter_off ? while_count(a, n, &counter) : NULL;
    Size counter_size = counter ? lookup(a->state, counter) : (Size){0};
    Size iter = local(a->state, n->complexity_iter_off);
    const Bound* count = iter.kind == RANGE ? iter.iterations : iter.bound;
    if (!n->complexity_iter_off) count = proven;
    if (!n->complexity_array_loop && iter.exact && iter.number <= 0) count = &zero;
    if (count == &zero) {
        note(a, n, "反復上限 0 回");
        return (Estimate){estimate(a, n->cond).cost, {0}};
    }

    // Loop-carried assignments lose their entry bound. Preserve the
    // separately captured trip count and the magnitude of a range cursor.
    unsigned effects = loop_effects(a, n->cond);
    effects |= loop_effects(a, n->then);
    invalidate(a, effects, false, false);
    if (n->complexity_live_length && (effects & (1u << ARRAY))) count = NULL;
    const Binding* exit = a->state;
    if (n->complexity_cursor_off) {
        Node cursor = {.kind = ND_LVAR, .offset = n->complexity_cursor_off};
        // Even after the synthesized increment, |cursor| <= max(|ends|)+1.
        store(a, &cursor, (Size){.bound = combine(a, SUM, iter.bound, &one)});
    }
    if (counter) store(a, counter, counter_size);
    Estimate condition = estimate(a, n->cond);
    Estimate body = estimate_list(a, n->then);
    a->state = exit;
    const Bound* iteration = combine(a, SUM, condition.cost, body.cost);
    if (!count) {
        unknown(a, n, n->complexity_live_length && (effects & (1u << ARRAY))
                ? "配列の長さが反復中に変わり得る"
                : n->complexity_iter_off ? "for の反復対象のサイズが不明" : "while の反復上限が不明");
        note(a, n, format(a, "ループ1回の既知部分 O(%s)", iteration->text));
        return (Estimate){condition.cost, {0}};
    }
    return (Estimate){combine(a, SUM, condition.cost, combine(a, PRODUCT, count, iteration)), {0}};
}

static Estimate estimate_branch(Analysis* a, const Node* n) {
    Estimate condition = estimate(a, n->cond);
    const Binding* before = a->state;
    Estimate lhs = estimate_list(a, n->then);
    const Binding* left = a->state;
    a->state = before;
    Estimate rhs = estimate_list(a, n->els);
    if (rhs.stops) a->state = left;
    else if (!lhs.stops) join_states(a, before, left, a->state);
    return (Estimate){combine(a, SUM, condition.cost, combine(a, MAXIMUM, lhs.cost, rhs.cost)),
        join_size(a, lhs.size, rhs.size), lhs.stops && rhs.stops};
}

static Size binary_size(Analysis* a, BinOp op, Size x, Size y) {
    const Bound* b;
    switch (op) {
        case OP_EQ: case OP_NE: case OP_LT: case OP_LE: case OP_AND: case OP_OR:
            return (Size){.bound = &one};
        case OP_ADD: case OP_SUB:
            b = combine(a, SUM, x.bound, y.bound);
            break;
        case OP_MUL:
            b = combine(a, PRODUCT, x.bound, y.bound);
            break;
        case OP_DIV: case OP_SHR:
            b = x.bound;
            break;
        case OP_MOD:
            b = y.bound ? y.bound : x.bound;
            break;
        default: b = NULL; break;
    }
    return (Size){.bound = b};
}

static Estimate estimate_node(Analysis* a, const Node* n) {
    Estimate unit = {&one, {0}};
    if (!n) return (Estimate){&zero, {0}};
    if (is_call(n)) return estimate_call(a, n);
    switch (n->kind) {
        case ND_NUM: case ND_BOOL: case ND_INFLIT:
            return (Estimate){&one, constant(n->val)};
        case ND_LVAR: case ND_GVAR:
            return (Estimate){&one, lookup(a->state, n)};
        case ND_CAPVAR: case ND_FUNCREF:
            return unit;
        case ND_LAMBDA:
            for (const Capture* c = n->captures; c; c = c->next) {
                if (!c->type) continue;
                if (c->type->kind == TY_ARRAY) {
                    Size size = c->src_is_env ? (Size){0} : local(a->state, c->src_offset);
                    const Bound* copy = copy_cost(a, n, c->type, size, "捕捉の値コピー");
                    unit.cost = combine(a, SUM, unit.cost, copy);
                } else if (c->type->kind == TY_TUPLE) {
                    unknown(a, n, "タプルの捕捉コピー");
                }
            }
            return unit;
        case ND_BREAK: case ND_CONTINUE:
            unit.stops = true;
            return unit;
        case ND_BLOCK: {
            Estimate block = estimate_list(a, n->body);
            if (!n->comp_block) block.size = (Size){0};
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
            return (Estimate){combine(a, SUM, lhs.cost, rhs.cost),
                binary_size(a, n->op.binop, lhs.size, rhs.size)};
        }
        case ND_POW: case ND_SATOP: case ND_INDEX: case ND_TINDEX: {
            Estimate lhs = estimate(a, n->left_child);
            unsigned epoch = a->mutation_epoch;
            Estimate rhs = estimate(a, n->right_child);
            return (Estimate){combine(a, SUM, &one, combine(a, SUM, lhs.cost, rhs.cost)),
                n->kind == ND_INDEX && a->mutation_epoch == epoch && lhs.size.element
                    ? *lhs.size.element : (Size){0}};
        }
        case ND_MINMAX: {
            Estimate args = estimate_list(a, n->args);
            args.size = (Size){0};
            return args;
        }
        case ND_LEN: {
            Estimate target = estimate(a, n->left_child);
            return (Estimate){target.cost, {.bound = target.size.bound}};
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
                child.size = (Size){.bound = &one};
            } else {
                child.size.exact = false;
            }
            return child;
        }
        case ND_MEMBER: {
            Estimate recv = estimate(a, n->left_child);
            return (Estimate){recv.cost, {.kind = size_kind(n->type)}};
        }
        case ND_ASSIGN: {
            const Node* target = n->left_child;
            Estimate value = estimate(a, n->right_child);
            Estimate addr = estimate(a, target);
            if (n->drop_old && n->drop_depth > 1) {
                addr.cost = combine(a, SUM, addr.cost, require_size(a, n,
                    volume(a, target->type, addr.size), "入れ子の値の解放量が不明"));
            }
            if (variable(target) && !n->multi_free) {
                if (rw_slot(a, target)) invalidate(a, 1u << ARRAY, false, false);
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
            } else if (target && !variable(target)) {
                forget_write(a, target);
            }
            return (Estimate){combine(a, SUM, addr.cost, value.cost), value.size};
        }
        case ND_ARRAY: {
            Estimate items = {&one, {0}};
            Size child = {0};
            bool first = true;
            for (const Node* p = n->body; p; p = p->next) {
                Estimate item = estimate(a, p);
                items.cost = combine(a, SUM, items.cost, item.cost);
                child = first ? item.size : join_size(a, child, item.size);
                first = false;
            }
            items.size = (Size){.kind = ARRAY, .bound = n->body ? &one : &zero,
                .element = save_size(a, child)};
            return items;
        }
        case ND_NEWARRAY: {
            Estimate fill = estimate(a, n->left_child);
            unsigned epoch = a->mutation_epoch;
            Estimate count = estimate(a, n->right_child);
            if (a->mutation_epoch != epoch && fill.size.kind == ARRAY) {
                fill.size = (Size){.kind = ARRAY};
            }
            const Bound* b = require_size(a, n, count.size.bound, "生成する配列の長さが不明");
            const Bound* per = scalar_element(n->type->elem) ? &one
                : require_size(a, n, volume(a, n->type->elem, fill.size), "配列初期値のディープコピー量が不明");
            return (Estimate){combine(a, SUM, combine(a, PRODUCT, b, per), combine(a, SUM, fill.cost, count.cost)),
                {.kind = ARRAY, .bound = count.size.bound, .element = save_size(a, fill.size)}};
        }
        case ND_COPY: {
            Estimate child = estimate(a, n->left_child);
            const Bound* copy = copy_cost(a, n, n->type, child.size, "値コピー");
            child.cost = combine(a, SUM, child.cost, copy);
            return child;
        }
        case ND_APPEND: {
            Estimate target = estimate(a, n->left_child);
            unsigned epoch = a->mutation_epoch;
            Estimate args = estimate_list(a, n->args);
            const Bound* size = a->mutation_epoch == epoch ? target.size.bound : NULL;
            if (variable(n->left_child)) size = lookup(a->state, n->left_child).bound;
            if (!flat_array(n->left_child->type)) {
                unknown(a, n, "一次元の固定サイズ要素以外の append");
                size = NULL;
            }
            const Bound* work = require_size(a, n, size, "append 前の配列の長さが不明");
            conditional_cost(a, n, "append", "償却", &one, "空からの追加列、固定サイズ要素");
            invalidate(a, 1u << ARRAY, false, false);
            store(a, n->left_child, (Size){.kind = ARRAY, .bound = combine(a, SUM, size, &one)});
            return (Estimate){combine(a, SUM, work, combine(a, SUM, target.cost, args.cost)), {0}};
        }
        case ND_RANGESUM: {
            Estimate recv = estimate(a, n->left_child);
            if (n->val >= 3) return recv;
            Estimate lo = estimate(a, n->args);
            Estimate hi = estimate(a, n->right_child);
            const Bound* work = require_size(a, n, recv.size.bound, "区間和の配列の長さが不明");
            return (Estimate){combine(a, SUM, work, combine(a, SUM, recv.cost,
                        combine(a, SUM, lo.cost, hi.cost))), {0}};
        }
        case ND_STRLIT:
            return (Estimate){&one, {.kind = STRING, .bound = &one}};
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
    Estimate e = estimate_node(a, n);
    if (n) e.cost = combine(a, SUM, e.cost, check_drops(a, n, n->scope_drops));
    return e;
}

static Size entry_shape(Analysis* a, const Type* t, const char* name) {
    Size s = {.kind = size_kind(t)};
    if (t && t->kind == TY_ARRAY) {
        s.bound = atom(a, format(a, "%s.len", name));
        if (!scalar_element(t->elem)) {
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
            size.bound = atom(a, symbol);
            note(a, &key, format(a, "%s = %s", symbol, meaning));
        }
        if (size.kind == ARRAY) size = entry_shape(a, t, name);
        store(a, &key, size);
        if (!t || (fn->klass && i == 0)) continue;
        if (t->kind == TY_ARRAY) {
            if (fn->implicit_ro_params & (1u << i)) {
                note(a, &key, format(a, "%s: 入口コピー省略（証明済み暗黙 ro）", name));
            } else if (fn->param_borrow[i] != BORROW_NONE) {
                note(a, &key, format(a, "%s: 入口コピーなし（明示 %s）", name,
                        fn->param_borrow[i] == BORROW_RO ? "ro" : "rw"));
            } else {
                const Bound* copy = copy_cost(a, &key, t, size, "入口の値コピー");
                *entry = combine(a, SUM, *entry, copy);
            }
        } else if (t->kind == TY_TUPLE) {
            unknown(a, &key, "タプル引数の受け渡し");
        }
    }
}

static const Bound* analyze_body(Analysis* a, const Bound* entry) {
    prove_recursion(a);
    const Bound* cost = estimate_list(a, a->fn->body).cost;
    cost = combine(a, SUM, cost, check_drops(a, a->fn->body, a->fn->drop_vars));
    cost = combine(a, SUM, entry, cost);
    if (a->recursive_call) {
        cost = combine(a, PRODUCT, require_size(a, a->recursive_call,
            a->recursive_count, "再帰入口の引数サイズが不明"), cost);
    }
    return cost;
}

static Estimate analyze_call(Analysis* a, const Node* n, Function* fn, Size* args,
        int argc, Size receiver, bool method) {
    if (!*a->fuel) {
        unknown(a, n, "関数間解析の作業量上限");
        return (Estimate){&one, {0}};
    }
    --*a->fuel;
    if (!fn->klass && named(fn->name, fn->len, "main")) {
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
        .input_count = a->input_count, .fuel = a->fuel};
    child.note_tail = &child.notes;
    // Global bindings are visible at this call boundary; frame locals are not.
    for (const Binding* b = a->state; b; b = b->next) {
        if (b->key.kind == ND_GVAR) store(&child, &b->key, lookup(a->state, &b->key));
    }
    for (int i = 0; i < fn->nparams; i++) {
        int j = i - (int)method;
        Size size = method && i == 0 ? receiver : j >= 0 && j < argc ? args[j] : (Size){0};
        Node key = {.kind = ND_LVAR, .offset = layout_param_offset(i)};
        store(&child, &key, size);
    }
    const Bound* work = analyze_body(&child, &one);
    a->allocations = child.allocations;
    a->input_count = child.input_count;
    a->unknowns += child.unknowns;
    note(a, n, format(a, "呼び出し先 %.*s の本体: %s O(%s)", fn->len, fn->name,
        child.unknowns ? "既知部分" : "最悪", work->text));
    for (Note* p = child.notes; p; p = p->next) note(a, NULL,
        format(a, "呼び出し先 %.*s の%d行: %s", fn->len, fn->name, p->line, p->text));
    return (Estimate){work, child.has_return ? child.returns : (Size){0}};
}

void report_complexity_to(FILE* out, Function* prog, Function* only) {
    bool custom_putchar = false;
    for (Function* fn = prog; fn; fn = fn->next) {
        if (!fn->from_prelude && !fn->klass && named(fn->name, fn->len, "putchar")) {
            custom_putchar = true;
        }
    }
    fputs("ASM 時間計算量（正常入力・範囲内の演算・メモリ確保成功を仮定。O 記法のサイズと対数は最低1）\n", out);
    for (Function* fn = prog; fn; fn = fn->next) {
        if ((only && fn != only) || fn->from_prelude || named(fn->name, fn->len, "__spell_prelude_init")
                || !fn->body) continue;
        unsigned fuel = 4096;
        Analysis a = {.fn = fn, .program = prog, .custom_putchar = custom_putchar, .fuel = &fuel};
        a.note_tail = &a.notes;
        const Bound* cost = &one;
        if (!fn->klass && named(fn->name, fn->len, "main")) {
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
        if (!fn->klass && named(fn->name, fn->len, "main")) fprintf(out, "トップレベル（実行全体） / ");
        if (fn->klass) fprintf(out, "%.*s.", fn->klass->len, fn->klass->name);
        fprintf(out, "%.*s", fn->len, fn->name);
        if (fn->name_tok) fprintf(out, "（%d行）", fn->name_tok->line);
        if (a.unknowns) fprintf(out, "  全体は未推定 / 既知部分 O(%s)\n", cost->text);
        else fprintf(out, "  最悪 O(%s)\n", cost->text);
        for (Note* p = a.notes; p; p = p->next) {
            if (p->line > 0) fprintf(out, "  %d行 ", p->line);
            else fprintf(out, "  ");
            fprintf(out, "%s\n", p->text);
        }
        while (a.allocations) {
            Allocation* p = a.allocations;
            a.allocations = p->next;
            free(p);
        }
    }
}

void report_complexity(Function* prog) {
    report_complexity_to(stdout, prog, NULL);
}
