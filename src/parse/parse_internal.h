#include "spell.h"

// symtab.c
// head を先頭とする名前表から、隠されていない最も新しい同名の束縛を探す
LVar* sym_find(LVar* head, const char* name, int len);
// 名前表の途中の要素を外す前に、索引を捨てる
void sym_reset(LVar* head);

// parse.c
bool consume(char* symbol);
bool consume_keyword(Keyword keyword);
void expect(char* symbol);
Token* consume_ident();
Node* reserve_string(Token* source, Token* chars);
Node* reserve_fixed_string(Token* tok, const char* text, int len, bool synthetic_array_tok);
// 固定文字列のリテラルノード（typecheck からも使う）
Node* make_fixed_str_literal(Token* tok, const char* text, int len);
Node* create_ident_node(Token* tok);
Node* bind_target_node(Node* node);
bool target_is_unbound(Node* node);
Node* bind_assign_target(Node* node);
void keep_global_of_address(Node* place);
bool target_is_outer(Node* node);
LVar* find_block_var(Token* tok);
Node* declare_var(Token* tok, LVar* current);
Node* declare_input_var(Token* tok);
long expect_number();
Node* create_binary_operation_node(BinOp kind, Node* left_child, Node* right_child);
void register_array(int array_len);
void register_any();
// ループ分解の対象（parse.c）。内包表記（expr.c）と共有する
Token* scan_loop_target_list(Token* t);
Node* parse_loop_targets();
void collect_loop_target_leaves(Node* t, Node*** arr, int* n, int* cap);
Node* reserve_loop_unpack(Node* targets, int hidden_offset, Token* tok);
LVar* register_lvar(Token* tok);
void note_top_all_locals();
// トップレベル文の解析中かどうか（parse.c）。内包表記の解析では
// ループ変数をグローバルにしないため一時的に落とす
extern bool is_top_level;

// expr.c
Node* expr_list_item(void);
Node* expr();
Node* stmt_expr(void);
bool const_int_value(Node* node, long* out);
// 整数リテラル1つを読む。それ以外なら何も読まず false
bool consume_int_literal(long* val);
// 解析中のクラスの型パラメータの番号（なければ -1）
int tparam_index(Token* tok);
Node* parse_input_target();
bool input_target_is_count_form();
Node* parse_input_count(Token** name_out);
Node* parse_input_count_brackets();
Type* parse_type();
Type* parse_return_type();
// 式の括弧・角括弧の入れ子深さ。0 の場所では改行をまたいで式を
// 継続しない。parse.c の if/while 条件括弧からも増減する
extern int expr_depth;
extern int comp_filter_depth;
// for の頭の式を読んでいる間は真。その間、型注釈の `:` は
// suite の `:` と競合するため、「型 = 」と続く場合だけ注釈にする
extern bool suppress_anno;

// `=>:` スイート本体ラムダを許可する文脈。代入右辺・return・文末尾
// （SUITE_CTX_STMT）と、呼び出し引数（SUITE_CTX_CALL_ARG。print / debug
// の引数を含む）で書ける。配列・タプル・Dict・括弧式・添字などの直下
// （SUITE_CTX_NONE）では書けない（その中にある呼び出しの引数なら可）
typedef enum {
    SUITE_CTX_NONE = 0,
    SUITE_CTX_STMT,
    SUITE_CTX_CALL_ARG,
} SuiteLambdaCtx;
extern int suite_lambda_ctx;
// if / while / for / match の頭の式を読んでいる間は真（`=>:` を禁止する）
extern bool in_header_expr;

// 式文脈（括弧の深さ・抑制フラグ）の保存・復元（expr.c）。
// expr_ctx_enter_stmt は現在の状態を saved へ控えて、文の先頭と同じ
// 状態にする。expr_ctx_restore で元へ戻す
typedef struct {
    int depth;
    int comp_filter_depth;
    bool multi;
    bool anno;
    bool placeholder;
    Token* bar;
    int suite;
    bool header;
} ExprCtx;
void expr_ctx_save(ExprCtx* saved);
void expr_ctx_enter_stmt(ExprCtx* saved);
void expr_ctx_restore(const ExprCtx* saved);

// parse.c（ラムダ）
Node* parse_fat_lambda(Token* kw);
bool lambda_fat_arrow_ahead();
Node* parse_fat_lambda_body_expr();
Token* scan_return_type_tok(Token* t);
bool ident_is_value_call(Token* tok);
bool ident_is_bound(Token* tok);
