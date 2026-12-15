#include "spell.h"
#include "parse_internal.h"

LVar* locals = NULL;
LVar* globals = NULL;
static Class* classes;
bool is_top_level = false;

// トップレベル関数の名前表。関数参照（関数名を値として使う）の解決に使う。
// クラス表と同じく program() をまたいで残る（prelude の関数も対象になる）
typedef struct FuncName FuncName;
struct FuncName {
    char* name;
    int len;
    FuncName* next;
};
static FuncName* func_names;

static void register_func_name(char* name, int len) {
    for (FuncName* f = func_names; f; f = f->next) {
        if (f->len == len && !memcmp(f->name, name, len)) {
            return;
        }
    }
    FuncName* f = calloc(1, sizeof(FuncName));
    f->name = name;
    f->len = len;
    f->next = func_names;
    func_names = f;
}

static bool is_func_name(char* name, int len) {
    for (FuncName* f = func_names; f; f = f->next) {
        if (f->len == len && !memcmp(f->name, name, len)) {
            return true;
        }
    }
    return false;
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
        for (LVar* v = level->outer_locals; v; v = v->next) {
            if (v->name && v->len == tok->len && !memcmp(v->name, tok->str, tok->len)) {
                hit->level = level;
                hit->lvar = v;
                hit->cap = NULL;
                return true;
            }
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
    lp->ncaptures++;
    c->next = lp->captures;
    lp->captures = c;
    return c;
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
        cap = add_capture(hit.level, tok->str, tok->len, hit.lvar->offset, false, NULL);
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
    return cap;
}

static LVar* find_lvar(Token* tok);
static LVar* find_gvar(Token* tok);

// ---- トップレベルのループ変数（step 143） ----
// トップレベルでは名前解決が locals を見ない（本文の中で初めて
// 作られる変数はグローバルになる、という従来の意味論を保つため）。
// そのためループ変数の束縛は専用の積み重ねで持ち、本体の解析中
// だけ create_ident_node がグローバルより先に見る。積み重ねは
// 入れ子の内側が先頭に来るので、同名の外側ループ変数や同名
// グローバルを自然に覆い隠す。本体を読み終えたら取り除き、
// 名前は元どおりグローバル解決へ戻る（無ければ未定義エラー）
typedef struct TopLoopVar TopLoopVar;
struct TopLoopVar {
    const char* name;
    int len;
    int offset;
    TopLoopVar* next;
};
static TopLoopVar* top_loop_vars = NULL;

static TopLoopVar* find_top_loop_var(Token* tok) {
    for (TopLoopVar* v = top_loop_vars; v; v = v->next) {
        if (v->len == tok->len && !memcmp(v->name, tok->str, tok->len)) {
            return v;
        }
    }
    return NULL;
}

static TopLoopVar* push_top_loop_var(Token* tok, int offset) {
    TopLoopVar* v = calloc(1, sizeof(TopLoopVar));
    v->name = tok->str;
    v->len = tok->len;
    v->offset = offset;
    v->next = top_loop_vars;
    top_loop_vars = v;
    return v;
}

static void pop_top_loop_var(TopLoopVar* v) {
    // make_for_iter の push / pop は必ず入れ子状に対応するが、
    // 念のため同一性で外す（先頭とは限らない場合にも壊れない）
    TopLoopVar** pp = &top_loop_vars;
    while (*pp && *pp != v) {
        pp = &(*pp)->next;
    }
    if (*pp == v) {
        *pp = v->next;
        // AST ノードは offset を値コピーし（create_ident_node）、
        // name はトークンのソース文字列を指すので、外したノード
        // 自体への参照はどこにも残らない。ここで解放してよい。
        // ただし program() のエラー回復で積み重ねの先頭ポインタが
        // 巻き戻される経路では、失敗した項目が積んだノードが pop を
        // 経ずに放棄される（エラー経路のみの小さなリークとして許容）
        free(v);
    }
}

// 名前が現在のスコープで束縛済みか（ローカル・捕捉可能な外側の変数・
// グローバル・関数名のいずれかに解決されるか）。`x -> 式` の振り分けに
// 使う（step 66）: 束縛済みなら矢印演算子、未束縛ならラムダの引数名。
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
    if (!is_top_level) {
        if (find_lvar(tok)) {
            return true;
        }
        if (lambda_stack) {
            CaptureHit hit;
            if (find_outer(tok, &hit)) {
                return true;
            }
        }
    }
    if (find_top_loop_var(tok)) {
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

static void note_top_used(int offset, int array_len) {
    if (is_top_level) {
        int used = layout_frame_offset_after(offset, array_len);
        if (top_max_offset < used) {
            top_max_offset = used;
        }
    }
}

// ---- ブロックスコープ（step 102） ----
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

// ブロックの解析に入る。トップレベル（グローバルが対象）では
// スコープを作らない
static void scope_begin() {
    if (is_top_level) {
        return;
    }
    ScopeMark* m = calloc(1, sizeof(ScopeMark));
    m->head = locals;
    m->next = scope_marks;
    scope_marks = m;
}

// ブロックの解析を終え、そのブロックで登録された名前付き変数を
// 集めて返す。locals はブロックへ入る前の先頭へ戻る
static ScopeVar* scope_end_collect() {
    if (is_top_level || !scope_marks) {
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
        if (v->name) {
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
// 解析中、step 95）に登録されたスロットは note_top_used を通らない。
// その区間が終わった後に locals 全体をフレーム使用量へ反映し直す
void note_top_all_locals() {
    if (!is_top_level) {
        return;
    }
    for (LVar* v = locals; v; v = v->next) {
        note_top_used(v->offset, v->array_len);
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
    // 1スロット余分に取る（step 65: ブロックは [cap][len][要素...]）
    locals->array_len = array_len + 1;
    if (locals_hw < layout_frame_offset_after(locals->offset, array_len + 2)) {
        locals_hw = layout_frame_offset_after(locals->offset, array_len + 2);
    }
    note_top_used(locals->offset, array_len + 1);
}

// 型注釈つきの束縛（宣言）の対象を仕上げる。対象が外側のブロックの
// 変数を指している場合は、現在のブロックに新しい変数を作って
// 対象をそちらへ差し替える（外側の同名を覆う）。現在のブロックの
// 変数やグローバルが対象なら何もしない。右辺はこの差し替えより前に
// 解析済みであること（右辺の同名参照は外側の変数を指す）
void declare_shadow(Node* target) {
    if (!target || target->kind != ND_LVAR || !target->tok) {
        return;
    }
    LVar* found = find_lvar(target->tok);
    if (!found) {
        return;
    }
    // 現在のブロックの範囲（先頭から直近の印まで）にあれば同じ変数
    LVar* mark = scope_marks ? scope_marks->head : NULL;
    for (LVar* v = locals; v && v != mark; v = v->next) {
        if (v == found) {
            return;
        }
    }
    LVar* fresh = register_lvar(target->tok);
    target->offset = fresh->offset;
}

Node* create_ident_node(Token* tok) {
    if (!is_top_level) {
        LVar* lvar = find_lvar(tok);
        if (lvar) {
            Node* node = create_node(ND_LVAR);
            node->name = tok->str;
            node->len = tok->len;
            node->offset = lvar->offset;
            node->tok = tok;
            return node;
        }
        if (lambda_stack) {
            Capture* cap = resolve_capture(tok);
            if (cap) {
                Node* node = create_node(ND_CAPVAR);
                node->name = tok->str;
                node->len = tok->len;
                node->offset = cap->env_offset;
                node->tok = tok;
                return node;
            }
        }
    }
    if (is_top_level) {
        // トップレベルのループ変数（step 143）: 本体の解析中は
        // 同名グローバルより優先してループ変数のスロットを指す
        TopLoopVar* lv = find_top_loop_var(tok);
        if (lv) {
            Node* node = create_node(ND_LVAR);
            node->name = tok->str;
            node->len = tok->len;
            node->offset = lv->offset;
            node->tok = tok;
            return node;
        }
    }
    LVar* gvar = find_gvar(tok);
    if (!gvar) {
        if (is_func_name(tok->str, tok->len)) {
            Node* node = create_node(ND_FUNCREF);
            node->name = tok->str;
            node->len = tok->len;
            node->tok = tok;
            return node;
        }
        if (!is_top_level) {
            register_lvar(tok);
            Node* node = create_node(ND_LVAR);
            node->name = tok->str;
            node->len = tok->len;
            node->offset = locals->offset;
            node->tok = tok;
            return node;
        }
        register_gvar(tok);
    }
    Node* node = create_node(ND_GVAR);
    node->name = tok->str;
    node->len = tok->len;
    node->tok = tok;
    return node;
}

// 代入先として使われた関数参照ノードを、新しい変数への束縛に作り替える。
// 関数名と同じ名前への代入は、関数ではなく変数の初回束縛として扱う
// （読み取りでは関数値のまま）。それ以外のノードはそのまま返す
Node* bind_target_node(Node* node) {
    if (node->kind != ND_FUNCREF || !node->tok) {
        return node;
    }
    if (is_top_level) {
        register_gvar(node->tok);
        Node* g = create_node(ND_GVAR);
        g->name = node->name;
        g->len = node->len;
        g->tok = node->tok;
        return g;
    }
    register_lvar(node->tok);
    Node* v = create_node(ND_LVAR);
    v->name = node->name;
    v->len = node->len;
    v->tok = node->tok;
    v->offset = locals->offset;
    return v;
}

// 文字列リテラルの共有レジストリ（step 104）: 同じバイト列の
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

Node* char_array() {
    Node* node;
    Token* str_token = token;
    token = token->next;
    node = create_node(ND_ARRAY);
    Node body;
    body.next = NULL;
    Node* cur = &body;
    for (int i = 0; i < str_token->len; i++) {
        cur->next = create_number_node(str_token->str[i]);
        cur = cur->next;
    }
    register_array(str_token->len);
    node->array_len = str_token->len;
    node->body = body.next;
    node->offset = locals->offset;
    node->tok = str_token;
    // バイト列を共有レジストリへ登録する（step 104）
    node->lit_id = register_str_lit(str_token->str, str_token->len);
    return node;
}

static bool marker_end_follows(Token* marker, Token* next);
static Node* stmt_block();
static Node* stmt_return(Token* kw);
static Node* stmt_if(Token* kw);
static Node* stmt_while(Token* kw);
static Node* stmt_for(Token* kw);
static Node* make_for_iter(Token* var, Node* init, Token* kw);
static Node* make_for_count(Node* count, Token* kw);
// ループ分解（step 159）。対象リストの先読み・読み取り・分解代入文の
// 合成は内包表記（expr.c）と共有するため parse_internal.h にも宣言する
static bool loop_unpack_ahead(bool at_form);
static Node* make_for_unpack(Node* targets, Node* init, Token* kw);
static Node* stmt_branch(Token* hdr);
static Node* suite_body(Token* hdr);
static Node* header_expr();
static Node* cond_expr();

// step 171: 1行形 `=>:` スイート本体が末尾の `;` を消費済みである印
static bool suite_lambda_ended = false;

// 文（やフィールド）の終わり。`;` があれば消費する。なければ、次の
// トークンが改行の後か、`}` か、ファイル末尾でなければならない
// （step 55: `;` は省略できるが、その場合は改行が区切りになる）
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
    if (actual) {
        error_at(token_start(token), token_end(token), "%sの終わりには`;`か改行が必要ですが、%sが見つかりました", subject, actual);
    } else {
        error_at(token_start(token), token_end(token), "%sの終わりには`;`か改行が必要ですが、ファイルの末尾に達しました", subject);
    }
}

// 個数形の葉の値（整数形（>>）は 0、文字列形（>>>）は ""）を
// 毎回新しいノードで作る
static Node* make_input_fill(Token* name, int mode) {
    if (mode == 0) {
        Node* zero = create_number_node(0);
        zero->tok = name;
        return zero;
    }
    // "" の文字配列を str へ変換する（文字列リテラルと同じ形）
    Token* fake = calloc(1, sizeof(Token));
    fake->kind = TK_STR;
    fake->str = "";
    fake->len = 0;
    fake->line = name->line;
    fake->next = token;
    token = fake;
    Node* chars = char_array();
    Node* str_node = create_node(ND_FUNCALL);
    str_node->name = "str";
    str_node->len = 3;
    str_node->tok = name;
    str_node->args = chars;
    str_node->lit_id = chars->lit_id;
    return str_node;
}

// `<<` の複数値形（step 146）で値と値の間に入れる " " の文字列
// リテラル。make_input_fill の文字列形と同じ方式で、通常の文字列
// リテラルと全く同じノード（文字コード配列を `str(...)` で包んだ
// 形）を作る
static Node* make_space_str_literal(Token* tok) {
    Token* fake = calloc(1, sizeof(Token));
    fake->kind = TK_STR;
    fake->str = " ";
    fake->len = 1;
    fake->line = tok->line;
    fake->next = token;
    token = fake;
    Node* chars = char_array();
    chars->tok = tok;
    Node* node = create_node(ND_FUNCALL);
    node->name = "str";
    node->len = 3;
    node->tok = tok;
    node->args = chars;
    node->lit_id = chars->lit_id;
    return node;
}

// 固定文字列のリテラルノード（make_space_str_literal の汎用版）。
// 文頭の `Y` / `N` 糖衣（step 154）が "Yes" / "No" を作るために使う。
// step 157 で typecheck のタプル文字列化からも使うため非 static にする
Node* make_fixed_str_literal(Token* tok, const char* text, int len) {
    Token* fake = calloc(1, sizeof(Token));
    fake->kind = TK_STR;
    fake->str = (char*)text;
    fake->len = len;
    fake->line = tok->line;
    fake->next = token;
    token = fake;
    Node* chars = char_array();
    chars->tok = tok;
    Node* node = create_node(ND_FUNCALL);
    node->name = "str";
    node->len = 3;
    node->tok = tok;
    node->args = chars;
    node->lit_id = chars->lit_id;
    return node;
}

// そのトークンから式が始められるか（step 146）。`<<` の複数値形で、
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

// そのトークンが print のオプション（`名前=式`、step 151）の開始か。
// 識別子の直後に単独の `=` が続く並びだけが対象（`==` は含まない）。
// `<<` の継続パースと print の引数リスト（expr.c）で判定を揃える
static bool print_option_ahead(Token* t) {
    return t->kind == TK_IDENT && t->next && t->next->kind == TK_SYMBOL
        && t->next->len == 1 && t->next->str[0] == '=';
}

// 個数形の「下ごしらえ」リテラル: 深さ depth の入れ子配列リテラル
// （要素は全て1つだけで、最深部が葉の値）。`[このリテラル] * 個数`
// の形で使うと、目的の次元の型を持つ長さ1の雛形になる。雛形の
// 小配列は、読み取りループの中で枠ごとに新しい配列へ置き換えられ
// てから使われるので、共有されても書き換えられることはない
static Node* make_input_placeholder(Token* name, int mode, int depth) {
    if (depth == 0) {
        return make_input_fill(name, mode);
    }
    Node* inner = make_input_placeholder(name, mode, depth - 1);
    Node* lit = create_node(ND_ARRAY);
    register_array(1);
    lit->array_len = 1;
    lit->offset = locals->offset;
    lit->tok = name;
    lit->body = inner;
    return lit;
}

static Node* make_lvar_ref(int offset, Token* tok) {
    Node* node = create_node(ND_LVAR);
    node->offset = offset;
    node->tok = tok;
    return node;
}

// 添字列のパス `名前[i0][i1]...`（depth 個の添字）を新しいノードで作る
static Node* make_index_path(Token* name, int* var_offsets, int depth) {
    Node* node = create_ident_node(name);
    for (int d = 0; d < depth; d++) {
        Node* idx = create_node(ND_INDEX);
        idx->tok = name;
        idx->left_child = node;
        idx->right_child = make_lvar_ref(var_offsets[d], name);
        node = idx;
    }
    return node;
}

// 個数形の対象 `a[d1][d2]...[dk]` 1つ分の展開を文の並びの末尾に
// 足し、足した文の数を返す（step 72、step 75 で n 次元化）:
//   tmp1 = d1; ...; tmpk = dk
//   a = [雛形] * tmp1
//   @tmp1 { a[i1] = [雛形] * tmp2; @tmp2 { ... @tmpk { a[i1]...[ik] = 入力 } } }
// 個数式は一時スロットへ左から順に1回だけ評価する。葉の fill は
// 整数形（>>）が 0、文字列形（>>>）が ""。小配列は、ループの中で
// 枠ごとに `[雛形] * 個数` で新しい配列を作って割り当ててから中身を
// 読むため、行同士が同じ配列を共有することはない（prelude の
// read_ints2 と同じ作り方）。ループは make_for_count と同じ形の
// ND_FOR（__count_range 経由）。負数や0の振る舞いは、展開先の
// `[fill] * n` と回数ループの振る舞いそのまま。
// name_preset が非 NULL なら基底名は消費済みで、角括弧列だけを読む
// （入力修飾子 `-` の個数形 `a-[...]`。minus が真なら、全要素を読み
// 終えてから各要素へ `-= 1` する入れ子ループを後ろに足す。個数式は
// tmp スロットへ評価済みなので再評価は起きず、ループ変数と反復子
// のスロットは読み取り側とは別に確保する）
static int append_count_input(Node** cur, Token* start, int mode, Token* name_preset, bool minus) {
    Token* name = name_preset;
    Node* counts = name_preset ? parse_input_count_brackets() : parse_input_count(&name);
    int k = 0;
    for (Node* c = counts; c; c = c->next) {
        k++;
    }
    int* tmp_offsets = malloc(sizeof(int) * k);
    int* loop_offsets = malloc(sizeof(int) * k);
    int* var_offsets = malloc(sizeof(int) * k);
    int nstmts = 0;
    // tmp_j = 個数式（左から順に、評価は1回だけ）
    int j = 0;
    for (Node* c = counts; c; c = c->next, j++) {
        register_any();
        tmp_offsets[j] = locals->offset;
        Node* s = create_node(ND_ASSIGN);
        s->left_child = make_lvar_ref(tmp_offsets[j], name);
        s->right_child = c;
        s->tok = name;
        (*cur)->next = s;
        *cur = s;
        nstmts++;
    }
    // ループ変数と反復子のスロットを先に確保する
    for (j = 0; j < k; j++) {
        register_any();
        loop_offsets[j] = locals->offset;
        register_any();
        var_offsets[j] = locals->offset;
    }
    // a = [雛形] * tmp1 で束縛する
    Node* mul = create_binary_operation_node(
        OP_MUL, make_input_placeholder(name, mode, k),
        make_lvar_ref(tmp_offsets[0], name));
    mul->tok = name;
    Node* s2 = create_node(ND_ASSIGN);
    s2->left_child = bind_target_node(create_ident_node(name));
    s2->right_child = mul;
    s2->tok = name;
    (*cur)->next = s2;
    *cur = s2;
    nstmts++;
    // 入れ子のループを内側から組み立てる。最深部は要素への読み取り、
    // それより外の各段では、まずその枠へ新しい小配列を割り当てる
    Node* input = create_node(ND_INPUT);
    input->val = mode;
    input->tok = start;
    Node* inner = create_node(ND_ASSIGN);
    inner->left_child = make_index_path(name, var_offsets, k);
    inner->right_child = input;
    inner->tok = name;
    for (j = k - 1; j >= 0; j--) {
        Node* body_head = inner;
        if (j < k - 1) {
            Node* cmul = create_binary_operation_node(
                OP_MUL, make_input_placeholder(name, mode, k - j - 1),
                make_lvar_ref(tmp_offsets[j + 1], name));
            cmul->tok = name;
            Node* ca = create_node(ND_ASSIGN);
            ca->left_child = make_index_path(name, var_offsets, j + 1);
            ca->right_child = cmul;
            ca->tok = name;
            ca->next = inner;
            body_head = ca;
        }
        Node* block = create_node(ND_BLOCK);
        block->body = body_head;
        block->tok = name;
        Node* loop = create_node(ND_FOR);
        loop->tok = start;
        Node* range_call = create_node(ND_FUNCALL);
        range_call->name = "__count_range";
        range_call->len = 13;
        range_call->tok = name;
        range_call->args = make_lvar_ref(tmp_offsets[j], name);
        loop->init = range_call;
        loop->offset = loop_offsets[j];
        loop->left_child = make_lvar_ref(var_offsets[j], name);
        loop->then = block;
        inner = loop;
    }
    (*cur)->next = inner;
    *cur = inner;
    nstmts++;
    if (minus) {
        // 全要素を読み終えてから、各要素へ `-= 1` する入れ子ループを
        // 足す（読みの途中で引く形にはしない）。正規形は v0 と同じ
        // `-= 1` への展開で、最深部は添え字パスへの複合代入
        int* dec_loop_offsets = malloc(sizeof(int) * k);
        int* dec_var_offsets = malloc(sizeof(int) * k);
        for (j = 0; j < k; j++) {
            register_any();
            dec_loop_offsets[j] = locals->offset;
            register_any();
            dec_var_offsets[j] = locals->offset;
        }
        Node* dec = create_node(ND_OPASSIGN);
        register_any();
        dec->offset = locals->offset;
        register_any();
        dec->op.binop = OP_SUB;
        dec->tok = name;
        dec->left_child = make_index_path(name, dec_var_offsets, k);
        Node* one = create_number_node(1);
        one->tok = name;
        dec->right_child = one;
        Node* dec_inner = dec;
        for (j = k - 1; j >= 0; j--) {
            Node* block = create_node(ND_BLOCK);
            block->body = dec_inner;
            block->tok = name;
            Node* loop = create_node(ND_FOR);
            loop->tok = start;
            Node* range_call = create_node(ND_FUNCALL);
            range_call->name = "__count_range";
            range_call->len = 13;
            range_call->tok = name;
            range_call->args = make_lvar_ref(tmp_offsets[j], name);
            loop->init = range_call;
            loop->offset = dec_loop_offsets[j];
            loop->left_child = make_lvar_ref(dec_var_offsets[j], name);
            loop->then = block;
            dec_inner = loop;
        }
        (*cur)->next = dec_inner;
        *cur = dec_inner;
        nstmts++;
        free(dec_loop_offsets);
        free(dec_var_offsets);
    }
    free(tmp_offsets);
    free(loop_offsets);
    free(var_offsets);
    return nstmts;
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

// 入力修飾子 `-` のスカラー形 `>> a-` 1つ分の展開を文の並びの末尾に
// 足し、足した文の数を返す（step 131）:
//   a = in
//   a -= 1
// 正規形は v0 と同じ `-= 1` への展開。読み取り代入には input_minus の
// 印を付け、型検査で対象の型が int であることを確かめる（inf への
// 広げ込みでは素通りしてしまうため、展開先の検査だけに頼らない）
static int append_scalar_input_minus(Node** cur, Token* start) {
    Token* name = consume_ident();
    consume("-");
    Node* input = create_node(ND_INPUT);
    input->val = 0;
    input->tok = start;
    Node* node = create_node(ND_ASSIGN);
    node->left_child = bind_target_node(create_ident_node(name));
    node->right_child = input;
    node->tok = name;
    node->input_minus = true;
    (*cur)->next = node;
    *cur = node;
    Node* dec = create_node(ND_OPASSIGN);
    register_any();
    dec->offset = locals->offset;
    register_any();
    dec->op.binop = OP_SUB;
    dec->tok = name;
    dec->left_child = create_ident_node(name);
    Node* one = create_number_node(1);
    one->tok = name;
    dec->right_child = one;
    (*cur)->next = dec;
    *cur = dec;
    return 2;
}

// 入力文 `>> 対象...` / `>>> 対象...`（step 72）。mode は ND_INPUT の
// val（0 = 整数 in、1 = 文字列トークン in_str）。対象はカンマ区切り・
// 空白区切りのどちらでも並べられ、混在もできる。空白区切りの継続は
// 同じ行の中だけにする（次の行の先頭の識別子を対象として飲み込ま
// ない）。対象は複数文に展開されることがある（個数形は次元の数＋2文）
// ため、文の並びを作って、1つならそのまま、複数ならブロックに包んで返す
static Node* stmt_input(Token* start, int mode) {
    Node head;
    head.next = NULL;
    Node* cur = &head;
    int nstmts = 0;
    do {
        if (input_target_has_minus()) {
            // 入力修飾子 `-`（step 131）: 読んだ値から1を引く。対象は
            // 名前だけ（スカラー形と個数形）で、文字列入力には付け
            // られない。`-` の次が `[` なら個数形で、基底名が束縛
            // 済みなら個数形にはならない（既存要素への読み込み形に
            // は修飾を付けられない）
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
                nstmts += append_count_input(&cur, start, mode, name, true);
            } else {
                nstmts += append_scalar_input_minus(&cur, start);
            }
        } else if (input_target_is_count_form()) {
            nstmts += append_count_input(&cur, start, mode, NULL, false);
        } else {
            Node* target = parse_input_target();
            Node* input = create_node(ND_INPUT);
            input->val = mode;
            input->tok = start;
            Node* node = create_node(ND_ASSIGN);
            node->left_child = target;
            node->right_child = input;
            node->tok = target->tok;
            cur->next = node;
            cur = node;
            nstmts++;
        }
    } while (consume(",")
             || (token->kind == TK_IDENT && token->prev && token->line == token->prev->line));
    expect_stmt_end("文");
    if (nstmts == 1) {
        return head.next;
    }
    Node* block = create_node(ND_BLOCK);
    block->body = head.next;
    block->tok = start;
    return block;
}

// break / continue の深さ（step 137）: 数字トークンを深さとして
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
    if (skipped_semi && !is_top_level
            && token->kind == TK_SYMBOL && token->len == 1 && token->str[0] == '}') {
        Node* node = create_node(ND_BLOCK);
        node->tok = start;
        return node;
    }
    if (consume("{")) {
        return stmt_block();
    } else if (consume_keyword(KW_RETURN)) {
        return stmt_return(start);
    } else if (consume("<-")) {
        // 文頭の `<-` は return の糖衣（step 136）。`<` と `-` で
        // 「値を呼び出し側へ送り返す」矢印。矢印形そのもの
        // （`a <- x` の append／pop）は必ず左辺を持つ式なので、
        // 文の先頭に `<-` が来る形は従来は構文エラーであり、
        // 既存のプログラムの意味は変わらない。値の有無の判定
        // （行末の `<-` は値なし）まで含めて stmt_return に寄せる
        return stmt_return(start);
    } else if (consume_keyword(KW_IF)) {
        return stmt_if(start);
    } else if (consume("?")) {
        // 文頭の `?` は if の糖衣（step 73）。条件・ブロック・elif /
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
        // exit() の糖衣（step 138）。exit() 呼び出しと全く同じノードを
        // 作るため、同名の利用者定義があればそちらが優先される扱いまで
        // 含めて exit() と等価になる。`!!式` は not の二重適用の式文
        // として従来どおり扱う（直後が文の終わりでないため、ここには
        // 入らない）
        consume("!");
        consume("!");
        consume(";");
        Node* node = create_node(ND_FUNCALL);
        node->name = "exit";
        node->len = 4;
        node->tok = start;
        return node;
    } else if (token->kind == TK_SYMBOL && token->len == 1 && token->str[0] == '!'
               && token->next->kind == TK_NUM && token->next->str == token->str + 1) {
        // `!N` は break N の糖衣（step 137）。数字が記号に隣接して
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
        // `^N` は continue N の糖衣（step 137）。数字が記号に隣接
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
            // 単独の @@ はトップレベルのマーカー専用（step 155）。
            // それ以外の場所ではマーカーにならないことを明示する
            // （Luna レビューでの指摘）
            error_at(token_start(start), token_end(start),
                     "`@@`マーカーはトップレベルにだけ書けます");
            token = token->next;
            Node* node = create_node(ND_BLOCK);
            node->tok = start;
            return node;
        }
        if (consume("?")) {
            // `@? 条件` は while の糖衣（step 80）。`@ x` が「x 回／x の
            // 反復」の意味を持つため、条件ループには条件の印 `?` を足して
            // 判別できるようにした。読み方・本体・エラーは通常の while と
            // 完全に同じ（stmt_while をそのまま使う）
            return stmt_while(start);
        }
        if (token->kind == TK_SYMBOL && token->len == 1 && (token->str[0] == '{' || token->str[0] == ':')) {
            // `@ {}` / `@:` は while true の省略形（無限ループ）
            Node* node = create_node(ND_WHILE);
            node->tok = start;
            node->cond = create_node(ND_NUM);
            node->cond->val = 1;
            node->cond->tok = start;
            node->then = stmt_branch(start);
            return node;
        }
        return make_for_count(header_expr(), start);
    } else if (loop_unpack_ahead(true)) {
        // ループ分解の糖衣形（step 159）: `idx, val @ upd:`。
        // 対象リストの直後が `@` の場合だけが対象で、`a, b = ...`
        // の多重代入とは直後の記号で区別できる
        Node* targets = parse_loop_targets();
        consume("@");
        return make_for_unpack(targets, header_expr(), start);
    } else if (token->kind == TK_IDENT && token->next->kind == TK_SYMBOL && token->next->len == 1 && token->next->str[0] == '@') {
        Token* var = consume_ident();
        consume("@");
        return make_for_iter(var, header_expr(), start);
    } else if (consume("<<")) {
        // 出力の省略形: << 式（print と同じ）。step 146: 同じ行に式を
        // 続けると、空白区切りで複数の値を出力する
        // （print(f"{a} {b}") と同じ出力）。step 151: 値の後に
        // `sep=式` / `end=式` のオプション（print の名前つき引数と
        // 同じ形）を書ける。オプションがある場合は値を個別の引数
        // として残し、解釈は型検査に任せる
        Node* node = create_node(ND_FUNCALL);
        node->name = "print";
        node->len = 5;
        node->tok = start;
        Node* first = expr();
        // 値を読み終えた後、同じ行に式を開始できるトークンがあれば
        // 次の値として読む（区切りは貪欲な式パースで決まるため、
        // `<< a + b` は従来どおり1つの式）。改行が文の終端になる
        Node* values = NULL;
        Node** vtail = &values;
        *vtail = first;
        vtail = &first->next;
        int nvalues = 1;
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
            nvalues++;
        }
        if (!named) {
            if (nvalues == 1) {
                // 値が1つだけなら従来と全く同じノード形にする
                node->args = first;
            } else {
                // 複数値のときだけ f 文字列相当の形（ND_FSTR）にする。
                // 部品は 値・" "・値・… の並びで、文字列化は f 文字列の
                // 埋め込みと同じ規則（check_fstr）に委ねられる
                Node* parts = NULL;
                Node** ptail = &parts;
                for (Node* v = values; v;) {
                    Node* nx = v->next;
                    v->next = NULL;
                    if (ptail != &parts) {
                        Node* sp = make_space_str_literal(start);
                        *ptail = sp;
                        ptail = &sp->next;
                    }
                    *ptail = v;
                    ptail = &v->next;
                    v = nx;
                }
                Node* fstr = create_node(ND_FSTR);
                fstr->tok = start;
                fstr->args = parts;
                node->args = fstr;
            }
        } else {
            node->args = values;
            node->named_args = named;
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
    } else if (consume_keyword(KW_PUT)) {
        Node* node = create_node(ND_PUT);
        node->tok = start;
        node->args = parse_put_args();
        expect_stmt_end("文");
        return node;
    } else if (consume_keyword(KW_YN)) {
        Node* node = create_node(ND_FUNCALL);
        node->name = "print_yn";
        node->len = 8;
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
        // 文頭の単独の `Y` / `N` は Yes / No 出力の糖衣（step 154）。
        // 直後が文の終わり（`;`・改行・`}`・ファイル末尾）の場合だけ
        // が対象で、`<< "Yes"` / `<< "No"` と全く同じノード（print
        // への文字列リテラル渡し）を作る。それ以外（`Y = 5`、`<< Y`、
        // `Y[0]`、`f(Y)`、`Y + 1` 等）は従来どおり変数として扱う。
        // 変数 `Y` / `N` を単独の文として書く形だけは、この糖衣が
        // 変数より優先される
        bool yes = token->str[0] == 'Y';
        token = token->next;
        Node* node = create_node(ND_FUNCALL);
        node->name = "print";
        node->len = 5;
        node->tok = start;
        node->args = make_fixed_str_literal(start, yes ? "Yes" : "No", yes ? 3 : 2);
        expect_stmt_end("文");
        return node;
    } else if (token->kind == TK_IDENT && token->next->kind == TK_SYMBOL && token->next->len == 1 && token->next->str[0] == '-'
               && token->next->next->kind == TK_SYMBOL && token->next->next->len == 1 && token->next->next->str[0] == '=') {
        // 入力修飾子: a- = in[n] は、読み取った各値から1を引く（1始まり→0始まり）
        Token* var = consume_ident();
        consume("-");
        consume("=");
        if (token->kind != TK_KEYWORD || token->keyword != KW_IN) {
            error_at(token_start(token), token_end(token), "`in`が必要ですが、%sが見つかりました", token_text(token));
        }
        token = token->next;
        expect("[");
        Node* n = expr();
        expect("]");
        expect_stmt_end("文");
        Node* call = create_node(ND_FUNCALL);
        call->name = "read_ints_dec";
        call->len = 13;
        call->args = n;
        Node* node = create_node(ND_ASSIGN);
        node->left_child = bind_target_node(create_ident_node(var));
        node->right_child = call;
        node->tok = var;
        return node;
    } else if (consume_keyword(KW_BREAK)) {
        Node* node = create_node(ND_BREAK);
        node->tok = start;
        // `break N`（step 137）: 同じ行の整数リテラルを深さとして読む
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
        // ないことを明示する（step 155）
        error_at(token_start(start), token_end(start),
                 "`TESTCASE`マーカーはトップレベルにだけ書けます");
        token = token->next;
        Node* node = create_node(ND_BLOCK);
        node->tok = start;
        return node;
    } else {
        int saved_suite = suite_lambda_ctx;
        suite_lambda_ctx = SUITE_CTX_STMT;
        suite_lambda_ended = false;
        Node* node = expr();
        suite_lambda_ctx = saved_suite;
        expect_stmt_end("文");
        return node;
    }
}

// 分岐位置（if/while/for の本体）専用の文読み取り。区切り（`;`）だけが
// あって本体が空の場合（`if (c) ; else ...` など）は空ブロックを返す。
// リスト文脈では使わない: `}`・else・elif・末尾で消費せずに戻すのは、
// それらを消費できる呼び出し側（stmt_if 等）がいる場所だけにする。
// 本体が `:` で始まればインデント形式のブロック（suite）として読む。
// hdr は頭（if/while/for/@ など）のトークンで、suite のインデントが
// 頭の行より深いことの判定に使う
static Node* stmt_branch(Token* hdr) {
    // 分岐の本体はそれ自体が1つのスコープ（step 102）。本体で作られた
    // 変数は本体の外では見えない。集めた変数は本体の根ノードへ付ける
    scope_begin();
    Node* node;
    if (token->kind == TK_SYMBOL && token->len == 1 && token->str[0] == ':') {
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
    node = stmt();
    node->scope_vars = scope_end_collect();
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
// トークンの行番号から行頭を探すので、文字列トークン（str が
// ソースを指さない）でも安全に呼べる
static int line_indent_of(Token* tok) {
    char* p = src;
    for (int line = 1; line < tok->line; line++) {
        p = strchr(p, '\n');
        if (!p) {
            return 0;
        }
        p++;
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
        // 壊してしまう。256段の入れ子は実在しないため、内部エラーで
        // 止める
        error_internal("ブロック文脈の入れ子が上限（%d段）を超えました", BLOCK_CTX_MAX);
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
// 演算子の後などで式が改行をまたいで続く（step 55）ため、論理行の
// 終わりは字句側だけでは決められず、文の完了を知っている stmt() に
// 合わせて段を見るほうが既存の書き方を壊さない。振る舞いは
// Python と同じで、段は suite ごとの再帰で持ち、dedent がどの
// 段にも合わない場合はエラーにする
static Node* suite_body(Token* hdr) {
    Token* colon = token;
    expect(":");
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
                    error_at(token_start(token), token_end(token), "インデントが揃っていません");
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
        LVar* saved_globals = globals;
        LambdaParse* saved_lambda = lambda_stack;
        int saved_depth = expr_depth;
        bool saved_anno = suppress_anno;
        int saved_suite = suite_lambda_ctx;
        jmp_buf* saved_recover = error_capture_set_recover(&jb);
        if (setjmp(jb) == 0) {
            Node* s = stmt();
            error_capture_set_recover(saved_recover);
            cur->next = s;
            cur = cur->next;
        } else {
            error_capture_set_recover(saved_recover);
            locals = saved_locals;
            globals = saved_globals;
            lambda_stack = saved_lambda;
            expr_depth = saved_depth;
            suppress_anno = saved_anno;
            suite_lambda_ctx = saved_suite;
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
        LVar* saved_globals = globals;
        LambdaParse* saved_lambda = lambda_stack;
        int saved_depth = expr_depth;
        bool saved_anno = suppress_anno;
        int saved_suite = suite_lambda_ctx;
        jmp_buf* saved_recover = error_capture_set_recover(&jb);
        if (setjmp(jb) == 0) {
            Node* s = stmt();
            error_capture_set_recover(saved_recover);
            cur->next = s;
            cur = cur->next;
        } else {
            error_capture_set_recover(saved_recover);
            locals = saved_locals;
            globals = saved_globals;
            lambda_stack = saved_lambda;
            expr_depth = saved_depth;
            suppress_anno = saved_anno;
            suite_lambda_ctx = saved_suite;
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
    // 値なし形（step 136 で許可）: 次のトークンが文の終わり
    // （`;`・`}`・ファイル末尾）か、キーワードと違う行にあれば
    // 値を読まず、left_child を NULL のままにする。値の式は
    // `return` / `<-` と同じ行で始まる場合に限る（step 140 修正:
    // 以前は正規形だけがこの行チェックを持たず、改行の先にある
    // 次の文の式を値として静かに飲み込んでいた。糖衣 `<-` の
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

// 条件の直後に `:` も `{` も介さず `?` が来たらエラーにする（step 78）。
// `if a?[0] == 10:` のような v0 の安全添字のつもりの書き方が、条件を
// `a` だけにして、残りを入れ子の if 糖衣文として静かに飲み込んで
// しまうため。コロン形・波括弧形の正当な入れ子（`if c: ? d: ...` や
// `if c { ? d {} }`）は、stmt_branch が区切りを消費してから stmt() を
// 呼ぶので、ここには影響しない
static void reject_cond_question() {
    if (token_is_char(token, '?')) {
        error_at(token_start(token), token_end(token),
                 "条件の直後に`?`は書けません（`?`は文の頭でのみ if の糖衣として使えます）");
    }
}

// for のヘッダ（反復対象・回数）の直後に `[` を伴わない `?` が来たら
// エラーにする（step 81、reject_cond_question の for 版）。そのまま
// 進むと stmt_branch 経由の stmt() が `?` を文頭の if 糖衣として
// 飲み込み、ヘッダの意味を静かに変えてしまうため。安全添え字
// `x@a?[0]` は式として読まれるため、ここには当たらない
static void reject_for_question() {
    if (token_is_char(token, '?')) {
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
        // step 74: `|` は else / elif の糖衣（spell_v0 から移植）。
        // 直後がブロック開始（`:` か `{`）なら else、式が続けば elif
        // として読み、キーワード形と完全に同じ意味にする
        Token* pipe_tok = token;
        token = token->next;
        if (token_is_char(token, ':') || token_is_char(token, '{')) {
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

// ループ変数用の新しいローカル変数ノード。外側に同名の変数が
// あっても必ず新しい変数を作る（ループ変数はループのスコープの
// もの、step 102）
static Node* fresh_var_node(Token* tok) {
    LVar* lvar = register_lvar(tok);
    Node* node = create_node(ND_LVAR);
    node->name = tok->str;
    node->len = tok->len;
    node->offset = lvar->offset;
    node->tok = tok;
    return node;
}

// ---- ループ分解の対象（step 159） ----
// 対象は変数名の葉と括弧グループの木（step 156 の対象ツリーと同じ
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
                 "ループ分解の対象は変数名でなければなりませんが、%sが見つかりました",
                 token_text(token));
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

// 要素を隠し変数から対象ツリーへ分解する代入文を合成する
// （step 156 の分解代入そのもの）。一時スロットと退避スロットは
// `.enum` の書き換えで値2個の平坦形になる場合にも足りるよう
// 2枠ずつ確保する
Node* make_loop_unpack_stmt(Node* targets, int hidden_offset, Token* tok) {
    Node* multi = create_node(ND_MULTIASSIGN);
    multi->loop_unpack = true;
    multi->tok = tok;
    multi->body = targets;
    Node* read = create_node(ND_LVAR);
    read->offset = hidden_offset;
    read->tok = tok;
    multi->args = read;
    multi->array_len = 1;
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
// ローカルで、単独ループ変数と同じ借用になる（step 160。成分を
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
    TopLoopVar** pushed = calloc(nleaves > 0 ? nleaves : 1, sizeof(TopLoopVar*));
    int npushed = 0;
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
        if (is_top_level) {
            pushed[npushed++] = push_top_loop_var(leaf->tok, leaf->offset);
        }
    }
    free(leaves);
    Node* unpack = make_loop_unpack_stmt(targets, hidden_off, kw);
    node->unpack_stmt = unpack;
    Node* body = stmt_branch(kw);
    // 本体は check_for が単一ノードとして検査するため、分解代入と
    // 本体をブロックで包んで1つの本体にする（連鎖の先頭に差し込む
    // だけでは、本体の検査が走らない）
    Node* wrap = create_node(ND_BLOCK);
    wrap->tok = kw;
    unpack->next = body;
    wrap->body = unpack;
    node->then = wrap;
    for (int i = 0; i < npushed; i++) {
        pop_top_loop_var(pushed[i]);
    }
    free(pushed);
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
    // トップレベルでも同じ意味論にする（step 143。以前はグローバル
    // 変数をループ変数にしていたため、同名を違う要素型で再利用
    // できなかった）。名前解決の経路だけが違い、トップレベルでは
    // 束縛を top_loop_vars へ積んで本体の解析中だけそちらを先に
    // 解決させる（本体の他の名前は従来どおりグローバルになる）
    LVar* saved_head = locals;
    register_any();
    node->offset = locals->offset;
    // step 98: 借用モードの添え字スロットも並べて確保しておく
    register_any();
    node->idx_offset = locals->offset;
    // step 104: 書き戻しガードが反復対象の場所の動的部分を退避する
    // 一時スロット2枠も並べて確保しておく（使うかどうかは typecheck
    // が決める。ND_OPASSIGN の一時置き場と同じ方式）
    register_any();
    node->place_offset = locals->offset;
    register_any();
    node->left_child = fresh_var_node(var);
    TopLoopVar* pushed = NULL;
    if (is_top_level) {
        pushed = push_top_loop_var(var, node->left_child->offset);
    }
    node->then = stmt_branch(kw);
    if (pushed) {
        pop_top_loop_var(pushed);
    }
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
        // step 74: for...else でも `|` を else として受ける（v0 と同じ）
        register_any();
        node->val = locals->offset;
        node->els = stmt_branch(else_tok);
    }
    return node;
}

static Node* make_for_count(Node* count, Token* kw) {
    reject_for_question();
    // 束縛なしの回数リピートは Range(0, n) の要素走査として扱う
    Node* node = create_node(ND_FOR);
    node->tok = kw;
    Node* range_call = create_node(ND_FUNCALL);
    range_call->name = "__count_range";
    range_call->len = 13;
    range_call->args = count;
    node->init = range_call;
    // 反復スロットと数え上げ変数もループのスコープに属する（step 102）
    LVar* saved_head = locals;
    register_any();
    node->offset = locals->offset;
    register_any();
    Node* var = create_node(ND_LVAR);
    var->offset = locals->offset;
    node->left_child = var;
    node->then = stmt_branch(kw);
    if (!is_top_level) {
        locals = saved_head;
    }
    Token* else_tok = token;
    // suite の中では、行頭の else がこの for の段より浅ければ外側の
    // 文のものなので付けない（else_attaches_here）
    if (else_attaches_here(token) && (consume_keyword(KW_ELSE) || consume("|"))) {
        // step 74: for...else でも `|` を else として受ける（v0 と同じ）
        register_any();
        node->val = locals->offset;
        node->els = stmt_branch(else_tok);
    }
    return node;
}

// if / elif / while の条件を読む（step 69: 条件の括弧は任意）。
// 条件は通常の完全な式として読み、終わりはブロックの開始（`{` か
// `:`）で判断する。括弧形は primary の括弧式としてそのまま読める
// ため、従来の書き方もそのまま動く。for の頭と同じく、直後の `:`
// が suite の区切りと競合するため、型注釈の `:` は「型 = 」と
// 続く場合だけ注釈として扱う（expr.c の suppress_anno）
static Node* cond_expr() {
    bool saved = suppress_anno;
    int saved_suite = suite_lambda_ctx;
    suppress_anno = true;
    suite_lambda_ctx = SUITE_CTX_NONE;
    Node* node = expr();
    suppress_anno = saved;
    suite_lambda_ctx = saved_suite;
    return node;
}

// for の頭の式（反復対象・回数）を読む。その直後の `:` は suite の
// 区切りになり得るため、式の中の型注釈は「型 = 」と続く場合だけ
// 注釈として扱う（expr.c の suppress_anno）
static Node* header_expr() {
    bool saved = suppress_anno;
    int saved_suite = suite_lambda_ctx;
    suppress_anno = true;
    suite_lambda_ctx = SUITE_CTX_NONE;
    Node* node = expr();
    suppress_anno = saved;
    suite_lambda_ctx = saved_suite;
    return node;
}

static Node* stmt_for(Token* kw) {
    if (loop_unpack_ahead(false)) {
        // ループ分解（step 159）: `for idx, val in upd:`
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

// 引数名の前置の借用印（step 106）を読む。印があれば BORROW_* を、
// 無ければ BORROW_NONE を返す。正規形 `ro` / `rw` は、その後に
// 引数名（識別子）が続く場合だけ印として扱う（引数名そのものが
// ro / rw の場合は印にならない）。記号形は `$`（ro、step 149 で
// `#` から変更）/ `&`（rw）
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
static int parse_params(Type* param_types[6], int param_borrow[6]) {
    int nparams = 0;
    if (!consume(")")) {
        do {
            int borrow = parse_borrow_marker();
            Token* ptok = consume_ident();
            if (!ptok) {
                // 名前の無いパラメータや、リストの途中での EOF。ここで
                // 止めないと register_lvar が NULL を読んで落ちる（step 87）
                char* actual = token_text(token);
                if (actual) {
                    error_at(token_start(token), token_end(token), "引数名が必要ですが、%sが見つかりました", actual);
                } else {
                    error_at(token_start(token), token_end(token), "引数名が必要ですが、ファイルの末尾に達しました");
                }
            }
            register_lvar(ptok);
            if (nparams < 6) {
                param_borrow[nparams] = borrow;
            }
            if (consume(":")) {
                Type* pt = parse_type();
                if (nparams < 6) {
                    param_types[nparams] = pt;
                }
                // 借用は配列型の引数だけ（step 106）。クラス型は
                // 元々参照でコピーが無く、意味を持たないため
                // ここで止める。型変数・無注釈は、実体化や推論で
                // 決まるため通す
                if (borrow != BORROW_NONE && pt && pt->kind == TY_CLASS) {
                    error_at(token_start(ptok), token_end(ptok), "借用引数は配列型の引数にだけ付けられますが、`%.*s`はクラス型です", ptok->len, ptok->str);
                }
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
            error_at(token_start(token), token_end(token), "関数名が必要ですが、%sが見つかりました", token_text(token));
        } else {
            error_at(token_start(token), token_end(token), "関数名が必要ですが、ファイルの末尾に達しました", token_text(token));
        }
    }
    char* name = tok->str;
    int len = tok->len;
    if (!consume("(")) {
        expect("(");
    }
    Type* param_types[6] = {};
    int param_borrow[6] = {};
    int nparams = parse_params(param_types, param_borrow);
    if (nparams > 6) {
        error_at(token_start(tok), token_end(tok), "引数は6個までですが、%d個が指定されています", nparams);
    }
    Type* return_type = NULL;
    if (consume("->")) {
        return_type = parse_return_type();
    }
    Node* body;
    if (consume("{")) {
        body = parse_stmt_list();
    } else if (token->kind == TK_SYMBOL && token->len == 1 && token->str[0] == ':') {
        body = suite_body(tok);
    } else {
        expect("{");
        body = NULL;
    }
    Function* func = calloc(1, sizeof(Function));
    func->name = name;
    func->len = len;
    func->name_tok = tok;
    func->from_prelude = spell_loading_prelude;
    func->body = body;
    func->nparams = nparams;
    func->return_type = return_type;
    memcpy(func->param_types, param_types, sizeof(param_types));
    memcpy(func->param_borrow, param_borrow, sizeof(param_borrow));
    func->klass = klass;
    if (klass && nparams == 0) {
        error_at(token_start(tok), token_end(tok), "メソッドには最初の引数`self`が必要です");
    }
    if (klass && nparams > 0) {
        func->param_types[0] = klass->type;
    }
    // フレーム使用量は、スコープで外れた変数も含めた最大値
    // （locals_hw）から求める。リストを辿る従来の方法では、
    // ブロックを抜けて外れた変数の分が数えられない（step 102）
    int max_offset = locals_hw > 0 ? locals_hw - layout_word_bytes() : 0;
    func->stack_size = layout_align_frame_bytes(max_offset);
    return func;
}

static int lambda_counter = 0;

// 矢印形ラムダの先読み判定: 「識別子 ->」または「(識別子, ...) ->」で始まるか
bool lambda_arrow_ahead() {
    Token* t = token;
    if (t->kind == TK_IDENT) {
        Token* n = t->next;
        return n && n->kind == TK_SYMBOL && n->len == 2 && !memcmp(n->str, "->", 2);
    }
    if (t->kind == TK_SYMBOL && t->len == 1 && t->str[0] == '(') {
        t = t->next;
        if (t->kind == TK_SYMBOL && t->len == 1 && t->str[0] == ')') {
            t = t->next;
            return t->kind == TK_SYMBOL && t->len == 2 && !memcmp(t->str, "->", 2);
        }
        while (true) {
            if (t->kind != TK_IDENT) {
                return false;
            }
            t = t->next;
            if (t->kind == TK_SYMBOL && t->len == 1 && t->str[0] == ',') {
                t = t->next;
                continue;
            }
            if (t->kind == TK_SYMBOL && t->len == 1 && t->str[0] == ')') {
                t = t->next;
                return t->kind == TK_SYMBOL && t->len == 2 && !memcmp(t->str, "->", 2);
            }
            return false;
        }
    }
    return false;
}

// ラムダ式を解析する。arrow なら矢印形（x -> 式）、でなければ fn 完全形。
// 生成した関数は pending_lambdas へ積み、program() がチェーンへ足す
// ラムダ解析の枠（外側スコープの退避と復元）。通常のラムダと
// プレースホルダラムダ（step 168）で共有する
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
    if (is_top_level) {
        // トップレベルでは名前付き変数は globals にあるため、直前の
        // def / prelude の locals を捕捉対象にしない。トップレベルの
        // ループ変数（top_loop_vars）だけを捕捉対象として写す。
        // top_loop_vars は内側が先頭なので、末尾連結で順序を保つ
        LVar* head = NULL;
        LVar** tail = &head;
        for (TopLoopVar* tv = top_loop_vars; tv; tv = tv->next) {
            LVar* lv = calloc(1, sizeof(LVar));
            lv->name = (char*)tv->name;
            lv->len = tv->len;
            lv->offset = tv->offset;
            *tail = lv;
            tail = &lv->next;
        }
        lp->outer_locals = head;
    } else {
        lp->outer_locals = locals;
    }
    lp->outer = lambda_stack;
    lambda_stack = lp;
    frame->lp = lp;
    frame->saved_locals = locals;
    frame->saved_top = is_top_level;
    is_top_level = false;
    locals = NULL;
    // スコープの状態もラムダ専用に切り替える（step 102）
    frame->saved_hw = locals_hw;
    frame->saved_marks = scope_marks;
    scope_marks = NULL;
    locals_hw = 0;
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
    func->captures = lp->captures;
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

Node* parse_lambda(bool arrow, Token* kw) {
    LambdaFrame frame;
    lambda_frame_begin(&frame);

    Type* param_types[6] = {};
    int param_borrow[6] = {};
    int nparams = 0;
    Type* return_type = NULL;
    Node* body;
    if (arrow) {
        if (consume("(")) {
            if (!consume(")")) {
                do {
                    Token* p = consume_ident();
                    if (!p) {
                        error_at(token_start(token), token_end(token), "引数名が必要ですが、%sが見つかりました", token_text(token));
                    }
                    register_lvar(p);
                    nparams++;
                } while (consume(","));
                expect(")");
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
            nparams = 1;
        }
        if (nparams > 6) {
            error_at(token_start(kw), token_end(kw), "引数は6個までですが、%d個が指定されています", nparams);
        }
        Token* arrow_tok = token;
        expect("->");
        Node* ret = create_node(ND_RETURN);
        ret->tok = arrow_tok;
        ret->left_child = expr();
        body = ret;
    } else {
        token = token->next;
        expect("(");
        int lambda_borrow[6] = {};
        nparams = parse_params(param_types, lambda_borrow);
        memcpy(param_borrow, lambda_borrow, sizeof(param_borrow));
        if (nparams > 6) {
            error_at(token_start(kw), token_end(kw), "引数は6個までですが、%d個が指定されています", nparams);
        }
        if (consume("->")) {
            return_type = parse_return_type();
        }
        expect("{");
        int saved_depth = expr_depth;
        bool saved_anno = suppress_anno;
        int saved_suite = suite_lambda_ctx;
        expr_depth = 0;
        suppress_anno = false;
        suite_lambda_ctx = SUITE_CTX_NONE;
        body = parse_stmt_list();
        expr_depth = saved_depth;
        suppress_anno = saved_anno;
        suite_lambda_ctx = saved_suite;
    }

    Node* node = lambda_frame_finish(&frame, body, nparams, param_types,
            param_borrow, return_type, kw);
    if (arrow) {
        node->func->lambda_expr_body = true;
    }
    return node;
}

// step 171: `=>` ラムダの先読み判定。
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

// step 171: `=>` ラムダ（式本体と `=>:` スイート本体）を解析する
Node* parse_fat_lambda(Token* kw) {
    LambdaFrame frame;
    lambda_frame_begin(&frame);

    Type* param_types[6] = {};
    int param_borrow[6] = {};
    int nparams = 0;
    Type* return_type = NULL;

    if (consume("(")) {
        nparams = parse_params(param_types, param_borrow);
        if (nparams > 6) {
            error_at(token_start(kw), token_end(kw), "引数は6個までですが、%d個が指定されています", nparams);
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
        nparams = 1;
    }

    Token* arrow_tok = token;
    expect("=>");

    Node* body;
    bool expr_body = false;
    if (token->kind == TK_SYMBOL && token->len == 1 && token->str[0] == ':') {
        Token* colon = token;
        if (suite_lambda_ctx == SUITE_CTX_CALL_ARG) {
            error_at(token_start(colon), token_end(colon),
                "呼び出し引数の中では`=>:`のスイート本体は書けません（`f = (...) =>:`のように変数へ代入してから渡してください）");
        }
        if (suite_lambda_ctx != SUITE_CTX_STMT || expr_depth > 0) {
            error_at(token_start(colon), token_end(colon),
                "この位置では`=>:`のスイート本体は書けません（代入の右辺や return に切り出して書いてください）");
        }
        int saved_suite = suite_lambda_ctx;
        suite_lambda_ctx = SUITE_CTX_NONE;
        body = suite_body(kw);
        suite_lambda_ctx = saved_suite;
        suite_lambda_ended = true;
    } else {
        expr_body = true;
        Node* ret = create_node(ND_RETURN);
        ret->tok = arrow_tok;
        ret->left_child = parse_fat_lambda_body_expr();
        body = ret;
    }

    Node* node = lambda_frame_finish(&frame, body, nparams, param_types,
            param_borrow, return_type, kw);
    node->func->lambda_expr_body = expr_body;
    node->func->is_fat_lambda = true;
    return node;
}

// プレースホルダラムダ（step 168）: `_ * 2` や `_1 + _2` のような、
// プレースホルダを含む式全体をラムダにする。引数は `_1` .. `_arity`
// で、`_` は `_1` の別名（同じスロットを指す）。引数の型は通常の
// 矢印ラムダと同じく期待型から決まる。式の読み取りは通常の expr()
// で、プレースホルダ名は引数として束縛済みのため、内側のスロット
// では再度ラムダ化されない。外側の変数は通常のラムダと同じく
// 値コピーで捕捉される
Node* parse_placeholder_lambda(int arity, Token* first) {
    static char* names[6] = {"_1", "_2", "_3", "_4", "_5", "_6"};
    LambdaFrame frame;
    lambda_frame_begin(&frame);
    int first_offset = 0;
    for (int i = 0; i < arity; i++) {
        Token param = {};
        param.kind = TK_IDENT;
        param.str = names[i];
        param.len = 2;
        LVar* var = register_lvar(&param);
        if (i == 0) {
            first_offset = var->offset;
        }
    }
    // `_` は第1引数の別名。新しいスロットは取らず、同じオフセットを
    // 指す名前だけを locals の先頭へ足す
    LVar* alias = calloc(1, sizeof(LVar));
    alias->name = "_";
    alias->len = 1;
    alias->offset = first_offset;
    alias->next = locals;
    locals = alias;
    Node* ret = create_node(ND_RETURN);
    ret->tok = first;
    ret->left_child = expr();
    Node* node = lambda_frame_finish(&frame, ret, arity, NULL, NULL, NULL, first);
    node->func->lambda_expr_body = true;
    node->func->is_placeholder = true;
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
        // step 172: 追加の型変数を持つ配列メソッド（sort_by / sorted_by /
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
        LVar* saved_globals = globals;
        LambdaParse* saved_lambda = lambda_stack;
        int saved_depth = expr_depth;
        bool saved_anno = suppress_anno;
        int saved_ctx_depth = block_ctx_depth;
        jmp_buf* saved_recover = error_capture_set_recover(&jb);
        if (setjmp(jb) == 0) {
            class_member(cur, klass, offset);
            error_capture_set_recover(saved_recover);
        } else {
            error_capture_set_recover(saved_recover);
            locals = saved_locals;
            globals = saved_globals;
            lambda_stack = saved_lambda;
            expr_depth = saved_depth;
            suppress_anno = saved_anno;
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

static void class_decl(Function** cur) {
    consume_keyword(KW_CLASS);
    Token* tok = consume_ident();
    if (!tok) {
        error_at(token_start(token), token_end(token), "クラス名が必要ですが、%sが見つかりました", token_text(token));
    }
    Class* klass = register_class(tok->str, tok->len);
    // 同名クラスの再定義はエラー（step 91）。先行スキャンの仮登録では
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
    klass->declared = true;
    klass->decl_tok = tok;
    if (consume("<")) {
        int count = 0;
        Token* extra = NULL;
        do {
            Token* tparam = consume_ident();
            if (!tparam) {
                error_at(token_start(token), token_end(token), "型パラメータ名が必要ですが、%sが見つかりました", token_text(token));
            }
            if (count < MAX_TPARAMS) {
                klass->tparams[count] = tparam->str;
                klass->tparam_lens[count] = tparam->len;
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
        LVar* saved_globals = globals;
        LambdaParse* saved_lambda = lambda_stack;
        int saved_depth = expr_depth;
        bool saved_anno = suppress_anno;
        int saved_ctx_depth = block_ctx_depth;
        jmp_buf* saved_recover = error_capture_set_recover(&jb);
        if (setjmp(jb) == 0) {
            class_member(cur, klass, &offset);
            error_capture_set_recover(saved_recover);
        } else {
            error_capture_set_recover(saved_recover);
            locals = saved_locals;
            globals = saved_globals;
            lambda_stack = saved_lambda;
            expr_depth = saved_depth;
            suppress_anno = saved_anno;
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
static void class_member(Function** cur, Class* klass, int* offset) {
    // 空の区切り（余分な `;`）は読み飛ばす。`}` は class_decl 側が消費する
    while (consume(";")) {
    }
    if (token->kind == TK_SYMBOL && token->len == 1 && token->str[0] == '}') {
        return;
    }
    if (token->kind == TK_KEYWORD && token->keyword == KW_DEF) {
        (*cur)->next = function(klass);
        *cur = (*cur)->next;
        return;
    }
    // memo def（step 163）はトップレベルの関数だけ。メソッドに付けた
    // 場合は、フィールド宣言として読み違える前に案内を出す
    // （キャプチャ継続時は通常のメソッドとして読み進める）
    if (token->kind == TK_IDENT && token->len == 4 && !memcmp(token->str, "memo", 4)
            && token->next && token->next->line == token->line
            && token->next->kind == TK_KEYWORD && token->next->keyword == KW_DEF) {
        error_at(token_start(token), token_end(token),
                 "`memo def`はメソッドには付けられません。トップレベルの関数にだけ付けられます");
        token = token->next;
        (*cur)->next = function(klass);
        *cur = (*cur)->next;
        return;
    }
    Token* field_tok = consume_ident();
    if (!field_tok) {
        error_at(token_start(token), token_end(token), "フィールド名が必要ですが、%sが見つかりました", token_text(token));
    }
    for (Field* f = klass->fields; f; f = f->next) {
        if (f->len == field_tok->len && !memcmp(f->name, field_tok->str, f->len)) {
            error_at(token_start(field_tok), token_end(field_tok), "フィールド`%.*s`は既に定義されています", field_tok->len, field_tok->str);
        }
    }
    expect(":");
    Field* field = calloc(1, sizeof(Field));
    field->name = field_tok->str;
    field->len = field_tok->len;
    field->type = parse_type();
    field->offset = *offset;
    *offset += layout_field_bytes(field->type);
    field->next = klass->fields;
    klass->fields = field;
    expect_stmt_end("フィールド");
}

static bool token_is_symbol(Token* t, char* symbol) {
    int len = strlen(symbol);
    return t->kind == TK_SYMBOL && t->len == len && !memcmp(symbol, t->str, t->len);
}

// ---- step 155: 複数テストケースのセクション（TESTCASE / @@） ----
// トップレベルに1回だけ置けるマーカー。以後のトップレベル文は
// 「ケース本体」として合成関数 __spell_testcase の本体になり、
// マーカー位置には「入力から T を読み、本体を T 回呼ぶ」駆動文が
// 置かれる。本体を関数化することで、ローカル変数はケースごとに
// まっさらになる（ケースの独立性）。マーカーより前の def・
// グローバル初期化は従来どおり1回だけ実行される
static bool tc_active = false;
static Node tc_body_head;
static Node* tc_body_cur = NULL;
static int tc_body_hw = 0;
static Token* tc_marker_tok = NULL;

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

// マーカー位置の駆動文をトップレベル文の並びへ足す:
//   tmp = in; tmp 回 __spell_testcase() を呼ぶループ
// ループは個数形入力の展開（append_count_input）と同じ ND_FOR
// （__count_range 経由）の形で組み立てる。スロットはトップレベル
// 文の枠から取るため、呼び出し側で is_top_level を立てておくこと
static void append_testcase_driver(Node** stmt_cur, Token* mtok) {
    register_any();
    int tmp_offset = locals->offset;
    register_any();
    int iter_offset = locals->offset;
    register_any();
    int var_offset = locals->offset;
    Node* input = create_node(ND_INPUT);
    input->val = 0;
    input->tok = mtok;
    Node* assign = create_node(ND_ASSIGN);
    assign->left_child = make_lvar_ref(tmp_offset, mtok);
    assign->right_child = input;
    assign->tok = mtok;
    Node* range_call = create_node(ND_FUNCALL);
    range_call->name = "__count_range";
    range_call->len = 13;
    range_call->tok = mtok;
    range_call->args = make_lvar_ref(tmp_offset, mtok);
    Node* call = create_node(ND_FUNCALL);
    call->name = "__spell_testcase";
    call->len = 16;
    call->tok = mtok;
    Node* block = create_node(ND_BLOCK);
    block->body = call;
    block->tok = mtok;
    Node* loop = create_node(ND_FOR);
    loop->tok = mtok;
    loop->init = range_call;
    loop->offset = iter_offset;
    loop->left_child = make_lvar_ref(var_offset, mtok);
    loop->then = block;
    (*stmt_cur)->next = assign;
    assign->next = loop;
    *stmt_cur = loop;
}

// TESTCASE 本体の解析中に現れた def / class を読む。定義そのものは
// 従来どおりトップレベルの定義として扱う（ケースごとに定義される
// わけではない）が、function() はパーサのローカル変数まわりを
// 丸ごと初期化するため、本体側の状態を退避してから呼ぶ
// （parse_lambda の退避と同じ作法）
static void parse_toplevel_def_in_tc(Function** cur, bool is_class) {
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

// memo def（step 163）: 現在のトークンが文脈キーワード `memo` で、
// 同じ行に `def` か、コロン形の関数定義（`:名前(`）が続く場合だけ
// 真。`memo` は通常の識別子のままなので、変数・関数名としての
// `memo` は壊れない。単独の `memo` 文の次の行に def が来る形も、
// 同じ行の条件で従来どおり文として読まれる
static bool memo_def_ahead() {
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
    // コロン形 `memo :fib(n):`。注釈つき変数 `memo: int = 5` は
    // `:` の後に識別子が来ても `(` が続かないため当たらない
    if (token_is_char(n, ':') && n->next && n->next->kind == TK_IDENT
            && n->next->next && token_is_char(n->next->next, '(')) {
        return true;
    }
    return false;
}

// トップレベルの項目を1つ読む（クラス定義・関数定義・文）
static void parse_top_item(Function** cur, Node** stmt_cur) {
    Token* mtok = testcase_marker_ahead();
    if (mtok) {
        if (tc_active) {
            error_at(token_start(mtok), token_end(mtok),
                     "`TESTCASE` / `@@`マーカーは1回だけ書けます");
        }
        consume_testcase_marker(mtok);
        tc_active = true;
        tc_marker_tok = mtok;
        is_top_level = true;
        append_testcase_driver(stmt_cur, mtok);
        is_top_level = false;
        // 以後の文は合成関数の本体として読む。関数本体と同じ初期化
        locals = NULL;
        scope_reset();
        return;
    }
    if (token->kind == TK_KEYWORD && token->keyword == KW_CLASS) {
        if (tc_active) {
            parse_toplevel_def_in_tc(cur, true);
        } else {
            class_decl(cur);
        }
    } else if (memo_def_ahead()
            || (token->kind == TK_KEYWORD && token->keyword == KW_DEF)
            || consume(":")) {
        // memo def（step 163）: `memo` を消費してから通常の関数定義
        // として読み、印だけを付ける。分解は typecheck が行う
        bool is_memo = memo_def_ahead();
        if (is_memo) {
            token = token->next;
            consume(":");
        }
        if (tc_active) {
            parse_toplevel_def_in_tc(cur, false);
        } else {
            (*cur)->next = function(NULL);
            *cur = (*cur)->next;
        }
        if (is_memo) {
            (*cur)->memo = true;
        }
    } else if (tc_active) {
        tc_body_cur->next = stmt();
        tc_body_cur = tc_body_cur->next;
        if (locals_hw > tc_body_hw) {
            tc_body_hw = locals_hw;
        }
    } else {
        is_top_level = true;
        (*stmt_cur)->next = stmt();
        *stmt_cur = (*stmt_cur)->next;
        is_top_level = false;
    }
}

Function* program() {
    top_max_offset = 0;
    // step 155: TESTCASE セクションの状態はプログラムごとに初期化
    tc_active = false;
    tc_body_head.next = NULL;
    tc_body_cur = &tc_body_head;
    tc_body_hw = 0;
    tc_marker_tok = NULL;
    Token* head_t = token;
    for (Token* t = head_t; t->kind != TK_EOF; t = t->next) {
        if (t->kind == TK_KEYWORD && t->keyword == KW_CLASS && t->next->kind == TK_IDENT) {
            Class* klass = register_class(t->next->str, t->next->len);
            // 型パラメータも先に登録しておく。宣言より前の注釈（前方参照）でも
            // 型引数の個数を検証できるようにするため
            Token* u = t->next->next;
            if (u && token_is_symbol(u, "<")) {
                int count = 0;
                u = u->next;
                while (u && u->kind == TK_IDENT) {
                    if (count < MAX_TPARAMS) {
                        klass->tparams[count] = u->str;
                        klass->tparam_lens[count] = u->len;
                    }
                    count++;
                    u = u->next;
                    if (!u || !token_is_symbol(u, ",")) {
                        break;
                    }
                    u = u->next;
                }
                // 個数は丸めずに記録する。上限超えの宣言では、注釈側の個数検証で
                // 隠さず class_decl 側の上限エラーを出させるため
                klass->tparam_count = count;
            }
        }
    }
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
        if (t->kind == TK_KEYWORD && t->keyword == KW_CLASS && t->next->kind == TK_IDENT) {
            // ヘッダ（名前と型パラメータ）の直後が `{` なら波括弧形式、
            // `:` ならインデント形式。ヘッダの途中では名前・`<`・
            // `>`・`,` しか現れないので、それ以外が来たら諦める
            for (Token* u = t->next; u->kind != TK_EOF; u = u->next) {
                if (token_is_symbol(u, "{")) {
                    break;
                }
                if (token_is_symbol(u, ":")) {
                    class_indent = line_indent_of(t);
                    break;
                }
                if (u->kind != TK_IDENT && !token_is_symbol(u, "<") && !token_is_symbol(u, ">") && !token_is_symbol(u, ",")) {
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
        TopLoopVar* saved_tlv = top_loop_vars;
        int saved_depth = expr_depth;
        bool saved_anno = suppress_anno;
        int saved_suite = suite_lambda_ctx;
        int saved_ctx_depth = block_ctx_depth;
        // step 155: TESTCASE 本体の解析中に def / class の項目が失敗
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
            top_loop_vars = saved_tlv;
            expr_depth = saved_depth;
            suppress_anno = saved_anno;
            suite_lambda_ctx = saved_suite;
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
    // step 155: TESTCASE 本体を合成関数として関数チェーンの末尾へ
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
        tc_fn->len = 16;
        tc_fn->name_tok = tc_marker_tok;
        tc_fn->from_prelude = spell_loading_prelude;
        tc_fn->body = tc_block;
        tc_fn->nparams = 0;
        tc_fn->return_type = &ty_void;
        int tc_max_offset = tc_body_hw > 0 ? tc_body_hw - layout_word_bytes() : 0;
        tc_fn->stack_size = layout_align_frame_bytes(tc_max_offset);
        Function* tail = head.next;
        while (tail && tail->next) {
            tail = tail->next;
        }
        if (tail) {
            tail->next = tc_fn;
        } else {
            head.next = tc_fn;
        }
    }
    bool has_main = false;
    for (Function* fn = head.next; fn; fn = fn->next) {
        if (!fn->klass && fn->len == 4 && !memcmp(fn->name, "main", 4)) {
            has_main = true;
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
    init->stack_size = layout_align_frame_bytes(top_max_offset);
    if (spell_loading_prelude) {
        // prelude のトップレベル文は初期化として扱う（step 104）。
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
// 足して返す（step 88）。トップレベル文も `def main` も無いプログラ
// ム（定義だけのファイルや空ファイル）は、入口が無いとリンクできな
// いため。program() は prelude とユーザーコードで別々に呼ばれるの
// で、合成は結合後の全体に対して呼び出し側（main.c）が1回だけ行う
Function* ensure_entry_point(Function* prog) {
    for (Function* fn = prog; fn; fn = fn->next) {
        if (!fn->klass && fn->len == 4 && !memcmp(fn->name, "main", 4)) {
            return prog;
        }
    }
    Node* ret = create_node(ND_RETURN);
    ret->left_child = create_number_node(0);
    Node* block = create_node(ND_BLOCK);
    block->body = ret;
    Function* init = calloc(1, sizeof(Function));
    init->body = block;
    init->stack_size = 0;
    init->name = "main";
    init->len = 4;
    init->next = prog;
    return init;
}

static LVar* find_lvar(Token* tok) {
    for (LVar* var = locals; var; var = var->next) {
        if (var->len == tok->len && !memcmp(var->name, tok->str, tok->len)) {
            return var;
        }
    }
    return NULL;
}

static LVar* find_gvar(Token* tok) {
    for (LVar* var = globals; var; var = var->next) {
        if (var->len == tok->len && !memcmp(var->name, tok->str, tok->len)) {
            return var;
        }
    }
    return NULL;
}

Class* find_class(char* name, int len) {
    for (Class* c = classes; c; c = c->next) {
        if (c->len == len && !memcmp(c->name, name, len)) {
            return c;
        }
    }
    return NULL;
}

// 登録済みクラスの一覧の先頭（step 141）。LSP の意味ハイライトが、
// クラス定義位置とフィールド定義位置を辿るために使う
Class* spell_all_classes(void) {
    return classes;
}
