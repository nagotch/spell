#include "typecheck_internal.h"

// 付け替え時の解放だけを認めるための解析。終了時の所有は呼び出し元に残る。
// 呼び出し元のフレームにある所有スロットを起点にし、rw の転送は固定点で追う。
typedef struct {
    int offset;  // 0 は、所有を確認できない場所
    int param;   // 呼び出し元の rw 引数ならその番号
} Root;

typedef struct Site {
    Function* caller;
    Function* callee;
    int param;
    Root root;
    struct Site* next;
} Site;

typedef struct Held {
    Node* expr;
    struct Held* next;
} Held;

typedef struct {
    Function* prog;
    Function* fn;
    Held* held;
    Site** sites;
} Scan;

static int rw_param(Function* fn, int offset) {
    int i = layout_param_index(offset);
    return i >= 0 && i < fn->nparams && i < MAX_PARAMS
        && offset == layout_param_offset(i) && fn->param_borrow[i] == BORROW_RW ? i : -1;
}

static bool releasable(Type* type) {
    return type && (type->kind == TY_ARRAY || type_is_owned_class(type)
        || (type->kind == TY_TUPLE && !tuple_inline_eligible(type)));
}

static Node* path_root(Node* place) {
    while (place) {
        if (place->kind == ND_RANGESUM && place->val >= 3) {
            place = place->left_child;
        } else if (place->kind == ND_INDEX && place->left_child->type
                && place->left_child->type->kind == TY_ARRAY) {
            place = place->left_child;
        } else {
            break;
        }
    }
    return place;
}

static Root ownership_root(Scan* scan, Node* place) {
    Root unknown = { 0 };
    Node* root = path_root(place);
    Function* fn = scan->fn;
    // グローバル、フィールド、捕捉、ループ変数には、別の経路から
    // 同じ値へ到達できる。無名スロットには借用中の値が入ることもある。
    if (!root || root->kind != ND_LVAR || !root->name
            || iset_has(*taint_slots_of(fn), root->offset)
            || is_borrow_local(fn, root->offset)) {
        return unknown;
    }
    int pi = rw_param(fn, root->offset);
    if (pi >= 0) {
        return (Root){ root->offset, pi };
    }
    if (root->offset <= layout_param_area_bytes(fn->nparams)) {
        return unknown;
    }
    for (DropVar* d = fn->drop_cands; d; d = d->next) {
        if (d->offset == root->offset) {
            return (Root){ root->offset, -1 };
        }
    }
    if (rw_value_class_slot(fn, root->offset, root->type)) {
        return (Root){ root->offset, -1 };
    }
    return unknown;
}

static bool address(Node* n) {
    return n->kind == ND_UNARY && n->op.unop == OP_ADDR;
}

// 式中の仮置きや、引数評価中に残る生の読み取りを調べる。
static bool may_hold(Node* n) {
    Type* type = n->type;
    return address(n) || ((!type || type->kind == TY_ADDR || type->kind == TY_UNKNOWN
        || type->kind == TY_VAR || releasable(type) || type_is_owned_class(type))
        && !temp_is_producer(n));
}

static bool mentions(Function* fn, Node* n, int offset) {
    if (!n || n->kind == ND_LAMBDA) {
        return false;
    }
    if (n->kind == ND_LVAR && (n->offset == offset
            || (n->name && is_borrow_local(fn, n->offset)))) {
        return true;
    }
    Node* children[] = { n->left_child, n->right_child, n->cond, n->then,
                         n->els, n->init, n->inc, n->reresolve };
    for (size_t i = 0; i < sizeof(children) / sizeof(children[0]); i++) {
        if (mentions(fn, children[i], offset)) {
            return true;
        }
    }
    for (Node* a = n->args; a; a = a->next) {
        if (mentions(fn, a, offset)) {
            return true;
        }
    }
    for (Node* s = n->body; s; s = s->next) {
        if (mentions(fn, s, offset)) {
            return true;
        }
    }
    return false;
}

static Node* borrowed_place(Node* arg) {
    if (address(arg)) {
        return arg->left_child;
    }
    return arg->kind == ND_RANGESUM && arg->val >= 3 ? arg : NULL;
}

static bool overlaps(Scan* scan, Root root, Node* e) {
    Root other = ownership_root(scan, e);
    if (!other.offset) {
        return true;
    }
    return other.offset == root.offset || (other.param >= 0 && root.param >= 0);
}

static void scan_call(Scan* scan, Node* call) {
    Function* callee = call->kind == ND_VCALL ? call->vcall_target : call->func;
    if (!callee) {
        if (call->kind != ND_VCALL && !call->builtin && !call->klass && call->name) {
            for (Function* fn = scan->prog; fn; fn = fn->next) {
                if (fn->len == call->len && !memcmp(fn->name, call->name, fn->len)) {
                    fn->rw_exclusive = 0;
                }
            }
        }
        return;
    }
    if (!callee->rw_exclusive) {
        return;
    }
    bool method = call->kind == ND_MCALL;
    int first = method || (call->kind == ND_FUNCALL && call->klass) ? 1 : 0;
    Node* args[MAX_PARAMS] = { 0 };
    if (method) {
        args[0] = call->left_child;
    }
    int i = first;
    for (Node* a = call->args; a && i < MAX_PARAMS; a = a->next) {
        args[i++] = a;
    }
    for (i = 0; i < callee->nparams && i < MAX_PARAMS; i++) {
        if (!(callee->rw_exclusive >> i & 1)) {
            continue;
        }
        Node* place = args[i] ? borrowed_place(args[i]) : NULL;
        Root root = ownership_root(scan, place);
        bool safe = root.offset != 0;
        for (Held* h = scan->held; safe && h; h = h->next) {
            safe = !mentions(scan->fn, h->expr, root.offset);
        }
        for (int j = 0; safe && j < MAX_PARAMS && j < callee->nparams; j++) {
            Node* other = args[j];
            if (j != i && other && may_hold(other)) {
                Node* place = borrowed_place(other);
                safe = !overlaps(scan, root, place ? place : other);
            }
        }
        if (!safe) {
            callee->rw_exclusive &= ~(UINT64_C(1) << i);
        } else if (root.param >= 0) {
            Site* site = calloc(1, sizeof(Site));
            *site = (Site){ scan->fn, callee, i, root, *scan->sites };
            *scan->sites = site;
        }
    }
}

static void scan_list(Scan* scan, Node* n, bool statements);

static void scan_node(Scan* scan, Node* n) {
    if (!n || n->kind == ND_LAMBDA) {
        return;
    }
    Held* saved = scan->held;
    int npins = 0;
    for (Node* p = n->loop_pins; p; p = p->next) {
        npins++;
    }
    Held pins[npins ? npins : 1];
    int i = 0;
    for (Node* p = n->loop_pins; p; p = p->next) {
        pins[i] = (Held){ p, scan->held };
        scan->held = &pins[i++];
    }
    if (n->kind == ND_FUNCALL || n->kind == ND_MCALL || n->kind == ND_VCALL) {
        scan_call(scan, n);
    }
    // バックエンドによる評価順の差を吸収するため、同じ式の兄弟は
    // 生の値を持ちうる限り、互いの評価中も生きているものとして扱う。
    Node* children[] = { n->left_child, n->right_child, n->cond, n->then,
                         n->els, n->init, n->inc, n->reresolve };
    enum { NCHILDREN = sizeof(children) / sizeof(children[0]) };
    for (i = 0; i < NCHILDREN; i++) {
        Held* before = scan->held;
        Held held[NCHILDREN];
        for (int j = 0; j < NCHILDREN; j++) {
            if (i != j && children[j] && may_hold(children[j])
                    && n->kind != ND_WHILE && n->kind != ND_IF && n->kind != ND_BLOCK
                    && (n->kind != ND_ASSIGN || n->opassign_hoisted || j == 1)) {
                held[j] = (Held){ children[j], scan->held };
                scan->held = &held[j];
            }
        }
        scan_node(scan, children[i]);
        scan->held = before;
    }
    Held* before_args = scan->held;
    Held receiver = { n->left_child, before_args };
    if (n->kind == ND_MCALL && may_hold(n->left_child)) {
        scan->held = &receiver;
    }
    // 複数代入の元の引数列は、退避代入へ展開済み。
    if (!(n->kind == ND_BLOCK && n->multi_assign)) {
        scan_list(scan, n->args, false);
    }
    scan->held = before_args;
    scan_list(scan, n->body, true);
    scan->held = saved;
}

static void scan_list(Scan* scan, Node* n, bool statements) {
    Held* saved = scan->held;
    // 退避スロットの値はブロックの後続文で使われる。
    for (; n; n = n->next) {
        scan_node(scan, n);
        Node* held = n;
        if (statements) {
            held = n->kind == ND_ASSIGN && n->left_child->kind == ND_LVAR
                && !n->left_child->name ? n->right_child : NULL;
        }
        if (held && n->next && may_hold(held)) {
            Held entry = { held, scan->held };
            scan->held = &entry;
            scan_list(scan, n->next, statements);
            break;
        }
    }
    scan->held = saved;
}

void rw_drop_analysis(Function* prog) {
    bool any = false;
    for (Function* fn = prog; fn; fn = fn->next) {
        fn->rw_exclusive = 0;
        if (!fn_body_checked(fn) || (fn->len > 2 && !memcmp(fn->name, "__", 2))) {
            continue;
        }
        for (int i = 0; i < fn->nparams && i < MAX_PARAMS; i++) {
            Type* type = fn->param_types[i];
            if (fn->param_borrow[i] == BORROW_RW && releasable(type)
                    && (!type_is_value_class(type) || is_str_type(type)
                        || rw_value_class_slot(fn, layout_param_offset(i), type))
                    && !iset_has(*taint_slots_of(fn), layout_param_offset(i))) {
                fn->rw_exclusive |= UINT64_C(1) << i;
                any = true;
            }
        }
    }
    if (!any) {
        return;
    }
    Site* sites = NULL;
    for (Function* fn = prog; fn; fn = fn->next) {
        if (fn_body_checked(fn)) {
            Scan scan = { .prog = prog, .fn = fn, .sites = &sites };
            scan_list(&scan, fn->body, true);
        }
    }
    for (bool changed = true; changed;) {
        changed = false;
        for (Site* s = sites; s; s = s->next) {
            uint64_t bit = UINT64_C(1) << s->param;
            if ((s->callee->rw_exclusive & bit)
                    && !(s->caller->rw_exclusive >> s->root.param & 1)) {
                s->callee->rw_exclusive &= ~bit;
                changed = true;
            }
        }
    }
    while (sites) {
        Site* next = sites->next;
        free(sites);
        sites = next;
    }
}
