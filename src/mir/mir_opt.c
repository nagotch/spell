#include "mir.h"
#include <limits.h>
#include <stdlib.h>
#include <string.h>

#define INLINE_INST_LIMIT 48
#define INLINE_BLOCK_LIMIT 12
#define INLINE_MAX_PER_FN 16

static bool inst_has_side_effect(MirInst* inst) {
    return inst->op == MIR_CALL || inst->op == MIR_BR ||
           inst->op == MIR_CONDBR || inst->op == MIR_RET ||
           inst->op == MIR_STORE_GLOBAL || inst->op == MIR_STORE_INDIR ||
           inst->op == MIR_STORE_FIELD;
}

static bool inst_is_pure_value(MirInst* inst) {
    return inst->op == MIR_CONST || inst->op == MIR_COPY ||
           inst->op == MIR_PARAM || inst->op == MIR_BINOP ||
           inst->op == MIR_UNARY || inst->op == MIR_POW ||
           inst->op == MIR_PHI || inst->op == MIR_LOAD_GLOBAL ||
           inst->op == MIR_LOAD_INDIR || inst->op == MIR_LOAD_FIELD;
}

static int count_func_insts(MirFunc* fn) {
    int n = 0;
    for (MirBlock* bb = fn->blocks; bb; bb = bb->next) {
        for (MirInst* inst = bb->first; inst; inst = inst->next) {
            n++;
        }
    }
    return n;
}

static void replace_vreg_in_inst(MirInst* inst, int old_v, int new_v) {
    switch (inst->op) {
        case MIR_COPY:
        case MIR_RET:
            if (inst->as.src == old_v) inst->as.src = new_v;
            break;
        case MIR_BINOP:
            if (inst->as.binop.lhs == old_v) inst->as.binop.lhs = new_v;
            if (inst->as.binop.rhs == old_v) inst->as.binop.rhs = new_v;
            break;
        case MIR_UNARY:
            if (inst->as.unary.operand == old_v) inst->as.unary.operand = new_v;
            break;
        case MIR_POW:
            if (inst->as.pow.base == old_v) inst->as.pow.base = new_v;
            if (inst->as.pow.exp == old_v) inst->as.pow.exp = new_v;
            break;
        case MIR_CALL:
            for (int i = 0; i < inst->as.call.nargs; i++) {
                if (inst->as.call.args[i] == old_v) inst->as.call.args[i] = new_v;
            }
            break;
        case MIR_PHI:
            for (int i = 0; i < inst->as.phi.nargs; i++) {
                if (inst->as.phi.args[i].vreg == old_v) inst->as.phi.args[i].vreg = new_v;
            }
            break;
        case MIR_CONDBR:
            if (inst->as.condbr.cond == old_v) inst->as.condbr.cond = new_v;
            break;
        case MIR_STORE_GLOBAL:
            if (inst->as.global.val == old_v) inst->as.global.val = new_v;
            break;
        case MIR_LOAD_INDIR:
        case MIR_LOAD_FIELD:
            if (inst->as.indir.ptr == old_v) inst->as.indir.ptr = new_v;
            break;
        case MIR_STORE_INDIR:
        case MIR_STORE_FIELD:
            if (inst->as.indir.ptr == old_v) inst->as.indir.ptr = new_v;
            if (inst->as.indir.val == old_v) inst->as.indir.val = new_v;
            break;
        default:
            break;
    }
}

static void replace_all_uses(MirFunc* fn, int old_v, int new_v) {
    if (old_v == new_v || old_v < 0 || new_v < 0) {
        return;
    }
    for (MirBlock* bb = fn->blocks; bb; bb = bb->next) {
        for (MirInst* inst = bb->first; inst; inst = inst->next) {
            replace_vreg_in_inst(inst, old_v, new_v);
        }
    }
}

static bool eval_binop(BinOp op, long a, long b, long* out) {
    switch (op) {
        case OP_ADD: *out = (long)((unsigned long)a + (unsigned long)b); return true;
        case OP_SUB: *out = (long)((unsigned long)a - (unsigned long)b); return true;
        case OP_MUL: *out = (long)((unsigned long)a * (unsigned long)b); return true;
        case OP_DIV:
            if (b == 0 || (a == LONG_MIN && b == -1)) return false;
            {
                long q = a / b;
                long r = a % b;
                if (r != 0 && ((r < 0) != (b < 0))) q--;
                *out = q;
            }
            return true;
        case OP_MOD:
            if (b == 0 || (a == LONG_MIN && b == -1)) return false;
            {
                long r = a % b;
                if (r != 0 && ((r < 0) != (b < 0))) r += b;
                *out = r;
            }
            return true;
        case OP_EQ: *out = (a == b) ? 1 : 0; return true;
        case OP_NE: *out = (a != b) ? 1 : 0; return true;
        case OP_LT: *out = (a < b) ? 1 : 0; return true;
        case OP_LE: *out = (a <= b) ? 1 : 0; return true;
        case OP_BITAND: *out = a & b; return true;
        case OP_BITOR: *out = a | b; return true;
        case OP_BITXOR: *out = a ^ b; return true;
        case OP_SHL:
            if (b < 0 || b >= 64) return false;
            *out = (long)((unsigned long)a << b);
            return true;
        case OP_SHR:
            if (b < 0 || b >= 64) return false;
            *out = a >> b;
            return true;
        default:
            return false;
    }
}

static bool fold_and_simplify(CompileContext* ctx, MirFunc* fn) {
    bool changed = false;
    int nv = fn->next_vreg;
    if (nv <= 0) {
        return false;
    }
    bool* is_const = calloc((size_t)nv, sizeof(bool));
    long* const_val = calloc((size_t)nv, sizeof(long));
    int* copy_of = calloc((size_t)nv, sizeof(int));
    for (int i = 0; i < nv; i++) {
        copy_of[i] = i;
    }

    // Collect constants and copies
    for (MirBlock* bb = fn->blocks; bb; bb = bb->next) {
        for (MirInst* inst = bb->first; inst; inst = inst->next) {
            if (inst->dst >= 0 && inst->dst < nv) {
                if (inst->op == MIR_CONST) {
                    is_const[inst->dst] = true;
                    const_val[inst->dst] = inst->as.imm;
                } else if (inst->op == MIR_COPY) {
                    copy_of[inst->dst] = inst->as.src;
                }
            }
        }
    }

    // Resolve transitive copies
    for (int i = 0; i < nv; i++) {
        int cur = copy_of[i];
        int steps = 0;
        while (cur >= 0 && cur < nv && copy_of[cur] != cur && steps < nv) {
            cur = copy_of[cur];
            steps++;
        }
        copy_of[i] = cur;
        if (cur >= 0 && cur < nv && is_const[cur] && !is_const[i]) {
            is_const[i] = true;
            const_val[i] = const_val[cur];
        }
    }

    // Apply copy propagation + constant folding + algebraic simplification
    for (MirBlock* bb = fn->blocks; bb; bb = bb->next) {
        for (MirInst* inst = bb->first; inst; ) {
            MirInst* next = inst->next;
            // Rewrite operands through copy_of
            switch (inst->op) {
                case MIR_COPY:
                    if (inst->dst >= 0 && inst->dst != inst->as.src) {
                        int tgt = copy_of[inst->as.src];
                        replace_all_uses(fn, inst->dst, tgt);
                        mir_remove_inst(inst);
                        fn->eliminated_insts++;
                        changed = true;
                        inst = next;
                        continue;
                    }
                    break;
                case MIR_BINOP: {
                    int lhs = copy_of[inst->as.binop.lhs];
                    int rhs = copy_of[inst->as.binop.rhs];
                    if (lhs != inst->as.binop.lhs) { inst->as.binop.lhs = lhs; changed = true; }
                    if (rhs != inst->as.binop.rhs) { inst->as.binop.rhs = rhs; changed = true; }

                    if (is_const[lhs] && is_const[rhs]) {
                        long val;
                        if (eval_binop(inst->as.binop.op, const_val[lhs], const_val[rhs], &val)) {
                            inst->op = MIR_CONST;
                            inst->as.imm = val;
                            is_const[inst->dst] = true;
                            const_val[inst->dst] = val;
                            fn->folded_ops++;
                            changed = true;
                            break;
                        }
                    }
                    // Algebraic identities
                    BinOp op = inst->as.binop.op;
                    if (op == OP_ADD) {
                        if (is_const[rhs] && const_val[rhs] == 0) {
                            inst->op = MIR_COPY; inst->as.src = lhs; fn->folded_ops++; changed = true;
                        } else if (is_const[lhs] && const_val[lhs] == 0) {
                            inst->op = MIR_COPY; inst->as.src = rhs; fn->folded_ops++; changed = true;
                        }
                    } else if (op == OP_SUB) {
                        if (is_const[rhs] && const_val[rhs] == 0) {
                            inst->op = MIR_COPY; inst->as.src = lhs; fn->folded_ops++; changed = true;
                        } else if (lhs == rhs) {
                            inst->op = MIR_CONST; inst->as.imm = 0; fn->folded_ops++; changed = true;
                        }
                    } else if (op == OP_MUL) {
                        if ((is_const[rhs] && const_val[rhs] == 0) ||
                            (is_const[lhs] && const_val[lhs] == 0)) {
                            inst->op = MIR_CONST; inst->as.imm = 0; fn->folded_ops++; changed = true;
                        } else if (is_const[rhs] && const_val[rhs] == 1) {
                            inst->op = MIR_COPY; inst->as.src = lhs; fn->folded_ops++; changed = true;
                        } else if (is_const[lhs] && const_val[lhs] == 1) {
                            inst->op = MIR_COPY; inst->as.src = rhs; fn->folded_ops++; changed = true;
                        }
                    } else if (op == OP_DIV) {
                        if (is_const[rhs] && const_val[rhs] == 1) {
                            inst->op = MIR_COPY; inst->as.src = lhs; fn->folded_ops++; changed = true;
                        }
                    } else if (op == OP_BITOR || op == OP_BITXOR) {
                        if (is_const[rhs] && const_val[rhs] == 0) {
                            inst->op = MIR_COPY; inst->as.src = lhs; fn->folded_ops++; changed = true;
                        } else if (is_const[lhs] && const_val[lhs] == 0) {
                            inst->op = MIR_COPY; inst->as.src = rhs; fn->folded_ops++; changed = true;
                        } else if (op == OP_BITXOR && lhs == rhs) {
                            inst->op = MIR_CONST; inst->as.imm = 0; fn->folded_ops++; changed = true;
                        } else if (op == OP_BITOR && lhs == rhs) {
                            inst->op = MIR_COPY; inst->as.src = lhs; fn->folded_ops++; changed = true;
                        }
                    } else if (op == OP_BITAND) {
                        if ((is_const[rhs] && const_val[rhs] == 0) ||
                            (is_const[lhs] && const_val[lhs] == 0)) {
                            inst->op = MIR_CONST; inst->as.imm = 0; fn->folded_ops++; changed = true;
                        } else if (lhs == rhs) {
                            inst->op = MIR_COPY; inst->as.src = lhs; fn->folded_ops++; changed = true;
                        }
                    } else if (op == OP_SHL || op == OP_SHR) {
                        if (is_const[rhs] && const_val[rhs] == 0) {
                            inst->op = MIR_COPY; inst->as.src = lhs; fn->folded_ops++; changed = true;
                        }
                    } else if (op == OP_EQ || op == OP_LE) {
                        if (lhs == rhs) {
                            inst->op = MIR_CONST; inst->as.imm = 1; fn->folded_ops++; changed = true;
                        }
                    } else if (op == OP_NE || op == OP_LT) {
                        if (lhs == rhs) {
                            inst->op = MIR_CONST; inst->as.imm = 0; fn->folded_ops++; changed = true;
                        }
                    }
                    break;
                }
                case MIR_UNARY: {
                    int opnd = copy_of[inst->as.unary.operand];
                    if (opnd != inst->as.unary.operand) { inst->as.unary.operand = opnd; changed = true; }
                    if (is_const[opnd]) {
                        long v = const_val[opnd];
                        inst->op = MIR_CONST;
                        switch (inst->as.unary.op) {
                            case OP_NOT: inst->as.imm = v == 0 ? 1 : 0; break;
                            case OP_POPCOUNT: inst->as.imm = __builtin_popcountl((unsigned long)v); break;
                            case OP_CTZ: inst->as.imm = v == 0 ? 64 : __builtin_ctzl((unsigned long)v); break;
                            // 0 でない前提の ctz。0 が来たら実行時と同じく 64 とみなして害はない
                            case OP_CTZNZ: inst->as.imm = v == 0 ? 64 : __builtin_ctzl((unsigned long)v); break;
                            default: inst->as.imm = ~v; break;
                        }
                        is_const[inst->dst] = true;
                        const_val[inst->dst] = inst->as.imm;
                        fn->folded_ops++;
                        changed = true;
                    }
                    break;
                }
                case MIR_PHI: {
                    int unique = -1;
                    bool trivial = true;
                    for (int k = 0; k < inst->as.phi.nargs; k++) {
                        int av = copy_of[inst->as.phi.args[k].vreg];
                        if (av != inst->as.phi.args[k].vreg) {
                            inst->as.phi.args[k].vreg = av;
                            changed = true;
                        }
                        if (av == inst->dst) {
                            continue;
                        }
                        if (unique == -1) {
                            unique = av;
                        } else if (unique != av) {
                            trivial = false;
                        }
                    }
                    if (trivial && unique >= 0) {
                        replace_all_uses(fn, inst->dst, unique);
                        mir_remove_inst(inst);
                        fn->eliminated_insts++;
                        changed = true;
                    }
                    break;
                }
                case MIR_CONDBR: {
                    int c = copy_of[inst->as.condbr.cond];
                    if (c != inst->as.condbr.cond) { inst->as.condbr.cond = c; changed = true; }
                    if (is_const[c]) {
                        MirBlock* target = const_val[c] ? inst->as.condbr.then_bb : inst->as.condbr.else_bb;
                        MirBlock* dead   = const_val[c] ? inst->as.condbr.else_bb : inst->as.condbr.then_bb;
                        inst->op = MIR_BR;
                        inst->as.br.target = target;
                        if (dead != target) {
                            mir_remove_pred(dead, bb);
                        }
                        mir_rebuild_preds(ctx, fn);
                        fn->folded_ops++;
                        changed = true;
                    }
                    break;
                }
                case MIR_RET: {
                    if (inst->as.src >= 0 && copy_of[inst->as.src] != inst->as.src) {
                        inst->as.src = copy_of[inst->as.src];
                        changed = true;
                    }
                    break;
                }
                case MIR_CALL: {
                    for (int k = 0; k < inst->as.call.nargs; k++) {
                        int a = copy_of[inst->as.call.args[k]];
                        if (a != inst->as.call.args[k]) {
                            inst->as.call.args[k] = a;
                            changed = true;
                        }
                    }
                    break;
                }
                case MIR_STORE_GLOBAL: {
                    int v = copy_of[inst->as.global.val];
                    if (v != inst->as.global.val) { inst->as.global.val = v; changed = true; }
                    break;
                }
                case MIR_LOAD_INDIR:
                case MIR_LOAD_FIELD: {
                    int p = copy_of[inst->as.indir.ptr];
                    if (p != inst->as.indir.ptr) { inst->as.indir.ptr = p; changed = true; }
                    break;
                }
                case MIR_STORE_INDIR:
                case MIR_STORE_FIELD: {
                    int p = copy_of[inst->as.indir.ptr];
                    int v = copy_of[inst->as.indir.val];
                    if (p != inst->as.indir.ptr) { inst->as.indir.ptr = p; changed = true; }
                    if (v != inst->as.indir.val) { inst->as.indir.val = v; changed = true; }
                    break;
                }
                default:
                    break;
            }
            inst = next;
        }
    }

    free(is_const);
    free(const_val);
    free(copy_of);
    return changed;
}

static bool local_cse(MirFunc* fn) {
    bool changed = false;
    for (MirBlock* bb = fn->blocks; bb; bb = bb->next) {
        for (MirInst* a = bb->first; a; a = a->next) {
            if (a->op != MIR_BINOP && a->op != MIR_UNARY) {
                continue;
            }
            for (MirInst* b = a->next; b; b = b->next) {
                if (b->op != a->op) {
                    continue;
                }
                bool same = false;
                if (a->op == MIR_BINOP) {
                    same = (a->as.binop.op == b->as.binop.op &&
                            a->as.binop.lhs == b->as.binop.lhs &&
                            a->as.binop.rhs == b->as.binop.rhs);
                } else if (a->op == MIR_UNARY) {
                    same = (a->as.unary.op == b->as.unary.op &&
                            a->as.unary.operand == b->as.unary.operand);
                }
                if (same && b->dst >= 0 && a->dst >= 0) {
                    replace_all_uses(fn, b->dst, a->dst);
                    MirInst* next = b->next;
                    mir_remove_inst(b);
                    fn->eliminated_insts++;
                    changed = true;
                    // Restart scan safely from a->next
                    b = a;
                    (void)next;
                }
            }
        }
    }
    return changed;
}

static void mark_used(MirInst* inst, int* uses, int nv) {
    switch (inst->op) {
        case MIR_COPY:
        case MIR_RET:
            if (inst->as.src >= 0 && inst->as.src < nv) uses[inst->as.src]++;
            break;
        case MIR_BINOP:
            if (inst->as.binop.lhs >= 0 && inst->as.binop.lhs < nv) uses[inst->as.binop.lhs]++;
            if (inst->as.binop.rhs >= 0 && inst->as.binop.rhs < nv) uses[inst->as.binop.rhs]++;
            break;
        case MIR_UNARY:
            if (inst->as.unary.operand >= 0 && inst->as.unary.operand < nv) uses[inst->as.unary.operand]++;
            break;
        case MIR_POW:
            if (inst->as.pow.base >= 0 && inst->as.pow.base < nv) uses[inst->as.pow.base]++;
            if (inst->as.pow.exp >= 0 && inst->as.pow.exp < nv) uses[inst->as.pow.exp]++;
            break;
        case MIR_CALL:
            for (int i = 0; i < inst->as.call.nargs; i++) {
                if (inst->as.call.args[i] >= 0 && inst->as.call.args[i] < nv) {
                    uses[inst->as.call.args[i]]++;
                }
            }
            break;
        case MIR_PHI:
            for (int i = 0; i < inst->as.phi.nargs; i++) {
                int v = inst->as.phi.args[i].vreg;
                if (v >= 0 && v < nv) uses[v]++;
            }
            break;
        case MIR_CONDBR:
            if (inst->as.condbr.cond >= 0 && inst->as.condbr.cond < nv) uses[inst->as.condbr.cond]++;
            break;
        case MIR_STORE_GLOBAL:
            if (inst->as.global.val >= 0 && inst->as.global.val < nv) uses[inst->as.global.val]++;
            break;
        case MIR_LOAD_INDIR:
        case MIR_LOAD_FIELD:
            if (inst->as.indir.ptr >= 0 && inst->as.indir.ptr < nv) uses[inst->as.indir.ptr]++;
            break;
        case MIR_STORE_INDIR:
        case MIR_STORE_FIELD:
            if (inst->as.indir.ptr >= 0 && inst->as.indir.ptr < nv) uses[inst->as.indir.ptr]++;
            if (inst->as.indir.val >= 0 && inst->as.indir.val < nv) uses[inst->as.indir.val]++;
            break;
        default:
            break;
    }
}

static bool dead_code_elim(MirFunc* fn) {
    bool changed = false;
    int nv = fn->next_vreg;
    if (nv <= 0) {
        return false;
    }
    int* uses = calloc((size_t)nv, sizeof(int));
    for (MirBlock* bb = fn->blocks; bb; bb = bb->next) {
        for (MirInst* inst = bb->first; inst; inst = inst->next) {
            mark_used(inst, uses, nv);
        }
    }
    for (MirBlock* bb = fn->blocks; bb; bb = bb->next) {
        for (MirInst* inst = bb->first; inst; ) {
            MirInst* next = inst->next;
            if (inst_is_pure_value(inst) && !inst_has_side_effect(inst) &&
                inst->dst >= 0 && inst->dst < nv && uses[inst->dst] == 0) {
                mir_remove_inst(inst);
                fn->eliminated_insts++;
                changed = true;
            }
            inst = next;
        }
    }
    free(uses);
    return changed;
}

static void mark_reachable(MirBlock* bb, bool* vis, int max_id) {
    if (!bb || bb->id < 0 || bb->id >= max_id || vis[bb->id]) {
        return;
    }
    vis[bb->id] = true;
    if (!bb->last) {
        return;
    }
    if (bb->last->op == MIR_BR) {
        mark_reachable(bb->last->as.br.target, vis, max_id);
    } else if (bb->last->op == MIR_CONDBR) {
        mark_reachable(bb->last->as.condbr.then_bb, vis, max_id);
        mark_reachable(bb->last->as.condbr.else_bb, vis, max_id);
    }
}

static bool cleanup_cfg(CompileContext* ctx, MirFunc* fn) {
    bool changed = false;
    int max_id = fn->nblocks;
    if (max_id <= 0) {
        return false;
    }
    bool* vis = calloc((size_t)max_id, sizeof(bool));
    mark_reachable(fn->entry, vis, max_id);

    // Remove unreachable blocks
    MirBlock** link = &fn->blocks;
    while (*link) {
        MirBlock* bb = *link;
        if (!vis[bb->id]) {
            *link = bb->next;
            // Remove bb from all phi nodes of remaining blocks
            for (MirBlock* ob = fn->blocks; ob; ob = ob->next) {
                mir_remove_pred(ob, bb);
            }
            changed = true;
        } else {
            link = &bb->next;
        }
    }
    free(vis);

    if (changed) {
        mir_rebuild_preds(ctx, fn);
    }

    // Merge linear blocks: A -> B where A has only succ B and B has only pred A
    for (MirBlock* a = fn->blocks; a; a = a->next) {
        if (!a->last || a->last->op != MIR_BR) {
            continue;
        }
        MirBlock* b = a->last->as.br.target;
        if (b == a || b == fn->entry || b->npreds != 1 || b->preds[0] != a) {
            continue;
        }
        // Don't merge if b has phis (they should already be trivial)
        if (b->first && b->first->op == MIR_PHI) {
            continue;
        }
        mir_remove_inst(a->last);
        while (b->first) {
            MirInst* i = b->first;
            mir_remove_inst(i);
            mir_append_inst(a, i);
        }
        // Update phis referencing b to reference a
        for (MirBlock* ob = fn->blocks; ob; ob = ob->next) {
            for (MirInst* inst = ob->first; inst && inst->op == MIR_PHI; inst = inst->next) {
                for (int k = 0; k < inst->as.phi.nargs; k++) {
                    if (inst->as.phi.args[k].pred == b) {
                        inst->as.phi.args[k].pred = a;
                    }
                }
            }
        }
        // Unlink b
        for (MirBlock** link2 = &fn->blocks; *link2; link2 = &(*link2)->next) {
            if (*link2 == b) {
                *link2 = b->next;
                break;
            }
        }
        mir_rebuild_preds(ctx, fn);
        changed = true;
        break; // restart cleanly
    }
    return changed;
}

static bool is_inline_candidate(MirFunc* caller, MirFunc* callee) {
    if (!callee || callee == caller || !callee->eligible || !callee->entry) {
        return false;
    }
    if (callee->nblocks > INLINE_BLOCK_LIMIT) {
        return false;
    }
    int ninst = count_func_insts(callee);
    if (ninst == 0 || ninst > INLINE_INST_LIMIT) {
        return false;
    }
    // Reject direct self-recursive callees
    for (MirBlock* bb = callee->blocks; bb; bb = bb->next) {
        for (MirInst* inst = bb->first; inst; inst = inst->next) {
            if (inst->op == MIR_CALL && inst->as.call.callee == callee) {
                return false;
            }
        }
    }
    return true;
}

static bool inline_call(CompileContext* ctx, MirFunc* caller, MirInst* call_inst) {
    MirFunc* callee = call_inst->as.call.callee;
    if (!is_inline_candidate(caller, callee)) {
        return false;
    }

    MirBlock* call_bb = call_inst->parent;
    int call_dst = call_inst->dst;

    // Split call_bb after call_inst into cont_bb
    MirBlock* cont_bb = mir_new_block(ctx, caller);
    for (MirInst* i = call_inst->next; i; ) {
        MirInst* next = i->next;
        mir_remove_inst(i);
        mir_append_inst(cont_bb, i);
        i = next;
    }
    // Update phi predecessors that pointed to call_bb to now point to cont_bb
    for (MirBlock* ob = caller->blocks; ob; ob = ob->next) {
        if (ob == cont_bb) continue;
        for (MirInst* inst = ob->first; inst && inst->op == MIR_PHI; inst = inst->next) {
            for (int k = 0; k < inst->as.phi.nargs; k++) {
                if (inst->as.phi.args[k].pred == call_bb) {
                    inst->as.phi.args[k].pred = cont_bb;
                }
            }
        }
    }

    // Remove the call instruction itself
    mir_remove_inst(call_inst);

    // Map callee blocks -> cloned blocks
    int cblocks = callee->nblocks;
    MirBlock** bmap = calloc((size_t)cblocks, sizeof(MirBlock*));
    for (MirBlock* cb = callee->blocks; cb; cb = cb->next) {
        bmap[cb->id] = mir_new_block(ctx, caller);
    }

    // Map callee vregs -> caller vregs
    int cvregs = callee->next_vreg;
    int* vmap = calloc((size_t)(cvregs > 0 ? cvregs : 1), sizeof(int));
    for (int i = 0; i < cvregs; i++) {
        vmap[i] = caller->next_vreg++;
    }

    // Jump from call_bb into cloned entry
    MirInst* enter_br = mir_new_inst(ctx, MIR_BR, -1);
    enter_br->as.br.target = bmap[callee->entry->id];
    mir_append_inst(call_bb, enter_br);

    // Track return values for phi insertion in cont_bb
    int nrets = 0;
    MirBlock* ret_blocks[32];
    int ret_vals[32];

    for (MirBlock* cb = callee->blocks; cb; cb = cb->next) {
        MirBlock* nb = bmap[cb->id];
        for (MirInst* ci = cb->first; ci; ci = ci->next) {
            if (ci->op == MIR_PARAM) {
                MirInst* ni = mir_new_inst(ctx, MIR_COPY, vmap[ci->dst]);
                ni->as.src = call_inst->as.call.args[ci->as.param_idx];
                mir_append_inst(nb, ni);
            } else if (ci->op == MIR_RET) {
                int rv = (ci->as.src >= 0) ? vmap[ci->as.src] : -1;
                if (nrets < 32) {
                    ret_blocks[nrets] = nb;
                    ret_vals[nrets] = rv;
                    nrets++;
                }
                MirInst* br = mir_new_inst(ctx, MIR_BR, -1);
                br->as.br.target = cont_bb;
                mir_append_inst(nb, br);
            } else {
                MirInst* ni = mir_new_inst(ctx, ci->op, ci->dst >= 0 ? vmap[ci->dst] : -1);
                ni->as = ci->as;
                switch (ci->op) {
                    case MIR_COPY:
                        ni->as.src = vmap[ci->as.src];
                        break;
                    case MIR_BINOP:
                        ni->as.binop.lhs = vmap[ci->as.binop.lhs];
                        ni->as.binop.rhs = vmap[ci->as.binop.rhs];
                        break;
                    case MIR_UNARY:
                        ni->as.unary.operand = vmap[ci->as.unary.operand];
                        break;
                    case MIR_POW:
                        ni->as.pow.base = vmap[ci->as.pow.base];
                        ni->as.pow.exp = vmap[ci->as.pow.exp];
                        break;
                    case MIR_CALL:
                        for (int k = 0; k < ci->as.call.nargs; k++) {
                            ni->as.call.args[k] = vmap[ci->as.call.args[k]];
                        }
                        break;
                    case MIR_PHI:
                        ni->as.phi.args = NULL;
                        ni->as.phi.nargs = 0;
                        ni->as.phi.cap = 0;
                        for (int k = 0; k < ci->as.phi.nargs; k++) {
                            mir_phi_add_arg(ctx, ni, bmap[ci->as.phi.args[k].pred->id],
                                            vmap[ci->as.phi.args[k].vreg]);
                        }
                        break;
                    case MIR_BR:
                        ni->as.br.target = bmap[ci->as.br.target->id];
                        break;
                    case MIR_CONDBR:
                        ni->as.condbr.cond = vmap[ci->as.condbr.cond];
                        ni->as.condbr.then_bb = bmap[ci->as.condbr.then_bb->id];
                        ni->as.condbr.else_bb = bmap[ci->as.condbr.else_bb->id];
                        break;
                    case MIR_STORE_GLOBAL:
                        ni->as.global.val = vmap[ci->as.global.val];
                        break;
                    case MIR_LOAD_INDIR:
                    case MIR_LOAD_FIELD:
                        ni->as.indir.ptr = vmap[ci->as.indir.ptr];
                        break;
                    case MIR_STORE_INDIR:
                    case MIR_STORE_FIELD:
                        ni->as.indir.ptr = vmap[ci->as.indir.ptr];
                        ni->as.indir.val = vmap[ci->as.indir.val];
                        break;
                    default:
                        break;
                }
                mir_append_inst(nb, ni);
            }
        }
    }

    // Bind return value into call_dst
    if (call_dst >= 0 && nrets > 0) {
        if (nrets == 1) {
            if (ret_vals[0] >= 0) {
                replace_all_uses(caller, call_dst, ret_vals[0]);
            }
        } else {
            MirInst* phi = mir_new_inst(ctx, MIR_PHI, call_dst);
            for (int k = 0; k < nrets; k++) {
                mir_phi_add_arg(ctx, phi, ret_blocks[k], ret_vals[k]);
            }
            mir_prepend_inst(cont_bb, phi);
        }
    }

    free(bmap);
    free(vmap);

    // Reorder callee blocks + cont_bb immediately after call_bb so block list order
    // stays close to reverse post-order for Linear Scan RA live interval numbering!
    {
        MirBlock* after = call_bb->next;
        // Collect newly created blocks in order: [first_new .. last_new] where last is cont_bb?
        // Actually cont_bb was created FIRST, followed by callee cloned blocks.
        // Move callee cloned blocks (cont_bb->next .. tail) right before cont_bb.
        MirBlock* cont_next = cont_bb->next;
        if (cont_next) {
            MirBlock* tail = cont_next;
            while (tail->next) tail = tail->next;
            // Detach cont_bb from call_bb (or wherever it sits)
            MirBlock* prev_c = caller->blocks;
            while (prev_c && prev_c->next != cont_bb) prev_c = prev_c->next;
            if (prev_c) {
                prev_c->next = NULL; // truncate old tail starting at cont_bb
            }
            // Re-link: call_bb -> cont_next..tail -> cont_bb -> after
            if (after != cont_bb) {
                MirBlock* end_old = after;
                while (end_old && end_old->next) end_old = end_old->next;
                call_bb->next = cont_next;
                tail->next = cont_bb;
                cont_bb->next = after;
            } else {
                call_bb->next = cont_next;
                tail->next = cont_bb;
                cont_bb->next = NULL;
            }
        }
        // Renumber block IDs sequentially to match list order
        int id = 0;
        for (MirBlock* mb = caller->blocks; mb; mb = mb->next) {
            mb->id = id++;
        }
        caller->nblocks = id;
    }

    mir_rebuild_preds(ctx, caller);
    caller->inlined_calls++;
    return true;
}

static bool run_inlining(CompileContext* ctx, MirFunc* fn) {
    if (!ctx->enable_inlining || fn->inlined_calls >= INLINE_MAX_PER_FN) {
        return false;
    }
    bool changed = false;
    for (MirBlock* bb = fn->blocks; bb; bb = bb->next) {
        for (MirInst* inst = bb->first; inst; inst = inst->next) {
            if (inst->op == MIR_CALL && inst->as.call.callee) {
                if (inline_call(ctx, fn, inst)) {
                    changed = true;
                    return true; // restart cleanly after CFG splice
                }
            }
        }
    }
    return changed;
}

static bool licm_hoist_invariants(MirFunc* fn) {
    bool changed = false;
    int nv = fn->next_vreg;
    if (nv <= 0 || !fn->blocks) {
        return false;
    }

    // Track defining block, instruction, and known non-zero constant status for each vreg
    MirBlock** def_bb = calloc((size_t)nv, sizeof(MirBlock*));
    MirInst** def_inst = calloc((size_t)nv, sizeof(MirInst*));
    bool* is_nonzero_const = calloc((size_t)nv, sizeof(bool));
    for (MirBlock* bb = fn->blocks; bb; bb = bb->next) {
        for (MirInst* inst = bb->first; inst; inst = inst->next) {
            if (inst->dst >= 0 && inst->dst < nv) {
                def_bb[inst->dst] = bb;
                def_inst[inst->dst] = inst;
                if (inst->op == MIR_CONST && inst->as.imm != 0 && inst->as.imm != -1) {
                    is_nonzero_const[inst->dst] = true;
                }
            }
        }
    }

    // For each natural loop header `hdr` (with single external preheader `pre` and backedge `latch`):
    for (MirBlock* hdr = fn->blocks; hdr; hdr = hdr->next) {
        if (hdr->npreds != 2) continue;
        MirBlock* pre = NULL;
        MirBlock* latch = NULL;
        for (int p = 0; p < 2; p++) {
            if (hdr->preds[p]->id >= hdr->id) {
                latch = hdr->preds[p];
            } else {
                pre = hdr->preds[p];
            }
        }
        if (!pre || !latch || !pre->last || pre->last->op != MIR_BR) continue;
        // Only hoist from blocks belonging strictly to the immediate loop body
        for (MirBlock* bb = hdr->next; bb && bb->id <= latch->id; bb = bb->next) {
            if (bb->npreds != 1 || bb->preds[0] != hdr) continue;
            for (MirInst* inst = bb->first; inst; ) {
                MirInst* next = inst->next;
                if (inst->op == MIR_BINOP && inst->dst >= 0) {
                    BinOp op = inst->as.binop.op;
                    int lhs = inst->as.binop.lhs;
                    int rhs = inst->as.binop.rhs;
                    bool safe_div = (op != OP_DIV && op != OP_MOD) ||
                                    (rhs >= 0 && rhs < nv && is_nonzero_const[rhs]);
                    bool lhs_const = (lhs >= 0 && lhs < nv && def_inst[lhs] && def_inst[lhs]->op == MIR_CONST);
                    bool rhs_const = (rhs >= 0 && rhs < nv && def_inst[rhs] && def_inst[rhs]->op == MIR_CONST);
                    // Operands defined strictly before header (or pure constants) -> loop-invariant
                    bool lhs_inv = lhs_const || (lhs >= 0 && lhs < nv && def_bb[lhs] && def_bb[lhs]->id < hdr->id);
                    bool rhs_inv = rhs_const || (rhs >= 0 && rhs < nv && def_bb[rhs] && def_bb[rhs]->id < hdr->id);
                    if (safe_div && lhs_inv && rhs_inv) {
                        if (lhs_const && def_bb[lhs]->id >= hdr->id) {
                            if (def_inst[lhs] == next) next = next->next;
                            mir_remove_inst(def_inst[lhs]);
                            mir_insert_before(pre->last, def_inst[lhs]);
                            def_bb[lhs] = pre;
                        }
                        if (rhs_const && rhs != lhs && def_bb[rhs]->id >= hdr->id) {
                            if (def_inst[rhs] == next) next = next->next;
                            mir_remove_inst(def_inst[rhs]);
                            mir_insert_before(pre->last, def_inst[rhs]);
                            def_bb[rhs] = pre;
                        }
                        mir_remove_inst(inst);
                        mir_insert_before(pre->last, inst);
                        def_bb[inst->dst] = pre;
                        fn->folded_ops++;
                        changed = true;
                    }
                }
                inst = next;
            }
        }
    }

    free(def_bb);
    free(def_inst);
    free(is_nonzero_const);
    return changed;
}

void mir_optimize_program(MirProgram* prog) {
    if (!prog) {
        return;
    }
    CompileContext* ctx = prog->ctx;

    // Pass 1: initial local scalar cleanups on every function
    for (MirFunc* fn = prog->funcs; fn; fn = fn->next) {
        for (int iter = 0; iter < 6; iter++) {
            bool c = false;
            c |= fold_and_simplify(ctx, fn);
            c |= local_cse(fn);
            c |= dead_code_elim(fn);
            c |= cleanup_cfg(ctx, fn);
            c |= licm_hoist_invariants(fn);
            if (!c) break;
        }
    }

    // Pass 2: generic inlining followed by full re-optimization
    for (MirFunc* fn = prog->funcs; fn; fn = fn->next) {
        bool inlined = false;
        for (int round = 0; round < INLINE_MAX_PER_FN; round++) {
            if (count_func_insts(fn) > 256) break;
            if (!run_inlining(ctx, fn)) {
                break;
            }
            inlined = true;
        }
        if (inlined) {
            for (int iter = 0; iter < 8; iter++) {
                bool c = false;
                c |= fold_and_simplify(ctx, fn);
                c |= local_cse(fn);
                c |= dead_code_elim(fn);
                c |= cleanup_cfg(ctx, fn);
                c |= licm_hoist_invariants(fn);
                if (!c) break;
            }
        }
        fn->inst_count = count_func_insts(fn);
    }
}
