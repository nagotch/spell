#include "mir.h"
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>

static MirRange range_top(void) {
    return (MirRange){ .known = true, .lo = LONG_MIN, .hi = LONG_MAX };
}

static MirRange range_const(long v) {
    return (MirRange){ .known = true, .lo = v, .hi = v };
}

static bool range_equal(MirRange a, MirRange b) {
    return a.known == b.known && a.lo == b.lo && a.hi == b.hi;
}

static MirRange range_join(MirRange a, MirRange b) {
    if (!a.known) return b;
    if (!b.known) return a;
    MirRange r = { .known = true };
    r.lo = a.lo < b.lo ? a.lo : b.lo;
    r.hi = a.hi > b.hi ? a.hi : b.hi;
    return r;
}

static MirRange eval_range_binop(BinOp op, MirRange a, MirRange b) {
    if (!a.known || !b.known) return range_top();
    switch (op) {
        case OP_ADD: {
            __int128 lo = (__int128)a.lo + (__int128)b.lo;
            __int128 hi = (__int128)a.hi + (__int128)b.hi;
            if (lo < LONG_MIN || hi > LONG_MAX) return range_top();
            return (MirRange){ .known = true, .lo = (long)lo, .hi = (long)hi };
        }
        case OP_SUB: {
            __int128 lo = (__int128)a.lo - (__int128)b.hi;
            __int128 hi = (__int128)a.hi - (__int128)b.lo;
            if (lo < LONG_MIN || hi > LONG_MAX) return range_top();
            return (MirRange){ .known = true, .lo = (long)lo, .hi = (long)hi };
        }
        case OP_MUL: {
            __int128 p1 = (__int128)a.lo * (__int128)b.lo;
            __int128 p2 = (__int128)a.lo * (__int128)b.hi;
            __int128 p3 = (__int128)a.hi * (__int128)b.lo;
            __int128 p4 = (__int128)a.hi * (__int128)b.hi;
            __int128 lo = p1, hi = p1;
            if (p2 < lo) lo = p2; if (p2 > hi) hi = p2;
            if (p3 < lo) lo = p3; if (p3 > hi) hi = p3;
            if (p4 < lo) lo = p4; if (p4 > hi) hi = p4;
            if (lo < LONG_MIN || hi > LONG_MAX) return range_top();
            return (MirRange){ .known = true, .lo = (long)lo, .hi = (long)hi };
        }
        case OP_MOD:
            // Pythonic floor modulo by a positive constant k gives [0, k - 1]
            if (b.lo == b.hi && b.lo > 0) {
                return (MirRange){ .known = true, .lo = 0, .hi = b.lo - 1 };
            }
            return range_top();
        case OP_BITAND:
            if (b.lo >= 0 && b.hi >= 0) {
                return (MirRange){ .known = true, .lo = 0, .hi = b.hi };
            }
            if (a.lo >= 0 && a.hi >= 0) {
                return (MirRange){ .known = true, .lo = 0, .hi = a.hi };
            }
            return range_top();
        case OP_EQ:
        case OP_NE:
        case OP_LT:
        case OP_LE:
            return (MirRange){ .known = true, .lo = 0, .hi = 1 };
        default:
            return range_top();
    }
}

static void mark_vreg_use(int* uses, MirInst** last_use, int nv, int v, MirInst* inst) {
    if (v >= 0 && v < nv) {
        uses[v]++;
        last_use[v] = inst;
    }
}

MirFuncAnalysis* mir_analyze_func(CompileContext* ctx, MirFunc* fn) {
    MirFuncAnalysis* an = arena_calloc(&ctx->arena, 1, sizeof(MirFuncAnalysis));
    if (!fn || fn->next_vreg <= 0) {
        return an;
    }
    int nv = fn->next_vreg;
    an->nvregs = nv;
    an->ranges = arena_calloc(&ctx->arena, (size_t)nv, sizeof(MirRange));
    an->use_count = arena_calloc(&ctx->arena, (size_t)nv, sizeof(int));
    an->last_use = arena_calloc(&ctx->arena, (size_t)nv, sizeof(MirInst*));

    // 1. Fixed-point SSA value-range interval analysis (with widening bound)
    const int max_iters = 16;
    for (int iter = 0; iter < max_iters; iter++) {
        bool changed = false;
        for (MirBlock* bb = fn->blocks; bb; bb = bb->next) {
            for (MirInst* inst = bb->first; inst; inst = inst->next) {
                int d = inst->dst;
                if (d < 0 || d >= nv) continue;
                MirRange next = range_top();
                switch (inst->op) {
                    case MIR_CONST:
                        next = range_const(inst->as.imm);
                        break;
                    case MIR_COPY:
                        if (inst->as.src >= 0 && inst->as.src < nv) {
                            next = an->ranges[inst->as.src];
                        }
                        break;
                    case MIR_PARAM:
                    case MIR_LOAD_GLOBAL:
                    case MIR_LOAD_INDIR:
                    case MIR_LOAD_FIELD:
                    case MIR_CALL:
                    case MIR_POW:
                        next = range_top();
                        break;
                    case MIR_UNARY:
                        if (inst->as.unary.op == OP_NOT) {
                            next = (MirRange){ .known = true, .lo = 0, .hi = 1 };
                        } else if (inst->as.unary.op == OP_POPCOUNT || inst->as.unary.op == OP_CTZ
                                || inst->as.unary.op == OP_CTZNZ) {
                            next = (MirRange){ .known = true, .lo = 0, .hi = 64 };
                        } else {
                            next = range_top();
                        }
                        break;
                    case MIR_BINOP: {
                        MirRange lr = (inst->as.binop.lhs >= 0 && inst->as.binop.lhs < nv)
                            ? an->ranges[inst->as.binop.lhs] : range_top();
                        MirRange rr = (inst->as.binop.rhs >= 0 && inst->as.binop.rhs < nv)
                            ? an->ranges[inst->as.binop.rhs] : range_top();
                        next = eval_range_binop(inst->as.binop.op, lr, rr);
                        break;
                    }
                    case MIR_PHI: {
                        MirRange acc = { .known = false };
                        for (int k = 0; k < inst->as.phi.nargs; k++) {
                            int av = inst->as.phi.args[k].vreg;
                            if (av >= 0 && av < nv && an->ranges[av].known) {
                                acc = range_join(acc, an->ranges[av]);
                            } else {
                                acc = range_top();
                                break;
                            }
                        }
                        next = acc.known ? acc : range_top();
                        break;
                    }
                    default:
                        continue;
                }
                if (!an->ranges[d].known) {
                    an->ranges[d] = next;
                    changed = true;
                } else {
                    MirRange joined = range_join(an->ranges[d], next);
                    // Widen quickly on growing loop induction variables to guarantee fast convergence
                    if (iter >= 4 && !range_equal(joined, an->ranges[d])) {
                        if (joined.lo < an->ranges[d].lo) joined.lo = LONG_MIN;
                        if (joined.hi > an->ranges[d].hi) joined.hi = LONG_MAX;
                    }
                    if (!range_equal(joined, an->ranges[d])) {
                        an->ranges[d] = joined;
                        changed = true;
                    }
                }
            }
        }
        if (!changed) break;
    }

    // 2. SSA liveness / last-use counts & escape/side-effect summary
    // Propagate parameter provenance bitmask across copies/phis to track escapes precisely.
    unsigned char* param_bits = calloc((size_t)nv, sizeof(unsigned char));
    for (MirBlock* bb = fn->blocks; bb; bb = bb->next) {
        for (MirInst* inst = bb->first; inst; inst = inst->next) {
            if (inst->op == MIR_PARAM && inst->dst >= 0 && inst->dst < nv &&
                inst->as.param_idx >= 0 && inst->as.param_idx < 6) {
                param_bits[inst->dst] |= (unsigned char)(1u << inst->as.param_idx);
            } else if (inst->op == MIR_COPY && inst->dst >= 0 && inst->dst < nv &&
                       inst->as.src >= 0 && inst->as.src < nv) {
                param_bits[inst->dst] |= param_bits[inst->as.src];
            } else if (inst->op == MIR_PHI && inst->dst >= 0 && inst->dst < nv) {
                for (int k = 0; k < inst->as.phi.nargs; k++) {
                    int av = inst->as.phi.args[k].vreg;
                    if (av >= 0 && av < nv) {
                        param_bits[inst->dst] |= param_bits[av];
                    }
                }
            }

            switch (inst->op) {
                case MIR_COPY:
                    mark_vreg_use(an->use_count, an->last_use, nv, inst->as.src, inst);
                    break;
                case MIR_RET:
                    mark_vreg_use(an->use_count, an->last_use, nv, inst->as.src, inst);
                    if (inst->as.src >= 0 && inst->as.src < nv) {
                        for (int p = 0; p < 6; p++) {
                            if (param_bits[inst->as.src] & (1u << p)) {
                                an->param_escapes[p] = true;
                            }
                        }
                    }
                    break;
                case MIR_BINOP:
                    mark_vreg_use(an->use_count, an->last_use, nv, inst->as.binop.lhs, inst);
                    mark_vreg_use(an->use_count, an->last_use, nv, inst->as.binop.rhs, inst);
                    break;
                case MIR_UNARY:
                    mark_vreg_use(an->use_count, an->last_use, nv, inst->as.unary.operand, inst);
                    break;
                case MIR_POW:
                    mark_vreg_use(an->use_count, an->last_use, nv, inst->as.pow.base, inst);
                    mark_vreg_use(an->use_count, an->last_use, nv, inst->as.pow.exp, inst);
                    break;
                case MIR_PHI:
                    for (int k = 0; k < inst->as.phi.nargs; k++) {
                        mark_vreg_use(an->use_count, an->last_use, nv, inst->as.phi.args[k].vreg, inst);
                    }
                    break;
                case MIR_CONDBR:
                    mark_vreg_use(an->use_count, an->last_use, nv, inst->as.condbr.cond, inst);
                    break;
                case MIR_LOAD_GLOBAL:
                    an->touches_globals = true;
                    break;
                case MIR_STORE_GLOBAL:
                    an->touches_globals = true;
                    an->has_side_effects = true;
                    mark_vreg_use(an->use_count, an->last_use, nv, inst->as.global.val, inst);
                    if (inst->as.global.val >= 0 && inst->as.global.val < nv) {
                        for (int p = 0; p < 6; p++) {
                            if (param_bits[inst->as.global.val] & (1u << p)) {
                                an->param_escapes[p] = true;
                            }
                        }
                    }
                    break;
                case MIR_LOAD_INDIR:
                case MIR_LOAD_FIELD:
                    mark_vreg_use(an->use_count, an->last_use, nv, inst->as.indir.ptr, inst);
                    break;
                case MIR_STORE_INDIR:
                case MIR_STORE_FIELD:
                    an->has_side_effects = true;
                    mark_vreg_use(an->use_count, an->last_use, nv, inst->as.indir.ptr, inst);
                    mark_vreg_use(an->use_count, an->last_use, nv, inst->as.indir.val, inst);
                    if (inst->as.indir.val >= 0 && inst->as.indir.val < nv) {
                        for (int p = 0; p < 6; p++) {
                            if (param_bits[inst->as.indir.val] & (1u << p)) {
                                an->param_escapes[p] = true;
                            }
                        }
                    }
                    break;
                case MIR_CALL:
                    an->has_side_effects = true;
                    for (int k = 0; k < inst->as.call.nargs; k++) {
                        int a = inst->as.call.args[k];
                        mark_vreg_use(an->use_count, an->last_use, nv, a, inst);
                        if (a >= 0 && a < nv) {
                            for (int p = 0; p < 6; p++) {
                                if (param_bits[a] & (1u << p)) {
                                    an->param_escapes[p] = true;
                                }
                            }
                        }
                    }
                    break;
                default:
                    break;
            }
        }
    }
    free(param_bits);

    for (int v = 0; v < nv; v++) {
        if (an->ranges[v].known && an->ranges[v].lo == an->ranges[v].hi) {
            an->const_vregs++;
        } else if (an->ranges[v].known &&
                   (an->ranges[v].lo > LONG_MIN || an->ranges[v].hi < LONG_MAX)) {
            an->bounded_vregs++;
        }
        if (an->use_count[v] == 1) {
            an->single_use_vregs++;
        }
    }
    return an;
}

void mir_analyze_program(MirProgram* prog) {
    if (!prog) return;
    for (MirFunc* fn = prog->funcs; fn; fn = fn->next) {
        fn->analysis = mir_analyze_func(prog->ctx, fn);
    }
}

void mir_dump_analysis(MirProgram* prog, FILE* out) {
    if (!prog || !out) return;
    for (MirFunc* fn = prog->funcs; fn; fn = fn->next) {
        MirFuncAnalysis* an = fn->analysis;
        if (!an) continue;
        fprintf(out, "mir analysis %.*s: const=%d bounded=%d single_use=%d globals=%d side_eff=%d esc=[",
                fn->name_len, fn->name, an->const_vregs, an->bounded_vregs,
                an->single_use_vregs, an->touches_globals ? 1 : 0,
                an->has_side_effects ? 1 : 0);
        for (int p = 0; p < fn->nparams && p < 6; p++) {
            if (p) fputc(',', out);
            fputc(an->param_escapes[p] ? '1' : '0', out);
        }
        fputs("]\n", out);
        for (int v = 0; v < an->nvregs; v++) {
            if (an->ranges[v].known &&
                (an->ranges[v].lo > LONG_MIN || an->ranges[v].hi < LONG_MAX)) {
                fprintf(out, "  %%%d: [%ld, %ld] (uses=%d)\n",
                        v, an->ranges[v].lo, an->ranges[v].hi, an->use_count[v]);
            }
        }
    }
}
