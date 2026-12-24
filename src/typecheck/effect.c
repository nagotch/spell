#include "typecheck_internal.h"

// ---- 書き込み効果と借用の衝突 ----
//
// 式の途中で読んだ str や、借用で渡した引数は、共有数を増やさず元の
// 持ち主の値をそのまま指す。使い終わる前に別の関数が持ち主を書き換えると、
// 見える値が変わるか、解放済みの値を読む。
// ここでは、関数ごとに「呼ぶと書き換わりうる場所」を呼び出し先まで含めて
// 集計し、衝突する読みだけを持ち主から切り離す（str は共有数を増やし、
// 配列・タプル・value class は複製する）。
//
// 場所は次の粗さで区別する:
//   - グローバル: 名前ごと
//   - フィールド: 名前ごと（どのクラスかは見ない）
//   - by-ref の引数・捕捉: 指す先が分からないので、まとめて扱う

typedef struct {
    char* name;
    int len;
    bool field;
} WriteName;

static WriteName* write_names;
static int write_name_count;

static int write_name_id(char* name, int len, bool field, bool add) {
    for (int i = 0; i < write_name_count; i++) {
        WriteName* w = &write_names[i];
        if (w->field == field && w->len == len && !memcmp(w->name, name, len)) {
            return i;
        }
    }
    if (!add) {
        return -1;
    }
    if (write_name_count % 64 == 0) {
        write_names = realloc(write_names, sizeof(WriteName) * (write_name_count + 64));
    }
    write_names[write_name_count] = (WriteName){ name, len, field };
    return write_name_count++;
}

typedef struct {
    uint64_t* names;  // write_names の番号の集合
    int words;
    uint64_t params;  // フィールドを通らずに書く by-ref 引数
    bool captured;    // by-ref の捕捉
    IntSet* locals;   // この式が貸して書かせるローカル（要約には残さない）
} Effect;

static bool effect_add_name(Effect* e, int id) {
    if (id / 64 >= e->words) {
        int words = id / 64 + 1;
        e->names = realloc(e->names, sizeof(uint64_t) * words);
        memset(e->names + e->words, 0, sizeof(uint64_t) * (words - e->words));
        e->words = words;
    }
    uint64_t bit = 1ULL << (id % 64);
    bool added = !(e->names[id / 64] & bit);
    e->names[id / 64] |= bit;
    return added;
}

static bool effect_has_name(const Effect* e, char* name, int len, bool field) {
    int id = write_name_id(name, len, field, false);
    return id >= 0 && id / 64 < e->words && (e->names[id / 64] >> (id % 64) & 1);
}

static bool effect_is_empty(const Effect* e) {
    for (int i = 0; i < e->words; i++) {
        if (e->names[i]) {
            return false;
        }
    }
    return !e->params && !e->captured && !e->locals;
}

static void effect_free(Effect* e) {
    free(e->names);
    while (e->locals) {
        IntSet* s = e->locals;
        e->locals = s->next;
        free(s);
    }
    memset(e, 0, sizeof(*e));
}

// 呼び出し先の要約のうち、引数によらない部分を足す
static bool effect_merge(Effect* dst, const Effect* src) {
    bool changed = src->captured && !dst->captured;
    dst->captured |= src->captured;
    for (int i = 0; i < src->words; i++) {
        uint64_t rest = src->names[i] & (i < dst->words ? ~dst->names[i] : ~0ULL);
        for (; rest; rest &= rest - 1) {
            effect_add_name(dst, i * 64 + __builtin_ctzll(rest));
            changed = true;
        }
    }
    return changed;
}

typedef struct FnEffect FnEffect;
struct FnEffect {
    Function* fn;
    Effect effect;
    FnEffect* next;
};
#define FN_EFFECT_BUCKETS 1024
static FnEffect* fn_effects[FN_EFFECT_BUCKETS];
// 値として持ち出された関数すべての要約の和。関数値の呼び出しに使う
static Effect fn_value_effect;

static FnEffect* fn_effect(Function* fn) {
    FnEffect** bucket = &fn_effects[((uintptr_t)fn >> 4) % FN_EFFECT_BUCKETS];
    for (FnEffect* f = *bucket; f; f = f->next) {
        if (f->fn == fn) {
            return f;
        }
    }
    FnEffect* f = calloc(1, sizeof(FnEffect));
    f->fn = fn;
    f->next = *bucket;
    *bucket = f;
    return f;
}

static bool is_path_step(Node* e) {
    return e->kind == ND_INDEX || e->kind == ND_TINDEX || (e->kind == ND_MEMBER && !e->func)
        || (e->kind == ND_UNARY && e->op.unop == OP_DEREF)
        || (e->kind == ND_RANGESUM && e->val >= 3);
}

// 引数が呼び出し元の場所そのものを指すか（値の入れ替えが呼び出し元へ届く）
static bool param_is_by_ref(Function* fn, int pi) {
    return pi < fn->nparams && (fn->param_borrow[pi] != BORROW_NONE || (fn->klass && pi == 0));
}

static int by_ref_param_of(Function* fn, Node* root) {
    if (root->kind != ND_LVAR) {
        return -1;
    }
    int pi = layout_param_index(root->offset);
    return pi >= 0 && root->offset == layout_param_offset(pi) && param_is_by_ref(fn, pi) ? pi : -1;
}

static bool is_by_ref_capture(Function* fn, Node* root) {
    if (root->kind != ND_CAPVAR) {
        return false;
    }
    for (Capture* c = fn->captures; c; c = c->next) {
        if (c->env_offset == root->offset) {
            return c->by_ref;
        }
    }
    return true;
}

static bool effect_write(Effect* e, Function* fn, Node* place) {
    bool changed = false;
    // クラス参照の先は、参照を持つ変数とは別の場所
    bool shared = false;
    while (place && is_path_step(place)) {
        if (place->kind == ND_MEMBER && !shared) {
            changed |= effect_add_name(e, write_name_id(place->name, place->len, true, true));
            Type* owner = place->left_child->type;
            shared = !owner || !type_is_value_class(owner);
        }
        place = place->left_child;
    }
    if (!place || shared) {
        return changed;
    }
    if (place->kind == ND_GVAR) {
        return effect_add_name(e, write_name_id(place->name, place->len, false, true)) || changed;
    }
    int pi = by_ref_param_of(fn, place);
    if (pi >= 0) {
        changed |= !(e->params >> pi & 1);
        e->params |= 1ULL << pi;
    } else if (is_by_ref_capture(fn, place)) {
        changed |= !e->captured;
        e->captured = true;
    } else if (place->kind == ND_LVAR && !iset_has(e->locals, place->offset)) {
        iset_add(&e->locals, place->offset);
    }
    return changed;
}

static Node* borrowed_place(Node* arg) {
    while (arg && arg->kind == ND_BLOCK) {
        arg = arg->body;
        while (arg && arg->next) {
            arg = arg->next;
        }
    }
    return arg && arg->kind == ND_UNARY && arg->op.unop == OP_ADDR ? arg->left_child : arg;
}

// 呼び出し1つの効果。被演算子の評価の効果は含まない
static bool effect_call(Effect* e, Function* fn, Node* n) {
    bool changed = false;
    if (n->kind == ND_VCALL) {
        return effect_merge(e, n->vcall_target ? &fn_effect(n->vcall_target)->effect : &fn_value_effect);
    }
    if (n->builtin) {
        for (Node* a = n->args; a; a = a->next) {
            if (a->kind == ND_UNARY && a->op.unop == OP_ADDR) {
                changed |= effect_write(e, fn, a->left_child);
            }
        }
        return changed;
    }
    // str の構築（リテラルを含む）の self._chars への書き込みは、新しい実体だけに及ぶ
    if (!n->func || n->kind == ND_FUNCREF || n->kind == ND_LAMBDA || (n->kind == ND_FUNCALL && n->klass && is_str_type(n->type))) {
        return false;
    }
    Effect* callee = &fn_effect(n->func)->effect;
    changed |= effect_merge(e, callee);
    bool has_self = n->kind == ND_MCALL || n->kind == ND_MEMBER;
    if (has_self && (callee->params & 1)) {
        changed |= effect_write(e, fn, borrowed_place(n->left_child));
    }
    int pi = has_self || n->klass ? 1 : 0;
    for (Node* a = n->kind == ND_FUNCALL || n->kind == ND_MCALL ? n->args : NULL; a; a = a->next, pi++) {
        if (pi < 64 && (callee->params >> pi & 1)) {
            changed |= effect_write(e, fn, borrowed_place(a));
        }
    }
    return changed;
}

typedef struct {
    Function* fn;
    Effect* effect;
    // 要約か、式の後続を見ているか。多重代入の束縛は全て終わってから古い値を
    // 手放すので、式の後続を見るときは衝突に数えない
    bool summary;
    bool changed;
} EffectScan;

static void effect_scan_node(Node* n, void* ctx) {
    EffectScan* es = ctx;
    if (n->kind == ND_ASSIGN || n->kind == ND_APPEND) {
        if (!es->summary && (n->multi_bind || n->multi_save || n->multi_free
                || type_is_inline_scalar(n->left_child->type))) {
            return;
        }
        // 付け替えは str の古い値を手放すので、その場書きと同じに数える
        es->changed |= effect_write(es->effect, es->fn, n->left_child);
        if (n->extreme_store) {
            es->changed |= effect_write(es->effect, es->fn, n->extreme_store);
        }
        return;
    }
    if (n->kind == ND_EXCHANGE || n->kind == ND_EXCHANGE_SLOTS) {
        es->changed |= effect_write(es->effect, es->fn, n->left_child);
        es->changed |= effect_write(es->effect, es->fn, n->right_child);
    }
    if (n->kind == ND_UNARY && n->op.unop == OP_ADDR && !n->borrow_addr) {
        es->changed |= effect_write(es->effect, es->fn, n->left_child);
    }
    es->changed |= effect_call(es->effect, es->fn, n);
}

typedef void (*EffectNodeFn)(Node* n, void* ctx);

static void walk_effect_nodes(Node* list, EffectNodeFn fn, void* ctx) {
    for (Node* n = list; n; n = n->next) {
        fn(n, ctx);
        walk_effect_nodes(n->left_child, fn, ctx);
        walk_effect_nodes(n->right_child, fn, ctx);
        walk_effect_nodes(n->cond, fn, ctx);
        walk_effect_nodes(n->then, fn, ctx);
        walk_effect_nodes(n->els, fn, ctx);
        walk_effect_nodes(n->init, fn, ctx);
        walk_effect_nodes(n->inc, fn, ctx);
        walk_effect_nodes(n->args, fn, ctx);
        walk_effect_nodes(n->body, fn, ctx);
    }
}

static void effect_of_list(Effect* e, Function* fn, Node* list) {
    if (list) {
        EffectScan es = { fn, e, false, false };
        walk_effect_nodes(list, effect_scan_node, &es);
    }
}

// ---- 衝突する読みを切り離す ----

// 場所の値を、効果 e を持つ処理をまたいで指し続けてよいか
static bool place_conflicts(Function* fn, Node* place, const Effect* e) {
    if (effect_is_empty(e)) {
        return false;
    }
    bool has_field = false;
    for (; place && is_path_step(place); place = place->left_child) {
        if (place->kind == ND_MEMBER) {
            has_field = true;
            if (effect_has_name(e, place->name, place->len, true)) {
                return true;
            }
        }
    }
    if (!place) {
        return true;
    }
    switch (place->kind) {
        case ND_GVAR:
            return e->params || effect_has_name(e, place->name, place->len, false);
        case ND_CAPVAR:
            return is_by_ref_capture(fn, place) && (!has_field || e->params || e->captured);
        case ND_LVAR: {
            if (by_ref_param_of(fn, place) >= 0) {
                return !has_field || e->params;
            }
            if (iset_has(e->locals, place->offset)) {
                return true;
            }
            if (!place->name) {
                // 式の途中の値を入れたスロット。元の場所は分からない
                return true;
            }
            return e->captured && slot_marked(fn->rw_borrowed, place->offset);
        }
        default:
            // 呼び出しが返した場所など。元の持ち主は分からない
            return true;
    }
}

static bool is_raw_str_place(Node* n) {
    return is_str_type(n->type) && ((n->kind == ND_UNARY && n->op.unop == OP_DEREF) || n->kind == ND_LVAR || n->kind == ND_GVAR || n->kind == ND_CAPVAR
        || n->kind == ND_INDEX || n->kind == ND_TINDEX || (n->kind == ND_MEMBER && !n->func));
}

// 1回の評価で同じ場所を指すと分かる、副作用のない場所か
static bool is_same_place(Node* a, Node* b) {
    if (a->kind != b->kind) {
        return false;
    }
    switch (a->kind) {
        case ND_LVAR:
        case ND_CAPVAR:
            return a->offset == b->offset;
        case ND_GVAR:
            return a->len == b->len && !memcmp(a->name, b->name, a->len);
        case ND_MEMBER:
            return !a->func && !b->func && a->offset == b->offset
                && is_same_place(a->left_child, b->left_child);
        case ND_UNARY:
            return a->op.unop == OP_DEREF && b->op.unop == OP_DEREF
                && is_same_place(a->left_child, b->left_child);
        default:
            return false;
    }
}

static bool is_str_add(Node* n) {
    return n->kind == ND_MCALL && !n->fstr_parts && n->func && n->func->from_prelude
        && n->func->klass && is_str_type(n->left_child->type)
        && n->func->len == 7 && !memcmp(n->func->name, "__add__", 7);
}

// `s += t` と `s = s + t` を末尾への追記に替える。読んだ s が場所の値の
// ままのとき（t の評価が s を書き換えないとき）だけできる
static void use_str_append(Node* n) {
    Node* add = n->right_child;
    if (n->kind != ND_ASSIGN || !n->bind_real || !add || !is_str_add(add) || !is_raw_str_place(add->left_child)
            || !(n->from_opassign || is_same_place(n->left_child, add->left_child))) {
        return;
    }
    Node* args = add->left_child;
    args->next = add->args;
    Node* call = make_str_builtin_call(BUILTIN_STR_APPEND, "__rt_spell_str_append", args, add->type);
    call->tok = add->tok;
    n->right_child = call;
}

// *slot の値になる場所の読みを、e と衝突するなら切り離す
static void detach_value(Node** slot, Function* fn, const Effect* e) {
    Node* n = *slot;
    if (n->kind == ND_BLOCK) {
        Node** tail = &n->body;
        while (*tail && (*tail)->next) {
            tail = &(*tail)->next;
        }
        if (*tail) {
            detach_value(tail, fn, e);
        }
        return;
    }
    if (n->kind == ND_CONDITIONAL) {
        detach_value(&n->then, fn, e);
        detach_value(&n->els, fn, e);
        return;
    }
    if (is_raw_str_place(n) && place_conflicts(fn, n, e)) {
        Node* next = n->next;
        n->next = NULL;
        *slot = bind_copy(n, n->type);
        (*slot)->next = next;
    }
}

static bool may_hold_raw_str(Node* n) {
    return n && (n->kind == ND_BLOCK || n->kind == ND_CONDITIONAL || is_raw_str_place(n));
}

// 左から順に評価する被演算子。先に読んだ値は、後の評価が終わるまで残る
static void detach_operands(Function* fn, Node** first, Node** rest) {
    if (first && *first && may_hold_raw_str(*first) && rest && *rest) {
        Effect e = { 0 };
        effect_of_list(&e, fn, *rest);
        detach_value(first, fn, &e);
        effect_free(&e);
    }
    for (Node** a = rest; a && *a; a = &(*a)->next) {
        if ((*a)->next && may_hold_raw_str(*a)) {
            Effect e = { 0 };
            effect_of_list(&e, fn, (*a)->next);
            detach_value(a, fn, &e);
            effect_free(&e);
        }
    }
}

static void detach_node(Node* n, void* ctx) {
    Function* fn = ctx;
    switch (n->kind) {
        case ND_ASSIGN:
            if (n->right_child && is_str_type(n->right_child->type) && n->right_child->kind == ND_MCALL) {
                detach_node(n->right_child, fn);
                use_str_append(n);
            }
            return;
        case ND_MCALL:
            detach_operands(fn, &n->left_child, &n->args);
            return;
        case ND_FUNCALL:
        case ND_VCALL:
        case ND_MINMAX:
            detach_operands(fn, NULL, &n->args);
            return;
        case ND_BINOP:
            detach_operands(fn, &n->left_child, &n->right_child);
            return;
        case ND_BLOCK:
            for (Node* s = n->body; s; s = s->next) {
                // 一時スロットへ読み出した値は、ブロックの残りで使われる
                if (s->kind == ND_ASSIGN && s->next && !s->bind_real && !s->no_bind_copy
                        && s->left_child->kind == ND_LVAR && !s->left_child->name
                        && may_hold_raw_str(s->right_child)) {
                    Effect e = { 0 };
                    effect_of_list(&e, fn, s->next);
                    detach_value(&s->right_child, fn, &e);
                    effect_free(&e);
                }
            }
            return;
        default:
            return;
    }
}

static void mark_fn_value(Node* n, void* ctx) {
    bool* changed = ctx;
    if ((n->kind == ND_FUNCREF || n->kind == ND_LAMBDA) && n->func) {
        *changed |= effect_merge(&fn_value_effect, &fn_effect(n->func)->effect);
    }
}

void effect_analysis(Function* prog) {
    for (int i = 0; i < FN_EFFECT_BUCKETS; i++) {
        while (fn_effects[i]) {
            FnEffect* f = fn_effects[i];
            fn_effects[i] = f->next;
            effect_free(&f->effect);
            free(f);
        }
    }
    effect_free(&fn_value_effect);
    write_name_count = 0;
    for (bool changed = true; changed;) {
        changed = false;
        for (Function* fn = prog; fn; fn = fn->next) {
            if (!fn_body_checked(fn)) {
                continue;
            }
            EffectScan es = { fn, &fn_effect(fn)->effect, true, false };
            walk_effect_nodes(fn->body, effect_scan_node, &es);
            changed |= es.changed;
        }
        for (Function* fn = prog; fn; fn = fn->next) {
            if (fn_body_checked(fn)) {
                walk_effect_nodes(fn->body, mark_fn_value, &changed);
            }
        }
    }
    for (Function* fn = prog; fn; fn = fn->next) {
        if (fn_body_checked(fn)) {
            walk_effect_nodes(fn->body, detach_node, fn);
        }
    }
}
