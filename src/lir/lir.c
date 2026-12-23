#include "lir.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char* reg_names64[REG_COUNT] = {
    [REG_RAX] = "rax",
    [REG_RCX] = "rcx",
    [REG_RDX] = "rdx",
    [REG_RSI] = "rsi",
    [REG_RDI] = "rdi",
    [REG_R8]  = "r8",
    [REG_R9]  = "r9",
    [REG_R10] = "r10",
    [REG_R11] = "r11",
    [REG_RBX] = "rbx",
    [REG_R12] = "r12",
    [REG_R13] = "r13",
    [REG_R14] = "r14",
    [REG_R15] = "r15",
};

static const char* reg_names32[REG_COUNT] = {
    [REG_RAX] = "eax",
    [REG_RCX] = "ecx",
    [REG_RDX] = "edx",
    [REG_RSI] = "esi",
    [REG_RDI] = "edi",
    [REG_R8]  = "r8d",
    [REG_R9]  = "r9d",
    [REG_R10] = "r10d",
    [REG_R11] = "r11d",
    [REG_RBX] = "ebx",
    [REG_R12] = "r12d",
    [REG_R13] = "r13d",
    [REG_R14] = "r14d",
    [REG_R15] = "r15d",
};

static const PhysReg arg_regs[6] = {
    REG_RDI, REG_RSI, REG_RDX, REG_RCX, REG_R8, REG_R9
};

static const PhysReg callee_pool[5] = {
    REG_RBX, REG_R12, REG_R13, REG_R14, REG_R15
};

static const PhysReg caller_pool[4] = {
    REG_R10, REG_R11, REG_R8, REG_R9
};

static bool is_callee_saved(PhysReg r) {
    return r == REG_RBX || r == REG_R12 || r == REG_R13 ||
           r == REG_R14 || r == REG_R15;
}

typedef struct LiveInterval {
    int vreg;
    int start;
    int end;
    bool crosses_call;
    PhysReg reg;
    int spill_off;
} LiveInterval;

static int cmp_interval_start(const void* a, const void* b) {
    const LiveInterval* ia = (const LiveInterval*)a;
    const LiveInterval* ib = (const LiveInterval*)b;
    if (ia->start != ib->start) return ia->start - ib->start;
    return ia->vreg - ib->vreg;
}

static void touch_vreg(LiveInterval* ivs, int nv, int v, int pos) {
    if (v < 0 || v >= nv) return;
    if (ivs[v].start < 0) {
        ivs[v].start = pos;
        ivs[v].end = pos;
    } else {
        if (pos < ivs[v].start) ivs[v].start = pos;
        if (pos > ivs[v].end) ivs[v].end = pos;
    }
}

static bool lir_fits_imm32(long v);

static void lir_compute_const_folds(LirFunc* fn, int nv,
                                    bool* is_const, long* const_val,
                                    int* def_cnt, int* use_cnt,
                                    int* fold_use_cnt) {
    if (nv <= 0) return;
    for (LirBlock* bb = fn->blocks; bb; bb = bb->next) {
        for (LirInst* i = bb->first; i; i = i->next) {
            if (i->dst_vreg >= 0 && i->dst_vreg < nv) {
                def_cnt[i->dst_vreg]++;
            }
            if (i->op == LIR_CONST_VREG && i->dst_vreg >= 0 && i->dst_vreg < nv) {
                is_const[i->dst_vreg] = true;
                const_val[i->dst_vreg] = i->imm;
            }
            if (i->src_vreg >= 0 && i->src_vreg < nv) use_cnt[i->src_vreg]++;
            if (i->src2_vreg >= 0 && i->src2_vreg < nv) use_cnt[i->src2_vreg]++;
            if (i->op == LIR_CALL) {
                for (int k = 0; k < i->call_nargs; k++) {
                    int a = i->call_args[k];
                    if (a >= 0 && a < nv) use_cnt[a]++;
                }
            }
        }
    }
    for (int v = 0; v < nv; v++) {
        if (def_cnt[v] != 1) is_const[v] = false;
    }
    for (LirBlock* bb = fn->blocks; bb; bb = bb->next) {
        for (LirInst* i = bb->first; i; i = i->next) {
            if (i->op == LIR_BINOP && i->src2_vreg >= 0 && i->src2_vreg < nv &&
                i->src_vreg != i->src2_vreg && is_const[i->src2_vreg] &&
                lir_fits_imm32(const_val[i->src2_vreg])) {
                BinOp nb = i->binop;
                long val = const_val[i->src2_vreg];
                if (nb == OP_ADD || nb == OP_SUB || nb == OP_MUL ||
                    nb == OP_BITAND || nb == OP_BITOR || nb == OP_BITXOR ||
                    nb == OP_EQ || nb == OP_NE || nb == OP_LT || nb == OP_LE ||
                    ((nb == OP_SHL || nb == OP_SHR) && val >= 0 && val < 64) ||
                    ((nb == OP_DIV || nb == OP_MOD) && val != 0)) {
                    fold_use_cnt[i->src2_vreg]++;
                }
            } else if (i->op == LIR_BINOP &&
                       (i->binop == OP_ADD || i->binop == OP_MUL ||
                        i->binop == OP_BITAND || i->binop == OP_BITOR ||
                        i->binop == OP_BITXOR ||
                        i->binop == OP_EQ || i->binop == OP_NE) &&
                       i->src_vreg >= 0 && i->src_vreg < nv &&
                       i->src_vreg != i->src2_vreg && is_const[i->src_vreg] &&
                       lir_fits_imm32(const_val[i->src_vreg])) {
                fold_use_cnt[i->src_vreg]++;
            } else if (i->op == LIR_CALL) {
                for (int k = 0; k < i->call_nargs; k++) {
                    int a = i->call_args[k];
                    if (a >= 0 && a < nv && is_const[a] && lir_fits_imm32(const_val[a])) {
                        fold_use_cnt[a]++;
                    }
                }
            } else if (i->op == LIR_RET && i->src_vreg >= 0 && i->src_vreg < nv &&
                       is_const[i->src_vreg]) {
                fold_use_cnt[i->src_vreg]++;
            } else if (i->op == LIR_STORE_GLOBAL && i->src_vreg >= 0 && i->src_vreg < nv &&
                       is_const[i->src_vreg] && lir_fits_imm32(const_val[i->src_vreg])) {
                fold_use_cnt[i->src_vreg]++;
            } else if ((i->op == LIR_STORE_INDIR || i->op == LIR_STORE_FIELD) &&
                       i->src2_vreg >= 0 && i->src2_vreg < nv &&
                       is_const[i->src2_vreg] && lir_fits_imm32(const_val[i->src2_vreg])) {
                fold_use_cnt[i->src2_vreg]++;
            }
        }
    }
}

static void run_linear_scan_ra(CompileContext* ctx, LirFunc* fn, int nv) {
    RegAllocResult* ra = &fn->ra;
    memset(ra, 0, sizeof(*ra));
    ra->nvregs = nv;
    if (nv <= 0) {
        return;
    }

    ra->vreg_reg = arena_alloc(&ctx->arena, (size_t)nv * sizeof(int), 4);
    ra->vreg_spill = arena_calloc(&ctx->arena, (size_t)nv, sizeof(int));
    for (int i = 0; i < nv; i++) {
        ra->vreg_reg[i] = REG_NONE;
    }

    // If RA disabled, spill everything cleanly
    if (!ctx->enable_ra) {
        int off = 0;
        for (int i = 0; i < nv; i++) {
            off += 8;
            ra->vreg_spill[i] = off;
            ra->spilled_count++;
        }
        ra->spill_bytes = off;
        ra->frame_bytes = (off + 15) & ~15;
        return;
    }

    LiveInterval* ivs = calloc((size_t)nv, sizeof(LiveInterval));
    for (int i = 0; i < nv; i++) {
        ivs[i].vreg = i;
        ivs[i].start = -1;
        ivs[i].end = -1;
        ivs[i].reg = REG_NONE;
    }

    // Track instruction index per block start/end for loop extension
    int max_bb = 0;
    for (LirBlock* bb = fn->blocks; bb; bb = bb->next) {
        if (bb->id >= max_bb) max_bb = bb->id + 1;
    }
    int* bb_start = calloc((size_t)(max_bb + 1), sizeof(int));
    int* bb_end = calloc((size_t)(max_bb + 1), sizeof(int));
    int* def_reuse = calloc((size_t)nv, sizeof(int));
    int* def_cnt = calloc((size_t)nv, sizeof(int));
    bool* is_const = calloc((size_t)nv, sizeof(bool));
    long* const_val = calloc((size_t)nv, sizeof(long));
    int* c_def_cnt = calloc((size_t)nv, sizeof(int));
    int* c_use_cnt = calloc((size_t)nv, sizeof(int));
    int* c_fold_cnt = calloc((size_t)nv, sizeof(int));
    bool* folded_const = calloc((size_t)nv, sizeof(bool));
    lir_compute_const_folds(fn, nv, is_const, const_val, c_def_cnt, c_use_cnt, c_fold_cnt);
    for (int v = 0; v < nv; v++) {
        if (is_const[v] && c_use_cnt[v] > 0 && c_use_cnt[v] == c_fold_cnt[v]) {
            folded_const[v] = true;
        }
    }
    free(is_const);
    free(const_val);
    free(c_def_cnt);
    free(c_use_cnt);
    free(c_fold_cnt);
    for (int i = 0; i < nv; i++) def_reuse[i] = -1;
    int call_positions[512];
    int ncalls = 0;

    int pos = 0;
    for (LirBlock* bb = fn->blocks; bb; bb = bb->next) {
        bb_start[bb->id] = pos;
        for (LirInst* i = bb->first; i; i = i->next) {
            if (i->dst_vreg >= 0 && i->dst_vreg < nv) {
                def_cnt[i->dst_vreg]++;
                if (def_cnt[i->dst_vreg] == 1 && i->src_vreg >= 0 && i->src_vreg < nv &&
                    !folded_const[i->src_vreg] &&
                    (i->op == LIR_COPY_VREG || i->op == LIR_UNARY ||
                     (i->op == LIR_BINOP &&
                      (i->binop == OP_ADD || i->binop == OP_SUB ||
                       i->binop == OP_BITAND || i->binop == OP_BITOR ||
                       i->binop == OP_BITXOR || i->binop == OP_MUL ||
                       i->binop == OP_SHL || i->binop == OP_SHR)))) {
                    def_reuse[i->dst_vreg] = i->src_vreg;
                } else {
                    def_reuse[i->dst_vreg] = -1;
                }
            }
            if (i->dst_vreg >= 0 && !(i->dst_vreg < nv && folded_const[i->dst_vreg]))
                touch_vreg(ivs, nv, i->dst_vreg, pos);
            if (i->src_vreg >= 0 && !(i->src_vreg < nv && folded_const[i->src_vreg]))
                touch_vreg(ivs, nv, i->src_vreg, pos);
            if (i->src2_vreg >= 0 && !(i->src2_vreg < nv && folded_const[i->src2_vreg]))
                touch_vreg(ivs, nv, i->src2_vreg, pos);
            if (i->op == LIR_CALL) {
                for (int k = 0; k < i->call_nargs; k++) {
                    int a = i->call_args[k];
                    if (a >= 0 && !(a < nv && folded_const[a]))
                        touch_vreg(ivs, nv, a, pos);
                }
                if (ncalls < 512) {
                    call_positions[ncalls++] = pos;
                }
            }
            if (i->op == LIR_POW) {
                if (ncalls < 512) {
                    // Pow helper loop uses rcx/rdx/rax; treat safely
                }
            }
            pos++;
        }
        bb_end[bb->id] = pos > bb_start[bb->id] ? pos - 1 : pos;
    }

    // Extend live intervals conservatively across back-edges (loops)
    bool has_backedge = false;
    for (LirBlock* bb = fn->blocks; bb; bb = bb->next) {
        for (LirInst* i = bb->first; i; i = i->next) {
            if (i->op == LIR_JMP || i->op == LIR_CONDBR) {
                if (i->target_bb >= 0 && i->target_bb <= bb->id) {
                    has_backedge = true;
                    int loop_s = bb_start[i->target_bb];
                    int loop_e = bb_end[bb->id];
                    for (int v = 0; v < nv; v++) {
                        if (ivs[v].start >= 0 && ivs[v].start <= loop_e && ivs[v].end >= loop_s) {
                            if (ivs[v].start < loop_s) {
                                ivs[v].end = ivs[v].end > loop_e ? ivs[v].end : loop_e;
                            }
                        }
                    }
                }
                if (i->op == LIR_CONDBR && i->else_bb >= 0 && i->else_bb <= bb->id) {
                    has_backedge = true;
                    int loop_s = bb_start[i->else_bb];
                    int loop_e = bb_end[bb->id];
                    for (int v = 0; v < nv; v++) {
                        if (ivs[v].start >= 0 && ivs[v].start <= loop_e && ivs[v].end >= loop_s) {
                            if (ivs[v].start < loop_s) {
                                ivs[v].end = ivs[v].end > loop_e ? ivs[v].end : loop_e;
                            }
                        }
                    }
                }
            }
        }
    }
    (void)has_backedge;

    // Mark intervals crossing calls (or conservatively all intervals inside a call-containing func)
    for (int v = 0; v < nv; v++) {
        if (ivs[v].start < 0) continue;
        for (int c = 0; c < ncalls; c++) {
            if (ivs[v].start < call_positions[c] && ivs[v].end > call_positions[c]) {
                ivs[v].crosses_call = true;
                break;
            }
        }
    }

    // Build sorted list of active intervals
    LiveInterval** order = calloc((size_t)nv, sizeof(LiveInterval*));
    int norder = 0;
    for (int v = 0; v < nv; v++) {
        if (ivs[v].start >= 0) {
            order[norder++] = &ivs[v];
        }
    }
    // Simple insertion sort (fast & stable for typical function sizes)
    for (int i = 1; i < norder; i++) {
        LiveInterval* key = order[i];
        int j = i - 1;
        while (j >= 0 && cmp_interval_start(order[j], key) > 0) {
            order[j + 1] = order[j];
            j--;
        }
        order[j + 1] = key;
    }

    // Linear scan
    LiveInterval* active[REG_COUNT];
    int nactive = 0;
    bool reg_busy[REG_COUNT] = {0};
    int next_spill = 0;

    for (int idx = 0; idx < norder; idx++) {
        LiveInterval* cur = order[idx];

        // Expire finished intervals
        int w = 0;
        for (int a = 0; a < nactive; a++) {
            if (active[a]->end < cur->start) {
                reg_busy[active[a]->reg] = false;
            } else {
                active[w++] = active[a];
            }
        }
        nactive = w;

        // Pick a free register (prefer reusing src_vreg's reg when it dies here)
        PhysReg picked = REG_NONE;
        int ru = def_reuse[cur->vreg];
        if (ru >= 0 && ivs[ru].reg != REG_NONE && ivs[ru].end == cur->start &&
            (!cur->crosses_call || is_callee_saved(ivs[ru].reg))) {
            for (int a = 0; a < nactive; a++) {
                if (active[a] == &ivs[ru]) {
                    picked = ivs[ru].reg;
                    active[a] = active[--nactive];
                    reg_busy[picked] = false;
                    break;
                }
            }
        }
        if (picked == REG_NONE && !cur->crosses_call) {
            int ncaller = (fn->nparams <= 4) ? 4 : 2;
            for (int k = 0; k < ncaller; k++) {
                if (!reg_busy[caller_pool[k]]) {
                    picked = caller_pool[k];
                    break;
                }
            }
        }
        if (picked == REG_NONE) {
            for (int k = 0; k < 5; k++) {
                if (!reg_busy[callee_pool[k]]) {
                    picked = callee_pool[k];
                    break;
                }
            }
        }

        if (picked != REG_NONE) {
            cur->reg = picked;
            reg_busy[picked] = true;
            active[nactive++] = cur;
            if (is_callee_saved(picked)) {
                ra->used_callee[picked] = true;
            }
        } else {
            // Spill furthest-ending active interval if it ends later than cur
            int victim = -1;
            for (int a = 0; a < nactive; a++) {
                if (cur->crosses_call && !is_callee_saved(active[a]->reg)) {
                    continue;
                }
                if (victim < 0 || active[a]->end > active[victim]->end) {
                    victim = a;
                }
            }
            if (victim >= 0 && active[victim]->end > cur->end) {
                LiveInterval* sp = active[victim];
                cur->reg = sp->reg;
                next_spill += 8;
                sp->spill_off = next_spill;
                sp->reg = REG_NONE;
                active[victim] = cur;
                if (is_callee_saved(cur->reg)) {
                    ra->used_callee[cur->reg] = true;
                }
            } else {
                next_spill += 8;
                cur->spill_off = next_spill;
            }
        }
    }

    int saved_bytes = 0;
    for (int r = 0; r < REG_COUNT; r++) {
        if (ra->used_callee[r]) {
            saved_bytes += 8;
        }
    }
    // Saved callee-saved registers occupy [rbp-8 .. rbp-saved_bytes] when pushed
    // after `mov rbp, rsp`, so offset every spill slot past saved_bytes!
    for (int v = 0; v < nv; v++) {
        if (ivs[v].start < 0) continue;
        ra->vreg_reg[v] = ivs[v].reg;
        ra->vreg_spill[v] = ivs[v].spill_off > 0 ? saved_bytes + ivs[v].spill_off : 0;
        if (ivs[v].reg == REG_NONE && ivs[v].spill_off > 0) {
            ra->spilled_count++;
        }
    }
    ra->spill_bytes = next_spill;
    ra->callee_save_bytes = saved_bytes;
    // Note: callee-saved regs are pushed before sub rsp, so frame_bytes only needs
    // to keep total (saved_bytes + frame_bytes) a multiple of 16 for ABI alignment!
    int needed = next_spill;
    int total = saved_bytes + needed;
    if (total % 16 != 0) {
        needed += 16 - (total % 16);
    }
    ra->frame_bytes = needed;

    free(order);
    free(def_reuse);
    free(def_cnt);
    free(folded_const);
    free(bb_start);
    free(bb_end);
    free(ivs);
}

static bool lir_inst_uses(const LirInst* i, int v) {
    if (i->src_vreg == v || i->src2_vreg == v) return true;
    if (i->op == LIR_CALL) {
        for (int k = 0; k < i->call_nargs; k++) {
            if (i->call_args[k] == v) return true;
        }
    }
    return false;
}

static bool lir_can_retarget(LirOp op) {
    switch (op) {
        case LIR_CONST_VREG:
        case LIR_COPY_VREG:
        case LIR_PARAM_VREG:
        case LIR_BINOP:
        case LIR_UNARY:
        case LIR_POW:
        case LIR_LOAD_GLOBAL:
        case LIR_LOAD_INDIR:
        case LIR_LOAD_FIELD:
            return true;
        default:
            return false;
    }
}

// Retarget single-def, single-use temporaries directly into the destination of
// a same-block LIR_COPY_VREG when the destination is untouched in between.
static void lir_fold_copies(LirFunc* fn, int nv) {
    if (nv <= 0) return;
    int* def_cnt = calloc((size_t)nv, sizeof(int));
    int* use_cnt = calloc((size_t)nv, sizeof(int));
    for (LirBlock* bb = fn->blocks; bb; bb = bb->next) {
        for (LirInst* i = bb->first; i; i = i->next) {
            if (i->op == LIR_NOP) continue;
            if (i->dst_vreg >= 0 && i->dst_vreg < nv) def_cnt[i->dst_vreg]++;
            if (i->src_vreg >= 0 && i->src_vreg < nv) use_cnt[i->src_vreg]++;
            if (i->src2_vreg >= 0 && i->src2_vreg < nv) use_cnt[i->src2_vreg]++;
            if (i->op == LIR_CALL) {
                for (int k = 0; k < i->call_nargs; k++) {
                    int a = i->call_args[k];
                    if (a >= 0 && a < nv) use_cnt[a]++;
                }
            }
        }
    }

    bool changed = true;
    while (changed) {
        changed = false;
        for (LirBlock* bb = fn->blocks; bb; bb = bb->next) {
            for (LirInst* copy = bb->first; copy; copy = copy->next) {
                if (copy->op != LIR_COPY_VREG) continue;
                int x = copy->dst_vreg;
                int t = copy->src_vreg;
                if (x < 0 || x >= nv || t < 0 || t >= nv || x == t) continue;
                if (def_cnt[t] != 1 || use_cnt[t] != 1) continue;

                // Walk from bb->first to copy to find t's def and check x is untouched after it
                LirInst* def = NULL;
                bool x_touched = false;
                for (LirInst* cur = bb->first; cur && cur != copy; cur = cur->next) {
                    if (cur->op == LIR_NOP) continue;
                    if (cur->dst_vreg == t) {
                        def = cur;
                        x_touched = false;
                        continue;
                    }
                    if (def && (cur->dst_vreg == x || lir_inst_uses(cur, x))) {
                        x_touched = true;
                        break;
                    }
                }
                if (!def || x_touched || !lir_can_retarget(def->op)) continue;

                def->dst_vreg = x;
                def_cnt[t]--;
                use_cnt[t]--;
                def_cnt[x]++;
                if (def->op == LIR_COPY_VREG && def->dst_vreg == def->src_vreg) {
                    int s = def->src_vreg;
                    if (s >= 0 && s < nv) use_cnt[s]--;
                    def_cnt[x]--;
                    def->op = LIR_NOP;
                    def->dst_vreg = -1;
                    def->src_vreg = -1;
                }
                copy->op = LIR_NOP;
                copy->dst_vreg = -1;
                copy->src_vreg = -1;
                changed = true;
            }
        }
    }
    free(def_cnt);
    free(use_cnt);

    // Unlink LIR_NOPs so peephole checks on i->next see adjacent real ops.
    for (LirBlock* bb = fn->blocks; bb; bb = bb->next) {
        LirInst* prev = NULL;
        LirInst* cur = bb->first;
        while (cur) {
            if (cur->op == LIR_NOP) {
                LirInst* nxt = cur->next;
                if (prev) prev->next = nxt;
                else bb->first = nxt;
                if (bb->last == cur) bb->last = prev;
                cur = nxt;
            } else {
                prev = cur;
                cur = cur->next;
            }
        }
    }
}

static LirInst* new_lir_inst(CompileContext* ctx, LirOp op) {
    LirInst* i = arena_calloc(&ctx->arena, 1, sizeof(LirInst));
    i->op = op;
    i->dst_vreg = -1;
    i->src_vreg = -1;
    i->src2_vreg = -1;
    i->target_bb = -1;
    i->else_bb = -1;
    return i;
}

static void append_lir(LirBlock* bb, LirInst* i) {
    if (bb->last) {
        bb->last->next = i;
    } else {
        bb->first = i;
    }
    bb->last = i;
}

static LirBlock* find_lir_block(LirFunc* fn, int id) {
    for (LirBlock* bb = fn->blocks; bb; bb = bb->next) {
        if (bb->id == id) return bb;
    }
    return NULL;
}

LirProgram* lir_lower_program(CompileContext* ctx, MirProgram* mir) {
    if (!mir) {
        return NULL;
    }
    LirProgram* lp = arena_calloc(&ctx->arena, 1, sizeof(LirProgram));
    lp->ctx = ctx;

    LirFunc head = {0};
    LirFunc* tail = &head;

    for (MirFunc* mf = mir->funcs; mf; mf = mf->next) {
        if (!mf->eligible) {
            continue;
        }
        LirFunc* lf = arena_calloc(&ctx->arena, 1, sizeof(LirFunc));
        lf->mir = mf;
        lf->name = mf->name;
        lf->name_len = mf->name_len;
        lf->nparams = mf->nparams;

        LirBlock bhead = {0};
        LirBlock* btail = &bhead;
        for (MirBlock* mb = mf->blocks; mb; mb = mb->next) {
            LirBlock* lb = arena_calloc(&ctx->arena, 1, sizeof(LirBlock));
            lb->id = mb->id;
            btail->next = lb;
            btail = lb;
            lf->nblocks++;
        }
        lf->blocks = bhead.next;

        // First pass: lower non-phi instructions
        for (MirBlock* mb = mf->blocks; mb; mb = mb->next) {
            LirBlock* lb = find_lir_block(lf, mb->id);
            for (MirInst* mi = mb->first; mi; mi = mi->next) {
                switch (mi->op) {
                    case MIR_PHI:
                        // Handled in phi deconstruction below
                        break;
                    case MIR_CONST: {
                        LirInst* li = new_lir_inst(ctx, LIR_CONST_VREG);
                        li->dst_vreg = mi->dst;
                        li->imm = mi->as.imm;
                        append_lir(lb, li);
                        break;
                    }
                    case MIR_COPY: {
                        LirInst* li = new_lir_inst(ctx, LIR_COPY_VREG);
                        li->dst_vreg = mi->dst;
                        li->src_vreg = mi->as.src;
                        append_lir(lb, li);
                        break;
                    }
                    case MIR_PARAM: {
                        LirInst* li = new_lir_inst(ctx, LIR_PARAM_VREG);
                        li->dst_vreg = mi->dst;
                        li->imm = mi->as.param_idx;
                        append_lir(lb, li);
                        break;
                    }
                    case MIR_BINOP: {
                        LirInst* li = new_lir_inst(ctx, LIR_BINOP);
                        li->dst_vreg = mi->dst;
                        li->binop = mi->as.binop.op;
                        li->src_vreg = mi->as.binop.lhs;
                        li->src2_vreg = mi->as.binop.rhs;
                        append_lir(lb, li);
                        break;
                    }
                    case MIR_UNARY: {
                        LirInst* li = new_lir_inst(ctx, LIR_UNARY);
                        li->dst_vreg = mi->dst;
                        li->unop = mi->as.unary.op;
                        li->src_vreg = mi->as.unary.operand;
                        append_lir(lb, li);
                        break;
                    }
                    case MIR_POW: {
                        LirInst* li = new_lir_inst(ctx, LIR_POW);
                        li->dst_vreg = mi->dst;
                        li->src_vreg = mi->as.pow.base;
                        li->src2_vreg = mi->as.pow.exp;
                        append_lir(lb, li);
                        break;
                    }
                    case MIR_CALL: {
                        LirInst* li = new_lir_inst(ctx, LIR_CALL);
                        li->dst_vreg = mi->dst;
                        li->call_origin = mi->as.call.origin_callee;
                        li->call_name = mi->as.call.name;
                        li->call_name_len = mi->as.call.name_len;
                        li->call_nargs = mi->as.call.nargs;
                        li->call_is_void = mi->as.call.is_void;
                        for (int k = 0; k < mi->as.call.nargs; k++) {
                            li->call_args[k] = mi->as.call.args[k];
                        }
                        append_lir(lb, li);
                        break;
                    }
                    case MIR_LOAD_GLOBAL: {
                        LirInst* li = new_lir_inst(ctx, LIR_LOAD_GLOBAL);
                        li->dst_vreg = mi->dst;
                        li->call_name = mi->as.global.name;
                        li->call_name_len = mi->as.global.name_len;
                        append_lir(lb, li);
                        break;
                    }
                    case MIR_STORE_GLOBAL: {
                        LirInst* li = new_lir_inst(ctx, LIR_STORE_GLOBAL);
                        li->src_vreg = mi->as.global.val;
                        li->call_name = mi->as.global.name;
                        li->call_name_len = mi->as.global.name_len;
                        append_lir(lb, li);
                        break;
                    }
                    case MIR_LOAD_INDIR: {
                        LirInst* li = new_lir_inst(ctx, LIR_LOAD_INDIR);
                        li->dst_vreg = mi->dst;
                        li->src_vreg = mi->as.indir.ptr;
                        append_lir(lb, li);
                        break;
                    }
                    case MIR_STORE_INDIR: {
                        LirInst* li = new_lir_inst(ctx, LIR_STORE_INDIR);
                        li->src_vreg = mi->as.indir.ptr;
                        li->src2_vreg = mi->as.indir.val;
                        append_lir(lb, li);
                        break;
                    }
                    case MIR_LOAD_FIELD: {
                        LirInst* li = new_lir_inst(ctx, LIR_LOAD_FIELD);
                        li->dst_vreg = mi->dst;
                        li->src_vreg = mi->as.indir.ptr;
                        li->imm = mi->as.indir.offset;
                        append_lir(lb, li);
                        break;
                    }
                    case MIR_STORE_FIELD: {
                        LirInst* li = new_lir_inst(ctx, LIR_STORE_FIELD);
                        li->src_vreg = mi->as.indir.ptr;
                        li->src2_vreg = mi->as.indir.val;
                        li->imm = mi->as.indir.offset;
                        append_lir(lb, li);
                        break;
                    }
                    case MIR_BR: {
                        LirInst* li = new_lir_inst(ctx, LIR_JMP);
                        li->target_bb = mi->as.br.target->id;
                        append_lir(lb, li);
                        break;
                    }
                    case MIR_CONDBR: {
                        LirInst* li = new_lir_inst(ctx, LIR_CONDBR);
                        li->src_vreg = mi->as.condbr.cond;
                        li->target_bb = mi->as.condbr.then_bb->id;
                        li->else_bb = mi->as.condbr.else_bb->id;
                        append_lir(lb, li);
                        break;
                    }
                    case MIR_RET: {
                        LirInst* li = new_lir_inst(ctx, LIR_RET);
                        li->src_vreg = mi->as.src;
                        append_lir(lb, li);
                        break;
                    }
                }
            }
        }

        // Second pass: phi deconstruction (insert copies before predecessor terminator)
        // Use conflict-safe parallel copy lowering when multiple phis target the same predecessor.
        for (MirBlock* mb = mf->blocks; mb; mb = mb->next) {
            if (!mb->first || mb->first->op != MIR_PHI) {
                continue;
            }
            for (int p = 0; p < mb->npreds; p++) {
                MirBlock* pred = mb->preds[p];
                LirBlock* plb = find_lir_block(lf, pred->id);
                if (!plb) continue;

                int dsts[64], srcs[64], ncp = 0;
                for (MirInst* mi = mb->first; mi && mi->op == MIR_PHI; mi = mi->next) {
                    for (int k = 0; k < mi->as.phi.nargs; k++) {
                        if (mi->as.phi.args[k].pred == pred && mi->dst != mi->as.phi.args[k].vreg) {
                            if (ncp < 64) {
                                dsts[ncp] = mi->dst;
                                srcs[ncp] = mi->as.phi.args[k].vreg;
                                ncp++;
                            }
                            break;
                        }
                    }
                }
                if (ncp == 0) continue;

                // Check for any write-after-read conflict (parallel copy cycle / chain)
                bool conflict = false;
                for (int i = 0; i < ncp && !conflict; i++) {
                    for (int j = i + 1; j < ncp; j++) {
                        if (dsts[i] == srcs[j]) {
                            conflict = true;
                            break;
                        }
                    }
                }

                // Helper to insert right before plb->last (the terminator)
                if (!conflict) {
                    for (int i = 0; i < ncp; i++) {
                        LirInst* copy = new_lir_inst(ctx, LIR_COPY_VREG);
                        copy->dst_vreg = dsts[i];
                        copy->src_vreg = srcs[i];
                        if (!plb->first) {
                            append_lir(plb, copy);
                        } else if (plb->first == plb->last) {
                            copy->next = plb->first;
                            plb->first = copy;
                        } else {
                            LirInst* prev = plb->first;
                            while (prev->next && prev->next != plb->last) prev = prev->next;
                            copy->next = prev->next;
                            prev->next = copy;
                        }
                    }
                } else {
                    // Safe cycle breaking via fresh temporary vregs
                    int* tmps = calloc((size_t)ncp, sizeof(int));
                    for (int i = 0; i < ncp; i++) {
                        tmps[i] = mf->next_vreg++;
                        LirInst* c1 = new_lir_inst(ctx, LIR_COPY_VREG);
                        c1->dst_vreg = tmps[i];
                        c1->src_vreg = srcs[i];
                        if (!plb->first) {
                            append_lir(plb, c1);
                        } else if (plb->first == plb->last) {
                            c1->next = plb->first;
                            plb->first = c1;
                        } else {
                            LirInst* prev = plb->first;
                            while (prev->next && prev->next != plb->last) prev = prev->next;
                            c1->next = prev->next;
                            prev->next = c1;
                        }
                    }
                    for (int i = 0; i < ncp; i++) {
                        LirInst* c2 = new_lir_inst(ctx, LIR_COPY_VREG);
                        c2->dst_vreg = dsts[i];
                        c2->src_vreg = tmps[i];
                        if (!plb->first) {
                            append_lir(plb, c2);
                        } else if (plb->first == plb->last) {
                            c2->next = plb->first;
                            plb->first = c2;
                        } else {
                            LirInst* prev = plb->first;
                            while (prev->next && prev->next != plb->last) prev = prev->next;
                            c2->next = prev->next;
                            prev->next = c2;
                        }
                    }
                    free(tmps);
                }
            }
        }

        lir_fold_copies(lf, mf->next_vreg);
        run_linear_scan_ra(ctx, lf, mf->next_vreg);

        tail->next = lf;
        tail = lf;
        lp->func_count++;
    }
    lp->funcs = head.next;
    return lp;
}

static int vreg_phys(const RegAllocResult* ra, int vreg) {
    if (vreg < 0 || vreg >= ra->nvregs) {
        return REG_NONE;
    }
    return ra->vreg_reg[vreg];
}

static bool vreg_valid(const RegAllocResult* ra, int vreg) {
    return vreg >= 0 && vreg < ra->nvregs;
}

static void emit_load_vreg(FILE* out, const RegAllocResult* ra, int vreg, PhysReg dst) {
    if (vreg < 0 || vreg >= ra->nvregs) {
        fprintf(out, "xor %s, %s\n", reg_names32[dst], reg_names32[dst]);
        return;
    }
    int r = ra->vreg_reg[vreg];
    if (r != REG_NONE) {
        if (r != dst) {
            fprintf(out, "mov %s, %s\n", reg_names64[dst], reg_names64[r]);
        }
    } else {
        fprintf(out, "mov %s, [rbp-%d]\n", reg_names64[dst], ra->vreg_spill[vreg]);
    }
}

static void emit_store_vreg(FILE* out, const RegAllocResult* ra, int vreg, PhysReg src) {
    if (vreg < 0 || vreg >= ra->nvregs) {
        return;
    }
    int r = ra->vreg_reg[vreg];
    if (r != REG_NONE) {
        if (r != src) {
            fprintf(out, "mov %s, %s\n", reg_names64[r], reg_names64[src]);
        }
    } else {
        fprintf(out, "mov [rbp-%d], %s\n", ra->vreg_spill[vreg], reg_names64[src]);
    }
}

static const char* lir_setcc(BinOp op, bool invert) {
    if (!invert) {
        switch (op) {
            case OP_EQ: return "sete";
            case OP_NE: return "setne";
            case OP_LT: return "setl";
            case OP_LE: return "setle";
            default: return "sete";
        }
    } else {
        switch (op) {
            case OP_EQ: return "setne";
            case OP_NE: return "sete";
            case OP_LT: return "setge";
            case OP_LE: return "setg";
            default: return "setne";
        }
    }
}

static const char* lir_jcc(BinOp op, bool invert) {
    if (!invert) {
        switch (op) {
            case OP_EQ: return "je";
            case OP_NE: return "jne";
            case OP_LT: return "jl";
            case OP_LE: return "jle";
            default: return "je";
        }
    } else {
        switch (op) {
            case OP_EQ: return "jne";
            case OP_NE: return "je";
            case OP_LT: return "jge";
            case OP_LE: return "jg";
            default: return "jne";
        }
    }
}

static bool lir_fits_imm32(long v) {
    return v >= INT32_MIN && v <= INT32_MAX;
}

static void emit_epilogue(FILE* out, const RegAllocResult* ra, bool need_frame) {
    if (ra->frame_bytes > 0) {
        fprintf(out, "add rsp, %d\n", ra->frame_bytes);
    }
    for (int r = REG_COUNT - 1; r >= 0; r--) {
        if (ra->used_callee[r]) {
            fprintf(out, "pop %s\n", reg_names64[r]);
        }
    }
    if (need_frame) {
        fprintf(out, "pop rbp\n");
    }
    fprintf(out, "ret\n");
}

LirFunc* lir_find_func(LirProgram* prog, Function* origin) {
    if (!prog) return NULL;
    for (LirFunc* lf = prog->funcs; lf; lf = lf->next) {
        if (lf->mir && lf->mir->origin == origin) {
            return lf;
        }
    }
    return NULL;
}

void lir_emit_func(CompileContext* ctx, LirFunc* fn, FILE* out,
                   int (*new_label_fn)(void),
                   void (*emit_label_fn)(Function* fn),
                   bool emit_header) {
    (void)ctx;
    const RegAllocResult* ra = &fn->ra;

    // Assign fresh asm labels to blocks
    for (LirBlock* bb = fn->blocks; bb; bb = bb->next) {
        bb->label_id = new_label_fn();
    }

    bool need_frame = (ra->spill_bytes > 0);
    // Function header
    if (emit_header) {
        fprintf(out, "%.*s:\n", fn->name_len, fn->name);
    }
    if (need_frame) {
        fprintf(out, "push rbp\n");
        fprintf(out, "mov rbp, rsp\n");
    }
    for (int r = 0; r < REG_COUNT; r++) {
        if (ra->used_callee[r]) {
            fprintf(out, "push %s\n", reg_names64[r]);
        }
    }
    if (ra->frame_bytes > 0) {
        fprintf(out, "sub rsp, %d\n", ra->frame_bytes);
    }

    // Track single-definition constant vregs for immediate folding in binop/cmp
    int nv = ra->nvregs;
    bool* is_const = nv > 0 ? calloc((size_t)nv, sizeof(bool)) : NULL;
    long* const_val = nv > 0 ? calloc((size_t)nv, sizeof(long)) : NULL;
    int* def_cnt = nv > 0 ? calloc((size_t)nv, sizeof(int)) : NULL;
    int* use_cnt = nv > 0 ? calloc((size_t)nv, sizeof(int)) : NULL;
    int* fold_use_cnt = nv > 0 ? calloc((size_t)nv, sizeof(int)) : NULL;
    if (nv > 0) {
        lir_compute_const_folds(fn, nv, is_const, const_val, def_cnt, use_cnt, fold_use_cnt);
    }

    int pow_lbl = 0;

    for (LirBlock* bb = fn->blocks; bb; bb = bb->next) {
        // Skip entry label emission when unused (fallthrough)
        if (bb != fn->blocks) {
            fprintf(out, ".L%d:\n", bb->label_id);
        }
        LirBlock* next_bb = bb->next;

        for (LirInst* i = bb->first; i; i = i->next) {
            switch (i->op) {
                case LIR_NOP:
                    break;
                case LIR_CONST_VREG: {
                    // Skip materializing small constants that are only ever folded as
                    // immediates into binop/cmp rhs (keeps asm tight and avoids dead movs!)
                    if (i->dst_vreg >= 0 && i->dst_vreg < nv &&
                        is_const[i->dst_vreg] &&
                        use_cnt[i->dst_vreg] > 0 &&
                        use_cnt[i->dst_vreg] == fold_use_cnt[i->dst_vreg]) {
                        break;
                    }
                    int dr = (i->dst_vreg >= 0) ? ra->vreg_reg[i->dst_vreg] : REG_NONE;
                    if (dr != REG_NONE) {
                        if (i->imm == 0) {
                            fprintf(out, "xor %s, %s\n", reg_names32[dr], reg_names32[dr]);
                        } else if (i->imm >= 0 && i->imm <= 0xFFFFFFFFL) {
                            fprintf(out, "mov %s, %ld\n", reg_names32[dr], i->imm);
                        } else {
                            fprintf(out, "mov %s, %ld\n", reg_names64[dr], i->imm);
                        }
                    } else if (i->dst_vreg >= 0) {
                        if (lir_fits_imm32(i->imm)) {
                            fprintf(out, "mov qword ptr [rbp-%d], %ld\n",
                                    ra->vreg_spill[i->dst_vreg], i->imm);
                        } else {
                            fprintf(out, "mov rax, %ld\n", i->imm);
                            fprintf(out, "mov [rbp-%d], rax\n", ra->vreg_spill[i->dst_vreg]);
                        }
                    }
                    break;
                }
                case LIR_COPY_VREG: {
                    int dr = vreg_phys(ra, i->dst_vreg);
                    int sr = vreg_phys(ra, i->src_vreg);
                    if (dr != REG_NONE && sr != REG_NONE) {
                        if (dr != sr) {
                            fprintf(out, "mov %s, %s\n", reg_names64[dr], reg_names64[sr]);
                        }
                    } else if (dr != REG_NONE) {
                        emit_load_vreg(out, ra, i->src_vreg, (PhysReg)dr);
                    } else if (sr != REG_NONE) {
                        emit_store_vreg(out, ra, i->dst_vreg, (PhysReg)sr);
                    } else {
                        emit_load_vreg(out, ra, i->src_vreg, REG_RAX);
                        emit_store_vreg(out, ra, i->dst_vreg, REG_RAX);
                    }
                    break;
                }
                case LIR_PARAM_VREG: {
                    int pidx = (int)i->imm;
                    if (pidx >= 0 && pidx < 6) {
                        emit_store_vreg(out, ra, i->dst_vreg, arg_regs[pidx]);
                    }
                    break;
                }
                case LIR_BINOP: {
                    BinOp op = i->binop;
                    int lv = i->src_vreg;
                    int rv = i->src2_vreg;
                    bool rhs_imm = (rv >= 0 && rv < nv &&
                                    is_const[rv] && lir_fits_imm32(const_val[rv]));
                    bool comm_op = (op == OP_ADD || op == OP_MUL ||
                                    op == OP_BITAND || op == OP_BITOR || op == OP_BITXOR ||
                                    op == OP_EQ || op == OP_NE);
                    if (comm_op && !rhs_imm && lv >= 0 && lv < nv && lv != rv &&
                        is_const[lv] && lir_fits_imm32(const_val[lv])) {
                        int tmp = lv;
                        lv = rv;
                        rv = tmp;
                        rhs_imm = true;
                    }
                    long rval = rhs_imm ? const_val[rv] : 0;
                    bool ret_next = (i->next && i->next->op == LIR_RET &&
                                     i->next->src_vreg == i->dst_vreg);
                    int dr = vreg_phys(ra, i->dst_vreg);
                    int sr1 = vreg_phys(ra, lv);
                    int sr2 = rhs_imm ? REG_NONE : vreg_phys(ra, rv);

                    if (op == OP_ADD || op == OP_SUB || op == OP_BITAND ||
                        op == OP_BITOR || op == OP_BITXOR) {
                        const char* mnem = (op == OP_ADD) ? "add" :
                                           (op == OP_SUB) ? "sub" :
                                           (op == OP_BITAND) ? "and" :
                                           (op == OP_BITOR) ? "or" : "xor";
                        bool comm = (op != OP_SUB);
                        if (rhs_imm && ((rval == 0 && op != OP_BITAND)
                                        || (rval == -1 && op == OP_BITAND))) {
                            if (ret_next) {
                                emit_load_vreg(out, ra, lv, REG_RAX);
                                emit_epilogue(out, ra, need_frame);
                                i = i->next;
                            } else if (dr != REG_NONE && sr1 != REG_NONE) {
                                if (dr != sr1) fprintf(out, "mov %s, %s\n", reg_names64[dr], reg_names64[sr1]);
                            } else if (dr != REG_NONE) {
                                emit_load_vreg(out, ra, lv, (PhysReg)dr);
                            } else if (sr1 != REG_NONE) {
                                emit_store_vreg(out, ra, i->dst_vreg, (PhysReg)sr1);
                            } else {
                                emit_load_vreg(out, ra, lv, REG_RAX);
                                emit_store_vreg(out, ra, i->dst_vreg, REG_RAX);
                            }
                        } else if (rhs_imm && rval == 0 && op == OP_BITAND) {
                            if (ret_next) {
                                fprintf(out, "xor eax, eax\n");
                                emit_epilogue(out, ra, need_frame);
                                i = i->next;
                            } else if (dr != REG_NONE) {
                                fprintf(out, "xor %s, %s\n", reg_names32[dr], reg_names32[dr]);
                            } else if (vreg_valid(ra, i->dst_vreg)) {
                                fprintf(out, "mov qword ptr [rbp-%d], 0\n", ra->vreg_spill[i->dst_vreg]);
                            }
                        } else if (!ret_next && dr != REG_NONE &&
                            (sr1 == dr || (comm && sr2 == dr))) {
                            int other = (sr1 == dr) ? rv : lv;
                            bool other_imm = (sr1 == dr) && rhs_imm;
                            int or_reg = vreg_phys(ra, other);
                            if (other_imm) {
                                fprintf(out, "%s %s, %ld\n", mnem, reg_names64[dr], rval);
                            } else if (or_reg != REG_NONE) {
                                fprintf(out, "%s %s, %s\n", mnem, reg_names64[dr], reg_names64[or_reg]);
                            } else if (vreg_valid(ra, other)) {
                                fprintf(out, "%s %s, [rbp-%d]\n", mnem, reg_names64[dr], ra->vreg_spill[other]);
                            } else {
                                emit_load_vreg(out, ra, other, REG_RCX);
                                fprintf(out, "%s %s, rcx\n", mnem, reg_names64[dr]);
                            }
                        } else if (ret_next && sr1 != REG_NONE &&
                                   ((op == OP_ADD && rhs_imm) ||
                                    (op == OP_SUB && rhs_imm && rval != -2147483648L) ||
                                    (op == OP_ADD && !rhs_imm && sr2 != REG_NONE))) {
                            if (op == OP_ADD && rhs_imm) {
                                if (rval >= 0) {
                                    fprintf(out, "lea rax, [%s + %ld]\n", reg_names64[sr1], rval);
                                } else {
                                    fprintf(out, "lea rax, [%s - %ld]\n", reg_names64[sr1], -rval);
                                }
                            } else if (op == OP_SUB && rhs_imm) {
                                if (rval >= 0) {
                                    fprintf(out, "lea rax, [%s - %ld]\n", reg_names64[sr1], rval);
                                } else {
                                    fprintf(out, "lea rax, [%s + %ld]\n", reg_names64[sr1], -rval);
                                }
                            } else {
                                fprintf(out, "lea rax, [%s + %s]\n", reg_names64[sr1], reg_names64[sr2]);
                            }
                            emit_epilogue(out, ra, need_frame);
                            i = i->next;
                        } else if (!ret_next && dr != REG_NONE && sr1 != REG_NONE && (rhs_imm || sr2 != dr)) {
                            if (op == OP_ADD && rhs_imm) {
                                if (rval >= 0) {
                                    fprintf(out, "lea %s, [%s + %ld]\n", reg_names64[dr], reg_names64[sr1], rval);
                                } else {
                                    fprintf(out, "lea %s, [%s - %ld]\n", reg_names64[dr], reg_names64[sr1], -rval);
                                }
                            } else if (op == OP_SUB && rhs_imm && rval != -2147483648L) {
                                if (rval >= 0) {
                                    fprintf(out, "lea %s, [%s - %ld]\n", reg_names64[dr], reg_names64[sr1], rval);
                                } else {
                                    fprintf(out, "lea %s, [%s + %ld]\n", reg_names64[dr], reg_names64[sr1], -rval);
                                }
                            } else if (op == OP_ADD && !rhs_imm && sr2 != REG_NONE) {
                                fprintf(out, "lea %s, [%s + %s]\n", reg_names64[dr], reg_names64[sr1], reg_names64[sr2]);
                            } else {
                                fprintf(out, "mov %s, %s\n", reg_names64[dr], reg_names64[sr1]);
                                if (rhs_imm) {
                                    fprintf(out, "%s %s, %ld\n", mnem, reg_names64[dr], rval);
                                } else if (sr2 != REG_NONE) {
                                    fprintf(out, "%s %s, %s\n", mnem, reg_names64[dr], reg_names64[sr2]);
                                } else if (vreg_valid(ra, rv)) {
                                    fprintf(out, "%s %s, [rbp-%d]\n", mnem, reg_names64[dr], ra->vreg_spill[rv]);
                                } else {
                                    emit_load_vreg(out, ra, rv, REG_RCX);
                                    fprintf(out, "%s %s, rcx\n", mnem, reg_names64[dr]);
                                }
                            }
                        } else {
                            emit_load_vreg(out, ra, lv, REG_RAX);
                            if (rhs_imm) {
                                fprintf(out, "%s rax, %ld\n", mnem, rval);
                            } else if (sr2 != REG_NONE && sr2 != REG_RAX) {
                                fprintf(out, "%s rax, %s\n", mnem, reg_names64[sr2]);
                            } else if (vreg_valid(ra, rv)) {
                                fprintf(out, "%s rax, [rbp-%d]\n", mnem, ra->vreg_spill[rv]);
                            } else {
                                emit_load_vreg(out, ra, rv, REG_RCX);
                                fprintf(out, "%s rax, rcx\n", mnem);
                            }
                            if (ret_next) {
                                emit_epilogue(out, ra, need_frame);
                                i = i->next;
                            } else {
                                emit_store_vreg(out, ra, i->dst_vreg, REG_RAX);
                            }
                        }
                    } else if (op == OP_MUL) {
                        if (rhs_imm && rval == 0) {
                            if (ret_next) {
                                fprintf(out, "xor eax, eax\n");
                                emit_epilogue(out, ra, need_frame);
                                i = i->next;
                            } else if (dr != REG_NONE) {
                                fprintf(out, "xor %s, %s\n", reg_names32[dr], reg_names32[dr]);
                            } else if (vreg_valid(ra, i->dst_vreg)) {
                                fprintf(out, "mov qword ptr [rbp-%d], 0\n", ra->vreg_spill[i->dst_vreg]);
                            }
                        } else if (rhs_imm && rval == 1) {
                            if (ret_next) {
                                emit_load_vreg(out, ra, lv, REG_RAX);
                                emit_epilogue(out, ra, need_frame);
                                i = i->next;
                            } else if (dr != REG_NONE && sr1 != REG_NONE) {
                                if (dr != sr1) fprintf(out, "mov %s, %s\n", reg_names64[dr], reg_names64[sr1]);
                            } else if (dr != REG_NONE) {
                                emit_load_vreg(out, ra, lv, (PhysReg)dr);
                            } else if (sr1 != REG_NONE) {
                                emit_store_vreg(out, ra, i->dst_vreg, (PhysReg)sr1);
                            } else {
                                emit_load_vreg(out, ra, lv, REG_RAX);
                                emit_store_vreg(out, ra, i->dst_vreg, REG_RAX);
                            }
                        } else if (ret_next && rhs_imm && sr1 != REG_NONE &&
                                   (rval == 2 || rval == 3 || rval == 4 || rval == 5 || rval == 8 || rval == 9)) {
                            if (rval == 2) {
                                fprintf(out, "lea rax, [%s + %s]\n", reg_names64[sr1], reg_names64[sr1]);
                            } else if (rval == 4 || rval == 8) {
                                fprintf(out, "lea rax, [%s*%ld]\n", reg_names64[sr1], rval);
                            } else {
                                fprintf(out, "lea rax, [%s + %s*%ld]\n", reg_names64[sr1], reg_names64[sr1], rval - 1);
                            }
                            emit_epilogue(out, ra, need_frame);
                            i = i->next;
                        } else if (ret_next && rhs_imm && sr1 != REG_NONE) {
                            fprintf(out, "imul rax, %s, %ld\n", reg_names64[sr1], rval);
                            emit_epilogue(out, ra, need_frame);
                            i = i->next;
                        } else if (ret_next && rhs_imm && vreg_valid(ra, lv)) {
                            fprintf(out, "imul rax, [rbp-%d], %ld\n", ra->vreg_spill[lv], rval);
                            emit_epilogue(out, ra, need_frame);
                            i = i->next;
                        } else if (!ret_next && dr != REG_NONE && rhs_imm && sr1 == dr && rval == -1) {
                            fprintf(out, "neg %s\n", reg_names64[dr]);
                        } else if (!ret_next && dr != REG_NONE && rhs_imm && sr1 != REG_NONE &&
                                   (rval == 2 || rval == 3 || rval == 4 || rval == 5 || rval == 8 || rval == 9)) {
                            if (rval == 2) {
                                fprintf(out, "lea %s, [%s + %s]\n", reg_names64[dr], reg_names64[sr1], reg_names64[sr1]);
                            } else if (rval == 4 || rval == 8) {
                                fprintf(out, "lea %s, [%s*%ld]\n", reg_names64[dr], reg_names64[sr1], rval);
                            } else {
                                fprintf(out, "lea %s, [%s + %s*%ld]\n", reg_names64[dr], reg_names64[sr1], reg_names64[sr1], rval - 1);
                            }
                        } else if (!ret_next && dr != REG_NONE && rhs_imm && sr1 == dr &&
                                   rval > 2 && (rval & (rval - 1)) == 0) {
                            int sh = 0;
                            for (long t = rval; t > 1; t >>= 1) sh++;
                            fprintf(out, "shl %s, %d\n", reg_names64[dr], sh);
                        } else if (!ret_next && dr != REG_NONE && rhs_imm && sr1 != REG_NONE) {
                            fprintf(out, "imul %s, %s, %ld\n", reg_names64[dr], reg_names64[sr1], rval);
                        } else if (!ret_next && dr != REG_NONE && rhs_imm && vreg_valid(ra, lv)) {
                            fprintf(out, "imul %s, [rbp-%d], %ld\n", reg_names64[dr], ra->vreg_spill[lv], rval);
                        } else if (!ret_next && dr != REG_NONE && sr1 == dr && sr2 != REG_NONE) {
                            fprintf(out, "imul %s, %s\n", reg_names64[dr], reg_names64[sr2]);
                        } else if (!ret_next && dr != REG_NONE && sr2 == dr && sr1 != REG_NONE) {
                            fprintf(out, "imul %s, %s\n", reg_names64[dr], reg_names64[sr1]);
                        } else if (!ret_next && dr != REG_NONE && sr1 == dr && vreg_valid(ra, rv)) {
                            fprintf(out, "imul %s, [rbp-%d]\n", reg_names64[dr], ra->vreg_spill[rv]);
                        } else if (!ret_next && dr != REG_NONE && sr2 == dr && vreg_valid(ra, lv)) {
                            fprintf(out, "imul %s, [rbp-%d]\n", reg_names64[dr], ra->vreg_spill[lv]);
                        } else {
                            emit_load_vreg(out, ra, lv, REG_RAX);
                            if (rhs_imm) {
                                fprintf(out, "imul rax, rax, %ld\n", rval);
                            } else if (sr2 != REG_NONE && sr2 != REG_RAX) {
                                fprintf(out, "imul rax, %s\n", reg_names64[sr2]);
                            } else if (vreg_valid(ra, rv)) {
                                fprintf(out, "imul rax, [rbp-%d]\n", ra->vreg_spill[rv]);
                            } else {
                                emit_load_vreg(out, ra, rv, REG_RCX);
                                fprintf(out, "imul rax, rcx\n");
                            }
                            if (ret_next) {
                                emit_epilogue(out, ra, need_frame);
                                i = i->next;
                            } else {
                                emit_store_vreg(out, ra, i->dst_vreg, REG_RAX);
                            }
                        }
                    } else if (op == OP_DIV || op == OP_MOD) {
                        if (rhs_imm && rval > 0 && (rval & (rval - 1)) == 0) {
                            int sh = 0;
                            for (long t = rval; t > 1; t >>= 1) sh++;
                            if (sh == 0) {
                                // x / 1 == x, x % 1 == 0
                                if (op == OP_MOD) {
                                    if (ret_next) {
                                        fprintf(out, "xor eax, eax\n");
                                        emit_epilogue(out, ra, need_frame);
                                        i = i->next;
                                    } else if (dr != REG_NONE) {
                                        fprintf(out, "xor %s, %s\n", reg_names32[dr], reg_names32[dr]);
                                    } else if (vreg_valid(ra, i->dst_vreg)) {
                                        fprintf(out, "mov qword ptr [rbp-%d], 0\n", ra->vreg_spill[i->dst_vreg]);
                                    }
                                } else {
                                    if (ret_next) {
                                        emit_load_vreg(out, ra, i->src_vreg, REG_RAX);
                                        emit_epilogue(out, ra, need_frame);
                                        i = i->next;
                                    } else if (dr != REG_NONE && sr1 != REG_NONE) {
                                        if (dr != sr1) fprintf(out, "mov %s, %s\n", reg_names64[dr], reg_names64[sr1]);
                                    } else if (dr != REG_NONE) {
                                        emit_load_vreg(out, ra, i->src_vreg, (PhysReg)dr);
                                    } else if (sr1 != REG_NONE) {
                                        emit_store_vreg(out, ra, i->dst_vreg, (PhysReg)sr1);
                                    } else {
                                        emit_load_vreg(out, ra, i->src_vreg, REG_RAX);
                                        emit_store_vreg(out, ra, i->dst_vreg, REG_RAX);
                                    }
                                }
                            } else if (!ret_next && dr != REG_NONE && sr1 != REG_NONE) {
                                if (dr != sr1) fprintf(out, "mov %s, %s\n", reg_names64[dr], reg_names64[sr1]);
                                if (op == OP_DIV) {
                                    fprintf(out, "sar %s, %d\n", reg_names64[dr], sh);
                                } else {
                                    fprintf(out, "and %s, %ld\n", reg_names64[dr], rval - 1);
                                }
                            } else if (!ret_next && dr != REG_NONE) {
                                emit_load_vreg(out, ra, i->src_vreg, (PhysReg)dr);
                                if (op == OP_DIV) {
                                    fprintf(out, "sar %s, %d\n", reg_names64[dr], sh);
                                } else {
                                    fprintf(out, "and %s, %ld\n", reg_names64[dr], rval - 1);
                                }
                            } else {
                                emit_load_vreg(out, ra, i->src_vreg, REG_RAX);
                                if (op == OP_DIV) {
                                    fprintf(out, "sar rax, %d\n", sh);
                                } else {
                                    fprintf(out, "and rax, %ld\n", rval - 1);
                                }
                                if (ret_next) {
                                    emit_epilogue(out, ra, need_frame);
                                    i = i->next;
                                } else {
                                    emit_store_vreg(out, ra, i->dst_vreg, REG_RAX);
                                }
                            }
                        } else {
                            int lbl = new_label_fn();
                            emit_load_vreg(out, ra, i->src_vreg, REG_RAX);
                            if (rhs_imm && rval != 0) {
                                if (rval > 0) {
                                    fprintf(out, "mov edi, %ld\n", rval);
                                } else {
                                    fprintf(out, "mov rdi, %ld\n", rval);
                                }
                            } else {
                                emit_load_vreg(out, ra, i->src2_vreg, REG_RDI);
                            }
                            fprintf(out, "cqo\n");
                            fprintf(out, "idiv rdi\n");
                            // Pythonic floor division / floor modulo adjustment
                            fprintf(out, "test rdx, rdx\n");
                            if (rhs_imm && rval > 0) {
                                fprintf(out, "jns .L%d\n", lbl);
                            } else if (rhs_imm && rval < 0) {
                                fprintf(out, "jle .L%d\n", lbl);
                            } else {
                                fprintf(out, "je .L%d\n", lbl);
                                fprintf(out, "mov rcx, rdx\n");
                                fprintf(out, "xor rcx, rdi\n");
                                fprintf(out, "jns .L%d\n", lbl);
                            }
                            if (op == OP_MOD) {
                                fprintf(out, "add rdx, rdi\n");
                            } else {
                                fprintf(out, "sub rax, 1\n");
                            }
                            fprintf(out, ".L%d:\n", lbl);
                            if (ret_next && i->dst_vreg >= 0 && i->dst_vreg < nv &&
                                use_cnt[i->dst_vreg] == 1) {
                                if (op == OP_MOD) {
                                    fprintf(out, "mov rax, rdx\n");
                                }
                                emit_epilogue(out, ra, need_frame);
                                i = i->next;
                            } else {
                                emit_store_vreg(out, ra, i->dst_vreg, op == OP_DIV ? REG_RAX : REG_RDX);
                            }
                        }
                    } else if (op == OP_SHL || op == OP_SHR) {
                        const char* mnem = op == OP_SHL ? "shl" : "sar";
                        if (rhs_imm && rval == 0) {
                            if (ret_next) {
                                emit_load_vreg(out, ra, i->src_vreg, REG_RAX);
                                emit_epilogue(out, ra, need_frame);
                                i = i->next;
                            } else if (dr != REG_NONE && sr1 != REG_NONE) {
                                if (dr != sr1) fprintf(out, "mov %s, %s\n", reg_names64[dr], reg_names64[sr1]);
                            } else if (dr != REG_NONE) {
                                emit_load_vreg(out, ra, i->src_vreg, (PhysReg)dr);
                            } else if (sr1 != REG_NONE) {
                                emit_store_vreg(out, ra, i->dst_vreg, (PhysReg)sr1);
                            } else {
                                emit_load_vreg(out, ra, i->src_vreg, REG_RAX);
                                emit_store_vreg(out, ra, i->dst_vreg, REG_RAX);
                            }
                        } else if (!ret_next && dr != REG_NONE && rhs_imm && rval >= 0 && rval < 64 && sr1 != REG_NONE) {
                            if (sr1 != dr) {
                                fprintf(out, "mov %s, %s\n", reg_names64[dr], reg_names64[sr1]);
                            }
                            fprintf(out, "%s %s, %ld\n", mnem, reg_names64[dr], rval);
                        } else if (!ret_next && dr != REG_NONE && rhs_imm && rval >= 0 && rval < 64 && vreg_valid(ra, i->src_vreg)) {
                            emit_load_vreg(out, ra, i->src_vreg, (PhysReg)dr);
                            fprintf(out, "%s %s, %ld\n", mnem, reg_names64[dr], rval);
                        } else if (!ret_next && dr != REG_NONE && sr1 == dr && dr != REG_RCX) {
                            emit_load_vreg(out, ra, i->src2_vreg, REG_RCX);
                            fprintf(out, "%s %s, cl\n", mnem, reg_names64[dr]);
                        } else {
                            emit_load_vreg(out, ra, i->src_vreg, REG_RAX);
                            if (rhs_imm && rval >= 0 && rval < 64) {
                                fprintf(out, "%s rax, %ld\n", mnem, rval);
                            } else {
                                emit_load_vreg(out, ra, i->src2_vreg, REG_RCX);
                                fprintf(out, "%s rax, cl\n", mnem);
                            }
                            if (ret_next) {
                                emit_epilogue(out, ra, need_frame);
                                i = i->next;
                            } else {
                                emit_store_vreg(out, ra, i->dst_vreg, REG_RAX);
                            }
                        }
                    } else if (op == OP_EQ || op == OP_NE || op == OP_LT || op == OP_LE) {
                        if ((op == OP_EQ || op == OP_NE) && rhs_imm && rval == 0 && sr1 != REG_NONE) {
                            fprintf(out, "test %s, %s\n", reg_names64[sr1], reg_names64[sr1]);
                        } else if (sr1 == REG_NONE && rhs_imm && vreg_valid(ra, lv)) {
                            fprintf(out, "cmp qword ptr [rbp-%d], %ld\n", ra->vreg_spill[lv], rval);
                        } else {
                            const char* lhs_name = "rax";
                            if (sr1 != REG_NONE) {
                                lhs_name = reg_names64[sr1];
                            } else {
                                emit_load_vreg(out, ra, lv, REG_RAX);
                            }
                            if (rhs_imm) {
                                fprintf(out, "cmp %s, %ld\n", lhs_name, rval);
                            } else if (sr2 != REG_NONE) {
                                fprintf(out, "cmp %s, %s\n", lhs_name, reg_names64[sr2]);
                            } else if (vreg_valid(ra, rv)) {
                                fprintf(out, "cmp %s, [rbp-%d]\n", lhs_name, ra->vreg_spill[rv]);
                            } else {
                                emit_load_vreg(out, ra, rv, REG_RCX);
                                fprintf(out, "cmp %s, rcx\n", lhs_name);
                            }
                        }
                        // Fuse compare + (optional not) + conditional branch directly into cmp / jcc!
                        if (i->next && i->next->op == LIR_CONDBR &&
                            i->next->src_vreg == i->dst_vreg &&
                            i->dst_vreg >= 0 && i->dst_vreg < nv &&
                            use_cnt[i->dst_vreg] == 1) {
                            LirInst* br = i->next;
                            LirBlock* tb = find_lir_block(fn, br->target_bb);
                            LirBlock* eb = find_lir_block(fn, br->else_bb);
                            if (tb == next_bb && eb) {
                                fprintf(out, "%s .L%d\n", lir_jcc(op, true), eb->label_id);
                            } else if (eb == next_bb && tb) {
                                fprintf(out, "%s .L%d\n", lir_jcc(op, false), tb->label_id);
                            } else {
                                if (tb) fprintf(out, "%s .L%d\n", lir_jcc(op, false), tb->label_id);
                                if (eb) fprintf(out, "jmp .L%d\n", eb->label_id);
                            }
                            i = br;
                        } else if (i->next && i->next->op == LIR_UNARY &&
                                   i->next->unop == OP_NOT &&
                                   i->next->src_vreg == i->dst_vreg &&
                                   i->dst_vreg >= 0 && i->dst_vreg < nv &&
                                   use_cnt[i->dst_vreg] == 1) {
                            LirInst* not_i = i->next;
                            if (not_i->next && not_i->next->op == LIR_CONDBR &&
                                not_i->next->src_vreg == not_i->dst_vreg &&
                                not_i->dst_vreg >= 0 && not_i->dst_vreg < nv &&
                                use_cnt[not_i->dst_vreg] == 1) {
                                LirInst* br = not_i->next;
                                LirBlock* tb = find_lir_block(fn, br->target_bb);
                                LirBlock* eb = find_lir_block(fn, br->else_bb);
                                if (tb == next_bb && eb) {
                                    fprintf(out, "%s .L%d\n", lir_jcc(op, false), eb->label_id);
                                } else if (eb == next_bb && tb) {
                                    fprintf(out, "%s .L%d\n", lir_jcc(op, true), tb->label_id);
                                } else {
                                    if (tb) fprintf(out, "%s .L%d\n", lir_jcc(op, true), tb->label_id);
                                    if (eb) fprintf(out, "jmp .L%d\n", eb->label_id);
                                }
                                i = br;
                            } else {
                                int ndr = vreg_phys(ra, not_i->dst_vreg);
                                bool not_ret_next = (not_i->next && not_i->next->op == LIR_RET &&
                                                     not_i->next->src_vreg == not_i->dst_vreg &&
                                                     not_i->dst_vreg >= 0 && not_i->dst_vreg < nv &&
                                                     use_cnt[not_i->dst_vreg] == 1);
                                fprintf(out, "%s al\n", lir_setcc(op, true));
                                if (not_ret_next) {
                                    fprintf(out, "movzx rax, al\n");
                                    emit_epilogue(out, ra, need_frame);
                                    i = not_i->next;
                                } else if (ndr != REG_NONE) {
                                    fprintf(out, "movzx %s, al\n", reg_names64[ndr]);
                                    i = not_i;
                                } else {
                                    fprintf(out, "movzx rax, al\n");
                                    emit_store_vreg(out, ra, not_i->dst_vreg, REG_RAX);
                                    i = not_i;
                                }
                            }
                        } else {
                            fprintf(out, "%s al\n", lir_setcc(op, false));
                            if (ret_next) {
                                fprintf(out, "movzx rax, al\n");
                                emit_epilogue(out, ra, need_frame);
                                i = i->next;
                            } else if (dr != REG_NONE) {
                                fprintf(out, "movzx %s, al\n", reg_names64[dr]);
                            } else {
                                fprintf(out, "movzx rax, al\n");
                                emit_store_vreg(out, ra, i->dst_vreg, REG_RAX);
                            }
                        }
                    }
                    break;
                }
                case LIR_UNARY: {
                    int dr = vreg_phys(ra, i->dst_vreg);
                    int sr = vreg_phys(ra, i->src_vreg);
                    bool ret_next = (i->next && i->next->op == LIR_RET &&
                                     i->next->src_vreg == i->dst_vreg &&
                                     i->dst_vreg >= 0 && i->dst_vreg < nv &&
                                     use_cnt[i->dst_vreg] == 1);
                    if (i->unop == OP_NOT) {
                        if (i->next && i->next->op == LIR_CONDBR &&
                            i->next->src_vreg == i->dst_vreg &&
                            i->dst_vreg >= 0 && i->dst_vreg < nv &&
                            use_cnt[i->dst_vreg] == 1) {
                            LirInst* br = i->next;
                            LirBlock* tb = find_lir_block(fn, br->target_bb);
                            LirBlock* eb = find_lir_block(fn, br->else_bb);
                            if (sr != REG_NONE) {
                                fprintf(out, "test %s, %s\n", reg_names64[sr], reg_names64[sr]);
                            } else {
                                emit_load_vreg(out, ra, i->src_vreg, REG_RAX);
                                fprintf(out, "test rax, rax\n");
                            }
                            if (eb == next_bb && tb) {
                                fprintf(out, "je .L%d\n", tb->label_id);
                            } else if (tb == next_bb && eb) {
                                fprintf(out, "jne .L%d\n", eb->label_id);
                            } else {
                                if (tb) fprintf(out, "je .L%d\n", tb->label_id);
                                if (eb) fprintf(out, "jmp .L%d\n", eb->label_id);
                            }
                            i = br;
                        } else if (ret_next) {
                            if (sr != REG_NONE) {
                                fprintf(out, "test %s, %s\n", reg_names64[sr], reg_names64[sr]);
                            } else {
                                emit_load_vreg(out, ra, i->src_vreg, REG_RAX);
                                fprintf(out, "test rax, rax\n");
                            }
                            fprintf(out, "sete al\n");
                            fprintf(out, "movzx rax, al\n");
                            emit_epilogue(out, ra, need_frame);
                            i = i->next;
                        } else if (sr != REG_NONE) {
                            fprintf(out, "test %s, %s\n", reg_names64[sr], reg_names64[sr]);
                            fprintf(out, "sete al\n");
                            if (dr != REG_NONE) {
                                fprintf(out, "movzx %s, al\n", reg_names64[dr]);
                            } else {
                                fprintf(out, "movzx rax, al\n");
                                emit_store_vreg(out, ra, i->dst_vreg, REG_RAX);
                            }
                        } else {
                            emit_load_vreg(out, ra, i->src_vreg, REG_RAX);
                            fprintf(out, "test rax, rax\n");
                            fprintf(out, "sete al\n");
                            if (dr != REG_NONE) {
                                fprintf(out, "movzx %s, al\n", reg_names64[dr]);
                            } else {
                                fprintf(out, "movzx rax, al\n");
                                emit_store_vreg(out, ra, i->dst_vreg, REG_RAX);
                            }
                        }
                    } else if (ret_next) {
                        emit_load_vreg(out, ra, i->src_vreg, REG_RAX);
                        fprintf(out, "not rax\n");
                        emit_epilogue(out, ra, need_frame);
                        i = i->next;
                    } else if (dr != REG_NONE && sr != REG_NONE) {
                        if (dr != sr) {
                            fprintf(out, "mov %s, %s\n", reg_names64[dr], reg_names64[sr]);
                        }
                        fprintf(out, "not %s\n", reg_names64[dr]);
                    } else {
                        emit_load_vreg(out, ra, i->src_vreg, REG_RAX);
                        fprintf(out, "not rax\n");
                        emit_store_vreg(out, ra, i->dst_vreg, REG_RAX);
                    }
                    break;
                }
                case LIR_POW: {
                    bool ret_next = (i->next && i->next->op == LIR_RET &&
                                     i->next->src_vreg == i->dst_vreg);
                    int l_loop = new_label_fn();
                    int l_skip = new_label_fn();
                    int l_done = new_label_fn();
                    emit_load_vreg(out, ra, i->src_vreg, REG_RCX); // base
                    emit_load_vreg(out, ra, i->src2_vreg, REG_RDX); // exp
                    fprintf(out, "xor eax, eax\n");
                    fprintf(out, "test rdx, rdx\n");
                    fprintf(out, "js .L%d\n", l_done);
                    fprintf(out, "mov eax, 1\n");
                    fprintf(out, ".L%d:\n", l_loop);
                    fprintf(out, "test rdx, rdx\n");
                    fprintf(out, "je .L%d\n", l_done);
                    fprintf(out, "test dl, 1\n");
                    fprintf(out, "jz .L%d\n", l_skip);
                    fprintf(out, "imul rax, rcx\n");
                    fprintf(out, ".L%d:\n", l_skip);
                    fprintf(out, "imul rcx, rcx\n");
                    fprintf(out, "shr rdx, 1\n");
                    fprintf(out, "jmp .L%d\n", l_loop);
                    fprintf(out, ".L%d:\n", l_done);
                    if (ret_next) {
                        emit_epilogue(out, ra, need_frame);
                        i = i->next;
                    } else {
                        emit_store_vreg(out, ra, i->dst_vreg, REG_RAX);
                    }
                    (void)pow_lbl;
                    break;
                }
                case LIR_CALL: {
                    // Load arguments into ABI registers. Constants fitting imm32 are loaded
                    // directly after non-constant arguments so they never touch the stack.
                    int nonconst_cnt = 0;
                    int last_nc = -1;
                    for (int k = 0; k < i->call_nargs; k++) {
                        int a = i->call_args[k];
                        if (!(a >= 0 && a < nv && is_const[a] && lir_fits_imm32(const_val[a]))) {
                            nonconst_cnt++;
                            last_nc = k;
                        }
                    }
                    if (nonconst_cnt == 1) {
                        emit_load_vreg(out, ra, i->call_args[last_nc], arg_regs[last_nc]);
                    } else if (nonconst_cnt > 1) {
                        for (int k = 0; k < i->call_nargs; k++) {
                            int a = i->call_args[k];
                            if (a >= 0 && a < nv && is_const[a] && lir_fits_imm32(const_val[a])) {
                                continue;
                            }
                            int sr = vreg_phys(ra, a);
                            if (sr != REG_NONE) {
                                fprintf(out, "push %s\n", reg_names64[sr]);
                            } else {
                                emit_load_vreg(out, ra, a, REG_RAX);
                                fprintf(out, "push rax\n");
                            }
                        }
                        for (int k = i->call_nargs - 1; k >= 0; k--) {
                            int a = i->call_args[k];
                            if (a >= 0 && a < nv && is_const[a] && lir_fits_imm32(const_val[a])) {
                                continue;
                            }
                            fprintf(out, "pop %s\n", reg_names64[arg_regs[k]]);
                        }
                    }
                    for (int k = 0; k < i->call_nargs; k++) {
                        int a = i->call_args[k];
                        if (a >= 0 && a < nv && is_const[a] && lir_fits_imm32(const_val[a])) {
                            long val = const_val[a];
                            if (val == 0) {
                                fprintf(out, "xor %s, %s\n", reg_names32[arg_regs[k]], reg_names32[arg_regs[k]]);
                            } else if (val > 0) {
                                fprintf(out, "mov %s, %ld\n", reg_names32[arg_regs[k]], val);
                            } else {
                                fprintf(out, "mov %s, %ld\n", reg_names64[arg_regs[k]], val);
                            }
                        }
                    }
                    // Ensure 16-byte stack alignment at call site:
                    // At entry: rsp % 16 == 8. Each push (need_frame + saved callee) flips parity.
                    int pushes = (need_frame ? 1 : 0) + (ra->callee_save_bytes / 8) + (ra->frame_bytes / 8);
                    bool need_align = ((pushes % 2) == 0);
                    if (need_align) {
                        fprintf(out, "sub rsp, 8\n");
                    }
                    fprintf(out, "call ");
                    if (emit_label_fn && i->call_origin) {
                        fflush(out);
                        emit_label_fn(i->call_origin);
                        fflush(stdout);
                    } else {
                        fprintf(out, "spell_f_%.*s", i->call_name_len, i->call_name);
                    }
                    fprintf(out, "\n");
                    if (need_align) {
                        fprintf(out, "add rsp, 8\n");
                    }
                    if (!i->call_is_void && i->dst_vreg >= 0) {
                        if (i->next && i->next->op == LIR_RET &&
                            i->next->src_vreg == i->dst_vreg &&
                            i->dst_vreg < nv && use_cnt[i->dst_vreg] == 1) {
                            emit_epilogue(out, ra, need_frame);
                            i = i->next;
                        } else {
                            emit_store_vreg(out, ra, i->dst_vreg, REG_RAX);
                        }
                    }
                    break;
                }
                case LIR_LOAD_GLOBAL: {
                    bool ret_next = (i->next && i->next->op == LIR_RET &&
                                     i->next->src_vreg == i->dst_vreg &&
                                     i->dst_vreg >= 0 && i->dst_vreg < nv &&
                                     use_cnt[i->dst_vreg] == 1);
                    int dr = vreg_phys(ra, i->dst_vreg);
                    if (ret_next) {
                        fprintf(out, "mov rax, [rip + spell_g_%.*s]\n",
                                i->call_name_len, i->call_name);
                        emit_epilogue(out, ra, need_frame);
                        i = i->next;
                    } else if (dr != REG_NONE) {
                        fprintf(out, "mov %s, [rip + spell_g_%.*s]\n",
                                reg_names64[dr], i->call_name_len, i->call_name);
                    } else {
                        fprintf(out, "mov rax, [rip + spell_g_%.*s]\n",
                                i->call_name_len, i->call_name);
                        emit_store_vreg(out, ra, i->dst_vreg, REG_RAX);
                    }
                    break;
                }
                case LIR_STORE_GLOBAL: {
                    if (i->src_vreg >= 0 && i->src_vreg < nv && is_const[i->src_vreg] &&
                        lir_fits_imm32(const_val[i->src_vreg])) {
                        fprintf(out, "mov qword ptr [rip + spell_g_%.*s], %ld\n",
                                i->call_name_len, i->call_name, const_val[i->src_vreg]);
                        break;
                    }
                    int sr = vreg_phys(ra, i->src_vreg);
                    if (sr != REG_NONE) {
                        fprintf(out, "mov [rip + spell_g_%.*s], %s\n",
                                i->call_name_len, i->call_name, reg_names64[sr]);
                    } else {
                        emit_load_vreg(out, ra, i->src_vreg, REG_RAX);
                        fprintf(out, "mov [rip + spell_g_%.*s], rax\n",
                                i->call_name_len, i->call_name);
                    }
                    break;
                }
                case LIR_LOAD_INDIR: {
                    bool ret_next = (i->next && i->next->op == LIR_RET &&
                                     i->next->src_vreg == i->dst_vreg &&
                                     i->dst_vreg >= 0 && i->dst_vreg < nv &&
                                     use_cnt[i->dst_vreg] == 1);
                    int sr = vreg_phys(ra, i->src_vreg);
                    int dr = vreg_phys(ra, i->dst_vreg);
                    const char* base = "rcx";
                    if (sr != REG_NONE) {
                        base = reg_names64[sr];
                    } else {
                        emit_load_vreg(out, ra, i->src_vreg, REG_RCX);
                    }
                    if (ret_next) {
                        fprintf(out, "mov rax, [%s]\n", base);
                        emit_epilogue(out, ra, need_frame);
                        i = i->next;
                    } else if (dr != REG_NONE) {
                        fprintf(out, "mov %s, [%s]\n", reg_names64[dr], base);
                    } else {
                        fprintf(out, "mov rax, [%s]\n", base);
                        emit_store_vreg(out, ra, i->dst_vreg, REG_RAX);
                    }
                    break;
                }
                case LIR_STORE_INDIR: {
                    int sr = vreg_phys(ra, i->src_vreg);
                    const char* base = "rcx";
                    if (sr != REG_NONE) {
                        base = reg_names64[sr];
                    } else {
                        emit_load_vreg(out, ra, i->src_vreg, REG_RCX);
                    }
                    if (i->src2_vreg >= 0 && i->src2_vreg < nv && is_const[i->src2_vreg] &&
                        lir_fits_imm32(const_val[i->src2_vreg])) {
                        fprintf(out, "mov qword ptr [%s], %ld\n", base, const_val[i->src2_vreg]);
                        break;
                    }
                    int sr2 = vreg_phys(ra, i->src2_vreg);
                    const char* val = "rax";
                    if (sr2 != REG_NONE) {
                        val = reg_names64[sr2];
                    } else {
                        emit_load_vreg(out, ra, i->src2_vreg, REG_RAX);
                    }
                    fprintf(out, "mov [%s], %s\n", base, val);
                    break;
                }
                case LIR_LOAD_FIELD: {
                    bool ret_next = (i->next && i->next->op == LIR_RET &&
                                     i->next->src_vreg == i->dst_vreg &&
                                     i->dst_vreg >= 0 && i->dst_vreg < nv &&
                                     use_cnt[i->dst_vreg] == 1);
                    int sr = vreg_phys(ra, i->src_vreg);
                    int dr = vreg_phys(ra, i->dst_vreg);
                    const char* base = "rcx";
                    const char* dst = (ret_next || dr == REG_NONE) ? "rax" : reg_names64[dr];
                    if (sr != REG_NONE) {
                        base = reg_names64[sr];
                    } else {
                        emit_load_vreg(out, ra, i->src_vreg, REG_RCX);
                    }
                    if (i->imm >= 0) {
                        fprintf(out, "mov %s, [%s + %ld]\n", dst, base, i->imm);
                    } else {
                        fprintf(out, "mov %s, [%s - %ld]\n", dst, base, -i->imm);
                    }
                    if (ret_next) {
                        emit_epilogue(out, ra, need_frame);
                        i = i->next;
                    } else if (dr == REG_NONE) {
                        emit_store_vreg(out, ra, i->dst_vreg, REG_RAX);
                    }
                    break;
                }
                case LIR_STORE_FIELD: {
                    int sr = vreg_phys(ra, i->src_vreg);
                    const char* base = "rcx";
                    if (sr != REG_NONE) {
                        base = reg_names64[sr];
                    } else {
                        emit_load_vreg(out, ra, i->src_vreg, REG_RCX);
                    }
                    if (i->src2_vreg >= 0 && i->src2_vreg < nv && is_const[i->src2_vreg] &&
                        lir_fits_imm32(const_val[i->src2_vreg])) {
                        if (i->imm >= 0) {
                            fprintf(out, "mov qword ptr [%s + %ld], %ld\n",
                                    base, i->imm, const_val[i->src2_vreg]);
                        } else {
                            fprintf(out, "mov qword ptr [%s - %ld], %ld\n",
                                    base, -i->imm, const_val[i->src2_vreg]);
                        }
                        break;
                    }
                    int sr2 = vreg_phys(ra, i->src2_vreg);
                    const char* val = "rax";
                    if (sr2 != REG_NONE) {
                        val = reg_names64[sr2];
                    } else {
                        emit_load_vreg(out, ra, i->src2_vreg, REG_RAX);
                    }
                    if (i->imm >= 0) {
                        fprintf(out, "mov [%s + %ld], %s\n", base, i->imm, val);
                    } else {
                        fprintf(out, "mov [%s - %ld], %s\n", base, -i->imm, val);
                    }
                    break;
                }
                case LIR_JMP: {
                    LirBlock* tb = find_lir_block(fn, i->target_bb);
                    if (tb && tb != next_bb) {
                        fprintf(out, "jmp .L%d\n", tb->label_id);
                    }
                    break;
                }
                case LIR_CONDBR: {
                    LirBlock* tb = find_lir_block(fn, i->target_bb);
                    LirBlock* eb = find_lir_block(fn, i->else_bb);
                    int sr = vreg_phys(ra, i->src_vreg);
                    if (sr != REG_NONE) {
                        fprintf(out, "test %s, %s\n", reg_names64[sr], reg_names64[sr]);
                    } else {
                        emit_load_vreg(out, ra, i->src_vreg, REG_RAX);
                        fprintf(out, "test rax, rax\n");
                    }
                    if (eb == next_bb && tb) {
                        fprintf(out, "jne .L%d\n", tb->label_id);
                    } else if (tb == next_bb && eb) {
                        fprintf(out, "je .L%d\n", eb->label_id);
                    } else {
                        if (tb) fprintf(out, "jne .L%d\n", tb->label_id);
                        if (eb) fprintf(out, "jmp .L%d\n", eb->label_id);
                    }
                    break;
                }
                case LIR_RET: {
                    if (i->src_vreg >= 0 && i->src_vreg < nv && is_const[i->src_vreg]) {
                        long v = const_val[i->src_vreg];
                        if (v == 0) {
                            fprintf(out, "xor eax, eax\n");
                        } else if (v >= 0 && v <= 0xFFFFFFFFL) {
                            fprintf(out, "mov eax, %ld\n", v);
                        } else {
                            fprintf(out, "mov rax, %ld\n", v);
                        }
                    } else {
                        emit_load_vreg(out, ra, i->src_vreg, REG_RAX);
                    }
                    emit_epilogue(out, ra, need_frame);
                    break;
                }
            }
        }
    }
    free(is_const);
    free(const_val);
    free(def_cnt);
    free(use_cnt);
    free(fold_use_cnt);
}

void lir_dump(LirProgram* prog, FILE* out) {
    if (!prog || !out) {
        return;
    }
    for (LirFunc* fn = prog->funcs; fn; fn = fn->next) {
        const RegAllocResult* ra = &fn->ra;
        fprintf(out, "lir fn %.*s(blocks=%d, vregs=%d, spilled=%d, frame=%dB, callee_saved=%dB):\n",
                fn->name_len, fn->name, fn->nblocks, ra->nvregs,
                ra->spilled_count, ra->frame_bytes, ra->callee_save_bytes);
        for (int v = 0; v < ra->nvregs; v++) {
            if (ra->vreg_reg[v] != REG_NONE) {
                fprintf(out, "  %%%d -> %s\n", v, reg_names64[ra->vreg_reg[v]]);
            } else if (ra->vreg_spill[v] > 0) {
                fprintf(out, "  %%%d -> [rbp-%d]\n", v, ra->vreg_spill[v]);
            }
        }
    }
}
