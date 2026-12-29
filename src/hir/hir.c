#include "hir.h"
#include <stdio.h>
#include <string.h>

typedef struct HirLowerer {
    CompileContext* ctx;
    Function* all_fns;
    HirFunc* cur_fn;
} HirLowerer;

static HirExpr* lower_expr(HirLowerer* l, Node* n);
static HirStmt* lower_stmt(HirLowerer* l, Node* n);
static HirStmt* lower_stmt_list(HirLowerer* l, Node* list);

static HirExpr* new_expr(HirLowerer* l, HirExprKind kind, Node* src) {
    HirExpr* e = arena_calloc(&l->ctx->arena, 1, sizeof(HirExpr));
    e->kind = kind;
    e->type = src ? src->type : NULL;
    e->tok = src ? src->tok : NULL;
    return e;
}

static HirStmt* new_stmt(HirLowerer* l, HirStmtKind kind, Node* src) {
    HirStmt* s = arena_calloc(&l->ctx->arena, 1, sizeof(HirStmt));
    s->kind = kind;
    s->tok = src ? src->tok : NULL;
    return s;
}

static void record_local(HirFunc* fn, int offset) {
    for (int i = 0; i < fn->local_count; i++) {
        if (fn->local_offsets[i] == offset) {
            return;
        }
    }
    if (fn->local_count < 256) {
        fn->local_offsets[fn->local_count++] = offset;
    } else {
        fn->has_opaque = true;
    }
}

static bool is_scalar_int_type(Type* t) {
    if (!t) {
        return false;
    }
    if (t->kind == TY_INT) {
        return true;
    }
    if (t->kind == TY_CLASS && t->klass && t->klass->len == 4 &&
        memcmp(t->klass->name, "bool", 4) == 0) {
        return true;
    }
    return false;
}

static bool is_scalar_or_void_type(Type* t) {
    return !t || t->kind == TY_VOID || is_scalar_int_type(t);
}

static bool is_simple_binop(BinOp op) {
    switch (op) {
        case OP_ADD:
        case OP_SUB:
        case OP_MUL:
        case OP_DIV:
        case OP_MOD:
        case OP_EQ:
        case OP_NE:
        case OP_LT:
        case OP_LE:
        case OP_BITAND:
        case OP_BITOR:
        case OP_BITXOR:
        case OP_SHL:
        case OP_SHR:
            return true;
        default:
            return false;
    }
}

static bool is_simple_unary(UnaryOp op) {
    return op == OP_NOT || op == OP_BITNOT || op == OP_POPCOUNT || op == OP_CTZ
        || op == OP_CTZNZ;
}

static bool is_safe_assign_lhs(Node* lhs) {
    if (!lhs) {
        return false;
    }
    if (lhs->kind == ND_LVAR) {
        if (lhs->reresolve || lhs->drop_old || lhs->gen_flag_off) {
            return false;
        }
        return true;
    }
    return false;
}

static HirExpr* make_opaque_expr(HirLowerer* l, Node* n) {
    l->cur_fn->has_opaque = true;
    HirExpr* e = new_expr(l, HIR_EXPR_OPAQUE, n);
    e->as.opaque.node = n;
    return e;
}

static HirStmt* make_opaque_stmt(HirLowerer* l, Node* n) {
    l->cur_fn->has_opaque = true;
    HirStmt* s = new_stmt(l, HIR_STMT_OPAQUE, n);
    s->as.opaque = n;
    return s;
}

static bool is_ptr_param_type(Type* t) {
    return t && (t->kind == TY_CLASS || t->kind == TY_ARRAY);
}

static bool is_safe_ptr_param(HirFunc* fn, int pidx) {
    if (!fn || pidx < 0 || pidx >= fn->nparams) return false;
    Type* pt = fn->params[pidx].type;
    if (!pt) return false;
    if (fn->is_method && pidx == 0 && pt->kind == TY_CLASS) return true;
    if (pt->kind == TY_CLASS && !(pt->klass && pt->klass->len == 4 && memcmp(pt->klass->name, "bool", 4) == 0)) {
        return true;
    }
    if (pt->kind == TY_ARRAY &&
        (fn->params[pidx].borrow == BORROW_RO ||
         (fn->origin && (fn->origin->implicit_ro_params & (1ULL << pidx))))) {
        return true;
    }
    return false;
}

static HirExpr* lower_ptr_base(HirLowerer* l, Node* n) {
    if (!n || n->kind != ND_LVAR || n->reresolve || n->drop_old || n->gen_flag_off) {
        return NULL;
    }
    int pidx = layout_param_index(n->offset);
    if (!is_safe_ptr_param(l->cur_fn, pidx) ||
        l->cur_fn->params[pidx].borrow == BORROW_RW) {
        return NULL;
    }
    HirExpr* e = new_expr(l, HIR_EXPR_LVAR, n);
    e->as.lvar.offset = n->offset;
    e->as.lvar.param_idx = pidx;
    e->as.lvar.is_rw_param = false;
    return e;
}

static HirExpr* lower_expr(HirLowerer* l, Node* n) {
    if (!n) {
        return NULL;
    }
    // Nodes with side-channel codegen metadata stay opaque until fully migrated
    if (n->gen_flag_off || n->drop_old || n->drop_frees ||
        n->drop_box || n->drop_veto || n->reresolve || n->temp_offset ||
        n->multi_save || n->multi_bind || n->multi_free || n->multi_move) {
        return make_opaque_expr(l, n);
    }

    switch (n->kind) {
        case ND_NUM: {
            HirExpr* e = new_expr(l, HIR_EXPR_NUM, n);
            e->as.num = n->val;
            return e;
        }
        case ND_BOOL: {
            HirExpr* e = new_expr(l, HIR_EXPR_BOOL, n);
            e->as.num = n->val ? 1 : 0;
            return e;
        }
        case ND_LVAR: {
            if (!is_scalar_int_type(n->type)) {
                return make_opaque_expr(l, n);
            }
            int pidx = layout_param_index(n->offset);
            bool is_rw = false;
            if (pidx >= 0 && pidx < l->cur_fn->nparams) {
                if (l->cur_fn->params[pidx].borrow == BORROW_RW) {
                    l->cur_fn->has_rw_param = true;
                    is_rw = true;
                }
            } else {
                pidx = -1;
                record_local(l->cur_fn, n->offset);
            }
            HirExpr* e = new_expr(l, HIR_EXPR_LVAR, n);
            e->as.lvar.offset = n->offset;
            e->as.lvar.param_idx = pidx;
            e->as.lvar.is_rw_param = is_rw;
            return e;
        }
        case ND_LEN: {
            HirExpr* base = lower_ptr_base(l, n->left_child);
            if (!base || !n->left_child->type || n->left_child->type->kind != TY_ARRAY) {
                return make_opaque_expr(l, n);
            }
            HirExpr* e = new_expr(l, HIR_EXPR_FIELD, n);
            e->as.field.base = base;
            e->as.field.offset = -layout_word_bytes();
            return e;
        }
        case ND_MEMBER: {
            if (n->func || !is_scalar_int_type(n->type)) {
                return make_opaque_expr(l, n);
            }
            HirExpr* base = lower_ptr_base(l, n->left_child);
            if (!base || !n->left_child->type || n->left_child->type->kind != TY_CLASS) {
                return make_opaque_expr(l, n);
            }
            HirExpr* e = new_expr(l, HIR_EXPR_FIELD, n);
            e->as.field.base = base;
            e->as.field.offset = n->offset;
            return e;
        }
        case ND_GVAR: {
            if (!is_scalar_int_type(n->type) || !n->name || n->len <= 0) {
                l->cur_fn->has_gvar = true;
                return make_opaque_expr(l, n);
            }
            l->cur_fn->has_gvar = true;
            HirExpr* e = new_expr(l, HIR_EXPR_GVAR, n);
            e->as.gvar.name = n->name;
            e->as.gvar.len = n->len;
            return e;
        }
        case ND_BINOP: {
            if (!is_simple_binop(n->op.binop)) {
                return make_opaque_expr(l, n);
            }
            if (!n->left_child || !n->right_child ||
                !is_scalar_int_type(n->left_child->type) ||
                !is_scalar_int_type(n->right_child->type) ||
                !is_scalar_int_type(n->type)) {
                return make_opaque_expr(l, n);
            }
            // Shift error checks in debug mode stay opaque for exact location reporting
            if ((n->op.binop == OP_SHL || n->op.binop == OP_SHR) && l->ctx->debug_mode) {
                return make_opaque_expr(l, n);
            }
            HirExpr* e = new_expr(l, HIR_EXPR_BINOP, n);
            e->as.binop.op = n->op.binop;
            e->as.binop.lhs = lower_expr(l, n->left_child);
            e->as.binop.rhs = lower_expr(l, n->right_child);
            return e;
        }
        case ND_UNARY: {
            if (!is_simple_unary(n->op.unop) || !n->left_child ||
                !is_scalar_int_type(n->left_child->type)) {
                return make_opaque_expr(l, n);
            }
            HirExpr* e = new_expr(l, HIR_EXPR_UNARY, n);
            e->as.unary.op = n->op.unop;
            e->as.unary.operand = lower_expr(l, n->left_child);
            return e;
        }
        case ND_CONDITIONAL: {
            if (!n->cond || !n->then || !n->els ||
                !is_scalar_int_type(n->type) ||
                !is_scalar_int_type(n->cond->type)) {
                return make_opaque_expr(l, n);
            }
            HirExpr* e = new_expr(l, HIR_EXPR_COND, n);
            e->as.cond.cond = lower_expr(l, n->cond);
            e->as.cond.then_e = lower_expr(l, n->then);
            e->as.cond.else_e = lower_expr(l, n->els);
            return e;
        }
        case ND_ASSIGN: {
            if (!n->left_child || !n->right_child ||
                !is_scalar_int_type(n->left_child->type) ||
                !is_scalar_int_type(n->right_child->type)) {
                return make_opaque_expr(l, n);
            }
            if (n->left_child->kind == ND_MEMBER && !n->left_child->func) {
                if (n->left_child->reresolve || n->left_child->drop_old ||
                    n->left_child->gen_flag_off) {
                    return make_opaque_expr(l, n);
                }
                HirExpr* base = lower_ptr_base(l, n->left_child->left_child);
                if (!base || !n->left_child->left_child->type ||
                    n->left_child->left_child->type->kind != TY_CLASS) {
                    return make_opaque_expr(l, n);
                }
                HirExpr* e = new_expr(l, HIR_EXPR_ASSIGN, n);
                e->as.assign.base = base;
                e->as.assign.offset = n->left_child->offset;
                e->as.assign.rhs = lower_expr(l, n->right_child);
                return e;
            }
            if (n->left_child->kind == ND_GVAR) {
                if (n->left_child->reresolve || n->left_child->drop_old ||
                    n->left_child->gen_flag_off || !n->left_child->name ||
                    n->left_child->len <= 0) {
                    return make_opaque_expr(l, n);
                }
                l->cur_fn->has_gvar = true;
                HirExpr* e = new_expr(l, HIR_EXPR_ASSIGN, n);
                e->as.assign.is_global = true;
                e->as.assign.gname = n->left_child->name;
                e->as.assign.glen = n->left_child->len;
                e->as.assign.rhs = lower_expr(l, n->right_child);
                return e;
            }
            if (!is_safe_assign_lhs(n->left_child)) {
                return make_opaque_expr(l, n);
            }
            int off = n->left_child->offset;
            int pidx = layout_param_index(off);
            bool is_rw = false;
            if (pidx >= 0 && pidx < l->cur_fn->nparams) {
                if (l->cur_fn->params[pidx].borrow == BORROW_RW) {
                    l->cur_fn->has_rw_param = true;
                    is_rw = true;
                }
            } else {
                record_local(l->cur_fn, off);
            }
            HirExpr* e = new_expr(l, HIR_EXPR_ASSIGN, n);
            e->as.assign.is_global = false;
            e->as.assign.offset = off;
            e->as.assign.gname = is_rw ? (const char*)(intptr_t)pidx : NULL;
            e->as.assign.glen = is_rw ? -1 : 0; // glen == -1 marks rw param indirect store
            e->as.assign.rhs = lower_expr(l, n->right_child);
            return e;
        }
        case ND_FUNCALL: {
            if (n->builtin) {
                return make_opaque_expr(l, n);
            }
            Function* callee = n->func ? n->func : find_plain_function(l->all_fns, n->name, n->len);
            if (!callee || callee->klass || callee->is_lambda || callee->captures ||
                callee->nparams > 6 || !is_scalar_or_void_type(callee->return_type)) {
                return make_opaque_expr(l, n);
            }
            for (int i = 0; i < callee->nparams; i++) {
                if (callee->param_borrow[i] != BORROW_NONE ||
                    !is_scalar_int_type(callee->param_types[i])) {
                    return make_opaque_expr(l, n);
                }
            }
            int nargs = 0;
            for (Node* a = n->args; a; a = a->next) {
                if (!is_scalar_int_type(a->type)) {
                    return make_opaque_expr(l, n);
                }
                nargs++;
            }
            if (nargs != callee->nparams || nargs > 6) {
                return make_opaque_expr(l, n);
            }
            HirExpr** args = nargs > 0
                ? arena_calloc(&l->ctx->arena, (size_t)nargs, sizeof(HirExpr*))
                : NULL;
            int idx = 0;
            for (Node* a = n->args; a; a = a->next) {
                args[idx++] = lower_expr(l, a);
            }
            HirExpr* e = new_expr(l, HIR_EXPR_CALL, n);
            e->as.call.callee = callee;
            e->as.call.name = callee->name;
            e->as.call.name_len = callee->len;
            e->as.call.args = args;
            e->as.call.nargs = nargs;
            return e;
        }
        case ND_POW: {
            if (!n->left_child || !n->right_child ||
                !is_scalar_int_type(n->left_child->type) ||
                !is_scalar_int_type(n->right_child->type)) {
                return make_opaque_expr(l, n);
            }
            HirExpr* e = new_expr(l, HIR_EXPR_POW, n);
            e->as.pow.base = lower_expr(l, n->left_child);
            e->as.pow.exp = lower_expr(l, n->right_child);
            return e;
        }
        case ND_MINMAX: {
            if (n->func || !is_scalar_int_type(n->type)) {
                return make_opaque_expr(l, n);
            }
            int nargs = 0;
            for (Node* a = n->args; a; a = a->next) {
                if (!is_scalar_int_type(a->type)) {
                    return make_opaque_expr(l, n);
                }
                nargs++;
            }
            if (nargs < 2) {
                return make_opaque_expr(l, n);
            }
            HirExpr** args = arena_calloc(&l->ctx->arena, (size_t)nargs, sizeof(HirExpr*));
            int idx = 0;
            for (Node* a = n->args; a; a = a->next) {
                args[idx++] = lower_expr(l, a);
            }
            HirExpr* e = new_expr(l, HIR_EXPR_MINMAX, n);
            e->as.minmax.is_min = (n->val != 0);
            e->as.minmax.args = args;
            e->as.minmax.nargs = nargs;
            return e;
        }
        default:
            return make_opaque_expr(l, n);
    }
}

static HirStmt* lower_stmt(HirLowerer* l, Node* n) {
    if (!n) {
        return NULL;
    }
    if (n->gen_flag_off || n->drop_old || n->drop_frees ||
        n->drop_box || n->drop_veto || n->reresolve || n->multi_save ||
        n->multi_bind || n->multi_free || n->multi_move) {
        return make_opaque_stmt(l, n);
    }
    switch (n->kind) {
        case ND_RETURN: {
            HirStmt* s = new_stmt(l, HIR_STMT_RETURN, n);
            if (n->left_child) {
                if (!is_scalar_int_type(n->left_child->type)) {
                    return make_opaque_stmt(l, n);
                }
                s->as.expr = lower_expr(l, n->left_child);
            }
            return s;
        }
        case ND_IF: {
            if (!n->cond || !is_scalar_int_type(n->cond->type)) {
                return make_opaque_stmt(l, n);
            }
            HirStmt* s = new_stmt(l, HIR_STMT_IF, n);
            s->as.if_s.cond = lower_expr(l, n->cond);
            s->as.if_s.then_body = lower_stmt(l, n->then);
            s->as.if_s.else_body = lower_stmt(l, n->els);
            return s;
        }
        case ND_WHILE: {
            if (!n->cond || !is_scalar_int_type(n->cond->type)) {
                return make_opaque_stmt(l, n);
            }
            HirStmt* s = new_stmt(l, HIR_STMT_WHILE, n);
            s->as.while_s.cond = lower_expr(l, n->cond);
            s->as.while_s.body = lower_stmt(l, n->then);
            s->as.while_s.step = lower_stmt_list(l, n->inc);
            return s;
        }
        case ND_BREAK: {
            HirStmt* s = new_stmt(l, HIR_STMT_BREAK, n);
            s->as.exit_depth = n->exit_depth > 0 ? n->exit_depth : 1;
            return s;
        }
        case ND_CONTINUE: {
            HirStmt* s = new_stmt(l, HIR_STMT_CONTINUE, n);
            s->as.exit_depth = n->exit_depth > 0 ? n->exit_depth : 1;
            return s;
        }
        case ND_BLOCK: {
            HirStmt* s = new_stmt(l, HIR_STMT_BLOCK, n);
            s->as.block = lower_stmt_list(l, n->body);
            return s;
        }
        case ND_ASSIGN:
        case ND_FUNCALL:
        case ND_BINOP:
        case ND_UNARY:
        case ND_NUM:
        case ND_BOOL:
        case ND_LVAR:
        case ND_CONDITIONAL:
        case ND_POW:
        case ND_MINMAX:
        case ND_LEN:
        case ND_MEMBER: {
            HirStmt* s = new_stmt(l, HIR_STMT_EXPR, n);
            s->as.expr = lower_expr(l, n);
            return s;
        }
        default:
            return make_opaque_stmt(l, n);
    }
}

static HirStmt* lower_stmt_list(HirLowerer* l, Node* list) {
    HirStmt head = {0};
    HirStmt* tail = &head;
    for (Node* n = list; n; n = n->next) {
        HirStmt* s = lower_stmt(l, n);
        if (s) {
            tail->next = s;
            tail = s;
        }
    }
    return head.next;
}

HirProgram* hir_lower_program(CompileContext* ctx, Function* prog) {
    HirProgram* hp = arena_calloc(&ctx->arena, 1, sizeof(HirProgram));
    hp->ctx = ctx;

    HirLowerer l = { .ctx = ctx, .all_fns = prog };
    HirFunc head = {0};
    HirFunc* tail = &head;

    for (Function* fn = prog; fn; fn = fn->next) {
        if (!fn->reachable) {
            continue;
        }
        if (fn->klass && fn->klass->tparam_count > 0) {
            continue;
        }
        HirFunc* hf = arena_calloc(&ctx->arena, 1, sizeof(HirFunc));
        hf->origin = fn;
        hf->name = fn->name;
        hf->name_len = fn->len;
        hf->is_method = (fn->klass != NULL);
        hf->is_entry = (fn->len == 4 && memcmp(fn->name, "main", 4) == 0) ||
                       (fn->len == 12 && memcmp(fn->name, "__spell_init", 12) == 0) ||
                       (fn->len == 20 && memcmp(fn->name, "__spell_prelude_init", 20) == 0);
        hf->nparams = fn->nparams;
        hf->return_type = fn->return_type;
        for (int i = 0; i < fn->nparams && i < MAX_PARAMS; i++) {
            hf->params[i].offset = layout_param_offset(i);
            hf->params[i].type = fn->param_types[i];
            hf->params[i].borrow = fn->param_borrow[i];
            if (fn->param_borrow[i] == BORROW_RW) {
                hf->has_rw_param = true;
            }
        }
        if (fn->drop_vars || fn->gen_flags || fn->inline_locals ||
            fn->captures || fn->is_lambda || fn->local_def_self_offset) {
            hf->has_drop = true;
        }

        l.cur_fn = hf;
        hf->body = lower_stmt_list(&l, fn->body);

        // Determine eligibility for full SSA MIR + LIR lowering
        // Supports scalar locals, scalar globals, rw scalar params,
        // ro/implicit_ro array params (len), and non-template class methods!
        bool sig_ok = (hf->nparams <= 6) && is_scalar_or_void_type(hf->return_type);
        for (int i = 0; i < hf->nparams && sig_ok; i++) {
            Type* pt = hf->params[i].type;
            bool ok_param = (is_scalar_int_type(pt) &&
                             (hf->params[i].borrow == BORROW_NONE ||
                              hf->params[i].borrow == BORROW_RW)) ||
                            (is_ptr_param_type(pt) && is_safe_ptr_param(hf, i) &&
                             hf->params[i].borrow != BORROW_RW);
            if (!ok_param) {
                sig_ok = false;
            }
        }
        hf->mir_eligible = sig_ok && !hf->is_entry && !hf->has_opaque &&
                           !hf->has_drop && !fn->local_def_self_offset;

        tail->next = hf;
        tail = hf;
        hp->func_count++;
    }
    hp->funcs = head.next;
    return hp;
}

static bool verify_expr(HirExpr* e, FILE* err_out) {
    if (!e) {
        return true;
    }
    switch (e->kind) {
        case HIR_EXPR_NUM:
        case HIR_EXPR_BOOL:
        case HIR_EXPR_LVAR:
        case HIR_EXPR_GVAR:
        case HIR_EXPR_OPAQUE:
            return true;
        case HIR_EXPR_BINOP:
            return verify_expr(e->as.binop.lhs, err_out) &&
                   verify_expr(e->as.binop.rhs, err_out);
        case HIR_EXPR_UNARY:
            return verify_expr(e->as.unary.operand, err_out);
        case HIR_EXPR_COND:
            return verify_expr(e->as.cond.cond, err_out) &&
                   verify_expr(e->as.cond.then_e, err_out) &&
                   verify_expr(e->as.cond.else_e, err_out);
        case HIR_EXPR_CALL:
            for (int i = 0; i < e->as.call.nargs; i++) {
                if (!verify_expr(e->as.call.args[i], err_out)) {
                    return false;
                }
            }
            return true;
        case HIR_EXPR_ASSIGN:
            return verify_expr(e->as.assign.base, err_out) &&
                   verify_expr(e->as.assign.rhs, err_out);
        case HIR_EXPR_FIELD:
            return verify_expr(e->as.field.base, err_out);
        case HIR_EXPR_POW:
            return verify_expr(e->as.pow.base, err_out) &&
                   verify_expr(e->as.pow.exp, err_out);
        case HIR_EXPR_MINMAX:
            for (int i = 0; i < e->as.minmax.nargs; i++) {
                if (!verify_expr(e->as.minmax.args[i], err_out)) {
                    return false;
                }
            }
            return true;
        case HIR_EXPR_BLOCK:
            return verify_expr(e->as.block.tail, err_out);
    }
    if (err_out) {
        fprintf(err_out, "HIR verify error: unknown expr kind %d\n", e->kind);
    }
    return false;
}

static bool verify_stmt_list(HirStmt* list, FILE* err_out) {
    for (HirStmt* s = list; s; s = s->next) {
        switch (s->kind) {
            case HIR_STMT_EXPR:
            case HIR_STMT_RETURN:
                if (!verify_expr(s->as.expr, err_out)) {
                    return false;
                }
                break;
            case HIR_STMT_IF:
                if (!verify_expr(s->as.if_s.cond, err_out) ||
                    !verify_stmt_list(s->as.if_s.then_body, err_out) ||
                    !verify_stmt_list(s->as.if_s.else_body, err_out)) {
                    return false;
                }
                break;
            case HIR_STMT_WHILE:
                if (!verify_expr(s->as.while_s.cond, err_out) ||
                    !verify_stmt_list(s->as.while_s.body, err_out) ||
                    !verify_stmt_list(s->as.while_s.step, err_out)) {
                    return false;
                }
                break;
            case HIR_STMT_BLOCK:
                if (!verify_stmt_list(s->as.block, err_out)) {
                    return false;
                }
                break;
            case HIR_STMT_BREAK:
            case HIR_STMT_CONTINUE:
            case HIR_STMT_OPAQUE:
                break;
        }
    }
    return true;
}

bool hir_verify(HirProgram* prog, FILE* err_out) {
    if (!prog) {
        return true;
    }
    for (HirFunc* fn = prog->funcs; fn; fn = fn->next) {
        if (!verify_stmt_list(fn->body, err_out)) {
            if (err_out) {
                fprintf(err_out, "HIR verify failed in function %.*s\n", fn->name_len, fn->name);
            }
            return false;
        }
    }
    return true;
}

static void dump_indent(FILE* out, int depth) {
    for (int i = 0; i < depth; i++) {
        fputs("  ", out);
    }
}

static const char* binop_name(BinOp op) {
    switch (op) {
        case OP_ADD: return "+";
        case OP_SUB: return "-";
        case OP_MUL: return "*";
        case OP_DIV: return "/";
        case OP_MOD: return "%";
        case OP_EQ: return "==";
        case OP_NE: return "!=";
        case OP_LT: return "<";
        case OP_LE: return "<=";
        case OP_BITAND: return "&";
        case OP_BITOR: return "|";
        case OP_BITXOR: return "^";
        case OP_SHL: return "<<";
        case OP_SHR: return ">>";
        default: return "?";
    }
}

static void dump_expr(FILE* out, HirExpr* e) {
    if (!e) {
        fputs("<null>", out);
        return;
    }
    switch (e->kind) {
        case HIR_EXPR_NUM:
            fprintf(out, "%ld", e->as.num);
            break;
        case HIR_EXPR_BOOL:
            fputs(e->as.num ? "true" : "false", out);
            break;
        case HIR_EXPR_LVAR:
            if (e->as.lvar.param_idx >= 0) {
                fprintf(out, "param%d", e->as.lvar.param_idx);
            } else {
                fprintf(out, "local[%d]", e->as.lvar.offset);
            }
            break;
        case HIR_EXPR_GVAR:
            fprintf(out, "@%.*s", e->as.gvar.len, e->as.gvar.name);
            break;
        case HIR_EXPR_BINOP:
            fputc('(', out);
            dump_expr(out, e->as.binop.lhs);
            fprintf(out, " %s ", binop_name(e->as.binop.op));
            dump_expr(out, e->as.binop.rhs);
            fputc(')', out);
            break;
        case HIR_EXPR_UNARY:
            fprintf(out, "(%s", e->as.unary.op == OP_NOT ? "!"
                : e->as.unary.op == OP_POPCOUNT ? "popcount "
                : e->as.unary.op == OP_CTZ ? "ctz "
                : e->as.unary.op == OP_CTZNZ ? "ctznz " : "~");
            dump_expr(out, e->as.unary.operand);
            fputc(')', out);
            break;
        case HIR_EXPR_COND:
            fputc('(', out);
            dump_expr(out, e->as.cond.cond);
            fputs(" ? ", out);
            dump_expr(out, e->as.cond.then_e);
            fputs(" : ", out);
            dump_expr(out, e->as.cond.else_e);
            fputc(')', out);
            break;
        case HIR_EXPR_CALL:
            fprintf(out, "%.*s(", e->as.call.name_len, e->as.call.name);
            for (int i = 0; i < e->as.call.nargs; i++) {
                if (i) fputs(", ", out);
                dump_expr(out, e->as.call.args[i]);
            }
            fputc(')', out);
            break;
        case HIR_EXPR_ASSIGN:
            fprintf(out, "(local[%d] = ", e->as.assign.offset);
            dump_expr(out, e->as.assign.rhs);
            fputc(')', out);
            break;
        case HIR_EXPR_POW:
            fputs("pow(", out);
            dump_expr(out, e->as.pow.base);
            fputs(", ", out);
            dump_expr(out, e->as.pow.exp);
            fputc(')', out);
            break;
        case HIR_EXPR_MINMAX:
            fprintf(out, "%s(", e->as.minmax.is_min ? "min" : "max");
            for (int i = 0; i < e->as.minmax.nargs; i++) {
                if (i) fputs(", ", out);
                dump_expr(out, e->as.minmax.args[i]);
            }
            fputc(')', out);
            break;
        case HIR_EXPR_OPAQUE:
            fprintf(out, "<opaque:%d>", e->as.opaque.node ? e->as.opaque.node->kind : -1);
            break;
        case HIR_EXPR_FIELD:
            fputs("*(", out);
            dump_expr(out, e->as.field.base);
            fprintf(out, " + %d)", e->as.field.offset);
            break;
        case HIR_EXPR_BLOCK:
            fputs("<block>", out);
            break;
    }
}

static void dump_stmt_list(FILE* out, HirStmt* list, int depth) {
    for (HirStmt* s = list; s; s = s->next) {
        dump_indent(out, depth);
        switch (s->kind) {
            case HIR_STMT_EXPR:
                dump_expr(out, s->as.expr);
                fputc('\n', out);
                break;
            case HIR_STMT_RETURN:
                fputs("return", out);
                if (s->as.expr) {
                    fputc(' ', out);
                    dump_expr(out, s->as.expr);
                }
                fputc('\n', out);
                break;
            case HIR_STMT_IF:
                fputs("if ", out);
                dump_expr(out, s->as.if_s.cond);
                fputs(":\n", out);
                dump_stmt_list(out, s->as.if_s.then_body, depth + 1);
                if (s->as.if_s.else_body) {
                    dump_indent(out, depth);
                    fputs("else:\n", out);
                    dump_stmt_list(out, s->as.if_s.else_body, depth + 1);
                }
                break;
            case HIR_STMT_WHILE:
                fputs("while ", out);
                dump_expr(out, s->as.while_s.cond);
                fputs(":\n", out);
                dump_stmt_list(out, s->as.while_s.body, depth + 1);
                if (s->as.while_s.step) {
                    dump_indent(out, depth);
                    fputs("step:\n", out);
                    dump_stmt_list(out, s->as.while_s.step, depth + 1);
                }
                break;
            case HIR_STMT_BREAK:
                fprintf(out, "break %d\n", s->as.exit_depth);
                break;
            case HIR_STMT_CONTINUE:
                fprintf(out, "continue %d\n", s->as.exit_depth);
                break;
            case HIR_STMT_BLOCK:
                fputs("{\n", out);
                dump_stmt_list(out, s->as.block, depth + 1);
                dump_indent(out, depth);
                fputs("}\n", out);
                break;
            case HIR_STMT_OPAQUE:
                fprintf(out, "<opaque-stmt:%d>\n", s->as.opaque ? s->as.opaque->kind : -1);
                break;
        }
    }
}

void hir_dump(HirProgram* prog, FILE* out) {
    if (!prog || !out) {
        return;
    }
    for (HirFunc* fn = prog->funcs; fn; fn = fn->next) {
        fprintf(out, "hir fn %.*s(nparams=%d) [%s]:\n",
                fn->name_len, fn->name, fn->nparams,
                fn->mir_eligible ? "mir-eligible" : "legacy-fallback");
        dump_stmt_list(out, fn->body, 1);
    }
}
