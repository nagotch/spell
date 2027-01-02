#include "spell.h"
#include "typecheck_internal.h"

// ジェネリクス: 型からクラスを引く class_of と、単相化（instantiate）。

Class* class_of(Type* t) {
    switch (t->kind) {
        case TY_CLASS:
            if (t->klass->tparam_count > 0) {
                if (t->targ_count == 0) {
                    error_plain("クラス`%.*s`には型引数が必要です", t->klass->len, t->klass->name);
                    // キャプチャ有効時（error_plain から戻る場合）は、
                    // 型引数なしで実体化せずテンプレート自身を返す
                    // （型変数は緩い比較で通るため、検査は続けられる）
                    return t->klass;
                }
                return instantiate(t->klass, t->targs, t->targ_count);
            }
            return t->klass;
        case TY_INT: return find_class("int", 3);
        case TY_ARRAY: {
            Class* arr = find_class("array", 5);
            if (arr && arr->tparam_count > 0) {
                // 要素型に不明な型を含む配列は空リテラル由来で中身を
                // 持たないため、不明な部分だけを int で既定化して実体
                // 化する（不明な型引数では実体化できない）。構造は保
                // つ: [[unknown]] の要素型は [int] であって int では
                // ない（潰すと `[[]] * n` の型が [int] に落ちる）
                Type* elem = type_default_unknown(t->elem);
                Type* targs[1] = { elem };
                return instantiate(arr, targs, 1);
            }
            return arr;
        }
        default: return NULL;
    }
}

Class* layout_class(Type* t) {
    // 総称型の参照はテンプレートを指すので、実体を引いてフィールド型を確定する
    return t->klass->tparam_count > 0 && t->targ_count > 0 ? class_of(t) : t->klass;
}

// 元のノード → 複製。共有されたノードを 1 度だけ複製する
static PtrMap memo;

static Function* clone_lambda_func(Function* fn, Class* tmpl, Type* targs[]);
static Node* clone_node(Node* n, Class* tmpl, Type* targs[]);
static Node* clone_stmts(Node* list, Class* tmpl, Type* targs[]);

// ---- 数値の型パラメータの条件 ----
//
// `if N == 2 { ... } else { ... }` のように、条件が整数と数値の型
// パラメータだけでできた `if` は、実体化の時点で成り立つ側だけを残す。
// 残らない側は型検査もコード生成もされないため、実体によって存在
// しないフィールド（Pos<2> の z）に触れてよく、実行時の分岐も生まれない

bool tparam_cond_op(BinOp op) {
    return op == OP_ADD || op == OP_SUB || op == OP_MUL || op == OP_EQ || op == OP_NE
        || op == OP_LT || op == OP_LE || op == OP_AND || op == OP_OR;
}

// 条件を tmpl の型引数 targs で計算する。型パラメータを含むかどうかを
// uses に立てる。計算できない式（変数や呼び出しを含む）なら false
static bool eval_tparam_cond(Node* n, Class* tmpl, Type* targs[], long* out, bool* uses) {
    if (n->kind == ND_NUM || n->kind == ND_BOOL) {
        *out = n->val;
        return true;
    }
    if (n->kind == ND_TPARAM) {
        Type var = {.kind = TY_VAR, .name = n->name, .len = n->len};
        Type* t = subst_type(&var, tmpl, targs);
        *uses = true;
        *out = t->val;
        return t->kind == TY_NUM;
    }
    long l;
    long r;
    if (n->kind == ND_UNARY && n->op.unop == OP_NOT) {
        bool ok = eval_tparam_cond(n->left_child, tmpl, targs, &l, uses);
        *out = !l;
        return ok;
    }
    if (n->kind != ND_BINOP || !tparam_cond_op(n->op.binop)
            || !eval_tparam_cond(n->left_child, tmpl, targs, &l, uses)
            || !eval_tparam_cond(n->right_child, tmpl, targs, &r, uses)) {
        return false;
    }
    switch (n->op.binop) {
        case OP_ADD: *out = (long)((unsigned long)l + (unsigned long)r); break;
        case OP_SUB: *out = (long)((unsigned long)l - (unsigned long)r); break;
        case OP_MUL: *out = (long)((unsigned long)l * (unsigned long)r); break;
        case OP_EQ: *out = l == r; break;
        case OP_NE: *out = l != r; break;
        case OP_LT: *out = l < r; break;
        case OP_LE: *out = l <= r; break;
        case OP_AND: *out = l && r; break;
        default: *out = l || r; break;
    }
    return true;
}

// クラス本体の `if` で分かれたメンバが、この実体にあるか
static bool guard_holds(Node* guard, Class* tmpl, Type* targs[]) {
    long val = 0;
    bool uses = false;
    return !guard || (eval_tparam_cond(guard, tmpl, targs, &val, &uses) && val);
}

// 実体化の時点で決まる `if` か条件式なら、残る側を taken に入れる
static bool resolve_tparam_if(Node* n, Class* tmpl, Type* targs[], Node** taken) {
    if (!n->cond || (n->kind != ND_IF && n->kind != ND_CONDITIONAL)) {
        return false;
    }
    long val;
    bool uses = false;
    if (!eval_tparam_cond(n->cond, tmpl, targs, &val, &uses) || !uses) {
        return false;
    }
    *taken = val ? n->then : n->els;
    return true;
}

// 実体化で複製したラムダ。instantiate が関数チェーンへ足す
static Function* cloned_lambdas;

// 捕捉の複製時に、元の捕捉→複製品の対応を覚えておく。
// 推移的捕捉の src_cap（外側ラムダの捕捉へのポインタ）の付け替えに使う
typedef struct {
    Capture* old;
    Capture* new;
} CapMap;

static CapMap* cap_map;
static int cap_map_cap;
static int cap_map_n = 0;

// ラムダ関数を実体化用に複製する。本体も複製し、検査状態は未検査に戻す
static Function* clone_lambda_func(Function* fn, Class* tmpl, Type* targs[]) {
    static int clone_counter = 0;
    Function* nf = calloc(1, sizeof(Function));
    *nf = *fn;
    nf->rw_borrowed = (SlotSet){0};
    nf->frozen_slots = (SlotSet){0};
    nf->next = NULL;
    nf->lambda_checked = false;
    nf->param_int_defaulted = 0;
    nf->func_type = NULL;
    for (int i = 0; i < MAX_PARAMS; i++) {
        nf->param_types[i] = subst_type(fn->param_types[i], tmpl, targs);
    }
    nf->return_type = subst_type(fn->return_type, tmpl, targs);
    char* name = malloc(48);
    snprintf(name, 48, "%s$g%d", fn->name, clone_counter++);
    nf->name = name;
    nf->len = (int)strlen(name);
    // 自分の捕捉を複製して対応表へ登録してから、本体を複製する
    // （本体中の内側ラムダが、推移的捕捉を複製品へ付け替えられるように）
    int saved_map_n = cap_map_n;
    Capture* ncap_head = NULL;
    Capture** ncap_tail = &ncap_head;
    for (Capture* c = fn->captures; c; c = c->next) {
        Capture* nc = calloc(1, sizeof(Capture));
        *nc = *c;
        nc->type = NULL;
        nc->next = NULL;
        if (c->src_cap) {
            Capture* mapped = NULL;
            for (int i = 0; i < cap_map_n; i++) {
                if (cap_map[i].old == c->src_cap) {
                    mapped = cap_map[i].new;
                    break;
                }
            }
            nc->src_cap = mapped;
        }
        if (cap_map_n == cap_map_cap) {
            cap_map_cap = cap_map_cap ? cap_map_cap * 2 : 16;
            cap_map = realloc(cap_map, (size_t)cap_map_cap * sizeof(CapMap));
        }
        cap_map[cap_map_n++] = (CapMap){c, nc};
        *ncap_tail = nc;
        ncap_tail = &nc->next;
    }
    nf->captures = ncap_head;
    nf->body = clone_stmts(fn->body, tmpl, targs);
    cap_map_n = saved_map_n;
    nf->next = cloned_lambdas;
    cloned_lambdas = nf;
    return nf;
}

// 残った側 taken の文を、外側の並び list の st の位置へ直接つないでも
// 意味が変わらないか。ブロックの中で始まる変数があると、外側の後続の
// 変数と置き場所を共有しうるため、ブロックのまま残す
static bool splice_safe(Node* taken, Node* list, Node* st) {
    if (!st->next) {
        return true;
    }
    for (Node* t = taken && taken->kind == ND_BLOCK ? taken->body : taken; t; t = t->next) {
        if (t->kind == ND_RETURN || t->kind == ND_IF) {
            continue;
        }
        if (t->kind != ND_ASSIGN) {
            return false;
        }
        bool known = t->left_child->kind == ND_MEMBER;
        for (Node* s = list; s != st && t->left_child->kind == ND_LVAR; s = s->next) {
            known = known || (s->kind == ND_ASSIGN && s->left_child->kind == ND_LVAR
                && s->left_child->offset == t->left_child->offset);
        }
        if (!known) {
            return false;
        }
    }
    return true;
}

// 文の並びを複製する。実体化で決まった `if` は、残る側の文を並びへ
// 直接つなぎ、手で書き分けた定義と同じ木にする（本体の形を見る
// 最適化が、ジェネリックなクラスにも同じように効く）
static Node* clone_stmts(Node* list, Class* tmpl, Type* targs[]) {
    Node* head = clone_node(list, tmpl, targs);
    Node** link = &head;
    for (Node* st = list; st; st = st->next) {
        Node* c = *link;
        Node* taken;
        if (!resolve_tparam_if(st, tmpl, targs, &taken) || !splice_safe(taken, list, st)) {
            link = &c->next;
            continue;
        }
        *link = c->body;
        while (*link) {
            link = &(*link)->next;
        }
        *link = c->next;
    }
    return head;
}

// n とその子を複製する。next は clone_node がつなぐ
static Node* clone_one(Node* n, Class* tmpl, Type* targs[]) {
    Node* c = calloc(1, sizeof(Node));
    *c = *n;
    ptr_map_put(&memo, n, c);
    Node* taken;
    if (n->kind == ND_TPARAM) {
        Type var = {.kind = TY_VAR, .name = n->name, .len = n->len};
        c->kind = ND_NUM;
        c->val = subst_type(&var, tmpl, targs)->val;
        c->name = NULL;
        c->len = 0;
    } else if (resolve_tparam_if(n, tmpl, targs, &taken)) {
        if (n->kind == ND_CONDITIONAL) {
            Node* value = clone_node(taken, tmpl, targs);
            *c = *value;
        } else {
            memset(c, 0, sizeof(Node));
            c->kind = ND_BLOCK;
            c->tok = n->tok;
            c->body = taken && taken->kind == ND_BLOCK
                ? clone_stmts(taken->body, tmpl, targs) : clone_node(taken, tmpl, targs);
        }
        return c;
    }
    c->type = NULL;
    c->func = NULL;
    c->klass = NULL;
    c->anno = subst_type(n->anno, tmpl, targs);
    // 構築時の明示的な型引数も、外側の型変数を含むことが
    // あるため anno と同じく置換する（個数は *c = *n で複写済み）
    for (int i = 0; i < n->ctor_targ_count && i < MAX_TPARAMS; i++) {
        c->ctor_targs[i] = subst_type(n->ctor_targs[i], tmpl, targs);
    }
    if (n->kind == ND_LAMBDA && n->func) {
        // ラムダは実体化ごとに専用の関数へ複製する（型と検査状態を共有しない）
        c->func = clone_lambda_func(n->func, tmpl, targs);
        c->name = c->func->name;
        c->len = c->func->len;
        c->captures = c->func->captures;
    }
    c->left_child = clone_node(n->left_child, tmpl, targs);
    c->right_child = clone_node(n->right_child, tmpl, targs);
    c->cond = clone_node(n->cond, tmpl, targs);
    c->then = clone_node(n->then, tmpl, targs);
    c->els = clone_node(n->els, tmpl, targs);
    c->init = clone_node(n->init, tmpl, targs);
    c->inc = clone_node(n->inc, tmpl, targs);
    c->body = n->kind == ND_BLOCK ? clone_stmts(n->body, tmpl, targs) : clone_node(n->body, tmpl, targs);
    c->args = clone_node(n->args, tmpl, targs);
    c->named_args = clone_node(n->named_args, tmpl, targs);
    c->unpack_stmt = clone_node(n->unpack_stmt, tmpl, targs);
    return c;
}

// 並びは長くなりうる（配列リテラルの要素、文の列）ので、next は再帰で辿らない
static Node* clone_node(Node* list, Class* tmpl, Type* targs[]) {
    Node* head = NULL;
    Node** link = &head;
    for (Node* n = list; n; n = n->next) {
        Node* seen = ptr_map_get(&memo, n);
        if (seen) {
            *link = seen;
            return head;
        }
        *link = clone_one(n, tmpl, targs);
        link = &(*link)->next;
    }
    *link = NULL;
    return head;
}

Node* clone_function_body(Node* body, Function** lambdas) {
    ptr_map_free(&memo);
    cloned_lambdas = NULL;
    Node* copy = clone_stmts(body, NULL, NULL);
    *lambdas = cloned_lambdas;
    cloned_lambdas = NULL;
    ptr_map_free(&memo);
    return copy;
}

static Class* instances = NULL;

// リストは宣言の逆順なので、末尾（最初の宣言）から順に詰めて並べる。
// 型引数で幅が変わるフィールドや、実体に無いフィールドの分もここで決まる
static int place_fields(Field* field) {
    if (!field) {
        return 0;
    }
    field->offset = place_fields(field->next);
    return field->offset + layout_field_bytes(field->type);
}

Class* instantiate(Class* tmpl, Type* targs[], int targ_count) {
    for (Class* c = instances; c; c = c->next) {
        if (c->origin != tmpl || c->targ_count != targ_count) {
            continue;
        }
        bool same = true;
        for (int i = 0; i < targ_count; i++) {
            if (!type_strict_equals(c->targs[i], targs[i])) {
                same = false;
                break;
            }
        }
        if (same) {
            return c;
        }
    }
    for (int i = 0; i < targ_count; i++) {
        if (tmpl->tparam_is_num[i] && targs[i]->kind == TY_NUM) {
            check_num_targ(tmpl, i, targs[i]->val, NULL);
        }
    }
    Class* inst = calloc(1, sizeof(Class));
    inst->name = tmpl->name;
    inst->len = tmpl->len;
    inst->origin = tmpl;
    inst->is_value = tmpl->is_value;
    inst->is_enum = tmpl->is_enum;
    inst->variants = tmpl->variants;
    inst->targ_count = targ_count;
    for (int i = 0; i < targ_count; i++) {
        inst->targs[i] = targs[i];
    }
    if (tmpl->type->kind == TY_ARRAY) {
        inst->type = array_type(targs[0]);
    } else {
        inst->type = calloc(1, sizeof(Type));
        inst->type->kind = TY_CLASS;
        inst->type->klass = inst;
        inst->type->targ_count = targ_count;
        for (int i = 0; i < targ_count; i++) {
            inst->type->targs[i] = targs[i];
        }
    }
    // 別名のある実体（Pos2 など）は、エラー表示でも別名で呼ぶ
    prelude_alias_name(inst->type, &inst->name, &inst->len);
    Field* ftail = NULL;
    for (Field* f = tmpl->fields; f; f = f->next) {
        if (!guard_holds(f->guard, tmpl, targs)) {
            continue;
        }
        for (Field* g = inst->fields; g; g = g->next) {
            if (g->len == f->len && !memcmp(g->name, f->name, f->len)) {
                error_plain("`%s`のフィールド`%.*s`が重複しています", type_text(inst->type), f->len, f->name);
            }
        }
        Field* nf = calloc(1, sizeof(Field));
        nf->name = f->name;
        nf->len = f->len;
        nf->is_private = f->is_private;
        nf->type = subst_type(f->type, tmpl, targs);
        if (ftail) {
            ftail->next = nf;
        } else {
            inst->fields = nf;
        }
        ftail = nf;
    }
    place_fields(inst->fields);
    inst->next = instances;
    instances = inst;
    Function* tail = functions;
    while (tail->next) {
        tail = tail->next;
    }
    Function* clone_start = tail;
    for (Function* fn = functions; fn; fn = fn->next) {
        if (fn->klass != tmpl || !guard_holds(fn->guard, tmpl, targs)) {
            continue;
        }
        Function* nf = calloc(1, sizeof(Function));
        *nf = *fn;
        nf->rw_borrowed = (SlotSet){0};
        nf->frozen_slots = (SlotSet){0};
        nf->klass = inst;
        nf->next = NULL;
        for (int i = 0; i < MAX_PARAMS; i++) {
            nf->param_types[i] = subst_type(fn->param_types[i], tmpl, targs);
        }
        nf->param_types[0] = inst->type;
        nf->return_type = subst_type(fn->return_type, tmpl, targs);
        ptr_map_free(&memo);
        nf->body = clone_stmts(fn->body, tmpl, targs);
        nf->guard = NULL;
        tail->next = nf;
        tail = nf;
        fn_index_add(nf);
    }
    // 実体化で署名が重なるメソッド同士は、再定義として止める。
    //テンプレート上は別署名でも、型引数の代入で同じ
    // 署名になりうる（例: put(T) と put(int) を持つ Box<int>）。
    // ラベルが衝突してアセンブラエラーになる前に、ここで止める
    {
        Function* stop = tail->next;
        for (Function* a = clone_start->next; a != stop; a = a->next) {
            for (Function* b = a->next; b != stop; b = b->next) {
                if (a->len == b->len && !memcmp(a->name, b->name, a->len) && sig_equal(a, b)) {
                    error_at_token(b->name_tok, "クラス`%.*s`のメソッド`%.*s`は、型引数を当てはめると同じ引数を持つ定義と重なります", tmpl->len, tmpl->name, b->len, b->name);
                }
            }
        }
    }
    while (cloned_lambdas) {
        Function* lf = cloned_lambdas;
        cloned_lambdas = lf->next;
        lf->next = NULL;
        tail->next = lf;
        tail = lf;
        fn_index_add(lf);
    }
    auto_value_class_methods(inst);
    return inst;
}

// pat の中の型変数を tmpl のパラメータ位置で引き、実引数 arg から gtargs を埋める
void unify_type(Type* pat, Type* arg, Class* tmpl, Type* gtargs[]) {
    if (!pat || !arg) {
        return;
    }
    if (pat->kind == TY_VAR) {
        for (int i = 0; i < tmpl->tparam_count; i++) {
            if (pat->len != tmpl->tparam_lens[i] || memcmp(pat->name, tmpl->tparams[i], pat->len)) {
                continue;
            }
            Type* cur = gtargs[i];
            if (!cur) {
                gtargs[i] = arg;
                return;
            }
            if (type_strict_equals(cur, arg)) {
                return;
            }
            if (type_has_unknown(cur) && !type_has_unknown(arg)) {
                gtargs[i] = arg;
                return;
            }
            if (type_has_unknown(arg)) {
                return;
            }
            if ((cur->kind == TY_INT && arg->kind == TY_INF)
                    || (cur->kind == TY_INF && arg->kind == TY_INT)) {
                gtargs[i] = &ty_inf;
                return;
            }
            error_plain("型引数を推論できません");
        }
        return;
    }
    if (pat->kind == TY_ARRAY && arg->kind == TY_ARRAY) {
        unify_type(pat->elem, arg->elem, tmpl, gtargs);
        return;
    }
    if (pat->kind == TY_TUPLE && arg->kind == TY_TUPLE
            && pat->count == arg->count) {
        for (int i = 0; i < pat->count; i++) {
            unify_type(pat->elems[i], arg->elems[i], tmpl, gtargs);
        }
        return;
    }
    if (pat->kind == TY_CLASS && arg->kind == TY_CLASS && pat->targ_count == arg->targ_count) {
        // 型引数への再帰は、同じクラス（実体化なら同じ origin）のときだけ。
        // 違うクラスの型引数から推論してはいけない
        Class* pk = pat->klass->origin ? pat->klass->origin : pat->klass;
        Class* ak = arg->klass->origin ? arg->klass->origin : arg->klass;
        if (pk == ak) {
            for (int i = 0; i < pat->targ_count; i++) {
                unify_type(pat->targs[i], arg->targs[i], tmpl, gtargs);
            }
        }
    }
}

typedef struct FuncInst FuncInst;
struct FuncInst {
    Function* tmpl;
    Type* targs[MAX_TPARAMS];
    int targ_count;
    Function* inst;
    FuncInst* next;
};
static FuncInst* func_inst_list = NULL;
static int func_inst_counter = 0;

Function* instantiate_func(Function* tmpl, Type* targs[], int targ_count) {
    for (FuncInst* fi = func_inst_list; fi; fi = fi->next) {
        if (fi->tmpl != tmpl || fi->targ_count != targ_count) {
            continue;
        }
        bool match = true;
        for (int i = 0; i < targ_count; i++) {
            if (!type_strict_equals(fi->targs[i], targs[i])) {
                match = false;
                break;
            }
        }
        if (match) {
            return fi->inst;
        }
    }
    Class dummy = {};
    dummy.tparam_count = tmpl->tparam_count;
    for (int i = 0; i < tmpl->tparam_count; i++) {
        dummy.tparams[i] = tmpl->tparams[i];
        dummy.tparam_lens[i] = tmpl->tparam_lens[i];
    }
    Function* nf = calloc(1, sizeof(Function));
    *nf = *tmpl;
    nf->rw_borrowed = (SlotSet){0};
    nf->frozen_slots = (SlotSet){0};
    nf->next = NULL;
    nf->fn_origin = tmpl;
    nf->tparam_count = 0;
    nf->fn_targ_count = targ_count;
    for (int i = 0; i < targ_count; i++) {
        nf->fn_targs[i] = targs[i];
    }
    nf->tc_done = false;
    nf->tc_in_progress = false;
    nf->tc_wanted = true;
    nf->reachable = false;
    nf->func_type = NULL;
    nf->param_int_defaulted = 0;
    char* name = malloc((size_t)tmpl->len + 32);
    snprintf(name, (size_t)tmpl->len + 32, "%.*s$gf%d", tmpl->len, tmpl->name, func_inst_counter++);
    nf->name = name;
    nf->len = (int)strlen(name);
    for (int i = 0; i < tmpl->nparams && i < MAX_PARAMS; i++) {
        nf->param_types[i] = subst_type(tmpl->param_types[i], &dummy, targs);
    }
    nf->return_type = subst_type(tmpl->return_type, &dummy, targs);
    ptr_map_free(&memo);
    cap_map_n = 0;
    cloned_lambdas = NULL;
    nf->body = clone_stmts(tmpl->body, &dummy, targs);
    // テンプレート自身の直後に繋ぐことで、typecheck の後続ループで確実に検査される
    nf->next = tmpl->next;
    tmpl->next = nf;
    fn_index_add(nf);
    for (Function* lf = cloned_lambdas; lf; ) {
        Function* next = lf->next;
        lf->next = nf->next;
        nf->next = lf;
        fn_index_add(lf);
        lf = next;
    }
    // 残すと、次のクラスの実体化が同じラムダを関数列へ繋ぎ直して循環する
    cloned_lambdas = NULL;
    FuncInst* fi = calloc(1, sizeof(FuncInst));
    fi->tmpl = tmpl;
    fi->targ_count = targ_count;
    for (int i = 0; i < targ_count; i++) {
        fi->targs[i] = targs[i];
    }
    fi->inst = nf;
    fi->next = func_inst_list;
    func_inst_list = fi;
    return nf;
}

