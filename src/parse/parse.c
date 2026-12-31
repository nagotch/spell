#include "spell.h"
#include "parse_internal.h"

LVar* locals = NULL;
LVar* globals = NULL;
CaseResetVar* case_reset_vars = NULL;

void case_reset_add(char* name, int len) {
    for (CaseResetVar* v = case_reset_vars; v; v = v->next) {
        if (v->len == len && !memcmp(v->name, name, len)) {
            return;
        }
    }
    CaseResetVar* v = calloc(1, sizeof(CaseResetVar));
    v->name = name;
    v->len = len;
    v->next = case_reset_vars;
    case_reset_vars = v;
}
static Class* classes;
static bool token_is_char(Token* t, char c);
static Node* cond_expr();
bool is_top_level = false;

// トップレベル関数の名前表。関数参照（関数名を値として使う）の解決に使う。
// クラス表と同じく program() をまたいで残る（prelude の関数も対象になる）
static StrMap func_names;

static void register_func_name(char* name, int len) {
    str_map_put(&func_names, name, len, name);
}

static bool is_func_name(char* name, int len) {
    return str_map_get(&func_names, name, len) != NULL;
}

// ラムダ解析中の文脈。外側のスコープは、ラムダへ入った時点の locals 先頭への
// スナップショットでたどる（ローカルは先頭追加のみで、既存ノードのリンクは
// 変わらないため、凍結として扱える）。値は凍結せず、実行時にラムダ式を
// 評価した時点でコピーされる
typedef struct LambdaParse LambdaParse;
struct LambdaParse {
    Capture* captures;
    int ncaptures;
    LVar* outer_locals;
    LambdaParse* outer;
    Function* func;
};
static LambdaParse* lambda_stack;

// 解析済みラムダの Function。program() の最後に関数チェーンへ足す
static Function* pending_lambdas;

// ---- `rw` 宣言と関数の文脈 ----
// 解析中の def / ラムダごとの文脈。NULL はトップレベル文
typedef struct FnCtx FnCtx;
struct FnCtx {
    RwName* rw_globals;
    bool is_lambda;    // `=>` / プレースホルダ（`rw` は書けない）
    LVar* self;        // ローカル def の自己参照用の束縛
    FnCtx* outer;
};
static FnCtx* fn_ctx;
// 次の文が関数本体の先頭か（`rw` を書ける位置）
static bool rw_head;
// 利用者コードの関数から参照したグローバル名と、ファイル直下で代入した名前。
// どの関数も使わないトップレベル変数を main のローカルにするのと、
// `rw` の名前の検査に使う。件数が増える名前の集合は、並び（list）を
// 索引（index）で引く
typedef struct {
    RwName* list;
    StrMap index;
} NameSet;
static NameSet names_used_by_funcs;
static NameSet names_declared_top;
static RwName* rw_pending;
// prelude のグローバル。prelude の関数が使うので、利用者が代入しても格下げしない
static NameSet prelude_globals;

static RwName* name_find(RwName* list, const char* name, int len) {
    for (RwName* n = list; n; n = n->next) {
        if (n->len == len && !memcmp(n->name, name, len)) {
            return n;
        }
    }
    return NULL;
}

static void name_add(RwName** list, Token* tok) {
    if (name_find(*list, tok->str, tok->len)) {
        return;
    }
    RwName* n = calloc(1, sizeof(RwName));
    n->name = tok->str;
    n->len = tok->len;
    n->tok = tok;
    n->next = *list;
    *list = n;
}

static bool set_has(const NameSet* set, const char* name, int len) {
    return str_map_get(&set->index, name, len) != NULL;
}

static void set_add(NameSet* set, Token* tok) {
    if (set_has(set, tok->str, tok->len)) {
        return;
    }
    RwName* n = calloc(1, sizeof(RwName));
    n->name = tok->str;
    n->len = tok->len;
    n->tok = tok;
    n->next = set->list;
    set->list = n;
    str_map_put(&set->index, n->name, n->len, n);
}

static void set_clear(NameSet* set) {
    while (set->list) {
        RwName* name = set->list;
        set->list = name->next;
        free(name);
    }
    str_map_free(&set->index);
}

static void fn_ctx_push(bool is_lambda) {
    FnCtx* c = calloc(1, sizeof(FnCtx));
    c->is_lambda = is_lambda;
    c->outer = fn_ctx;
    fn_ctx = c;
}

static bool rw_global_declared(Token* tok) {
    return fn_ctx && name_find(fn_ctx->rw_globals, tok->str, tok->len);
}

static void note_top_decl(Node* node) {
    if (spell_loading_prelude && node->tok) {
        set_add(&prelude_globals, node->tok);
    } else if (node->tok) {
        node->gvar_decl = true;
        set_add(&names_declared_top, node->tok);
    }
}

// 関数の外で、まだ束縛していない名前を読んだ位置。後のトップレベルの
// 代入がその名前のグローバルを束縛したら、定義前参照になる
typedef struct UnboundRead UnboundRead;
struct UnboundRead {
    Token* tok;
    UnboundRead* next;
};
static UnboundRead* unbound_reads;

static void note_unbound_read(Token* tok) {
    if (fn_ctx || spell_loading_prelude) {
        return;
    }
    UnboundRead* r = calloc(1, sizeof(UnboundRead));
    r->tok = tok;
    r->next = unbound_reads;
    unbound_reads = r;
}

// `tok` は局所変数の代入先で、読み取りではなかった
static void drop_unbound_read(Token* tok) {
    for (UnboundRead** link = &unbound_reads; *link; link = &(*link)->next) {
        if ((*link)->tok == tok) {
            UnboundRead* r = *link;
            *link = r->next;
            free(r);
            return;
        }
    }
}

static LVar* find_gvar(Token* tok);

// グローバル `tok` への代入。関数の中の代入は定義の順序に関わらない
static void note_global_bind(Token* tok) {
    if (fn_ctx) {
        return;
    }
    LVar* gvar = find_gvar(tok);
    if (gvar) {
        gvar->global_bound = true;
    }
    // 代入先のトークンは読み取りではない（`a, a = ...` の2つ目など）
    tok->global_bound_by = NULL;
    for (UnboundRead** link = &unbound_reads; *link;) {
        UnboundRead* r = *link;
        if (r->tok->len == tok->len && !memcmp(r->tok->str, tok->str, tok->len)) {
            if (r->tok != tok) {
                r->tok->global_bound_by = tok;
            }
            *link = r->next;
            free(r);
        } else {
            link = &r->next;
        }
    }
}

static void note_global_use(Token* tok) {
    if (fn_ctx && !spell_loading_prelude) {
        set_add(&names_used_by_funcs, tok);
    }
}

// 外側スコープを内側から順に探し、名前の在り処を返す。
// level は「そのラムダが直接取り込む」階層、lvar はローカルとして、
// cap は外側ラムダの捕捉として見つけた場合に設定される
typedef struct CaptureHit CaptureHit;
struct CaptureHit {
    LambdaParse* level;
    LVar* lvar;
    Capture* cap;
};

static bool find_outer(Token* tok, CaptureHit* hit) {
    for (LambdaParse* level = lambda_stack; level; level = level->outer) {
        LVar* v = sym_find(level->outer_locals, tok->str, tok->len);
        if (v) {
            hit->level = level;
            hit->lvar = v;
            hit->cap = NULL;
            return true;
        }
        if (level->outer) {
            for (Capture* c = level->outer->captures; c; c = c->next) {
                if (c->len == tok->len && !memcmp(c->name, tok->str, tok->len)) {
                    hit->level = level;
                    hit->lvar = NULL;
                    hit->cap = c;
                    return true;
                }
            }
        }
    }
    return false;
}

// ラムダ文脈 lp に捕捉を追加する（同名が既にあればそれを返す）
static Capture* add_capture(LambdaParse* lp, char* name, int len, int src_offset, bool src_is_env, Capture* src_cap) {
    for (Capture* c = lp->captures; c; c = c->next) {
        if (c->len == len && !memcmp(c->name, name, len)) {
            return c;
        }
    }
    Capture* c = calloc(1, sizeof(Capture));
    c->name = name;
    c->len = len;
    c->src_offset = src_offset;
    c->src_is_env = src_is_env;
    c->src_cap = src_cap;
    c->env_offset = layout_capture_offset(lp->ncaptures);
    c->env_byte_offset = c->env_offset;
    c->restricted = src_cap && src_cap->restricted;
    lp->ncaptures++;
    c->next = lp->captures;
    lp->captures = c;
    return c;
}

// 使う箇所を1つ増やす。内側の捕捉は捕まえ元の捕捉も使う
static void capture_retain(Capture* c) {
    if (c->refs++ == 0 && c->src_cap) {
        capture_retain(c->src_cap);
    }
}

static void capture_release(Capture* c) {
    if (--c->refs == 0 && c->src_cap) {
        capture_release(c->src_cap);
    }
}

// 名前が外側スコープで見つかれば、見つけた階層から現在のラムダまで
// 各ラムダへ捕捉を積みながら鎖をつなぎ、現在のラムダの捕捉を返す
static Capture* resolve_capture(Token* tok) {
    CaptureHit hit;
    if (!find_outer(tok, &hit)) {
        return NULL;
    }
    Capture* cap;
    if (hit.lvar) {
        hit.lvar->referenced = true;
        cap = add_capture(hit.level, tok->str, tok->len, hit.lvar->offset, false, NULL);
        cap->restricted = hit.lvar->restricted;
    } else {
        cap = add_capture(hit.level, tok->str, tok->len, hit.cap->env_offset, true, hit.cap);
    }
    LambdaParse* chain[64];
    int n = 0;
    for (LambdaParse* p = lambda_stack; p != hit.level; p = p->outer) {
        if (n >= 64) {
            error_at(token_start(tok), token_end(tok), "ラムダの入れ子が深すぎます（64段まで）");
        }
        chain[n++] = p;
    }
    for (int i = n - 1; i >= 0; i--) {
        cap = add_capture(chain[i], tok->str, tok->len, cap->env_offset, true, cap);
    }
    capture_retain(cap);
    return cap;
}

static LVar* find_lvar(Token* tok);
static LVar* find_gvar(Token* tok);

// 名前が現在のスコープで束縛済みか（ローカル・捕捉可能な外側の変数・
// グローバル・関数名のいずれかに解決されるか）。`x -> 式` の振り分けに
// 使う: 束縛済みなら矢印演算子、未束縛ならラムダの引数名。
// 束縛の構造はパーサの名前表がそのまま型検査の使うものなので、
// 振り分けはここで決めてよい（型による push/pop/比較の解決は typecheck）
bool ident_is_bound(Token* tok) {
    if (ident_is_value_call(tok)) {
        return true;
    }
    return is_func_name(tok->str, tok->len);
}

// 識別子＋`(` を、名前呼び出しではなく値経由の呼び出しに振り分けるかの判定。
// 識別子そのものの解決（create_ident_node）と同じく、変数が関数名・クラス名
// より優先される: 変数（ローカル・捕捉可能な外側の変数・グローバル）に
// 解決されれば値経由の呼び出しにする
bool ident_is_value_call(Token* tok) {
    CaptureHit hit;
    if (find_lvar(tok) || find_outer(tok, &hit)) {
        return true;
    }
    return find_gvar(tok) != NULL;
}

bool consume(char* symbol) {
    int len = strlen(symbol);
    if (token->kind == TK_SYMBOL && token->len == len && !memcmp(symbol, token->str, token->len)) {
        token = token->next;
        return true;
    }
    return false;
}

Token* consume_ident() {
    if (token->kind == TK_IDENT) {
        Token* pre_token = token;
        token = token->next;
        return pre_token;
    }
    return NULL;
}

bool consume_keyword(Keyword keyword) {
    if (token->kind == TK_KEYWORD && token->keyword == keyword) {
        token = token->next;
        return true;
    }
    return false;
}

void expect(char* symbol) {
    if (!consume(symbol)) {
        char* actual = token_text(token);
        if (actual) {
            error_at(token_start(token), token_end(token), "`%s`が必要ですが、%sが見つかりました", symbol, actual);
        } else {
            error_at(token_start(token), token_end(token), "`%s`が必要ですが、ファイルの末尾に達しました", symbol);
        }
    }
}

long expect_number() {
    if (token->kind == TK_NUM) {
        long num = token->val;
        token = token->next;
        return num;
    }
    char* actual = token_text(token);
    if (actual) {
        error_at(token_start(token), token_end(token), "数値が必要ですが、%sが見つかりました", actual);
    } else {
        error_at(token_start(token), token_end(token), "数値が必要ですが、ファイルの末尾に達しました");
    }
    return 0;
}

static bool at_eof() {
    if (token->kind == TK_EOF) {
        return true;
    }
    return false;
}

Node* create_node(NodeKind kind) {
    Node* node = calloc(1, sizeof(Node));
    node->kind = kind;
    return node;
}

Node* create_binary_operation_node(BinOp kind, Node* left_child, Node* right_child) {
    Node* new_node_ptr = create_node(ND_BINOP);
    new_node_ptr->op.binop = kind;
    new_node_ptr->left_child = left_child;
    new_node_ptr->right_child = right_child;
    return new_node_ptr;
}

Node* create_number_node(long num) {
    Node* num_node_ptr = create_node(ND_NUM);
    num_node_ptr->val = num;
    return num_node_ptr;
}

// トップレベル文の解析中に確保されたスタック量の最大値。
// 合成関数（__spell_init / main）のフレーム確保に使う
static int top_max_offset = 0;

// TESTCASE / @@ セクションの状態（本体は合成関数 __spell_testcase に
// なり、専用のフレームを持つ）。tc_exec_seen は、マーカーより前に
// 実行文が現れたか（マーカーは実行文より前にだけ置ける）
static bool tc_active = false;
static bool tc_exec_seen = false;
static Node tc_body_head;
static Node* tc_body_cur = NULL;
static int tc_body_hw = 0;
static Token* tc_marker_tok = NULL;

static void note_top_used(int offset, int array_len) {
    // ケース本体のフレームは tc_body_hw で追う（main のフレームではない）
    if (is_top_level && !tc_active) {
        int used = layout_frame_offset_after(offset, array_len);
        if (top_max_offset < used) {
            top_max_offset = used;
        }
    }
}

// ---- ブロックスコープ ----
// 変数のスコープをブロック単位にする。ブロックの解析に入るときに
// locals の先頭を控え（scope_begin）、出るときに復元する
// （scope_end_collect）。復元された変数は名前解決から消えるが、
// スロットのオフセットは関数の中で再利用しない: locals_hw
// （これまでに使った終端オフセットの最大値）より小さいオフセットは
// 割り当て直す。オフセットが一意なため、型検査の local_types や
// 定義収集（オフセットで照合する）がスコープを意識せずに済む
static int locals_hw = 0;

typedef struct ScopeMark ScopeMark;
struct ScopeMark {
    LVar* head;
    ScopeMark* next;
};
static ScopeMark* scope_marks = NULL;

static void scope_reset() {
    locals_hw = 0;
    while (scope_marks) {
        ScopeMark* m = scope_marks;
        scope_marks = m->next;
        free(m);
    }
}

// ブロックの解析に入る（ファイル直下の文も含む）
static void scope_begin() {
    ScopeMark* m = calloc(1, sizeof(ScopeMark));
    m->head = locals;
    m->next = scope_marks;
    scope_marks = m;
}

// ブロックの解析を終え、そのブロックで登録された名前付き変数を
// 集めて返す。locals はブロックへ入る前の先頭へ戻る
static ScopeVar* scope_end_collect() {
    if (!scope_marks) {
        return NULL;
    }
    ScopeMark* m = scope_marks;
    scope_marks = m->next;
    LVar* mark = m->head;
    free(m);
    ScopeVar* list = NULL;
    LVar* v = locals;
    int guard = 0;
    while (v && v != mark && guard++ < 100000) {
        if (v->name && !v->hidden) {
            ScopeVar* sv = calloc(1, sizeof(ScopeVar));
            sv->name = v->name;
            sv->len = v->len;
            sv->offset = v->offset;
            sv->next = list;
            list = sv;
        }
        v = v->next;
    }
    locals = mark;
    return list;
}

void register_any() {
    LVar* lvar = calloc(1, sizeof(LVar));
    lvar->offset = locals ? layout_frame_offset_after(locals->offset, locals->array_len + 1) : layout_frame_slot_offset(1);
    if (lvar->offset < locals_hw) {
        lvar->offset = locals_hw;
    }
    if (locals_hw < layout_next_frame_offset(lvar->offset)) {
        locals_hw = layout_next_frame_offset(lvar->offset);
    }
    lvar->next = locals;
    locals = lvar;
    note_top_used(lvar->offset, 0);
}

LVar* register_lvar(Token* tok) {
    register_any();
    locals->name = tok->str;
    locals->len = tok->len;
    return locals;
}

// トップレベル文の解析で is_top_level を落とした区間（内包表記の
// 解析中）に登録されたスロットは note_top_used を通らない。
// その区間が終わった後に locals 全体をフレーム使用量へ反映し直す
void note_top_all_locals() {
    if (!is_top_level) {
        return;
    }
    // スロットは後の束縛ほど後ろに取るので、先頭の終端が使用量になる
    if (locals) {
        note_top_used(locals->offset, locals->array_len);
    }
}

static void register_gvar(Token* tok) {
    LVar* gvar = calloc(1, sizeof(LVar));
    gvar->next = globals;
    globals = gvar;
    globals->name = tok->str;
    globals->len = tok->len;
}

void register_array(int array_len) {
    register_any();
    // フレーム上のリテラルは、要素と長さに加えて容量（cap）の置き場所も
    // 1スロット余分に取る（ブロックは [cap][len][要素...]）
    locals->array_len = array_len + 1;
    if (locals_hw < layout_frame_offset_after(locals->offset, array_len + 2)) {
        locals_hw = layout_frame_offset_after(locals->offset, array_len + 2);
    }
    note_top_used(locals->offset, array_len + 1);
}

static bool at_file_scope(void) {
    return is_top_level && !scope_marks;
}

static Node* var_node(NodeKind kind, Token* tok, int offset) {
    Node* node = create_node(kind);
    node->name = tok->str;
    node->len = tok->len;
    node->offset = offset;
    node->tok = tok;
    return node;
}

static Node* fresh_var_node(Token* tok) {
    return var_node(ND_LVAR, tok, register_lvar(tok)->offset);
}

LVar* find_block_var(Token* tok) {
    LVar* mark = scope_marks ? scope_marks->head : NULL;
    LVar* v = find_lvar(tok);
    // mark 以前の束縛はブロックの外のもの
    if (!v || (mark && v->depth <= mark->depth) || v->implicit_read) {
        return NULL;
    }
    return v;
}

Node* declare_var(Token* tok, LVar* current) {
    // 引数名への `:=` は引数の付け替えでなく、手元の新しい変数を作る
    if (current && current->is_param) {
        current = NULL;
    }
    if (at_file_scope()) {
        if (!find_gvar(tok)) {
            register_gvar(tok);
        }
        Node* node = var_node(ND_GVAR, tok, 0);
        note_top_decl(node);
        note_global_bind(tok);
        return node;
    }
    drop_unbound_read(tok);
    return current ? var_node(ND_LVAR, tok, current->offset) : fresh_var_node(tok);
}

Node* declare_input_var(Token* tok) {
    LVar* current = find_block_var(tok);
    if (!current && rw_global_declared(tok)) {
        return var_node(ND_GVAR, tok, 0);
    }
    if (!at_file_scope() && !current) {
        LVar* outer = find_lvar(tok);
        CaptureHit hit;
        if ((outer && !outer->implicit_read) || find_outer(tok, &hit)) {
            error_input_shadow(tok);
        }
    }
    Node* target = declare_var(tok, current);
    // 後方にあるグローバルも含め、型検査の定義収集後に照合する。
    target->input_decl = target->kind == ND_LVAR && !current;
    // 外の同名変数を隠す入力は型検査で止めるため、その名前はグローバルのままにする
    if (target->input_decl && !spell_loading_prelude) {
        set_add(&names_used_by_funcs, tok);
    }
    return target;
}

extern Function* parsing_func;
Function* parsing_func = NULL;

// 解析中の関数またはクラスの型パラメータなら、その番号を返す（なければ -1）
int tparam_index(Token* tok) {
    for (int i = 0; parsing_func && i < parsing_func->tparam_count && i < MAX_TPARAMS; i++) {
        if (parsing_func->tparam_lens[i] == tok->len && !memcmp(tok->str, parsing_func->tparams[i], tok->len)) {
            return i;
        }
    }
    for (int i = 0; parsing_klass && i < parsing_klass->tparam_count && i < MAX_TPARAMS; i++) {
        if (parsing_klass->tparam_lens[i] == tok->len && !memcmp(tok->str, parsing_klass->tparams[i], tok->len)) {
            return i;
        }
    }
    return -1;
}

// `rw` を持つ関数値の名前は、直後で呼び出すときだけ使える
static bool call_follows(Token* tok) {
    return token == tok->next && token->kind == TK_SYMBOL && token->len == 1
        && token->str[0] == '(' && token->line == tok->line;
}

static void error_restricted_value(Token* tok) {
    error_at(token_start(tok), token_end(tok),
        "`%.*s`は外の変数を`rw`で借りる関数なので、呼び出し以外には使えません（返す・保存する・引数に渡す・ラムダから呼ぶことはできません）",
        tok->len, tok->str);
}

Node* create_ident_node(Token* tok) {
    LVar* lvar = find_lvar(tok);
    if (lvar) {
        lvar->referenced = true;
        if (lvar->implicit_read && !lvar->early_tok && lvar->implicit_tok != tok) {
            lvar->early_tok = tok;
        }
        if (lvar->implicit_read) {
            note_unbound_read(tok);
        }
        if (!call_follows(tok)) {
            if (lvar->restricted) {
                error_restricted_value(tok);
            }
            if (fn_ctx && fn_ctx->self == lvar) {
                lvar->value_tok = tok;
            }
        }
        return var_node(ND_LVAR, tok, lvar->offset);
    }
    if (rw_global_declared(tok)) {
        return var_node(ND_GVAR, tok, 0);
    }
    Capture* cap = resolve_capture(tok);
    if (cap) {
        if (cap->restricted && !call_follows(tok)) {
            error_restricted_value(tok);
        }
        return var_node(ND_CAPVAR, tok, cap->env_offset);
    }
    int tparam = tparam_index(tok);
    if (tparam >= 0 && parsing_klass->tparam_is_num[tparam]) {
        return var_node(ND_TPARAM, tok, 0);
    }
    if (!find_gvar(tok)) {
        if (is_func_name(tok->str, tok->len)) {
            return var_node(ND_FUNCREF, tok, 0);
        }
        if (!at_file_scope()) {
            // 後方で代入するグローバルの読み取りかもしれない
            note_global_use(tok);
            Node* node = fresh_var_node(tok);
            locals->implicit_read = true;
            locals->implicit_tok = tok;
            note_unbound_read(tok);
            return node;
        }
        register_gvar(tok);
    }
    if (!find_gvar(tok)->global_bound) {
        note_unbound_read(tok);
    }
    note_global_use(tok);
    return var_node(ND_GVAR, tok, 0);
}

void reject_tparam_target(Node* node) {
    if (node->kind == ND_TPARAM) {
        error_at(token_start(node->tok), token_end(node->tok), "数値の型パラメータ`%.*s`には代入できません", node->len, node->name);
    }
}

// 代入先がまだどこでも束縛していない名前（仮のスロット）か
bool target_is_unbound(Node* node) {
    if (node->kind == ND_GVAR && node->tok && !fn_ctx) {
        LVar* gvar = find_gvar(node->tok);
        return gvar && !gvar->global_bound;
    }
    if (node->kind != ND_LVAR || !node->tok) {
        return false;
    }
    LVar* var = find_lvar(node->tok);
    return var && var->implicit_read && var->offset == node->offset;
}

static bool is_implicit_slot(int offset) {
    for (LVar* v = locals; v && v->offset >= offset; v = v->next) {
        if (v->offset == offset) {
            return v->implicit_read;
        }
    }
    return false;
}

// 関数名・未束縛プレースホルダと同じ名前への代入は変数の初回束縛として扱う。
Node* bind_target_node(Node* node) {
    reject_tparam_target(node);
    if (node->kind == ND_GVAR && node->tok) {
        note_global_bind(node->tok);
    }
    if ((node->kind == ND_FUNCREF || node->kind == ND_PLACEHOLDER) && node->tok) {
        return declare_var(node->tok, NULL);
    }
    if (node->kind == ND_LVAR && node->tok) {
        drop_unbound_read(node->tok);
        LVar* var = find_lvar(node->tok);
        if (var && var->implicit_read && var->early_tok) {
            // 束縛より前に読まれている。仮のスロットは定義を持たない
            // まま残して型検査に未定義として報告させ、代入先は新しい
            // 変数にする
            var->implicit_tok->bound_by = node->tok;
            var->early_tok->bound_by = node->tok;
            return fresh_var_node(node->tok);
        }
        if (var && var->offset == node->offset) {
            var->implicit_read = false;
        } else if (var && !var->implicit_read && is_implicit_slot(node->offset)) {
            // `a, a = ...` のように、同じ文で先に束縛し直した変数へ書く
            return var_node(ND_LVAR, node->tok, var->offset);
        }
    }
    return node;
}

static void expect_stmt_end(const char* subject);

// アドレスを取る変数は、main のローカルに格下げしない
// （グローバルのタプルは `&` の指す先がローカルと異なる）
void keep_global_of_address(Node* place) {
    while (place && (place->kind == ND_INDEX || place->kind == ND_MEMBER)) {
        place = place->left_child;
    }
    if (place && place->kind == ND_GVAR && place->tok && !spell_loading_prelude) {
        set_add(&names_used_by_funcs, place->tok);
    }
}

// `=` の代入先が、`rw` で借りていない外の変数に解決されたか。
// その場合は右辺を読んでから、手元の新しい変数を作る
bool target_is_outer(Node* node) {
    if (!fn_ctx || !node->tok) {
        return false;
    }
    if (node->kind == ND_GVAR) {
        Token name = *node->tok;
        return !rw_global_declared(&name);
    }
    if (node->kind == ND_CAPVAR) {
        for (Capture* c = lambda_stack ? lambda_stack->captures : NULL; c; c = c->next) {
            if (c->env_offset == node->offset) {
                return !c->by_ref;
            }
        }
    }
    return false;
}

Node* bind_assign_target(Node* node) {
    if (!target_is_outer(node)) {
        Node* target = bind_target_node(node);
        if (target->kind == ND_GVAR && at_file_scope()) {
            note_top_decl(target);
        }
        return target;
    }
    if (node->kind == ND_CAPVAR) {
        for (Capture* c = lambda_stack->captures; c; c = c->next) {
            if (c->env_offset == node->offset) {
                capture_release(c);
                break;
            }
        }
    }
    // 同じ名前をこの文の右辺などで先に束縛していれば、そこへ書く
    LVar* current = find_block_var(node->tok);
    return current ? var_node(ND_LVAR, node->tok, current->offset) : fresh_var_node(node->tok);
}

// 関数本体の先頭の `rw 名前, ...`
static Node* parse_rw_decl(void) {
    Token* kw = token;
    token = token->next;
    if (!fn_ctx || fn_ctx->is_lambda) {
        error_at(token_start(kw), token_end(kw), "`rw`はラムダには書けません（`def`の本体の先頭に書いてください）");
    }
    if (kw->prev && kw->prev->line == kw->line && token_is_char(kw->prev, ':')) {
        error_at(token_start(kw), token_end(kw), "`rw`を使う関数の本体は、`:`の次の行から書いてください");
    }
    do {
        Token* name = consume_ident();
        if (!name) {
            error_at(token_start(token), token_end(token), "`rw`の後には変数名が必要です");
        }
        if (find_lvar(name)) {
            error_at(token_start(name), token_end(name), "`%.*s`はこの関数の引数か変数なので、`rw`で借りられません", name->len, name->str);
        }
        if (rw_global_declared(name)) {
            error_at(token_start(name), token_end(name), "`%.*s`は`rw`で2回指定されています", name->len, name->str);
        }
        CaptureHit hit;
        if (find_outer(name, &hit)) {
            if (hit.level != lambda_stack || (hit.cap && !hit.cap->by_ref)) {
                error_at(token_start(name), token_end(name), "`%.*s`を内側の関数で`rw`にするには、間の関数でも先頭で`rw %.*s`と宣言してください", name->len, name->str, name->len, name->str);
            }
            if (hit.lvar ? hit.lvar->restricted : hit.cap->restricted) {
                error_restricted_value(name);
            }
            Capture* cap = resolve_capture(name);
            if (cap->by_ref) {
                error_at(token_start(name), token_end(name), "`%.*s`は`rw`で2回指定されています", name->len, name->str);
            }
            cap->by_ref = true;
            if (fn_ctx->self) {
                fn_ctx->self->restricted = true;
            }
        } else {
            if (!find_gvar(name)) {
                if (is_func_name(name->str, name->len)) {
                    error_at(token_start(name), token_end(name), "`%.*s`は関数名なので、`rw`で借りられません", name->len, name->str);
                }
                register_gvar(name);
            }
            note_global_use(name);
            if (!spell_loading_prelude) {
                name_add(&rw_pending, name);
            }
            name_add(&fn_ctx->rw_globals, name);
        }
    } while (consume(","));
    expect_stmt_end("`rw`の宣言");
    rw_head = true;
    Node* node = create_node(ND_BLOCK);
    node->tok = kw;
    return node;
}

// 文字列リテラルの共有レジストリ: 同じバイト列の
// リテラルは、評価のたびに作り直さず、プログラム開始時に用意
// した共有 str インスタンスを使い回す。ID は1始まりで、codegen
// が ID 順に静的な実体を出す
typedef struct StrLit StrLit;
struct StrLit {
    char* bytes;
    int len;
    StrLit* next;
};
static StrLit* str_lits_head;
static StrLit* str_lits_tail;
static int str_lit_count;

int register_str_lit(char* bytes, int len) {
    int id = 1;
    for (StrLit* l = str_lits_head; l; l = l->next, id++) {
        if (l->len == len && (len == 0 || !memcmp(l->bytes, bytes, len))) {
            return id;
        }
    }
    StrLit* l = calloc(1, sizeof(StrLit));
    l->bytes = malloc(len > 0 ? len : 1);
    if (len > 0) {
        memcpy(l->bytes, bytes, len);
    }
    l->len = len;
    if (str_lits_tail) {
        str_lits_tail->next = l;
    } else {
        str_lits_head = l;
    }
    str_lits_tail = l;
    str_lit_count++;
    return str_lit_count;
}

int str_lit_total() {
    return str_lit_count;
}

void str_lit_get(int id, char** bytes, int* len) {
    StrLit* l = str_lits_head;
    for (int i = 1; i < id && l; i++) {
        l = l->next;
    }
    *bytes = l ? l->bytes : NULL;
    *len = l ? l->len : 0;
}

// 共有 ID とフレーム上の領域は従来と同じ順に確保する。
Node* reserve_string(Token* source, Token* chars) {
    register_array(chars->len);
    Node* node = create_node(ND_STRLIT);
    node->tok = source;
    node->offset = locals->offset;
    node->lit_id = register_str_lit(chars->str, chars->len);
    node->literal_tok = chars;
    return node;
}

static bool marker_end_follows(Token* marker, Token* next);
static Node* stmt_block();
static Node* local_def(Token* kw);
static bool legacy_memo_ahead(void);
static const char* legacy_memo_form(void);
static void reject_stmt_attrs(void);
static Node* stmt_return(Token* kw);
static Node* stmt_if(Token* kw);
static Node* stmt_while(Token* kw);
static Node* stmt_for(Token* kw);
static Node* make_for_iter(Token* var, Node* init, Token* kw);
static Node* make_for_count(Node* count, Token* kw);
// ループ分解。対象リストの先読み・読み取り・分解代入文の
// 合成は内包表記（expr.c）と共有するため parse_internal.h にも宣言する
static bool loop_unpack_ahead(bool at_form);
static Node* make_for_unpack(Node* targets, Node* init, Token* kw);
static Node* stmt_branch(Token* hdr);
static Node* suite_body(Token* hdr);
static Node* suite_body_ex(Token* hdr, const char* dedent_msg);
static Node* suite_body_after_colon(Token* hdr, Token* colon, const char* dedent_msg);
// 呼び出し引数の中の `=>:` 本体を読んでいる入れ子の数（診断の案内用）
static int call_arg_lambda_depth = 0;
static Node* header_expr();
static Node* parallel_header_expr();
static Node* cond_expr();

// 1行形 `=>:` スイート本体が末尾の `;` を消費済みである印
static bool suite_lambda_ended = false;

// 文（やフィールド）の終わり。`;` があれば消費する。なければ、次の
// トークンが改行の後か、`}` か、ファイル末尾でなければならない
// （`;` は省略できるが、その場合は改行が区切りになる）
static void expect_stmt_end(const char* subject) {
    if (suite_lambda_ended) {
        suite_lambda_ended = false;
        if (token->prev && token->prev->kind == TK_SYMBOL && token->prev->len == 1 && token->prev->str[0] == ';') {
            return;
        }
    }
    if (consume(";")) {
        return;
    }
    if (token->kind == TK_EOF
            || (token->kind == TK_SYMBOL && token->len == 1 && token->str[0] == '}')) {
        return;
    }
    if (token->prev && token->line > token->prev->line) {
        return;
    }
    char* actual = token_text(token);
    if (actual && call_arg_lambda_depth > 0 && token_is_char(token, ')')) {
        error_at(token_start(token), token_end(token),
            "%sの終わりには`;`か改行が必要ですが、`)`が見つかりました（呼び出し引数の中の`=>:`の本体は、閉じる`)`を次の行に書いてください）", subject);
    }
    if (actual) {
        error_at(token_start(token), token_end(token), "%sの終わりには`;`か改行が必要ですが、%sが見つかりました", subject, actual);
    } else {
        error_at(token_start(token), token_end(token), "%sの終わりには`;`か改行が必要ですが、ファイルの末尾に達しました", subject);
    }
}

Node* reserve_fixed_string(Token* tok, const char* text, int len, bool synthetic_array_tok) {
    Token* chars = calloc(1, sizeof(Token));
    chars->kind = TK_STR;
    chars->str = (char*)text;
    chars->len = len;
    chars->line = tok->line;
    chars->line_start = tok->line_start;
    Node* node = reserve_string(tok, chars);
    // 空の入力雛形だけは元の合成トークンが配列側に付く。
    node->val = synthetic_array_tok;
    return node;
}

Node* make_fixed_str_literal(Token* tok, const char* text, int len) {
    return desugar_string(reserve_fixed_string(tok, text, len, false));
}

// そのトークンから式が始められるか。`<<` の複数値形で、
// 1つの値を読み終えた後に「同じ行の次の値が続くか」の判定に使う。
// 文のキーワード（return / if / else 等）は式を始められないため、
// そちらに当たった場合は従来どおり文終端のエラーになる
static bool expr_can_start(Token* t) {
    if (t->kind == TK_NUM || t->kind == TK_STR || t->kind == TK_FSTR || t->kind == TK_IDENT) {
        return true;
    }
    if (t->kind == TK_KEYWORD) {
        // 式の先頭に来られるキーワードは fn（ラムダ）、in 系
        // （入力式）、not（単項）だけ
        return t->keyword == KW_FN || t->keyword == KW_IN || t->keyword == KW_IN_STR
            || t->keyword == KW_IN_LINE || t->keyword == KW_NOT;
    }
    if (t->kind == TK_SYMBOL) {
        if (t->len == 2) {
            // `**` は単項の二重参照外しとして式の先頭に来られる
            return !memcmp(t->str, "**", 2);
        }
        if (t->len == 1) {
            // `(` は括弧式、`[` は配列リテラル、他は単項演算子
            char c = t->str[0];
            return c == '(' || c == '[' || c == '+' || c == '-' || c == '*' || c == '&' || c == '!';
        }
    }
    return false;
}

// 呼び出しの括弧は通常の式として読む。添え字や二項演算にもなる
// 記号は、put が束縛済みか記号と隣接していれば通常の式を優先する。
static void reject_old_put(Token* start) {
    if (start->kind != TK_IDENT || start->len != 3 || memcmp(start->str, "put", 3)) {
        return;
    }
    Token* arg = start->next;
    if (arg->line != start->line) {
        return;
    }
    Token* in = arg;
    if (arg->kind == TK_KEYWORD && arg->keyword == KW_NOT
            && arg->next->line == arg->line) {
        in = arg->next;
    }
    if (in->kind == TK_KEYWORD && in->keyword == KW_IN
            && expr_can_start(in->next) && ident_is_bound(start)) {
        return;
    }
    if (arg->kind == TK_SYMBOL) {
        if (arg->len == 1 && arg->str[0] == '(') {
            return;
        }
        if ((arg->len == 1 && strchr("[+-*&", arg->str[0]))
                || (arg->len == 2 && !memcmp(arg->str, "**", 2))) {
            if (arg->str == start->str + start->len || ident_is_bound(start)) {
                return;
            }
        }
    }
    bool extra_prefix = arg->kind == TK_SYMBOL && arg->len == 1
        && (arg->str[0] == '~' || arg->str[0] == '{');
    if (expr_can_start(arg) || extra_prefix) {
        error_at(token_start(start), token_end(start),
                 "旧形式の`put`文は廃止されました。`print(...)`に書き換えてください");
    }
}

// そのトークンが print のオプション（`名前=式`）の開始か。
// 識別子の直後に単独の `=` が続く並びだけが対象（`==` は含まない）。
// `<<` の継続パースと print の引数リスト（expr.c）で判定を揃える
static bool print_option_ahead(Token* t) {
    return t->kind == TK_IDENT && t->next && t->next->kind == TK_SYMBOL
        && t->next->len == 1 && t->next->str[0] == '=';
}

// 雛形の各配列に必要なフレーム領域を確保する。
static Node* reserve_input_placeholder(Token* name, int mode, int depth) {
    if (depth == 0) {
        if (mode == 1) {
            return reserve_fixed_string(name, "", 0, true);
        }
        Node* zero = create_number_node(0);
        zero->tok = name;
        return zero;
    }
    Node* inner = reserve_input_placeholder(name, mode, depth - 1);
    register_array(1);
    Node* lit = create_node(ND_ARRAY);
    lit->array_len = 1;
    lit->offset = locals->offset;
    lit->tok = name;
    lit->body = inner;
    return lit;
}

static Node* parse_count_input(Token* start, int mode, Token* name, bool minus) {
    Node* counts = name ? parse_input_count_brackets() : parse_input_count(&name);
    int depth = 0;
    for (Node* c = counts; c; c = c->next) {
        depth++;
    }
    InputDim* dims = calloc(depth, sizeof(InputDim));
    for (int i = 0; i < depth; i++) {
        register_any();
        dims[i].count_offset = locals->offset;
    }
    for (int i = 0; i < depth; i++) {
        register_any();
        dims[i].iter_offset = locals->offset;
        register_any();
        dims[i].index_offset = locals->offset;
    }
    dims[0].placeholder = reserve_input_placeholder(name, mode, depth);
    Node* target = declare_input_var(name);
    Node* read = create_ident_node(name);
    for (int i = depth - 1; i > 0; i--) {
        dims[i].placeholder = reserve_input_placeholder(name, mode, depth - i);
    }

    Node* node = create_node(ND_INPUT_COUNT);
    node->tok = start;
    node->val = mode;
    node->left_child = target;
    node->right_child = read;
    node->args = counts;
    node->array_len = depth;
    node->input_dims = dims;
    node->input_minus = minus;
    if (minus) {
        for (int i = 0; i < depth; i++) {
            register_any();
            dims[i].dec_iter_offset = locals->offset;
            register_any();
            dims[i].dec_index_offset = locals->offset;
        }
        register_any();
        node->offset = locals->offset;
        register_any();
    }
    return node;
}

// 入力文の対象が入力修飾子 `-` 付きの名前（`a-`）かどうかを、現在の
// トークン位置から判定する（消費はしない）。対象の位置で名前の直後
// に来る `-` は、従来は二項演算の対象式として読まれて代入先エラーに
// なるだけだったため、この形を修飾子に充てても既存の意味と衝突しない
static bool input_target_has_minus() {
    if (token->kind != TK_IDENT) {
        return false;
    }
    Token* next = token->next;
    return next && next->kind == TK_SYMBOL && next->len == 1 && next->str[0] == '-';
}

static bool constraint_token(Token* tok, TokenKind kind, const char* spelling) {
    return tok && tok->kind == kind && tok->len == (int)strlen(spelling)
        && !memcmp(tok->str, spelling, tok->len);
}

static void constraint_error(Token* tok) {
    error_at(token_start(tok), token_end(tok), "制約には整数の比較、論理積、all を指定してください");
}

// `where` remains an input target unless followed by its parenthesized suffix.
static bool input_where_ahead(void) {
    return constraint_token(token, TK_IDENT, "where") && token->prev
        && token->prev->line == token->line
        && token->prev->str + token->prev->len < token->str
        && constraint_token(token->next, TK_SYMBOL, "(");
}

static Node* constraint_len(Node* array, Token* tok) {
    Node* len = create_node(ND_LEN);
    len->left_child = array;
    len->tok = tok;
    return len;
}

static Node* constraint_atom(Token* binder, bool grouped) {
    Token* start = token;
    bool negative = consume("-");
    if (token->kind == TK_NUM && (grouped || token->line == start->line)) {
        Node* number = create_number_node(negative ? (long)(0UL - (unsigned long)token->val) : token->val);
        number->tok = start;
        token = token->next;
        return number;
    }
    Token* name = negative ? NULL : consume_ident();
    if (!name) {
        constraint_error(start);
    }
    bool element = binder && name->len == binder->len
        && !memcmp(name->str, binder->str, name->len);
    Node* value = element ? create_node(ND_CONSTRAINT_VALUE) : create_ident_node(name);
    value->tok = name;
    return value;
}

static Node* constraint_operand(Token* binder, bool grouped) {
    Node* value = constraint_atom(binder, grouped);
    if (value->kind == ND_NUM || value->kind == ND_CONSTRAINT_VALUE
            || (!grouped && token->line != value->tok->line)) {
        return value;
    }
    Token* bracket = token;
    if (consume("[")) {
        Node* read = create_node(ND_INDEX);
        read->tok = bracket;
        read->constraint_index = true;
        read->left_child = value;
        read->right_child = constraint_atom(binder, true);
        expect("]");
        return read;
    }
    if (consume(".")) {
        if (!constraint_token(token, TK_IDENT, "len")) {
            constraint_error(token);
        }
        token = token->next;
        return constraint_len(value, value->tok);
    }
    return value;
}

static bool constraint_comparison(BinOp* op, bool* reverse, bool grouped) {
    if (!grouped && token->line != token->prev->line) {
        return false;
    }
    *reverse = false;
    if (consume("<")) { *op = OP_LT; }
    else if (consume("<=")) { *op = OP_LE; }
    else if (consume(">")) { *op = OP_LT; *reverse = true; }
    else if (consume(">=")) { *op = OP_LE; *reverse = true; }
    else if (consume("==")) { *op = OP_EQ; }
    else if (consume("!=")) { *op = OP_NE; }
    else { return false; }
    return true;
}

static Node* constraint_read_value(Node* value, int element_offset) {
    if (value->kind == ND_CONSTRAINT_VALUE && element_offset) {
        Node* ref = create_node(ND_LVAR);
        ref->offset = element_offset;
        return ref;
    }
    Node* copy = create_node(value->kind);
    *copy = *value;
    copy->next = NULL;
    if (value->kind == ND_LEN || value->kind == ND_INDEX) {
        copy->left_child = constraint_read_value(value->left_child, element_offset);
    }
    if (value->kind == ND_INDEX) {
        copy->right_child = constraint_read_value(value->right_child, element_offset);
    }
    return copy;
}

static Node* constraint_slot(int offset) {
    Node* ref = create_node(ND_LVAR);
    ref->offset = offset;
    return ref;
}

static Node* constraint_assign(int offset, Node* value) {
    Node* assign = create_node(ND_ASSIGN);
    assign->left_child = constraint_slot(offset);
    assign->right_child = value;
    return assign;
}

static Node* constraint_debug(Node* clause, Token* first, Token* last) {
    Node* block = create_node(ND_BLOCK);
    block->constraint_debug = true;
    Node** tail = &block->body;
    int index = 0, element = 0;
    if (clause->left_child) {
        register_any();
        index = locals->offset;
        register_any();
        element = locals->offset;
        *tail = constraint_assign(index, create_number_node(0));
        Node* loop = create_node(ND_WHILE);
        (*tail)->next = loop;
        loop->cond = create_binary_operation_node(OP_LT, constraint_slot(index),
            constraint_len(constraint_read_value(clause->left_child, 0), first));
        loop->then = create_node(ND_BLOCK);
        Node* read = create_node(ND_INDEX);
        read->left_child = constraint_read_value(clause->left_child, 0);
        read->right_child = constraint_slot(index);
        read->idx_trusted = true;
        loop->then->body = constraint_assign(element, read);
        tail = &loop->then->body->next;
    }

    register_any();
    int lhs = locals->offset;
    register_any();
    int rhs = locals->offset;
    Node* first_cmp = clause->body;
    *tail = constraint_assign(lhs, constraint_read_value(
        first_cmp->val ? first_cmp->right_child : first_cmp->left_child, element));
    tail = &(*tail)->next;
    for (Node* cmp = first_cmp; cmp; cmp = cmp->next) {
        *tail = constraint_assign(rhs, constraint_read_value(
            cmp->val ? cmp->left_child : cmp->right_child, element));
        tail = &(*tail)->next;
        Node* check = create_node(ND_IF);
        check->cond = create_binary_operation_node(cmp->op.binop,
            constraint_slot(cmp->val ? rhs : lhs),
            constraint_slot(cmp->val ? lhs : rhs));
        Node* fail = create_node(ND_FUNCALL);
        fail->tok = first;
        fail->name = "__spell_input_constraint_failed";
        fail->len = strlen(fail->name);
        Node* invert = create_node(ND_UNARY);
        invert->op.unop = OP_NOT;
        invert->left_child = check->cond;
        check->cond = invert;
        check->then = create_node(ND_BLOCK);
        check->then->body = fail;
        Node* stop = create_node(ND_FUNCALL);
        stop->builtin = BUILTIN_EXIT;
        stop->args = create_number_node(1);
        fail->next = stop;
        fail->args = create_number_node(clause->tok->line);
        fail->args->next = reserve_fixed_string(first, first->str,
            last->str + last->len - first->str, false);
        Node* idx = index ? constraint_slot(index) : create_number_node(-1);
        fail->args->next->next = idx;
        idx->next = constraint_slot(lhs);
        idx->next->next = constraint_slot(rhs);
        *tail = check;
        tail = &check->next;
        // Separate comparisons inside all may start a new chain.
        int previous = lhs;
        lhs = rhs;
        rhs = previous;
        if (cmp->next && !cmp->next->constraint_chain_link) {
            Node* next = cmp->next;
            *tail = constraint_assign(lhs, constraint_read_value(
                next->val ? next->right_child : next->left_child, element));
            tail = &(*tail)->next;
        }
    }
    if (index) {
        *tail = constraint_assign(index, create_binary_operation_node(OP_ADD,
            constraint_slot(index), create_number_node(1)));
    }
    return block;
}

static Token* constraint_binder(void) {
    int depth = 0;
    for (Token* t = token; t->kind != TK_EOF; t = t->next) {
        if (constraint_token(t, TK_SYMBOL, "(")) {
            depth++;
        } else if (constraint_token(t, TK_SYMBOL, ")")) {
            if (depth == 0) {
                break;
            }
            depth--;
        } else if (depth == 0 && t->kind == TK_KEYWORD && t->keyword == KW_FOR
                && t->next->kind == TK_IDENT) {
            return t->next;
        }
    }
    constraint_error(token);
    return NULL;
}

static void constraint_terms(Token* start, bool grouped, Token* binder,
                             Node*** clauses, Node*** comparisons) {
    do {
        if (consume("(")) {
            constraint_terms(start, true, binder, clauses, comparisons);
            expect(")");
        } else if (!binder && constraint_token(token, TK_IDENT, "all")
                && constraint_token(token->next, TK_SYMBOL, "(")) {
            Token* first = token;
            token = token->next->next;
            Token* element = constraint_binder();
            Node* clause = create_node(ND_INPUT_CONSTRAINT);
            clause->tok = start;
            Node** pairs = &clause->body;
            constraint_terms(start, true, element, NULL, &pairs);
            if (!consume_keyword(KW_FOR) || consume_ident() != element || !consume_keyword(KW_IN)) {
                constraint_error(token);
            }
            Token* array = consume_ident();
            if (!array) {
                constraint_error(token);
            }
            clause->left_child = create_ident_node(array);
            expect(")");
            **clauses = clause;
            if (spell_debug_mode) {
                clause->next = constraint_debug(clause, first, token->prev);
                clause = clause->next;
            }
            *clauses = &clause->next;
        } else {
            Token* first = token;
            Node* lhs = constraint_operand(binder, grouped);
            BinOp op;
            bool reverse;
            if (!constraint_comparison(&op, &reverse, grouped)) {
                constraint_error(token);
            }
            Node* clause = NULL;
            Node** pairs = comparisons ? *comparisons : NULL;
            if (!binder) {
                clause = create_node(ND_INPUT_CONSTRAINT);
                clause->tok = start;
                pairs = &clause->body;
            }
            bool chain_link = false;
            do {
                Node* rhs = constraint_operand(binder, grouped);
                Node* cmp = create_binary_operation_node(op, reverse ? rhs : lhs, reverse ? lhs : rhs);
                cmp->tok = lhs->tok;
                cmp->val = reverse;
                cmp->constraint_chain_link = chain_link;
                chain_link = true;
                *pairs = cmp;
                pairs = &cmp->next;
                lhs = constraint_read_value(rhs, 0);
            } while (constraint_comparison(&op, &reverse, grouped));
            if (binder) {
                *comparisons = pairs;
            } else {
                **clauses = clause;
                if (spell_debug_mode) {
                    clause->next = constraint_debug(clause, first, token->prev);
                    clause = clause->next;
                }
                *clauses = &clause->next;
            }
        }
    } while ((grouped || token->line == token->prev->line)
             && (consume("&&") || consume_keyword(KW_AND)));
}

static Node* parse_constraint(Token* start, bool wrapped) {
    Node* block = create_node(ND_BLOCK);
    block->tok = start;
    Node** tail = &block->body;
    constraint_terms(start, wrapped, NULL, &tail, NULL);
    if (wrapped) {
        expect(")");
    }
    return block;
}

// 入力文の対象を左から順に解決し、展開は脱糖パスに渡す。
static Node* stmt_input(Token* start, int mode) {
    Node* stmt = create_node(ND_INPUT_STMT);
    stmt->tok = start;
    Node** tail = &stmt->body;
    do {
        Node* item;
        if (input_target_has_minus()) {
            if (mode == 1) {
                Token* minus = token->next;
                error_at(token_start(minus), token_end(minus), "入力修飾子`-`は文字列入力には付けられません");
            }
            Token* name = token;
            Token* after = name->next->next;
            if (after && after->kind == TK_SYMBOL && after->len == 1 && after->str[0] == '[') {
                if (ident_is_bound(name)) {
                    error_at(token_start(name), token_end(name), "入力修飾子`-`の個数形は、新しく作る配列の名前にだけ付けられます");
                }
                consume_ident();
                consume("-");
                item = parse_count_input(start, mode, name, true);
            } else {
                consume_ident();
                consume("-");
                item = create_node(ND_INPUT_TARGET);
                item->left_child = declare_input_var(name);
                item->input_minus = true;
                register_any();
                item->offset = locals->offset;
                register_any();
                item->right_child = create_ident_node(name);
            }
        } else if (input_target_is_count_form()) {
            item = parse_count_input(start, mode, NULL, false);
        } else {
            item = create_node(ND_INPUT_TARGET);
            item->left_child = parse_input_target();
        }
        item->val = mode;
        *tail = item;
        tail = &item->next;
    } while (consume(",")
             || (token->kind == TK_IDENT && token->prev && token->line == token->prev->line
                 && !input_where_ahead()));
    if (input_where_ahead()) {
        token = token->next->next;
        stmt->then = parse_constraint(start, true);
    } else if (token->line == token->prev->line && consume("::")) {
        stmt->then = parse_constraint(start, false);
    }
    expect_stmt_end("文");
    return stmt;
}

// break / continue の深さ: 数字トークンを深さとして
// 読む。1未満はその場でエラーにする（0 は Node の「未設定」と
// 区別できないため、ここで止める）。大きすぎる値は丸める
// （入れ子の上限は型検査が判定する）
static int parse_exit_depth_num(Token* num) {
    if (num->val < 1) {
        error_at(token_start(num), token_end(num), "break / continue の深さは1以上の整数で指定してください");
    }
    return num->val > 65535 ? 65535 : (int)num->val;
}

// 正規形（break N / continue N）: キーワードと同じ行に整数
// リテラルが続けば深さとして読み、無ければ1
static int parse_exit_depth_opt(Token* kw) {
    if (token->kind == TK_NUM && token->line == kw->line) {
        int depth = parse_exit_depth_num(token);
        token = token->next;
        return depth;
    }
    return 1;
}

static int line_indent_of(Token* tok);
static bool token_starts_line(Token* tok);

// 単独の `@` / `|` の次行に字下げがあれば、式ではなく本体の開始とみなす。
static bool indented_branch_ahead(Token* hdr) {
    return token->kind != TK_EOF && token_starts_line(token)
        && !token_is_char(token, '}')
        && line_indent_of(token) > line_indent_of(hdr);
}
static Class* register_class(char* name, int len);

static bool is_enum_decl_start(Token* t) {
    return t && t->kind == TK_IDENT && t->len == 4 && !memcmp(t->str, "enum", 4)
        && t->next && t->next->kind == TK_IDENT;
}

static bool is_match_stmt_start(Token* t) {
    return t && t->kind == TK_IDENT && t->len == 5 && !memcmp(t->str, "match", 5);
}

static bool is_case_tok(Token* t) {
    return t && t->kind == TK_IDENT && t->len == 4 && !memcmp(t->str, "case", 4);
}

static Node* match_stmt(void) {
    Token* kw = token;
    token = token->next; // consume "match"
    int match_indent = line_indent_of(kw);
    bool saved_sup = suppress_anno;
    bool saved_header = in_header_expr;
    suppress_anno = true;
    in_header_expr = true;
    Node* scrut = expr();
    suppress_anno = saved_sup;
    in_header_expr = saved_header;
    Token* colon = token;
    expect(":");
    int body_indent = token->kind != TK_EOF ? line_indent_of(token) : -1;
    if (body_indent <= match_indent) {
        error_at(token_start(colon), token_end(colon), "`match`の本体はインデントして`case`を書いてください");
    }
    Node* mnode = create_node(ND_MATCH);
    mnode->tok = kw;
    mnode->cond = scrut;
    register_any();
    mnode->offset = locals->offset;

    Node arm_head = {};
    Node* arm_cur = &arm_head;
    while (token->kind != TK_EOF && is_case_tok(token) && line_indent_of(token) == body_indent) {
        Token* case_tok = token;
        token = token->next; // consume "case"
        Token* vtok = consume_ident();
        if (!vtok) {
            error_at(token_start(token), token_end(token), "`case`の後にバリアント名または`_`が必要です");
        }
        Node* arm = create_node(ND_IF);
        arm->tok = case_tok;
        arm->name = vtok->str;
        arm->len = vtok->len;

        scope_begin();
        Node bind_head = {};
        Node* bind_cur = &bind_head;
        int nbinds = 0;
        if (consume("(")) {
            if (!consume(")")) {
                do {
                    Token* btok = consume_ident();
                    if (!btok) {
                        error_at(token_start(token), token_end(token), "パターン束縛変数名が必要です");
                    }
                    LVar* lv = register_lvar(btok);
                    Node* bvar = var_node(ND_LVAR, btok, lv->offset);
                    bind_cur->next = bvar;
                    bind_cur = bvar;
                    nbinds++;
                } while (consume(","));
                expect(")");
            }
        }
        arm->args = bind_head.next;
        arm->array_len = nbinds;
        if (token->kind == TK_SYMBOL && token->len == 1 && token->str[0] == ':') {
            arm->then = suite_body(case_tok);
        } else {
            expect(":");
            arm->then = NULL;
        }
        arm->scope_vars = scope_end_collect();
        arm_cur->next = arm;
        arm_cur = arm;
    }
    mnode->body = arm_head.next;
    return mnode;
}

static void parse_tparams(Class* klass);

static void enum_decl(void) {
    Token* kw = token;
    token = token->next; // consume "enum"
    Token* tok = consume_ident();
    if (!tok) {
        error_at(token_start(token), token_end(token), "enum 名が必要です");
    }
    Class* klass = register_class(tok->str, tok->len);
    if (klass->declared) {
        error_at(token_start(tok), token_end(tok), "型`%.*s`は既に定義されています", tok->len, tok->str);
    }
    klass->declared = true;
    klass->is_enum = true;
    klass->decl_tok = tok;
    if (consume("<")) {
        parse_tparams(klass);
    }
    parsing_klass = klass;
    expect(":");
    consume("|");
    EnumVariant head = {};
    EnumVariant* cur = &head;
    int tag = 0;
    do {
        Token* vtok = consume_ident();
        if (!vtok) {
            error_at(token_start(token), token_end(token), "enum バリアント名が必要です");
        }
        EnumVariant* v = calloc(1, sizeof(EnumVariant));
        v->name = vtok->str;
        v->len = vtok->len;
        v->tag = tag++;
        if (consume("(")) {
            if (!consume(")")) {
                do {
                    if (v->npayload >= MAX_PARAMS) {
                        error_at(token_start(vtok), token_end(vtok), "enum バリアントのフィールドは%d個までです", MAX_PARAMS);
                    }
                    v->payload_types[v->npayload++] = parse_type();
                } while (consume(","));
                expect(")");
            }
        }
        cur->next = v;
        cur = v;
    } while (consume("|"));
    klass->variants = head.next;
    parsing_klass = NULL;
    // 字下げした次の行に名前が続くのは、変種を改行で区切った形
    if (token->kind == TK_IDENT && token_starts_line(token)
            && line_indent_of(token) > line_indent_of(kw)) {
        error_at(token_start(token), token_end(token), "変種は`|`で区切ります");
    }
    consume(";");
}

static Node* stmt() {
    Token* start = token;
    // 空文（余分な `;`）は読み飛ばす。1つ以上読み飛ばした直後が
    // ブロックの閉じ `}` なら空文として扱う（`}` は呼び出し側の
    // ループが消費する）。それ以外の止まり方は通常の解析に任せて
    // エラーにする（リスト文脈で消費せずに戻ると無限ループに
    // なるため。また `;` が無いのに文が無い場合まで許すと、
    // 以前はエラーだった `if (1) }` のような形を受け付けてしまう）
    bool skipped_semi = false;
    while (consume(";")) {
        skipped_semi = true;
    }
    if (skipped_semi && !at_file_scope()
            && token->kind == TK_SYMBOL && token->len == 1 && token->str[0] == '}') {
        Node* node = create_node(ND_BLOCK);
        node->tok = start;
        return node;
    }
    bool head = rw_head;
    rw_head = false;
    if (token->kind == TK_IDENT && token->len == 2 && !memcmp(token->str, "rw", 2)
            && token->next->kind == TK_IDENT && token->next->line == token->line) {
        if (!head) {
            error_at(token_start(token), token_end(token), "`rw`は関数本体の先頭にだけ書けます");
        }
        return parse_rw_decl();
    }
    if (token->kind == TK_IDENT && token->len == 4 && !memcmp(token->str, "pass", 4)
            && (!token->next || token->next->kind == TK_EOF || token->next->line > token->line
                || token_is_char(token->next, ';') || token_is_char(token->next, '}'))) {
        Token* ptok = token;
        token = token->next;
        if (token_is_char(token, ';')) {
            token = token->next;
        }
        Node* empty = create_node(ND_BLOCK);
        empty->tok = ptok;
        return empty;
    }
    if (token->kind == TK_KEYWORD && token->keyword == KW_DEF) {
        Token* kw = token;
        token = token->next;
        return local_def(kw);
    }
    if (is_match_stmt_start(token) && token->next && token->next->kind != TK_SYMBOL) {
        return match_stmt();
    }
    if (legacy_memo_ahead()) {
        error_at(token_start(token), token_end(token),
            "`%s`は廃止されました。`#[memo]`はトップレベルの関数にだけ付けられます",
            legacy_memo_form());
    }
    if (token->kind == TK_SYMBOL && token->len == 2 && !memcmp(token->str, "#[", 2)) {
        reject_stmt_attrs();
    }
    if (consume("{")) {
        return stmt_block();
    } else if (consume_keyword(KW_RETURN)) {
        return stmt_return(start);
    } else if (consume("<-")) {
        // 文頭の `<-` は return の糖衣。`<` と `-` で
        // 「値を呼び出し側へ送り返す」矢印。矢印形そのもの
        // （`a <- x` の append／pop）は必ず左辺を持つ式なので、
        // 文の先頭に `<-` が来る形は従来は構文エラーであり、
        // 既存のプログラムの意味は変わらない。値の有無の判定
        // （行末の `<-` は値なし）まで含めて stmt_return に寄せる
        return stmt_return(start);
    } else if (consume_keyword(KW_IF)) {
        return stmt_if(start);
    } else if (consume("?")) {
        // 文頭の `?` は if の糖衣。条件・ブロック・elif /
        // else の連鎖まで通常の if 文と同一（stmt_if をそのまま使う）。
        // `?` が使えるのは文の頭だけで、式の中では定義しない
        return stmt_if(start);
    } else if (consume_keyword(KW_WHILE)) {
        return stmt_while(start);
    } else if (consume_keyword(KW_FOR)) {
        return stmt_for(start);
    } else if (token->kind == TK_SYMBOL && token->len == 1 && token->str[0] == '!'
               && token->next->kind == TK_SYMBOL && token->next->len == 1 && token->next->str[0] == '!'
               && (token->next->next->kind == TK_EOF
                   || (token->next->next->kind == TK_SYMBOL && token->next->next->len == 1
                       && (token->next->next->str[0] == ';' || token->next->next->str[0] == '}'))
                   || token->next->next->line > token->next->line)) {
        // `!!` の直後が文の終わり（`;`・改行・`}`・ファイル末尾）なら
        // exit() の糖衣。exit() 呼び出しと全く同じノードを
        // 作るため、同名の利用者定義があればそちらが優先される扱いまで
        // 含めて exit() と等価になる。`!!式` は not の二重適用の式文
        // として従来どおり扱う（直後が文の終わりでないため、ここには
        // 入らない）
        consume("!");
        consume("!");
        consume(";");
        Node* node = create_node(ND_EXIT_SUGAR);
        node->tok = start;
        return node;
    } else if (token->kind == TK_SYMBOL && token->len == 1 && token->str[0] == '!'
               && token->next->kind == TK_NUM && token->next->str == token->str + 1) {
        // `!N` は break N の糖衣。数字が記号に隣接して
        // いる場合だけ深さとして読む。`! 2`（空白あり）は従来どおり
        // 単項 `!` の式文として扱い、この分岐には入らない
        consume("!");
        Node* node = create_node(ND_BREAK);
        node->tok = start;
        node->exit_depth = parse_exit_depth_num(token);
        token = token->next;
        expect_stmt_end("文");
        return node;
    } else if (token->kind == TK_SYMBOL && token->len == 1 && token->str[0] == '!'
               && (token->next->kind == TK_EOF
                   || (token->next->kind == TK_SYMBOL && token->next->len == 1
                       && (token->next->str[0] == ';' || token->next->str[0] == '}'))
                   || token->next->line > token->line)) {
        // `!` の直後が文の終わり（`;`・改行・`}`・ファイル末尾）なら
        // break の省略形。それ以外は単項 `!` の式文として扱う
        consume("!");
        consume(";");
        Node* node = create_node(ND_BREAK);
        node->tok = start;
        return node;
    } else if (consume("^")) {
        // `^` は continue の省略形（式の先頭には現れないため曖昧さはない）
        Node* node = create_node(ND_CONTINUE);
        node->tok = start;
        // `^N` は continue N の糖衣。数字が記号に隣接
        // している場合だけ深さとして読む（`^ 2` は従来どおり
        // 文末チェックでエラーになる）
        if (token->kind == TK_NUM && token->prev && token->str == token->prev->str + 1) {
            node->exit_depth = parse_exit_depth_num(token);
            token = token->next;
        }
        expect_stmt_end("文");
        return node;
    } else if (consume("@")) {
        if (token->kind == TK_SYMBOL && token->len == 1
                && token->str[0] == '@'
                && token->prev && token->str == token->prev->str + 1
                && marker_end_follows(token->prev, token->next)) {
            // 単独の @@ はトップレベルのマーカー専用。
            // それ以外の場所ではマーカーにならないことを明示する
            error_at(token_start(start), token_end(start),
                     "`@@`マーカーはトップレベルにだけ書けます");
            token = token->next;
            Node* node = create_node(ND_BLOCK);
            node->tok = start;
            return node;
        }
        if (token_is_char(token, '{') || token_is_char(token, ':') || indented_branch_ahead(start)) {
            // 単独の `@` は無限ループ。字下げされた本体の前では `:` を補って診断する
            Node* node = create_node(ND_FOREVER);
            node->tok = start;
            node->then = stmt_branch(start);
            return node;
        }
        if (consume("?")) {
            // `@? 条件` は while の糖衣。`@ x` が「x 回／x の
            // 反復」の意味を持つため、条件ループには条件の印 `?` を足して
            // 判別できるようにした。読み方・本体・エラーは通常の while と
            // 完全に同じ（stmt_while をそのまま使う）
            return stmt_while(start);
        }
        return make_for_count(header_expr(), start);
    } else if (loop_unpack_ahead(true)) {
        // ループ分解の糖衣形: `idx, val @ upd:`。
        // 対象リストの直後が `@` の場合だけが対象で、`a, b = ...`
        // の多重代入とは直後の記号で区別できる
        Node* targets = parse_loop_targets();
        consume("@");
        return make_for_unpack(targets, parallel_header_expr(), start);
    } else if (token->kind == TK_IDENT && token->next->kind == TK_SYMBOL && token->next->len == 1 && token->next->str[0] == '@') {
        Token* var = consume_ident();
        consume("@");
        return make_for_iter(var, header_expr(), start);
    } else if (consume("<<")) {
        // 出力の省略形: << 式（print と同じ）。同じ行に式を
        // 続けると、空白区切りで複数の値を出力する
        // （print(f"{a} {b}") と同じ出力）。値の後に
        // `sep=式` / `end=式` のオプション（print の名前つき引数と
        // 同じ形）を書ける。オプションがある場合は値を個別の引数
        // として残し、解釈は型検査に任せる
        Node* node = create_node(ND_PRINT_SUGAR);
        node->tok = start;
        Node* first = expr();
        // 値を読み終えた後、同じ行に式を開始できるトークンがあれば
        // 次の値として読む（区切りは貪欲な式パースで決まるため、
        // `<< a + b` は従来どおり1つの式）。改行が文の終端になる
        Node* values = NULL;
        Node** vtail = &values;
        *vtail = first;
        vtail = &first->next;
        Node* named = NULL;
        Node** ntail = &named;
        bool seen_named = false;
        while (token->prev && token->line == token->prev->line
                && (expr_can_start(token) || print_option_ahead(token))) {
            if (print_option_ahead(token)) {
                // オプションは通常の代入式として読み、ND_ASSIGN の
                // まま名前つき引数の列へ繋ぐ（解釈は型検査）
                Node* na = expr();
                *ntail = na;
                ntail = &na->next;
                seen_named = true;
                continue;
            }
            if (seen_named) {
                error_at(token_start(token), token_end(token),
                         "オプションの後に値は書けません");
            }
            Node* v = expr();
            *vtail = v;
            vtail = &v->next;
        }
        node->args = values;
        node->named_args = named;
        if (!named) {
            // 区切りリテラルの領域を値の解析後に確保する。
            Node** space = &node->body;
            for (Node* v = values->next; v; v = v->next) {
                *space = reserve_fixed_string(start, " ", 1, false);
                space = &(*space)->next;
            }
        }
        expect_stmt_end("文");
        return node;
    } else if (consume(">>>")) {
        // 入力の省略形（文字列トークン）: >>> 対象 [, 対象 ...]
        return stmt_input(start, 1);
    } else if (consume(">>")) {
        // 入力の省略形: >> 対象 [, 対象 ...]
        // 対象が複数なら、各対象へ in を左から順に代入する文の並びに
        // 展開する（>> a, b は a = in; b = in; と同じ）。対象が1つなら
        // 従来どおり代入文そのものを返す
        return stmt_input(start, 0);
    } else if (consume_keyword(KW_YN)) {
        Node* node = create_node(ND_YN_SUGAR);
        node->tok = start;
        node->args = expr();
        expect_stmt_end("文");
        return node;
    } else if (token->kind == TK_IDENT && token->len == 1
               && (token->str[0] == 'Y' || token->str[0] == 'N')
               && (token->next->kind == TK_EOF
                   || (token->next->kind == TK_SYMBOL && token->next->len == 1
                       && (token->next->str[0] == ';' || token->next->str[0] == '}'))
                   || token->next->line > token->line)) {
        // 文頭の単独の `Y` / `N` は Yes / No 出力の糖衣。
        // 直後が文の終わり（`;`・改行・`}`・ファイル末尾）の場合だけ
        // が対象で、`<< "Yes"` / `<< "No"` と全く同じノード（print
        // への文字列リテラル渡し）を作る。それ以外（`Y = 5`、`<< Y`、
        // `Y[0]`、`f(Y)`、`Y + 1` 等）は従来どおり変数として扱う。
        // 変数 `Y` / `N` を単独の文として書く形だけは、この糖衣が
        // 変数より優先される
        bool yes = token->str[0] == 'Y';
        token = token->next;
        Node* node = create_node(ND_PRINT_SUGAR);
        node->tok = start;
        node->args = reserve_fixed_string(start, yes ? "Yes" : "No", yes ? 3 : 2, false);
        expect_stmt_end("文");
        return node;
    } else if (token->kind == TK_IDENT && token->next->kind == TK_SYMBOL && token->next->len == 1 && token->next->str[0] == '-'
               && token->next->next->kind == TK_SYMBOL && token->next->next->len == 1 && token->next->next->str[0] == '=') {
        // 入力修飾子: a- = in[n] は、読み取った各値から1を引く（1始まり→0始まり）
        Token* var = consume_ident();
        consume("-");
        consume("=");
        if (token->kind != TK_KEYWORD || token->keyword != KW_IN) {
            error_at(token_start(token), token_end(token), "`in`が必要ですが、%s", token_found_text(token));
        }
        token = token->next;
        expect("[");
        Node* n = expr();
        expect("]");
        expect_stmt_end("文");
        Node* call = create_node(ND_READ_DEC);
        call->args = n;
        Node* node = create_node(ND_ASSIGN);
        node->left_child = bind_assign_target(create_ident_node(var));
        node->right_child = call;
        node->tok = var;
        return node;
    } else if (consume_keyword(KW_ASSERT)) {
        Node* node = create_node(ND_ASSERT);
        node->tok = start;
        node->left_child = expr();
        expect_stmt_end("assert文");
        return node;
    } else if (consume_keyword(KW_BREAK)) {
        Node* node = create_node(ND_BREAK);
        node->tok = start;
        // `break N`: 同じ行の整数リテラルを深さとして読む
        node->exit_depth = parse_exit_depth_opt(token->prev);
        expect_stmt_end("文");
        return node;
    } else if (consume_keyword(KW_CONTINUE)) {
        Node* node = create_node(ND_CONTINUE);
        node->tok = start;
        node->exit_depth = parse_exit_depth_opt(token->prev);
        expect_stmt_end("文");
        return node;
    } else if (token->kind == TK_IDENT && token->len == 8
               && !memcmp(token->str, "TESTCASE", 8)
               && marker_end_follows(token, token->next)) {
        // 単独の TESTCASE が文として現れるのは、トップレベルの
        // マーカー（parse_top_item が先に拾う）だけ。それ以外の場所
        // （関数の中・ブロックの中・本体の中）ではマーカーになら
        // ないことを明示する
        error_at(token_start(start), token_end(start),
                 "`TESTCASE`マーカーはトップレベルにだけ書けます");
        token = token->next;
        Node* node = create_node(ND_BLOCK);
        node->tok = start;
        return node;
    } else {
        reject_old_put(start);
        int saved_suite = suite_lambda_ctx;
        suite_lambda_ctx = SUITE_CTX_STMT;
        suite_lambda_ended = false;
        Node* node = stmt_expr();
        node->stmt_first = start;
        node->stmt_last = token->prev;
        suite_lambda_ctx = saved_suite;
        expect_stmt_end("文");
        return node;
    }
}

static void error_missing_branch_colon(Token* last, bool recover_suite) {
    // LSP では診断を記録してから、字下げされた本体を suite として読む。
    // 反復変数のスコープが保たれ、後続の文も引き続き検査できる。
    jmp_buf jb;
    jmp_buf* saved_recover;
    if (recover_suite && error_capture_enabled()) {
        saved_recover = error_capture_set_recover(&jb);
        if (setjmp(jb) != 0) {
            error_capture_set_recover(saved_recover);
            return;
        }
    }
    long pos = token_end(last);
    error_at(pos, pos, "改行して本体を書くには`:`が必要です");
}

// 分岐位置（if/while/for の本体）専用の文読み取り。区切り（`;`）だけが
// あって本体が空の場合（`if (c) ; else ...` など）は空ブロックを返す。
// リスト文脈では使わない: `}`・else・elif・末尾で消費せずに戻すのは、
// それらを消費できる呼び出し側（stmt_if 等）がいる場所だけにする。
// 本体が `:` で始まればインデント形式のブロック（suite）として読む。
// hdr は頭（if/while/for/@ など）のトークンで、suite のインデントが
// 頭の行より深いことの判定に使う
static Node* stmt_branch(Token* hdr) {
    // 分岐の本体はそれ自体が1つのスコープ。本体で作られた
    // 変数は本体の外では見えない。集めた変数は本体の根ノードへ付ける
    scope_begin();
    Node* node;
    if (token_is_char(token, ':')) {
        node = create_node(ND_BLOCK);
        node->tok = hdr;
        node->body = suite_body(hdr);
        node->scope_vars = scope_end_collect();
        return node;
    }
    Token* t = token;
    bool skipped_semi = false;
    while (t->kind == TK_SYMBOL && t->len == 1 && t->str[0] == ';') {
        t = t->next;
        skipped_semi = true;
    }
    if (skipped_semi
            && (t->kind == TK_EOF
                || (t->kind == TK_SYMBOL && t->len == 1 && (t->str[0] == '}' || t->str[0] == '|'))
                || (t->kind == TK_KEYWORD && (t->keyword == KW_ELSE || t->keyword == KW_ELIF)))) {
        token = t;
        node = create_node(ND_BLOCK);
        node->tok = t;
        node->scope_vars = scope_end_collect();
        return node;
    }
    if (token_starts_line(token) && t->kind != TK_EOF
            && !token_is_char(t, '{') && !token_is_char(t, '}')) {
        bool recover_suite = indented_branch_ahead(hdr);
        Token* last = token->prev;
        error_missing_branch_colon(last, recover_suite);
        node = create_node(ND_BLOCK);
        node->tok = hdr;
        node->body = suite_body_after_colon(hdr, last, NULL);
        node->scope_vars = scope_end_collect();
        return node;
    }
    node = stmt();
    ScopeVar* vars = scope_end_collect();
    if (vars && node->scope_vars) {
        Node* block = create_node(ND_BLOCK);
        block->tok = hdr;
        block->body = node;
        node = block;
    }
    if (vars) {
        node->scope_vars = vars;
    }
    return node;
}

static bool token_is_char(Token* t, char c) {
    return t->kind == TK_SYMBOL && t->len == 1 && t->str[0] == c;
}

// キャプチャ有効時（LSP）の文単位リカバリ用: 失敗した文の残りを
// 読み飛ばし、次の文の先頭に token を合わせる。次の `;`（現在の
// 入れ子深さで）まで進めるか、失敗した文の中で開いたブロックの
// 閉じ `}` を消費したところで止まる。ブロック自身の閉じ `}` は
// 消費しない（呼び出し側のループが消費する）。consume_close が
// 真なら、深さ0の `}` も消費して止まる（トップレベル用: 失敗した
// 関数・クラス定義の閉じ括弧を片付ける）
static void skip_to_stmt_boundary(bool consume_close) {
    int depth = 0;
    while (token->kind != TK_EOF) {
        if (token_is_char(token, '{')) {
            depth++;
            token = token->next;
            continue;
        }
        if (token_is_char(token, '}')) {
            if (depth == 0) {
                if (consume_close) {
                    token = token->next;
                }
                return;
            }
            depth--;
            token = token->next;
            if (depth == 0) {
                return;
            }
            continue;
        }
        if (depth == 0 && token_is_char(token, ';')) {
            token = token->next;
            return;
        }
        token = token->next;
    }
}

// トークンのある行のインデント（行頭の空白の列数）。空白は1列、
// タブは次の8の倍数の列まで進める（Python と同じ数え方）。
// 字句解析が記録した行頭を使うので、文字列トークン（str が
// ソースを指さない）でも安全に呼べる。行頭を持たない合成トークンは
// 行番号から探す
static int line_indent_of(Token* tok) {
    char* p = tok->line_start;
    if (!p) {
        p = src;
        for (int line = 1; line < tok->line; line++) {
            p = strchr(p, '\n');
            if (!p) {
                return 0;
            }
            p++;
        }
    }
    int col = 0;
    while (*p == ' ' || *p == '\t') {
        if (*p == ' ') {
            col++;
        } else {
            col = (col / 8 + 1) * 8;
        }
        p++;
    }
    return col;
}

// トークンがその行の最初のトークンか。空行とコメントだけの行は
// トークンを生まないため、インデント判定に自然に影響しない
static bool token_starts_line(Token* tok) {
    return !tok->prev || tok->line > tok->prev->line;
}

// 文リストの文脈スタック（else の付き先の判定用）。suite（`:` 形式）
// の中ではインデントがブロック境界そのものなので、その suite の文に
// 付く else は、行頭にあって suite の段と一致するものだけに限る。
// 内側の文（if の本体の末尾にある for など）が、外側の文の else を
// 横取りしてしまうのを防ぐためのもの。波括弧ブロックの中と
// トップレベルではインデントは意味を持たないため、段は -1（無条件）
// として積む。
// 積む値の符号化:
//   0以上: ブロック形 suite の段。行頭の else は段が一致するときだけ付く
//   -1: 無条件（波括弧ブロックの中）
//   -2以下: 1行形 suite の境界。-(頭の行の段 + 2) で表す。1行形の
//     中の文は頭と同じ行にあって自分自身の段を持たないため、行頭の
//     else がその文に付くのは、頭の行の段より深いときだけとする
//     （頭の行の段以下にある else は、頭の文＝外側の文のもの）
#define BLOCK_CTX_MAX 256
static int block_ctx_stack[BLOCK_CTX_MAX];
static int block_ctx_depth = 0;

static void block_ctx_push(int indent) {
    if (block_ctx_depth >= BLOCK_CTX_MAX) {
        // 上限を超えて無言で積めないと、pop だけが走って外側の文脈を
        // 壊してしまうので、ここで止める
        error_at(token_start(token), token_end(token), "入れ子が深すぎます（上限 %d）", BLOCK_CTX_MAX);
    }
    block_ctx_stack[block_ctx_depth++] = indent;
}

static void block_ctx_pop(void) {
    if (block_ctx_depth > 0) {
        block_ctx_depth--;
    }
}

// 現在解析中の文に、else / elif（キーワード形と `|` の両方）が付くか
// どうか。suite の中では、行頭の else の段が suite の段より浅ければ
// それは外側の文のものなので、ここでは付けずに残す。同じ行にある
// else（波括弧形式の `} | {` や1行形）は従来どおり無条件で付く
static bool else_attaches_here(Token* tok) {
    if (block_ctx_depth == 0) {
        return true;
    }
    int ind = block_ctx_stack[block_ctx_depth - 1];
    if (ind == -1) {
        return true;
    }
    if (!token_starts_line(tok)) {
        return true;
    }
    if (ind < -1) {
        // 1行形 suite の中: 頭の行の段より深い else だけが内側の文の
        // もの。頭の行の段以下は外側の文のものなので付けずに残す
        return line_indent_of(tok) > -ind - 2;
    }
    return line_indent_of(tok) == ind;
}

// suite 内で文の解析に失敗したときのリカバリ（キャプチャ有効時）:
// 失敗した文の残りを読み飛ばし、suite の段以下へ戻る行頭か、
// 文の中で開いたブロックの閉じか、文の区切り `;` で止まる。
// 1文字も進まずに戻ると呼び出し側が同じ場所で失敗を繰り返すため、
// 段が同じ行頭で止まるのは、何か消費した後に限る
static void skip_suite_rest(int suite_indent) {
    int depth = 0;
    bool moved = false;
    while (token->kind != TK_EOF) {
        if (depth == 0 && token_starts_line(token)) {
            int ind = line_indent_of(token);
            if (ind < suite_indent) {
                return;
            }
            if (ind == suite_indent && moved) {
                return;
            }
        }
        if (token_is_char(token, '{')) {
            depth++;
        } else if (token_is_char(token, '}')) {
            if (depth == 0) {
                return;
            }
            depth--;
            token = token->next;
            moved = true;
            if (depth == 0) {
                return;
            }
            continue;
        } else if (depth == 0 && token_is_char(token, ';')) {
            token = token->next;
            return;
        }
        token = token->next;
        moved = true;
    }
}

// `:` で始まるインデント形式のブロック（suite）を読む。現在の
// トークンが `:` であることが前提。文の並び（next でつないだ
// 連鎖）を返す。hdr は頭のトークンで、suite の段が頭の行より
// 深いことの判定に使う。
// INDENT / DEDENT トークンは字句側で出さず、パーサ側でトークンの
// 行番号と行頭の空白から段を判定する。理由: spell では深さ0でも
// 演算子の後などで式が改行をまたいで続くため、論理行の
// 終わりは字句側だけでは決められず、文の完了を知っている stmt() に
// 合わせて段を見るほうが既存の書き方を壊さない。振る舞いは
// Python と同じで、段は suite ごとの再帰で持ち、dedent がどの
// 段にも合わない場合はエラーにする
static Node* suite_body_ex(Token* hdr, const char* dedent_msg) {
    Token* colon = token;
    expect(":");
    return suite_body_after_colon(hdr, colon, dedent_msg);
}

static Node* suite_body_after_colon(Token* hdr, Token* colon, const char* dedent_msg) {
    // 1行形: `:` の同じ行に文を1つ書く
    if (token->line == colon->line) {
        if (token->kind == TK_EOF || token_is_char(token, '}') || token_is_char(token, ';')) {
            error_at(token_start(colon), token_end(colon), "`:`の後に文がありません");
        }
        // 1行形でも文脈を積む: 中の文は頭と同じ行にあり自分の段を
        // 持たないため、頭の行の段を境界として積む（else の判定は
        // else_attaches_here）。積まないと、中の文が開くブロックの
        // 後に来る外側の else を、中の文が横取りしてしまう
        block_ctx_push(-(line_indent_of(hdr) + 2));
        Node* s = stmt();
        block_ctx_pop();
        return s;
    }
    if (token->kind == TK_EOF) {
        error_at(token_start(colon), token_end(colon), "`:`の後に文がありません");
    }
    int ref = line_indent_of(hdr);
    int suite_indent = line_indent_of(token);
    if (suite_indent <= ref) {
        char* actual = token_text(token);
        if (actual) {
            error_at(token_start(token), token_end(token), "インデントされたブロックが必要ですが、%sが見つかりました", actual);
        } else {
            error_at(token_start(token), token_end(token), "インデントされたブロックが必要ですが、ファイルの末尾に達しました");
        }
    }
    // この suite の文に付く else の判定のため、文脈として段を積む
    // （else_attaches_here）。1行形は頭の行の段を境界として積む
    // （上の1行形の分岐を参照）
    block_ctx_push(suite_indent);
    int my_ctx_depth = block_ctx_depth;
    Node head;
    head.next = NULL;
    Node* cur = &head;
    int attempts = 0;
    while (true) {
        // 文の頭にある余分な `;` は読み飛ばす（文末の `;` は
        // expect_stmt_end が消費済みなので、ここで見るのは余りだけ）
        while (token_is_char(token, ';')) {
            token = token->next;
        }
        if (token->kind == TK_EOF || token_is_char(token, '}')) {
            break;
        }
        if (token_starts_line(token)) {
            int ind = line_indent_of(token);
            if (ind < suite_indent) {
                // dedent で suite が終わる。頭の行より深い段への
                // dedent は、どの suite の段にも一致しない中途半端な
                // 位置なのでエラーにする（外側に同じ段の suite が
                // ある場合は、頭の行の段以下へ戻る形になる）
                if (ind > ref) {
                    error_at(token_start(token), token_end(token), "%s",
                        dedent_msg ? dedent_msg : "インデントが揃っていません");
                }
                break;
            }
            if (ind > suite_indent) {
                error_at(token_start(token), token_end(token), "インデントが揃っていません");
            }
        }
        attempts++;
        if (!error_capture_enabled()) {
            cur->next = stmt();
            cur = cur->next;
            continue;
        }
        // キャプチャ有効時: 文の解析に失敗したら、その文を捨てて
        // suite の境界まで読み飛ばし、次の文から再開する
        // （parse_stmt_list のリカバリと同じ方針）
        jmp_buf jb;
        LVar* saved_locals = locals;
        ScopeMark* saved_marks = scope_marks;
        int saved_hw = locals_hw;
        bool saved_top = is_top_level;
        LVar* saved_globals = globals;
        LambdaParse* saved_lambda = lambda_stack;
        FnCtx* saved_ctx = fn_ctx;
        ExprCtx saved_ectx;
        expr_ctx_save(&saved_ectx);
        int saved_cal_depth = call_arg_lambda_depth;
        jmp_buf* saved_recover = error_capture_set_recover(&jb);
        if (setjmp(jb) == 0) {
            Node* s = stmt();
            error_capture_set_recover(saved_recover);
            cur->next = s;
            cur = cur->next;
        } else {
            error_capture_set_recover(saved_recover);
            locals = saved_locals;
            scope_marks = saved_marks;
            locals_hw = saved_hw;
            is_top_level = saved_top;
            globals = saved_globals;
            lambda_stack = saved_lambda;
            fn_ctx = saved_ctx;
            expr_ctx_restore(&saved_ectx);
            call_arg_lambda_depth = saved_cal_depth;
            suite_lambda_ended = false;
            // 失敗した文が内側の文脈を積んだまま戻ってきた場合に備え、
            // この suite の文脈まで巻き戻す
            block_ctx_depth = my_ctx_depth;
            if (token->kind == TK_EOF) {
                break;
            }
            skip_suite_rest(suite_indent);
        }
    }
    block_ctx_pop();
    if (attempts == 0) {
        error_at(token_start(colon), token_end(colon), "`:`の後に文がありません");
    }
    return head.next;
}

static Node* suite_body(Token* hdr) {
    return suite_body_ex(hdr, NULL);
}

// 「}」まで文を読み、連結リストで返す
static Node* parse_stmt_list() {
    // 波括弧ブロックの中ではインデントは else の付き先に影響しない
    block_ctx_push(-1);
    int my_ctx_depth = block_ctx_depth;
    Node head;
    head.next = NULL;
    Node* cur = &head;
    while (!consume("}")) {
        if (!error_capture_enabled()) {
            cur->next = stmt();
            cur = cur->next;
            continue;
        }
        // キャプチャ有効時: 文の解析に失敗したら、その文を捨てて
        // 境界まで読み飛ばし、次の文から再開する（診断は記録済み）
        jmp_buf jb;
        LVar* saved_locals = locals;
        ScopeMark* saved_marks = scope_marks;
        int saved_hw = locals_hw;
        bool saved_top = is_top_level;
        LVar* saved_globals = globals;
        LambdaParse* saved_lambda = lambda_stack;
        FnCtx* saved_ctx = fn_ctx;
        ExprCtx saved_ectx;
        expr_ctx_save(&saved_ectx);
        int saved_cal_depth = call_arg_lambda_depth;
        jmp_buf* saved_recover = error_capture_set_recover(&jb);
        if (setjmp(jb) == 0) {
            Node* s = stmt();
            error_capture_set_recover(saved_recover);
            cur->next = s;
            cur = cur->next;
        } else {
            error_capture_set_recover(saved_recover);
            locals = saved_locals;
            scope_marks = saved_marks;
            locals_hw = saved_hw;
            is_top_level = saved_top;
            globals = saved_globals;
            lambda_stack = saved_lambda;
            fn_ctx = saved_ctx;
            expr_ctx_restore(&saved_ectx);
            call_arg_lambda_depth = saved_cal_depth;
            suite_lambda_ended = false;
            block_ctx_depth = my_ctx_depth;
            if (at_eof()) {
                break;
            }
            skip_to_stmt_boundary(false);
        }
    }
    block_ctx_pop();
    return head.next;
}

static Node* stmt_block() {
    Node* node;
    node = create_node(ND_BLOCK);
    scope_begin();
    node->body = parse_stmt_list();
    node->scope_vars = scope_end_collect();
    return node;
}

static Node* stmt_return(Token* kw) {
    Node* node;
    node = create_node(ND_RETURN);
    node->tok = kw;
    // 値なし形: 次のトークンが文の終わり
    // （`;`・`}`・ファイル末尾）か、キーワードと違う行にあれば
    // 値を読まず、left_child を NULL のままにする。値の式は
    // `return` / `<-` と同じ行で始まる場合に限る（この行チェックが
    // 無いと、改行の先にある次の文の式を値として静かに飲み込む。糖衣 `<-` の
    // 判定に揃えた）
    bool bare = token->kind == TK_EOF
        || (token->kind == TK_SYMBOL && token->len == 1
            && (token->str[0] == ';' || token->str[0] == '}'))
        || (token->prev && token->line > token->prev->line);
    if (!bare) {
        int saved_suite = suite_lambda_ctx;
        suite_lambda_ctx = SUITE_CTX_STMT;
        suite_lambda_ended = false;
        node->left_child = expr();
        suite_lambda_ctx = saved_suite;
    }
    expect_stmt_end("文");
    return node;
}

// 条件の直後に `:` も `{` も介さず `?` が来たらエラーにする。
// `if a?[0] == 10:` のような v0 の安全添字のつもりの書き方が、条件を
// `a` だけにして、残りを入れ子の if 糖衣文として静かに飲み込んで
// しまうため。コロン形・波括弧形の正当な入れ子（`if c: ? d: ...` や
// `if c { ? d {} }`）は、stmt_branch が区切りを消費してから stmt() を
// 呼ぶので、ここには影響しない
static void reject_cond_question() {
    if (token_is_char(token, '?') && !token_starts_line(token)) {
        error_at(token_start(token), token_end(token),
                 "条件の直後に`?`は書けません（`?`は文の頭でのみ if の糖衣として使えます）");
    }
}

// for のヘッダ（反復対象・回数）の直後に `[` を伴わない `?` が来たら
// エラーにする（reject_cond_question の for 版）。そのまま
// 進むと stmt_branch 経由の stmt() が `?` を文頭の if 糖衣として
// 飲み込み、ヘッダの意味を静かに変えてしまうため。安全添え字
// `x@a?[0]` は式として読まれるため、ここには当たらない
static void reject_for_question() {
    if (token_is_char(token, '?') && !token_starts_line(token)) {
        error_at(token_start(token), token_end(token),
                 "for のヘッダの直後に`?`は書けません（`?`は文の頭でのみ if の糖衣として使えます）");
    }
}

static Node* stmt_if(Token* kw) {
    Node* node;
    node = create_node(ND_IF);
    node->tok = kw;
    node->cond = cond_expr();
    reject_cond_question();
    node->then = stmt_branch(kw);
    Token* else_tok = token;
    // suite の中では、行頭の else / elif がこの if の段より浅ければ
    // 外側の文のものなので付けない（else_attaches_here）
    if (else_attaches_here(token) && consume_keyword(KW_ELSE)) {
        node->els = stmt_branch(else_tok);
    } else if (token->kind == TK_KEYWORD && token->keyword == KW_ELIF && else_attaches_here(token)) {
        Token* elif_tok = token;
        token = token->next;
        node->els = stmt_if(elif_tok);
    } else if (token_is_char(token, '|') && else_attaches_here(token)) {
        // `|` は else / elif の糖衣（spell_v0 から移植）。
        // 直後がブロック開始（`:` か `{`）なら else、式が続けば elif
        // として読み、キーワード形と完全に同じ意味にする
        Token* pipe_tok = token;
        token = token->next;
        if (token_is_char(token, ':') || token_is_char(token, '{') || indented_branch_ahead(pipe_tok)) {
            node->els = stmt_branch(pipe_tok);
        } else {
            node->els = stmt_if(pipe_tok);
        }
    }
    return node;
}

static Node* stmt_while(Token* kw) {
    Node* node;
    node = create_node(ND_WHILE);
    node->tok = kw;
    node->cond = cond_expr();
    reject_cond_question();
    node->then = stmt_branch(kw);
    return node;
}

// ---- ループ分解の対象 ----
// 対象は変数名の葉と括弧グループの木（分解代入の対象ツリーと同じ
// 形。ただし葉は添え字・フィールドの場所ではなく、ループスコープの
// 新規ローカルになる名前だけ）。`idx, val @ upd:` /
// `for idx, val in upd:` / `i, (c, u, v) @ edge.enum:` の形を読む

static bool tok_is_sym(Token* t, char c) {
    return t && t->kind == TK_SYMBOL && t->len == 1 && t->str[0] == c;
}

// 対象1つ分をトークン列として読み飛ばし、直後のトークンを返す。
// 対象の形でなければ NULL。消費はしない（先読み専用）
static Token* scan_loop_target(Token* t) {
    if (!t) {
        return NULL;
    }
    if (t->kind == TK_IDENT) {
        return t->next;
    }
    if (tok_is_sym(t, '(')) {
        t = t->next;
        // グループの中身は対象リスト。末尾カンマを許す
        for (;;) {
            t = scan_loop_target(t);
            if (!t) {
                return NULL;
            }
            if (!tok_is_sym(t, ',')) {
                break;
            }
            t = t->next;
            if (tok_is_sym(t, ')')) {
                break;
            }
        }
        if (!tok_is_sym(t, ')')) {
            return NULL;
        }
        return t->next;
    }
    return NULL;
}

// 対象リスト（カンマ区切り）を読み飛ばし、直後のトークンを返す。
// 末尾カンマ（`a, @ xs:` / `for a, in xs:`）も対象リストの一部と
// して読み飛ばす。対象リストの形でなければ NULL
Token* scan_loop_target_list(Token* t) {
    t = scan_loop_target(t);
    if (!t) {
        return NULL;
    }
    while (tok_is_sym(t, ',')) {
        Token* after = t->next;
        if (tok_is_sym(after, '@')
                || (after && after->kind == TK_KEYWORD && after->keyword == KW_IN)) {
            return after;
        }
        t = scan_loop_target(after);
        if (!t) {
            return NULL;
        }
    }
    return t;
}

// 現在位置から対象リストが始まり、その直後に `@`（at_form）か
// `in` が続くか。単独の識別子1つは従来のループ変数形なので
// 分解とはみなさない（グループ形 `(a) @ xs:` と末尾カンマ形
// `a, @ xs:` は1要素の分解として扱う）
static bool loop_unpack_ahead(bool at_form) {
    Token* end = scan_loop_target_list(token);
    if (!end) {
        return false;
    }
    if (token->kind == TK_IDENT && end == token->next) {
        return false;
    }
    if (at_form) {
        return tok_is_sym(end, '@');
    }
    return end->kind == TK_KEYWORD && end->keyword == KW_IN;
}

// 対象1つを読む。葉は名前とトークンだけを持つ ND_LVAR（オフセット
// は未確定で、反復対象を読み終えた後に materialize する。対象は
// 反復対象より前に書かれるが、反復対象は外側のスコープで評価
// されるため、葉の登録は反復対象の解析後でなければならない）
static Node* parse_loop_target() {
    if (tok_is_sym(token, '(')) {
        Token* open = token;
        consume("(");
        Node* group = create_node(ND_TGROUP);
        group->tok = open;
        Node head;
        head.next = NULL;
        Node* tail = &head;
        for (;;) {
            Node* child = parse_loop_target();
            tail->next = child;
            tail = child;
            if (!consume(",")) {
                break;
            }
            if (tok_is_sym(token, ')')) {
                break;
            }
        }
        expect(")");
        group->body = head.next;
        return group;
    }
    Token* id = consume_ident();
    if (!id) {
        error_at(token_start(token), token_end(token),
                 "ループ分解の対象は変数名でなければなりませんが、%s",
                 token_found_text(token));
    }
    Node* leaf = create_node(ND_LVAR);
    leaf->name = id->str;
    leaf->len = id->len;
    leaf->tok = id;
    return leaf;
}

// 対象リストを読む（末尾カンマ可）。単独の対象が末尾カンマ付き
// （`a, @ xs:`）の場合は、1要素の分解であることを型検査へ伝える
// ためグループで包む（平坦な代入に落ちると要素の個数検査が
// 消えてしまう）
Node* parse_loop_targets() {
    Node* first = parse_loop_target();
    if (!tok_is_sym(token, ',')) {
        return first;
    }
    Node head;
    head.next = first;
    Node* tail = first;
    int count = 1;
    while (consume(",")) {
        if (tok_is_sym(token, '@')
                || (token->kind == TK_KEYWORD && token->keyword == KW_IN)) {
            break;
        }
        tail->next = parse_loop_target();
        tail = tail->next;
        count++;
    }
    if (count == 1) {
        Node* group = create_node(ND_TGROUP);
        group->tok = first->tok;
        group->body = first;
        return group;
    }
    return head.next;
}

// 対象ツリーの葉を出現順に集める
void collect_loop_target_leaves(Node* t, Node*** arr, int* n, int* cap) {
    for (; t; t = t->next) {
        if (t->kind == ND_TGROUP) {
            collect_loop_target_leaves(t->body, arr, n, cap);
        } else {
            if (*n >= *cap) {
                *cap = *cap ? *cap * 2 : 8;
                *arr = realloc(*arr, *cap * sizeof(Node*));
            }
            (*arr)[(*n)++] = t;
        }
    }
}

// .enum の書き換えで値2個の平坦形になる場合にも足りるよう、
// 分解代入の一時スロットと退避スロットを2枠ずつ確保する。
Node* reserve_loop_unpack(Node* targets, int hidden_offset, Token* tok) {
    Node* multi = create_node(ND_LOOP_UNPACK);
    multi->tok = tok;
    multi->body = targets;
    multi->val = hidden_offset;
    register_any();
    multi->offset = locals->offset;
    register_any();
    register_any();
    multi->save_offset = locals->offset;
    register_any();
    return multi;
}

// ループ分解のループを作る。要素は隠し変数（left_child）で受け、
// 本体の先頭で対象ツリーへ分解する。葉はループスコープの新規
// ローカルで、単独ループ変数と同じ借用になる（成分を
// コピーせず借り、葉への代入は要素へ書き戻される。書き戻しの
// 合成は型検査側。`_` は捨て葉で登録しない）
static Node* make_for_unpack(Node* targets, Node* init, Token* kw) {
    reject_for_question();
    Node* node = create_node(ND_FOR);
    node->tok = kw;
    node->init = init;
    LVar* saved_head = locals;
    register_any();
    node->offset = locals->offset;
    register_any();
    node->idx_offset = locals->offset;
    register_any();
    node->place_offset = locals->offset;
    register_any();
    int hidden_off = locals->offset;
    Node* hidden = create_node(ND_LVAR);
    hidden->offset = hidden_off;
    hidden->tok = kw;
    node->left_child = hidden;
    // 隠し要素変数と葉をドロップ候補（scope_vars）にする。隠し変数は
    // 無名で、借用モードでは型検査が借用印を付けて候補から外す
    ScopeVar* scope_vars = calloc(1, sizeof(ScopeVar));
    scope_vars->offset = hidden_off;
    Node** leaves = NULL;
    int nleaves = 0;
    int leaves_cap = 0;
    collect_loop_target_leaves(targets, &leaves, &nleaves, &leaves_cap);
    for (int i = 0; i < nleaves; i++) {
        Node* leaf = leaves[i];
        if (leaf->len == 1 && leaf->name[0] == '_') {
            continue;
        }
        Node* var = fresh_var_node(leaf->tok);
        leaf->offset = var->offset;
        ScopeVar* sv = calloc(1, sizeof(ScopeVar));
        sv->name = leaf->name;
        sv->len = leaf->len;
        sv->offset = leaf->offset;
        sv->next = scope_vars;
        scope_vars = sv;
    }
    free(leaves);
    node->unpack_stmt = reserve_loop_unpack(targets, hidden_off, kw);
    node->then = stmt_branch(kw);
    node->scope_vars = scope_vars;
    locals = saved_head;
    Token* else_tok = token;
    if (else_attaches_here(token) && (consume_keyword(KW_ELSE) || consume("|"))) {
        register_any();
        node->val = locals->offset;
        node->els = stmt_branch(else_tok);
    }
    return node;
}

static Node* make_for_iter(Token* var, Node* init, Token* kw) {
    reject_for_question();
    Node* node = create_node(ND_FOR);
    node->tok = kw;
    node->init = init;
    // 反復スロットとループ変数はループのスコープに属する。本体の
    // 解析が終わったら名前解決から外す（オフセットは残る）。
    LVar* saved_head = locals;
    register_any();
    node->offset = locals->offset;
    // 借用モードの添え字スロットも並べて確保しておく
    register_any();
    node->idx_offset = locals->offset;
    // 書き戻しガードが反復対象の場所の動的部分を退避する
    // 一時スロット2枠も並べて確保しておく（使うかどうかは typecheck
    // が決める。ND_OPASSIGN の一時置き場と同じ方式）
    register_any();
    node->place_offset = locals->offset;
    register_any();
    node->left_child = fresh_var_node(var);
    node->then = stmt_branch(kw);
    // ループ変数を ND_FOR の scope_vars へ付ける（ブロック終了時の
    // ドロップの候補にするため）。else 節の解析より前に名前解決から
    // 外すため、復元は else の前に行う（関数内と同じ）
    ScopeVar* lv = calloc(1, sizeof(ScopeVar));
    lv->name = var->str;
    lv->len = var->len;
    lv->offset = node->left_child->offset;
    node->scope_vars = lv;
    locals = saved_head;
    Token* else_tok = token;
    // suite の中では、行頭の else がこの for の段より浅ければ外側の
    // 文のものなので付けない（else_attaches_here）
    if (else_attaches_here(token) && (consume_keyword(KW_ELSE) || consume("|"))) {
        // for...else でも `|` を else として受ける（v0 と同じ）
        register_any();
        node->val = locals->offset;
        node->els = stmt_branch(else_tok);
    }
    return node;
}

static Node* make_for_count(Node* count, Token* kw) {
    reject_for_question();
    // 束縛なしの回数リピートは Range(0, n) の要素走査として扱う
    Node* node = create_node(ND_COUNT_FOR);
    node->tok = kw;
    node->init = count;
    // 反復スロットと数え上げ変数もループのスコープに属する
    LVar* saved_head = locals;
    register_any();
    node->offset = locals->offset;
    register_any();
    Node* var = create_node(ND_LVAR);
    var->offset = locals->offset;
    node->left_child = var;
    node->then = stmt_branch(kw);
    locals = saved_head;
    Token* else_tok = token;
    // suite の中では、行頭の else がこの for の段より浅ければ外側の
    // 文のものなので付けない（else_attaches_here）
    if (else_attaches_here(token) && (consume_keyword(KW_ELSE) || consume("|"))) {
        // for...else でも `|` を else として受ける（v0 と同じ）
        register_any();
        node->val = locals->offset;
        node->els = stmt_branch(else_tok);
    }
    return node;
}

// if / elif / while の条件を読む（条件の括弧は任意）。
// 条件は通常の完全な式として読み、終わりはブロックの開始（`{` か
// `:`）で判断する。括弧形は primary の括弧式としてそのまま読める
// ため、従来の書き方もそのまま動く。for の頭と同じく、直後の `:`
// が suite の区切りと競合するため、型注釈の `:` は「型 = 」と
// 続く場合だけ注釈として扱う（expr.c の suppress_anno）
static Node* cond_expr() {
    bool saved = suppress_anno;
    bool saved_header = in_header_expr;
    int saved_suite = suite_lambda_ctx;
    suppress_anno = true;
    in_header_expr = true;
    suite_lambda_ctx = SUITE_CTX_NONE;
    Node* node = expr();
    suppress_anno = saved;
    in_header_expr = saved_header;
    suite_lambda_ctx = saved_suite;
    return node;
}

// for の頭の式（反復対象・回数）を読む。その直後の `:` は suite の
// 区切りになり得るため、式の中の型注釈は「型 = 」と続く場合だけ
// 注釈として扱う（expr.c の suppress_anno）
static Node* read_header_expr(bool list_item) {
    bool saved = suppress_anno;
    bool saved_header = in_header_expr;
    int saved_suite = suite_lambda_ctx;
    suppress_anno = true;
    in_header_expr = true;
    suite_lambda_ctx = SUITE_CTX_NONE;
    Node* node = list_item ? expr_list_item() : expr();
    suppress_anno = saved;
    in_header_expr = saved_header;
    suite_lambda_ctx = saved_suite;
    return node;
}

static Node* header_expr() {
    return read_header_expr(false);
}

// 記号形の対象列は、正規形と同じ呼び出しノードへまとめる。
static Node* parallel_header_expr() {
    Node* first = read_header_expr(true);
    if (!consume(",")) {
        return first;
    }
    Node* zip = create_node(ND_FUNCALL);
    zip->name = "zip";
    zip->len = 3;
    zip->tok = first->tok;
    zip->args = first;
    Node* tail = first;
    do {
        tail->next = read_header_expr(true);
        tail = tail->next;
    } while (consume(","));
    return zip;
}

// `for (` の括弧の中（深さ 0）に `;` があれば C 形式の for。
// 現在のトークンが `(` のときだけ調べる。`for (n):`（回数）や
// `for (a, b) in ...` など `;` を含まない形は対象外で、従来どおり読む
static bool c_for_ahead(void) {
    if (!tok_is_sym(token, '(')) {
        return false;
    }
    int depth = 0;
    for (Token* t = token; t && t->kind != TK_EOF; t = t->next) {
        if (t->kind != TK_SYMBOL || t->len != 1) {
            continue;
        }
        char c = t->str[0];
        if (c == '(' || c == '[' || c == '{') {
            depth++;
        } else if (c == ')' || c == ']' || c == '}') {
            depth--;
            if (depth <= 0) {
                return false;
            }
        } else if (c == ';' && depth == 1) {
            return true;
        }
    }
    return false;
}

// C 形式 `for (init; cond; update) 本体` を読む。展開形は
//   { init; while cond { 本体 } }   （update は ND_WHILE の inc）
// で、`continue` は update を実行してから cond へ戻り、`break` は
// update を実行せずに抜ける。init で新しく作られた変数は外側の
// ブロックのスコープに属し、cond・update・本体から見えてループの外へは
// 漏れない（外に同名の変数があれば通常の代入と同じくそれを更新する）。
// init・cond・update はいずれも省略できる（cond を省くと常に真）。
// 括弧の中は改行をまたげる
static Node* stmt_for_c(Token* kw) {
    consume("(");
    scope_begin();
    bool saved_anno = suppress_anno;
    bool saved_header = in_header_expr;
    int saved_suite = suite_lambda_ctx;
    suppress_anno = true;
    in_header_expr = true;
    suite_lambda_ctx = SUITE_CTX_NONE;
    expr_depth++;

    Node* init = NULL;
    if (!consume(";")) {
        init = stmt_expr();
        if (!consume(";")) {
            error_at(token_start(token), token_end(token),
                     "C 形式の for の init の後には`;`が必要です（`for (init; cond; update)`）");
        }
    }
    Node* cond = NULL;
    if (!consume(";")) {
        cond = expr();
        if (!consume(";")) {
            error_at(token_start(token), token_end(token),
                     "C 形式の for の cond の後には`;`が必要です（`for (init; cond; update)`）");
        }
    }
    Node* update = NULL;
    if (!token_is_char(token, ')')) {
        update = stmt_expr();
    }
    if (!consume(")")) {
        error_at(token_start(token), token_end(token),
                 "C 形式の for の update の後には`)`が必要です（`for (init; cond; update)`）");
    }

    expr_depth--;
    suppress_anno = saved_anno;
    in_header_expr = saved_header;
    suite_lambda_ctx = saved_suite;

    reject_for_question();
    Node* loop = create_node(ND_WHILE);
    loop->tok = kw;
    if (cond) {
        loop->cond = cond;
    } else {
        loop->cond = create_number_node(1);
        loop->cond->tok = kw;
    }
    loop->inc = update;
    loop->then = stmt_branch(kw);
    Token* else_tok = token;
    if (else_attaches_here(token)
            && ((token->kind == TK_KEYWORD && token->keyword == KW_ELSE) || token_is_char(token, '|'))) {
        error_at(token_start(else_tok), token_end(else_tok),
                 "C 形式の for には`else`を付けられません");
    }

    Node* block = create_node(ND_BLOCK);
    block->tok = kw;
    if (init) {
        init->next = loop;
        block->body = init;
    } else {
        block->body = loop;
    }
    block->scope_vars = scope_end_collect();
    return block;
}

static Node* stmt_for(Token* kw) {
    if (c_for_ahead()) {
        return stmt_for_c(kw);
    }
    if (loop_unpack_ahead(false)) {
        // ループ分解: `for idx, val in upd:`
        Node* targets = parse_loop_targets();
        consume_keyword(KW_IN);
        return make_for_unpack(targets, header_expr(), kw);
    }
    if (token->kind == TK_IDENT && token->next->kind == TK_KEYWORD && token->next->keyword == KW_IN) {
        Token* var = consume_ident();
        consume_keyword(KW_IN);
        return make_for_iter(var, header_expr(), kw);
    }
    return make_for_count(header_expr(), kw);
}

// 引数名の前置の借用印を読む。印があれば BORROW_* を、
// 無ければ BORROW_NONE を返す。正規形 `ro` / `rw` は、その後に
// 引数名（識別子）が続く場合だけ印として扱う（引数名そのものが
// ro / rw の場合は印にならない）。記号形は `$`（ro）/ `&`（rw）
static int parse_borrow_marker() {
    if (token->kind == TK_SYMBOL && token->len == 1 && token->str[0] == '$') {
        token = token->next;
        return BORROW_RO;
    }
    if (token->kind == TK_SYMBOL && token->len == 1 && token->str[0] == '&') {
        token = token->next;
        return BORROW_RW;
    }
    if (token->kind == TK_IDENT && token->next && token->next->kind == TK_IDENT) {
        if (token->len == 2 && !memcmp(token->str, "ro", 2)) {
            token = token->next;
            return BORROW_RO;
        }
        if (token->len == 2 && !memcmp(token->str, "rw", 2)) {
            token = token->next;
            return BORROW_RW;
        }
    }
    return BORROW_NONE;
}

// 「(引数, ...)」の中身を読む。開き括弧は消費済み。引数の数を返す
static int parse_params(Type* param_types[MAX_PARAMS], int param_borrow[MAX_PARAMS], Token** param_tokens) {
    int nparams = 0;
    if (!consume(")")) {
        do {
            int borrow = parse_borrow_marker();
            Token* ptok = consume_ident();
            if (!ptok) {
                // 名前の無いパラメータや、リストの途中での EOF。ここで
                // 止めないと register_lvar が NULL を読んで落ちる
                char* actual = token_text(token);
                if (actual) {
                    error_at(token_start(token), token_end(token), "引数名が必要ですが、%sが見つかりました", actual);
                } else {
                    error_at(token_start(token), token_end(token), "引数名が必要ですが、ファイルの末尾に達しました");
                }
            }
            register_lvar(ptok)->is_param = true;
            if (nparams < MAX_PARAMS) {
                param_borrow[nparams] = borrow;
                if (param_tokens) param_tokens[nparams] = ptok;
            }
            if (consume(":")) {
                Type* pt = parse_type();
                if (nparams < MAX_PARAMS) {
                    param_types[nparams] = pt;
                }
                // 借用は値型の引数だけ（参照クラスへの借用は typecheck で判定）。
                // value class / str / bool / 配列 / タプル / 数値などはすべて値型。
            }
            nparams++;
        } while (consume(","));
        expect(")");
    }
    return nparams;
}

static Function* function(Class* klass) {
    locals = NULL;
    scope_reset();
    consume_keyword(KW_DEF);
    Token* tok = consume_ident();
    if (!tok) {
        if (token) {
            error_at(token_start(token), token_end(token), "関数名が必要ですが、%s", token_found_text(token));
        } else {
            error_at(token_start(token), token_end(token), "関数名が必要ですが、ファイルの末尾に達しました");
        }
    }
    char* name = tok->str;
    int len = tok->len;
    Function temp_func = {};
    Function* saved_parsing_func = parsing_func;
    if (consume("<")) {
        do {
            Token* tp = consume_ident();
            if (!tp) {
                error_at(token_start(token), token_end(token), "型パラメータ名が必要です");
            }
            if (temp_func.tparam_count >= MAX_TPARAMS) {
                error_at(token_start(tp), token_end(tp), "型パラメータは%d個までです", MAX_TPARAMS);
            }
            temp_func.tparams[temp_func.tparam_count] = tp->str;
            temp_func.tparam_lens[temp_func.tparam_count] = tp->len;
            temp_func.tparam_count++;
        } while (consume(","));
        expect(">");
        parsing_func = &temp_func;
    }
    if (!consume("(")) {
        expect("(");
    }
    Type* param_types[MAX_PARAMS] = {};
    int param_borrow[MAX_PARAMS] = {};
    Token* param_tokens[MAX_PARAMS] = {};
    int nparams = parse_params(param_types, param_borrow, param_tokens);
    if (nparams > MAX_PARAMS) {
        error_at(token_start(tok), token_end(tok), "引数は%d個までですが、%d個が指定されています", MAX_PARAMS, nparams);
    }
    Type* return_type = NULL;
    bool returns_place = false;
    if (consume("->")) {
        if (token->kind == TK_IDENT && token->len == 2 && !memcmp(token->str, "rw", 2)) {
            if (!klass || len != 6 || memcmp(name, "__at__", 6)) {
                error_at(token_start(token), token_end(token), "`-> rw 型` はクラスの`__at__`にだけ書けます");
            }
            token = token->next;
            returns_place = true;
        }
        return_type = parse_return_type();
        if (returns_place) {
            return_type = addr_type(return_type);
        }
    } else if (klass && len == 6 && !memcmp(name, "__at__", 6)) {
        error_at(token_start(tok), token_end(tok), "`__at__`には戻り値の型を`-> rw 型`で書いてください");
    }
    Node* body;
    fn_ctx = NULL;
    fn_ctx_push(false);
    rw_head = true;
    if (consume("{")) {
        body = parse_stmt_list();
    } else if (token->kind == TK_SYMBOL && token->len == 1 && token->str[0] == ':') {
        body = suite_body(tok);
    } else {
        expect("{");
        body = NULL;
    }
    rw_head = false;
    parsing_func = saved_parsing_func;
    Function* func = calloc(1, sizeof(Function));
    func->tparam_count = temp_func.tparam_count;
    for (int i = 0; i < temp_func.tparam_count; i++) {
        func->tparams[i] = temp_func.tparams[i];
        func->tparam_lens[i] = temp_func.tparam_lens[i];
    }
    func->rw_globals = fn_ctx->rw_globals;
    fn_ctx = NULL;
    func->name = name;
    func->len = len;
    func->name_tok = tok;
    func->from_prelude = spell_loading_prelude;
    func->src_file = spell_loading_prelude ? spell_module_display_name(src_name) : NULL;
    func->body = body;
    func->nparams = nparams;
    func->return_type = return_type;
    func->returns_place = returns_place;
    memcpy(func->param_tokens, param_tokens, sizeof(param_tokens));
    memcpy(func->param_types, param_types, sizeof(param_types));
    memcpy(func->param_borrow, param_borrow, sizeof(param_borrow));
    func->klass = klass;
    // `__read__` は値を作る側なので、self を取らない
    bool is_read = len == 8 && !memcmp(name, "__read__", 8);
    if (klass && nparams == 0 && !is_read) {
        error_at(token_start(tok), token_end(tok), "メソッドには最初の引数`self`が必要です");
    }
    if (klass && nparams > 0) {
        func->param_types[0] = klass->type;
    }
    // フレーム使用量は、スコープで外れた変数も含めた最大値
    // （locals_hw）から求める。リストを辿る従来の方法では、
    // ブロックを抜けて外れた変数の分が数えられない
    int max_offset = locals_hw > 0 ? locals_hw - layout_word_bytes() : 0;
    func->stack_size = layout_align_frame_bytes(max_offset);
    return func;
}

static int lambda_counter = 0;

// ラムダ解析の枠（外側スコープの退避と復元）。通常のラムダと
// プレースホルダラムダで共有する
typedef struct LambdaFrame LambdaFrame;
struct LambdaFrame {
    LambdaParse* lp;
    LVar* saved_locals;
    bool saved_top;
    int saved_hw;
    ScopeMark* saved_marks;
};

static void lambda_frame_begin(LambdaFrame* frame) {
    LambdaParse* lp = calloc(1, sizeof(LambdaParse));
    lp->outer_locals = locals;
    lp->outer = lambda_stack;
    lambda_stack = lp;
    frame->lp = lp;
    frame->saved_locals = locals;
    frame->saved_top = is_top_level;
    is_top_level = false;
    locals = NULL;
    // スコープの状態もラムダ専用に切り替える
    frame->saved_hw = locals_hw;
    frame->saved_marks = scope_marks;
    scope_marks = NULL;
    locals_hw = 0;
    fn_ctx_push(true);
}

static Node* lambda_frame_finish(LambdaFrame* frame, Node* body, int nparams,
        Type** param_types, int* param_borrow, Type* return_type, Token* kw) {
    LambdaParse* lp = frame->lp;
    Function* func = calloc(1, sizeof(Function));
    char* name = malloc(32);
    snprintf(name, 32, "__lambda_%d", lambda_counter++);
    func->name = name;
    func->len = (int)strlen(name);
    func->from_prelude = spell_loading_prelude;
    func->src_file = spell_loading_prelude ? spell_module_display_name(src_name) : NULL;
    func->body = body;
    func->nparams = nparams;
    func->return_type = return_type;
    if (param_types) {
        memcpy(func->param_types, param_types, sizeof(func->param_types));
    }
    if (param_borrow) {
        memcpy(func->param_borrow, param_borrow, sizeof(func->param_borrow));
    }
    func->is_lambda = true;
    // 使わなくなった捕捉を外す
    for (Capture** link = &lp->captures; *link;) {
        if ((*link)->refs == 0) {
            *link = (*link)->next;
        } else {
            link = &(*link)->next;
        }
    }
    func->captures = lp->captures;
    func->rw_globals = fn_ctx->rw_globals;
    if (fn_ctx->is_lambda) {
        for (Capture* c = lp->captures; c; c = c->next) {
            if (c->restricted) {
                Token name = *kw;
                name.str = c->name;
                name.len = c->len;
                error_at(token_start(kw), token_end(kw),
                    "ラムダから`%.*s`は呼べません（外の変数を`rw`で借りる関数は、ラムダに入れられません）", name.len, name.str);
            }
        }
    }
    fn_ctx = fn_ctx->outer;
    rw_head = false;
    lp->func = func;
    // 環境ポインタの退避スロットは、ローカルの後ろに1つ取る。
    // フレーム使用量はスコープで外れた変数も含めた最大値から求める
    func->env_offset = locals_hw > 0 ? locals_hw : layout_frame_slot_offset(1);
    func->stack_size = layout_align_frame_bytes(func->env_offset);
    func->next = pending_lambdas;
    pending_lambdas = func;

    lambda_stack = lp->outer;
    locals = frame->saved_locals;
    is_top_level = frame->saved_top;
    while (scope_marks) {
        ScopeMark* m = scope_marks;
        scope_marks = m->next;
        free(m);
    }
    scope_marks = frame->saved_marks;
    locals_hw = frame->saved_hw;

    Node* node = create_node(ND_LAMBDA);
    node->func = func;
    node->name = func->name;
    node->len = func->len;
    node->captures = lp->captures;
    node->tok = kw;
    return node;
}

// 定義文の実行時に現在のブロックへ関数値を束縛する。自己参照は
// 外側の代入先を捕捉せず、呼び出し時に初期化される本体側のスロットを使う。
static Node* local_def(Token* kw) {
    Token* name = consume_ident();
    if (!name) {
        error_at(token_start(token), token_end(token), "ローカル def には関数名が必要です");
    }
    if (find_block_var(name)) {
        error_at(token_start(name), token_end(name),
            "名前`%.*s`はこのブロックで既に束縛されています", name->len, name->str);
    }
    LambdaFrame frame;
    lambda_frame_begin(&frame);
    fn_ctx->is_lambda = false;
    expect("(");
    Type* param_types[MAX_PARAMS] = {};
    int param_borrow[MAX_PARAMS] = {};
    Token* param_tokens[MAX_PARAMS] = {};
    int nparams = parse_params(param_types, param_borrow, param_tokens);
    if (nparams > MAX_PARAMS) {
        error_at(token_start(name), token_end(name), "引数は%d個までですが、%d個が指定されています", MAX_PARAMS, nparams);
    }
    Type* return_type = consume("->") ? parse_return_type() : NULL;
    LVar* self = find_lvar(name) ? NULL : register_lvar(name);
    fn_ctx->self = self;
    rw_head = true;
    Node* body = consume("{") ? parse_stmt_list() : suite_body(kw);
    bool restricted = false;
    for (Capture* c = frame.lp->captures; c; c = c->next) {
        if (c->refs > 0 && (c->by_ref || c->restricted)) {
            restricted = true;
        }
    }
    if (restricted && self && self->value_tok) {
        error_restricted_value(self->value_tok);
    }
    Node* closure = lambda_frame_finish(&frame, body, nparams, param_types,
        param_borrow, return_type, kw);
    memcpy(closure->func->param_tokens, param_tokens, sizeof(param_tokens));
    closure->func->name_tok = name;
    if (self && self->referenced) {
        closure->func->local_def_self_offset = self->offset;
    }

    Node* node = create_node(ND_ASSIGN);
    node->tok = kw;
    node->left_child = fresh_var_node(name);
    locals->restricted = restricted;
    node->right_child = closure;
    return node;
}

// `=>` ラムダの先読み判定。
//   1) `識別子 =>`（外側の同名変数が束縛済みでも常にラムダ）
//   2) `([引数, ...]) [-> 戻り型] =>`（引数注釈・借用印・戻り型注釈可）
// 戻り型注釈の判定は既知の型構文で照合するため、旧矢印ラムダの
// `(x) -> y => x + y`（`y` は未定義の識別子＝内側ラムダの引数）とは
// 衝突しない。引数リストに注釈・借用印がある場合は旧矢印形になら
// ないため、未定義型名の typo（`(x: int) -> Bogus => x`）も拾って
// `parse_return_type` の明示エラーへ流す
static bool tok_sym_eq(Token* t, const char* s) {
    int n = (int)strlen(s);
    return t && t->kind == TK_SYMBOL && t->len == n && !memcmp(t->str, s, n);
}

bool lambda_fat_arrow_ahead() {
    Token* t = token;
    if (t->kind == TK_IDENT) {
        return tok_sym_eq(t->next, "=>");
    }
    if (!tok_sym_eq(t, "(")) {
        return false;
    }
    t = t->next;
    bool has_anno_or_borrow = false;
    if (tok_sym_eq(t, ")")) {
        t = t->next;
    } else {
        while (true) {
            if (tok_sym_eq(t, "$") || tok_sym_eq(t, "&")) {
                has_anno_or_borrow = true;
                t = t->next;
            } else if (t && t->kind == TK_IDENT && t->next && t->next->kind == TK_IDENT
                    && t->len == 2 && (!memcmp(t->str, "ro", 2) || !memcmp(t->str, "rw", 2))) {
                has_anno_or_borrow = true;
                t = t->next;
            }
            if (!t || t->kind != TK_IDENT) {
                return false;
            }
            t = t->next;
            if (tok_sym_eq(t, ":")) {
                has_anno_or_borrow = true;
                t = t->next;
                int paren_d = 0;
                int bracket_d = 0;
                int angle_d = 0;
                int consumed = 0;
                while (t && t->kind != TK_EOF) {
                    if (paren_d == 0 && bracket_d == 0 && angle_d == 0) {
                        if (tok_sym_eq(t, ",") || tok_sym_eq(t, ")")) {
                            break;
                        }
                        // `(x: int = 1)` のような注釈つき代入式は引数リストではない
                        if (tok_sym_eq(t, "=")) {
                            return false;
                        }
                    }
                    if (tok_sym_eq(t, "(")) {
                        paren_d++;
                    } else if (tok_sym_eq(t, ")")) {
                        paren_d--;
                    } else if (tok_sym_eq(t, "[")) {
                        bracket_d++;
                    } else if (tok_sym_eq(t, "]")) {
                        bracket_d--;
                    } else if (tok_sym_eq(t, "<")) {
                        angle_d++;
                    } else if (tok_sym_eq(t, ">")) {
                        angle_d--;
                    } else if (tok_sym_eq(t, ">>")) {
                        angle_d -= 2;
                    } else if (tok_sym_eq(t, ">>>")) {
                        angle_d -= 3;
                    }
                    if (paren_d < 0 || bracket_d < 0 || angle_d < 0) {
                        return false;
                    }
                    consumed++;
                    t = t->next;
                }
                if (consumed == 0) {
                    return false;
                }
            }
            if (tok_sym_eq(t, ",")) {
                t = t->next;
                continue;
            }
            if (tok_sym_eq(t, ")")) {
                t = t->next;
                break;
            }
            return false;
        }
    }
    if (tok_sym_eq(t, "=>")) {
        return true;
    }
    if (tok_sym_eq(t, "->")) {
        Token* after = scan_return_type_tok(t->next);
        if (after && tok_sym_eq(after, "=>")) {
            return true;
        }
        // 戻り型にタイポがある場合（例: `(x: int) -> Bogus => x` や
        // `(x) -> Bogus =>:`）を `parse_return_type` の明示エラーへ流す。
        // 括弧深さ0の区切り（`,`, `)`, `]`, `}`, `;`, `=`）を越えて別引数や
        // 別式の `=>` を誤認しないよう深さを追跡して打ち切る。
        // 引数注釈・借用印がない場合は旧矢印ラムダの入れ子（`(x) -> y => x + y`）
        // と衝突するため、旧矢印ラムダでは書けない `=>:` のときだけ採用する
        int line = t->line;
        int paren_d = 0;
        int bracket_d = 0;
        int brace_d = 0;
        int angle_d = 0;
        for (Token* q = t->next; q && q->kind != TK_EOF && q->line == line; q = q->next) {
            if (paren_d == 0 && bracket_d == 0 && brace_d == 0) {
                if (angle_d == 0 && tok_sym_eq(q, "=>")) {
                    if (has_anno_or_borrow || tok_sym_eq(q->next, ":")) {
                        return true;
                    }
                    break;
                }
                if (tok_sym_eq(q, ";") || tok_sym_eq(q, ")") || tok_sym_eq(q, "]")
                        || tok_sym_eq(q, "}") || tok_sym_eq(q, "=")) {
                    break;
                }
                if (angle_d == 0 && tok_sym_eq(q, ",")) {
                    break;
                }
            }
            if (tok_sym_eq(q, "(")) {
                paren_d++;
            } else if (tok_sym_eq(q, ")")) {
                if (paren_d == 0) {
                    break;
                }
                paren_d--;
            } else if (tok_sym_eq(q, "[")) {
                bracket_d++;
            } else if (tok_sym_eq(q, "]")) {
                if (bracket_d == 0) {
                    break;
                }
                bracket_d--;
            } else if (tok_sym_eq(q, "{")) {
                brace_d++;
            } else if (tok_sym_eq(q, "}")) {
                if (brace_d == 0) {
                    break;
                }
                brace_d--;
            } else if (paren_d == 0 && bracket_d == 0 && brace_d == 0) {
                if (tok_sym_eq(q, "<")) {
                    angle_d++;
                } else if (tok_sym_eq(q, ">")) {
                    if (angle_d > 0) {
                        angle_d--;
                    }
                } else if (tok_sym_eq(q, ">>")) {
                    angle_d = angle_d >= 2 ? angle_d - 2 : 0;
                } else if (tok_sym_eq(q, ">>>")) {
                    angle_d = angle_d >= 3 ? angle_d - 3 : 0;
                }
            }
        }
    }
    return false;
}

// `=>` ラムダ（式本体と `=>:` スイート本体）を解析する
Node* parse_fat_lambda(Token* kw) {
    LambdaFrame frame;
    lambda_frame_begin(&frame);

    Type* param_types[MAX_PARAMS] = {};
    int param_borrow[MAX_PARAMS] = {};
    Token* param_tokens[MAX_PARAMS] = {};
    int nparams = 0;
    Type* return_type = NULL;

    if (consume("(")) {
        nparams = parse_params(param_types, param_borrow, param_tokens);
        if (nparams > MAX_PARAMS) {
            error_at(token_start(kw), token_end(kw), "引数は%d個までですが、%d個が指定されています", MAX_PARAMS, nparams);
        }
        if (consume("->")) {
            return_type = parse_return_type();
        }
    } else {
        Token* p = consume_ident();
        if (!p) {
            char* actual = token_text(token);
            if (actual) {
                error_at(token_start(token), token_end(token), "引数名が必要ですが、%sが見つかりました", actual);
            } else {
                error_at(token_start(token), token_end(token), "引数名が必要ですが、ファイルの末尾に達しました");
            }
        }
        register_lvar(p);
        param_tokens[0] = p;
        nparams = 1;
    }

    Token* arrow_tok = token;
    expect("=>");

    Node* body;
    bool expr_body = false;
    if (token->kind == TK_SYMBOL && token->len == 1 && token->str[0] == ':') {
        Token* colon = token;
        if (suite_lambda_ctx == SUITE_CTX_CALL_ARG && in_header_expr) {
            error_at(token_start(colon), token_end(colon),
                "`if`・`while`・`for`・`match`の頭の式の中では`=>:`のスイート本体は書けません（先に`f = (...) =>:`のように変数へ代入してから使ってください）");
        }
        if (suite_lambda_ctx == SUITE_CTX_CALL_ARG) {
            // 呼び出し引数の中: 本体は次の行から書き、閉じ行（`)` か `,` で
            // 始まる行）で `=>:` の行の段へ戻る。本体は文の並びなので、
            // 括弧の文脈を文の先頭と同じ状態にして読む
            if (colon->next && colon->next->kind != TK_EOF && colon->next->line == colon->line) {
                error_at(token_start(colon), token_end(colon),
                    "呼び出し引数の中の`=>:`は本体を次の行から書いてください（1行で書けるなら`x => 式`）");
            }
            ExprCtx saved;
            expr_ctx_enter_stmt(&saved);
            call_arg_lambda_depth++;
            body = suite_body_ex(kw,
                "インデントが揃っていません（`=>:`の本体を閉じる`)`か`,`の行は、`=>:`を書いた行の字下げに揃えてください）");
            call_arg_lambda_depth--;
            expr_ctx_restore(&saved);
            if (!(token->kind == TK_SYMBOL && token->len == 1
                    && (token->str[0] == ')' || token->str[0] == ','))) {
                char* actual = token_text(token);
                if (actual) {
                    error_at(token_start(token), token_end(token),
                        "呼び出し引数の中の`=>:`の本体の後には、次の行の先頭に`)`か`,`が必要ですが、%sが見つかりました", actual);
                } else {
                    error_at(token_start(token), token_end(token),
                        "呼び出し引数の中の`=>:`の本体の後には、次の行の先頭に`)`か`,`が必要ですが、ファイルの末尾に達しました");
                }
            }
        } else {
            if (suite_lambda_ctx != SUITE_CTX_STMT || expr_depth > 0) {
                error_at(token_start(colon), token_end(colon),
                    "この位置では`=>:`のスイート本体は書けません（代入の右辺・return・呼び出し引数に書くか、変数へ切り出してください）");
            }
            int saved_suite = suite_lambda_ctx;
            suite_lambda_ctx = SUITE_CTX_NONE;
            body = suite_body(kw);
            suite_lambda_ctx = saved_suite;
            suite_lambda_ended = true;
        }
    } else {
        expr_body = true;
        Node* ret = create_node(ND_RETURN);
        ret->tok = arrow_tok;
        ret->left_child = parse_fat_lambda_body_expr();
        body = ret;
    }

    Node* node = lambda_frame_finish(&frame, body, nparams, param_types,
            param_borrow, return_type, kw);
    memcpy(node->func->param_tokens, param_tokens, sizeof(param_tokens));
    node->func->lambda_expr_body = expr_body;
    return node;
}

static Class* register_class(char* name, int len) {
    Class* klass = find_class(name, len);
    if (klass) {
        return klass;
    }
    klass = calloc(1, sizeof(Class));
    klass->name = name;
    klass->len = len;
    if (len == 3 && !memcmp(name, "int", 3)) {
        klass->type = &ty_int;
    } else if (len == 5 && !memcmp(name, "array", 5)) {
        klass->type = array_type(&ty_unknown);
    } else if (len == 11 && !memcmp(name, "__array_ext", 11)) {
        // 追加の型変数を持つ配列メソッド（sort_by / sorted_by /
        // min_by / max_by / map）用の内部テンプレート。self は array<T> と
        // 同じく [T] として実体化される
        klass->type = array_type(&ty_unknown);
    } else {
        klass->type = calloc(1, sizeof(Type));
        klass->type->kind = TY_CLASS;
        klass->type->klass = klass;
    }
    klass->next = classes;
    classes = klass;
    return klass;
}

Class* parsing_klass = NULL;

static void class_member(Function** cur, Class* klass, int* offset);
static void class_colon_body(Function** cur, Class* klass, int* offset, Token* hdr);

// ---- 型の別名 ----
//
// `type 名前 = 型` で、型に別の名前を付ける。別名は新しい型を作らず、
// 指す型そのものとして扱う。宣言より前からも使えるよう、program() の
// 先行スキャンが名前と `=` の後ろの位置を登録し、最初に使われた時点で
// 型を読む
typedef struct TypeAlias TypeAlias;
struct TypeAlias {
    TypeAlias* next;
    Token* name;
    Token* begin;
    Token* end;
    // 読み終えるまで NULL。読めなかった別名は型不明になる
    Type* type;
    bool resolving;
    bool declared;
    bool from_prelude;
};
static TypeAlias* type_aliases;

static TypeAlias* find_alias(char* name, int len) {
    for (TypeAlias* a = type_aliases; a; a = a->next) {
        if (a->name->len == len && !memcmp(a->name->str, name, len)) {
            return a;
        }
    }
    return NULL;
}

static void resolve_alias(TypeAlias* alias) {
    if (alias->type) {
        return;
    }
    Token* name = alias->name;
    if (alias->resolving) {
        error_at(token_start(name), token_end(name), "型の別名`%.*s`が自分自身を指しています", name->len, name->str);
    }
    alias->resolving = true;
    // 使われた位置の解析状態から切り離して読む。失敗しても（LSP）、
    // 使われた位置から解析を続けられるように戻す
    Token* saved_token = token;
    Class* saved_klass = parsing_klass;
    jmp_buf jb;
    jmp_buf* saved_recover = error_capture_set_recover(&jb);
    token = alias->begin;
    parsing_klass = NULL;
    if (setjmp(jb) == 0) {
        alias->type = parse_type();
    } else {
        alias->type = &ty_unknown;
    }
    alias->end = token;
    error_capture_set_recover(saved_recover);
    token = saved_token;
    parsing_klass = saved_klass;
}

Type* find_type_alias(char* name, int len) {
    TypeAlias* alias = find_alias(name, len);
    if (!alias) {
        return NULL;
    }
    resolve_alias(alias);
    return alias->type;
}

Token* type_alias_name_at(int index) {
    TypeAlias* alias = type_aliases;
    while (alias && index-- > 0) {
        alias = alias->next;
    }
    return alias ? alias->name : NULL;
}

bool prelude_alias_name(Type* t, char** name, int* len) {
    for (TypeAlias* a = type_aliases; a; a = a->next) {
        if (a->from_prelude && a->type && type_strict_equals(a->type, t)) {
            *name = a->name->str;
            *len = a->name->len;
            return true;
        }
    }
    return false;
}

// `type 名前 =` が同じ行に続く場合だけ別名の宣言とみなす。`type` は
// 予約語ではなく、変数名や関数名としてもそのまま使える
static bool alias_decl_at(Token* t) {
    return t->kind == TK_IDENT && t->len == 4 && !memcmp(t->str, "type", 4)
        && t->next->kind == TK_IDENT && t->next->line == t->line
        && token_is_char(t->next->next, '=');
}

static void register_alias(Token* t) {
    if (find_alias(t->next->str, t->next->len)) {
        return;
    }
    TypeAlias* alias = calloc(1, sizeof(TypeAlias));
    alias->name = t->next;
    alias->begin = t->next->next->next;
    alias->from_prelude = spell_loading_prelude;
    alias->next = type_aliases;
    type_aliases = alias;
}

static void alias_decl(void) {
    Token* name = token->next;
    TypeAlias* alias = find_alias(name->str, name->len);
    static const char* const reserved[] = {"int", "inf", "char", "void"};
    bool taken = alias->declared || find_class(name->str, name->len);
    for (size_t i = 0; i < sizeof(reserved) / sizeof(*reserved); i++) {
        taken = taken || (name->len == (int)strlen(reserved[i]) && !memcmp(name->str, reserved[i], name->len));
    }
    if (taken) {
        error_at(token_start(name), token_end(name), "型`%.*s`は既に定義されています", name->len, name->str);
    }
    alias->declared = true;
    resolve_alias(alias);
    token = alias->end;
    expect_stmt_end("型の別名");
}

// ---- 数値の型パラメータ ----

bool consume_int_literal(long* val) {
    if (token->kind != TK_NUM) {
        return false;
    }
    *val = token->val;
    token = token->next;
    return true;
}

// 型パラメータの並び `<T, N: int, M: 2..=3>` を `<` の直後から読む
static void parse_tparams(Class* klass) {
    int count = 0;
    Token* extra = NULL;
    do {
        Token* tparam = consume_ident();
        if (!tparam) {
            error_at(token_start(token), token_end(token), "型パラメータ名が必要ですが、%s", token_found_text(token));
        }
        bool is_num = consume(":");
        long min = 0;
        long max = LONG_MAX;
        Token* spec = token;
        if (is_num && !(spec->kind == TK_IDENT && spec->len == 3 && !memcmp(spec->str, "int", 3))) {
            bool ok = consume_int_literal(&min);
            bool closed = ok && consume("..=");
            ok = ok && (closed || consume("..")) && consume_int_literal(&max);
            if (!ok) {
                error_at(token_start(spec), token_end(spec), "型パラメータ`%.*s`の`:`の後には、`int`か整数の範囲（`2..=3`など）が必要です", tparam->len, tparam->str);
            }
            if (!closed) {
                max--;
            }
            if (min > max) {
                error_at(token_start(spec), token_end(token->prev), "型パラメータ`%.*s`の範囲に当てはまる値がありません", tparam->len, tparam->str);
            }
        } else if (is_num) {
            token = token->next;
        }
        if (count < MAX_TPARAMS) {
            klass->tparams[count] = tparam->str;
            klass->tparam_lens[count] = tparam->len;
            klass->tparam_is_num[count] = is_num;
            klass->tparam_min[count] = min;
            klass->tparam_max[count] = max;
        } else if (!extra) {
            extra = tparam;
        }
        count++;
    } while (consume(","));
    klass->tparam_count = count < MAX_TPARAMS ? count : MAX_TPARAMS;
    if (count > MAX_TPARAMS) {
        error_at(token_start(extra), token_end(extra), "型パラメータは%d個までですが、%d個が指定されています", MAX_TPARAMS, count);
    }
    expect(">");
}

// クラス本体の `if`。`if N == 3 { z: int; }` のように、
// 数値の型パラメータの条件でメンバを実体ごとに出し分ける。条件は
// 各メンバの guard に記録し、実体化（instantiate）が評価する
static Node* member_guard;

static Node* guard_and(Node* a, Node* b) {
    return a ? create_binary_operation_node(OP_AND, a, b) : b;
}

// 条件が整数リテラルと数値の型パラメータだけでできているか
static bool is_tparam_cond(Node* n) {
    if (n->kind == ND_NUM || n->kind == ND_TPARAM || n->kind == ND_BOOL) {
        return true;
    }
    if (n->kind == ND_UNARY && n->op.unop == OP_NOT) {
        return is_tparam_cond(n->left_child);
    }
    if (n->kind == ND_SIGN_SUGAR) {
        return is_tparam_cond(n->right_child);
    }
    return n->kind == ND_BINOP && tparam_cond_op(n->op.binop) && is_tparam_cond(n->left_child) && is_tparam_cond(n->right_child);
}

static void class_member_block(Function** cur, Class* klass, int* offset, Token* hdr) {
    if (token_is_char(token, ':')) {
        class_colon_body(cur, klass, offset, hdr);
        return;
    }
    expect("{");
    while (!consume("}")) {
        class_member(cur, klass, offset);
    }
}

static void class_if(Function** cur, Class* klass, int* offset) {
    Node* outer = member_guard;
    Token* hdr = token;
    bool has_num = false;
    for (int i = 0; i < klass->tparam_count && i < MAX_TPARAMS; i++) {
        has_num = has_num || klass->tparam_is_num[i];
    }
    if (!has_num) {
        error_at(token_start(hdr), token_end(hdr), "クラス本体の`if`は、数値の型パラメータを持つクラスにだけ書けます");
    }
    Node* rest = outer;
    bool has_cond = true;
    while (has_cond) {
        Token* kw = token;
        token = token->next;
        has_cond = kw->keyword != KW_ELSE || consume_keyword(KW_IF);
        member_guard = rest;
        if (has_cond) {
            Token* start = token;
            Node* cond = cond_expr();
            if (!is_tparam_cond(cond)) {
                error_at(token_start(start), token_end(token->prev), "クラス本体の`if`の条件に使えるのは、数値の型パラメータと整数だけです");
            }
            Node* negated = create_node(ND_UNARY);
            negated->op.unop = OP_NOT;
            negated->left_child = cond;
            member_guard = guard_and(rest, cond);
            rest = guard_and(rest, negated);
        }
        class_member_block(cur, klass, offset, hdr);
        // 続く else / elif は、この if と同じ段にあるものだけ
        bool cont = token->kind == TK_KEYWORD && (token->keyword == KW_ELSE || token->keyword == KW_ELIF)
            && (!token_starts_line(token) || line_indent_of(token) == line_indent_of(hdr));
        if (!cont) {
            break;
        }
    }
    member_guard = outer;
}

// クラス本体を `:` ＋インデント形式で読む。現在のトークンが `:`
// であることが前提。parsing_klass は呼び出し側（class_decl）が
// 設定済み。文の suite（suite_body）と対になる、メンバ版の読み取り
static void class_colon_body(Function** cur, Class* klass, int* offset, Token* hdr) {
    Token* colon = token;
    expect(":");
    // 1行形: `:` の同じ行にメンバを並べる
    if (token->line == colon->line) {
        int attempts = 0;
        while (token->kind != TK_EOF && !token_is_char(token, '}')) {
            attempts++;
            class_member(cur, klass, offset);
            if (token_starts_line(token)) {
                break;
            }
        }
        if (attempts == 0) {
            error_at(token_start(colon), token_end(colon), "`:`の後にメンバがありません");
        }
        return;
    }
    if (token->kind == TK_EOF) {
        error_at(token_start(colon), token_end(colon), "`:`の後にメンバがありません");
    }
    int ref = line_indent_of(hdr);
    int member_indent = line_indent_of(token);
    if (member_indent <= ref) {
        char* actual = token_text(token);
        if (actual) {
            error_at(token_start(token), token_end(token), "インデントされたブロックが必要ですが、%sが見つかりました", actual);
        } else {
            error_at(token_start(token), token_end(token), "インデントされたブロックが必要ですが、ファイルの末尾に達しました");
        }
    }
    int attempts = 0;
    while (true) {
        if (token->kind == TK_EOF || token_is_char(token, '}')) {
            break;
        }
        if (token_starts_line(token)) {
            int ind = line_indent_of(token);
            if (ind < member_indent) {
                // suite_body と同じく、頭の行より深い段への
                // dedent はどの段にも一致しないためエラーにする
                if (ind > ref) {
                    error_at(token_start(token), token_end(token), "インデントが揃っていません");
                }
                break;
            }
            if (ind > member_indent) {
                error_at(token_start(token), token_end(token), "インデントが揃っていません");
            }
        }
        attempts++;
        if (!error_capture_enabled()) {
            class_member(cur, klass, offset);
            continue;
        }
        // キャプチャ有効時: メンバの解析に失敗したら、そのメンバを
        // 捨てて境界まで読み飛ばし、次のメンバから再開する
        jmp_buf jb;
        LVar* saved_locals = locals;
        Node* saved_guard = member_guard;
        LVar* saved_globals = globals;
        LambdaParse* saved_lambda = lambda_stack;
        FnCtx* saved_ctx = fn_ctx;
        ExprCtx saved_ectx;
        expr_ctx_save(&saved_ectx);
        int saved_cal_depth = call_arg_lambda_depth;
        int saved_ctx_depth = block_ctx_depth;
        jmp_buf* saved_recover = error_capture_set_recover(&jb);
        if (setjmp(jb) == 0) {
            class_member(cur, klass, offset);
            error_capture_set_recover(saved_recover);
        } else {
            error_capture_set_recover(saved_recover);
            locals = saved_locals;
            member_guard = saved_guard;
            globals = saved_globals;
            lambda_stack = saved_lambda;
            fn_ctx = saved_ctx;
            expr_ctx_restore(&saved_ectx);
            call_arg_lambda_depth = saved_cal_depth;
            // 失敗したメンバが文脈を積んだまま戻ってきた場合に備え、
            // メンバを読み始める前の深さへ巻き戻す
            block_ctx_depth = saved_ctx_depth;
            if (token->kind == TK_EOF) {
                break;
            }
            skip_suite_rest(member_indent);
        }
    }
    if (attempts == 0) {
        error_at(token_start(colon), token_end(colon), "`:`の後にメンバがありません");
    }
}

static char* pending_lang_attr;

static bool is_value_class_start(Token* t) {
    return t && t->kind == TK_IDENT && t->len == 5 && !memcmp(t->str, "value", 5)
        && t->next && t->next->kind == TK_KEYWORD && t->next->keyword == KW_CLASS;
}

static void class_decl(Function** cur) {
    bool is_value = false;
    if (is_value_class_start(token)) {
        is_value = true;
        token = token->next;
    }
    consume_keyword(KW_CLASS);
    Token* tok = consume_ident();
    if (!tok) {
        error_at(token_start(token), token_end(token), "クラス名が必要ですが、%s", token_found_text(token));
    }
    Class* klass = register_class(tok->str, tok->len);
    if (pending_lang_attr) {
        klass->lang_attr = pending_lang_attr;
        pending_lang_attr = NULL;
    }
    // 同名クラスの再定義はエラー。先行スキャンの仮登録では
    // declared は立たないので、ここで初めて宣言されたものだけが通る。
    // prelude のクラスも宣言済みのため、利用者が同名を再定義しても
    // ここで止まる。最初の宣言が同じソース内にあれば行も併記する
    if (klass->declared) {
        Token* first = klass->decl_tok;
        bool same_src = false;
        if (first && first->str && src) {
            uintptr_t p = (uintptr_t)first->str;
            uintptr_t lo = (uintptr_t)src;
            uintptr_t hi = lo + (uintptr_t)strlen(src);
            same_src = p >= lo && p + (uintptr_t)first->len <= hi;
        }
        if (same_src) {
            error_at(token_start(tok), token_end(tok), "クラス`%.*s`は既に定義されています（%d行目）", tok->len, tok->str, first->line);
        } else {
            error_at(token_start(tok), token_end(tok), "クラス`%.*s`は既に定義されています", tok->len, tok->str);
        }
    }
    if (find_alias(tok->str, tok->len)) {
        error_at(token_start(tok), token_end(tok), "クラス`%.*s`は既に定義されています", tok->len, tok->str);
    }
    klass->declared = true;
    klass->from_prelude = spell_loading_prelude;
    klass->is_value = is_value;
    klass->decl_tok = tok;
    member_guard = NULL;
    if (consume("<")) {
        parse_tparams(klass);
    }
    int offset = 0;
    parsing_klass = klass;
    if (token->kind == TK_SYMBOL && token->len == 1 && token->str[0] == ':') {
        class_colon_body(cur, klass, &offset, tok);
        parsing_klass = NULL;
        return;
    }
    expect("{");
    while (!consume("}")) {
        if (!error_capture_enabled()) {
            class_member(cur, klass, &offset);
            continue;
        }
        // キャプチャ有効時: メンバ（フィールド・メソッド）の解析に
        // 失敗したら、そのメンバを捨てて境界まで読み飛ばし、次の
        // メンバから再開する。本体内の文の失敗は parse_stmt_list 側で
        // 処理されるため、ここへ来るのは宣言部分の失敗だけ
        jmp_buf jb;
        LVar* saved_locals = locals;
        Node* saved_guard = member_guard;
        LVar* saved_globals = globals;
        LambdaParse* saved_lambda = lambda_stack;
        FnCtx* saved_ctx = fn_ctx;
        ExprCtx saved_ectx;
        expr_ctx_save(&saved_ectx);
        int saved_cal_depth = call_arg_lambda_depth;
        int saved_ctx_depth = block_ctx_depth;
        jmp_buf* saved_recover = error_capture_set_recover(&jb);
        if (setjmp(jb) == 0) {
            class_member(cur, klass, &offset);
            error_capture_set_recover(saved_recover);
        } else {
            error_capture_set_recover(saved_recover);
            locals = saved_locals;
            member_guard = saved_guard;
            globals = saved_globals;
            lambda_stack = saved_lambda;
            fn_ctx = saved_ctx;
            expr_ctx_restore(&saved_ectx);
            call_arg_lambda_depth = saved_cal_depth;
            // 失敗したメンバが文脈を積んだまま戻ってきた場合に備え、
            // メンバを読み始める前の深さへ巻き戻す
            block_ctx_depth = saved_ctx_depth;
            if (at_eof()) {
                break;
            }
            skip_to_stmt_boundary(false);
        }
    }
    parsing_klass = NULL;
}

// クラス本体のメンバを1つ読む（メソッド定義またはフィールド宣言）
typedef struct {
    bool is_inline;
    bool unchecked;
    bool property;
    bool memo;
    Token* memo_tok;
    char* intrinsic;
    char* doc;
    char* lang;
    int cfg_debug; // 0 = unset, 1 = cfg(debug), -1 = cfg(not(debug))
} ParsedAttrs;

// 属性記法 `#[...]` を読む。`@` 系繰り返し糖衣とは完全に分離する。
static ParsedAttrs parse_attrs(void) {
    ParsedAttrs attrs = {0};
    while (consume("#[")) {
        Token* name = consume_ident();
        if (!name) {
            error_at(token_start(token), token_end(token), "属性名が必要です");
        }
        bool is_doc = name->len == 3 && !memcmp(name->str, "doc", 3);
        if (name->len == 6 && !memcmp(name->str, "inline", 6)) {
            attrs.is_inline = true;
        } else if (spell_loading_prelude && name->len == 9 && !memcmp(name->str, "unchecked", 9)) {
            attrs.unchecked = true;
        } else if (name->len == 8 && !memcmp(name->str, "property", 8)) {
            attrs.property = true;
        } else if (name->len == 4 && !memcmp(name->str, "memo", 4)) {
            attrs.memo = true;
            attrs.memo_tok = name;
        } else if ((name->len == 9 && !memcmp(name->str, "intrinsic", 9))
                || (name->len == 4 && !memcmp(name->str, "lang", 4)) || is_doc) {
            expect("(");
            if (token->kind != TK_STR) {
                error_at(token_start(token), token_end(token), "属性の引数は文字列リテラルにしてください");
            }
            if (is_doc && attrs.doc) {
                error_at(token_start(name), token_end(name), "`#[doc]`は1つだけ付けられます");
            }
            if (is_doc && memchr(token->str, '\0', token->len)) {
                error_at(token_start(token), token_end(token), "`#[doc]`の説明には NUL を含められません");
            }
            char* s = malloc(token->len + 1);
            memcpy(s, token->str, token->len);
            s[token->len] = '\0';
            if (is_doc) {
                attrs.doc = s;
            } else if (name->len == 4) {
                attrs.lang = s;
            } else {
                attrs.intrinsic = s;
            }
            token = token->next;
            expect(")");
        } else if (name->len == 3 && !memcmp(name->str, "cfg", 3)) {
            expect("(");
            if (consume_keyword(KW_NOT)) {
                expect("(");
                Token* inner = consume_ident();
                if (!inner || inner->len != 5 || memcmp(inner->str, "debug", 5)) {
                    error_at(token_start(token), token_end(token), "未対応の cfg(not(...)) 条件です");
                }
                expect(")");
                attrs.cfg_debug = -1;
            } else {
                Token* cond = consume_ident();
                if (!cond) {
                    error_at(token_start(token), token_end(token), "cfg 属性の条件が必要です");
                }
                if (cond->len == 5 && !memcmp(cond->str, "debug", 5)) {
                    attrs.cfg_debug = 1;
                } else {
                    error_at(token_start(cond), token_end(cond), "未対応の cfg 条件`%.*s`です", cond->len, cond->str);
                }
            }
            expect(")");
        } else {
            error_at(token_start(name), token_end(name), "不明な属性`%.*s`です", name->len, name->str);
        }
        expect("]");
    }
    return attrs;
}

static bool attr_cfg_enabled(ParsedAttrs attrs) {
    if (attrs.cfg_debug == 1) {
        return spell_debug_mode;
    }
    if (attrs.cfg_debug == -1) {
        return !spell_debug_mode;
    }
    return true;
}

static void apply_attrs(Function* fn, ParsedAttrs attrs) {
    fn->lang_attr = attrs.lang;
    fn->memo = attrs.memo;
    fn->attr_property = attrs.property;
    fn->attr_inline = attrs.is_inline;
    fn->attr_unchecked = attrs.unchecked;
    fn->attr_intrinsic = attrs.intrinsic;
    fn->attr_doc = attrs.doc;
    fn->attr_cfg_debug = attrs.cfg_debug;
}

static bool token_is_symbol(Token* t, char* symbol);

static void class_member(Function** cur, Class* klass, int* offset) {
    // 空の区切り（余分な `;`）は読み飛ばす。`}` は class_decl 側が消費する
    while (consume(";")) {
    }
    if (token->kind == TK_SYMBOL && token->len == 1 && token->str[0] == '}') {
        return;
    }
    if (token->kind == TK_KEYWORD && token->keyword == KW_IF) {
        class_if(cur, klass, offset);
        return;
    }
    if (token->kind == TK_IDENT && token->len == 4 && !memcmp(token->str, "pass", 4)
            && (!token->next || token->next->kind == TK_EOF || token->next->line > token->line
                || token_is_char(token->next, ';') || token_is_char(token->next, '}'))) {
        token = token->next;
        if (token_is_char(token, ';')) {
            token = token->next;
        }
        return;
    }
    if (token_is_symbol(token, "#[")) {
        ParsedAttrs attrs = parse_attrs();
        if (attrs.memo) {
            error_at(token_start(attrs.memo_tok), token_end(attrs.memo_tok),
                     "`#[memo]`は%sには付けられません。トップレベルの関数にだけ付けられます",
                     token->kind == TK_KEYWORD && token->keyword == KW_DEF ? "メソッド" : "クラスのメンバ");
        }
        if (token->kind == TK_KEYWORD && token->keyword == KW_DEF) {
            Function* prev = *cur;
            (*cur)->next = function(klass);
            *cur = (*cur)->next;
            (*cur)->guard = member_guard;
            apply_attrs(*cur, attrs);
            if (attrs.property && (*cur)->nparams != 1) {
                Token* t = (*cur)->name_tok;
                error_at(token_start(t), token_end(t), "`#[property]`は self 以外の引数が無いメソッドにだけ付けられます");
            }
            if (!attr_cfg_enabled(attrs)) {
                prev->next = (*cur)->next;
                *cur = prev;
            }
            return;
        }
        error_at(token_start(token), token_end(token), "属性 `#[...]` の後には `def` が必要です");
    }
    if (token->kind == TK_KEYWORD && token->keyword == KW_DEF) {
        (*cur)->next = function(klass);
        *cur = (*cur)->next;
        (*cur)->guard = member_guard;
        return;
    }
    // 廃止した `memo def` / `memo :f(...)` をメソッドに書いた場合は、
    // フィールド宣言として読み違える前に案内を出す
    // （キャプチャ継続時は通常のメソッドとして読み進める）
    if (legacy_memo_ahead()) {
        error_at(token_start(token), token_end(token),
                 "`%s`は廃止されました。`#[memo]`はトップレベルの関数にだけ付けられ、メソッドには付けられません",
                 legacy_memo_form());
        token = token->next;
        consume(":");
        (*cur)->next = function(klass);
        *cur = (*cur)->next;
        return;
    }
    // フィールド名の前でだけ可視性修飾子として扱う。
    bool is_private = false;
    if (token->kind == TK_IDENT && token->next->kind == TK_IDENT
            && token->next->line == token->line) {
        is_private = token->len == 7 && !memcmp(token->str, "private", 7);
        if (is_private || (token->len == 6 && !memcmp(token->str, "public", 6))) {
            token = token->next;
        }
    }
    Token* field_tok = consume_ident();
    if (!field_tok) {
        error_at(token_start(token), token_end(token), "フィールド名が必要ですが、%s", token_found_text(token));
    }
    for (Field* f = klass->fields; f; f = f->next) {
        // クラス本体の `if` で分かれたフィールドは、実体化で照合する
        if (!f->guard && !member_guard
                && f->len == field_tok->len && !memcmp(f->name, field_tok->str, f->len)) {
            error_at(token_start(field_tok), token_end(field_tok), "フィールド`%.*s`は既に定義されています", field_tok->len, field_tok->str);
        }
    }
    expect(":");
    Field* field = calloc(1, sizeof(Field));
    field->name = field_tok->str;
    field->len = field_tok->len;
    field->is_private = is_private;
    field->guard = member_guard;
    field->type = parse_type();
    field->offset = *offset;
    *offset += layout_field_bytes(field->type);
    field->next = klass->fields;
    klass->fields = field;
    expect_stmt_end("フィールド");
}

// 宣言より前の注釈でも型引数を検証できるよう、型パラメータの並びを
// 先に読む。書き間違いはここでは報告せず、class_decl に任せる
static void prescan_tparams(Class* klass, Token* begin) {
    int count = 0;
    for (Token* t = begin; t->kind != TK_EOF; t = t->next) {
        if (t->kind == TK_IDENT && (t == begin || token_is_char(t->prev, ','))) {
            if (count < MAX_TPARAMS) {
                klass->tparams[count] = t->str;
                klass->tparam_lens[count] = t->len;
                klass->tparam_is_num[count] = token_is_char(t->next, ':');
                klass->tparam_min[count] = 0;
                klass->tparam_max[count] = LONG_MAX;
            }
            count++;
        } else if (token_is_char(t, '>') || token_is_char(t, '{') || token_is_char(t, ';')) {
            break;
        }
    }
    // 個数は丸めずに記録する。上限超えの宣言では、注釈側の個数検証で
    // 隠さず class_decl 側の上限エラーを出させるため
    klass->tparam_count = count;
}

static bool token_is_symbol(Token* t, char* symbol) {
    int len = strlen(symbol);
    return t->kind == TK_SYMBOL && t->len == len && !memcmp(symbol, t->str, t->len);
}

// ---- 複数テストケースのセクション（TESTCASE / @@） ----
// ファイルの先頭（実行文より前）に1回だけ置けるマーカー。以後の
// トップレベル文は「ケース本体」として合成関数 __spell_testcase の
// 本体になり、マーカー位置には「入力から T を読み、本体を T 回呼ぶ」
// 駆動文が置かれる。本体の文は @@ なしのプログラムと同じトップレベル
// 文として読むため、代入した名前はグローバルになり、def から読め、
// `rw` で書ける。どの関数からも使われない変数は、@@ なしの場合と
// 同じく本体のローカルへ格下げする。グローバルのまま残った変数は、
// ケースが終わるたびに解放してゼロへ戻す（ND_CASE_RESET）。本体を
// 関数化することで、ケース本体の中の `<-`（値なし）はその回を終える
// return になる

// マーカーの直後が文の終わり（EOF・`;`・`}`・改行）かどうか
static bool marker_end_follows(Token* marker, Token* next) {
    if (next->kind == TK_EOF) {
        return true;
    }
    if (next->kind == TK_SYMBOL && next->len == 1
            && (next->str[0] == ';' || next->str[0] == '}')) {
        return true;
    }
    return next->line > marker->line;
}

// 現在のトークンが TESTCASE / @@ マーカーなら、そのトークンを返す
// （消費はしない）。マーカーはトップレベル文頭の単独形だけ:
// TESTCASE は識別子として読まれるため、代入や式の中の TESTCASE は
// ここに掛からない。@@ は2つの `@` が隣接している場合だけを指す
// （`@ @` は従来どおりループ糖衣の解析へ進み、エラーになる）
static Token* testcase_marker_ahead() {
    Token* t = token;
    if (t->kind == TK_IDENT && t->len == 8 && !memcmp(t->str, "TESTCASE", 8)
            && marker_end_follows(t, t->next)) {
        return t;
    }
    if (t->kind == TK_SYMBOL && t->len == 1 && t->str[0] == '@'
            && t->next->kind == TK_SYMBOL && t->next->len == 1
            && t->next->str[0] == '@' && t->next->str == t->str + 1
            && marker_end_follows(t, t->next->next)) {
        return t;
    }
    return NULL;
}

// マーカー（と、あれば直後の `;`）を消費する
static void consume_testcase_marker(Token* marker) {
    if (marker->len == 8) {
        token = token->next;
    } else {
        token = token->next->next;
    }
    if (token->kind == TK_SYMBOL && token->len == 1 && token->str[0] == ';') {
        token = token->next;
    }
}

// マーカー位置と駆動文のスロットを記録する。本体の分離は構文解析で行う。
static void append_testcase_driver(Node** stmt_cur, Token* mtok) {
    Node* node = create_node(ND_TESTCASE_DRIVER);
    node->tok = mtok;
    register_any();
    node->offset = locals->offset;
    register_any();
    node->idx_offset = locals->offset;
    register_any();
    node->place_offset = locals->offset;
    (*stmt_cur)->next = node;
    *stmt_cur = node;
}

// def / class の解析中は、合成関数のローカル名とフレームを退避する。
static void parse_toplevel_def(Function** cur, bool is_class) {
    LVar* saved_locals = locals;
    int saved_hw = locals_hw;
    ScopeMark* saved_marks = scope_marks;
    scope_marks = NULL;
    if (is_class) {
        class_decl(cur);
    } else {
        (*cur)->next = function(NULL);
        *cur = (*cur)->next;
    }
    locals = saved_locals;
    locals_hw = saved_hw;
    scope_marks = saved_marks;
}

// 廃止した `memo def` / `memo :f(...)`（現在の書き方は `#[memo]`）。
// `memo` は通常の識別子なので、同じ行に `def` か、コロン形の関数定義
// （`:名前(`）が続く場合だけ真にする。注釈つき変数 `memo: int = 5` は
// `(` が続かないため当たらず、単独の `memo` 文の次の行に def が来る
// 形も、同じ行の条件で文として読まれる
static bool legacy_memo_ahead(void) {
    Token* t = token;
    if (t->kind != TK_IDENT || t->len != 4 || memcmp(t->str, "memo", 4)) {
        return false;
    }
    Token* n = t->next;
    if (!n || n->line != t->line) {
        return false;
    }
    if (n->kind == TK_KEYWORD && n->keyword == KW_DEF) {
        return true;
    }
    return token_is_char(n, ':') && n->next && n->next->kind == TK_IDENT
        && n->next->next && token_is_char(n->next->next, '(');
}

// 案内に出す、書かれていた形（legacy_memo_ahead が真のときに使う）
static const char* legacy_memo_form(void) {
    return token_is_char(token->next, ':') ? "memo :f(...)" : "memo def";
}

// 文の位置の属性。属性を付けられるのはトップレベルの関数・クラスと
// メソッドだけなので、ローカル def などに付けた場合はここで断る
static void reject_stmt_attrs(void) {
    Token* start = token;
    ParsedAttrs attrs = parse_attrs();
    if (attrs.memo) {
        error_at(token_start(attrs.memo_tok), token_end(attrs.memo_tok),
                 "`#[memo]`はトップレベルの関数にだけ付けられます（ローカル def や文には付けられません）");
    } else {
        error_at(token_start(start), token_end(start),
                 "属性 `#[...]` はトップレベルの関数・クラスとメソッドにだけ付けられます");
    }
}

// トップレベルの項目を1つ読む（クラス定義・関数定義・文）
static bool ident_tok_eq(Token* t, const char* s) {
    int n = (int)strlen(s);
    return t && t->kind == TK_IDENT && t->len == n && !memcmp(t->str, s, n);
}

static char* dup_slice(const char* s, int len) {
    char* out = malloc(len + 1);
    memcpy(out, s, len);
    out[len] = '\0';
    return out;
}

static char* parse_module_path(Token* start) {
    Token* first = consume_ident();
    if (!first) {
        error_at(token_start(start), token_end(start), "モジュール名が必要です");
    }
    size_t cap = (size_t)first->len + 1;
    char* path = malloc(cap);
    memcpy(path, first->str, first->len);
    size_t len = (size_t)first->len;
    path[len] = '\0';
    while (token->line == first->line && consume(".")) {
        Token* part = consume_ident();
        if (!part) {
            error_at(token_start(token), token_end(token), "`.` の後にモジュール名が必要です");
        }
        size_t need = len + 1 + (size_t)part->len + 1;
        path = realloc(path, need);
        path[len++] = '.';
        memcpy(path + len, part->str, part->len);
        len += (size_t)part->len;
        path[len] = '\0';
    }
    return path;
}

static bool try_parse_import(void) {
    if (ident_tok_eq(token, "import") && token->next && token->next->line == token->line
            && token->next->kind == TK_IDENT) {
        Token* kw = token;
        token = token->next;
        char* mod = parse_module_path(kw);
        if (token->line == kw->line && ident_tok_eq(token, "as")) {
            token = token->next;
            Token* alias = consume_ident();
            if (!alias) {
                error_at(token_start(token), token_end(token), "`as` の後に別名が必要です");
            }
        }
        if (token_is_char(token, ';')) {
            token = token->next;
        }
        spell_record_import(mod, true, NULL, kw);
        return true;
    }
    if (ident_tok_eq(token, "from") && token->next && token->next->line == token->line
            && token->next->kind == TK_IDENT) {
        // `from = ...` など変数代入と区別するため、モジュール名の後に `import` が続くか先読みする
        Token* scan = token->next;
        int line = token->line;
        while (scan->line == line && scan->kind == TK_IDENT) {
            scan = scan->next;
            if (scan->line == line && token_is_char(scan, '.')) {
                scan = scan->next;
                continue;
            }
            break;
        }
        if (scan->line != line || !ident_tok_eq(scan, "import")) {
            return false;
        }
        Token* kw = token;
        token = token->next;
        char* mod = parse_module_path(kw);
        token = token->next; // consume `import`
        if (token->line == kw->line && consume("*")) {
            if (token_is_char(token, ';')) {
                token = token->next;
            }
            spell_record_import(mod, true, NULL, kw);
            return true;
        }
        ImportName* head = NULL;
        ImportName** tail = &head;
        while (true) {
            Token* name = consume_ident();
            if (!name) {
                error_at(token_start(token), token_end(token), "インポートする名前が必要です");
            }
            char* alias = NULL;
            if (token->line == kw->line && ident_tok_eq(token, "as")) {
                token = token->next;
                Token* atok = consume_ident();
                if (!atok) {
                    error_at(token_start(token), token_end(token), "`as` の後に別名が必要です");
                }
                alias = dup_slice(atok->str, atok->len);
            }
            ImportName* item = calloc(1, sizeof(ImportName));
            item->name = dup_slice(name->str, name->len);
            item->alias = alias;
            *tail = item;
            tail = &item->next;
            if (token->line == kw->line && consume(",")) {
                continue;
            }
            break;
        }
        if (token_is_char(token, ';')) {
            token = token->next;
        }
        spell_record_import(mod, false, head, kw);
        return true;
    }
    return false;
}

static void parse_top_item(Function** cur, Node** stmt_cur) {
    if (try_parse_import()) {
        return;
    }
    Token* mtok = testcase_marker_ahead();
    if (mtok) {
        if (tc_active) {
            error_at(token_start(mtok), token_end(mtok),
                     "`TESTCASE` / `@@`マーカーは1回だけ書けます");
        }
        if (tc_exec_seen) {
            error_at(token_start(mtok), token_end(mtok),
                     "`TESTCASE` / `@@`マーカーは実行文より前（ファイルの先頭）に書いてください。"
                     "`def` / `class` / `import` はマーカーの前に置けます");
        }
        consume_testcase_marker(mtok);
        tc_marker_tok = mtok;
        is_top_level = true;
        append_testcase_driver(stmt_cur, mtok);
        is_top_level = false;
        tc_active = true;
        // 以後の文は合成関数の本体として専用のフレームに読む
        // （名前はグローバル、スロットは本体のフレーム）
        locals = NULL;
        scope_reset();
        return;
    }
    ParsedAttrs attrs = {0};
    bool has_attrs = token_is_symbol(token, "#[");
    if (has_attrs) {
        attrs = parse_attrs();
        if (attrs.property) {
            error_at(token_start(token), token_end(token), "`#[property]`はクラスのメソッドにだけ付けられます");
        }
    }
    if (legacy_memo_ahead()) {
        bool colon = token_is_char(token->next, ':');
        Token* name = token->next->next;
        int len = name->kind == TK_IDENT ? name->len : 0;
        error_at(token_start(token), token_end(token),
                 "`%s`は廃止されました。`#[memo] %s%.*s(...)`のように`#[memo]`属性を使ってください",
                 legacy_memo_form(), colon ? ":" : "def ", len, name->str);
    }
    bool is_def = (token->kind == TK_KEYWORD && token->keyword == KW_DEF) || token_is_char(token, ':');
    if (has_attrs && !is_def && !attrs.memo && !attrs.doc && attrs.lang
            && (is_value_class_start(token) || (token->kind == TK_KEYWORD && token->keyword == KW_CLASS))) {
        pending_lang_attr = attrs.lang;
        parse_toplevel_def(cur, true);
        pending_lang_attr = NULL;
        return;
    }
    if (is_def) {
        consume(":");
        Function* prev = *cur;
        parse_toplevel_def(cur, false);
        if (has_attrs) {
            apply_attrs(*cur, attrs);
            if (!attr_cfg_enabled(attrs)) {
                prev->next = (*cur)->next;
                *cur = prev;
            }
        }
        return;
    }
    if (attrs.memo) {
        error_at(token_start(attrs.memo_tok), token_end(attrs.memo_tok),
                 "`#[memo]`はトップレベルの関数にだけ付けられます");
    }
    if (has_attrs) {
        error_at(token_start(token), token_end(token), "属性 `#[...]` の後には `def` が必要です");
    }
    if (alias_decl_at(token)) {
        alias_decl();
    } else if (is_enum_decl_start(token)) {
        enum_decl();
    } else if (is_value_class_start(token)
            || (token->kind == TK_KEYWORD && token->keyword == KW_CLASS)) {
        parse_toplevel_def(cur, true);
    } else if (tc_active) {
        is_top_level = true;
        tc_body_cur->next = stmt();
        is_top_level = false;
        tc_body_cur = tc_body_cur->next;
        if (locals_hw > tc_body_hw) {
            tc_body_hw = locals_hw;
        }
    } else {
        tc_exec_seen = true;
        is_top_level = true;
        (*stmt_cur)->next = stmt();
        *stmt_cur = (*stmt_cur)->next;
        is_top_level = false;
    }
}

// ---- どの関数も使わないトップレベル変数は main のローカルにする ----
typedef struct Promoted Promoted;
struct Promoted {
    char* name;
    int len;
    int offset;
    Promoted* next;
};

static Promoted* find_promoted(Promoted* list, const char* name, int len) {
    for (Promoted* p = list; p; p = p->next) {
        if (p->len == len && !memcmp(p->name, name, len)) {
            return p;
        }
    }
    return NULL;
}

static void promote_walk(Node* n, Promoted** list, int* end, StrMap* seen) {
    for (; n; n = n->next) {
        if (n->kind == ND_LAMBDA) {
            continue;
        }
        if (n->kind == ND_GVAR && n->name && !str_map_get(seen, n->name, n->len)) {
            // 最初の出現が束縛でない名前は、0 初期化のグローバルのままにする
            Token first = {.str = n->name, .len = n->len};
            str_map_put(seen, n->name, n->len, n);
            if (!n->gvar_decl) {
                Token* keep = calloc(1, sizeof(Token));
                *keep = first;
                set_add(&names_used_by_funcs, keep);
            }
        }
        if (n->kind == ND_GVAR && n->name
                && !set_has(&names_used_by_funcs, n->name, n->len)
                && !set_has(&prelude_globals, n->name, n->len)
                && set_has(&names_declared_top, n->name, n->len)) {
            Promoted* p = find_promoted(*list, n->name, n->len);
            if (!p && layout_frame_slot_index(*end) < 900) {
                p = calloc(1, sizeof(Promoted));
                p->name = n->name;
                p->len = n->len;
                p->offset = *end > 0 ? layout_next_frame_offset(*end) : layout_frame_slot_offset(1);
                *end = p->offset;
                p->next = *list;
                *list = p;
            }
            if (p) {
                n->kind = ND_LVAR;
                n->offset = p->offset;
            }
        }
        // 入力文の制約（then）は、対象（body）を束縛した後に読む
        Node* then = n->kind == ND_INPUT_STMT ? NULL : n->then;
        Node* after = n->kind == ND_INPUT_STMT ? n->then : NULL;
        Node* children[] = { n->left_child, n->right_child, n->cond, then, n->els,
                             n->init, n->inc, n->body, after, n->args, n->named_args, n->unpack_stmt,
                             n->proof_string_scan_body };
        for (size_t i = 0; i < sizeof(children) / sizeof(*children); i++) {
            promote_walk(children[i], list, end, seen);
        }
        for (int i = 0; n->input_dims && i < n->array_len; i++) {
            promote_walk(n->input_dims[i].placeholder, list, end, seen);
        }
    }
}

static bool parse_subtree_has_placeholder(Node* n) {
    if (!n || n->kind == ND_LAMBDA) {
        return false;
    }
    if (n->kind == ND_PLACEHOLDER) {
        return true;
    }
    Node* children[] = { n->left_child, n->right_child, n->cond, n->then, n->els,
                         n->init, n->inc, n->body, n->args, n->named_args, n->unpack_stmt };
    for (size_t i = 0; i < sizeof(children) / sizeof(*children); i++) {
        for (Node* c = children[i]; c; c = c->next) {
            if (parse_subtree_has_placeholder(c)) {
                return true;
            }
        }
    }
    return false;
}

static void mark_all_gvars_used(Node* n) {
    if (!n || n->kind == ND_LAMBDA) {
        return;
    }
    if (n->kind == ND_GVAR && n->tok) {
        set_add(&names_used_by_funcs, n->tok);
    }
    Node* children[] = { n->left_child, n->right_child, n->cond, n->then, n->els,
                         n->init, n->inc, n->body, n->args, n->named_args, n->unpack_stmt };
    for (size_t i = 0; i < sizeof(children) / sizeof(*children); i++) {
        for (Node* c = children[i]; c; c = c->next) {
            mark_all_gvars_used(c);
        }
    }
}

// トップレベルの式に現れるプレースホルダラムダ候補が参照するグローバル変数は、
// 明示ラムダ `x => ...` と同じく main のローカルへ格下げせずグローバルに保つ
// （大きな配列の値コピー捕捉を避け、`x => ...` と意味論・性能を一致させるため）
static void mark_placeholder_gvars(Node* list) {
    for (Node* n = list; n; n = n->next) {
        if (n->kind == ND_LAMBDA) {
            continue;
        }
        if (n->kind == ND_ASSIGN || n->kind == ND_MULTIASSIGN || n->kind == ND_EXCHANGE
                || n->kind == ND_IF || n->kind == ND_WHILE || n->kind == ND_FOR
                || n->kind == ND_BLOCK || n->kind == ND_RETURN || n->kind == ND_ASSERT
                || n->kind == ND_MATCH || n->kind == ND_INPUT_STMT || n->kind == ND_INPUT_COUNT
                || n->kind == ND_PRINT_SUGAR || n->kind == ND_EXIT_SUGAR || n->kind == ND_YN_SUGAR
                || n->kind == ND_ARRAY || n->kind == ND_TUPLE || n->kind == ND_DICTLIT) {
            Node* children[] = { n->left_child, n->right_child, n->cond, n->then, n->els,
                                 n->init, n->inc, n->body, n->args, n->named_args, n->unpack_stmt };
            for (size_t i = 0; i < sizeof(children) / sizeof(*children); i++) {
                mark_placeholder_gvars(children[i]);
            }
            continue;
        }
        if (n->kind == ND_MCALL) {
            mark_placeholder_gvars(n->left_child);
            for (Node* a = n->args; a; a = a->next) {
                if (parse_subtree_has_placeholder(a)) {
                    mark_all_gvars_used(a);
                } else {
                    mark_placeholder_gvars(a);
                }
            }
            continue;
        }
        if (n->kind == ND_FUNCALL || n->kind == ND_VCALL) {
            if (n->kind == ND_VCALL) {
                mark_placeholder_gvars(n->left_child);
            }
            for (Node* a = n->args; a; a = a->next) {
                if (a->kind == ND_MCALL && !parse_subtree_has_placeholder(a->left_child)) {
                    mark_placeholder_gvars(a);
                } else if (parse_subtree_has_placeholder(a)) {
                    mark_all_gvars_used(a);
                } else {
                    mark_placeholder_gvars(a);
                }
            }
            mark_placeholder_gvars(n->named_args);
            continue;
        }
        if (parse_subtree_has_placeholder(n)) {
            mark_all_gvars_used(n);
        } else {
            Node* children[] = { n->left_child, n->right_child, n->cond, n->then, n->els,
                                 n->init, n->inc, n->body, n->args, n->named_args, n->unpack_stmt };
            for (size_t i = 0; i < sizeof(children) / sizeof(*children); i++) {
                mark_placeholder_gvars(children[i]);
            }
        }
    }
}

static int promote_top_vars(Node* block, int frame_end, Promoted** out_list) {
    mark_placeholder_gvars(block);
    Promoted* list = NULL;
    int end = frame_end > 0 ? frame_end : 0;
    StrMap seen = {0};
    promote_walk(block, &list, &end, &seen);
    str_map_free(&seen);
    if (out_list) {
        *out_list = list;
    }
    return list ? layout_next_frame_offset(end) : frame_end;
}

void spell_prescan_classes(Token* head_t) {
    for (Token* t = head_t; t->kind != TK_EOF; t = t->next) {
        bool is_val = false;
        if (is_value_class_start(t) || is_enum_decl_start(t)) {
            if (is_enum_decl_start(t)) {
                Class* klass = register_class(t->next->str, t->next->len);
                klass->is_enum = true;
                if (token_is_symbol(t->next->next, "<")) {
                    prescan_tparams(klass, t->next->next->next);
                }
                continue;
            }
            is_val = true;
            t = t->next;
        }
        if (t->kind == TK_KEYWORD && t->keyword == KW_CLASS && t->next->kind == TK_IDENT) {
            Class* klass = register_class(t->next->str, t->next->len);
            if (is_val) klass->is_value = true;
            // 型パラメータも先に登録しておく。宣言より前の注釈（前方参照）でも
            // 型引数の個数を検証できるようにするため
            if (token_is_symbol(t->next->next, "<")) {
                prescan_tparams(klass, t->next->next->next);
            }
        } else if (alias_decl_at(t)) {
            register_alias(t);
        }
    }
}

Function* program() {
    locals = NULL;
    scope_reset();
    top_max_offset = 0;
    set_clear(&names_used_by_funcs);
    set_clear(&names_declared_top);
    rw_pending = NULL;
    unbound_reads = NULL;
    fn_ctx = NULL;
    rw_head = false;
    // TESTCASE セクションの状態はプログラムごとに初期化。ケースの終わりに
    // 解放するグローバルの一覧（case_reset_vars）は、import された利用者
    // モジュールの program() をまたいで残す（初期化は driver.c の入口で行う）
    tc_active = false;
    tc_exec_seen = false;
    tc_body_head.next = NULL;
    tc_body_cur = &tc_body_head;
    tc_body_hw = 0;
    tc_marker_tok = NULL;
    Token* head_t = token;
    spell_prescan_classes(head_t);
    // トップレベル関数の名前も先に登録しておく。関数参照（関数名を値として
    // 使う）が、定義より前の位置からでも解決できるようにするため。
    // 波括弧の深さ0にある def 名と `:` 形の関数名だけを対象にする。
    // `:` ＋インデント形式のクラスは波括弧を開かないため、その本体
    // （メソッド定義）まで深さ0に見えてしまう。クラス行のインデントを
    // 覚えておき、本体の中では登録しない（波括弧形式のクラスで
    // メソッド名が登録されないのと同じ扱いにする）
    int depth = 0;
    int class_indent = -1;
    for (Token* t = head_t; t->kind != TK_EOF; t = t->next) {
        if (class_indent >= 0 && t->prev && t->line > t->prev->line && line_indent_of(t) <= class_indent) {
            class_indent = -1;
        }
        if (token_is_symbol(t, "{")) {
            depth++;
            continue;
        }
        if (token_is_symbol(t, "}")) {
            depth--;
            continue;
        }
        if (depth != 0) {
            continue;
        }
        if (class_indent >= 0) {
            continue;
        }
        if (is_value_class_start(t)) {
            t = t->next;
        }
        if (t->kind == TK_KEYWORD && t->keyword == KW_CLASS && t->next->kind == TK_IDENT) {
            // ヘッダ（名前と型パラメータ）の直後が `{` なら波括弧形式、
            // `:` ならインデント形式。それ以外が来たら諦める
            for (Token* u = t->next; u->kind != TK_EOF; u = u->next) {
                if (token_is_symbol(u, "{")) {
                    break;
                }
                if (token_is_symbol(u, ":")) {
                    class_indent = line_indent_of(t);
                    break;
                }
                // 型パラメータの並びの中の `:`（`<N: int>`）は飛ばす
                if (token_is_symbol(u, "<")) {
                    while (u->next->kind != TK_EOF && !token_is_symbol(u, ">")) {
                        u = u->next;
                    }
                } else if (u->kind != TK_IDENT) {
                    break;
                }
            }
        }
        if (t->kind == TK_KEYWORD && t->keyword == KW_DEF && t->next->kind == TK_IDENT) {
            register_func_name(t->next->str, t->next->len);
        } else if (token_is_symbol(t, ":")) {
            Token* u = t->next;
            if (u->kind == TK_KEYWORD && u->keyword == KW_DEF) {
                u = u->next;
            }
            if (u->kind == TK_IDENT && token_is_symbol(u->next, "(")) {
                register_func_name(u->str, u->len);
            }
        }
    }
    token = head_t;

    Function head;
    head.next = NULL;
    Function* cur = &head;
    Node stmt_head;
    stmt_head.next = NULL;
    Node* stmt_cur = &stmt_head;
    while (!at_eof()) {
        if (!error_capture_enabled()) {
            parse_top_item(&cur, &stmt_cur);
            continue;
        }
        // キャプチャ有効時: トップレベルの項目（文・関数・クラス）の
        // 解析に失敗したら、その項目を捨てて境界まで読み飛ばし、
        // 次の項目から再開する。本体内の文の失敗は parse_stmt_list
        // 側のリカバリで処理されるため、ここへ来るのは項目の
        // 外側（引数リストやフィールド宣言など）の失敗だけ
        jmp_buf jb;
        LVar* saved_locals = locals;
        LVar* saved_globals = globals;
        LambdaParse* saved_lambda = lambda_stack;
        FnCtx* saved_ctx = fn_ctx;
        ExprCtx saved_ectx;
        expr_ctx_save(&saved_ectx);
        int saved_cal_depth = call_arg_lambda_depth;
        int saved_ctx_depth = block_ctx_depth;
        // TESTCASE 本体の解析中に def / class の項目が失敗
        // すると、function() の初期化で本体側の hw とスコープ印まで
        // 巻き戻し損なうため、項目の開始時点へ戻せるよう控える
        int saved_hw = locals_hw;
        ScopeMark* saved_marks = scope_marks;
        jmp_buf* saved_recover = error_capture_set_recover(&jb);
        if (setjmp(jb) == 0) {
            parse_top_item(&cur, &stmt_cur);
            error_capture_set_recover(saved_recover);
        } else {
            error_capture_set_recover(saved_recover);
            locals = saved_locals;
            globals = saved_globals;
            lambda_stack = saved_lambda;
            fn_ctx = saved_ctx;
            expr_ctx_restore(&saved_ectx);
            call_arg_lambda_depth = saved_cal_depth;
            suite_lambda_ended = false;
            locals_hw = saved_hw;
            scope_marks = saved_marks;
            // 失敗した項目が文脈を積んだまま戻ってきた場合に備え、
            // 項目を読み始める前の深さへ巻き戻す（1行形 suite の
            // 文脈は内側にリカバリを持たないため、ここで戻す）
            block_ctx_depth = saved_ctx_depth;
            is_top_level = false;
            if (at_eof()) {
                break;
            }
            skip_to_stmt_boundary(true);
        }
    }
    // 解析中に作られたラムダを関数チェーンの末尾へ足す
    if (pending_lambdas) {
        Function* tail = head.next;
        while (tail && tail->next) {
            tail = tail->next;
        }
        while (pending_lambdas) {
            Function* f = pending_lambdas;
            pending_lambdas = f->next;
            f->next = NULL;
            if (tail) {
                tail->next = f;
            } else {
                head.next = f;
            }
            tail = f;
        }
    }
    // TESTCASE 本体を合成関数として関数チェーンの先頭へ
    // 足す。戻り型は void として扱う（本体の中の値つき return は
    // `-> void` の関数と同じエラーになる）。フレーム使用量は本体の
    // 解析中に追った最大値（tc_body_hw）から function() と同じ式で
    // 求める（型検査が後段で伸ばす分はそちらに任せる）
    if (tc_active) {
        Node* tc_block = create_node(ND_BLOCK);
        tc_block->tok = tc_marker_tok;
        tc_block->body = tc_body_head.next;
        Function* tc_fn = calloc(1, sizeof(Function));
        tc_fn->name = "__spell_testcase";
        tc_fn->is_script = true;
        tc_fn->len = 16;
        tc_fn->name_tok = tc_marker_tok;
        tc_fn->from_prelude = spell_loading_prelude;
        tc_fn->src_file = spell_loading_prelude ? spell_module_display_name(src_name) : NULL;
        tc_fn->body = tc_block;
        tc_fn->nparams = 0;
        tc_fn->return_type = &ty_void;
        int tc_max_offset = tc_body_hw > 0 ? tc_body_hw - layout_word_bytes() : 0;
        // どの関数からも使われないケース本体の変数は、@@ なしの main と
        // 同じく本体のローカルへ格下げする
        if (!spell_loading_prelude) {
            Promoted* promoted = NULL;
            tc_max_offset = promote_top_vars(tc_block, tc_max_offset, &promoted);
            // ローカルへ格下げされなかった名前は、ケースの終わりに
            // 解放してゼロへ戻すグローバルになる
            for (RwName* n = names_declared_top.list; n; n = n->next) {
                if (!find_promoted(promoted, n->name, n->len)) {
                    case_reset_add(n->name, n->len);
                }
            }
            // ローカルにした名前はグローバルの領域も確保しない
            sym_reset(globals);
            for (LVar** slot = &globals; *slot;) {
                LVar* var = *slot;
                if (find_promoted(promoted, var->name, var->len)) {
                    *slot = var->next;
                    free(var);
                } else {
                    slot = &var->next;
                }
            }
        }
        tc_fn->stack_size = layout_align_frame_bytes(tc_max_offset);
        // 関数の並びの先頭（main / __spell_init の直後）へ置く。型検査は
        // 並び順にグローバルの型を確定するため、ケース本体の代入を def
        // より先に検査して、def からの参照が型を見られるようにする
        // （@@ なしでは main が先頭にあるのと同じ順序）
        tc_fn->next = head.next;
        head.next = tc_fn;
    }
    bool has_main = false;
    for (Function* fn = head.next; fn; fn = fn->next) {
        if (function_is_main(fn)) {
            has_main = true;
        }
    }
    if (tc_active && has_main) {
        error_at(token_start(tc_marker_tok), token_end(tc_marker_tok),
                 "`def main`と`TESTCASE` / `@@`は併用できません。"
                 "ケースごとの処理は`@@`の後ろのトップレベルに書いてください");
    }
    for (RwName* n = rw_pending; n; n = n->next) {
        if (!set_has(&names_declared_top, n->name, n->len)
                && !set_has(&prelude_globals, n->name, n->len)) {
            error_at(token_start(n->tok), token_end(n->tok), "`rw %.*s`の対象となる外の変数がありません", n->len, n->name);
        }
    }
    if (!stmt_head.next) {
        return head.next;
    }
    Node* ret = create_node(ND_RETURN);
    ret->left_child = create_number_node(0);
    stmt_cur->next = ret;
    Node* block = create_node(ND_BLOCK);
    block->body = stmt_head.next;
    Function* init = calloc(1, sizeof(Function));
    init->body = block;
    init->is_script = true;
    if (!spell_loading_prelude) {
        top_max_offset = promote_top_vars(block, top_max_offset, NULL);
    }
    init->stack_size = layout_align_frame_bytes(top_max_offset);
    if (spell_loading_prelude) {
        // prelude のトップレベル文は初期化として扱う。
        // prelude には main が無いため、通常の規則では main に
        // 包まれて利用者の main と衝突してしまう
        init->name = "__spell_prelude_init";
        init->len = 20;
    } else if (has_main) {
        init->name = "__spell_init";
        init->len = 12;
    } else {
        init->name = "main";
        init->len = 4;
    }
    init->next = head.next;
    return init;
}

// 結合済みのプログラム全体に入口（main）が無い場合に、空の main を
// 足して返す。トップレベル文も `def main` も無いプログラ
// ム（定義だけのファイルや空ファイル）は、入口が無いとリンクできな
// いため。program() は prelude とユーザーコードで別々に呼ばれるの
// で、合成は結合後の全体に対して呼び出し側（main.c）が1回だけ行う
Function* ensure_entry_point(Function* prog) {
    for (Function* fn = prog; fn; fn = fn->next) {
        if (function_is_main(fn)) {
            return prog;
        }
    }
    Node* ret = create_node(ND_RETURN);
    ret->left_child = create_number_node(0);
    Node* block = create_node(ND_BLOCK);
    block->body = ret;
    Function* init = calloc(1, sizeof(Function));
    init->body = block;
    init->is_script = true;
    init->stack_size = 0;
    init->name = "main";
    init->len = 4;
    init->next = prog;
    return init;
}

static LVar* find_lvar(Token* tok) {
    return sym_find(locals, tok->str, tok->len);
}

static LVar* find_gvar(Token* tok) {
    return sym_find(globals, tok->str, tok->len);
}

Class* find_class(char* name, int len) {
    for (Class* c = classes; c; c = c->next) {
        if (c->len == len && !memcmp(c->name, name, len)) {
            return c;
        }
    }
    return NULL;
}

bool class_has_lang(const Class* klass, const char* lang) {
    if (!klass || !lang) {
        return false;
    }
    const Class* origin = klass->origin ? klass->origin : klass;
    return origin->lang_attr && !strcmp(origin->lang_attr, lang);
}

bool func_has_lang(const Function* fn, const char* lang) {
    if (!fn || !lang) {
        return false;
    }
    return fn->lang_attr && !strcmp(fn->lang_attr, lang);
}

Class* find_class_by_lang(const char* lang) {
    if (!lang) {
        return NULL;
    }
    for (Class* c = classes; c; c = c->next) {
        if (!c->origin && c->lang_attr && !strcmp(c->lang_attr, lang)) {
            return c;
        }
    }
    return NULL;
}

// 登録済みクラスの一覧の先頭。LSP の意味ハイライトが、
// クラス定義位置とフィールド定義位置を辿るために使う
Class* spell_all_classes(void) {
    return classes;
}
