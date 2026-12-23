#ifndef SPELL_LIR_H
#define SPELL_LIR_H

#include "mir/mir.h"

typedef enum {
    REG_RAX = 0,
    REG_RCX,
    REG_RDX,
    REG_RSI,
    REG_RDI,
    REG_R8,
    REG_R9,
    REG_R10,
    REG_R11,
    REG_RBX,
    REG_R12,
    REG_R13,
    REG_R14,
    REG_R15,
    REG_COUNT,
    REG_NONE = -1,
} PhysReg;

typedef struct RegAllocResult {
    int nvregs;
    int* vreg_reg;          // PhysReg or REG_NONE if spilled
    int* vreg_spill;        // [rbp - offset] (> 0) if spilled
    bool used_callee[REG_COUNT];
    int spill_bytes;
    int callee_save_bytes;
    int frame_bytes;        // 16-byte aligned total local frame size
    int spilled_count;
} RegAllocResult;

typedef enum {
    LIR_NOP,
    LIR_MOV_RR,     // dst_reg = src_reg
    LIR_MOV_RI,     // dst_reg = imm
    LIR_MOV_RM,     // dst_reg = [rbp - offset]
    LIR_MOV_MR,     // [rbp - offset] = src_reg
    LIR_MOV_MI,     // [rbp - offset] = imm
    LIR_BINOP,      // binop on vregs lowered via scratch/allocated regs
    LIR_UNARY,
    LIR_POW,
    LIR_CALL,
    LIR_LOAD_GLOBAL,
    LIR_STORE_GLOBAL,
    LIR_LOAD_INDIR,
    LIR_STORE_INDIR,
    LIR_LOAD_FIELD,
    LIR_STORE_FIELD,
    LIR_COPY_VREG,  // vreg_dst = vreg_src (from phi deconstruction / MIR_COPY)
    LIR_CONST_VREG, // vreg_dst = imm
    LIR_PARAM_VREG, // vreg_dst = arg_reg[param_idx]
    LIR_JMP,        // jmp target_bb
    LIR_CONDBR,     // test vreg, vreg; jnz then_bb; jmp else_bb
    LIR_RET,        // mov rax, vreg; epilogue; ret
} LirOp;

typedef struct LirInst LirInst;
struct LirInst {
    LirOp op;
    LirInst* next;
    int dst_vreg;
    int src_vreg;
    int src2_vreg;
    long imm;
    BinOp binop;
    UnaryOp unop;
    int target_bb;
    int else_bb;
    // Call metadata
    Function* call_origin;
    const char* call_name;
    int call_name_len;
    int call_args[6];
    int call_nargs;
    bool call_is_void;
};

typedef struct LirBlock LirBlock;
struct LirBlock {
    int id;
    int label_id;
    LirInst* first;
    LirInst* last;
    LirBlock* next;
};

typedef struct LirFunc LirFunc;
struct LirFunc {
    LirFunc* next;
    MirFunc* mir;
    const char* name;
    int name_len;
    int nparams;
    LirBlock* blocks;
    int nblocks;
    RegAllocResult ra;
    int emitted_lines;
};

typedef struct LirProgram LirProgram;
struct LirProgram {
    CompileContext* ctx;
    LirFunc* funcs;
    int func_count;
};

LirProgram* lir_lower_program(CompileContext* ctx, MirProgram* mir);
LirFunc* lir_find_func(LirProgram* prog, Function* origin);
void lir_emit_func(CompileContext* ctx, LirFunc* fn, FILE* out,
                   int (*new_label_fn)(void),
                   void (*emit_label_fn)(Function* fn),
                   bool emit_header);
void lir_dump(LirProgram* prog, FILE* out);

#endif
