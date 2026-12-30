#include "typecheck_internal.h"
#include "parse/parse_internal.h"

// ---- #[property] の検査 ----
//
// `#[property]` を付けたメソッドは括弧を省略して呼べるため、
// self の値を変えないことを保証する。型検査後の本体を辿り、引数
// （self を含む）の先にある記憶域への書き込みを関数ごとに要約して、
// 呼び出し先へ伝える固定点計算をする。流れは見ない（保守的）。
//
// 値の印は引数ごとに3ビット:
//   SAME  引数そのもの
//   BELOW 引数から辿れる先
//   HAS   引数（やその先）を中に持つ新しいオブジェクト
// 引数は32個までなので、3種類を1つの128ビット整数 Val に詰める。
// 書き込みの要約は引数ごとに2種類:
//   w0 引数そのものの記憶域（自分のフィールド、参照渡しの配列の要素）
//   w1 そこから参照で辿れる先
// 作ったばかりのオブジェクト（反復子など）への w0 は引数を変えない

typedef unsigned __int128 Val;

#define NPARAMS MAX_PARAMS
#define SAME(i) ((Val)1 << (i))
#define BELOW(i) ((Val)1 << ((i) + NPARAMS))
#define HAS(i) ((Val)1 << ((i) + 2 * NPARAMS))
#define ALL ((Val)0xffffffffu)
_Static_assert(NPARAMS == 32, "引数の印は32ビットずつ");
typedef struct {
    Val val;               // 値の印
    Node* borrowed;        // ループの要素を借りている対象の場所
    unsigned char addr0;   // アドレスのときの書き込み先
    unsigned char addr1;
} ScanSlot;

typedef struct {
    Function* fn;          // 走査中の本体の関数
    Function* out;         // 要約を書き込む関数（ラムダ内では外側）
    ScanSlot* slots;
    int nslots;
    struct Env* env;       // ラムダの捕捉変数
    bool* changed;
} Scan;

typedef struct Env {
    struct Env* next;
    int offset;
    Val val;
} Env;

static Val walk(Scan* s, Node* n);
static void walk_chain(Scan* s, Node* n);

static bool refy(const Type* t) {
    if (!t) {
        return true;
    }
    switch (t->kind) {
        case TY_CLASS: case TY_FUNC: case TY_UNKNOWN: case TY_VAR: case TY_ADDR: case TY_TUPLE:
            return true;
        case TY_ARRAY:
            return refy(t->elem);
        default:
            return false;
    }
}

// 値の印を、どの引数に関係するかのビットへ畳む
static unsigned params_of(Val v) {
    return (unsigned)((v | (v >> NPARAMS) | (v >> (2 * NPARAMS))) & ALL);
}

static Val as_below(Val v) { return (Val)params_of(v) << NPARAMS; }

static Val as_has(Val v) { return (Val)params_of(v) << (2 * NPARAMS); }

static void merge(Scan* s, unsigned* dst, unsigned bits) {
    if ((*dst | bits) != *dst) {
        *dst |= bits;
        *s->changed = true;
    }
}

static void merge_val(Scan* s, Val* dst, Val bits) {
    if ((*dst | bits) != *dst) {
        *dst |= bits;
        *s->changed = true;
    }
}

static ScanSlot* slot_of(Scan* s, int offset) {
    int i = layout_frame_slot_index(offset);
    return &s->slots[i >= 0 && i < s->nslots ? i : 0];
}

static ScanSlot* alloc_slots(int nslots) {
    ScanSlot* slots = calloc(nslots, sizeof(*slots));
    if (!slots) {
        error_internal("property 検査のスロット表用のメモリを確保できませんでした");
    }
    return slots;
}

static int param_of(Scan* s, Node* var) {
    if (var->kind != ND_LVAR) {
        return -1;
    }
    int i = layout_param_index(var->offset);
    return i >= 0 && i < s->fn->nparams && i < NPARAMS ? i : -1;
}

// 呼び出し元の変数がそのまま見える引数（配列の self と rw）
static bool by_ref_param(Scan* s, int i) {
    if (s->fn->param_borrow[i] == BORROW_RW) {
        return true;
    }
    return i == 0 && s->fn->klass && !s->fn->is_lambda
        && s->fn->param_types[0] && s->fn->param_types[0]->kind == TY_ARRAY;
}

// オブジェクト（値の印 v）のフィールドを書き換える
static void write_object(Scan* s, Val v) {
    merge(s, &s->out->prop_w0, (unsigned)(v & ALL));
    merge(s, &s->out->prop_w1, (unsigned)((v >> NPARAMS) & ALL));
}

// 値の印 v の先にある何かを書き換える
static void write_deep(Scan* s, Val v) {
    merge(s, &s->out->prop_w1, params_of(v));
}

// 場所 place の記憶域への書き込み。配列は値なので、添字の書き込みは
// 基底の場所の書き込みになる。stored は格納する値の印
static void write_place(Scan* s, Node* place, Val stored) {
    // 別名をたどる回数の上限（スロットの再利用で輪になっても止める）
    static int depth;
    if (!place || depth > 32) {
        return;
    }
    switch (place->kind) {
        case ND_LVAR: {
            int i = param_of(s, place);
            if (i >= 0 && by_ref_param(s, i)) {
                merge(s, &s->out->prop_w0, 1u << i);
            }
            merge_val(s, &slot_of(s, place->offset)->val, stored);
            return;
        }
        case ND_CAPVAR:
            for (Env* e = s->env; e; e = e->next) {
                if (e->offset == place->offset) {
                    write_deep(s, e->val);
                }
            }
            return;
        case ND_MEMBER:
            if (!place->func) {
                write_object(s, walk(s, place->left_child));
            }
            return;
        case ND_INDEX: {
            walk(s, place->right_child);
            Node* root = place->left_child;
            while (root->kind == ND_INDEX) {
                root = root->left_child;
            }
            // 借りている要素の中への書き込みは、反復の対象へ届く
            if (root->kind == ND_LVAR) {
                Node* source = slot_of(s, root->offset)->borrowed;
                if (source) {
                    depth++;
                    write_place(s, source, stored);
                    depth--;
                }
            }
            Type* base = place->left_child->type;
            if (base && base->kind == TY_ARRAY) {
                write_place(s, place->left_child, stored);
            } else {
                write_object(s, walk(s, place->left_child));
            }
            return;
        }
        case ND_UNARY:
            if (place->op.unop == OP_DEREF) {
                Node* p = place->left_child;
                if (p->kind == ND_LVAR) {
                    int i = param_of(s, p);
                    if (i >= 0 && by_ref_param(s, i)) {
                        merge(s, &s->out->prop_w0, 1u << i);
                    }
                    ScanSlot* slot = slot_of(s, p->offset);
                    merge(s, &s->out->prop_w0, slot->addr0);
                    merge(s, &s->out->prop_w1, slot->addr1);
                } else {
                    write_deep(s, walk(s, p));
                }
                return;
            }
            walk(s, place);
            return;
        default:
            walk(s, place);
            return;
    }
}

// 呼び出し先の戻り値の印を、実引数の印へ置き換える
static Val substitute(Val ret, const Val* args) {
    Val v = 0;
    for (int i = 0; i < NPARAMS; i++) {
        if (ret & SAME(i)) v |= args[i];
        if (ret & BELOW(i)) v |= as_below(args[i]);
        if (ret & HAS(i)) v |= as_has(args[i]);
    }
    return v;
}

// 呼び出し先が分からない。関係する引数はすべて書き換わりうる
static Val call_unknown(Scan* s, Node* first, Node* args) {
    Val v = walk(s, first);
    for (Node* a = args; a; a = a->next) {
        v |= walk(s, a);
    }
    write_deep(s, v);
    return v;
}

static Val call(Scan* s, Node* n, Function* callee, Node* recv) {
    if (!callee || !callee->body) {
        Val v = walk(s, recv);
        for (Node* a = n->args; a; a = a->next) {
            v |= walk(s, a);
        }
        return refy(n->type) ? v : 0;
    }
    bool ctor = n->kind == ND_FUNCALL && n->klass;
    Node* actual[NPARAMS] = {0};
    int k = 0;
    if (recv) {
        actual[k++] = recv;
    } else if (ctor) {
        k++;
    }
    for (Node* a = n->args; a && k < NPARAMS; a = a->next) {
        actual[k++] = a;
    }
    Val vals[NPARAMS] = {0};
    for (int i = 0; i < NPARAMS; i++) {
        if (actual[i]) {
            vals[i] = walk(s, actual[i]);
        }
    }
    for (int i = 0; i < NPARAMS; i++) {
        if (!actual[i]) {
            continue;
        }
        if (callee->prop_w0 & (1u << i)) {
            Node* a = actual[i];
            if (a->kind == ND_UNARY && a->op.unop == OP_ADDR) {
                a = a->left_child;
            }
            if (a->type && a->type->kind == TY_CLASS) {
                write_object(s, vals[i]);
            } else {
                write_place(s, a, 0);
            }
        }
        if (callee->prop_w1 & (1u << i)) {
            write_deep(s, vals[i]);
        }
        // 呼び出し先が引数の関数値へ渡す場合は、渡した関数の要約を見る
        if ((callee->prop_v & (1u << i)) && params_of(vals[i])) {
            for (int j = 0; j < NPARAMS; j++) {
                Node* f = actual[j];
                if (!f || !f->type || f->type->kind != TY_FUNC) {
                    continue;
                }
                if ((f->kind == ND_LAMBDA || f->kind == ND_FUNCREF) && f->func) {
                    if (f->func->prop_w0 | f->func->prop_w1) {
                        write_deep(s, vals[i]);
                    }
                } else if (param_of(s, f) >= 0) {
                    merge(s, &s->out->prop_v, params_of(vals[i]));
                } else {
                    write_deep(s, vals[i]);
                }
            }
        }
    }
    Val ret = 0;
    if (ctor) {
        for (int i = 1; i < NPARAMS; i++) {
            ret |= as_has(vals[i]);
        }
    } else {
        ret = substitute(callee->prop_ret, vals);
    }
    return refy(n->type) ? ret : 0;
}

static Val walk_lambda(Scan* s, Node* n) {
    Function* lam = n->func;
    if (!lam) {
        return 0;
    }
    Env* env = NULL;
    Val all = 0;
    for (Capture* c = n->captures; c; c = c->next) {
        Val v = 0;
        if (c->src_is_env) {
            for (Env* e = s->env; e; e = e->next) {
                if (c->src_cap && e->offset == c->src_cap->env_offset) {
                    v = e->val;
                }
            }
        } else {
            v = slot_of(s, c->src_offset)->val;
        }
        Env* e = calloc(1, sizeof(Env));
        e->offset = c->env_offset;
        e->val = v;
        e->next = env;
        env = e;
        all |= v;
    }
    Scan inner = *s;
    inner.fn = lam;
    inner.nslots = layout_frame_slot_index(lam->stack_size) + 1;
    inner.slots = alloc_slots(inner.nslots);
    inner.env = env;
    // ラムダ自身の引数の印は持たない。捕捉した値への書き込みだけを
    // 外側の要約へ足す
    bool inner_changed = true;
    bool* outer_changed = s->changed;
    inner.changed = &inner_changed;
    unsigned before0 = s->out->prop_w0, before1 = s->out->prop_w1, before_v = s->out->prop_v;
    while (inner_changed) {
        inner_changed = false;
        walk_chain(&inner, lam->body);
    }
    if (before0 != s->out->prop_w0 || before1 != s->out->prop_w1 || before_v != s->out->prop_v) {
        *outer_changed = true;
    }
    free(inner.slots);
    while (env) {
        Env* next = env->next;
        free(env);
        env = next;
    }
    return as_has(all);
}

static void walk_chain(Scan* s, Node* n) {
    for (; n; n = n->next) {
        walk(s, n);
    }
}

// 式の値の印を返し、途中の書き込みを要約へ足す
static Val walk(Scan* s, Node* n) {
    if (!n) {
        return 0;
    }
    switch (n->kind) {
        case ND_LVAR:
            return refy(n->type) ? slot_of(s, n->offset)->val : 0;
        case ND_CAPVAR:
            for (Env* e = s->env; e; e = e->next) {
                if (e->offset == n->offset) {
                    return refy(n->type) ? e->val : 0;
                }
            }
            return 0;
        case ND_MEMBER: {
            if (n->func) {
                return call(s, n, n->func, n->left_child);
            }
            Val v = walk(s, n->left_child);
            if (!refy(n->type)) {
                return 0;
            }
            return as_below(v) | (v >> (2 * NPARAMS) & ALL);
        }
        case ND_INDEX: {
            Val v = walk(s, n->left_child);
            walk(s, n->right_child);
            return refy(n->type) ? as_below(v) : 0;
        }
        case ND_ASSIGN: {
            Node* lhs = n->left_child;
            Node* rhs = n->right_child;
            Val v = walk(s, rhs);
            // 利用者の配列の束縛は ND_COPY で包まれる。包まれていない
            // 場所の代入は、ループなどが合成した別名
            if (lhs->kind == ND_LVAR && rhs && is_place_expr(rhs)
                    && rhs->type && rhs->type->kind == TY_ARRAY
                    && place_root(rhs) != lhs) {
                Node* root = place_root(rhs);
                if (root->kind != ND_LVAR || root->offset != lhs->offset) {
                    slot_of(s, lhs->offset)->borrowed = rhs;
                }
            }
            if (lhs->kind == ND_LVAR && rhs && rhs->kind == ND_UNARY && rhs->op.unop == OP_ADDR) {
                // 書き込み先のアドレス。後で *p = ... されたときに使う
                Function probe = {0};
                Scan p = *s;
                p.out = &probe;
                bool ignored = false;
                p.changed = &ignored;
                write_place(&p, rhs->left_child, 0);
                ScanSlot* slot = slot_of(s, lhs->offset);
                if ((slot->addr0 | probe.prop_w0) != slot->addr0
                        || (slot->addr1 | probe.prop_w1) != slot->addr1) {
                    slot->addr0 |= probe.prop_w0;
                    slot->addr1 |= probe.prop_w1;
                    *s->changed = true;
                }
            }
            if (lhs->kind == ND_TGROUP) {
                for (Node* t = lhs->body; t; t = t->next) {
                    write_place(s, t, v);
                }
            } else {
                write_place(s, lhs, v);
            }
            return v;
        }
        case ND_EXCHANGE_SLOTS: {
            Val a = walk(s, n->left_child);
            Val b = walk(s, n->right_child);
            write_place(s, n->left_child, b);
            write_place(s, n->right_child, a);
            walk_chain(s, n->body);
            return 0;
        }
        case ND_APPEND: {
            Val v = 0;
            for (Node* a = n->args; a; a = a->next) {
                v |= walk(s, a);
            }
            write_place(s, n->left_child, v);
            return 0;
        }
        case ND_FUNCALL:
            return call(s, n, n->func, NULL);
        case ND_MCALL:
            if (!n->func) {
                return call_unknown(s, n->left_child, n->args);
            }
            return call(s, n, n->func, n->left_child);
        case ND_VCALL: {
            if (n->vcall_target) {
                walk(s, n->left_child);
                return call(s, n, n->vcall_target, NULL);
            }
            if (n->left_child && param_of(s, n->left_child) >= 0) {
                Val v = 0;
                for (Node* a = n->args; a; a = a->next) {
                    v |= walk(s, a);
                }
                merge(s, &s->out->prop_v, params_of(v));
                return refy(n->type) ? v : 0;
            }
            Val v = call_unknown(s, n->left_child, n->args);
            return refy(n->type) ? v : 0;
        }
        case ND_LAMBDA:
            return walk_lambda(s, n);
        case ND_RETURN: {
            Val v = walk(s, n->left_child);
            if (s->fn == s->out) {
                merge_val(s, &s->out->prop_ret, v);
            }
            return 0;
        }
        case ND_FOR: {
            walk(s, n->init);
            Node* source = n->init && n->init->kind == ND_ASSIGN ? n->init->right_child : n->init;
            Val v = as_below(walk(s, source));
            Node* var = n->left_child;
            if (var && var->kind == ND_LVAR && refy(var->type)) {
                merge_val(s, &slot_of(s, var->offset)->val, v);
            }
            walk(s, n->unpack_stmt);
            walk(s, n->cond);
            walk(s, n->inc);
            walk_chain(s, n->body);
            walk_chain(s, n->then);
            walk(s, n->els);
            return 0;
        }
        default: {
            Val v = walk(s, n->left_child);
            v |= walk(s, n->right_child);
            walk(s, n->cond);
            v |= walk(s, n->then);
            v |= walk(s, n->els);
            walk(s, n->init);
            walk(s, n->inc);
            for (Node* c = n->body; c; c = c->next) {
                // ブロックとリテラルは要素の印を引き継ぐ
                v |= walk(s, c);
            }
            for (Node* a = n->args; a; a = a->next) {
                v |= walk(s, a);
            }
            return refy(n->type) ? v : 0;
        }
    }
}

// fn の要約を更新し、要約が変わったら真を返す
static bool summarize(Function* fn, ScanSlot* slots) {
    unsigned before0 = fn->prop_w0, before1 = fn->prop_w1, before_v = fn->prop_v;
    Val before_ret = fn->prop_ret;
    bool changed = true;
    int nslots = layout_frame_slot_index(fn->stack_size) + 1;
    memset(slots, 0, nslots * sizeof(*slots));
    Scan s = {0};
    s.fn = fn;
    s.out = fn;
    s.slots = slots;
    s.nslots = nslots;
    s.changed = &changed;
    for (int i = 0; i < fn->nparams && i < NPARAMS; i++) {
        slot_of(&s, layout_param_offset(i))->val = SAME(i);
    }
    while (changed) {
        changed = false;
        walk_chain(&s, fn->body);
    }
    return before0 != fn->prop_w0 || before1 != fn->prop_w1
        || before_v != fn->prop_v || before_ret != fn->prop_ret;
}

// 全関数の書き込みの要約を固定点で求める
static void summarize_all(Function* prog) {
    int max_stack_size = 0;
    for (Function* fn = prog; fn; fn = fn->next) {
        fn->prop_w0 = fn->prop_w1 = fn->prop_v = 0;
        fn->prop_ret = 0;
        if (fn->stack_size > max_stack_size && fn_body_checked(fn)) {
            max_stack_size = fn->stack_size;
        }
    }
    ScanSlot* slots = alloc_slots(layout_frame_slot_index(max_stack_size) + 1);
    bool changed = true;
    while (changed) {
        changed = false;
        for (Function* fn = prog; fn; fn = fn->next) {
            if (fn_body_checked(fn) && summarize(fn, slots)) {
                changed = true;
            }
        }
    }
    free(slots);
}

// prelude のコンテナが要素の比較とハッシュに呼ぶ、利用者の素の self のメソッド
static bool is_user_key_method(const Function* fn) {
    static const char* const names[] = { "__lt__", "__le__", "__eq__", "__ne__", "__hash__" };
    if (!fn->klass || fn->from_prelude || fn->nparams < 1 || fn->param_borrow[0] == BORROW_RO) {
        return false;
    }
    for (size_t i = 0; i < sizeof(names) / sizeof(*names); i++) {
        if (fn->len == (int)strlen(names[i]) && !memcmp(fn->name, names[i], fn->len)) {
            return true;
        }
    }
    return false;
}

static bool key_methods_summarized;

void key_method_analysis(Function* prog) {
    key_methods_summarized = false;
    for (Function* fn = prog; fn; fn = fn->next) {
        if (is_user_key_method(fn) && fn_body_checked(fn)) {
            summarize_all(prog);
            key_methods_summarized = true;
            return;
        }
    }
}

bool is_read_only_key_method(const Function* fn) {
    return key_methods_summarized && is_user_key_method(fn) && fn_body_checked((Function*)fn)
        && !((fn->prop_w0 | fn->prop_w1) & 1);
}

void property_analysis(Function* prog) {
    // 利用者の #[property] が無ければ何もしない。prelude の印は
    // 値を変えないことをテストで確かめてある
    bool needed = false;
    for (Function* fn = prog; fn; fn = fn->next) {
        needed = needed || (fn->attr_property && !fn->from_prelude && fn_body_checked(fn));
    }
    if (!needed) {
        return;
    }
    summarize_all(prog);
    for (Function* fn = prog; fn; fn = fn->next) {
        if (fn->attr_property && !fn->from_prelude && ((fn->prop_w0 | fn->prop_w1) & 1)) {
            error_at(token_start(fn->name_tok), token_end(fn->name_tok),
                "`#[property]`を付けたメソッド`%.*s`が self の値を変えています。値を変えるメソッドには付けられません",
                fn->len, fn->name);
        }
    }
}
