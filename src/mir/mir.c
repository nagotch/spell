#include "mir.h"
#include <stdio.h>
#include <string.h>

typedef struct MirIncompletePhi MirIncompletePhi;
struct MirIncompletePhi {
    int var_id;
    MirInst* phi;
    MirIncompletePhi* next;
};

// Var-def table entry for Braun on-the-fly SSA construction
typedef struct VarDef {
    int bb_id;
    int var_id;
    int vreg;
    struct VarDef* next;
} VarDef;

typedef struct LoopCtx {
    MirBlock* cond_bb;
    MirBlock* exit_bb;
    struct LoopCtx* next;
} LoopCtx;

typedef struct MirBuilder {
    CompileContext* ctx;
    MirProgram* prog;
    MirFunc* fn;
    MirBlock* cur_bb;
    LoopCtx* loops;

    // Variable table: local offset -> var_id
    int var_offsets[512];
    int nvars;

    // Hash/list of (bb_id, var_id) -> vreg
    VarDef* defs[256];
} MirBuilder;

MirInst* mir_new_inst(CompileContext* ctx, MirOp op, int dst) {
    MirInst* inst = arena_calloc(&ctx->arena, 1, sizeof(MirInst));
    inst->op = op;
    inst->dst = dst;
    return inst;
}

bool mir_is_terminator(MirOp op) {
    return op == MIR_BR || op == MIR_CONDBR || op == MIR_RET;
}

void mir_append_inst(MirBlock* bb, MirInst* inst) {
    inst->parent = bb;
    inst->prev = bb->last;
    inst->next = NULL;
    if (bb->last) {
        bb->last->next = inst;
    } else {
        bb->first = inst;
    }
    bb->last = inst;
}

void mir_prepend_inst(MirBlock* bb, MirInst* inst) {
    inst->parent = bb;
    inst->prev = NULL;
    inst->next = bb->first;
    if (bb->first) {
        bb->first->prev = inst;
    } else {
        bb->last = inst;
    }
    bb->first = inst;
}

void mir_insert_before(MirInst* before, MirInst* inst) {
    MirBlock* bb = before->parent;
    inst->parent = bb;
    inst->next = before;
    inst->prev = before->prev;
    if (before->prev) {
        before->prev->next = inst;
    } else {
        bb->first = inst;
    }
    before->prev = inst;
}

void mir_remove_inst(MirInst* inst) {
    MirBlock* bb = inst->parent;
    if (!bb) {
        return;
    }
    if (inst->prev) {
        inst->prev->next = inst->next;
    } else {
        bb->first = inst->next;
    }
    if (inst->next) {
        inst->next->prev = inst->prev;
    } else {
        bb->last = inst->prev;
    }
    inst->prev = NULL;
    inst->next = NULL;
    inst->parent = NULL;
}

MirBlock* mir_new_block(CompileContext* ctx, MirFunc* fn) {
    MirBlock* bb = arena_calloc(&ctx->arena, 1, sizeof(MirBlock));
    bb->id = fn->nblocks++;
    bb->next = NULL;
    if (!fn->blocks) {
        fn->blocks = bb;
    } else {
        MirBlock* tail = fn->blocks;
        while (tail->next) {
            tail = tail->next;
        }
        tail->next = bb;
    }
    return bb;
}

static void push_block_ptr(CompileContext* ctx, MirBlock*** arr, int* len, int* cap, MirBlock* bb) {
    for (int i = 0; i < *len; i++) {
        if ((*arr)[i] == bb) {
            return;
        }
    }
    if (*len >= *cap) {
        int ncap = *cap ? *cap * 2 : 4;
        MirBlock** narr = arena_calloc(&ctx->arena, (size_t)ncap, sizeof(MirBlock*));
        for (int i = 0; i < *len; i++) {
            narr[i] = (*arr)[i];
        }
        *arr = narr;
        *cap = ncap;
    }
    (*arr)[(*len)++] = bb;
}

void mir_add_edge(CompileContext* ctx, MirBlock* from, MirBlock* to) {
    push_block_ptr(ctx, &from->succs, &from->nsuccs, &from->succ_cap, to);
    push_block_ptr(ctx, &to->preds, &to->npreds, &to->pred_cap, from);
}

void mir_remove_pred(MirBlock* bb, MirBlock* pred) {
    for (int i = 0; i < bb->npreds; i++) {
        if (bb->preds[i] == pred) {
            bb->preds[i] = bb->preds[--bb->npreds];
            break;
        }
    }
    for (MirInst* inst = bb->first; inst && inst->op == MIR_PHI; inst = inst->next) {
        for (int i = 0; i < inst->as.phi.nargs; i++) {
            if (inst->as.phi.args[i].pred == pred) {
                inst->as.phi.args[i] = inst->as.phi.args[--inst->as.phi.nargs];
                break;
            }
        }
    }
}

void mir_rebuild_preds(CompileContext* ctx, MirFunc* fn) {
    for (MirBlock* bb = fn->blocks; bb; bb = bb->next) {
        bb->npreds = 0;
        bb->nsuccs = 0;
    }
    for (MirBlock* bb = fn->blocks; bb; bb = bb->next) {
        if (!bb->last) {
            continue;
        }
        if (bb->last->op == MIR_BR) {
            mir_add_edge(ctx, bb, bb->last->as.br.target);
        } else if (bb->last->op == MIR_CONDBR) {
            mir_add_edge(ctx, bb, bb->last->as.condbr.then_bb);
            mir_add_edge(ctx, bb, bb->last->as.condbr.else_bb);
        }
    }
}

void mir_phi_add_arg(CompileContext* ctx, MirInst* phi, MirBlock* pred, int vreg) {
    for (int i = 0; i < phi->as.phi.nargs; i++) {
        if (phi->as.phi.args[i].pred == pred) {
            phi->as.phi.args[i].vreg = vreg;
            return;
        }
    }
    if (phi->as.phi.nargs >= phi->as.phi.cap) {
        int ncap = phi->as.phi.cap ? phi->as.phi.cap * 2 : 4;
        MirPhiArg* nargs = arena_calloc(&ctx->arena, (size_t)ncap, sizeof(MirPhiArg));
        for (int i = 0; i < phi->as.phi.nargs; i++) {
            nargs[i] = phi->as.phi.args[i];
        }
        phi->as.phi.args = nargs;
        phi->as.phi.cap = ncap;
    }
    phi->as.phi.args[phi->as.phi.nargs].pred = pred;
    phi->as.phi.args[phi->as.phi.nargs].vreg = vreg;
    phi->as.phi.nargs++;
}

static unsigned def_hash(int bb_id, int var_id) {
    return ((unsigned)bb_id * 1315423911u ^ (unsigned)var_id * 2654435761u) & 255u;
}

static void write_var(MirBuilder* b, int var_id, MirBlock* bb, int vreg) {
    unsigned h = def_hash(bb->id, var_id);
    for (VarDef* d = b->defs[h]; d; d = d->next) {
        if (d->bb_id == bb->id && d->var_id == var_id) {
            d->vreg = vreg;
            return;
        }
    }
    VarDef* d = arena_alloc(&b->ctx->arena, sizeof(VarDef), 8);
    d->bb_id = bb->id;
    d->var_id = var_id;
    d->vreg = vreg;
    d->next = b->defs[h];
    b->defs[h] = d;
}

static int find_var_local(MirBuilder* b, int var_id, MirBlock* bb) {
    unsigned h = def_hash(bb->id, var_id);
    for (VarDef* d = b->defs[h]; d; d = d->next) {
        if (d->bb_id == bb->id && d->var_id == var_id) {
            return d->vreg;
        }
    }
    return -1;
}

static int get_var_id(MirBuilder* b, int offset) {
    for (int i = 0; i < b->nvars; i++) {
        if (b->var_offsets[i] == offset) {
            return i;
        }
    }
    if (b->nvars >= 512) {
        b->fn->eligible = false;
        return 0;
    }
    int id = b->nvars++;
    b->var_offsets[id] = offset;
    return id;
}

static int new_vreg(MirBuilder* b) {
    return b->fn->next_vreg++;
}

static int emit_const(MirBuilder* b, MirBlock* bb, long val) {
    int v = new_vreg(b);
    MirInst* i = mir_new_inst(b->ctx, MIR_CONST, v);
    i->as.imm = val;
    mir_append_inst(bb, i);
    return v;
}

static int read_var_recursive(MirBuilder* b, int var_id, MirBlock* bb);
static int add_phi_operands(MirBuilder* b, int var_id, MirInst* phi);

static int read_var(MirBuilder* b, int var_id, MirBlock* bb) {
    int v = find_var_local(b, var_id, bb);
    if (v >= 0) {
        return v;
    }
    return read_var_recursive(b, var_id, bb);
}

static int read_var_recursive(MirBuilder* b, int var_id, MirBlock* bb) {
    int val;
    if (!bb->sealed) {
        // Incomplete phi: filled when block is sealed
        val = new_vreg(b);
        MirInst* phi = mir_new_inst(b->ctx, MIR_PHI, val);
        mir_prepend_inst(bb, phi);
        MirIncompletePhi* ip = arena_alloc(&b->ctx->arena, sizeof(MirIncompletePhi), 8);
        ip->var_id = var_id;
        ip->phi = phi;
        ip->next = bb->incomplete_phis;
        bb->incomplete_phis = ip;
    } else if (bb->npreds == 0) {
        // Uninitialized local read yields 0
        val = new_vreg(b);
        MirInst* c = mir_new_inst(b->ctx, MIR_CONST, val);
        c->as.imm = 0;
        if (bb->first && mir_is_terminator(bb->first->op)) {
            mir_insert_before(bb->first, c);
        } else {
            mir_prepend_inst(bb, c);
        }
    } else if (bb->npreds == 1) {
        val = read_var(b, var_id, bb->preds[0]);
    } else {
        // Insert phi first to break cycles
        val = new_vreg(b);
        MirInst* phi = mir_new_inst(b->ctx, MIR_PHI, val);
        mir_prepend_inst(bb, phi);
        write_var(b, var_id, bb, val);
        val = add_phi_operands(b, var_id, phi);
    }
    write_var(b, var_id, bb, val);
    return val;
}

static int add_phi_operands(MirBuilder* b, int var_id, MirInst* phi) {
    MirBlock* bb = phi->parent;
    for (int i = 0; i < bb->npreds; i++) {
        int pv = read_var(b, var_id, bb->preds[i]);
        mir_phi_add_arg(b->ctx, phi, bb->preds[i], pv);
    }
    return phi->dst;
}

static void seal_block(MirBuilder* b, MirBlock* bb) {
    if (bb->sealed) {
        return;
    }
    for (MirIncompletePhi* ip = bb->incomplete_phis; ip; ip = ip->next) {
        add_phi_operands(b, ip->var_id, ip->phi);
    }
    bb->incomplete_phis = NULL;
    bb->sealed = true;
}

static bool bb_terminated(MirBlock* bb) {
    return bb && bb->last && mir_is_terminator(bb->last->op);
}

static void emit_br(MirBuilder* b, MirBlock* from, MirBlock* to) {
    if (bb_terminated(from)) {
        return;
    }
    MirInst* i = mir_new_inst(b->ctx, MIR_BR, -1);
    i->as.br.target = to;
    mir_append_inst(from, i);
    mir_add_edge(b->ctx, from, to);
}

static void emit_condbr(MirBuilder* b, MirBlock* from, int cond, MirBlock* then_bb, MirBlock* else_bb) {
    if (bb_terminated(from)) {
        return;
    }
    MirInst* i = mir_new_inst(b->ctx, MIR_CONDBR, -1);
    i->as.condbr.cond = cond;
    i->as.condbr.then_bb = then_bb;
    i->as.condbr.else_bb = else_bb;
    mir_append_inst(from, i);
    mir_add_edge(b->ctx, from, then_bb);
    mir_add_edge(b->ctx, from, else_bb);
}

static void emit_ret(MirBuilder* b, MirBlock* from, int val) {
    if (bb_terminated(from)) {
        return;
    }
    MirInst* i = mir_new_inst(b->ctx, MIR_RET, -1);
    i->as.src = val;
    mir_append_inst(from, i);
}

static int lower_expr(MirBuilder* b, HirExpr* e);
static void lower_stmt_list(MirBuilder* b, HirStmt* list);

static int lower_expr(MirBuilder* b, HirExpr* e) {
    if (!e || !b->cur_bb || bb_terminated(b->cur_bb)) {
        return -1;
    }
    switch (e->kind) {
        case HIR_EXPR_NUM:
        case HIR_EXPR_BOOL:
            return emit_const(b, b->cur_bb, e->as.num);
        case HIR_EXPR_LVAR: {
            int vid = get_var_id(b, e->as.lvar.offset);
            int v = read_var(b, vid, b->cur_bb);
            if (e->as.lvar.is_rw_param) {
                int dst = new_vreg(b);
                MirInst* li = mir_new_inst(b->ctx, MIR_LOAD_INDIR, dst);
                li->as.indir.ptr = v;
                mir_append_inst(b->cur_bb, li);
                return dst;
            }
            return v;
        }
        case HIR_EXPR_GVAR: {
            int dst = new_vreg(b);
            MirInst* gi = mir_new_inst(b->ctx, MIR_LOAD_GLOBAL, dst);
            gi->as.global.name = e->as.gvar.name;
            gi->as.global.name_len = e->as.gvar.len;
            mir_append_inst(b->cur_bb, gi);
            return dst;
        }
        case HIR_EXPR_FIELD: {
            int ptr = lower_expr(b, e->as.field.base);
            int dst = new_vreg(b);
            MirInst* fi = mir_new_inst(b->ctx, MIR_LOAD_FIELD, dst);
            fi->as.indir.ptr = ptr;
            fi->as.indir.offset = e->as.field.offset;
            mir_append_inst(b->cur_bb, fi);
            return dst;
        }
        case HIR_EXPR_ASSIGN: {
            int rv = lower_expr(b, e->as.assign.rhs);
            if (e->as.assign.base) {
                int ptr = lower_expr(b, e->as.assign.base);
                MirInst* fi = mir_new_inst(b->ctx, MIR_STORE_FIELD, -1);
                fi->as.indir.ptr = ptr;
                fi->as.indir.val = rv;
                fi->as.indir.offset = e->as.assign.offset;
                mir_append_inst(b->cur_bb, fi);
                return rv;
            }
            if (e->as.assign.is_global) {
                MirInst* gi = mir_new_inst(b->ctx, MIR_STORE_GLOBAL, -1);
                gi->as.global.name = e->as.assign.gname;
                gi->as.global.name_len = e->as.assign.glen;
                gi->as.global.val = rv;
                mir_append_inst(b->cur_bb, gi);
                return rv;
            }
            int vid = get_var_id(b, e->as.assign.offset);
            if (e->as.assign.glen == -1) {
                int ptr = read_var(b, vid, b->cur_bb);
                MirInst* si = mir_new_inst(b->ctx, MIR_STORE_INDIR, -1);
                si->as.indir.ptr = ptr;
                si->as.indir.val = rv;
                mir_append_inst(b->cur_bb, si);
                return rv;
            }
            write_var(b, vid, b->cur_bb, rv);
            return rv;
        }
        case HIR_EXPR_BINOP: {
            int lv = lower_expr(b, e->as.binop.lhs);
            int rv = lower_expr(b, e->as.binop.rhs);
            int dst = new_vreg(b);
            MirInst* i = mir_new_inst(b->ctx, MIR_BINOP, dst);
            i->as.binop.op = e->as.binop.op;
            i->as.binop.lhs = lv;
            i->as.binop.rhs = rv;
            mir_append_inst(b->cur_bb, i);
            return dst;
        }
        case HIR_EXPR_UNARY: {
            int ov = lower_expr(b, e->as.unary.operand);
            int dst = new_vreg(b);
            MirInst* i = mir_new_inst(b->ctx, MIR_UNARY, dst);
            i->as.unary.op = e->as.unary.op;
            i->as.unary.operand = ov;
            mir_append_inst(b->cur_bb, i);
            return dst;
        }
        case HIR_EXPR_POW: {
            int bv = lower_expr(b, e->as.pow.base);
            int ev = lower_expr(b, e->as.pow.exp);
            int dst = new_vreg(b);
            MirInst* i = mir_new_inst(b->ctx, MIR_POW, dst);
            i->as.pow.base = bv;
            i->as.pow.exp = ev;
            mir_append_inst(b->cur_bb, i);
            return dst;
        }
        case HIR_EXPR_MINMAX: {
            int acc = lower_expr(b, e->as.minmax.args[0]);
            for (int k = 1; k < e->as.minmax.nargs; k++) {
                int rhs = lower_expr(b, e->as.minmax.args[k]);
                int cmp = new_vreg(b);
                MirInst* ci = mir_new_inst(b->ctx, MIR_BINOP, cmp);
                ci->as.binop.op = OP_LT;
                ci->as.binop.lhs = e->as.minmax.is_min ? rhs : acc;
                ci->as.binop.rhs = e->as.minmax.is_min ? acc : rhs;
                mir_append_inst(b->cur_bb, ci);

                MirBlock* take_rhs = mir_new_block(b->ctx, b->fn);
                MirBlock* merge_bb = mir_new_block(b->ctx, b->fn);
                MirBlock* orig_bb = b->cur_bb;
                emit_condbr(b, orig_bb, cmp, take_rhs, merge_bb);
                seal_block(b, take_rhs);
                emit_br(b, take_rhs, merge_bb);
                seal_block(b, merge_bb);

                int res = new_vreg(b);
                MirInst* phi = mir_new_inst(b->ctx, MIR_PHI, res);
                mir_phi_add_arg(b->ctx, phi, orig_bb, acc);
                mir_phi_add_arg(b->ctx, phi, take_rhs, rhs);
                mir_prepend_inst(merge_bb, phi);
                b->cur_bb = merge_bb;
                acc = res;
            }
            return acc;
        }
        case HIR_EXPR_COND: {
            int cv = lower_expr(b, e->as.cond.cond);
            MirBlock* then_bb = mir_new_block(b->ctx, b->fn);
            MirBlock* else_bb = mir_new_block(b->ctx, b->fn);
            MirBlock* merge_bb = mir_new_block(b->ctx, b->fn);
            emit_condbr(b, b->cur_bb, cv, then_bb, else_bb);

            seal_block(b, then_bb);
            b->cur_bb = then_bb;
            int tv = lower_expr(b, e->as.cond.then_e);
            MirBlock* then_end = b->cur_bb;
            emit_br(b, then_end, merge_bb);

            seal_block(b, else_bb);
            b->cur_bb = else_bb;
            int ev = lower_expr(b, e->as.cond.else_e);
            MirBlock* else_end = b->cur_bb;
            emit_br(b, else_end, merge_bb);

            seal_block(b, merge_bb);
            int res = new_vreg(b);
            MirInst* phi = mir_new_inst(b->ctx, MIR_PHI, res);
            mir_phi_add_arg(b->ctx, phi, then_end, tv);
            mir_phi_add_arg(b->ctx, phi, else_end, ev);
            mir_prepend_inst(merge_bb, phi);
            b->cur_bb = merge_bb;
            return res;
        }
        case HIR_EXPR_CALL: {
            int args[6] = {0};
            for (int k = 0; k < e->as.call.nargs; k++) {
                args[k] = lower_expr(b, e->as.call.args[k]);
            }
            bool is_void = (e->as.call.callee->return_type &&
                            e->as.call.callee->return_type->kind == TY_VOID);
            int dst = new_vreg(b);
            MirInst* ci = mir_new_inst(b->ctx, MIR_CALL, dst);
            ci->as.call.origin_callee = e->as.call.callee;
            ci->as.call.name = e->as.call.name;
            ci->as.call.name_len = e->as.call.name_len;
            ci->as.call.nargs = e->as.call.nargs;
            ci->as.call.is_void = is_void;
            for (int k = 0; k < e->as.call.nargs; k++) {
                ci->as.call.args[k] = args[k];
            }
            mir_append_inst(b->cur_bb, ci);
            return dst;
        }
        default:
            b->fn->eligible = false;
            return -1;
    }
}

static LoopCtx* loop_at(LoopCtx* top, int depth) {
    LoopCtx* lp = top;
    for (int i = 1; i < depth && lp; i++) {
        lp = lp->next;
    }
    return lp;
}

static void lower_stmt(MirBuilder* b, HirStmt* s) {
    if (!s || !b->cur_bb || bb_terminated(b->cur_bb)) {
        return;
    }
    switch (s->kind) {
        case HIR_STMT_EXPR:
            lower_expr(b, s->as.expr);
            break;
        case HIR_STMT_RETURN: {
            int v = s->as.expr ? lower_expr(b, s->as.expr) : emit_const(b, b->cur_bb, 0);
            emit_ret(b, b->cur_bb, v);
            break;
        }
        case HIR_STMT_BLOCK:
            lower_stmt_list(b, s->as.block);
            break;
        case HIR_STMT_IF: {
            int cv = lower_expr(b, s->as.if_s.cond);
            MirBlock* then_bb = mir_new_block(b->ctx, b->fn);
            MirBlock* else_bb = s->as.if_s.else_body ? mir_new_block(b->ctx, b->fn) : NULL;
            MirBlock* merge_bb = mir_new_block(b->ctx, b->fn);
            emit_condbr(b, b->cur_bb, cv, then_bb, else_bb ? else_bb : merge_bb);

            seal_block(b, then_bb);
            b->cur_bb = then_bb;
            lower_stmt(b, s->as.if_s.then_body);
            if (!bb_terminated(b->cur_bb)) {
                emit_br(b, b->cur_bb, merge_bb);
            }

            if (else_bb) {
                seal_block(b, else_bb);
                b->cur_bb = else_bb;
                lower_stmt(b, s->as.if_s.else_body);
                if (!bb_terminated(b->cur_bb)) {
                    emit_br(b, b->cur_bb, merge_bb);
                }
            }

            seal_block(b, merge_bb);
            if (merge_bb->npreds > 0) {
                b->cur_bb = merge_bb;
            } else {
                // Dead merge block (both branches returned/broke)
                b->cur_bb = merge_bb;
            }
            break;
        }
        case HIR_STMT_WHILE: {
            MirBlock* cond_bb = mir_new_block(b->ctx, b->fn);
            MirBlock* body_bb = mir_new_block(b->ctx, b->fn);
            MirBlock* exit_bb = mir_new_block(b->ctx, b->fn);
            MirBlock* step_bb = s->as.while_s.step ? mir_new_block(b->ctx, b->fn) : NULL;

            emit_br(b, b->cur_bb, cond_bb);
            b->cur_bb = cond_bb;
            int cv = lower_expr(b, s->as.while_s.cond);
            emit_condbr(b, b->cur_bb, cv, body_bb, exit_bb);

            LoopCtx lp = { .cond_bb = step_bb ? step_bb : cond_bb, .exit_bb = exit_bb, .next = b->loops };
            b->loops = &lp;
            seal_block(b, body_bb);
            b->cur_bb = body_bb;
            lower_stmt(b, s->as.while_s.body);
            if (!bb_terminated(b->cur_bb)) {
                emit_br(b, b->cur_bb, step_bb ? step_bb : cond_bb);
            }
            if (step_bb) {
                // C 形式 for の update。本体の末尾と `continue` がここへ合流する
                seal_block(b, step_bb);
                b->cur_bb = step_bb;
                lower_stmt_list(b, s->as.while_s.step);
                if (!bb_terminated(b->cur_bb)) {
                    emit_br(b, b->cur_bb, cond_bb);
                }
            }
            b->loops = lp.next;

            seal_block(b, cond_bb);
            seal_block(b, exit_bb);
            b->cur_bb = exit_bb;
            break;
        }
        case HIR_STMT_BREAK: {
            LoopCtx* lp = loop_at(b->loops, s->as.exit_depth);
            if (lp) {
                emit_br(b, b->cur_bb, lp->exit_bb);
            } else {
                b->fn->eligible = false;
            }
            break;
        }
        case HIR_STMT_CONTINUE: {
            LoopCtx* lp = loop_at(b->loops, s->as.exit_depth);
            if (lp) {
                emit_br(b, b->cur_bb, lp->cond_bb);
            } else {
                b->fn->eligible = false;
            }
            break;
        }
        default:
            b->fn->eligible = false;
            break;
    }
}

static void lower_stmt_list(MirBuilder* b, HirStmt* list) {
    for (HirStmt* s = list; s; s = s->next) {
        if (!b->cur_bb || bb_terminated(b->cur_bb)) {
            break;
        }
        lower_stmt(b, s);
    }
}

MirFunc* mir_find_func(MirProgram* prog, Function* origin) {
    for (MirFunc* fn = prog->funcs; fn; fn = fn->next) {
        if (fn->origin == origin) {
            return fn;
        }
    }
    return NULL;
}

MirProgram* mir_lower_program(CompileContext* ctx, HirProgram* hir) {
    MirProgram* mp = arena_calloc(&ctx->arena, 1, sizeof(MirProgram));
    mp->ctx = ctx;

    MirFunc head = {0};
    MirFunc* tail = &head;

    for (HirFunc* hf = hir->funcs; hf; hf = hf->next) {
        if (!hf->mir_eligible) {
            continue;
        }
        MirFunc* mf = arena_calloc(&ctx->arena, 1, sizeof(MirFunc));
        mf->hir = hf;
        mf->origin = hf->origin;
        mf->name = hf->name;
        mf->name_len = hf->name_len;
        mf->nparams = hf->nparams;
        mf->returns_void = (hf->return_type && hf->return_type->kind == TY_VOID);
        mf->eligible = true;

        MirBuilder b = { .ctx = ctx, .prog = mp, .fn = mf };
        MirBlock* entry = mir_new_block(ctx, mf);
        mf->entry = entry;
        entry->sealed = true;
        b.cur_bb = entry;

        // Materialize parameters into SSA vregs
        for (int i = 0; i < hf->nparams; i++) {
            int vid = get_var_id(&b, hf->params[i].offset);
            int pv = new_vreg(&b);
            MirInst* pi = mir_new_inst(ctx, MIR_PARAM, pv);
            pi->as.param_idx = i;
            mir_append_inst(entry, pi);
            write_var(&b, vid, entry, pv);
        }

        lower_stmt_list(&b, hf->body);

        // Seal any remaining blocks
        for (MirBlock* bb = mf->blocks; bb; bb = bb->next) {
            seal_block(&b, bb);
        }

        // Ensure current block terminates with ret 0 (matching spell's fallthrough rule)
        if (b.cur_bb && !bb_terminated(b.cur_bb)) {
            int z = emit_const(&b, b.cur_bb, 0);
            emit_ret(&b, b.cur_bb, z);
        }

        // Ensure any other non-terminated block also ends cleanly
        for (MirBlock* bb = mf->blocks; bb; bb = bb->next) {
            if (!bb_terminated(bb)) {
                int z = emit_const(&b, bb, 0);
                emit_ret(&b, bb, z);
            }
        }

        if (mf->eligible) {
            tail->next = mf;
            tail = mf;
            mp->func_count++;
        }
    }
    mp->funcs = head.next;

    // Resolve direct callee pointers between MIR functions
    for (MirFunc* mf = mp->funcs; mf; mf = mf->next) {
        for (MirBlock* bb = mf->blocks; bb; bb = bb->next) {
            for (MirInst* inst = bb->first; inst; inst = inst->next) {
                if (inst->op == MIR_CALL && inst->as.call.origin_callee) {
                    inst->as.call.callee = mir_find_func(mp, inst->as.call.origin_callee);
                }
            }
        }
    }
    return mp;
}

bool mir_verify(MirProgram* prog, FILE* err_out) {
    if (!prog) {
        return true;
    }
    for (MirFunc* fn = prog->funcs; fn; fn = fn->next) {
        for (MirBlock* bb = fn->blocks; bb; bb = bb->next) {
            if (!bb->last || !mir_is_terminator(bb->last->op)) {
                if (err_out) {
                    fprintf(err_out, "MIR verify error: %.*s bb%d missing terminator\n",
                            fn->name_len, fn->name, bb->id);
                }
                return false;
            }
            for (MirInst* inst = bb->first; inst; inst = inst->next) {
                if (inst != bb->last && mir_is_terminator(inst->op)) {
                    if (err_out) {
                        fprintf(err_out, "MIR verify error: %.*s bb%d terminator before end\n",
                                fn->name_len, fn->name, bb->id);
                    }
                    return false;
                }
            }
        }
    }
    return true;
}

static const char* mir_binop_name(BinOp op) {
    switch (op) {
        case OP_ADD: return "add";
        case OP_SUB: return "sub";
        case OP_MUL: return "mul";
        case OP_DIV: return "div";
        case OP_MOD: return "mod";
        case OP_EQ: return "eq";
        case OP_NE: return "ne";
        case OP_LT: return "lt";
        case OP_LE: return "le";
        case OP_BITAND: return "and";
        case OP_BITOR: return "or";
        case OP_BITXOR: return "xor";
        case OP_SHL: return "shl";
        case OP_SHR: return "shr";
        default: return "?";
    }
}

void mir_dump_func(MirFunc* fn, FILE* out) {
    fprintf(out, "mir fn %.*s(nparams=%d, vregs=%d, inlined=%d, folded=%d, dce=%d):\n",
            fn->name_len, fn->name, fn->nparams, fn->next_vreg,
            fn->inlined_calls, fn->folded_ops, fn->eliminated_insts);
    for (MirBlock* bb = fn->blocks; bb; bb = bb->next) {
        fprintf(out, "  bb%d:", bb->id);
        if (bb->npreds > 0) {
            fputs("  ; preds:", out);
            for (int i = 0; i < bb->npreds; i++) {
                fprintf(out, " bb%d", bb->preds[i]->id);
            }
        }
        fputc('\n', out);
        for (MirInst* inst = bb->first; inst; inst = inst->next) {
            fputs("    ", out);
            switch (inst->op) {
                case MIR_CONST:
                    fprintf(out, "%%%d = const %ld\n", inst->dst, inst->as.imm);
                    break;
                case MIR_COPY:
                    fprintf(out, "%%%d = copy %%%d\n", inst->dst, inst->as.src);
                    break;
                case MIR_PARAM:
                    fprintf(out, "%%%d = param %d\n", inst->dst, inst->as.param_idx);
                    break;
                case MIR_BINOP:
                    fprintf(out, "%%%d = %s %%%d, %%%d\n", inst->dst,
                            mir_binop_name(inst->as.binop.op),
                            inst->as.binop.lhs, inst->as.binop.rhs);
                    break;
                case MIR_UNARY:
                    fprintf(out, "%%%d = %s %%%d\n", inst->dst,
                            inst->as.unary.op == OP_NOT ? "not"
                            : inst->as.unary.op == OP_POPCOUNT ? "popcount"
                            : inst->as.unary.op == OP_CTZ ? "ctz"
                            : inst->as.unary.op == OP_CTZNZ ? "ctznz" : "bitnot",
                            inst->as.unary.operand);
                    break;
                case MIR_POW:
                    fprintf(out, "%%%d = pow %%%d, %%%d\n", inst->dst,
                            inst->as.pow.base, inst->as.pow.exp);
                    break;
                case MIR_LOAD_GLOBAL:
                    fprintf(out, "%%%d = load_global @%.*s\n", inst->dst,
                            inst->as.global.name_len, inst->as.global.name);
                    break;
                case MIR_STORE_GLOBAL:
                    fprintf(out, "store_global @%.*s, %%%d\n",
                            inst->as.global.name_len, inst->as.global.name,
                            inst->as.global.val);
                    break;
                case MIR_LOAD_INDIR:
                    fprintf(out, "%%%d = load_indir %%%d\n", inst->dst,
                            inst->as.indir.ptr);
                    break;
                case MIR_STORE_INDIR:
                    fprintf(out, "store_indir %%%d, %%%d\n",
                            inst->as.indir.ptr, inst->as.indir.val);
                    break;
                case MIR_LOAD_FIELD:
                    fprintf(out, "%%%d = load_field [%%%d + %d]\n", inst->dst,
                            inst->as.indir.ptr, inst->as.indir.offset);
                    break;
                case MIR_STORE_FIELD:
                    fprintf(out, "store_field [%%%d + %d], %%%d\n",
                            inst->as.indir.ptr, inst->as.indir.offset,
                            inst->as.indir.val);
                    break;
                case MIR_CALL:
                    fprintf(out, "%%%d = call %.*s(", inst->dst,
                            inst->as.call.name_len, inst->as.call.name);
                    for (int i = 0; i < inst->as.call.nargs; i++) {
                        if (i) fputs(", ", out);
                        fprintf(out, "%%%d", inst->as.call.args[i]);
                    }
                    fputs(")\n", out);
                    break;
                case MIR_PHI:
                    fprintf(out, "%%%d = phi [", inst->dst);
                    for (int i = 0; i < inst->as.phi.nargs; i++) {
                        if (i) fputs(", ", out);
                        fprintf(out, "bb%d: %%%d",
                                inst->as.phi.args[i].pred->id,
                                inst->as.phi.args[i].vreg);
                    }
                    fputs("]\n", out);
                    break;
                case MIR_BR:
                    fprintf(out, "br bb%d\n", inst->as.br.target->id);
                    break;
                case MIR_CONDBR:
                    fprintf(out, "condbr %%%d, bb%d, bb%d\n",
                            inst->as.condbr.cond,
                            inst->as.condbr.then_bb->id,
                            inst->as.condbr.else_bb->id);
                    break;
                case MIR_RET:
                    fprintf(out, "ret %%%d\n", inst->as.src);
                    break;
            }
        }
    }
}

void mir_dump(MirProgram* prog, FILE* out) {
    if (!prog || !out) {
        return;
    }
    for (MirFunc* fn = prog->funcs; fn; fn = fn->next) {
        mir_dump_func(fn, out);
    }
}
