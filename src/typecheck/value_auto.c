#include "typecheck_internal.h"
#include "parse/parse_internal.h"

// value class の定型メソッド自動生成。
// 宣言済みの value class に対し、書かれていない
// __init__ / __eq__ / __ne__ / __lt__ / __le__ / __hash__ / __str__ / __read__
// をフィールド宣言順で合成する。通常 class には適用しない。
// 合成されたメソッドは is_auto_method = true とし、実際に呼ばれたものだけ
// 遅延検査する（比較やハッシュに対応しないフィールドを持っていても、
// 使わない限りエラーにならない）。

static Token* va_tok(Class* klass) {
    if (klass->decl_tok) {
        return klass->decl_tok;
    }
    if (klass->origin) {
        return klass->origin->decl_tok;
    }
    return NULL;
}

static Node* va_lvar(int slot, Token* tok) {
    Node* n = create_node(ND_LVAR);
    n->offset = layout_param_offset(slot);
    n->tok = tok;
    return n;
}

static Node* va_member(int slot, Field* f, Token* tok) {
    Node* n = create_node(ND_MEMBER);
    n->left_child = va_lvar(slot, tok);
    n->name = f->name;
    n->len = f->len;
    n->tok = tok;
    return n;
}

static Node* va_binop(BinOp op, Node* l, Node* r, Token* tok) {
    Node* n = create_node(ND_BINOP);
    n->op.binop = op;
    n->left_child = l;
    n->right_child = r;
    n->tok = tok;
    return n;
}

static Node* va_unary(UnaryOp op, Node* child, Token* tok) {
    Node* n = create_node(ND_UNARY);
    n->op.unop = op;
    n->left_child = child;
    n->tok = tok;
    return n;
}

static Node* va_return(Node* val, Token* tok) {
    Node* n = create_node(ND_RETURN);
    n->left_child = val;
    n->tok = tok;
    return n;
}

static Node* va_num(long v, Token* tok) {
    Node* n = create_number_node(v);
    n->tok = tok;
    return n;
}

static Node* va_assign(Node* lhs, Node* rhs, Token* tok) {
    Node* n = create_node(ND_ASSIGN);
    n->left_child = lhs;
    n->right_child = rhs;
    n->tok = tok;
    return n;
}

static Node* va_call0(const char* name, int len, Token* tok) {
    Node* n = create_node(ND_FUNCALL);
    n->name = (char*)name;
    n->len = len;
    n->tok = tok;
    return n;
}

static Node* va_mcall0(Node* recv, const char* name, int len, Token* tok) {
    Node* n = create_node(ND_MCALL);
    n->left_child = recv;
    n->name = (char*)name;
    n->len = len;
    n->tok = tok;
    return n;
}

static void append_function(Function* fn) {
    if (!functions) {
        functions = fn;
        fn_index_build(fn);
        return;
    }
    Function* tail = functions;
    while (tail->next) {
        tail = tail->next;
    }
    tail->next = fn;
    fn_index_add(fn);
}

static bool class_is_from_prelude(Class* klass) {
    Class* origin = klass->origin ? klass->origin : klass;
    for (Function* fn = functions; fn; fn = fn->next) {
        if ((fn->klass == klass || fn->klass == origin) && fn->from_prelude) {
            return true;
        }
    }
    return false;
}

static Function* make_auto_method(Class* klass, const char* name, int len,
                                  int nparams, Type* ret_type, int local_slots) {
    Function* fn = calloc(1, sizeof(Function));
    fn->name = (char*)name;
    fn->len = len;
    fn->klass = klass;
    fn->nparams = nparams;
    if (nparams) {
        fn->param_types[0] = klass->type;
        if (strcmp(name, "__init__")) {
            fn->param_borrow[0] = BORROW_RO;
        }
    }
    fn->return_type = ret_type;
    fn->is_auto_method = true;
    fn->from_prelude = class_is_from_prelude(klass);
    int max_off = local_slots > 0 ? layout_param_offset(local_slots - 1) : 0;
    fn->stack_size = layout_align_frame_bytes(max_off);
    return fn;
}

// klass->fields は parse.c が先頭挿入するため逆順で並んでいる。
// 宣言順に取り出して out へ格納し、フィールド数を返す。
static int collect_fields_decl_order(Class* klass, Field** out, int max_fields) {
    int n = 0;
    for (Field* f = klass->fields; f; f = f->next) {
        n++;
    }
    if (n > max_fields) {
        return n;
    }
    int idx = n;
    for (Field* f = klass->fields; f; f = f->next) {
        out[--idx] = f;
    }
    return n;
}

static bool has_any_method(Class* klass, const char* name, int len) {
    for (Function* fn = fn_index_bucket(name, len); fn; fn = fn->name_next) {
        if (fn->klass == klass && fn->len == len && !memcmp(fn->name, name, len)) {
            return true;
        }
    }
    return false;
}

static bool has_unary_method(Class* klass, const char* name, int len) {
    for (Function* fn = fn_index_bucket(name, len); fn; fn = fn->name_next) {
        if (fn->klass == klass && fn->len == len && !memcmp(fn->name, name, len)
                && fn->nparams == 1) {
            return true;
        }
    }
    return false;
}

static bool has_self_binary_method(Class* klass, const char* name, int len) {
    for (Function* fn = fn_index_bucket(name, len); fn; fn = fn->name_next) {
        if (fn->klass != klass || fn->len != len || memcmp(fn->name, name, len)
                || fn->nparams != 2) {
            continue;
        }
        Type* pt = fn->param_types[1];
        if (pt && pt->kind == TY_CLASS && pt->klass == klass) {
            return true;
        }
        // ジェネリックなクラスでは、型パラメータを埋めた実体と原型のどちらが
        // 引数の型に現れても、自分自身の型として扱う
        Class* origin = klass->origin ? klass->origin : klass;
        if (pt && pt->kind == TY_CLASS && pt->klass
                && (pt->klass->origin ? pt->klass->origin : pt->klass) == origin) {
            return true;
        }
    }
    return false;
}

static Function* find_matching_init(Class* klass, Field** fields, int nfields) {
    for (Function* fn = fn_index_bucket("__init__", 8); fn; fn = fn->name_next) {
        if (fn->klass != klass || fn->len != 8 || memcmp(fn->name, "__init__", 8)) {
            continue;
        }
        if (fn->nparams != nfields + 1) {
            continue;
        }
        bool ok = true;
        for (int i = 0; i < nfields; i++) {
            Type* pt = fn->param_types[i + 1];
            if (!pt || !fields[i]->type || !type_equals(pt, fields[i]->type)) {
                ok = false;
                break;
            }
        }
        if (ok) {
            return fn;
        }
    }
    return NULL;
}

static Node* make_field_read_expr(Field* f, Token* tok) {
    Type* ft = f->type;
    if (!ft) {
        return NULL;
    }
    if (ft->kind == TY_INT) {
        return va_call0("read_int", 8, tok);
    }
    if (is_str_type(ft)) {
        return va_call0("read_token", 10, tok);
    }
    if (type_equals(ft, bool_type())) {
        return va_binop(OP_NE, va_call0("read_int", 8, tok), va_num(0, tok), tok);
    }
    if (type_is_value_class(ft)) {
        Node* input = create_node(ND_INPUT);
        input->tok = tok;
        input->ctor_targ_count = 1;
        input->ctor_targs[0] = ft;
        return input;
    }
    return NULL;
}

static void gen_auto_init(Class* klass, Field** fields, int nfields) {
    if (nfields > MAX_PARAMS - 1 || has_any_method(klass, "__init__", 8)) {
        return;
    }
    Token* tok = va_tok(klass);
    Function* fn = make_auto_method(klass, "__init__", 8, nfields + 1, NULL, nfields + 1);
    Node head = {0};
    Node* cur = &head;
    for (int i = 0; i < nfields; i++) {
        fn->param_types[i + 1] = fields[i]->type;
        Node* assign = va_assign(va_member(0, fields[i], tok), va_lvar(i + 1, tok), tok);
        cur->next = assign;
        cur = assign;
    }
    fn->body = head.next;
    append_function(fn);
}

static void gen_auto_eq(Class* klass, Field** fields, int nfields) {
    if (has_self_binary_method(klass, "__eq__", 6)) {
        return;
    }
    Token* tok = va_tok(klass);
    Function* fn = make_auto_method(klass, "__eq__", 6, 2, bool_type(), 2);
    fn->param_types[1] = klass->type;
    Node* expr = NULL;
    if (nfields == 0) {
        expr = create_node(ND_BOOL);
        expr->val = 1;
        expr->tok = tok;
    } else {
        for (int i = 0; i < nfields; i++) {
            Node* cmp = va_binop(OP_EQ, va_member(0, fields[i], tok),
                                 va_member(1, fields[i], tok), tok);
            expr = expr ? va_binop(OP_AND, expr, cmp, tok) : cmp;
        }
    }
    fn->body = va_return(expr, tok);
    append_function(fn);
}

static void gen_auto_ne(Class* klass) {
    if (has_self_binary_method(klass, "__ne__", 6)) {
        return;
    }
    Token* tok = va_tok(klass);
    Function* fn = make_auto_method(klass, "__ne__", 6, 2, bool_type(), 2);
    fn->param_types[1] = klass->type;
    Node* eq = va_binop(OP_EQ, va_lvar(0, tok), va_lvar(1, tok), tok);
    fn->body = va_return(va_unary(OP_NOT, eq, tok), tok);
    append_function(fn);
}

static void gen_auto_lt(Class* klass, Field** fields, int nfields) {
    if (has_self_binary_method(klass, "__lt__", 6)) {
        return;
    }
    Token* tok = va_tok(klass);
    Function* fn = make_auto_method(klass, "__lt__", 6, 2, bool_type(), 2);
    fn->param_types[1] = klass->type;
    Node head = {0};
    Node* cur = &head;
    if (nfields == 0) {
        Node* fnode = create_node(ND_BOOL);
        fnode->val = 0;
        fnode->tok = tok;
        cur->next = va_return(fnode, tok);
    } else {
        for (int i = 0; i < nfields - 1; i++) {
            Node* ifn = create_node(ND_IF);
            ifn->cond = va_binop(OP_NE, va_member(0, fields[i], tok),
                                 va_member(1, fields[i], tok), tok);
            ifn->then = va_return(va_binop(OP_LT, va_member(0, fields[i], tok),
                                           va_member(1, fields[i], tok), tok), tok);
            ifn->tok = tok;
            cur->next = ifn;
            cur = ifn;
        }
        cur->next = va_return(va_binop(OP_LT, va_member(0, fields[nfields - 1], tok),
                                       va_member(1, fields[nfields - 1], tok), tok), tok);
    }
    fn->body = head.next;
    append_function(fn);
}

static void gen_auto_le(Class* klass) {
    if (has_self_binary_method(klass, "__le__", 6)) {
        return;
    }
    Token* tok = va_tok(klass);
    Function* fn = make_auto_method(klass, "__le__", 6, 2, bool_type(), 2);
    fn->param_types[1] = klass->type;
    Node* lt = va_binop(OP_LT, va_lvar(1, tok), va_lvar(0, tok), tok);
    fn->body = va_return(va_unary(OP_NOT, lt, tok), tok);
    append_function(fn);
}

static void gen_auto_hash(Class* klass, Field** fields, int nfields) {
    for (int i = 0; i < nfields; i++) {
        if (fields[i]->type && fields[i]->type->kind == TY_FUNC) {
            return;
        }
    }
    if (has_unary_method(klass, "__hash__", 8)) {
        return;
    }
    Token* tok = va_tok(klass);
    Function* fn = make_auto_method(klass, "__hash__", 8, 1, &ty_int, nfields == 0 ? 1 : 2);
    if (nfields == 0) {
        fn->body = va_return(va_num(5381, tok), tok);
        append_function(fn);
        return;
    }
    Node head = {0};
    Node* cur = va_assign(va_lvar(1, tok), va_num(5381, tok), tok);
    head.next = cur;
    for (int i = 0; i < nfields; i++) {
        Node* fval = va_member(0, fields[i], tok);
        if (!fields[i]->type || fields[i]->type->kind != TY_INT) {
            fval = va_mcall0(fval, "__hash__", 8, tok);
        }
        Node* step = va_binop(OP_WADD, va_binop(OP_WMUL, va_lvar(1, tok), va_num(1000000007, tok), tok),
                              fval, tok);
        Node* assign = va_assign(va_lvar(1, tok), step, tok);
        cur->next = assign;
        cur = assign;
    }
    cur->next = va_return(va_lvar(1, tok), tok);
    fn->body = head.next;
    append_function(fn);
}

static void gen_auto_str(Class* klass, Field** fields, int nfields) {
    if (has_unary_method(klass, "__str__", 7)) {
        return;
    }
    Class* str_class = find_class("str", 3);
    if (!str_class) {
        return;
    }
    Token* tok = va_tok(klass);
    Function* fn = make_auto_method(klass, "__str__", 7, 1, str_class->type, 1);
    if (nfields == 0) {
        fn->body = va_return(make_fixed_str_literal(tok, "", 0), tok);
        append_function(fn);
        return;
    }
    Node* fstr = create_node(ND_FSTR);
    fstr->tok = tok;
    Node head = {0};
    Node* cur = &head;
    for (int i = 0; i < nfields; i++) {
        if (i > 0) {
            Node* sp = make_fixed_str_literal(tok, " ", 1);
            cur->next = sp;
            cur = sp;
        }
        Node* m = va_member(0, fields[i], tok);
        cur->next = m;
        cur = m;
    }
    fstr->args = head.next;
    fn->body = va_return(fstr, tok);
    append_function(fn);
}

static void gen_auto_read(Class* klass, Field** fields, int nfields) {
    if (has_any_method(klass, "__read__", 8)) {
        return;
    }
    if (nfields > MAX_PARAMS - 1) {
        return;
    }
    if (!find_matching_init(klass, fields, nfields)) {
        return;
    }
    Token* tok = va_tok(klass);
    Node head = {0};
    Node* cur = &head;
    for (int i = 0; i < nfields; i++) {
        Node* expr = make_field_read_expr(fields[i], tok);
        if (!expr) {
            return;
        }
        cur->next = expr;
        cur = expr;
    }
    Function* fn = make_auto_method(klass, "__read__", 8, 0, klass->type, 0);
    Node* ctor = create_node(ND_FUNCALL);
    ctor->name = klass->name;
    ctor->len = klass->len;
    ctor->args = head.next;
    ctor->tok = tok;
    ctor->ctor_targ_count = klass->targ_count;
    for (int i = 0; i < klass->targ_count; i++) {
        ctor->ctor_targs[i] = klass->targs[i];
    }
    fn->body = va_return(ctor, tok);
    append_function(fn);
}

void auto_value_class_methods(Class* klass) {
    if (!klass || !klass->is_value || klass->is_enum) {
        return;
    }
    // テンプレートクラスそのものではなく、実体化後（または非ジェネリック）に生成する
    if (klass->tparam_count > 0) {
        return;
    }
    Field* fields[MAX_PARAMS];
    int nfields = collect_fields_decl_order(klass, fields, MAX_PARAMS);
    if (nfields > MAX_PARAMS) {
        return;
    }
    gen_auto_init(klass, fields, nfields);
    gen_auto_eq(klass, fields, nfields);
    gen_auto_ne(klass);
    gen_auto_lt(klass, fields, nfields);
    gen_auto_le(klass);
    gen_auto_hash(klass, fields, nfields);
    gen_auto_str(klass, fields, nfields);
    gen_auto_read(klass, fields, nfields);
}

void auto_value_class_methods_all(void) {
    for (Class* c = spell_all_classes(); c; c = c->next) {
        if (c->declared && c->is_value && c->tparam_count == 0) {
            auto_value_class_methods(c);
        }
    }
}
