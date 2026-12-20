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
