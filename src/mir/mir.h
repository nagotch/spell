#ifndef SPELL_MIR_H
#define SPELL_MIR_H

#include "hir/hir.h"

typedef enum {
    MIR_CONST,
    MIR_COPY,
    MIR_PARAM,
    MIR_BINOP,
    MIR_UNARY,
    MIR_CALL,
    MIR_POW,
    MIR_LOAD_GLOBAL,
    MIR_STORE_GLOBAL,
    MIR_LOAD_INDIR,     // *ptr_vreg (used for rw scalar params)
    MIR_STORE_INDIR,    // *ptr_vreg = src_vreg
    MIR_LOAD_FIELD,     // *(ptr_vreg + offset) (array.len with -8, class scalar fields)
    MIR_STORE_FIELD,    // *(ptr_vreg + offset) = val_vreg
    MIR_PHI,
    // Terminators
    MIR_BR,
    MIR_CONDBR,
    MIR_RET,
} MirOp;

typedef struct MirBlock MirBlock;
typedef struct MirInst MirInst;
typedef struct MirFunc MirFunc;
typedef struct MirProgram MirProgram;

typedef struct MirPhiArg {
    MirBlock* pred;
    int vreg;
} MirPhiArg;

struct MirInst {
    MirOp op;
    int dst;                // Output vreg, or -1 if none
    MirBlock* parent;
    MirInst* prev;
    MirInst* next;

    union {
        long imm;           // MIR_CONST
        int src;            // MIR_COPY, MIR_RET (-1 for void)
        int param_idx;      // MIR_PARAM
        struct {
            BinOp op;
            int lhs;
            int rhs;
        } binop;
        struct {
            UnaryOp op;
            int operand;
        } unary;
        struct {
            MirFunc* callee;
            Function* origin_callee;
            const char* name;
            int name_len;
            int args[6];
            int nargs;
            bool is_void;
        } call;
        struct {
            int base;
            int exp;
        } pow;
        struct {
            const char* name;
            int name_len;
            int val; // used by MIR_STORE_GLOBAL
        } global;
        struct {
            int ptr;
            int val; // used by MIR_STORE_INDIR / MIR_STORE_FIELD
            int offset; // used by MIR_LOAD_FIELD / MIR_STORE_FIELD
        } indir;
        struct {
            MirPhiArg* args;
            int nargs;
            int cap;
        } phi;
        struct {
            MirBlock* target;
        } br;
        struct {
            int cond;
            MirBlock* then_bb;
            MirBlock* else_bb;
        } condbr;
    } as;
};

struct MirBlock {
    int id;
    MirInst* first;
    MirInst* last;
    MirBlock** preds;
    int npreds;
    int pred_cap;
    MirBlock** succs;
    int nsuccs;
    int succ_cap;
    bool sealed;
    // Incomplete phis created before sealing
    struct MirIncompletePhi* incomplete_phis;
    MirBlock* next;
};

typedef struct MirRange {
    bool known;
    long lo;
    long hi;
} MirRange;

typedef struct MirFuncAnalysis {
    int nvregs;
    MirRange* ranges;       // Value-range interval [lo, hi] per vreg
    int* use_count;         // Total SSA uses per vreg (1 == last-use move candidate)
    MirInst** last_use;     // Last-use instruction per vreg
    bool param_escapes[6];  // Parameter escape summary (return/global/field/call)
    bool touches_globals;
    bool has_side_effects;
    int const_vregs;
    int bounded_vregs;
    int single_use_vregs;
} MirFuncAnalysis;

struct MirFunc {
    MirFunc* next;
    HirFunc* hir;
    Function* origin;
    const char* name;
    int name_len;
    int nparams;
    bool returns_void;
    MirBlock* entry;
    MirBlock* blocks;
    int nblocks;
    int next_vreg;
    int inst_count;
    bool eligible;
    // SSA dataflow analysis results (range_proof / drop / escape unified on MIR)
    MirFuncAnalysis* analysis;
    // Optimization stats
    int inlined_calls;
    int folded_ops;
    int eliminated_insts;
};

struct MirProgram {
    CompileContext* ctx;
    MirFunc* funcs;
    int func_count;
};

MirProgram* mir_lower_program(CompileContext* ctx, HirProgram* hir);
MirFunc* mir_find_func(MirProgram* prog, Function* origin);

// Instruction helpers
MirInst* mir_new_inst(CompileContext* ctx, MirOp op, int dst);
void mir_append_inst(MirBlock* bb, MirInst* inst);
void mir_prepend_inst(MirBlock* bb, MirInst* inst);
void mir_insert_before(MirInst* before, MirInst* inst);
void mir_remove_inst(MirInst* inst);
bool mir_is_terminator(MirOp op);

// CFG helpers
MirBlock* mir_new_block(CompileContext* ctx, MirFunc* fn);
void mir_add_edge(CompileContext* ctx, MirBlock* from, MirBlock* to);
void mir_remove_pred(MirBlock* bb, MirBlock* pred);
void mir_rebuild_preds(CompileContext* ctx, MirFunc* fn);

// Phi helpers
void mir_phi_add_arg(CompileContext* ctx, MirInst* phi, MirBlock* pred, int vreg);

// Optimization passes (mir_opt.c)
void mir_optimize_program(MirProgram* prog);

// Unified SSA dataflow analyses: value-range, last-use liveness, escape (mir_analysis.c)
MirFuncAnalysis* mir_analyze_func(CompileContext* ctx, MirFunc* fn);
void mir_analyze_program(MirProgram* prog);
void mir_dump_analysis(MirProgram* prog, FILE* out);

// Verification & dumping
bool mir_verify(MirProgram* prog, FILE* err_out);
void mir_dump(MirProgram* prog, FILE* out);
void mir_dump_func(MirFunc* fn, FILE* out);

#endif
