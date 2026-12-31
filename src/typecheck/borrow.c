#include "typecheck_internal.h"
#include "parse/parse_internal.h"

// ---- 配列の束縛コピー ----
//
// 配列は値セマンティクス: 束縛（代入・戻り値・リテラルの要素・
// append の引数）ではディープコピーされ、使いまわし（エイリアス）の
// 概念を持たない。コピーの深さは静的な型から決める（配列の入れ子
// 段数。__rt_spell_copy_array の深さ引数は段数 - 1）。型が分からない
// 値（型不明を含む型）は深さが決められないのでコピーできない
// （現状維持。language-design.md に明記）。
// クラスインスタンスは対象外で、従来どおり参照のまま

// 検査済みの式が「他と共有されない新しい配列」を生む種別かどうか。
// リテラルは評価ごとに malloc され、[fill; n] の各スロット
// は独立（fill 規則）。呼び出し結果は、被呼び出し側の
// 戻り値コピーと引数コピーで独立性が保証される（組み込み・外部関数
// で配列を返すものは、実行時ヘルパが毎回新しい配列を作るものだけ）
bool expr_is_fresh(Node* expr) {
    // 番兵化の包みは値をそのまま届ける
    if (expr->kind == ND_RANGESUM && expr->val == 3) {
        return expr_is_fresh(expr->left_child);
    }
    switch (expr->kind) {
        case ND_MEMBER:
            // 括弧なしの呼び出しも、通常の呼び出しと同じ所有規則。
            return expr->func && expr->func->return_type
                && (expr->func->return_type->kind == TY_ARRAY
                    || type_is_owned_class(expr->func->return_type));
        case ND_CONDITIONAL:
        case ND_ARRAY:
        case ND_NEWARRAY:
        case ND_FUNCALL:
        case ND_MCALL:
        case ND_VCALL:
        case ND_COPY:
        case ND_ENUM_MAKE:
        case ND_TUPLE:
        case ND_TCOPY:
        case ND_TBOX:
        case ND_VCOPY:
            return true;
        case ND_BLOCK:
            // 内包表記の書き換えブロックは新しい配列を生む
            // （通常のブロックは値を持たない）
            return expr->comp_block || expr->owned_result_block;
        case ND_INDEX:
            // 1文字キャッシュの str は不滅なので、共有数を増やさずに持てる
            return expr->left_child->kind == ND_GVAR && expr->left_child->len == 11
                && !memcmp(expr->left_child->name, "__char_strs", 11);
        default:
            return false;
    }
}

// 束縛地点で式を包む。型 t が配列型で、式がフレッシュでなければ
// ND_COPY で包んだノードを返し、それ以外は式をそのまま返す。
// タプル型も値セマンティクスなので、同じ流儀で
// ND_TCOPY で包む
Node* bind_copy(Node* expr, Type* t) {
    // 型不明の束縛先へ [int] を含む値を格納すると、以後の
    // 型不明の書き換えで区間和キャッシュを無効化できないため番兵化
    if (t && (t->kind == TY_UNKNOWN || t->kind == TY_VAR)
            && expr && expr->type && rangesum_contains(expr->type)) {
        return rangesum_disable_wrap(expr, expr->type, false);
    }
    // 束縛の受け渡し種別はレイアウト層が決める。ND_COPY / ND_TCOPY は
    // 「独立コピーが必要」という意味だけを持ち、複製の実体は格納形式
    // （現行はヒープレコード、後段では格納場所への複写）に委ねる
    if (layout_bind_transfer_kind(t, expr_is_fresh(expr), false)
            != TRANSFER_INDEPENDENT_COPY) {
        return expr;
    }
    if (t->kind == TY_TUPLE) return make_tcopy_node(expr, t);
    if (type_is_owned_class(t)) {
        Node* c = create_node(ND_VCOPY);
        c->left_child = expr;
        c->type = t;
        c->tok = expr->tok;
        c->transfer_kind = TRANSFER_INDEPENDENT_COPY;
        return c;
    }
    Node* c = create_node(ND_COPY);
    c->left_child = expr;
    c->type = t;
    c->tok = expr->tok;
    c->transfer_kind = TRANSFER_INDEPENDENT_COPY;
    return c;
}

// リテラルの要素など、連結リストの途中にあるノードをその場で包む版
void bind_copy_in_place(Node* e, Type* t) {
    if (layout_bind_transfer_kind(t, expr_is_fresh(e), false)
            != TRANSFER_INDEPENDENT_COPY) {
        return;
    }
    Node* inner = malloc(sizeof(Node));
    *inner = *e;
    inner->next = NULL;
    Node* nxt = e->next;
    Token* tok = e->tok;
    memset(e, 0, sizeof(Node));
    e->kind = t->kind == TY_TUPLE ? ND_TCOPY : (type_is_owned_class(t) ? ND_VCOPY : ND_COPY);
    if (e->kind == ND_TCOPY && tuple_inline_eligible(t) && current_fn) e->temp_offset = alloc_tuple_temp(t);
    e->transfer_kind = TRANSFER_INDEPENDENT_COPY;
    e->left_child = inner;
    e->type = t;
    e->tok = tok;
    e->next = nxt;
}

// ---- 借用引数 ----
//
// `ro`（読み取り専用）/ `rw`（書き換え可能）の借用引数。被呼び出し側
// はプロローグのコピーをせず、呼び出し側の配列を借りる。借りた
// 引数は Drop の対象外（所有は呼び出し側）で、外へ出す場面
// （return・格納・捕捉）では通常の束縛コピーに戻る。ro を通じた
// 書き換えはコンパイルエラーにする。rw は呼び出し側のスロットの
// アドレスを引数レジスタで受け取り、要素の書き換え・成長・
// 付け替えの全てが呼び出し側へ反映される（アドレスは借用の範囲
// 内でのみ使われ、逃がす経路は作らない）

// ノードが「現在の関数の引数そのものの読み取り」なら、その引数の
// 借用種別を返す。引数でなければ BORROW_NONE
int var_borrow_kind(Node* var) {
    if (!current_fn || !var || var->kind != ND_LVAR) {
        return BORROW_NONE;
    }
    int idx = layout_param_index(var->offset);
    if (idx < 0 || idx >= current_fn->nparams || idx >= MAX_PARAMS) {
        return BORROW_NONE;
    }
    return current_fn->param_borrow[idx];
}

// 場所式の根を返す。添え字・フィールド・デリファレンスを辿る。
// クラスの添え字は検査後のメソッド呼び出しや Dict の射影にもなる。
Node* place_root(Node* e) {
    while (e) {
        if (e->kind == ND_BLOCK && (e->proj_key || e->dict_read_index)) {
            e = e->body->right_child;
            continue;
        }
        if (!(e->kind == ND_INDEX || e->kind == ND_TINDEX
                || (e->kind == ND_MCALL && e->name
                    && ((e->len == 11 && !memcmp(e->name, "__getitem__", 11))
                        || (e->len == 17 && !memcmp(e->name, "__get_or_insert__", 17))))
                || (e->kind == ND_MEMBER && !e->func)
                || (e->kind == ND_UNARY && e->op.unop == OP_DEREF))) {
            break;
        }
        e = e->left_child;
    }
    return e;
}

// 場所の根が借用引数なら、その借用種別を返す
int place_borrow_kind(Node* place) {
    return var_borrow_kind(place_root(place));
}

// 借用引数へ渡せる「場所」かどうか。変数・グローバル・捕捉変数・
// 添え字・フィールド・デリファレンス結果は、アドレスが取れる
bool is_place_expr(Node* e) {
    if (!e) {
        return false;
    }
    switch (e->kind) {
    case ND_LVAR:
    case ND_GVAR:
    case ND_CAPVAR:
    case ND_INDEX:
        return true;
    case ND_MEMBER:
        return !e->func;
    case ND_UNARY:
        return e->op.unop == OP_DEREF;
    default:
        return false;
    }
}

void keep_place_tuple_box(Node* place) {
    if (place->kind == ND_GVAR) {
        LVar* var = find_global_slot(place);
        if (var) {
            var->keep_tuple_box = true;
        }
    } else if (place->kind == ND_CAPVAR) {
        Capture* c = find_current_capture(place->offset);
        if (c) {
            c->keep_tuple_box = true;
        }
    } else {
        Field* f = member_field(place);
        if (f) {
            f->keep_tuple_box = true;
        }
    }
}

// 1つの実引数（またはレシーバ）を、対応する引数の借用種別に合わせる。
//ro 引数へはそのまま渡す（被呼び出し側がコピーを
// 省く）。rw 引数へは、場所なら borrow_addr 印付きのアドレス取りに
// 包み、場所でない式は一時スロットへ実体化して（代入＋スロットの
// アドレスのブロック式に化けさせる）借りる。実体化した値は呼び出し
// の間だけ有効で、呼び出し後は残らない（解放もしない）
void apply_borrow_arg(Node** argp, Function* callee, int pi, Node* call) {
    (void)call;
    if (!callee || pi < 0 || pi >= MAX_PARAMS) {
        return;
    }
    Node* arg = *argp;
    if (!arg) {
        return;
    }
    if (callee->param_borrow[pi] == BORROW_RW && unmarked_param_root(current_fn, arg)) {
        reject_unmarked_write(current_fn, arg, arg);
        return;
    }
    // 型不明の値を借用引数へ渡すと、被呼び出し側で構築
    // された区間和キャッシュを呼び出し側の型不明の書き換えで
    // 無効化できないため、先に番兵化する
    if (callee->param_borrow[pi] != BORROW_NONE
            && arg->type && arg->type->kind == TY_UNKNOWN
            && callee->param_types[pi]
            && rangesum_contains(callee->param_types[pi])) {
        if (callee->param_borrow[pi] == BORROW_RO) {
            *argp = rangesum_disable_wrap(arg, callee->param_types[pi], false);
            return;
        }
        if (is_place_expr(arg)) {
            *argp = rangesum_disable_wrap(arg, callee->param_types[pi], true);
            return;
        }
    }
    if (callee->param_borrow[pi] == BORROW_RO && tuple_inline_eligible(arg->type)) {
        keep_place_tuple_box(arg);
    }
    if (callee->param_borrow[pi] != BORROW_RW) {
        return;
    }
    // 読み取り専用の引数を根に持つ場所は、書き換え借用へ渡せない
    if (place_borrow_kind(arg) == BORROW_RO) {
        Node* root = place_root(arg);
        error_node(arg, "読み取り専用の引数`%.*s`は、書き換え借用引数へ渡せません", root->len, root->name);
        return;
    }
    if (is_place_expr(arg)) {
        keep_place_tuple_box(arg);
        Node* addr = create_node(ND_UNARY);
        addr->op.unop = OP_ADDR;
        addr->left_child = arg;
        addr->borrow_addr = true;
        addr->transfer_kind = TRANSFER_BORROW;
        addr->tok = arg->tok;
        addr->type = arg->type;
        // 引数リストの繋ぎを引き継ぐ
        addr->next = arg->next;
        arg->next = NULL;
        *argp = addr;
        return;
    }
    int off = tc_temp_slot();
    if (arg->type) {
        tc_set_slot_type(layout_frame_slot_index(off), arg->type);
    }
    Node* slot = create_node(ND_LVAR);
    slot->offset = off;
    slot->tok = arg->tok;
    slot->type = arg->type;
    Node* assign = create_node(ND_ASSIGN);
    assign->left_child = slot;
    assign->right_child = arg;
    assign->no_bind_copy = true;
    assign->tok = arg->tok;
    Node* slot_read = create_node(ND_LVAR);
    slot_read->offset = off;
    slot_read->tok = arg->tok;
    slot_read->type = arg->type;
    Node* addr = create_node(ND_UNARY);
    addr->op.unop = OP_ADDR;
    addr->left_child = slot_read;
    addr->borrow_addr = true;
    addr->transfer_kind = TRANSFER_BORROW;
    addr->tok = arg->tok;
    Node* block = create_node(ND_BLOCK);
    block->body = assign;
    assign->next = addr;
    block->type = arg->type;
    block->tok = arg->tok;
    // 引数リストの繋ぎを引き継ぐ
    block->next = arg->next;
    arg->next = NULL;
    *argp = block;
}

// 呼び出しの引数列へ借用を適用する。first は args の先頭が対応する
// 引数番号（通常呼び出しは 0、メソッド呼び出しは 1）
void apply_borrow_args(Node* call, Function* callee, int first) {
    int i = first;
    for (Node** pp = &call->args; *pp; pp = &(*pp)->next, i++) {
        apply_borrow_arg(pp, callee, i, call);
    }
}

// 配列の入れ子の深さ引数（__rt_spell_copy_array /
// __rt_spell_free_array と同じ規約: 段数 - 1）
int array_depth(Type* t) {
    int d = 0;
    for (; t && t->kind == TY_ARRAY; t = t->elem) {
        d++;
    }
    return d > 0 ? d - 1 : 0;
}

// 借用モードのループ変数の記録。ループ変数のスロットは
// 反復対象の要素を借りているだけで所有しないため、終了時ドロップ・
// 付け替えドロップ・return の所有移転（コピー省略）の全てから外す。
// グローバルがループ変数の場合も同じ（付け替えドロップを付けない）
typedef struct BorrowVar BorrowVar;
struct BorrowVar {
    Function* fn;   // ローカル用。グローバルでは NULL
    int offset;     // ローカル用
    char* name;     // グローバル用
    int len;
    bool is_global;
    BorrowVar* next;
};
static BorrowVar* borrow_vars;

void mark_borrow_local(Function* fn, int offset) {
    for (BorrowVar* b = borrow_vars; b; b = b->next) {
        if (!b->is_global && b->fn == fn && b->offset == offset) {
            return;
        }
    }
    BorrowVar* b = calloc(1, sizeof(BorrowVar));
    b->fn = fn;
    b->offset = offset;
    b->next = borrow_vars;
    borrow_vars = b;
}

void mark_borrow_global(char* name, int len) {
    for (BorrowVar* b = borrow_vars; b; b = b->next) {
        if (b->is_global && b->len == len && !memcmp(b->name, name, len)) {
            return;
        }
    }
    BorrowVar* b = calloc(1, sizeof(BorrowVar));
    b->is_global = true;
    b->name = name;
    b->len = len;
    b->next = borrow_vars;
    borrow_vars = b;
}

bool is_borrow_local(Function* fn, int offset) {
    for (BorrowVar* b = borrow_vars; b; b = b->next) {
        if (!b->is_global && b->fn == fn && b->offset == offset) {
            return true;
        }
    }
    return false;
}

void mark_borrow_locals(Function* fn, bool* bad, int max_slots) {
    for (BorrowVar* b = borrow_vars; b; b = b->next) {
        if (!b->is_global && b->fn == fn) {
            int slot = layout_frame_slot_index(b->offset);
            if (slot >= 1 && slot < max_slots && layout_frame_slot_offset(slot) == b->offset) {
                bad[slot] = true;
            }
        }
    }
}

bool is_borrow_global(char* name, int len) {
    for (BorrowVar* b = borrow_vars; b; b = b->next) {
        if (b->is_global && b->len == len && !memcmp(b->name, name, len)) {
            return true;
        }
    }
    return false;
}

// 借用モードのループ変数（と反復元を置く隠しスロット）が指す反復対象。
// 効果解析が、ループ変数への書き込みを反復対象への書き込みに読み替える
typedef struct BorrowSource BorrowSource;
struct BorrowSource {
    Function* fn;    // グローバルでは NULL
    int offset;
    char* name;      // グローバルのみ
    int len;
    Node* source;
    BorrowSource* next;
};
static BorrowSource* borrow_sources;

static void add_borrow_source(Function* fn, int offset, char* name, int len, Node* source) {
    BorrowSource* b = calloc(1, sizeof(BorrowSource));
    b->fn = fn;
    b->offset = offset;
    b->name = name;
    b->len = len;
    b->source = source;
    b->next = borrow_sources;
    borrow_sources = b;
}

void record_borrow_slot_source(Function* fn, int offset, Node* source) {
    add_borrow_source(fn, offset, NULL, 0, source);
}

void record_borrow_source(Function* fn, Node* var, Node* source) {
    if (var->kind == ND_LVAR) {
        add_borrow_source(fn, var->offset, NULL, 0, source);
    } else if (var->kind == ND_GVAR) {
        add_borrow_source(NULL, 0, var->name, var->len, source);
    }
}

// 変数の読み書き var が借りうる反復対象を順に返す。*it は NULL から始める
Node* next_borrow_source(Function* fn, Node* var, void** it) {
    for (BorrowSource* b = *it ? ((BorrowSource*)*it)->next : borrow_sources; b; b = b->next) {
        bool match = var->kind == ND_LVAR ? b->fn == fn && b->offset == var->offset
            : var->kind == ND_GVAR && !b->fn && b->len == var->len && !memcmp(b->name, var->name, var->len);
        if (match) {
            *it = b;
            return b->source;
        }
    }
    return NULL;
}

void reset_borrow_vars(void) {
    // Dropの借用記録もコンパイル単位ごとに作り直す
    while (borrow_vars) {
        BorrowVar* b = borrow_vars;
        borrow_vars = b->next;
        free(b);
    }
    while (borrow_sources) {
        BorrowSource* b = borrow_sources;
        borrow_sources = b->next;
        free(b);
    }
}

// ---- 外の変数と読み取り専用の引数への書き込み ----

void mark_slot(SlotSet* slots, int offset) {
    int i = layout_frame_slot_index(offset);
    if (i < 0) {
        return;
    }
    if (i >= slots->len) {
        int len = slots->len ? slots->len : 64;
        while (len <= i) {
            len *= 2;
        }
        unsigned char* bits = realloc(slots->bits, len);
        if (!bits) {
            error_internal("借用のスロット表用のメモリを確保できませんでした");
        }
        memset(bits + slots->len, 0, len - slots->len);
        slots->bits = bits;
        slots->len = len;
    }
    slots->bits[i] = 1;
}

bool slot_marked(const SlotSet* slots, int offset) {
    int i = layout_frame_slot_index(offset);
    return i >= 0 && i < slots->len && slots->bits[i];
}

// 書き込み先の根を返す。クラスのインスタンスは参照なので、そこを通る
// 書き込みは共有先への書き込みになり、NULL を返す
static Node* write_root(Node* e) {
    while (e) {
        if (e->kind == ND_INDEX) {
            Type* t = e->left_child->type;
            if (t && t->kind == TY_CLASS) {
                return NULL;
            }
        } else if (e->kind == ND_MEMBER && !e->func) {
            Type* t = e->left_child->type;
            if (t && t->kind == TY_CLASS) {
                return NULL;
            }
        } else if (e->kind != ND_RANGESUM && e->kind != ND_TINDEX) {
            return e;
        }
        e = e->left_child;
    }
    return NULL;
}

// place への書き込みが禁じられていれば、その根を返す。content は
// 変数の付け替えでなく中身の書き換えか
static Node* denied_write_root(Function* fn, Node* place, bool content) {
    Node* root = place_root(place);
    if (root && root->kind == ND_LVAR && root->name && (content || root != place)
            && slot_marked(&fn->frozen_slots, root->offset)) {
        return root;
    }
    root = write_root(place);
    if (!root || !root->name) {
        return NULL;
    }
    if (root->kind == ND_GVAR) {
        if (fn->is_script) {
            return NULL;
        }
        for (RwName* n = fn->rw_globals; n; n = n->next) {
            if (n->len == root->len && !memcmp(n->name, root->name, n->len)) {
                return NULL;
            }
        }
        return root;
    }
    if (root->kind == ND_CAPVAR) {
        for (Capture* c = fn->captures; c; c = c->next) {
            if (c->env_offset == root->offset && c->by_ref) {
                return NULL;
            }
        }
        return root;
    }
    return NULL;
}

Node* unmarked_param_root(Function* fn, Node* place) {
    Node* root = place_root(place);
    if (!fn || !root || root->kind != ND_LVAR || !root->name) {
        return NULL;
    }
    int i = layout_param_index(root->offset);
    // 無印の self は書き換え可能なメソッドレシーバ
    return i >= 0 && i < fn->nparams && i < MAX_PARAMS
        && !(fn->klass && i == 0) && fn->param_borrow[i] == BORROW_NONE ? root : NULL;
}

void reject_unmarked_write(Function* fn, Node* place, Node* at) {
    Node* root = unmarked_param_root(fn, place);
    if (root) {
        fix_suggest_param_write(fn, root);
        error_node(at->tok ? at : root,
            "引数`%.*s`の要素は書き換えられません（呼び出し元へ反映するなら引数を`rw %.*s`にし、手元のコピーを変えるなら `%.*s := %.*s`）",
            root->len, root->name, root->len, root->name, root->len, root->name, root->len, root->name);
    }
}

bool is_frozen_source(Function* fn, Node* source) {
    return fn && (unmarked_param_root(fn, source) || denied_write_root(fn, source, true));
}

void report_frozen_writeback(Node* assign, Node* source) {
    Node* root = place_root(source);
    if (unmarked_param_root(current_fn, source)) {
        fix_suggest_param_write(current_fn, root);
    } else if (root->kind == ND_GVAR || root->kind == ND_CAPVAR) {
        fix_suggest_rw(current_fn, root);
    }
    error_node(assign, "`%.*s`は書き換えられないので、ループ変数への代入で要素を書き換えられません（値を変えるだけなら別の変数へ `:=` してください）",
        root->len, root->name);
}

static void check_write(Function* fn, Node* place, bool content, Node* at) {
    Node* root = denied_write_root(fn, place, content);
    if (!root) {
        return;
    }
    Node* pos = at->tok ? at : root;
    if (root->kind == ND_LVAR) {
        error_node(pos, "ループ変数`%.*s`は書き換えられない配列の要素を指すため、中身を書き換えられません（手元のコピーを回すには、ループの前で `:=` してください）",
            root->len, root->name);
        return;
    }
    fix_suggest_rw(fn, root);
    error_node(pos, "外の変数`%.*s`は書き換えられません（関数本体の先頭で `rw %.*s` と宣言してください。手元のコピーを変えるなら `%.*s := %.*s`）",
        root->len, root->name, root->len, root->name, root->len, root->name, root->len, root->name);
}

static void check_write_list(Function* fn, Node* n) {
    for (; n; n = n->next) {
        switch (n->kind) {
        case ND_LAMBDA:
            continue;
        case ND_ASSIGN:
        case ND_APPEND:
            if (n->left_child) {
                Node* place = n->left_child;
                // append は対象の中身を変える
                if (n->kind == ND_APPEND) {
                    reject_unmarked_write(fn, place, n);
                }
                check_write(fn, place, n->kind == ND_APPEND, n);
            }
            break;
        case ND_UNARY:
            if (n->op.unop == OP_ADDR && n->left_child) {
                // アドレスを取る・rw 引数へ渡すのは中身の書き換えになりうる。
                // タプルは要素を書き換えられないので、付け替えの扱いにする
                Type* t = n->left_child->type;
                check_write(fn, n->left_child, !t || t->kind != TY_TUPLE, n);
            }
            break;
        case ND_RANGESUM:
            if (n->val == 4 && n->left_child) {
                check_write(fn, n->left_child, true, n);
            }
            break;
        case ND_MCALL:
            // Heap・Set・Dict が要素を比べる・ハッシュする呼び出しは、self を
            // 変えないメソッドなら `ro self` でなくても読み取り専用の値に呼べる
            if (n->func && n->left_child && n->left_child->type
                    && n->func->param_borrow[0] != BORROW_RO
                    && !(fn->from_prelude && is_read_only_key_method(n->func))) {
                Type* recv = n->left_child->type;
                if (recv->kind == TY_CLASS || recv->kind == TY_ARRAY) {
                    reject_unmarked_write(fn, n->left_child, n);
                    Node* root = place_root(n->left_child);
                    if (recv->kind == TY_ARRAY
                            || (root && root->kind == ND_LVAR && slot_marked(&fn->frozen_slots, root->offset))) {
                        check_write(fn, n->left_child, true, n);
                    }
                }
            }
            break;
        default:
            break;
        }
        Node* children[] = { n->left_child, n->right_child, n->cond, n->then, n->els,
                             n->init, n->inc, n->body, n->args };
        for (size_t i = 0; i < sizeof(children) / sizeof(*children); i++) {
            check_write_list(fn, children[i]);
        }
    }
}

void check_outer_writes(Function* fn) {
    check_write_list(fn, fn->body);
}
