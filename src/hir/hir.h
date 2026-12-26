#ifndef SPELL_HIR_H
#define SPELL_HIR_H

#include "spell.h"

typedef enum {
    HIR_EXPR_NUM,
    HIR_EXPR_BOOL,
    HIR_EXPR_LVAR,
    HIR_EXPR_GVAR,
    HIR_EXPR_BINOP,
    HIR_EXPR_UNARY,
    HIR_EXPR_COND,      // cond ? then_e : else_e
    HIR_EXPR_CALL,      // Direct call to known Function*
    HIR_EXPR_ASSIGN,    // lvar/gvar = rhs (value = rhs)
    HIR_EXPR_BLOCK,     // stmt sequence yielding tail expr
    HIR_EXPR_POW,       // int ** int
    HIR_EXPR_MINMAX,    // scalar min/max
    HIR_EXPR_FIELD,     // *(ptr + offset): array.len (offset=-8) or class scalar field
    HIR_EXPR_OPAQUE,    // Legacy AST node not yet lowered to fine HIR
} HirExprKind;

typedef struct HirExpr HirExpr;
struct HirExpr {
    HirExprKind kind;
    Type* type;
    Token* tok;

    // Payload fields organized cleanly without mutation flags
    union {
        long num;
        struct {
            int offset;
            int param_idx; // -1 if local, 0..5 if param
            bool is_rw_param;
        } lvar;
        struct {
            const char* name;
            int len;
        } gvar;
        struct {
            BinOp op;
            HirExpr* lhs;
            HirExpr* rhs;
        } binop;
        struct {
            UnaryOp op;
            HirExpr* operand;
        } unary;
        struct {
            HirExpr* cond;
            HirExpr* then_e;
            HirExpr* else_e;
        } cond;
        struct {
            Function* callee;
            const char* name;
            int name_len;
            HirExpr** args;
            int nargs;
            bool is_builtin;
            int builtin_id;
        } call;
        struct {
            bool is_global;
            int offset;
            const char* gname;
            int glen;
            HirExpr* base; // non-NULL for field store (*(base + offset) = rhs)
            HirExpr* rhs;
        } assign;
        struct {
            HirExpr* base;
            int offset;
        } field;
        struct {
            struct HirStmt* stmts;
            HirExpr* tail;
        } block;
        struct {
            HirExpr* base;
            HirExpr* exp;
        } pow;
        struct {
            bool is_min;
            HirExpr** args;
            int nargs;
        } minmax;
        struct {
            Node* node;
        } opaque;
    } as;
};

typedef enum {
    HIR_STMT_EXPR,
    HIR_STMT_RETURN,
    HIR_STMT_IF,
    HIR_STMT_WHILE,
    HIR_STMT_BREAK,
    HIR_STMT_CONTINUE,
    HIR_STMT_BLOCK,
    HIR_STMT_OPAQUE,
} HirStmtKind;

typedef struct HirStmt HirStmt;
struct HirStmt {
    HirStmtKind kind;
    HirStmt* next;
    Token* tok;

    union {
        HirExpr* expr; // HIR_STMT_EXPR, HIR_STMT_RETURN (nullable)
        struct {
            HirExpr* cond;
            HirStmt* then_body;
            HirStmt* else_body;
        } if_s;
        struct {
            HirExpr* cond;
            HirStmt* body;
            HirStmt* step; // C 形式 for の update（無ければ NULL）。continue は step へ戻る
        } while_s;
        int exit_depth; // HIR_STMT_BREAK, HIR_STMT_CONTINUE
        HirStmt* block; // HIR_STMT_BLOCK
        Node* opaque;   // HIR_STMT_OPAQUE
    } as;
};

typedef struct HirParam HirParam;
struct HirParam {
    int offset;
    Type* type;
    int borrow; // BORROW_NONE / BORROW_RO / BORROW_RW
};

typedef struct HirFunc HirFunc;
struct HirFunc {
    HirFunc* next;
    Function* origin;       // Source AST Function*
    const char* name;
    int name_len;
    bool is_method;
    bool is_entry;          // main / __spell_init / __spell_prelude_init
    int nparams;
    HirParam params[MAX_PARAMS];
    Type* return_type;
    HirStmt* body;

    // Analysis summary computed during lowering
    bool has_opaque;        // Contains AST nodes not yet lowered to fine HIR
    bool has_drop;          // Has drop_vars / gen_flags / inline_locals / captures
    bool has_rw_param;      // Has BORROW_RW parameter
    bool has_gvar;          // Touches global variables
    bool mir_eligible;      // Can be lowered completely to SSA MIR & LIR
    int local_count;
    int local_offsets[256];
};

typedef struct HirProgram HirProgram;
struct HirProgram {
    CompileContext* ctx;
    HirFunc* funcs;
    int func_count;
};

HirProgram* hir_lower_program(CompileContext* ctx, Function* prog);
bool hir_verify(HirProgram* prog, FILE* err_out);
void hir_dump(HirProgram* prog, FILE* out);

#endif
