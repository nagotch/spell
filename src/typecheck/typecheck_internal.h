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
void record_global_type(Node* node, Type* type);
Type* subst_type(Type* t, Class* tmpl, Type* targs[]);
bool type_has_unknown(Type* t);
Type* type_default_unknown(Type* t);
Type* adopt_type(Type* anno, Type* rhs);

// generics.c
Class* class_of(Type* t);
Class* instantiate(Class* tmpl, Type* targs[], int targ_count);
void unify_type(Type* pat, Type* arg, Class* tmpl, Type* gtargs[]);

// 本体を複製する。中のラムダも複製し、lambdas の末尾へ足すための
// 連鎖として返す
Node* clone_function_body(Node* body, Function** lambdas);

// 注釈なし引数を持つ、呼び出しごとに実体化する関数か
bool fn_is_template(const Function* fn);

// memo.c（実装本体の検査は呼び出し側で行ってから合成する）
void memo_transform(Function* prog);
Function* memo_pending_impl(Function* wrapper);
Function* memo_cached_impl(const Function* wrapper);
void memo_synthesize(Function* wrapper);

// value_auto.c（value class の定型メソッド自動生成）
void auto_value_class_methods(Class* klass);
void auto_value_class_methods_all(void);

// typecheck.c
// 検査中の関数のフレームスロットの型。記録の無いスロットは NULL
Type* tc_slot_type(int slot);
void tc_set_slot_type(int slot, Type* type);
void tc_mark_assigned_target(Node* target);
extern Function* current_fn;
extern Type* expected_type;
extern int tc_loop_depth;

bool is_extern_name(char* name, int len);
void error_node(Node* node, char* fmt, ...);

// 診断の修正案の組み立て（typecheck/fixes.c）。直後に出す診断へ付く
// 外の変数 root を書き換える関数 fn の先頭に `rw` 宣言を足す
void fix_suggest_rw(Function* fn, Node* root);
// 無印の引数 root の要素を書き換える: 仮引数を `rw` にする案と、手元のコピーを取る案
void fix_suggest_param_write(Function* fn, Node* root);
// 綴りの違う名前 node を name に置き換える
void fix_suggest_name(Node* node, const char* name, int len);
bool is_str_type(Type* t);
bool can_print_int_directly(Function* conversion);
bool fn_body_checked(Function* fn);
void rw_drop_analysis(Function* prog);
bool rw_value_class_slot(Function* fn, int off, Type* type);
// 上書き先の根の部分値が外へ出ないと分かれば、旧値を解放できる代入
typedef struct IsolatedStore IsolatedStore;
struct IsolatedStore {
    Node* assign;
    Node* root;
    IsolatedStore* next;
};
// fn の本体を索引化し、解放できる代入に drop_old を付ける
void gen_mark_isolated_stores(Function* fn, const IsolatedStore* stores);
bool tok_in_src(Token* tok);
bool tuple_inline_eligible(Type* t);
Function* find_callable(Class* klass, char* name, int len);
bool expr_stable_tuple_addr(Node* e);
bool seq_falls_through(Node* node);
Type* bool_type();
Node* boolify(Node* expr, Type* t);
void check_assign_type(Node* lhs, Type* expected, Type* rhs);
Type* check_member_typed(Node* node, Type* obj, Type* expected);
Type* check_node(Node* node);
Type* elem_value_type(Type* elem);
int exit_depth_of(Node* node);
Node* iter_slot_node(Node* for_node);
Node* make_mcall(Node* receiver, Class* klass, Function* fn, const char* name, int len);
void reject_void_value(Node* node, Type* t);
Node* tc_slot_assign(int off, Node* value, Type* type, Token* tok);
Node* tc_slot_node(int off, Type* type, Token* tok);
int tc_temp_slot();
bool rangesum_contains(Type* t);
Node* rangesum_disable_wrap(Node* expr, Type* desc, bool addr_form);
Node* make_tcopy_node(Node* expr, Type* t);
int alloc_tuple_temp(Type* t);
Capture* find_current_capture(int offset);
Function* find_callable_arity(Class* klass, char* name, int len, int nparams);
Node* make_zero_value_factory(Node* node, Type* elem);
void tc_collect_synthesized_defs(Function* wrapper);

// range_proof.c
void aff_const(AffForm* f, long c);
bool aff_form_of_expr(Node* e, AffForm* out);
void range_proof_analysis(Function* prog);
bool const_index_len(Node* e, long* out);
bool index_outside(long index, long len);
void warn_index(Node* access, Node* index, long value, long len,
                       const long* iteration);

// multiassign.c
Type* check_multiassign(Node* node);
bool multi_snapshot_type(Type* type);
bool is_discard_target(Node* t);

// loops.c
Type* check_comprehension(Node* node, Type* expected);
Type* check_for(Node* node);
Node* str_chars_member(Node* var, Token* tok);
bool is_assignable_place(Node* node);
Node* make_capture_assign(int offset, Node* value);
Node* dup_place(Node* place, Node* left, Node* right);
Node* place_via_slots_off(int base_off, Node* place);
Node* make_copy_str_call(Node* arg, Type* str_type, Function* copy_fn);
Node* make_str_builtin_call(SpellBuiltin id, const char* name, Node* args, Type* type);
Node* make_str_own_call(Node* place, Type* str_type);

// borrow.c
Node* place_root(Node* e);
Node* unmarked_param_root(Function* fn, Node* place);
void record_borrow_slot_source(Function* fn, int offset, Node* source);
void record_borrow_source(Function* fn, Node* var, Node* source);
Node* next_borrow_source(Function* fn, Node* var, void** it);
void reject_unmarked_write(Function* fn, Node* place, Node* at);
bool is_borrow_global(char* name, int len);
void mark_slot(SlotSet* slots, int offset);
bool slot_marked(const SlotSet* slots, int offset);
void check_outer_writes(Function* fn);
void report_frozen_writeback(Node* assign, Node* source);
bool is_frozen_source(Function* fn, Node* source);
bool is_borrow_local(Function* fn, int offset);
void mark_borrow_locals(Function* fn, bool* bad, int max_slots);
int array_depth(Type* t);
Node* bind_copy(Node* expr, Type* t);
void mark_borrow_global(char* name, int len);
void mark_borrow_local(Function* fn, int offset);
int place_borrow_kind(Node* place);
void reset_borrow_vars(void);
bool expr_is_fresh(Node* expr);
void keep_place_tuple_box(Node* place);
void apply_borrow_args(Node* call, Function* callee, int first);
bool is_place_expr(Node* e);
void apply_borrow_arg(Node** argp, Function* callee, int pi, Node* call);
void bind_copy_in_place(Node* e, Type* t);
int var_borrow_kind(Node* var);

// drop.c
typedef struct IntSet IntSet;
struct IntSet {
    int v;
    IntSet* next;
    int count;     // この要素以降の要素数
    PtrMap* index; // 要素が多い一覧の索引。先頭の要素が持つものが有効
};

bool global_is_tainted(char* name, int len);
// ケース終了時のグローバル解放の可否を確定する（drop 解析の終わりに呼ぶ）
void case_reset_finalize(void);
// 所有権・借用最適化パイプラインの標準パス
void run_implicit_borrow_pass(Function* prog);
void run_lastuse_move_pass(Function* prog);
void drop_analysis(Function* prog);
void property_analysis(Function* prog);
// 利用者の比較・ハッシュのメソッドが self を変えないかを調べておく
void key_method_analysis(Function* prog);
// prelude が読み取り専用の値に呼んでよい、self を変えない比較・ハッシュのメソッドか
bool is_read_only_key_method(const Function* fn);
IntSet** taint_slots_of(Function* fn);
bool iset_has(IntSet* s, int v);
bool temp_is_producer(Node* e);
// 受け手が所有一時値のときに、その場の書き換えへ置き換えられる配列メソッド
typedef struct {
    const char* name;     // 元のメソッド（新しい配列を返す）
    const char* inplace;  // 受け手を書き換えるメソッド（戻り値なし）
} ArrayReuse;
const ArrayReuse* array_reuse_method(Function* fn, Type* elem);
void iset_add(IntSet** s, int v);
void iset_free(IntSet* s);

// escape.c
typedef struct RetList RetList;
struct RetList {
    Node* ret;
    RetList* next;
};

bool call_addr_escapes(Node* call, int idx);
bool addr_owner(Node* addr, int* off, char** gname, int* glen);
void owned_collect_returns(Node* e, RetList** out);
bool gen_is_generation_expr(Node* e);
Node* addr_source(Node* e);
bool param_copies(Type* pt);
bool call_copies_value_arg(Node* call, int idx);
Type* call_param_type(Node* call, int idx);
void compute_summaries(Function* prog);
uint64_t implicit_ro_str_params(const Function* fn);
void borrow_array_params_pass(Function* prog);

// effect.c
void effect_analysis(Function* prog);
void finish_iteration_capture(Node* block, Node* capture, bool snapshot);
bool effect_expr_writes(Function* fn, Node* e);
bool effect_fn_writes_nothing(Function* fn);
bool effect_lambda_writes_captures(Function* lambda);
bool effect_value_stable(Function* fn, Node* node, int offset, bool allow_def);

// generation.c
void gen_analysis(Function* prog);

// aggregate.c
bool comp_fusion_disabled(void);
void fuse_array_chains(Function* fn);
Type* comp_fusion_try_len(Node* node, Node* block);
Type* comp_fusion_try_mcall(Node* node, Node* block, Type* obj);
Type* sum_zero_wrap(Node* node, Type* obj);

// place.c（書き込み先の規則）
typedef enum {
    // 代入・複合代入の対象。末端の添え字は `__setitem__` が受ける
    PLACE_STORE,
    // chmin・交換・メソッドの受け手など、末端も場所にする
    PLACE_VIEW,
    // rw 引数。末端のクラス添え字は読み出して呼び出し後に書き戻す
    // （呼び先が入れ物を再配置しても古いアドレスを持たせない）
    PLACE_BORROW,
} PlaceUse;

typedef struct {
    Node* pre;
    Node** pre_tail;
    Node* post;
    DropVar* drops;
} Lowering;

bool place_needs_lowering(Node* target, PlaceUse use);
void place_init(Lowering* lw);
Node* place_lower(Node* target, PlaceUse use, Lowering* lw);
Node* place_dup(Node* n);
Node* place_hoist(Lowering* lw, Node* expr, Type* expected, bool own);
Type* place_finish(Node* node, Lowering* lw, Node* body);
Type* checked_return_type(Function* fn);
// 配列を書き換える受け手の下ろし方
typedef enum {
    RECV_KEEP,         // そのまま
    RECV_CLASS_INDEX,  // クラスの添え字をまたぐ。引数を退避してから場所を取る
    RECV_MOVABLE,      // 引数の評価で場所が動きうる。同上
    RECV_KEYS,         // append で添え字だけ先に退避する
} RecvLowering;
RecvLowering place_receiver_lowering(Node* recv, const char* name, int len, const Node* args);
void place_hoist_keys(Lowering* lw, Node* place, const Node* later);
bool place_keys_may_call(const Node* n);
bool args_may_call(const Node* args);
Type* place_peek_type(Node* n);
bool place_value_like(Type* t);

// input.c: 型に従う入力
Type* check_input(Node* node, Type* expected);
void reject_default_int_input(Node* node);
