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
//
// 解析は2回行う。1回目は str の読みと反復の切り離しに使う。
// 2回目（strict）は配列などの引数を借りて渡せるかの判定に使い、
// 無印の配列引数の借用を含めて、間接の書き込みも漏れなく数える:
// ループ変数経由、交換、__at__、利用者のポインタ、捕捉した借用。
// 反復の切り離しは観測できる動作なので、1回目の規則のまま変えない

typedef struct {
    char* name;
    int len;
    bool field;
    Type* type;  // 書かれる場所の型。同じ名前で型が違えば NULL
} WriteName;

static bool strict;

static WriteName* write_names;
static int write_name_count;

static int write_name_id(char* name, int len, bool field, bool add, Type* type) {
    for (int i = 0; i < write_name_count; i++) {
        WriteName* w = &write_names[i];
        if (w->field == field && w->len == len && !memcmp(w->name, name, len)) {
            if (add && w->type && (!type || !type_equals(w->type, type))) {
                w->type = NULL;
            }
            return i;
        }
    }
    if (!add) {
        return -1;
    }
    if (write_name_count % 64 == 0) {
        write_names = realloc(write_names, sizeof(WriteName) * (write_name_count + 64));
    }
    write_names[write_name_count] = (WriteName){ name, len, field, type };
    return write_name_count++;
}

typedef struct {
    uint64_t* names;  // write_names の番号の集合
    int words;
    uint64_t params;  // フィールドを通らずに書く by-ref 引数
    bool captured;    // by-ref の捕捉
    bool unknown;     // 指す先の分からない場所への書き込み（strict のみ）
    bool value_captured; // 値で捕捉した変数の中身への書き込み（要約には残さない）
    PtrMap locals;    // この式が貸して書かせるローカル（要約には残さない）
} Effect;

// ローカルのスロット番号を Effect.locals のキーにする（キーは NULL 以外）
static const void* local_key(int offset) {
    return (const void*)((intptr_t)offset + 1);
}

static bool effect_has_local(const Effect* e, int offset) {
    return ptr_map_get(&e->locals, local_key(offset)) != NULL;
}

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
    int id = write_name_id(name, len, field, false, NULL);
    return id >= 0 && id / 64 < e->words && (e->names[id / 64] >> (id % 64) & 1);
}

static bool effect_is_empty(const Effect* e) {
    for (int i = 0; i < e->words; i++) {
        if (e->names[i]) {
            return false;
        }
    }
    return !e->params && !e->captured && !e->unknown && !e->locals.count;
}

static void effect_free(Effect* e) {
    free(e->names);
    ptr_map_free(&e->locals);
    memset(e, 0, sizeof(*e));
}

// 呼び出し先の要約のうち、引数によらない部分を足す
static bool effect_merge(Effect* dst, const Effect* src) {
    bool changed = (src->captured && !dst->captured) || (src->unknown && !dst->unknown);
    dst->captured |= src->captured;
    dst->unknown |= src->unknown;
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

// 借用引数の種別。strict では、借用へ切り替えた無印の配列引数も ro
static int borrow_of(Function* fn, int pi) {
    if (fn->param_borrow[pi] != BORROW_NONE) {
        return fn->param_borrow[pi];
    }
    return strict && (fn->implicit_ro_params >> pi & 1) ? BORROW_RO : BORROW_NONE;
}

// 外側の rw 引数やループ変数を `rw` で捕捉したもの。指す先は
// 呼び出し元のグローバルやフィールドでありうる
static Capture** alias_captures;
static int alias_capture_count;

static bool is_alias_capture(const Capture* c) {
    for (int i = 0; i < alias_capture_count; i++) {
        if (alias_captures[i] == c) {
            return true;
        }
    }
    return false;
}

static bool is_path_step(Node* e) {
    return e->kind == ND_INDEX || e->kind == ND_TINDEX || (e->kind == ND_MEMBER && !e->func)
        || (e->kind == ND_UNARY && e->op.unop == OP_DEREF)
        || (e->kind == ND_RANGESUM && e->val >= 3);
}

// 引数が呼び出し元の場所そのものを指すか（値の入れ替えが呼び出し元へ届く）
static bool param_is_by_ref(Function* fn, int pi) {
    return pi < fn->nparams && (borrow_of(fn, pi) != BORROW_NONE || (fn->klass && pi == 0));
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

static bool is_alias_capvar(Function* fn, Node* root) {
    for (Capture* c = fn->captures; c; c = c->next) {
        if (c->env_offset == root->offset) {
            return c->by_ref && is_alias_capture(c);
        }
    }
    return false;
}

static bool effect_set_unknown(Effect* e) {
    bool changed = !e->unknown;
    e->unknown = true;
    return changed;
}

// 利用者の `*p`。型検査が作る間接参照（交換の一時スロットと __at__ の
// 戻り値）は、アドレスを取る地点で数える
static bool is_user_deref(Node* place) {
    Node* p = place->left_child;
    bool computed = false;
    while (p && p->kind == ND_BINOP) {
        p = p->left_child;
        computed = true;
    }
    return !p || computed || p->kind == ND_GVAR || p->kind == ND_CAPVAR || (p->kind == ND_LVAR && p->name);
}

// rebind は変数そのものへの代入。ループ変数なら、反復対象へ届くのは
// 後に置かれる書き戻し文なので、ここでは読み替えない
static bool effect_write_as(Effect* e, Function* fn, Node* place, bool rebind) {
    static int depth;
    bool changed = false;
    // クラス参照の先は、参照を持つ変数とは別の場所
    bool shared = false;
    while (place && (is_path_step(place) || place->kind == ND_ASSIGN)) {
        // 複合代入の下ろし形は、途中の入れ物を一時スロットへ退避しながら辿る
        if (place->kind == ND_ASSIGN) {
            place = place->right_child;
            continue;
        }
        if (place->kind == ND_MEMBER && !shared) {
            changed |= effect_add_name(e, write_name_id(place->name, place->len, true, true, place->type));
            Type* owner = place->left_child->type;
            shared = !owner || !type_is_value_class(owner);
        }
        if (strict && place->kind == ND_UNARY && is_user_deref(place)) {
            changed |= effect_set_unknown(e);
        }
        place = place->left_child;
    }
    if (!place || shared) {
        return changed;
    }
    // ループ変数の中身への書き込みは、反復対象への書き込み
    if (strict && !rebind && depth < 8 && (place->kind == ND_LVAR || place->kind == ND_GVAR)) {
        void* it = NULL;
        Node* source;
        depth++;
        while ((source = next_borrow_source(fn, place, &it))) {
            changed |= effect_write_as(e, fn, source, false);
        }
        depth--;
    }
    if (place->kind == ND_GVAR) {
        // 1文字キャッシュは最初の参照で埋めるだけで、中身は不滅
        if (place->len >= 11 && !memcmp(place->name, "__char_strs", 11)) {
            return changed;
        }
        return effect_add_name(e, write_name_id(place->name, place->len, false, true, place->type)) || changed;
    }
    int pi = by_ref_param_of(fn, place);
    if (pi >= 0) {
        changed |= !(e->params >> pi & 1);
        e->params |= 1ULL << pi;
    } else if (is_by_ref_capture(fn, place)) {
        changed |= !e->captured;
        e->captured = true;
        if (strict && is_alias_capvar(fn, place)) {
            changed |= effect_set_unknown(e);
        }
    } else if (place->kind == ND_CAPVAR) {
        e->value_captured = true;
    } else if (place->kind == ND_LVAR && place->name) {
        ptr_map_put(&e->locals, local_key(place->offset), e);
    }
    return changed;
}

static bool effect_write(Effect* e, Function* fn, Node* place) {
    return effect_write_as(e, fn, place, false);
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
        // 末尾の要素を外す操作（pop など）は配列を書き換える。借りた引数が
        // 呼び先の pop で縮まないよう数える。反復の切り離し（strict でない
        // 側）は、長さを読み直す今の動作を保つ
        if (strict && (n->builtin == BUILTIN_ARRAY_SHRINK || n->builtin == BUILTIN_STR_ARRAY_SHRINK)) {
            changed |= effect_write(e, fn, n->args);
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
        // strict では、式の後続でのスカラの要素書き換えも借用中の配列に見える
        if (!es->summary && (n->multi_bind || n->multi_save || n->multi_free
                || (!strict && type_is_inline_scalar(n->left_child->type)))) {
            return;
        }
        // 付け替えは str の古い値を手放すので、その場書きと同じに数える
        es->changed |= effect_write_as(es->effect, es->fn, n->left_child, n->kind == ND_ASSIGN
                && (n->left_child->kind == ND_LVAR || n->left_child->kind == ND_GVAR));
        if (n->reresolve) {
            es->changed |= effect_write(es->effect, es->fn, n->reresolve);
        }
        if (n->extreme_store) {
            es->changed |= effect_write(es->effect, es->fn, n->extreme_store);
        }
        return;
    }
    if (n->kind == ND_EXCHANGE || n->kind == ND_EXCHANGE_SLOTS) {
        es->changed |= effect_write(es->effect, es->fn, n->left_child);
        es->changed |= effect_write(es->effect, es->fn, n->right_child);
    }
    if (n->kind == ND_UNARY && n->op.unop == OP_ADDR && (!n->borrow_addr || (strict && n->addr_written))) {
        es->changed |= effect_write(es->effect, es->fn, n->left_child);
    }
    es->changed |= effect_call(es->effect, es->fn, n);
}

static void effect_of_list(Effect* e, Function* fn, Node* list) {
    if (list) {
        EffectScan es = { fn, e, false, false };
        ast_walk(list, effect_scan_node, &es);
    }
}

// 式 e を評価すると、どこかの場所が書き換わりうるか
bool effect_expr_writes(Function* fn, Node* e) {
    Effect effect = { 0 };
    Node* next = e->next;
    e->next = NULL;
    effect_of_list(&effect, fn, e);
    e->next = next;
    bool writes = !effect_is_empty(&effect);
    effect_free(&effect);
    return writes;
}

// 呼んでも呼び出し元の場所がどれも書き換わらないか
bool effect_fn_writes_nothing(Function* fn) {
    const Effect* e = &fn_effect(fn)->effect;
    for (int i = 0; i < e->words; i++) {
        if (e->names[i]) {
            return false;
        }
    }
    return !e->params && !e->captured && !e->unknown;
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
            if (effect_has_local(e, place->offset)) {
                return true;
            }
            if (!place->name) {
                // 式の途中の値を入れたスロット。元の場所は分からない
                return true;
            }
            return e->captured && slot_marked(&fn->rw_borrowed, place->offset);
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

// ---- 借りて渡す引数 ----
//
// `ro` 引数は呼び出し元の値をそのまま指すので、呼び出し先が持ち主を
// 書き換えると解放済みの値を読む。配列などの引数は、後ろの引数の評価が
// 持ち主を書き換える場合も同じ。どちらも呼び出し元で複製して渡す。
//
// 前提: ある関数の `ro` 引数は、その関数が書きうる場所と重ならない
// （全ての呼び出し元がここで複製するため、そのまま渡し継いでよい）

static bool effect_writes_global(const Effect* e) {
    for (int i = 0; i < e->words * 64; i++) {
        if ((e->names[i / 64] >> (i % 64) & 1) && !write_names[i].field) {
            return true;
        }
    }
    return false;
}

static Node* path_root(Node* place) {
    while (place && is_path_step(place)) {
        place = place->left_child;
    }
    return place;
}

static bool is_ro_param(Function* fn, Node* root) {
    int pi = by_ref_param_of(fn, root);
    return pi >= 0 && borrow_of(fn, pi) == BORROW_RO;
}

// 指す先の持ち主がこの関数からは分からない根
static bool is_unknown_root(Function* fn, Node* root) {
    if (root->kind == ND_GVAR) {
        return false;
    }
    if (root->kind != ND_LVAR) {
        return true;
    }
    return by_ref_param_of(fn, root) >= 0 || (root->name && is_borrow_local(fn, root->offset));
}

// 型 whole の値の中に、型 part の値が含まれうるか
static bool type_contains(Type* whole, Type* part, int depth) {
    if (!whole || !part || depth > 8 || type_has_unknown(whole) || type_has_unknown(part)
            || type_equals(whole, part) || whole->kind == TY_TUPLE || type_is_value_class(whole)) {
        return true;
    }
    return whole->kind == TY_ARRAY && type_contains(whole->elem, part, depth + 1);
}

static bool types_overlap(Type* a, Type* b) {
    return type_contains(a, b, 0) || type_contains(b, a, 0);
}

// 場所の経路が参照クラスのフィールドを通るか。別の式が同じ実体を指しうる
static bool is_shared_member(Node* p) {
    if (p->kind != ND_MEMBER || p->func) {
        return false;
    }
    Type* owner = p->left_child->type;
    return !owner || !type_is_value_class(owner);
}

static bool has_shared_member(Node* place) {
    for (; place && is_path_step(place); place = place->left_child) {
        if (is_shared_member(place)) {
            return true;
        }
    }
    return false;
}

// 両方が参照クラスのフィールドを通り、同じ名前のフィールドがあるか
static bool shares_member_name(Node* a, Node* b) {
    for (; a && is_path_step(a); a = a->left_child) {
        if (!is_shared_member(a)) {
            continue;
        }
        for (Node* p = b; p && is_path_step(p); p = p->left_child) {
            if (is_shared_member(p) && p->len == a->len && !memcmp(p->name, a->name, a->len)) {
                return true;
            }
        }
    }
    return false;
}

// 型 type の値を含みうる、配列などのフィールドやグローバルが書かれるか
static bool effect_writes_container(const Effect* e, Type* type) {
    for (int i = 0; i < e->words * 64; i++) {
        if (e->names[i / 64] >> (i % 64) & 1) {
            Type* t = write_names[i].type;
            if (!t || ((t->kind == TY_ARRAY || t->kind == TY_TUPLE || type_is_value_class(t))
                    && types_overlap(t, type))) {
                return true;
            }
        }
    }
    return false;
}

// 書かれる by-ref 引数の指す先が、型 type の値と重なりうるか
static bool effect_params_overlap(Function* fn, const Effect* e, Type* type) {
    for (int i = 0; i < fn->nparams && i < MAX_PARAMS; i++) {
        if ((e->params >> i & 1) && types_overlap(fn->param_types[i], type)) {
            return true;
        }
    }
    return false;
}

// 読み取る場所と、同じ呼び出しで `rw` に渡す場所が重なりうるか
static bool may_alias(Function* fn, Node* read, Node* written) {
    static int depth;
    Node* a = path_root(read);
    Node* b = path_root(written);
    if (!a || !b) {
        return true;
    }
    if (is_ro_param(fn, a)) {
        return false;
    }
    if (is_same_place(a, b)) {
        return true;
    }
    if (strict) {
        bool shared_a = has_shared_member(read);
        bool shared_b = has_shared_member(written);
        if (types_overlap(read->type, written->type)
                && (shares_member_name(read, written)
                    || (shared_a && !shared_b && is_unknown_root(fn, b))
                    || (shared_b && !shared_a && is_unknown_root(fn, a)))) {
            return true;
        }
        // ループ変数は反復対象の中を指す
        bool hit = false;
        void* it = NULL;
        Node* source;
        depth++;
        while (depth < 8 && !hit && (source = next_borrow_source(fn, b, &it))) {
            hit = may_alias(fn, read, source);
        }
        it = NULL;
        while (depth < 8 && !hit && (source = next_borrow_source(fn, a, &it))) {
            hit = may_alias(fn, source, written);
        }
        depth--;
        if (hit) {
            return true;
        }
    }
    return (is_unknown_root(fn, a) && (b->kind == ND_GVAR || is_unknown_root(fn, b)))
        || (is_unknown_root(fn, b) && a->kind == ND_GVAR);
}

// 効果 e を持つ処理が、place の指す値の持ち主を書き換えうるか
static bool borrow_conflicts(Function* fn, Node* place, const Effect* e) {
    if (effect_is_empty(e)) {
        return false;
    }
    Node* p = place;
    for (; p && is_path_step(p); p = p->left_child) {
        if (p->kind == ND_MEMBER && effect_has_name(e, p->name, p->len, true)) {
            return true;
        }
    }
    if (!p) {
        return true;
    }
    if (strict) {
        if (e->unknown && !is_ro_param(fn, p)) {
            return true;
        }
        // フィールドは、後ろの引数が書く rw 引数や捕捉の指す先でもありうる
        if (has_shared_member(place) && (e->captured || effect_params_overlap(fn, e, place->type))) {
            return true;
        }
    }
    switch (p->kind) {
        case ND_GVAR:
            return e->params || effect_has_name(e, p->name, p->len, false);
        case ND_CAPVAR:
            if (strict && is_alias_capvar(fn, p)
                    && (e->params || effect_writes_global(e) || effect_writes_container(e, place->type))) {
                return true;
            }
            return is_by_ref_capture(fn, p) && e->captured;
        case ND_LVAR: {
            int pi = by_ref_param_of(fn, p);
            if (pi >= 0) {
                if (borrow_of(fn, pi) == BORROW_RO) {
                    return false;
                }
                // self はメソッドの実行中は生きている。フィールドは名前で見ている
                if (fn->klass && pi == 0) {
                    return false;
                }
                return e->params || e->captured || effect_writes_global(e)
                    || (strict && effect_writes_container(e, place->type));
            }
            if (effect_has_local(e, p->offset)) {
                return true;
            }
            // ループ変数は、グローバルの配列の要素を借りていることがある
            if (p->name && is_borrow_local(fn, p->offset)) {
                return e->captured || effect_writes_global(e)
                    || (strict && (effect_writes_container(e, place->type)
                        || effect_params_overlap(fn, e, place->type)));
            }
            return e->captured && slot_marked(&fn->rw_borrowed, p->offset);
        }
        default:
            // `__at__` の結果は受け手の中を指す。他の呼び出しの結果は新しい値
            return p->kind == ND_MCALL && borrow_conflicts(fn, p->left_child, e);
    }
}

static bool is_copied_value(Type* t) {
    return t && (t->kind == TY_ARRAY || is_str_type(t) || type_is_value_class(t)
        || (t->kind == TY_TUPLE && !tuple_inline_eligible(t)));
}

static bool is_value_read(Node* n) {
    return is_copied_value(n->type) && ((n->kind == ND_UNARY && n->op.unop == OP_DEREF) || n->kind == ND_LVAR
        || n->kind == ND_GVAR || n->kind == ND_CAPVAR || n->kind == ND_INDEX || n->kind == ND_TINDEX
        || (n->kind == ND_MEMBER && !n->func));
}

static void copy_argument(Node** slot) {
    Node* n = *slot;
    Node* next = n->next;
    n->next = NULL;
    *slot = bind_copy(n, n->type);
    (*slot)->next = next;
}

static bool fn_value_has_ro;
// 借用へ切り替えた無印の配列引数を持つ関数値があるか
static bool fn_value_has_implicit_ro;

static bool has_ro_param(Function* fn) {
    for (int i = 0; i < fn->nparams && i < MAX_PARAMS; i++) {
        if (fn->param_borrow[i] == BORROW_RO) {
            return true;
        }
    }
    return false;
}

// 型の集まり。コンパイル中の判定結果を後段の解析とコード生成へ渡す
typedef struct {
    Type** types;
    int count;
} TypeSet;

// 呼び出し中の受け手が指しうるため、要素やフィールドの旧値を解放できない型
static TypeSet pinned_slot_types;
// 呼び出し中の受け手の実体になりうるため、解放を延ばせるようにする型
static TypeSet pinned_record_types;
// 要素の格納場所を `rw self` が借りうる型
static TypeSet borrowed_slot_types;

static bool type_set_has(const TypeSet* set, Type* type) {
    for (int i = 0; i < set->count; i++) {
        if (type_strict_equals(set->types[i], type)) {
            return true;
        }
    }
    return false;
}

static void type_set_add(TypeSet* set, Type* type) {
    if (type_set_has(set, type)) {
        return;
    }
    set->types = realloc(set->types, sizeof(Type*) * (set->count + 1));
    set->types[set->count++] = type;
}

bool effect_scalar_slots_pinned(Type* type) {
    return type_set_has(&pinned_slot_types, type);
}

bool effect_record_pinned(Type* type) {
    return type_set_has(&pinned_record_types, type);
}

bool effect_slot_borrowed(Type* elem) {
    return elem && type_set_has(&borrowed_slot_types, elem);
}

// 利用者の参照クラスに、この名前のフィールドがあるか
static bool is_reference_field(const char* name, int len) {
    for (Class* k = spell_all_classes(); k; k = k->next) {
        if (k->is_value || k->is_enum || k->from_prelude) {
            continue;
        }
        for (Field* f = k->fields; f; f = f->next) {
            if (f->len == len && !memcmp(f->name, name, len)) {
                return true;
            }
        }
    }
    return false;
}

// 効果 e の書き換えで、型 type の実体を持つ入れ物が作り直されたり、要素が
// 外されたりしうるか。実体の中の整数などへの書き込みは実体を手放さない
static bool effect_may_release(Function* fn, const Effect* e, Type* type) {
    if (e->unknown || e->captured) {
        return true;
    }
    for (int i = 0; i < e->words * 64; i++) {
        if (!(e->names[i / 64] >> (i % 64) & 1)) {
            continue;
        }
        // value class のフィールドは、持ち主をグローバル・引数・捕捉・
        // ローカルのどれかから辿って書くので、そちらで数える。名前だけで
        // 届くのは参照クラスが持つフィールド
        const WriteName* w = &write_names[i];
        if (w->field && !is_reference_field(w->name, w->len)) {
            continue;
        }
        Type* t = w->type;
        if (!t || type_has_unknown(t) || ((t->kind == TY_ARRAY || t->kind == TY_TUPLE
                || type_is_value_class(t)) && type_contains(t, type, 0))) {
            return true;
        }
    }
    for (int i = 0; i < fn->nparams && i < MAX_PARAMS; i++) {
        if ((e->params >> i & 1) && type_contains(fn->param_types[i], type, 0)) {
            return true;
        }
    }
    return false;
}

// 呼び出しの間、受け手 receiver の実体が解放されうるか。
// args は引数の評価の効果、summary は呼び出し先の効果、written は `rw` で渡す場所
static bool receiver_at_risk(Function* fn, Node* receiver, const Effect* args,
        const Effect* summary, Node** written, int nwritten) {
    // 引数の評価は、受け手の持ち主であるローカルを直接書き換えることがある
    Node* root = path_root(receiver);
    if (borrow_conflicts(fn, receiver, args) && (effect_may_release(fn, args, receiver->type)
            || (root && root->kind == ND_LVAR && effect_has_local(args, root->offset)))) {
        return true;
    }
    if (summary && borrow_conflicts(fn, receiver, summary)
            && effect_may_release(fn, summary, receiver->type)) {
        return true;
    }
    for (int i = 0; i < nwritten; i++) {
        if (may_alias(fn, receiver, written[i]) && written[i]->type
                && type_contains(written[i]->type, receiver->type, 0)) {
            return true;
        }
    }
    return false;
}

// 素の self と rw self の value class は、受け手の実体や格納場所を指したまま
// 呼ぶ。呼び出し中に解放されうるなら、実体の解放を抜けるまで延ばし、配列の
// 要素の場所を渡す形では、伸長で古いブロックも解放しないようにする
static void pin_receiver(Node* n, Node* receiver, bool by_slot) {
    n->pin_receiver = true;
    type_set_add(&pinned_record_types, n->func->klass->type);
    if (by_slot && is_path_step(receiver)) {
        type_set_add(&borrowed_slot_types, receiver->type);
    }
}

// プロパティの呼び出しも受け手の実体を指したまま走る
static void pin_property_receiver(Function* fn, Node* n) {
    Node* receiver = n->left_child;
    if (!n->func->klass || n->func->returns_place || !is_value_read(receiver)
            || !type_is_value_class(receiver->type) || is_str_type(receiver->type)) {
        return;
    }
    const Effect* callee = &fn_effect(n->func)->effect;
    Effect outer = { 0 };
    outer.names = callee->names;
    outer.words = callee->words;
    outer.captured = callee->captured;
    outer.unknown = callee->unknown;
    Effect none = { 0 };
    if (receiver_at_risk(fn, receiver, &none, &outer, NULL, 0)) {
        pin_receiver(n, receiver, n->func->param_borrow[0] == BORROW_RW);
    }
}

static void detach_borrowed_args(Function* fn, Node* n) {
    if (n->builtin || (n->kind == ND_FUNCALL && n->klass && is_str_type(n->type))) {
        return;
    }
    Function* callee = n->kind == ND_VCALL ? n->vcall_target : n->func;
    const Effect* callee_effect = callee ? &fn_effect(callee)->effect
        : (n->kind == ND_VCALL && (fn_value_has_ro || fn_value_has_implicit_ro) ? &fn_value_effect : NULL);
    // 要約の引数とローカルは呼び出し先のもの。呼び出し元と比べるのは
    // グローバル・フィールドの名前と捕捉だけ
    Effect outer = { 0 };
    if (callee_effect) {
        outer.names = callee_effect->names;
        outer.words = callee_effect->words;
        outer.captured = callee_effect->captured;
        outer.unknown = callee_effect->unknown;
    }
    const Effect* summary = callee_effect ? &outer : NULL;
    bool has_self = n->kind == ND_MCALL;
    int base = has_self || (n->kind == ND_FUNCALL && n->klass) ? 1 : 0;
    Node* written[MAX_PARAMS + 1];
    int nwritten = 0;
    if (callee) {
        if (has_self && callee->param_borrow[0] == BORROW_RW) {
            written[nwritten++] = borrowed_place(n->left_child);
        }
        int pi = base;
        for (Node* a = n->args; a && pi < MAX_PARAMS; a = a->next, pi++) {
            if (callee->param_borrow[pi] == BORROW_RW) {
                written[nwritten++] = borrowed_place(a);
            }
        }
    }
    int pi = base;
    for (Node** a = &n->args; *a; a = &(*a)->next, pi++) {
        if (!is_value_read(*a)) {
            continue;
        }
        // 呼び先の分からない関数値は、借用へ切り替えた引数なら配列だけが対象
        bool borrowed = summary && (callee ? pi < MAX_PARAMS && borrow_of(callee, pi) == BORROW_RO
            : fn_value_has_ro || !(*a)->type || (*a)->type->kind == TY_ARRAY || (*a)->type->kind == TY_UNKNOWN);
        Effect e = { 0 };
        effect_of_list(&e, fn, (*a)->next);
        bool conflict = borrow_conflicts(fn, *a, &e);
        effect_free(&e);
        if (borrowed) {
            conflict |= borrow_conflicts(fn, *a, summary);
            for (int i = 0; i < nwritten; i++) {
                conflict |= may_alias(fn, *a, written[i]);
            }
        }
        if (conflict) {
            copy_argument(a);
        } else if (callee && pi < MAX_PARAMS && (callee->implicit_ro_params >> pi & 1)
                && (*a)->type && (*a)->type->kind == TY_UNKNOWN) {
            // 型不明の値を借用させる形は、明示 ro と同じく区間和キャッシュを番兵化する
            *a = rangesum_disable_wrap(*a, callee->param_types[pi], false);
        }
    }
    // `ro self` のメソッドは受け手も借りる。ただし prelude の value class の __iter__ は
    // 要素の写しをイテレータに持たせるので、受け手を複製しない（複製は誰も解放せず、
    // イテレータの __init__ のフィールド代入が衝突に見えて反復のたびに漏れていた）
    bool snapshot_iter = callee && callee->from_prelude && callee->len == 8
        && !memcmp(callee->name, "__iter__", 8) && n->left_child
        && type_is_value_class(n->left_child->type);
    if (has_self && callee && callee->param_borrow[0] == BORROW_RO && is_value_read(n->left_child)
            && !is_str_type(n->left_child->type) && !snapshot_iter) {
        Effect e = { 0 };
        effect_of_list(&e, fn, n->args);
        if (borrow_conflicts(fn, n->left_child, &e) || borrow_conflicts(fn, n->left_child, summary)) {
            copy_argument(&n->left_child);
        } else if (type_is_value_class(n->left_child->type)
                && receiver_at_risk(fn, n->left_child, &e, summary, written, nwritten)) {
            // `rw` 引数が受け手の持ち主を指す形。読む値は変えず、実体だけを残す
            pin_receiver(n, n->left_child, false);
        }
        effect_free(&e);
    } else if (has_self && callee && callee->param_borrow[0] != BORROW_RO) {
        // 素の self / rw self も受け手の場所を指したまま呼ぶ
        Node* receiver = borrowed_place(n->left_child);
        if (!receiver || !receiver->type || !type_is_value_class(receiver->type)
                || is_str_type(receiver->type)) {
            return;
        }
        bool by_slot = callee->param_borrow[0] == BORROW_RW;
        // rw self の受け手自身は written の先頭にあるので数えない
        int skip = by_slot ? 1 : 0;
        Effect e = { 0 };
        effect_of_list(&e, fn, n->args);
        if (!type_is_scalar_value_class(receiver->type)) {
            if (is_value_read(receiver) && !callee->returns_place
                    && receiver_at_risk(fn, receiver, &e, summary, written + skip, nwritten - skip)) {
                pin_receiver(n, receiver, by_slot);
            }
            effect_free(&e);
            return;
        }
        // スカラーの value class は要素やフィールドの付け替えで旧値を解放する
        // ので、呼び出し中に付け替えうるなら self を読むだけのメソッドには
        // 写しを渡し、書き換えるメソッドでは書き戻しを残すために解放の方を止める
        bool conflict = false;
        if (is_path_step(receiver)) {
            conflict = borrow_conflicts(fn, receiver, &e) || borrow_conflicts(fn, receiver, summary);
            for (int i = skip; i < nwritten; i++) {
                conflict |= may_alias(fn, receiver, written[i]);
            }
        }
        effect_free(&e);
        if (!conflict) {
            return;
        }
        if (by_slot || (callee_effect->params & 1) || callee->returns_place) {
            type_set_add(&pinned_slot_types, receiver->type);
            if (by_slot) {
                type_set_add(&borrowed_slot_types, receiver->type);
            }
        } else {
            copy_argument(&n->left_child);
        }
    }
}

static void scan_iteration_call(Node* n, void* ctx) {
    EffectScan* es = ctx;
    effect_call(es->effect, es->fn, n);
}

static void detach_iteration(Function* fn, Node* block) {
    Node* loop = block->iteration_loop;
    if (!loop) {
        return;
    }
    // 直接の書き換えは借用モードの書き戻しや append の規則に従う。
    // 呼び出し先ではピンが効かないので、ro 引数と同様に衝突を調べる。
    Effect calls = { 0 };
    EffectScan scan = { fn, &calls, false, false };
    ast_walk(loop->then, scan_iteration_call, &scan);
    for (Node* s = block->body; s != loop; s = s->next) {
        if (s->transfer_kind != TRANSFER_BORROW) {
            continue;
        }
        bool snapshot = borrow_conflicts(fn, s->right_child, &calls);
        if (!snapshot && !loop->complexity_array_loop) {
            // zip では後続の反復対象を評価する呼び出しも衝突しうる。
            Effect setup = { 0 };
            EffectScan setup_scan = { fn, &setup, false, false };
            for (Node* later = s->next; later != loop; later = later->next) {
                ast_walk(later->right_child, scan_iteration_call, &setup_scan);
            }
            snapshot = borrow_conflicts(fn, s->right_child, &setup);
            effect_free(&setup);
        }
        finish_iteration_capture(block, s, snapshot);
    }
    effect_free(&calls);
}

static void detach_node(Node* n, void* ctx) {
    Function* fn = ctx;
    if (strict) {
        if (n->kind == ND_MCALL || n->kind == ND_FUNCALL || n->kind == ND_VCALL) {
            detach_borrowed_args(fn, n);
        } else if (n->kind == ND_MEMBER && n->func) {
            pin_property_receiver(fn, n);
        }
        return;
    }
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
            detach_operands(fn, NULL, &n->args);
            return;
        case ND_MINMAX:
            detach_operands(fn, NULL, &n->args);
            return;
        case ND_BINOP:
            detach_operands(fn, &n->left_child, &n->right_child);
            return;
        case ND_BLOCK:
            detach_iteration(fn, n);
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
        fn_value_has_ro |= has_ro_param(n->func);
        fn_value_has_implicit_ro |= strict && n->func->implicit_ro_params;
    }
}

// 捕捉の別名を求める。借用する引数やループ変数の捕捉と、その再捕捉
static void mark_alias_capture(Node* n, void* ctx) {
    Function* fn = ctx;
    if (!n->func || (n->kind != ND_LAMBDA && n->kind != ND_FUNCREF)) {
        return;
    }
    for (Capture* c = n->func->captures; c; c = c->next) {
        if (!c->by_ref || is_alias_capture(c)) {
            continue;
        }
        bool alias;
        if (c->src_is_env) {
            alias = c->src_cap && is_alias_capture(c->src_cap);
        } else {
            int pi = layout_param_index(c->src_offset);
            alias = is_borrow_local(fn, c->src_offset)
                || (pi >= 0 && pi < fn->nparams && pi < MAX_PARAMS && fn->param_borrow[pi] == BORROW_RW);
        }
        if (alias) {
            alias_captures = realloc(alias_captures, sizeof(Capture*) * (alias_capture_count + 1));
            alias_captures[alias_capture_count++] = c;
        }
    }
}

// 関数ごとの要約を固定点で求める
static void effect_summaries(Function* prog) {
    for (int i = 0; i < FN_EFFECT_BUCKETS; i++) {
        while (fn_effects[i]) {
            FnEffect* f = fn_effects[i];
            fn_effects[i] = f->next;
            effect_free(&f->effect);
            free(f);
        }
    }
    effect_free(&fn_value_effect);
    fn_value_has_ro = false;
    fn_value_has_implicit_ro = false;
    write_name_count = 0;
    for (bool changed = true; changed;) {
        changed = false;
        for (Function* fn = prog; fn; fn = fn->next) {
            if (!fn_body_checked(fn)) {
                continue;
            }
            EffectScan es = { fn, &fn_effect(fn)->effect, true, false };
            ast_walk(fn->body, effect_scan_node, &es);
            changed |= es.changed;
        }
        for (Function* fn = prog; fn; fn = fn->next) {
            if (fn_body_checked(fn)) {
                ast_walk(fn->body, mark_fn_value, &changed);
            }
        }
    }
}

static void detach_nodes(Function* prog) {
    for (Function* fn = prog; fn; fn = fn->next) {
        if (fn_body_checked(fn)) {
            ast_walk(fn->body, detach_node, fn);
        }
    }
}

// ---- main の再入（両バックエンドから使う） ----

typedef struct {
    Function* prog;
    bool found;
} MainScan;

static void main_scan_node(Node* n, void* ctx) {
    MainScan* s = ctx;
    if ((n->kind == ND_FUNCALL && !n->builtin && !n->klass) || n->kind == ND_FUNCREF) {
        Function* t = n->func ? n->func : find_plain_function(s->prog, n->name, n->len);
        s->found |= function_is_main(t);
    }
}

// プログラムが main を呼ぶか、関数値として使うか。そのときの main は
// 入口のほかに、ふつうの関数としても動く必要がある
bool program_uses_main(Function* prog) {
    MainScan s = { prog, false };
    for (Function* fn = prog; fn && !s.found; fn = fn->next) {
        if (fn_body_checked(fn)) {
            ast_walk(fn->body, main_scan_node, &s);
        }
    }
    return s.found;
}

// ---- ラムダの捕捉の借用（llvm/closures.c から使う） ----
//
// 捕捉は値のコピーだが、ラムダが生きている間に元の変数も捕捉した値も
// 書き換わらないなら、同じ実体を指していても区別できない

// ラムダの本体が、値で捕捉した変数の中身を書き換えうるか。ふつうの書き込みは
// コンパイルエラーだが、ループ変数への append は通る
bool effect_lambda_writes_captures(Function* lambda) {
    Effect e = { 0 };
    EffectScan es = { lambda, &e, true, false };
    ast_walk(lambda->body, effect_scan_node, &es);
    bool writes = e.value_captured;
    effect_free(&e);
    return writes;
}

typedef struct {
    EffectScan es;
    int offset;
    int defs;      // 変数そのものへの代入の数
    bool allow_def;
    bool shared;   // 所有を移すか、書き換えられる形で貸す
} StableScan;

static bool is_local_at(Node* n, int offset) {
    return n && n->kind == ND_LVAR && n->offset == offset;
}

static void stable_scan_node(Node* n, void* ctx) {
    StableScan* s = ctx;
    if (n->kind == ND_LVAR && n->offset == s->offset && n->move_read) {
        s->shared = true;
    }
    // 最後の参照を移した束縛は、同じ実体を別の持ち主へ渡す
    if (n->kind == ND_ASSIGN && is_local_at(n->right_child, s->offset)
            && !(n->no_bind_copy && n->left_child->kind == ND_LVAR && !n->left_child->name)) {
        s->shared = true;
    }
    if (n->transfer_kind == TRANSFER_OWNERSHIP
            && (is_local_at(n->right_child, s->offset) || is_local_at(n->args, s->offset))) {
        s->shared = true;
    }
    if (n->kind == ND_UNARY && n->op.unop == OP_ADDR && (!n->borrow_addr || n->addr_written || n->transfer_kind == TRANSFER_BORROW)
            && is_local_at(path_root(n->left_child), s->offset)) {
        s->shared = true;
    }
    // prelude の sort などは、無印の self を書き換える
    if (n->kind == ND_MCALL && n->func && n->func->param_borrow[0] != BORROW_RO
            && is_local_at(path_root(borrowed_place(n->left_child)), s->offset)
            && (fn_effect(n->func)->effect.params & 1)) {
        s->shared = true;
    }
    if (s->allow_def && n->kind == ND_ASSIGN && is_local_at(n->left_child, s->offset)) {
        s->defs++;
        return;
    }
    effect_scan_node(n, &s->es);
}

typedef struct {
    int offset;
    bool found;
} ByRefScan;

static void by_ref_scan_node(Node* n, void* ctx) {
    ByRefScan* s = ctx;
    if ((n->kind == ND_LAMBDA || n->kind == ND_FUNCREF) && n->captures) {
        for (Capture* c = n->captures; c; c = c->next) {
            s->found |= c->by_ref && !c->src_is_env && c->src_offset == s->offset;
        }
    }
}

// 借用したループ変数が指す反復対象は、effect の処理の間そのままか
static bool source_stable(Function* fn, Node* var, const Effect* e, int depth) {
    if (depth > 8 || e->unknown) {
        return false;
    }
    void* it = NULL;
    Node* source;
    while ((source = next_borrow_source(fn, var, &it))) {
        Node* root = path_root(source);
        if (root && root->kind == ND_LVAR && is_borrow_local(fn, root->offset)) {
            if (!source_stable(fn, root, e, depth + 1)) {
                return false;
            }
        } else if (place_conflicts(fn, source, e)) {
            return false;
        }
    }
    return true;
}

// node（呼び出し式か、関数の本体全体）を評価する間、fn の変数 offset の値が
// 変わらないか。allow_def なら、変数への代入が1つだけの定義は数えない
bool effect_value_stable(Function* fn, Node* node, int offset, bool allow_def) {
    ByRefScan by_ref = { offset, false };
    ast_walk(fn->body, by_ref_scan_node, &by_ref);
    if (by_ref.found) {
        return false;
    }
    int pi = layout_param_index(offset);
    bool param = pi >= 0 && pi < fn->nparams && offset == layout_param_offset(pi);
    if (param && (fn->param_borrow[pi] == BORROW_RW
            || (pi == 0 && fn->klass && type_is_value_class(fn->klass->type)))) {
        return false;
    }
    Effect e = { 0 };
    StableScan s = { { fn, &e, true, false }, offset, 0, allow_def, false };
    // 式1つを見るときは、後ろに続く文や引数を含めない
    Node* next = node->next;
    if (!allow_def) {
        node->next = NULL;
    }
    ast_walk(node, stable_scan_node, &s);
    node->next = next;
    bool stable = !s.shared && !e.value_captured && !effect_has_local(&e, offset)
        && !(param && (e.params >> pi & 1))
        && (!allow_def || s.defs <= (param ? 0 : 1));
    if (stable && is_borrow_local(fn, offset)) {
        // 本体全体を見るとき、ループ変数は反復のたびに入れ替わる
        Node var = { .kind = ND_LVAR, .offset = offset };
        stable = !allow_def && source_stable(fn, &var, &e, 0);
    }
    effect_free(&e);
    return stable;
}

// 複合代入の退避（基底と添え字の一時スロットへの代入）を外した、場所の形の写し
static Node* unstashed_place(Node* n) {
    if (n->kind == ND_ASSIGN && n->no_bind_copy) {
        return unstashed_place(n->right_child);
    }
    if (!is_path_step(n)) {
        return n;
    }
    Node* copy = malloc(sizeof(Node));
    *copy = *n;
    copy->left_child = unstashed_place(n->left_child);
    return copy;
}

// 配列の `x += y` は `x = x.__add__(y)` の形で検査してある。y の評価が x の値を
// 書き換えないなら、先に x を読んで連結するのと、y を評価してから x の末尾へ
// 足すのは同じ結果になる
static void mark_array_iadd(Node* n, void* ctx) {
    Function* fn = ctx;
    Node* add = n->right_child;
    if (n->kind != ND_ASSIGN || !n->from_opassign || !n->left_child->type
            || n->left_child->type->kind != TY_ARRAY || !add || add->kind != ND_MCALL
            || add->builtin || !add->func || !add->func->from_prelude || !add->func->klass
            || !add->func->klass->type || add->func->klass->type->kind != TY_ARRAY
            || add->func->len != 7 || memcmp(add->func->name, "__add__", 7)
            || !add->args || add->args->next) {
        return;
    }
    Effect e = { 0 };
    effect_of_list(&e, fn, add->args);
    n->iadd_candidate = !borrow_conflicts(fn, unstashed_place(n->left_child), &e);
    effect_free(&e);
}

void effect_analysis(Function* prog) {
    pinned_slot_types.count = 0;
    pinned_record_types.count = 0;
    borrowed_slot_types.count = 0;
    strict = false;
    effect_summaries(prog);
    detach_nodes(prog);

    strict = true;
    alias_capture_count = 0;
    for (int before = -1; before != alias_capture_count;) {
        before = alias_capture_count;
        for (Function* fn = prog; fn; fn = fn->next) {
            if (fn_body_checked(fn)) {
                ast_walk(fn->body, mark_alias_capture, fn);
            }
        }
    }
    effect_summaries(prog);
    detach_nodes(prog);
    for (Function* fn = prog; fn; fn = fn->next) {
        if (fn_body_checked(fn)) {
            ast_walk(fn->body, mark_array_iadd, fn);
        }
    }
}
