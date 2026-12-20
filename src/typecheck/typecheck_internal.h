#include "spell.h"

// typecheck.c
extern Function* functions;
Type* fn_param(Function* fn, int i);
bool sig_equal(Function* a, Function* b);
void error_at_token(Token* tok, char* fmt, ...);

// parse.c（typecheck の書き換えで数値ノードを作るために使う）
Node* create_number_node(long num);

// types.c
bool type_equals(Type* a, Type* b);
bool type_strict_equals(Type* a, Type* b);
char* type_text(Type* type);
void record_global_type(Node* node, Type* type);
Type* subst_type(Type* t, Class* tmpl, Type* targs[]);
bool type_has_unknown(Type* t);
Type* type_default_unknown(Type* t);
Type* adopt_type(Type* anno, Type* rhs);

// generics.c
Class* class_of(Type* t);
Class* instantiate(Class* tmpl, Type* targs[], int targ_count);
void unify_type(Type* pat, Type* arg, Class* tmpl, Type* gtargs[]);

// typecheck.c（memo 合成と共有する検査の道具）
Function* find_callable_arity(Class* klass, char* name, int len, int nparams);
Node* make_zero_value_factory(Node* node, Type* elem);
void tc_collect_synthesized_defs(Function* wrapper);

// memo.c（実装本体の検査は呼び出し側で行ってから合成する）
void memo_transform(Function* prog);
Function* memo_pending_impl(Function* wrapper);
void memo_synthesize(Function* wrapper);

// range_proof.c
void aff_const(AffForm* f, long c);
bool aff_form_of_expr(Node* e, AffForm* out);
void range_proof_analysis(Function* prog);
bool is_extern_name(char* name, int len);

// range_proof.c
bool const_index_len(Node* e, long* out);
bool index_outside(long index, long len);
void warn_index(Node* access, Node* index, long value, long len,
                       const long* iteration);

// typecheck.c
Node* place_root(Node* e);
void error_node(Node* node, char* fmt, ...);
bool is_str_type(Type* t);
bool can_print_int_directly(Function* conversion);
bool fn_body_checked(Function* fn);
bool tok_in_src(Token* tok);

typedef void (*ScopeNodeFn)(Node* node, void* ctx);

typedef struct RetList RetList;
struct RetList {
    Node* ret;
    RetList* next;
};

typedef struct IntSet IntSet;
bool global_is_tainted(char* name, int len);

// typecheck.c
bool tuple_inline_eligible(Type* t);
Function* find_callable(Class* klass, char* name, int len);
bool is_borrow_global(char* name, int len);
bool is_borrow_local(Function* fn, int offset);
int array_depth(Type* t);
bool expr_stable_tuple_addr(Node* e);
void walk_scope_nodes(Node* root, ScopeNodeFn fn, void* ctx);
bool seq_falls_through(Node* node);

// drop.c
void drop_analysis(Function* prog);
bool call_addr_escapes(Node* call, int idx);
bool addr_owner(Node* addr, int* off, char** gname, int* glen);
IntSet** taint_slots_of(Function* fn);
bool iset_has(IntSet* s, int v);
void owned_collect_returns(Node* e, RetList** out);
bool gen_is_generation_expr(Node* e);

// drop.c
bool temp_is_producer(Node* e);

// generation.c
void gen_analysis(Function* prog);
