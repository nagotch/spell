#include "typecheck_internal.h"
#include "parse/parse_internal.h"

// ---- 書き込み先の規則 ----
//
// 代入・複合代入・chmin / chmax・交換・rw 引数・for の書き戻し・
// 配列を書き換えるメソッドの受け手は、どれも「場所」へ書く。
// クラスの添え字（`x[k]`）をまたぐ場所は、次の順で解決する。
//  - `__at__`（`-> rw V`）があれば `*x.__at__(k)` に置き換える。
//    `__at__` の戻り値はアドレスなので、以後は通常の場所になる
//  - `__setitem__` だけなら、読み出して変更し、書き戻す
//  - どちらも無ければコンパイルエラー
// 右辺とキーは先に評価し、場所は最後に取る（`__at__` が入れ物を
// 再配置しても、古いアドレスを使わない）

static bool value_like(Type* t) {
    return t && (t->kind == TY_ARRAY || is_str_type(t) || type_is_value_class(t));
}

static bool is_view(const Node* n) {
    return n && n->place_done && n->kind == ND_UNARY && n->op.unop == OP_DEREF;
}

static Function* place_method(Class* klass, const char* name, int nparams) {
    Function* fn = find_callable_arity(klass, (char*)name, (int)strlen(name), nparams);
    return fn && fn->nparams == nparams ? fn : NULL;
}

// 式を検査せずに、場所の連鎖の型だけを調べる。分からなければ NULL
static Type* peek_type(Node* n) {
    if (!n) {
        return NULL;
    }
    switch (n->kind) {
        case ND_LVAR:
            return tc_slot_type(layout_frame_slot_index(n->offset));
        case ND_GVAR: {
            Type* t = find_global_type(n);
            return t->kind == TY_UNKNOWN ? NULL : t;
        }
        case ND_CAPVAR: {
            Capture* c = find_current_capture(n->offset);
            return c ? c->type : NULL;
        }
        case ND_MEMBER: {
            Type* obj = peek_type(n->left_child);
            if (!obj || obj->kind != TY_CLASS) {
                return NULL;
            }
            for (Field* f = class_of(obj)->fields; f; f = f->next) {
                if (f->len == n->len && !memcmp(f->name, n->name, f->len)) {
                    return f->type;
                }
            }
            return NULL;
        }
        case ND_INDEX: {
            Type* base = peek_type(n->left_child);
            if (!base) {
                return NULL;
            }
            if (base->kind == TY_ARRAY) {
                return elem_value_type(base->elem);
            }
            if (base->kind == TY_TUPLE) {
                long i;
                if (n->right_child->kind != ND_NUM) {
                    return NULL;
                }
                i = n->right_child->val;
                return i >= 0 && i < base->count ? base->elems[i] : NULL;
            }
            if (base->kind == TY_CLASS) {
                Function* get = place_method(class_of(base), "__getitem__", 2);
                Type* ret = get ? checked_return_type(get) : NULL;
                return ret && ret->kind != TY_UNKNOWN ? ret : NULL;
            }
            return NULL;
        }
        case ND_TINDEX:
            return n->type;
        case ND_UNARY:
            if (n->op.unop == OP_DEREF) {
                if (n->place_done) {
                    return n->type;
                }
                Type* t = peek_type(n->left_child);
                return t && t->kind == TY_ADDR ? t->elem : NULL;
            }
            return NULL;
        default:
            return NULL;
    }
}

// final は「この段そのものが場所でなければならない」か。添え字の
// 代入先は `__setitem__` が受けるので偽
static bool needs_lowering(Node* n, bool final) {
    if (!n || is_view(n)) {
        return false;
    }
    if (n->kind == ND_MEMBER) {
        return needs_lowering(n->left_child, false);
    }
    if (n->kind != ND_INDEX) {
        return false;
    }
    Type* base = peek_type(n->left_child);
    if (needs_lowering(n->left_child, value_like(base))) {
        return true;
    }
    return final && base && base->kind == TY_CLASS;
}

bool place_needs_lowering(Node* target, PlaceUse use) {
    if (!target || is_view(target)) {
        return false;
    }
    if (use != PLACE_STORE) {
        return needs_lowering(target, true);
    }
    if (needs_lowering(target, false)) {
        return true;
    }
    // `__setitem__` が無く `__at__` だけのクラスへの代入
    if (target->kind != ND_INDEX) {
        return false;
    }
    Type* base = peek_type(target->left_child);
    if (!base || base->kind != TY_CLASS) {
        return false;
    }
    Class* klass = class_of(base);
    return !place_method(klass, "__setitem__", 3) && place_method(klass, "__at__", 2);
}

void place_init(Lowering* lw) {
    memset(lw, 0, sizeof(*lw));
    lw->pre_tail = &lw->pre;
}

static void add_pre(Lowering* lw, Node* stmt) {
    *lw->pre_tail = stmt;
    lw->pre_tail = &stmt->next;
}

static void add_drop(Lowering* lw, int off, Type* type) {
    if (type->kind != TY_ARRAY && !is_str_type(type)) {
        return;
    }
    DropVar* drop = calloc(1, sizeof(DropVar));
    drop->offset = off;
    drop->type = type;
    drop->next = lw->drops;
    lw->drops = drop;
}

static Node* dup_node(Node* n) {
    Node* c = create_node(n->kind);
    *c = *n;
    c->next = NULL;
    return c;
}

// 下ろした場所をもう1か所で使うための複製。動的な部分は一時スロット
// の読みになっているので、式を2回評価しても副作用は無い
Node* place_dup(Node* n) {
    Node* c = dup_node(n);
    if (n->kind == ND_INDEX || n->kind == ND_MEMBER) {
        c->left_child = place_dup(n->left_child);
        if (n->kind == ND_INDEX) {
            c->right_child = place_dup(n->right_child);
        }
    }
    return c;
}

// 式を1回だけ評価して一時スロットに置き、読みノードを返す。
// expr は未検査でよい。own は値を複製して持つか（場所の借用なら偽）
Node* place_hoist(Lowering* lw, Node* expr, Type* expected, bool own) {
    Token* tok = expr->tok;
    expr->next = NULL;
    expected_type = expected;
    Type* t = check_node(expr);
    expected_type = NULL;
    reject_void_value(expr, t);
    if (expected && expected->kind == TY_INF && t->kind == TY_INT) {
        Node* wide = create_node(ND_WIDEN);
        wide->left_child = expr;
        wide->type = &ty_inf;
        wide->tok = tok;
        expr = wide;
        t = &ty_inf;
    }
    int off = tc_temp_slot();
    if (own) {
        expr = bind_copy(expr, t);
        add_drop(lw, off, t);
    }
    // 検査済み。文の列として検査し直すときに二重に書き換えない
    expr->type = t;
    expr->place_done = true;
    Node* assign = tc_slot_assign(off, expr, t, tok);
    assign->no_bind_copy = true;
    add_pre(lw, assign);
    return tc_slot_node(off, t, tok);
}

static bool is_constant_key(Node* n) {
    return n->kind == ND_NUM || n->kind == ND_BOOL;
}

static Node* make_index(Node* base, Node* key, Token* tok) {
    Node* n = create_node(ND_INDEX);
    n->left_child = base;
    n->right_child = key;
    n->tok = tok;
    return n;
}

// `*base.__at__(key)` を検査済みの形で作る
static Node* make_view(Node* base, Node* key, Token* tok) {
    Node* call = create_node(ND_MCALL);
    call->left_child = base;
    call->name = "__at__";
    call->len = 6;
    call->args = key;
    call->tok = tok;
    Type* t = check_node(call);
    call->place_done = true;
    Node* view = create_node(ND_UNARY);
    view->op.unop = OP_DEREF;
    view->left_child = call;
    view->tok = tok;
    view->type = t->kind == TY_ADDR && t->elem ? t->elem : &ty_unknown;
    view->place_done = true;
    return view;
}

static Node* lower_step(Node* n, bool need, bool final, Lowering* lw, bool copy_final) {
    if (is_view(n)) {
        return n;
    }
    if (n->kind == ND_MEMBER) {
        Node* c = dup_node(n);
        c->left_child = lower_step(n->left_child, false, false, lw, copy_final);
        return c;
    }
    if (n->kind == ND_LVAR || n->kind == ND_GVAR || n->kind == ND_CAPVAR) {
        return dup_node(n);
    }
    if (n->kind != ND_INDEX) {
        // 呼び出し結果などの一時値は、クラス（参照）なら書き込める
        Node* root = place_hoist(lw, n, NULL, false);
        if (need && value_like(root->type)) {
            error_node(n, "一時値には書き込めません（変数に入れてから書き換えてください）");
        }
        return root;
    }
    Type* bt = peek_type(n->left_child);
    Node* base = lower_step(n->left_child, value_like(bt), false, lw, copy_final);
    Node* key = n->right_child;
    Class* klass = bt && bt->kind == TY_CLASS ? class_of(bt) : NULL;
    if (!is_constant_key(key)) {
        Function* get = klass ? place_method(klass, "__getitem__", 2) : NULL;
        key = place_hoist(lw, key, get ? get->param_types[1] : NULL, false);
    }
    if (!klass || !need) {
        return make_index(base, key, n->tok);
    }
    bool at = place_method(klass, "__at__", 2);
    bool set = place_method(klass, "__setitem__", 3);
    if (at && !(final && copy_final)) {
        return make_view(base, key, n->tok);
    }
    if (!at && !set) {
        error_node(n, "`%s`型の要素は書き換えられません（`__at__` か `__setitem__` が必要です）", type_text(bt));
        return make_index(base, key, n->tok);
    }
    // 読み出して変更し、書き戻す
    Node* read = set ? make_index(place_dup(base), place_dup(key), n->tok)
        : make_view(place_dup(base), place_dup(key), n->tok);
    Node* tmp = place_hoist(lw, read, NULL, true);
    Node* store = create_node(ND_ASSIGN);
    store->left_child = set ? make_index(place_dup(base), place_dup(key), n->tok)
        : make_view(place_dup(base), place_dup(key), n->tok);
    store->right_child = place_dup(tmp);
    store->tok = n->tok;
    // 外側の段の書き戻しは内側の後に行う
    store->next = lw->post;
    lw->post = store;
    return tmp;
}

Node* place_lower(Node* target, PlaceUse use, Lowering* lw) {
    bool final = use != PLACE_STORE;
    // `__at__` だけのクラスへの代入は、代入先そのものが場所になる
    if (use == PLACE_STORE && target->kind == ND_INDEX) {
        Type* bt = peek_type(target->left_child);
        if (bt && bt->kind == TY_CLASS && !place_method(class_of(bt), "__setitem__", 3)
                && place_method(class_of(bt), "__at__", 2)) {
            final = true;
        }
    }
    return lower_step(target, final, final, lw, use == PLACE_BORROW);
}

// prefix の文、本体、書き戻しを1つのブロックにする。本体が値を持つ
// ときは一時スロットに受けて、書き戻しの後でブロックの値にする
Type* place_finish(Node* node, Lowering* lw, Node* body) {
    Node* next = node->next;
    Token* tok = node->tok;
    for (Node* s = lw->pre; s; s = s->next) {
        check_node(s);
    }
    Type* t = check_node(body);
    Node* head = lw->pre;
    Node** tail = &head;
    while (*tail) {
        tail = &(*tail)->next;
    }
    Node* value = NULL;
    if (lw->post && t->kind != TY_VOID && t->kind != TY_UNKNOWN) {
        int off = tc_temp_slot();
        // str の結果は共有数を1つ持って受け手へ渡す
        Node* save = tc_slot_assign(off, is_str_type(t) ? bind_copy(body, t) : body, t, tok);
        save->no_bind_copy = true;
        *tail = save;
        value = tc_slot_node(off, t, tok);
    } else {
        *tail = body;
    }
    tail = &(*tail)->next;
    for (Node* s = lw->post; s; ) {
        Node* following = s->next;
        s->next = NULL;
        check_node(s);
        *tail = s;
        tail = &s->next;
        s = following;
    }
    *tail = value;
    bool str_result = is_str_type(t) && (value || expr_is_fresh(body));
    memset(node, 0, sizeof(Node));
    node->str_result_block = str_result;
    node->kind = ND_BLOCK;
    node->tok = tok;
    node->body = head;
    node->type = t;
    node->next = next;
    node->scope_drops = lw->drops;
    node->place_done = true;
    return t;
}

// 配列を書き換えるメソッドか（append と、`ro self` でないもの）
static bool mutates_array(Type* recv, const char* name, int len) {
    if (!recv || recv->kind != TY_ARRAY) {
        return false;
    }
    if (len == 6 && !memcmp(name, "append", 6)) {
        return true;
    }
    Class* classes[] = { class_of(recv), find_class("__array_ext", 11) };
    for (int i = 0; i < 2; i++) {
        Function* fn = classes[i] ? find_callable(classes[i], (char*)name, len) : NULL;
        if (fn) {
            return fn->param_borrow[0] != BORROW_RO;
        }
    }
    return false;
}

// Dict の要素そのものへの呼び出しは、専用の経路（check_mcall_dict_elem）が
// 書き戻す
static bool is_dict_element(Node* n) {
    if (n->kind != ND_INDEX) {
        return false;
    }
    Type* base = peek_type(n->left_child);
    if (!base || base->kind != TY_CLASS || needs_lowering(n->left_child, value_like(base))) {
        return false;
    }
    Class* klass = class_of(base);
    return class_has_lang(klass, "dict");
}

// 配列を書き換える受け手を下ろす必要があるか
bool place_receiver_needs_lowering(Node* recv, const char* name, int len) {
    if (is_view(recv) || recv->kind != ND_INDEX || is_dict_element(recv)
            || place_borrow_kind(recv) == BORROW_RO || unmarked_param_root(current_fn, recv)) {
        return false;
    }
    return needs_lowering(recv, true) && mutates_array(peek_type(recv), name, len);
}

Type* place_peek_type(Node* n) {
    return peek_type(n);
}

bool place_value_like(Type* t) {
    return value_like(t);
}
