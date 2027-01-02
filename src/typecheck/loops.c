#include "typecheck_internal.h"
#include "parse/parse_internal.h"
#include <limits.h>

// 書き戻し文（連鎖でもよい）を作るメーカー。単独ループ変数の
// 書き戻しと、ループ分解の葉の書き戻し
// （再構成した要素の格納）で共用する
typedef Node* (*LoopWritebackMaker)(void* ctx);

static bool is_loop_var(Node* target, Node* var) {
    if (!target || !var) {
        return false;
    }
    if (var->kind == ND_LVAR) {
        return target->kind == ND_LVAR && target->offset == var->offset;
    }
    if (var->kind == ND_GVAR) {
        return target->kind == ND_GVAR && target->len == var->len && !memcmp(target->name, var->name, var->len);
    }
    return false;
}

// 多重代入の対象（グループなら葉まで再帰）がループ変数そのものなら
// その葉を返す
static Node* multi_target_loop_var(Node* t, Node* var) {
    if (!t) {
        return NULL;
    }
    if (t->kind == ND_TGROUP) {
        for (Node* c = t->body; c; c = c->next) {
            Node* found = multi_target_loop_var(c, var);
            if (found) {
                return found;
            }
        }
        return NULL;
    }
    return is_loop_var(t, var) ? t : NULL;
}

// ループ本体の中から、ループ変数への代入（複合代入と後置 ++/-- は
// desugar 済みで ND_ASSIGN になっている）を探し、最初に見つけた
// 代入先ノードを返す。ラムダ本体の中は探さない（捕捉は値渡しで、
// 中の代入は ND_CAPVAR 宛てになるため、書き戻しの対象ではない）
static Node* find_var_assign(Node* node, Node* var) {
    if (!node || node->kind == ND_LAMBDA) {
        return NULL;
    }
    // 要素へ追記する `+=` は付け替えに数えない（rebinds_var が参照を格納し直す）
    if (node->kind == ND_ASSIGN && !node->iadd_source && is_loop_var(node->left_child, var)) {
        return node->left_child;
    }
    if (node->kind == ND_MULTIASSIGN) {
        for (Node* t = node->body; t; t = t->next) {
            Node* found = multi_target_loop_var(t, var);
            if (found) {
                return found;
            }
        }
    }
    Node* found;
    if ((found = find_var_assign(node->left_child, var))) return found;
    if ((found = find_var_assign(node->right_child, var))) return found;
    if ((found = find_var_assign(node->cond, var))) return found;
    if ((found = find_var_assign(node->then, var))) return found;
    if ((found = find_var_assign(node->els, var))) return found;
    if ((found = find_var_assign(node->init, var))) return found;
    if ((found = find_var_assign(node->inc, var))) return found;
    if ((found = find_var_assign(node->body, var))) return found;
    if ((found = find_var_assign(node->args, var))) return found;
    if ((found = find_var_assign(node->next, var))) return found;
    return NULL;
}

// 呼び出しがループ変数を rw 引数へ渡すか（chmin / chmax を含む）。
// 名前だけで引くため、同名の定義のどれかが rw なら真になる
// （余分な書き戻しは同じ参照を格納するだけで害がない）
static bool call_passes_rw(Node* call, Node* var) {
    if (!call->name) {
        return false;
    }
    bool method = call->kind == ND_MCALL;
    bool extreme = call->len == 5 && (!memcmp(call->name, "chmin", 5) || !memcmp(call->name, "chmax", 5));
    if (!method && extreme && !find_callable(NULL, call->name, call->len)) {
        return is_loop_var(call->args, var);
    }
    for (int init = 0; init < 2; init++) {
        // 2周目は構築（`Box(r)` は __init__ の第2引数以降へ渡る）
        if (init && method) {
            break;
        }
        const char* name = init ? "__init__" : call->name;
        int len = init ? 8 : call->len;
        for (Function* fn = fn_index_bucket(name, len); fn; fn = fn->name_next) {
            if (fn->len != len || memcmp(fn->name, name, len)) {
                continue;
            }
            if (init && (!fn->klass || fn->klass->len != call->len
                    || memcmp(fn->klass->name, call->name, call->len))) {
                continue;
            }
            // 受け手が引数になるのは、自由関数をメソッド形で呼んだ場合だけ
            if (method && !fn->klass && fn->nparams > 0 && fn->param_borrow[0] == BORROW_RW
                    && is_loop_var(call->left_child, var)) {
                return true;
            }
            int i = method || init ? 1 : 0;
            for (Node* a = call->args; a && i < fn->nparams && i < MAX_PARAMS; a = a->next, i++) {
                if (fn->param_borrow[i] == BORROW_RW && is_loop_var(a, var)) {
                    return true;
                }
            }
        }
    }
    return false;
}

// 文がループ変数を別の値（伸長した配列の新しいブロックを含む）へ
// 付け替えうるか。`=` の代入は find_var_assign が扱う
static bool rebinds_var(Node* n, Node* var, Type* type) {
    switch (n->kind) {
        case ND_MCALL:
            if ((!type || type->kind == TY_ARRAY) && n->len == 6 && !memcmp(n->name, "append", 6)
                    && is_loop_var(n->left_child, var)) {
                return true;
            }
            return call_passes_rw(n, var);
        case ND_FUNCALL:
            return call_passes_rw(n, var);
        case ND_ARROW_L:
            return is_loop_var(n->left_child, var);
        case ND_ARROW_R:
            return is_loop_var(n->right_child, var);
        case ND_EXCHANGE:
            return is_loop_var(n->left_child, var) || is_loop_var(n->right_child, var);
        case ND_ASSIGN:
            return n->iadd_source && is_loop_var(n->left_child, var);
        default:
            return false;
    }
}

// n から始まる文の連鎖で var を付け替えうる箇所を辿る。maker があれば
// その箇所の直後に実行する書き戻しを付ける。同じ名前で回り直す内側の
// ループの本体は、別の要素を指すので辿らない
static bool walk_rebinds(Node* n, Node* var, Type* type, LoopWritebackMaker maker, void* ctx) {
    bool found = false;
    for (; n; n = n->next) {
        if (n->kind == ND_LAMBDA) {
            continue;
        }
        if (rebinds_var(n, var, type)) {
            found = true;
            if (maker) {
                Node** tail = &n->loop_wb;
                while (*tail) {
                    tail = &(*tail)->next;
                }
                *tail = maker(ctx);
            }
        }
        bool shadows = (n->kind == ND_FOR || n->kind == ND_COMPREHENSION)
            && is_loop_var(n->left_child, var);
        Node* children[] = { n->left_child, n->right_child, n->cond, shadows ? NULL : n->then,
            n->els, n->init, n->inc, n->body, n->args };
        for (size_t i = 0; i < sizeof(children) / sizeof(children[0]); i++) {
            found |= walk_rebinds(children[i], var, type, maker, ctx);
        }
    }
    return found;
}

static Node* make_set_current_call(Node* for_node, Class* iklass, Function* set_current_fn) {
    Node* var = for_node->left_child;
    Node* arg = create_node(var->kind);
    arg->offset = var->offset;
    arg->name = var->name;
    arg->len = var->len;
    arg->tok = var->tok;
    Node* call = make_mcall(iter_slot_node(for_node), iklass, set_current_fn, "__set_current__", 15);
    call->args = arg;
    return call;
}

static Node* stmt_chain_tail(Node* n) {
    while (n->next) {
        n = n->next;
    }
    return n;
}

// このループ宛の break / continue を「書き戻してから break / continue」に
// 書き換える。深さ指定に対応するため、入れ子のループ本体へも
// 入る: dist は「このループから数えた入れ子の段数」で、深さが dist + 1
// 以上の break / continue（このループが対象か通過点であるもの）だけを
// 書き戻しの対象にする。入れ子の for の else 節はこのループの外側なので
// dist を増やさずに対象に含める（rewrite_breaks_stmt と同じ歩き方）。
// host は、外側のループのラップが作ったブロック（exit_wrap）の直接の
// 子として break / continue が置かれている場合の、そのブロック。
// 書き戻しは内側のループのものから順に実行されなければならないため、
// host がある場合は新しい書き戻しをブロックの先頭へ差し込む
static void wrap_loop_exits_maker(Node* node, LoopWritebackMaker maker, void* ctx, int dist, Node* host) {
    if (!node) {
        return;
    }
    switch (node->kind) {
        case ND_BREAK:
        case ND_CONTINUE: {
            if (dist + 1 > exit_depth_of(node)) {
                return;
            }
            Node* wb = maker(ctx);
            if (host) {
                stmt_chain_tail(wb)->next = host->body;
                host->body = wb;
                return;
            }
            Node* orig = create_node(node->kind);
            orig->tok = node->tok;
            orig->exit_depth = node->exit_depth;
            stmt_chain_tail(wb)->next = orig;
            node->kind = ND_BLOCK;
            node->body = wb;
            node->exit_wrap = true;
            return;
        }
        case ND_WHILE:
            wrap_loop_exits_maker(node->then, maker, ctx, dist + 1, NULL);
            return;
        case ND_FOR:
            wrap_loop_exits_maker(node->then, maker, ctx, dist + 1, NULL);
            wrap_loop_exits_maker(node->els, maker, ctx, dist, NULL);
            return;
        case ND_BLOCK:
            for (Node* s = node->body; s; s = s->next) {
                wrap_loop_exits_maker(s, maker, ctx, dist, node->exit_wrap ? node : NULL);
            }
            return;
        case ND_IF:
            wrap_loop_exits_maker(node->then, maker, ctx, dist, NULL);
            wrap_loop_exits_maker(node->els, maker, ctx, dist, NULL);
            return;
        default:
            return;
    }
}

// プロトコル経路の単独ループ変数の書き戻しメーカー
typedef struct {
    Node* for_node;
    Class* iklass;
    Function* set_current_fn;
} SetCurrentWb;

static Node* make_set_current_wb(void* ctx) {
    SetCurrentWb* w = ctx;
    return make_set_current_call(w->for_node, w->iklass, w->set_current_fn);
}

static void wrap_loop_exits(Node* node, Node* for_node, Class* iklass, Function* set_current_fn, int dist, Node* host) {
    SetCurrentWb w = { for_node, iklass, set_current_fn };
    wrap_loop_exits_maker(node, make_set_current_wb, &w, dist, host);
}

// 借用モード: 反復対象が「実在の格納場所から辿れる配列」
// かどうかを、検査後の init ノードで判定する。根はローカル/グロー
// バル変数で、実フィールド（func の付いたプロパティ参照は除く）と
// 配列の添え字だけを辿る。根が呼び出し結果などの一時値なら、末端が
// フィールドや添え字でも借用しない。Dict の要素は __getitem__ 呼び
// 出し（ND_MCALL）へ書き換わるので、自然に対象から外れる
static bool is_borrowable_place(Node* node) {
    switch (node->kind) {
        case ND_LVAR:
        case ND_GVAR:
            return true;
        case ND_UNARY:
            return node->place_done && node->op.unop == OP_DEREF;
        case ND_MEMBER:
            return !node->func && is_borrowable_place(node->left_child);
        case ND_INDEX:
            return is_borrowable_place(node->left_child);
        default:
            return false;
    }
}

// 借用スロット（配列スロット = for の offset、添え字スロット =
// idx_offset）の読み取りノードを作る。合成ノードは再検査されない
// 経路もあるため、記録済みの型もノードへ持たせる（codegen が
// 要素サイズを判断するのに要る。[char] で必要）
static Node* borrow_slot_node(Node* for_node, int offset) {
    Node* slot = create_node(ND_LVAR);
    slot->offset = offset;
    slot->tok = for_node->tok;
    slot->type = tc_slot_type(layout_frame_slot_index(offset));
    return slot;
}

// 借用モードの書き戻し文 `arr[idx - 1] = var` を作る（添え字は本体
// の前に進めてあるので、現在の要素は idx - 1）。右辺は束縛の原則
// どおり bind_copy で包む（要素が配列なら複製して格納する）。
// 本体の末尾に足す分は再検査されない（末尾の set_current と
// 同じ位置）ため完成した形で作る。break / continue の直前へ差し込む
// 分は check_node（本体）で通常の check_assign を通るが、ND_COPY は
// expr_is_fresh なので二重コピーにはならない
static Node* loop_var_read(Node* var) {
    Node* read = create_node(var->kind);
    read->offset = var->offset;
    read->name = var->name;
    read->len = var->len;
    read->tok = var->tok;
    return read;
}

// 借用ループの現在の要素 `arr[idx - 1]`
static Node* borrow_elem_place(Node* for_node) {
    Node* sub = create_node(ND_BINOP);
    sub->op.binop = OP_SUB;
    sub->left_child = borrow_slot_node(for_node, for_node->idx_offset);
    Node* one = create_node(ND_NUM);
    one->val = 1;
    sub->right_child = one;
    sub->tok = for_node->tok;

    Node* lhs = create_node(ND_INDEX);
    lhs->left_child = borrow_slot_node(for_node, for_node->offset);
    lhs->right_child = sub;
    // 借用ループの書き戻し: 添え字は直前に読んだ要素の位置で、
    // 構造上つねに範囲内のため範囲確認は混ぜない
    lhs->idx_trusted = true;
    lhs->tok = for_node->tok;
    return lhs;
}

static Node* make_borrow_writeback(Node* for_node, Type* elem) {
    Node* assign = create_node(ND_ASSIGN);
    assign->left_child = borrow_elem_place(for_node);
    assign->right_child = bind_copy(loop_var_read(for_node->left_child), elem);
    assign->tok = for_node->tok;
    return assign;
}

// 借用モードの単独ループ変数の書き戻しメーカー
typedef struct {
    Node* for_node;
    Type* elem;
} BorrowWb;

static Node* make_borrow_wb(void* ctx) {
    BorrowWb* w = ctx;
    return make_borrow_writeback(w->for_node, w->elem);
}

static void wrap_loop_exits_borrow(Node* node, Node* for_node, Type* elem, int dist, Node* host) {
    BorrowWb w = { for_node, elem };
    wrap_loop_exits_maker(node, make_borrow_wb, &w, dist, host);
}

// ---- ループ変数への `+=` ----
//
// `r += x` の書き戻しは各反復の終わりに複製を格納するので、r の長さに比例する。
// 途中経過を見る手段が無ければ、`r <- x` と同じく要素へその場で追記してよい。
// 手段が無いのは、本体が反復対象の根を参照せず、return で抜けず、ほかの関数から
// 反復対象が読めない場合

static bool is_add_assign(const Node* n, Node* var) {
    return n->kind == ND_ASSIGN && n->from_opassign && n->right_child
        && n->right_child->kind == ND_BINOP && n->right_child->op.binop == OP_ADD
        && n->right_child->left_child == n->left_child && is_loop_var(n->left_child, var);
}

typedef struct {
    Node* var;
    Node* root;
    // グローバルか引数の配列は、呼んだ関数から読めうる
    bool exposed;
    bool blocked;
} IaddScan;

// 利用者が定義した関数・メソッド・クラスの名前か
static bool is_user_callee(const char* name, int len) {
    for (Function* fn = functions; fn; fn = fn->next) {
        if (fn->from_prelude) {
            continue;
        }
        if ((fn->len == len && !memcmp(fn->name, name, len))
                || (fn->klass && fn->klass->len == len && !memcmp(fn->klass->name, name, len))) {
            return true;
        }
    }
    return false;
}

static void scan_iadd_body(Node* n, void* ctx) {
    IaddScan* s = ctx;
    if (n->kind == ND_RETURN || is_loop_var(n, s->root)) {
        s->blocked = true;
    }
    // 同じ名前で回り直すループの中は、別の要素を指す
    if ((n->kind == ND_FOR || n->kind == ND_COMPREHENSION) && n->left_child
            && is_loop_var(n->left_child, s->var)) {
        s->blocked = true;
    }
    if (n->kind == ND_LAMBDA || n->kind == ND_FUNCREF) {
        for (Capture* c = n->captures; c; c = c->next) {
            s->blocked |= s->root->kind == ND_LVAR && !c->src_is_env
                && c->src_offset == s->root->offset;
        }
    }
    if (s->exposed && (n->kind == ND_LAMBDA || n->kind == ND_VCALL
            || ((n->kind == ND_FUNCALL || n->kind == ND_MCALL || n->kind == ND_MEMBER
                    || n->kind == ND_FUNCREF)
                && n->name && is_user_callee(n->name, n->len)))) {
        s->blocked = true;
    }
}

static Node* iteration_root(Node* source) {
    while (source && (source->kind == ND_INDEX || (source->kind == ND_MEMBER && !source->func))) {
        source = source->left_child;
    }
    return source && (source->kind == ND_LVAR || source->kind == ND_GVAR) && source->name
        ? source : NULL;
}

typedef struct {
    Node* var;
    Node* source;
    bool mark;
} IaddMark;

static void set_iadd_source(Node* n, void* ctx) {
    IaddMark* m = ctx;
    if (is_add_assign(n, m->var)) {
        n->iadd_source = m->mark ? m->source : NULL;
    }
}

// body の `var += x` に印を付ける。var は source の要素を借りるループ変数
static void mark_loop_iadd(Node* body, Node* var, Type* elem, Node* source) {
    Node* root = iteration_root(source);
    if (!root || !var || !var->name || (var->kind != ND_LVAR && var->kind != ND_GVAR)
            || !elem || elem->kind != TY_ARRAY) {
        return;
    }
    IaddScan scan = { .var = var, .root = root };
    if (root->kind == ND_GVAR) {
        scan.blocked = is_borrow_global(root->name, root->len);
        scan.exposed = true;
    } else {
        scan.blocked = is_borrow_local(current_fn, root->offset)
            || slot_marked(&current_fn->rw_borrowed, root->offset);
        int pi = layout_param_index(root->offset);
        scan.exposed = pi >= 0 && pi < current_fn->nparams;
    }
    ast_walk(body, scan_iadd_body, &scan);
    if (scan.blocked) {
        return;
    }
    IaddMark mark = { var, dup_place(root, NULL, NULL), true };
    ast_walk(body, set_iadd_source, &mark);
    // ほかの代入があると、値の書き戻しが要る
    if (find_var_assign(body, var)) {
        mark.mark = false;
        ast_walk(body, set_iadd_source, &mark);
    }
}

// ---- 文字列ループの特殊化の書き戻し部品 ----
//
//   if (0 < var._chars.len) {
//       held = __rt_spell_str_writeback(held, &place, idx - 1, var._chars[0]);
//       chars = held._chars;
//   }
// held はループが反復対象と共有する str のスロット。本体が反復対象を
// 書き換えたり付け替えたりすると held と別の実体になり、以後の書き戻しは
// 反復対象へ届かない。idx は進めてある添え字（現在の要素は idx - 1）。
// 位置と文字は検査前の形で作り、本体と一緒に check_node を通す

static Node* str_var_read(Node* var, Token* tok) {
    Node* r = create_node(var->kind);
    r->offset = var->offset;
    r->name = var->name;
    r->len = var->len;
    r->tok = tok;
    return r;
}

Node* str_chars_member(Node* var, Token* tok) {
    Node* m = create_node(ND_MEMBER);
    m->left_child = str_var_read(var, tok);
    m->name = "_chars";
    m->len = 6;
    m->tok = tok;
    return m;
}

static Node* loop_place(Node* for_node, Node* place);
static Node* rl_slot_node(int offset, Type* type, Token* tok);
static Node* rl_num_node(long val, Token* tok);
static Node* rl_block_node(Node* head, Token* tok);
static Node* rl_field_node(int obj_offset, Type* obj_type, Class* klass, const char* name, Token* tok);

// var は書き戻す値を保持する変数（単独形はループ変数、`.enum`
// 分解形は要素の葉）。place が無い（一時値の反復）なら書き込みは
// どこからも見えないので、空の文にする
static Node* make_str_writeback(Node* for_node, int chars_off, Node* var, Node* place) {
    Token* tok = for_node->tok;
    if (!place) {
        return rl_block_node(NULL, tok);
    }
    Node* len_node = create_node(ND_LEN);
    len_node->left_child = str_chars_member(var, tok);
    len_node->tok = tok;
    Node* cond = create_node(ND_BINOP);
    cond->op.binop = OP_LT;
    cond->left_child = rl_num_node(0, tok);
    cond->right_child = len_node;
    cond->tok = tok;
    Node* at = create_node(ND_BINOP);
    at->op.binop = OP_SUB;
    at->left_child = borrow_slot_node(for_node, for_node->idx_offset);
    at->right_child = rl_num_node(1, tok);
    at->tok = tok;
    Node* byte = create_node(ND_INDEX);
    byte->left_child = str_chars_member(var, tok);
    // 空でないことの条件の下でのみ評価される
    byte->idx_trusted = true;
    byte->right_child = rl_num_node(0, tok);
    byte->tok = tok;
    Type* str_type = place->type;
    Node* addr = create_node(ND_UNARY);
    addr->op.unop = OP_ADDR;
    addr->left_child = loop_place(for_node, place);
    addr->borrow_addr = true;
    addr->type = addr_type(str_type);
    addr->tok = tok;
    Node* held = rl_slot_node(for_node->offset, str_type, tok);
    held->next = addr;
    addr->next = at;
    at->next = byte;
    Node* write = create_node(ND_ASSIGN);
    write->left_child = rl_slot_node(for_node->offset, str_type, tok);
    write->right_child = make_str_builtin_call(BUILTIN_STR_WRITEBACK,
        "__rt_spell_str_writeback", held, str_type);
    write->no_bind_copy = true;
    write->tok = tok;
    Node* chars = create_node(ND_ASSIGN);
    chars->left_child = borrow_slot_node(for_node, chars_off);
    chars->right_child = rl_field_node(for_node->offset, str_type,
        class_of(str_type), "_chars", tok);
    chars->no_bind_copy = true;
    chars->tok = tok;
    write->next = chars;
    Node* ifn = create_node(ND_IF);
    ifn->cond = cond;
    ifn->then = rl_block_node(write, tok);
    ifn->tok = tok;
    return ifn;
}

// 文字列ループの書き戻しメーカー
typedef struct {
    Node* for_node;
    int chars_off;
    Node* var;
    Node* place;
} StrWb;

static Node* make_str_wb(void* ctx) {
    StrWb* w = ctx;
    return make_str_writeback(w->for_node, w->chars_off, w->var, w->place);
}

static void wrap_loop_exits_str(Node* node, Node* for_node, int chars_off, Node* place, int dist, Node* host) {
    StrWb w = { for_node, chars_off, for_node->left_child, place };
    wrap_loop_exits_maker(node, make_str_wb, &w, dist, host);
}

// ---- ループ分解の葉の借用と書き戻し ----
//
// 葉を値コピーにすると書き換えが容器の要素へ戻らないため、
// 先輩決定で単独ループ変数の借用と同じ扱いにする:
//   - 葉の束縛は成分をコピーせず借りる（check_multiassign 側で
//     no_bind_copy）。要素経由の書き換え（row[0] = 99、row.sort()
//     等）は共有ポインタ越しに即座に容器へ届く
//   - 葉への代入（再束縛・複合代入）がある本体では、本体の末尾と
//     このループ宛の break / continue の直前に、葉の現在値から
//     要素を再構成して書き戻す（単独形の書き戻しと同じ出口。
//     return では戻さない）。代入が無ければ書き戻し自体を付けない
//     ため、append / 矢印で葉を伸ばすだけの形は単独形と同じく
//     書き戻されない
//   - 再構成で使う成分は、代入のある葉は葉の現在値、代入の無い
//     葉・`_`・同名葉の先行位置は、分解直後に隠しスロットへ
//     退避した元の成分を使う（同名葉は最後の位置だけが本体から
//     見えるため、先行位置は元の成分を保つ）
//   - 書き戻し先が無い反復（範囲・Dict のキー等、__set_current__
//     の無いプロトコル）で葉へ代入するのは、単独形と同じく
//     コンパイルエラー。`.enum` の添字の葉は要素ではないので
//     代入してもよい

// `.enum` 分解形か（分解代入文が「添字と要素」の2値形へ
// 書き換え済みか）
static bool loop_unpack_is_enum(Node* node) {
    return node->unpack_stmt && node->unpack_stmt->array_len == 2;
}

// 要素全体に対応する単一の対象。`.enum` 分解形では2番目の対象、
// 非 enum の単一グループ形 `(a, b) @ pairs:` ではそのグループ。
// 非 enum の対象列そのものが要素に対応する形では NULL
static Node* loop_unpack_elem_target(Node* node) {
    if (!node->unpack_stmt) {
        return NULL;
    }
    Node* t = node->unpack_stmt->body;
    if (loop_unpack_is_enum(node)) {
        return t ? t->next : NULL;
    }
    if (t && !t->next && t->kind == ND_TGROUP) {
        return t;
    }
    return NULL;
}

// 本体の中で利用者が書いた文の先頭（分解代入文の次。`.enum` の
// 添字増分が間に挟まる場合も、それは葉への代入ではないため
// そのまま含めてよい）
static Node* loop_unpack_user_body(Node* node) {
    return node->unpack_stmt ? node->unpack_stmt->next : NULL;
}

// 要素側の葉への代入を探す。見つかれば代入先の葉を返す
// （`.enum` の添字の葉は対象にしない）
static Node* loop_unpack_leaf_assign(Node* node) {
    if (!node->unpack_stmt) {
        return NULL;
    }
    Node* single = loop_unpack_elem_target(node);
    Node* targets = single ? single : node->unpack_stmt->body;
    if (!targets) {
        return NULL;
    }
    Node** leaves = NULL;
    int nleaves = 0;
    int leaves_cap = 0;
    collect_loop_target_leaves(targets, &leaves, &nleaves, &leaves_cap);
    Node* found = NULL;
    for (int i = 0; i < nleaves && !found; i++) {
        if (is_discard_target(leaves[i])) {
            continue;
        }
        found = find_var_assign(loop_unpack_user_body(node), leaves[i]);
    }
    free(leaves);
    return found;
}

// 葉を借用変数として記録する（ドロップ・return の所有移転から
// 外すため。隠し要素変数と同じ扱い）。あわせて隠し要素変数と葉の
// スロットの型記録を消す: スロットは関数・クラス定義を挟むと
// 別の変数と再利用されることがあり、前のループの型記録が残ると
// 新規ローカルである葉の束縛が誤って型エラーになる
static void mark_loop_unpack_leaves(Node* node) {
    if (!node->unpack_stmt) {
        return;
    }
    if (node->left_child->kind == ND_LVAR) {
        tc_set_slot_type(layout_frame_slot_index(node->left_child->offset), NULL);
    }
    Node** leaves = NULL;
    int nleaves = 0;
    int leaves_cap = 0;
    collect_loop_target_leaves(node->unpack_stmt->body, &leaves,
            &nleaves, &leaves_cap);
    for (int i = 0; i < nleaves; i++) {
        if (is_discard_target(leaves[i])) {
            continue;
        }
        if (leaves[i]->kind == ND_LVAR) {
            mark_borrow_local(current_fn, leaves[i]->offset);
            record_borrow_source(current_fn, leaves[i], node->init);
            if (node->init && node->init->type && node->init->type->kind == TY_ARRAY
                    && is_frozen_source(current_fn, node->init)) {
                mark_slot(&current_fn->frozen_slots, leaves[i]->offset);
            }
            tc_set_slot_type(layout_frame_slot_index(leaves[i]->offset), NULL);
        }
    }
    free(leaves);
}

// 本体の末尾へ文（連鎖）を足す。分解形の本体は分解代入と利用者の
// 文を包む ND_BLOCK なので、その中身の末尾へ足す
static void append_loop_body_tail(Node* node, Node* stmt) {
    Node* chain = node->unpack_stmt ? node->then->body : node->then;
    stmt_chain_tail(chain)->next = stmt;
}

// 再構成の部品: 対象ツリーの各位置（葉・グループ・`_`）について、
// 分解直後の成分を退避した隠しスロットと、葉への代入の有無を
// 前順で記録する
typedef struct {
    Node* target;
    Type* type;
    int temp_off;
    bool assigned;
} UnpackPos;

typedef struct {
    Node* for_node;
    Type* elem;
    Class* iklass;
    Function* set_current_fn;
    UnpackPos* pos;
    int npos;
    int pos_cap;
    int recon_idx;
    bool ok;
} LoopUnpackWb;

// 対象の並びの i 番目に対応する成分の型。対象ツリーと要素型の
// 形が合わなければ NULL（個数不一致等のエラーは分解代入側が
// 出すため、ここでは書き戻しを諦めるだけにする）
static Type* unpack_comp_type(Type* t, int i, int nt) {
    if (!t) {
        return NULL;
    }
    if (t->kind == TY_TUPLE) {
        return t->count == nt ? t->elems[i] : NULL;
    }
    if (pos_dim(t) > 0) {
        return pos_dim(t) == nt ? &ty_int : NULL;
    }
    if (t->kind == TY_ARRAY) {
        return elem_value_type(t->elem);
    }
    return NULL;
}

static int count_targets(Node* t) {
    int n = 0;
    for (; t; t = t->next) {
        n++;
    }
    return n;
}

static void wb_add_pos(LoopUnpackWb* w, Node* target, Type* type,
                       int temp_off, bool assigned) {
    if (w->npos >= w->pos_cap) {
        w->pos_cap = w->pos_cap ? w->pos_cap * 2 : 16;
        w->pos = realloc(w->pos, w->pos_cap * sizeof(UnpackPos));
    }
    w->pos[w->npos].target = target;
    w->pos[w->npos].type = type;
    w->pos[w->npos].temp_off = temp_off;
    w->pos[w->npos].assigned = assigned;
    w->npos++;
}

// 成分を取り出す添え字式（未検査。本体と一緒に検査される）
static Node* wb_index_expr(int cont_off, Type* cont_type, int i, Token* tok) {
    Node* num = create_node(ND_NUM);
    num->val = i;
    num->tok = tok;
    Node* idx = create_node(ND_INDEX);
    idx->left_child = tc_slot_node(cont_off, cont_type, tok);
    idx->right_child = num;
    idx->tok = tok;
    return idx;
}

// 対象1つ分の成分退避文を chain へ足し、位置を記録する。
// source は成分そのものの式（隠し要素変数の読みか、親の退避
// スロットからの添え字読み）
static void wb_capture_target(LoopUnpackWb* w, Node* target, Node* source,
                              Type* type, Node*** tail) {
    Token* tok = w->for_node->tok;
    int temp_off = tc_temp_slot();
    tc_set_slot_type(layout_frame_slot_index(temp_off), type);
    Node* cap = tc_slot_assign(temp_off, source, type, tok);
    // 成分の借用退避: コピーしない（書き戻しの再構成で束縛
    // コピーされるため、ここで複製すると二重になる）
    cap->no_bind_copy = true;
    **tail = cap;
    *tail = &cap->next;
    bool assigned = target->kind != ND_TGROUP
        && !is_discard_target(target)
        && (find_var_assign(loop_unpack_user_body(w->for_node), target)
            || walk_rebinds(loop_unpack_user_body(w->for_node), target, type, NULL, NULL));
    wb_add_pos(w, target, type, temp_off, assigned);
    if (target->kind == ND_TGROUP) {
        int nt = count_targets(target->body);
        int i = 0;
        for (Node* c = target->body; c; c = c->next, i++) {
            Type* ct = unpack_comp_type(type, i, nt);
            if (!ct) {
                w->ok = false;
                return;
            }
            wb_capture_target(w, c,
                    wb_index_expr(temp_off, type, i, tok), ct, tail);
            if (!w->ok) {
                return;
            }
        }
    }
}

// 再構成の構築式（タプル・配列・Pos のリテラル形。未検査で、
// 本体と一緒に検査されるため成分の束縛コピーは通常どおり働く）
static Node* wb_construct(LoopUnpackWb* w, Type* type, Node* children, int nt) {
    Token* tok = w->for_node->tok;
    if (type->kind == TY_TUPLE) {
        Node* n = create_node(ND_TUPLE);
        n->tok = tok;
        n->args = children;
        n->array_len = nt;
        return n;
    }
    if (type->kind == TY_ARRAY) {
        Node* n = create_node(ND_ARRAY);
        n->tok = tok;
        n->body = children;
        n->array_len = nt;
        return n;
    }
    if (pos_dim(type) > 0) {
        Node* n = create_node(ND_FUNCALL);
        n->name = pos_dim(type) == 2 ? "Pos2" : "Pos3";
        n->len = 4;
        n->tok = tok;
        n->args = children;
        return n;
    }
    w->ok = false;
    Node* zero = create_node(ND_NUM);
    zero->tok = tok;
    return zero;
}

static Node* wb_recon_target(LoopUnpackWb* w, Node* target, Type* type) {
    Token* tok = w->for_node->tok;
    UnpackPos* p = &w->pos[w->recon_idx++];
    if (target->kind == ND_TGROUP) {
        int nt = count_targets(target->body);
        Node head;
        head.next = NULL;
        Node* cur = &head;
        int i = 0;
        for (Node* c = target->body; c; c = c->next, i++) {
            Type* ct = unpack_comp_type(type, i, nt);
            cur->next = wb_recon_target(w, c, ct ? ct : &ty_unknown);
            cur = cur->next;
        }
        return wb_construct(w, type, head.next, nt);
    }
    if (p->assigned) {
        Node* r = create_node(ND_LVAR);
        r->offset = target->offset;
        r->name = target->name;
        r->len = target->len;
        r->type = type;
        r->tok = tok;
        return r;
    }
    return tc_slot_node(p->temp_off, type, tok);
}

// 要素全体の再構成式
static Node* wb_recon_elem(LoopUnpackWb* w) {
    Node* node = w->for_node;
    w->recon_idx = 0;
    Node* single = loop_unpack_elem_target(node);
    if (single) {
        return wb_recon_target(w, single, w->elem);
    }
    Node* targets = node->unpack_stmt->body;
    int nt = count_targets(targets);
    Node head;
    head.next = NULL;
    Node* cur = &head;
    int i = 0;
    for (Node* t = targets; t; t = t->next, i++) {
        Type* ct = unpack_comp_type(w->elem, i, nt);
        cur->next = wb_recon_target(w, t, ct ? ct : &ty_unknown);
        cur = cur->next;
    }
    return wb_construct(w, w->elem, head.next, nt);
}

// 借用ループ変数を付け替えた直後に、参照だけを要素の場所へ戻す文。
// 場所は現在の要素から path の成分を辿る
typedef struct {
    Node* for_node;
    Node* var;
    const int* path;
    int depth;
} RefStore;

static Node* make_ref_store(void* ctx) {
    RefStore* r = ctx;
    Token* tok = r->for_node->tok;
    Node* place = borrow_elem_place(r->for_node);
    for (int i = 0; i < r->depth; i++) {
        Node* num = create_node(ND_NUM);
        num->val = r->path[i];
        num->tok = tok;
        Node* index = create_node(ND_INDEX);
        index->left_child = place;
        index->right_child = num;
        index->tok = tok;
        place = index;
    }
    Node* store = create_node(ND_ASSIGN);
    store->left_child = place;
    store->right_child = loop_var_read(r->var);
    store->no_bind_copy = true;
    store->tok = tok;
    return store;
}

#define LOOP_PATH_MAX 32

// 配列・クラスの葉には、付け替えの直後に参照を格納する書き戻しを付ける。
// それ以外（値）の葉が付け替わるなら真を返し、呼び出し側が値を書き戻す
static bool attach_ref_stores(Node* for_node, Node* body, Node* target, Type* type,
                              int* path, int depth) {
    if (!type || is_discard_target(target)) {
        return false;
    }
    if (target->kind == ND_TGROUP) {
        int nt = count_targets(target->body);
        bool value = false;
        int i = 0;
        for (Node* c = target->body; c && depth < LOOP_PATH_MAX; c = c->next, i++) {
            path[depth] = i;
            value |= attach_ref_stores(for_node, body, c, unpack_comp_type(type, i, nt),
                    path, depth + 1);
        }
        return value;
    }
    if (type->kind == TY_ARRAY || (type->kind == TY_CLASS && !is_str_type(type))) {
        RefStore store = { for_node, target, path, depth };
        walk_rebinds(body, target, type, make_ref_store, &store);
        return false;
    }
    return walk_rebinds(body, target, type, NULL, NULL);
}

static bool attach_unpack_ref_stores(Node* node, Type* elem) {
    int path[LOOP_PATH_MAX];
    Node* body = loop_unpack_user_body(node);
    Node* single = loop_unpack_elem_target(node);
    if (single) {
        return attach_ref_stores(node, body, single, elem, path, 0);
    }
    Node* targets = node->unpack_stmt->body;
    int nt = count_targets(targets);
    bool value = false;
    int i = 0;
    for (Node* t = targets; t; t = t->next, i++) {
        path[0] = i;
        value |= attach_ref_stores(node, body, t, unpack_comp_type(elem, i, nt), path, 1);
    }
    return value;
}

// 単独ループ変数の値の書き戻し（要素が配列・クラスでないとき）
typedef struct {
    Node* for_node;
    Type* elem;
} ValueStore;

static Node* make_value_store(void* ctx) {
    ValueStore* v = ctx;
    return make_borrow_writeback(v->for_node, v->elem);
}

// for_node の現在の要素を借りるループ変数について、本体中で付け替える
// 箇所の直後に書き戻しを付ける
static void attach_var_writeback(Node* for_node, Node* body, Type* elem) {
    int path[LOOP_PATH_MAX];
    if (attach_ref_stores(for_node, body, for_node->left_child, elem, path, 0)) {
        ValueStore store = { for_node, elem };
        walk_rebinds(body, for_node->left_child, elem, make_value_store, &store);
    }
}

// 葉への代入がある（または force の）場合だけ、成分退避文を分解代入の
// 直後へ差し込み、書き戻しメーカーとして使える状態にする。どちらでも
// ない・形が合わない場合は偽（書き戻しを付けない）
static bool loop_unpack_wb_prepare(LoopUnpackWb* w, Node* node, Type* elem, bool force) {
    memset(w, 0, sizeof(*w));
    w->for_node = node;
    w->elem = elem;
    w->ok = true;
    if (!node->unpack_stmt || !elem || elem->kind == TY_UNKNOWN) {
        return false;
    }
    if (!force && !loop_unpack_leaf_assign(node)) {
        return false;
    }
    Node* hidden = node->left_child;
    Node* caps = NULL;
    Node** tail = &caps;
    Node* single = loop_unpack_elem_target(node);
    if (single) {
        Node* src = create_node(ND_LVAR);
        src->offset = hidden->offset;
        src->type = elem;
        src->tok = node->tok;
        wb_capture_target(w, single, src, elem, &tail);
    } else {
        Node* targets = node->unpack_stmt->body;
        int nt = count_targets(targets);
        int i = 0;
        for (Node* t = targets; t; t = t->next, i++) {
            Type* ct = unpack_comp_type(elem, i, nt);
            if (!ct) {
                w->ok = false;
                break;
            }
            wb_capture_target(w, t,
                    wb_index_expr(hidden->offset, elem, i, node->tok),
                    ct, &tail);
            if (!w->ok) {
                break;
            }
        }
    }
    if (!w->ok) {
        free(w->pos);
        w->pos = NULL;
        return false;
    }
    // 分解代入の直後（利用者の文より前）へ差し込む。`.enum` の
    // 添字増分が間にあっても、退避は隠し要素変数だけを読むため
    // 順序はどちらでもよい
    stmt_chain_tail(caps)->next = node->unpack_stmt->next;
    node->unpack_stmt->next = caps;
    return true;
}

// 配列借用モードの書き戻し: `arr[idx - 1] = 再構成した要素`
static Node* make_loop_unpack_wb_array(void* ctx) {
    LoopUnpackWb* w = ctx;
    Node* for_node = w->for_node;
    Node* assign = create_node(ND_ASSIGN);
    assign->left_child = borrow_elem_place(for_node);
    assign->right_child = bind_copy(wb_recon_elem(w), w->elem);
    assign->tok = for_node->tok;
    return assign;
}

// プロトコル経路の書き戻し: 隠し要素変数へ再構成した要素を入れ、
// __set_current__ で現在の要素へ戻す
static Node* make_loop_unpack_wb_protocol(void* ctx) {
    LoopUnpackWb* w = ctx;
    Node* for_node = w->for_node;
    Node* hidden = create_node(ND_LVAR);
    hidden->offset = for_node->left_child->offset;
    hidden->type = w->elem;
    hidden->tok = for_node->tok;
    Node* assign = create_node(ND_ASSIGN);
    assign->left_child = hidden;
    assign->right_child = bind_copy(wb_recon_elem(w), w->elem);
    assign->tok = for_node->tok;
    assign->next = make_set_current_call(for_node, w->iklass,
            w->set_current_fn);
    return assign;
}

// for 文を「イテレータ取得 → while (__has_next__) { 変数 = __next__(); 本体 }」に書き換える。
// プロトコルは Java 式（__iter__ / __has_next__ / __next__）。
// for...else 用: この for から抜ける break / continue を「フラグを
// 倒してから break / continue」に書き換える。深さ指定に
// 対応するため入れ子のループ本体へも入る: dist はこのループから
// 数えた入れ子の段数で、break は深さが dist + 1 以上（このループが
// 対象か通過点）のもの、continue は深さが dist + 1 より大きい
// もの（このループを通過して外へ出るもの。対象の continue は
// ループが続くため else を抑止しない）が対象。入れ子の for の
// else 節はこのループの外側なので dist を増やさずに対象に含める
static void wrap_exit_with_flag_clear(Node* node, int flag_offset) {
    Node* flag = create_node(ND_LVAR);
    flag->offset = flag_offset;
    Node* clear = create_node(ND_ASSIGN);
    clear->left_child = flag;
    Node* zero = create_node(ND_NUM);
    zero->val = 0;
    clear->right_child = zero;
    Node* orig = create_node(node->kind);
    orig->tok = node->tok;
    orig->exit_depth = node->exit_depth;
    clear->next = orig;
    node->kind = ND_BLOCK;
    node->body = clear;
}

static void rewrite_breaks_stmt(Node* node, int flag_offset, int dist) {
    if (!node) {
        return;
    }
    switch (node->kind) {
        case ND_BREAK:
            if (dist + 1 <= exit_depth_of(node)) {
                wrap_exit_with_flag_clear(node, flag_offset);
            }
            return;
        case ND_CONTINUE:
            if (dist + 1 < exit_depth_of(node)) {
                wrap_exit_with_flag_clear(node, flag_offset);
            }
            return;
        case ND_WHILE:
            rewrite_breaks_stmt(node->then, flag_offset, dist + 1);
            return;
        case ND_FOR:
            rewrite_breaks_stmt(node->then, flag_offset, dist + 1);
            rewrite_breaks_stmt(node->els, flag_offset, dist);
            return;
        case ND_BLOCK:
            for (Node* s = node->body; s; s = s->next) {
                rewrite_breaks_stmt(s, flag_offset, dist);
            }
            return;
        case ND_IF:
            rewrite_breaks_stmt(node->then, flag_offset, dist);
            rewrite_breaks_stmt(node->els, flag_offset, dist);
            return;
        default:
            return;
    }
}

// 反復プロトコルの検査（for 文と内包表記で共用）。対象の型から
// __iter__ / __has_next__ / __next__（と任意の __set_current__）を
// 解決し、要素型を *elem_out へ返す。壊れている場合は位置つき
// エラーを出して false を返す（呼び出し側は要素型不明として本体・
// 要素式の検査を続け、書き換えはしない）
static bool check_iter_protocol(Node* node, Type* iterable,
        Class** klass_out, Class** iklass_out, Function** iter_fn_out,
        Function** has_next_fn_out, Function** next_fn_out,
        Function** set_current_fn_out, Type** elem_out) {
    Class* klass = NULL;
    Class* iklass = NULL;
    Function* iter_fn = NULL;
    Function* has_next_fn = NULL;
    Function* next_fn = NULL;
    Function* set_current_fn = NULL;
    Type* elem = &ty_unknown;
    bool protocol_ok = true;
    if (iterable->kind == TY_UNKNOWN) {
        error_node(node->init, "型が分からない値は反復できません");
        protocol_ok = false;
    }
    if (protocol_ok) {
        klass = class_of(iterable);
        iter_fn = klass ? find_callable_arity(klass, "__iter__", 8, 1) : NULL;
        if (!iter_fn) {
            error_node(node->init, "`%s`型の値は反復できません", type_text(iterable));
            protocol_ok = false;
        }
    }
    if (protocol_ok) {
        if (iter_fn->nparams != 1) {
            error_node(node, "クラス`%.*s`の`__iter__`は引数を取れません", klass->len, klass->name);
        }
        Type* iter_type = iter_fn->return_type;
        if (!iter_type || iter_type->kind != TY_CLASS || !(iklass = class_of(iter_type))) {
            error_node(node, "クラス`%.*s`の`__iter__`はイテレータを返す必要があります", klass->len, klass->name);
            protocol_ok = false;
        }
    }
    if (protocol_ok) {
        has_next_fn = find_callable_arity(iklass, "__has_next__", 12, 1);
        next_fn = find_callable_arity(iklass, "__next__", 8, 1);
        if (!has_next_fn || !next_fn) {
            error_node(node, "クラス`%.*s`には`__has_next__`と`__next__`が必要です", iklass->len, iklass->name);
            protocol_ok = false;
        }
    }
    if (protocol_ok) {
        if (has_next_fn->nparams != 1) {
            error_node(node, "クラス`%.*s`の`__has_next__`は引数を取れません", iklass->len, iklass->name);
        }
        if (next_fn->nparams != 1) {
            error_node(node, "クラス`%.*s`の`__next__`は引数を取れません", iklass->len, iklass->name);
        }
        if (has_next_fn->return_type && !type_equals(has_next_fn->return_type, bool_type())) {
            error_node(node, "クラス`%.*s`の`__has_next__`は`bool`を返す必要があります", iklass->len, iklass->name);
        }
        elem = next_fn->return_type ? next_fn->return_type : &ty_unknown;
        // __set_current__ は任意メソッド（書き戻し用）。あれば署名だけ検査する
        set_current_fn = find_callable_arity(iklass, "__set_current__", 15, 2);
        if (set_current_fn) {
            if (set_current_fn->nparams != 2) {
                error_node(node, "クラス`%.*s`の`__set_current__`は引数を1つ取る必要があります", iklass->len, iklass->name);
            }
            Type* pt = set_current_fn->param_types[1];
            if (pt && elem->kind != TY_UNKNOWN && !type_equals(pt, elem)) {
                error_node(node, "クラス`%.*s`の`__set_current__`の引数は`%s`である必要があります", iklass->len, iklass->name, type_text(elem));
            }
        }
    }
    *klass_out = klass;
    *iklass_out = iklass;
    *iter_fn_out = iter_fn;
    *has_next_fn_out = has_next_fn;
    *next_fn_out = next_fn;
    *set_current_fn_out = set_current_fn;
    *elem_out = elem;
    return protocol_ok;
}

// ---- 共有 str の書き戻しガードの部品 ----

// 一時スロットの読み取りノード（型つき。借用スロットの
// borrow_slot_node と同じ流儀）
static Node* guard_slot_node(int offset, Type* type, Token* tok) {
    Node* slot = create_node(ND_LVAR);
    slot->offset = offset;
    slot->type = type;
    slot->tok = tok;
    return slot;
}

// 場所の動的部分を一時スロットへ退避する代入を作る。場所の借用で
// あって値の束縛ではないため、束縛コピーはしない（check_assign が
// 複合代入の対象を退避するときと同じ）。退避先は名前付きローカル
// ではない一時スロットなので、Drop の候補には入らない
Node* make_capture_assign(int offset, Node* value) {
    tc_set_slot_type(layout_frame_slot_index(offset), value->type);
    Node* slot = create_node(ND_LVAR);
    slot->offset = offset;
    slot->type = value->type;
    slot->tok = value->tok;
    Node* assign = create_node(ND_ASSIGN);
    assign->left_child = slot;
    assign->right_child = value;
    assign->type = value->type;
    assign->tok = value->tok;
    assign->no_bind_copy = true;
    return assign;
}

// 検査済みの場所ノードの浅い複製（型・フィールドオフセット等の
// 注釈ごと引き継ぎ、子だけ差し替える）。同じノードを複数箇所へ
// 置くと後段の走査が部分木を二重に辿るため、代入先・読み取り・
// 反復対象にはそれぞれ別の複製を使う
Node* dup_place(Node* place, Node* left, Node* right) {
    Node* d = create_node(place->kind);
    *d = *place;
    d->next = NULL;
    if (left) {
        d->left_child = left;
    }
    if (right) {
        d->right_child = right;
    }
    return d;
}

// 退避スロット経由で場所を読み直すノードを作る（place は
// MEMBER / INDEX の検査済みノード）
Node* place_via_slots_off(int base_off, Node* place) {
    Node* left = guard_slot_node(base_off, place->left_child->type, place->tok);
    Node* right = NULL;
    if (place->kind == ND_INDEX) {
        right = guard_slot_node(layout_next_frame_offset(base_off), place->right_child->type, place->tok);
    }
    return dup_place(place, left, right);
}

static Node* place_via_slots(Node* for_node, Node* place) {
    return place_via_slots_off(for_node->place_offset, place);
}

// __copy_str(arg) の呼び出し（検査済みの形で合成する）
Node* make_copy_str_call(Node* arg, Type* str_type, Function* copy_fn) {
    Node* call = create_node(ND_FUNCALL);
    call->name = "__copy_str";
    call->len = 10;
    call->tok = arg->tok;
    call->args = arg;
    call->func = copy_fn;
    call->type = str_type;
    return call;
}

// 書き戻しガードの対象になる「実在の格納場所」か。根は変数・
// グローバル・捕捉で、実フィールド（プロパティは除く）と添え字
// だけを辿る（借用モードの is_borrowable_place と同じ歩き方に、
// 捕捉の根を加えたもの）
bool is_assignable_place(Node* node) {
    switch (node->kind) {
        case ND_LVAR:
        case ND_GVAR:
        case ND_CAPVAR:
            return true;
        case ND_UNARY:
            return node->place_done && node->op.unop == OP_DEREF;
        case ND_MEMBER:
            return !node->func && is_assignable_place(node->left_child);
        case ND_INDEX:
            return is_assignable_place(node->left_child);
        default:
            return false;
    }
}

// 共有数を扱う組み込みの呼び出し（検査済みの形で合成する）
Node* make_str_builtin_call(SpellBuiltin id, const char* name, Node* args, Type* type) {
    Node* call = create_node(ND_FUNCALL);
    call->name = (char*)name;
    call->len = (int)strlen(name);
    call->tok = args->tok;
    call->args = args;
    call->builtin = id;
    call->type = type;
    return call;
}

// place が持つ str を、書き換えてよい（ほかに持ち主のいない）str に替える
// 右辺。`place = own(place)` の形で使う
Node* make_str_own_call(Node* place, Type* str_type) {
    return make_str_builtin_call(BUILTIN_STR_OWN, "__rt_spell_str_own", place, str_type);
}

// 書き戻し先の場所。動的部分はループの前に退避済みのスロットから読む
static Node* loop_place(Node* for_node, Node* place) {
    return place->kind == ND_MEMBER || place->kind == ND_INDEX
        ? place_via_slots(for_node, place) : dup_place(place, NULL, NULL);
}

// 書き戻しのある文字列ループの反復対象を場所として固定する。場所の
// 動的部分（コンテナと添え字）は1回だけ評価して一時スロットへ退避する。
// 対象が場所でなければ NULL を *place に返す
static Node* stage_str_iteration(Node* node, Node** place) {
    *place = is_assignable_place(node->init) ? node->init : NULL;
    if (!*place || ((*place)->kind != ND_MEMBER && (*place)->kind != ND_INDEX)) {
        return NULL;
    }
    Node* pre_stmts = make_capture_assign(node->place_offset, (*place)->left_child);
    if ((*place)->kind == ND_INDEX) {
        pre_stmts->next = make_capture_assign(layout_next_frame_offset(node->place_offset), (*place)->right_child);
    }
    node->init = place_via_slots(node, *place);
    return pre_stmts;
}

// 反復の開始時に取った複製（または一時値そのもの）は隠しスロット
// だけが所有するため、ループのブロックを抜けるときに解放する
static void drop_snapshot_slot(Node* owner, int off, Type* type) {
    DropVar* dv = calloc(1, sizeof(DropVar));
    dv->offset = off;
    dv->type = type;
    dv->next = owner->scope_drops;
    owner->scope_drops = dv;
}

// 反復子が返した要素を、ループが周回ごとに解放すべきか。prelude の
// __next__ は毎回独立した値を返すため、受けた側がその値を所有する
static bool iter_elem_owned(Function* next_fn, Type* elem) {
    return next_fn->from_prelude && (elem->kind == TY_ARRAY
        || (elem->kind == TY_TUPLE && !tuple_inline_eligible(elem)));
}

static void pin_iteration_root(Node* owner, Node* root) {
    while (root->kind == ND_INDEX || (root->kind == ND_MEMBER && !root->func)) {
        root = root->left_child;
    }
    if (root->kind == ND_LVAR || root->kind == ND_GVAR) {
        Node* pin = dup_place(root, NULL, NULL);
        pin->next = owner->loop_pins;
        owner->loop_pins = pin;
    }
}

void finish_iteration_capture(Node* block, Node* capture, bool snapshot) {
    Node* source = capture->right_child;
    Node* loop = block->iteration_loop;
    if (!snapshot) {
        // 同じ関数で行う付け替えや成長から、捕捉した配列を守る。
        pin_iteration_root(loop->complexity_array_loop ? loop : block, source);
        return;
    }
    capture->right_child = bind_copy(source, source->type);
    capture->transfer_kind = TRANSFER_INDEPENDENT_COPY;
    drop_snapshot_slot(block, capture->left_child->offset, source->type);
    loop->proof_array_source = NULL;
    loop->complexity_live_length = false;
}

// ---- 範囲ループの特殊化の部品 ----
//
// 反復対象が静的に int / Range と分かる文の for は、RangeIter の
// 生成と毎周の __has_next__ / __next__ 呼び出しをやめ、カウンタの
// 比較と加算だけのループへ落とす。意味論は prelude の Range /
// RangeIter の字面どおりの移植で一致させる:
//   - int: RangeIter(0, n, 1, 0) と同じ（0 から n の手前まで）
//   - Range: __iter__ が lo <= hi で step=+1、それ以外で step=-1 の
//     RangeIter を作るのと同じ。端と incl は開始前に1回だけ読む
//   - 終端を含む範囲で端の値を返した後の巻き戻りは、RangeIter と
//     同じく fin フラグで止める（hi = INT64_MAX / lo = INT64_MIN の
//     境界でも現行と一致する）
// 状態は隠しスロット（tc_temp_slot）に持ち、ループ変数は毎周
// カウンタから束縛し直す（本体で変数を書き換えることは現行でも
// __set_current__ が無いためエラーで、そちらは呼び出し側の既存
// 検査がそのまま止める）

static Node* rl_slot_node(int offset, Type* type, Token* tok) {
    Node* slot = create_node(ND_LVAR);
    slot->offset = offset;
    slot->type = type;
    slot->tok = tok;
    return slot;
}

static Node* rl_num_node(long val, Token* tok) {
    Node* num = create_node(ND_NUM);
    num->val = val;
    num->type = &ty_int;
    num->tok = tok;
    return num;
}

static Node* rl_bin_node(int op, Node* left, Node* right, Type* type, Token* tok) {
    Node* bin = create_node(ND_BINOP);
    bin->op.binop = op;
    bin->left_child = left;
    bin->right_child = right;
    bin->type = type;
    bin->tok = tok;
    return bin;
}

static Node* rl_assign_node(Node* lhs, Node* rhs, Token* tok) {
    Node* assign = create_node(ND_ASSIGN);
    assign->left_child = lhs;
    assign->right_child = rhs;
    assign->type = rhs->type;
    assign->tok = tok;
    return assign;
}

static Node* rl_block_node(Node* head, Token* tok) {
    Node* block = create_node(ND_BLOCK);
    block->body = head;
    block->tok = tok;
    return block;
}

// Range オブジェクトの int フィールドを読むノード（フィールドの
// オフセットはクラスの定義から引く）
static Node* rl_field_node(int obj_offset, Type* obj_type, Class* klass, const char* name, Token* tok) {
    Node* member = create_node(ND_MEMBER);
    member->left_child = rl_slot_node(obj_offset, obj_type, tok);
    member->name = (char*)name;
    member->len = (int)strlen(name);
    member->klass = klass;
    member->tok = tok;
    for (Field* f = klass->fields; f; f = f->next) {
        if (f->len == member->len && !memcmp(f->name, name, f->len)) {
            member->offset = f->offset;
            member->type = f->type;
            break;
        }
    }
    return member;
}

// ループ変数の束縛先の複製（同じノードを複数箇所へ置くと後段の
// 走査が二重に辿るため、進み方の分岐ごとに別のノードを使う）
static Node* rl_var_target(Node* var, Token* tok) {
    Node* target = create_node(var->kind);
    target->offset = var->offset;
    target->name = var->name;
    target->len = var->len;
    target->type = var->type;
    target->tok = tok;
    return target;
}

// 範囲ループの特殊化: 検査済みの ND_FOR（本体・else 節
// は検査済み、break の書き換えも済み）を、カウンタだけの
// ND_BLOCK へ書き換える。
//   - a..b / a..=b は昇順のみ（a >= b / a > b なら空）
//   - .rev で向き反転、.step(k) で間隔指定
//   - 直接の Range 構築（と .rev / 定数正の .step）では
//     Range 実体をヒープに作らず、端の式を直接スロットへ入れる
static Node* rl_if_node(Node* cond, Node* then_stmt, Node* els_stmt, Token* tok) {
    Node* n = create_node(ND_IF);
    n->cond = cond;
    n->then = then_stmt;
    n->els = els_stmt;
    n->tok = tok;
    return n;
}

static Node* rl_step_advance(int cur_off, int end_off, int step_off, int fin_off,
                             bool asc, long const_step, Token* tok) {
    // cur と end の差が step 未満なら fin = 1、そうでなければ cur += step。
    // INT64 の境界でもオーバーフローしないよう、減算が安全かどうか先に判定する。
    Node* max_node = rl_num_node(LONG_MAX, tok);
    Node* step_rhs = const_step > 0
        ? rl_num_node(const_step, tok)
        : (asc ? rl_slot_node(step_off, &ty_int, tok)
               : rl_bin_node(OP_SUB, rl_num_node(0, tok),
                             rl_slot_node(step_off, &ty_int, tok), &ty_int, tok));
    int k_off = 0;
    Node* prefix = NULL;
    if (const_step <= 0 && !asc) {
        k_off = tc_temp_slot();
        tc_set_slot_type(layout_frame_slot_index(k_off), &ty_int);
        prefix = rl_assign_node(rl_slot_node(k_off, &ty_int, tok), step_rhs, tok);
        step_rhs = rl_slot_node(k_off, &ty_int, tok);
    }
    Node* fin_set = rl_assign_node(rl_slot_node(fin_off, &ty_int, tok), rl_num_node(1, tok), tok);
    Node* cur_adv = rl_assign_node(rl_slot_node(cur_off, &ty_int, tok),
        rl_bin_node(asc ? OP_ADD : OP_SUB,
            rl_slot_node(cur_off, &ty_int, tok),
            const_step > 0 ? rl_num_node(const_step, tok)
                           : (asc ? rl_slot_node(step_off, &ty_int, tok)
                                  : rl_slot_node(k_off, &ty_int, tok)),
            &ty_int, tok), tok);
    Node* cur_adv2 = rl_assign_node(rl_slot_node(cur_off, &ty_int, tok),
        rl_bin_node(asc ? OP_ADD : OP_SUB,
            rl_slot_node(cur_off, &ty_int, tok),
            const_step > 0 ? rl_num_node(const_step, tok)
                           : (asc ? rl_slot_node(step_off, &ty_int, tok)
                                  : rl_slot_node(k_off, &ty_int, tok)),
            &ty_int, tok), tok);
    Node* diff = asc
        ? rl_bin_node(OP_SUB, rl_slot_node(end_off, &ty_int, tok),
                      rl_slot_node(cur_off, &ty_int, tok), &ty_int, tok)
        : rl_bin_node(OP_SUB, rl_slot_node(cur_off, &ty_int, tok),
                      rl_slot_node(end_off, &ty_int, tok), &ty_int, tok);
    Node* cmp_step = rl_bin_node(OP_LT, diff,
        const_step > 0 ? rl_num_node(const_step, tok)
                       : (asc ? rl_slot_node(step_off, &ty_int, tok)
                              : rl_slot_node(k_off, &ty_int, tok)),
        bool_type(), tok);
    Node* safe_then = rl_if_node(cmp_step, fin_set, cur_adv, tok);
    // 安全条件:
    //   asc:  cur >= 0 || end < 0 || end <= LONG_MAX + cur
    //   desc: end >= 0 || cur < 0 || cur <= LONG_MAX + end
    int pos_off = asc ? cur_off : end_off;
    int neg_off = asc ? end_off : cur_off;
    Node* c1 = rl_bin_node(OP_LE, rl_num_node(0, tok), rl_slot_node(pos_off, &ty_int, tok), bool_type(), tok);
    Node* c2 = rl_bin_node(OP_LT, rl_slot_node(neg_off, &ty_int, tok), rl_num_node(0, tok), bool_type(), tok);
    Node* c3 = rl_bin_node(OP_LE, rl_slot_node(neg_off, &ty_int, tok),
        rl_bin_node(OP_ADD, max_node, rl_slot_node(pos_off, &ty_int, tok), &ty_int, tok),
        bool_type(), tok);
    Node* safe_cond = rl_bin_node(OP_OR, c1, rl_bin_node(OP_OR, c2, c3, bool_type(), tok), bool_type(), tok);
    Node* body = rl_if_node(safe_cond, safe_then, cur_adv2, tok);
    if (prefix) {
        prefix->next = body;
        return prefix;
    }
    return body;
}

static void build_range_loop(Node* node, Type* iterable, Class* klass) {
    Token* tok = node->tok;
    bool is_range = iterable->kind == TY_CLASS;
    AffForm md_lo, md_hi;
    bool md_incl = false;
    bool md_counter = !is_range;
    bool md_ok = false;
    Node* md_var = node->left_child;

    // 直接の Range(lo, hi, incl) 構築（および .rev / 定数正の .step）を分解する。
    bool direct_range = false;
    Node* dir_lo = NULL;
    Node* dir_hi = NULL;
    long dir_incl = 0;
    long dir_step = 1; // 正なら昇順、負なら降順
    if (is_range) {
        Node* e = node->init;
        bool rev = false;
        long abs_step = 1;
        bool step_ok = true;
        while (e && (e->kind == ND_MCALL || e->kind == ND_MEMBER)
                && e->func && e->func->from_prelude && e->func->klass == klass) {
            if (e->func->len == 3 && !memcmp(e->func->name, "rev", 3) && !e->args) {
                rev = !rev;
                e = e->left_child;
            } else if (e->kind == ND_MCALL && e->func->len == 4 && !memcmp(e->func->name, "step", 4)
                    && e->args && !e->args->next) {
                long sv;
                if (const_int_value(e->args, &sv) && sv > 0) {
                    abs_step = sv;
                    e = e->left_child;
                } else {
                    step_ok = false;
                    break;
                }
            } else {
                break;
            }
        }
        if (step_ok && e && e->kind == ND_FUNCALL && e->func
                && e->func->from_prelude && e->klass == klass
                && e->func->klass == klass && e->func->len == 8
                && !memcmp(e->func->name, "__init__", 8)) {
            Node* a0 = e->args;
            Node* a1 = a0 ? a0->next : NULL;
            Node* a2 = a1 ? a1->next : NULL;
            long incl_val;
            if (a0 && a1 && a2 && !a2->next && const_int_value(a2, &incl_val)) {
                direct_range = true;
                dir_lo = a0;
                dir_hi = a1;
                dir_incl = incl_val == 1 ? 1 : 0;
                dir_step = rev ? -abs_step : abs_step;
            }
        }
    }

    if (md_var && (md_var->kind == ND_LVAR || md_var->kind == ND_GVAR)) {
        if (!is_range) {
            aff_const(&md_lo, 0);
            md_incl = false;
            md_ok = aff_form_of_expr(node->init, &md_hi);
        } else if (node->init->kind == ND_FUNCALL && node->init->func
                && node->init->func->from_prelude && !node->init->func->klass
                && node->init->func->len == 13
                && !memcmp(node->init->func->name, "__count_range", 13)
                && node->init->args && !node->init->args->next) {
            aff_const(&md_lo, 0);
            md_counter = true;
            md_ok = aff_form_of_expr(node->init->args, &md_hi);
        } else if (direct_range && (dir_step == 1 || dir_step == -1)) {
            // Range は昇順のみなので、.rev でも値の集合 [lo, hi) / [lo, hi] は同じ。
            if (aff_form_of_expr(dir_lo, &md_lo) && aff_form_of_expr(dir_hi, &md_hi)) {
                md_incl = dir_incl == 1;
                md_ok = true;
            }
        }
    }

    int cur_off = tc_temp_slot();
    int end_off = tc_temp_slot();
    tc_set_slot_type(layout_frame_slot_index(cur_off), &ty_int);
    tc_set_slot_type(layout_frame_slot_index(end_off), &ty_int);
    int obj_off = 0;

    Node* setup_head = NULL;
    Node* setup_tail = NULL;
#define RL_CHAIN(stmt) do { \
        Node* rl_s = (stmt); \
        if (setup_tail) { setup_tail->next = rl_s; } else { setup_head = rl_s; } \
        setup_tail = rl_s; \
    } while (0)

    Node* loop_stmt = NULL;
    Node* loop = NULL;
    bool use_fast_unit = false;
    // ループ変数の取る値の端（非負解析のメタデータ）
    Node* range_bind = NULL;
    int range_lo_off = 0;
    int range_hi_off = 0;
    bool range_hi_open = false;

    if (!is_range) {
        // 整数反復: 0 <= i < n
        RL_CHAIN(rl_assign_node(rl_slot_node(end_off, &ty_int, tok), node->init, tok));
        RL_CHAIN(rl_assign_node(rl_slot_node(cur_off, &ty_int, tok), rl_num_node(0, tok), tok));
        use_fast_unit = true;
        Node* up_var = rl_assign_node(rl_var_target(node->left_child, tok),
            rl_slot_node(cur_off, &ty_int, tok), tok);
        up_var->bind_real = true;
        range_bind = up_var;
        range_lo_off = cur_off;
        range_hi_off = end_off;
        range_hi_open = true;
        up_var->next = rl_assign_node(rl_slot_node(cur_off, &ty_int, tok),
            rl_bin_node(OP_WADD, rl_slot_node(cur_off, &ty_int, tok), rl_num_node(1, tok), &ty_int, tok), tok);
        Node* advance = rl_block_node(up_var, tok);
        advance->next = node->then;
        loop = create_node(ND_WHILE);
        loop->cond = rl_bin_node(OP_LT, rl_slot_node(cur_off, &ty_int, tok),
            rl_slot_node(end_off, &ty_int, tok), bool_type(), tok);
        loop->then = rl_block_node(advance, tok);
        loop->tok = tok;
        loop_stmt = loop;
    } else if (direct_range && dir_step == 1 && dir_incl == 0) {
        // 最頻形 a..b（昇順・半開）: Range 実体を作らず、手書き while と同形にする
        RL_CHAIN(rl_assign_node(rl_slot_node(cur_off, &ty_int, tok), dir_lo, tok));
        RL_CHAIN(rl_assign_node(rl_slot_node(end_off, &ty_int, tok), dir_hi, tok));
        use_fast_unit = true;
        Node* up_var = rl_assign_node(rl_var_target(node->left_child, tok),
            rl_slot_node(cur_off, &ty_int, tok), tok);
        up_var->bind_real = true;
        range_bind = up_var;
        range_lo_off = cur_off;
        range_hi_off = end_off;
        range_hi_open = true;
        up_var->next = rl_assign_node(rl_slot_node(cur_off, &ty_int, tok),
            rl_bin_node(OP_WADD, rl_slot_node(cur_off, &ty_int, tok), rl_num_node(1, tok), &ty_int, tok), tok);
        Node* advance = rl_block_node(up_var, tok);
        advance->next = node->then;
        loop = create_node(ND_WHILE);
        loop->cond = rl_bin_node(OP_LT, rl_slot_node(cur_off, &ty_int, tok),
            rl_slot_node(end_off, &ty_int, tok), bool_type(), tok);
        loop->then = rl_block_node(advance, tok);
        loop->tok = tok;
        loop_stmt = loop;
    } else if (direct_range && (dir_step == 1 || dir_step == -1)) {
        // a..=b / (a..b).rev / (a..=b).rev: Range 実体を作らない
        use_fast_unit = true;
        bool asc = dir_step > 0;
        int orig_off = tc_temp_slot();
        tc_set_slot_type(layout_frame_slot_index(orig_off), &ty_int);
        if (asc) {
            // a..=b
            RL_CHAIN(rl_assign_node(rl_slot_node(cur_off, &ty_int, tok), dir_lo, tok));
            RL_CHAIN(rl_assign_node(rl_slot_node(orig_off, &ty_int, tok), dir_hi, tok));
            Node* full_if = rl_if_node(
                rl_bin_node(OP_EQ, rl_slot_node(end_off, &ty_int, tok),
                    rl_slot_node(cur_off, &ty_int, tok), bool_type(), tok),
                rl_block_node(rl_assign_node(rl_slot_node(end_off, &ty_int, tok),
                    rl_slot_node(orig_off, &ty_int, tok), tok), tok),
                NULL, tok);
            Node* past_end = rl_assign_node(rl_slot_node(end_off, &ty_int, tok),
                rl_bin_node(OP_WADD, rl_slot_node(orig_off, &ty_int, tok), rl_num_node(1, tok), &ty_int, tok), tok);
            past_end->next = full_if;
            RL_CHAIN(rl_assign_node(rl_slot_node(end_off, &ty_int, tok),
                rl_slot_node(cur_off, &ty_int, tok), tok));
            RL_CHAIN(rl_if_node(
                rl_bin_node(OP_LE, rl_slot_node(cur_off, &ty_int, tok),
                    rl_slot_node(orig_off, &ty_int, tok), bool_type(), tok),
                rl_block_node(past_end, tok), NULL, tok));

            Node* up_var = rl_assign_node(rl_var_target(node->left_child, tok),
                rl_slot_node(cur_off, &ty_int, tok), tok);
            up_var->bind_real = true;
            range_bind = up_var;
            range_lo_off = cur_off;
            range_hi_off = orig_off;
            up_var->next = rl_assign_node(rl_slot_node(cur_off, &ty_int, tok),
                rl_bin_node(OP_WADD, rl_slot_node(cur_off, &ty_int, tok), rl_num_node(1, tok), &ty_int, tok), tok);
            Node* advance = rl_block_node(up_var, tok);
            advance->next = node->then;
            loop = create_node(ND_WHILE);
            loop->cond = rl_bin_node(OP_NE, rl_slot_node(cur_off, &ty_int, tok),
                rl_slot_node(end_off, &ty_int, tok), bool_type(), tok);
            loop->then = rl_block_node(advance, tok);
            loop->tok = tok;
            loop_stmt = loop;
        } else {
            // (a..b).rev / (a..=b).rev
            RL_CHAIN(rl_assign_node(rl_slot_node(orig_off, &ty_int, tok), dir_lo, tok));
            RL_CHAIN(rl_assign_node(rl_slot_node(cur_off, &ty_int, tok), dir_hi, tok));
            Node* guard_cond = rl_bin_node(dir_incl ? OP_LE : OP_LT,
                rl_slot_node(orig_off, &ty_int, tok),
                rl_slot_node(cur_off, &ty_int, tok), bool_type(), tok);
            Node* inner_head = NULL;
            if (dir_incl) {
                Node* past_end = rl_assign_node(rl_slot_node(end_off, &ty_int, tok),
                    rl_bin_node(OP_WSUB, rl_slot_node(orig_off, &ty_int, tok), rl_num_node(1, tok), &ty_int, tok), tok);
                Node* full_if = rl_if_node(
                    rl_bin_node(OP_EQ, rl_slot_node(end_off, &ty_int, tok),
                        rl_slot_node(cur_off, &ty_int, tok), bool_type(), tok),
                    rl_block_node(rl_assign_node(rl_slot_node(end_off, &ty_int, tok),
                        rl_slot_node(orig_off, &ty_int, tok), tok), tok),
                    NULL, tok);
                past_end->next = full_if;
                inner_head = past_end;
            } else {
                Node* c_back = rl_assign_node(rl_slot_node(cur_off, &ty_int, tok),
                    rl_bin_node(OP_SUB, rl_slot_node(cur_off, &ty_int, tok), rl_num_node(1, tok), &ty_int, tok), tok);
                Node* e_back = rl_assign_node(rl_slot_node(end_off, &ty_int, tok),
                    rl_bin_node(OP_WSUB, rl_slot_node(orig_off, &ty_int, tok), rl_num_node(1, tok), &ty_int, tok), tok);
                c_back->next = e_back;
                inner_head = c_back;
            }
            RL_CHAIN(rl_if_node(
                guard_cond,
                rl_block_node(inner_head, tok),
                rl_block_node(rl_assign_node(rl_slot_node(end_off, &ty_int, tok),
                    rl_slot_node(cur_off, &ty_int, tok), tok), tok),
                tok));
            Node* up_var = rl_assign_node(rl_var_target(node->left_child, tok),
                rl_slot_node(cur_off, &ty_int, tok), tok);
            up_var->bind_real = true;
            range_bind = up_var;
            range_lo_off = orig_off;
            range_hi_off = cur_off;
            up_var->next = rl_assign_node(rl_slot_node(cur_off, &ty_int, tok),
                rl_bin_node(OP_WSUB, rl_slot_node(cur_off, &ty_int, tok), rl_num_node(1, tok), &ty_int, tok), tok);
            Node* advance = rl_block_node(up_var, tok);
            advance->next = node->then;
            loop = create_node(ND_WHILE);
            loop->cond = rl_bin_node(OP_NE, rl_slot_node(cur_off, &ty_int, tok),
                rl_slot_node(end_off, &ty_int, tok), bool_type(), tok);
            loop->then = rl_block_node(advance, tok);
            loop->tok = tok;
            loop_stmt = loop;
        }
    } else if (direct_range) {
        // 直接の .step(k)（k >= 2 の定数）: Range 実体を作らない
        bool asc = dir_step > 0;
        long abs_step = asc ? dir_step : -dir_step;
        int fin_off = tc_temp_slot();
        tc_set_slot_type(layout_frame_slot_index(fin_off), &ty_int);
        int lo_off = tc_temp_slot();
        int hi_off = tc_temp_slot();
        tc_set_slot_type(layout_frame_slot_index(lo_off), &ty_int);
        tc_set_slot_type(layout_frame_slot_index(hi_off), &ty_int);
        RL_CHAIN(rl_assign_node(rl_slot_node(lo_off, &ty_int, tok), dir_lo, tok));
        RL_CHAIN(rl_assign_node(rl_slot_node(hi_off, &ty_int, tok), dir_hi, tok));
        RL_CHAIN(rl_assign_node(rl_slot_node(fin_off, &ty_int, tok), rl_num_node(0, tok), tok));
        Node* init_body;
        if (asc) {
            Node* c = rl_assign_node(rl_slot_node(cur_off, &ty_int, tok), rl_slot_node(lo_off, &ty_int, tok), tok);
            Node* e = rl_assign_node(rl_slot_node(end_off, &ty_int, tok),
                dir_incl ? rl_slot_node(hi_off, &ty_int, tok)
                         : rl_bin_node(OP_SUB, rl_slot_node(hi_off, &ty_int, tok), rl_num_node(1, tok), &ty_int, tok), tok);
            c->next = e;
            init_body = c;
        } else {
            Node* c = rl_assign_node(rl_slot_node(cur_off, &ty_int, tok),
                dir_incl ? rl_slot_node(hi_off, &ty_int, tok)
                         : rl_bin_node(OP_SUB, rl_slot_node(hi_off, &ty_int, tok), rl_num_node(1, tok), &ty_int, tok), tok);
            Node* e = rl_assign_node(rl_slot_node(end_off, &ty_int, tok), rl_slot_node(lo_off, &ty_int, tok), tok);
            c->next = e;
            init_body = c;
        }
        Node* empty_cond = rl_bin_node(dir_incl ? OP_LT : OP_LE,
            rl_slot_node(hi_off, &ty_int, tok),
            rl_slot_node(lo_off, &ty_int, tok), bool_type(), tok);
        RL_CHAIN(rl_if_node(empty_cond,
            rl_block_node(rl_assign_node(rl_slot_node(fin_off, &ty_int, tok), rl_num_node(1, tok), tok), tok),
            rl_block_node(init_body, tok), tok));
        Node* up_var = rl_assign_node(rl_var_target(node->left_child, tok),
            rl_slot_node(cur_off, &ty_int, tok), tok);
        up_var->bind_real = true;
        range_bind = up_var;
        range_lo_off = lo_off;
        range_hi_off = hi_off;
        range_hi_open = !dir_incl;
        up_var->next = rl_step_advance(cur_off, end_off, 0, fin_off, asc, abs_step, tok);
        Node* advance = rl_block_node(up_var, tok);
        advance->next = node->then;
        loop = create_node(ND_WHILE);
        loop->cond = rl_bin_node(OP_EQ, rl_slot_node(fin_off, &ty_int, tok), rl_num_node(0, tok), bool_type(), tok);
        loop->then = rl_block_node(advance, tok);
        loop->tok = tok;
        loop_stmt = loop;
    } else {
        // 任意の Range 式（変数・関数戻り値・動的 step 等）
        obj_off = tc_temp_slot();
        tc_set_slot_type(layout_frame_slot_index(obj_off), iterable);
        int step_off = tc_temp_slot();
        int incl_off = tc_temp_slot();
        int fin_off = tc_temp_slot();
        tc_set_slot_type(layout_frame_slot_index(step_off), &ty_int);
        tc_set_slot_type(layout_frame_slot_index(incl_off), &ty_int);
        tc_set_slot_type(layout_frame_slot_index(fin_off), &ty_int);
        RL_CHAIN(rl_assign_node(rl_slot_node(obj_off, iterable, tok), node->init, tok));
        RL_CHAIN(rl_assign_node(rl_slot_node(cur_off, &ty_int, tok),
            rl_field_node(obj_off, iterable, klass, "lo", tok), tok));
        RL_CHAIN(rl_assign_node(rl_slot_node(end_off, &ty_int, tok),
            rl_field_node(obj_off, iterable, klass, "hi", tok), tok));
        RL_CHAIN(rl_assign_node(rl_slot_node(incl_off, &ty_int, tok),
            rl_field_node(obj_off, iterable, klass, "incl", tok), tok));
        RL_CHAIN(rl_assign_node(rl_slot_node(step_off, &ty_int, tok),
            rl_field_node(obj_off, iterable, klass, "_step", tok), tok));
        RL_CHAIN(rl_assign_node(rl_slot_node(fin_off, &ty_int, tok), rl_num_node(0, tok), tok));
        // step == 0 なら空
        // incl == 1: lo > hi なら空
        // incl != 1: lo >= hi なら空。非空なら hi_eff = hi - 1
        int tmp_off = tc_temp_slot();
        tc_set_slot_type(layout_frame_slot_index(tmp_off), &ty_int);
        Node* swap_desc = rl_assign_node(rl_slot_node(tmp_off, &ty_int, tok), rl_slot_node(cur_off, &ty_int, tok), tok);
        swap_desc->next = rl_assign_node(rl_slot_node(cur_off, &ty_int, tok), rl_slot_node(end_off, &ty_int, tok), tok);
        swap_desc->next->next = rl_assign_node(rl_slot_node(end_off, &ty_int, tok), rl_slot_node(tmp_off, &ty_int, tok), tok);
        Node* dir_if = rl_if_node(
            rl_bin_node(OP_LT, rl_slot_node(step_off, &ty_int, tok), rl_num_node(0, tok), bool_type(), tok),
            rl_block_node(swap_desc, tok), NULL, tok);
        Node* excl_dec = rl_assign_node(rl_slot_node(end_off, &ty_int, tok),
            rl_bin_node(OP_SUB, rl_slot_node(end_off, &ty_int, tok), rl_num_node(1, tok), &ty_int, tok), tok);
        excl_dec->next = dir_if;
        Node* dir_if_incl = rl_if_node(
            rl_bin_node(OP_LT, rl_slot_node(step_off, &ty_int, tok), rl_num_node(0, tok), bool_type(), tok),
            rl_block_node(rl_assign_node(rl_slot_node(tmp_off, &ty_int, tok), rl_slot_node(cur_off, &ty_int, tok), tok), tok),
            NULL, tok);
        dir_if_incl->then->body->next = rl_assign_node(rl_slot_node(cur_off, &ty_int, tok), rl_slot_node(end_off, &ty_int, tok), tok);
        dir_if_incl->then->body->next->next = rl_assign_node(rl_slot_node(end_off, &ty_int, tok), rl_slot_node(tmp_off, &ty_int, tok), tok);
        Node* incl_branch = rl_if_node(
            rl_bin_node(OP_LT, rl_slot_node(end_off, &ty_int, tok), rl_slot_node(cur_off, &ty_int, tok), bool_type(), tok),
            rl_block_node(rl_assign_node(rl_slot_node(fin_off, &ty_int, tok), rl_num_node(1, tok), tok), tok),
            rl_block_node(dir_if_incl, tok), tok);
        Node* excl_branch = rl_if_node(
            rl_bin_node(OP_LE, rl_slot_node(end_off, &ty_int, tok), rl_slot_node(cur_off, &ty_int, tok), bool_type(), tok),
            rl_block_node(rl_assign_node(rl_slot_node(fin_off, &ty_int, tok), rl_num_node(1, tok), tok), tok),
            rl_block_node(excl_dec, tok), tok);
        RL_CHAIN(rl_if_node(
            rl_bin_node(OP_EQ, rl_slot_node(step_off, &ty_int, tok), rl_num_node(0, tok), bool_type(), tok),
            rl_block_node(rl_assign_node(rl_slot_node(fin_off, &ty_int, tok), rl_num_node(1, tok), tok), tok),
            rl_if_node(
                rl_bin_node(OP_EQ, rl_slot_node(incl_off, &ty_int, tok), rl_num_node(1, tok), bool_type(), tok),
                incl_branch, excl_branch, tok),
            tok));
        Node* up_var = rl_assign_node(rl_var_target(node->left_child, tok),
            rl_slot_node(cur_off, &ty_int, tok), tok);
        up_var->bind_real = true;
        up_var->next = rl_if_node(
            rl_bin_node(OP_LT, rl_num_node(0, tok), rl_slot_node(step_off, &ty_int, tok), bool_type(), tok),
            rl_block_node(rl_step_advance(cur_off, end_off, step_off, fin_off, true, 0, tok), tok),
            rl_block_node(rl_step_advance(cur_off, end_off, step_off, fin_off, false, 0, tok), tok),
            tok);
        Node* advance = rl_block_node(up_var, tok);
        advance->next = node->then;
        loop = create_node(ND_WHILE);
        loop->cond = rl_bin_node(OP_EQ, rl_slot_node(fin_off, &ty_int, tok), rl_num_node(0, tok), bool_type(), tok);
        loop->then = rl_block_node(advance, tok);
        loop->tok = tok;
        loop_stmt = loop;
    }
#undef RL_CHAIN

    (void)use_fast_unit;
    loop->complexity_iter_off = (is_range && obj_off) ? obj_off : end_off;
    loop->complexity_cursor_off = cur_off;
    loop->range_bind = range_bind;
    loop->range_lo_off = range_lo_off;
    loop->range_hi_off = range_hi_off;
    loop->range_hi_open = range_hi_open;
    loop->input_rect_target = node->input_rect_target;
    loop->input_rect_cols = node->input_rect_cols;
    if (md_ok) {
        // 値域証明のメタデータを while へ残す
        loop->rl_proof = true;
        loop->rl_var_global = md_var->kind == ND_GVAR;
        loop->rl_var_off = md_var->offset;
        loop->rl_var_name = md_var->name;
        loop->rl_var_nlen = md_var->len;
        loop->rl_lo = md_lo;
        loop->rl_hi = md_hi;
        loop->rl_incl = md_incl;
        loop->rl_reverse = dir_step < 0;
        loop->rl_counter = md_counter;
    }

    node->kind = ND_BLOCK;
    if (node->els) {
        // break しなかったときだけ else 節が動く（プロトコル経路
        // と同じフラグ機構）
        Node* flag_init = create_node(ND_ASSIGN);
        Node* flag_var = create_node(ND_LVAR);
        flag_var->offset = (int)node->val;
        flag_init->left_child = flag_var;
        flag_init->right_child = rl_num_node(1, tok);
        Node* if_node = create_node(ND_IF);
        Node* flag_cond = create_node(ND_LVAR);
        flag_cond->offset = (int)node->val;
        if_node->cond = flag_cond;
        if_node->then = node->els;
        flag_init->next = setup_head;
        setup_tail->next = loop_stmt;
        loop_stmt->next = if_node;
        node->body = flag_init;
    } else {
        setup_tail->next = loop_stmt;
        node->body = setup_head;
    }
    // 本体と else 節は連鎖の中へ移したので元のフィールドから
    // 切り離す（借用・プロトコル経路と同じ不変条件）
    node->then = NULL;
    node->els = NULL;
}

// ---- `.bits` / `.submasks` 糖衣 ----
// ループ頭の反復対象が `int値.bits` / `int値.submasks` の形のときは、配列を
// 作らず、隠しスロットだけの while へ落とす（`.enum` や int / Range の
// 特殊化と同じく確保なし）。レシーバが int でなければ（利用者のクラスの
// メンバなど）従来どおりそのメンバを反復する。
//   bits:     m = mask
//             while m != 0 { 変数 = ctz(m); m = m & (m -% 1); 本体 }
//             立っている bit の位置を昇順に渡す
//   submasks: mk = mask; s = 0; fin = 0
//             while fin == 0 { 変数 = s;
//                              if s == mk { fin = 1 } else { s = (s -% mk) & mk }
//                              本体 }
//             サブマスクを昇順に（0 と mask 自身を含めて）渡す
// 次の状態へ進める文を本体の前へ置くので、`continue` は何もせず cond へ
// 戻れば足りる。巻き戻り演算（`-%`）を使うのは、負のマスクや INT_MIN でも
// debug のオーバーフロー検査に掛からないようにするため
enum { BITS_NONE = 0, BITS_BITS = 1, BITS_SUBMASKS = 2 };

static int strip_bits_sugar(Node* node, Type** iterable_out) {
    Node* init = node->init;
    int mode = BITS_NONE;
    if (init->kind == ND_MEMBER && init->len == 4 && !memcmp(init->name, "bits", 4)) {
        mode = BITS_BITS;
    } else if (init->kind == ND_MEMBER && init->len == 8 && !memcmp(init->name, "submasks", 8)) {
        mode = BITS_SUBMASKS;
    }
    if (mode == BITS_NONE) {
        return BITS_NONE;
    }
    Type* recv = check_node(init->left_child);
    if (recv->kind != TY_INT) {
        *iterable_out = check_member_typed(init, recv, NULL);
        return -1;
    }
    node->init = init->left_child;
    *iterable_out = recv;
    return mode;
}

// m（0 でない）の最下位 bit の位置。bsf だけの単項演算（OP_CTZNZ）
static Node* bits_ctz_call(int m_off, Token* tok) {
    Node* ctz = create_node(ND_UNARY);
    ctz->op.unop = OP_CTZNZ;
    ctz->left_child = rl_slot_node(m_off, &ty_int, tok);
    ctz->type = &ty_int;
    ctz->tok = tok;
    return ctz;
}

static void build_bits_loop(Node* node, int mode) {
    Token* tok = node->tok;
    int m_off = tc_temp_slot();
    tc_set_slot_type(layout_frame_slot_index(m_off), &ty_int);
    int s_off = 0;
    int fin_off = 0;
    if (mode == BITS_SUBMASKS) {
        s_off = tc_temp_slot();
        fin_off = tc_temp_slot();
        tc_set_slot_type(layout_frame_slot_index(s_off), &ty_int);
        tc_set_slot_type(layout_frame_slot_index(fin_off), &ty_int);
    }

    Node* setup_head = rl_assign_node(rl_slot_node(m_off, &ty_int, tok), node->init, tok);
    Node* setup_tail = setup_head;
    Node* up_var;
    Node* cond;
    int count_off = 0;
    if (mode == BITS_BITS) {
        // 周回数は高々 64。計算量の推定へ伝えるため、定数の隠しスロットを反復サイズとして置く
        count_off = tc_temp_slot();
        tc_set_slot_type(layout_frame_slot_index(count_off), &ty_int);
        setup_tail->next = rl_assign_node(rl_slot_node(count_off, &ty_int, tok), rl_num_node(64, tok), tok);
        setup_tail = setup_tail->next;
        up_var = rl_assign_node(rl_var_target(node->left_child, tok), bits_ctz_call(m_off, tok), tok);
        up_var->bind_real = true;
        up_var->next = rl_assign_node(rl_slot_node(m_off, &ty_int, tok),
            rl_bin_node(OP_BITAND, rl_slot_node(m_off, &ty_int, tok),
                rl_bin_node(OP_WSUB, rl_slot_node(m_off, &ty_int, tok), rl_num_node(1, tok), &ty_int, tok),
                &ty_int, tok), tok);
        cond = rl_bin_node(OP_NE, rl_slot_node(m_off, &ty_int, tok), rl_num_node(0, tok), bool_type(), tok);
    } else {
        setup_tail->next = rl_assign_node(rl_slot_node(s_off, &ty_int, tok), rl_num_node(0, tok), tok);
        setup_tail = setup_tail->next;
        setup_tail->next = rl_assign_node(rl_slot_node(fin_off, &ty_int, tok), rl_num_node(0, tok), tok);
        setup_tail = setup_tail->next;
        up_var = rl_assign_node(rl_var_target(node->left_child, tok), rl_slot_node(s_off, &ty_int, tok), tok);
        up_var->bind_real = true;
        Node* next_s = rl_assign_node(rl_slot_node(s_off, &ty_int, tok),
            rl_bin_node(OP_BITAND,
                rl_bin_node(OP_WSUB, rl_slot_node(s_off, &ty_int, tok), rl_slot_node(m_off, &ty_int, tok), &ty_int, tok),
                rl_slot_node(m_off, &ty_int, tok), &ty_int, tok), tok);
        up_var->next = rl_if_node(
            rl_bin_node(OP_EQ, rl_slot_node(s_off, &ty_int, tok), rl_slot_node(m_off, &ty_int, tok), bool_type(), tok),
            rl_block_node(rl_assign_node(rl_slot_node(fin_off, &ty_int, tok), rl_num_node(1, tok), tok), tok),
            rl_block_node(next_s, tok), tok);
        cond = rl_bin_node(OP_EQ, rl_slot_node(fin_off, &ty_int, tok), rl_num_node(0, tok), bool_type(), tok);
    }
    Node* advance = rl_block_node(up_var, tok);
    advance->next = node->then;
    Node* loop = create_node(ND_WHILE);
    loop->cond = cond;
    loop->then = rl_block_node(advance, tok);
    loop->tok = tok;
    loop->complexity_iter_off = count_off;
    if (mode == BITS_SUBMASKS) loop->complexity_submask_off = m_off;
    loop->input_rect_target = node->input_rect_target;
    loop->input_rect_cols = node->input_rect_cols;

    node->kind = ND_BLOCK;
    if (node->els) {
        // break しなかったときだけ else 節が動く（他の for と同じフラグ機構）
        Node* flag_init = create_node(ND_ASSIGN);
        Node* flag_var = create_node(ND_LVAR);
        flag_var->offset = (int)node->val;
        flag_init->left_child = flag_var;
        flag_init->right_child = rl_num_node(1, tok);
        Node* if_node = create_node(ND_IF);
        Node* flag_cond = create_node(ND_LVAR);
        flag_cond->offset = (int)node->val;
        if_node->cond = flag_cond;
        if_node->then = node->els;
        flag_init->next = setup_head;
        setup_tail->next = loop;
        loop->next = if_node;
        node->body = flag_init;
    } else {
        setup_tail->next = loop;
        node->body = setup_head;
    }
    node->then = NULL;
    node->els = NULL;
}

// ---- `.enum` 糖衣 ----
// ループ頭・内包表記の反復対象が `対象.enum` の形で、レシーバ型に
// 実在の `enum` メンバ（フィールド・メソッド）が無い場合だけ、
// 添字つき反復の糖衣として剥がす。要素は `(添字, 要素)` の
// タプルで、添字は0始まり。実在のメンバがある場合は従来どおり
// そのメンバの値を反復する（利用者定義の `enum` を奪わない）
// 戻り値が真なら糖衣で、node->init はレシーバへ差し替え済み。
// 偽なら反復対象は通常どおり検査済みで、どちらの場合も
// *iterable_out に反復対象の型が入る（レシーバを二重に検査しない）
static bool strip_enum_sugar(Node* node, Type** iterable_out) {
    Node* init = node->init;
    if (init->kind != ND_MEMBER || init->len != 4
            || memcmp(init->name, "enum", 4)) {
        *iterable_out = check_node(init);
        return false;
    }
    Type* recv = check_node(init->left_child);
    Class* klass = recv->kind == TY_UNKNOWN ? NULL : class_of(recv);
    bool has_member = false;
    if (klass) {
        for (Field* f = klass->fields; f; f = f->next) {
            if (f->len == 4 && !memcmp(f->name, "enum", 4)) {
                has_member = true;
                break;
            }
        }
        for (Function* fn = fn_index_bucket("enum", 4); fn && !has_member; fn = fn->name_next) {
            if (fn->klass == klass && fn->len == 4
                    && !memcmp(fn->name, "enum", 4)) {
                has_member = true;
            }
        }
    }
    if (recv->kind == TY_UNKNOWN || has_member) {
        *iterable_out = check_member_typed(init, recv, NULL);
        return false;
    }
    node->init = init->left_child;
    *iterable_out = recv;
    return true;
}

// 添字カウンタを1進める文（型つきで合成する。本体の検査を通る
// 経路でも、通らない経路でもそのまま生成できる形）
static Node* enum_counter_incr(int counter_off, Token* tok) {
    Node* add = create_node(ND_BINOP);
    add->op.binop = OP_ADD;
    add->left_child = tc_slot_node(counter_off, &ty_int, tok);
    Node* one = create_node(ND_NUM);
    one->val = 1;
    one->tok = tok;
    one->type = &ty_int;
    add->right_child = one;
    add->type = &ty_int;
    add->tok = tok;
    return tc_slot_assign(counter_off, add, &ty_int, tok);
}

// 分解形の `.enum`: 合成済みの分解代入文を「添字と要素」への
// 束縛へ書き換える（対象の1つ目が添字、2つ目が要素。2つ目は
// グループでもよく、その場合は要素がさらに分解される）
static void enum_rewrite_unpack(Node* node, int counter_off) {
    Node* unpack = node->unpack_stmt;
    Node* targets = unpack->body;
    if (targets && !targets->next && targets->kind == ND_TGROUP) {
        targets = targets->body;
    }
    int nt = 0;
    for (Node* t = targets; t; t = t->next) {
        nt++;
    }
    if (nt != 2) {
        error_node(node, "`.enum`の要素は`(添字, 要素)`の2個組なので、代入先は2個必要です（%d個あります）", nt);
        return;
    }
    unpack->body = targets;
    Node* counter_read = tc_slot_node(counter_off, &ty_int, node->tok);
    Node* hidden_read = create_node(ND_LVAR);
    hidden_read->offset = node->left_child->offset;
    hidden_read->tok = node->tok;
    counter_read->next = hidden_read;
    unpack->args = counter_read;
    unpack->array_len = 2;
}

// 単独変数形の `.enum`（`x @ a.enum:`）: 要素は隠し変数で受け、
// 本体の先頭で `x = (添字, 要素)` と束縛する。隠し変数を
// left_child に据えることで、借用・文字列・範囲・プロトコルの
// 各特殊化は従来どおり隠し変数を相手に働く
static void enum_rewrite_single(Node* node, int counter_off) {
    Node* leaf = node->left_child;
    int hidden_off = tc_temp_slot();
    Node* hidden = create_node(ND_LVAR);
    hidden->offset = hidden_off;
    hidden->tok = node->tok;
    node->left_child = hidden;
    ScopeVar* sv = calloc(1, sizeof(ScopeVar));
    sv->offset = hidden_off;
    sv->next = node->scope_vars;
    node->scope_vars = sv;
    Node* tuple = create_node(ND_TUPLE);
    tuple->tok = node->tok;
    Node* counter_read = tc_slot_node(counter_off, &ty_int, node->tok);
    Node* hidden_read = create_node(ND_LVAR);
    hidden_read->offset = hidden_off;
    hidden_read->tok = node->tok;
    counter_read->next = hidden_read;
    tuple->args = counter_read;
    tuple->array_len = 2;
    Node* assign = create_node(ND_ASSIGN);
    assign->left_child = leaf;
    assign->right_child = tuple;
    assign->tok = node->tok;
    Node* incr = enum_counter_incr(counter_off, node->tok);
    assign->next = incr;
    incr->next = node->then;
    Node* wrap = create_node(ND_BLOCK);
    wrap->tok = node->tok;
    wrap->body = assign;
    node->then = wrap;
}

// ループ分解（`.enum` でない形）の要素型の事前検査。分解代入の
// 機構に任せると、分解できない要素型では「代入先と値の個数が
// 一致しません」という読みにくいエラーになるため、ここで
// 要素型を名指しする。個数の不一致は分解代入側のエラーが
// そのまま正確なので触らない
static void validate_loop_unpack(Node* node, Type* elem) {
    if (!node->unpack_stmt || node->unpack_stmt->array_len != 1) {
        return;
    }
    if (!elem || elem->kind == TY_UNKNOWN || elem->kind == TY_TUPLE
            || elem->kind == TY_ARRAY
            || pos_dim(elem) > 0) {
        return;
    }
    error_node(node, "型`%s`の要素は分解できません（分解できるのは`Pos2` / `Pos3`、タプルと配列だけです）", type_text(elem));
}

static Type* check_for_rest(Node* node, Type* iterable, int bits_mode) {
    // プロトコル検査。壊れている場合は protocol_ok を倒し、while への
    // 書き換えはしない。ただしループ変数の型記録と本体の検査は続け、
    // 本体側の独立したエラーを拾う（要素型は不明として扱う）
    Class* klass = NULL;
    Class* iklass = NULL;
    Function* iter_fn = NULL;
    Function* has_next_fn = NULL;
    Function* next_fn = NULL;
    Function* set_current_fn = NULL;
    Type* elem = &ty_unknown;
    bool protocol_ok = check_iter_protocol(node, iterable, &klass, &iklass,
            &iter_fn, &has_next_fn, &next_fn, &set_current_fn, &elem);
    if (protocol_ok) {
        validate_loop_unpack(node, elem);
    }

    // 文字列ループの書き戻しは反復対象の場所へ届く。場所の動的部分は
    // ここで一時スロットへ退避する。差し込む文（pre_stmts）は ND_BLOCK 化の
    // 際に get_iter の前へつなぐ
    // 既知の制限: 反復対象が外側の借用ループ（配列）のループ変数
    // そのものの場合、書き戻しはその変数のスロットへ入るが、外側の
    // 書き戻しの要否は本体の検査前に決まるため、外側の配列へは
    // 伝わらない
    Node* str_place = NULL;
    Node* pre_stmts = NULL;
    if (protocol_ok && set_current_fn && is_str_type(iterable)
            && (node->left_child->kind == ND_LVAR || node->left_child->kind == ND_GVAR)
            && (find_var_assign(node->then, node->left_child)
                || loop_unpack_leaf_assign(node))) {
        reject_unmarked_write(current_fn, node->init, node);
        pre_stmts = stage_str_iteration(node, &str_place);
    }

    Node* get_iter = create_node(ND_ASSIGN);
    get_iter->left_child = iter_slot_node(node);
    get_iter->right_child = make_mcall(node->init, klass, iter_fn, "__iter__", 8);

    Node* set_var = create_node(ND_ASSIGN);
    set_var->left_child = node->left_child;
    set_var->right_child = make_mcall(iter_slot_node(node), iklass, next_fn, "__next__", 8);
    set_var->right_child->type = elem;
    set_var->type = elem;
    set_var->next = node->then;
    // スナップショット経路の要素束縛は、イテレータから渡された複製を
    // ループ変数が所有する本物の束縛（借用モードでは
    // このノード自体が使われない）
    set_var->bind_real = true;

    Node* loop_body = create_node(ND_BLOCK);
    loop_body->body = set_var;

    Node* loop = create_node(ND_WHILE);
    loop->cond = make_mcall(iter_slot_node(node), iklass, has_next_fn, "__has_next__", 12);
    loop->then = loop_body;

    Node* var = node->left_child;
    if (var->kind == ND_LVAR) {
        Type* recorded = tc_slot_type(layout_frame_slot_index(var->offset));
        check_assign_type(var, recorded, elem);
        if (!recorded && elem->kind != TY_UNKNOWN) {
            tc_set_slot_type(layout_frame_slot_index(var->offset), elem);
        }
        var->type = tc_slot_type(layout_frame_slot_index(var->offset));
    } else if (var->kind == ND_GVAR) {
        Type* recorded = find_global_type(var);
        check_assign_type(var, recorded, elem);
        if (recorded->kind == TY_UNKNOWN) {
            record_global_type(var, elem);
        }
        var->type = find_global_type(var);
    }
    // 配列ループの特殊化（借用モードを全ての
    // 根へ拡張）: 対象が静的に配列なら、プロトコル経由ではなく、
    // 捕捉した配列を添え字で反復する
    //   arr = 対象; idx = 0;
    //   while (idx < arr.len) { var = arr[idx]; idx = idx + 1; 本体 }
    // ループ変数への代入はプロトコル経路の書き戻しと同じ出口（本体の末尾と、この
    // ループ宛の break / continue の直前）で arr[idx - 1] へ書き戻す。
    // 要素の束縛はコピーしないので、要素が配列なら要素経由の書き換え
    // （row[0] = 9 など）も捕捉した配列へ届く。
        // 長さの扱いは捕捉の形で変える: 元の配列を
        // 捕捉する形（借用形）は arr.len を毎周読む（本体が
    // 対象へ append して容量に余りがあれば反復が伸びる。test_array
    // の t054 がこの意味論を固定している）。複製を捕捉する形は、
    // プロトコル経路のスナップショットと同じく長さが変わりようが
    // ないため、開始時点の長さを隠しスロットへ固定する
    // 対象の捕捉の仕方で2形ある:
    //   - 実在の場所（借用可能な根）で読み取り専用借用でもない場合:
    //     元の配列そのものを捕捉する（借用モード）
    //   - それ以外（一時値・捕捉変数・デリファレンス・プロパティ・
    //     読み取り専用借用の根）: プロトコル経路のスナップショット
    //     と同じく、開始時点の複製を隠しスロットへ捕捉し、その要素
    //     を借用する。書き換えは複製へ届いてループ内では観測できる
    //     が、複製そのものは外から見えないため元の対象へは伝播しな
    //     い（読み取り専用借用の根を借用モードから外している
    //     理由＝呼び出し側の配列へ書き換えが届くことも、複製を
    //     介するので起きない）
    bool borrow = protocol_ok && iterable->kind == TY_ARRAY;
    if (borrow) {
        bool capture_copy = !(is_borrowable_place(node->init)
                && place_borrow_kind(node->init) != BORROW_RO);
        // 複製形で長さを固定するための隠しスロット（
        // tc_temp_slot を使う）。借用形では使わない（割り当てると
        // フレームの形が従来と変わってしまう）
        int len_off = capture_copy ? tc_temp_slot() : 0;
        if (capture_copy) {
            tc_set_slot_type(layout_frame_slot_index(len_off), &ty_int);
        }
        // Drop: ループ変数は要素の借用であり所有でない
        // ことを記録する（ドロップと return の所有移転から外すため）
        if (var->kind == ND_LVAR) {
            mark_borrow_local(current_fn, var->offset);
            if (!capture_copy && is_frozen_source(current_fn, node->init)) {
                mark_slot(&current_fn->frozen_slots, var->offset);
            }
        } else if (var->kind == ND_GVAR) {
            mark_borrow_global(var->name, var->len);
        }
        record_borrow_source(current_fn, var, node->init);
        record_borrow_slot_source(current_fn, node->offset, node->init);
        // 書き戻し文が check_node（本体）で check_assign を通るとき、
        // 左辺の添え字が配列として解決できるよう、借用スロットの型を
        // 先に記録しておく
        tc_set_slot_type(layout_frame_slot_index(node->offset), iterable);
        tc_set_slot_type(layout_frame_slot_index(node->idx_offset), &ty_int);
        // ループ変数への代入は要素へ書き戻すので、書き換えられない配列では止める
        Node* writeback = node->unpack_stmt ? loop_unpack_leaf_assign(node)
            : find_var_assign(node->then, var);
        if (writeback && is_frozen_source(current_fn, node->init)) {
            report_frozen_writeback(writeback, node->init);
        }
        // 伸長（append）などでループ変数が付け替わる文は、直後に参照を
        // 要素へ戻す。複製の反復と書き換えられない配列には付けない
        bool rebind_wb = !capture_copy && !is_frozen_source(current_fn, node->init);
        if (rebind_wb) {
            Node* single = loop_unpack_elem_target(node);
            if (!node->unpack_stmt) {
                mark_loop_iadd(node->then, var, elem, node->init);
            } else if (single && single->kind != ND_TGROUP) {
                mark_loop_iadd(loop_unpack_user_body(node), single, elem, node->init);
            }
        }
        if (node->unpack_stmt) {
            // ループ分解の葉への代入は、再構成した要素の書き戻しで
            // 戻す
            LoopUnpackWb wb;
            bool value_rebound = rebind_wb && attach_unpack_ref_stores(node, elem);
            if (loop_unpack_wb_prepare(&wb, node, elem, value_rebound)) {
                wrap_loop_exits_maker(node->then,
                        make_loop_unpack_wb_array, &wb, 0, NULL);
                append_loop_body_tail(node,
                        make_loop_unpack_wb_array(&wb));
                free(wb.pos);
            }
        } else if (var->kind == ND_LVAR || var->kind == ND_GVAR) {
            if (rebind_wb) {
                attach_var_writeback(node, node->then, elem);
            }
            Node* assign = find_var_assign(node->then, var);
            if (assign) {
                wrap_loop_exits_borrow(node->then, node, elem, 0, NULL);
                Node* tail = node->then;
                while (tail->next) {
                    tail = tail->next;
                }
                tail->next = make_borrow_writeback(node, elem);
            }
        }
        if (node->els) {
            rewrite_breaks_stmt(node->then, (int)node->val, 0);
        }
        tc_loop_depth++;
        check_node(node->then);
        tc_loop_depth--;
        if (node->els) {
            check_node(node->els);
        }
        node->kind = ND_BLOCK;
        if (capture_copy) {
            drop_snapshot_slot(node, node->offset, iterable);
        }
        Node* arr_assign = create_node(ND_ASSIGN);
        arr_assign->left_child = borrow_slot_node(node, node->offset);
        // 複製を捕捉する形では、束縛の原則どおり bind_copy で包む
        // （フレッシュな式なら包まれず、その値そのものがスナップ
        // ショットになる。所有はループの隠しスロットへ移るため、
        // プロトコル経路の複製と観測できる差は無い）
        arr_assign->right_child = capture_copy
            ? bind_copy(node->init, iterable) : node->init;
        if (!capture_copy) {
            arr_assign->transfer_kind = TRANSFER_BORROW;
        }
        arr_assign->tok = node->tok;
        Node* len_assign = NULL;
        if (capture_copy) {
            len_assign = create_node(ND_ASSIGN);
            len_assign->left_child = borrow_slot_node(node, len_off);
            Node* len_head = create_node(ND_LEN);
            len_head->left_child = borrow_slot_node(node, node->offset);
            len_head->tok = node->tok;
            len_assign->right_child = len_head;
            len_assign->tok = node->tok;
        }
        Node* idx_assign = create_node(ND_ASSIGN);
        idx_assign->left_child = borrow_slot_node(node, node->idx_offset);
        Node* zero = create_node(ND_NUM);
        zero->val = 0;
        idx_assign->right_child = zero;
        idx_assign->tok = node->tok;
        Node* set_var = create_node(ND_ASSIGN);
        set_var->left_child = node->left_child;
        Node* elem_read = create_node(ND_INDEX);
        elem_read->left_child = borrow_slot_node(node, node->offset);
        elem_read->right_child = borrow_slot_node(node, node->idx_offset);
        // 特殊化ループの要素読み: 添え字は 0 から長さ未満までを
        // 数える内部変数のため範囲確認は混ぜない
        elem_read->idx_trusted = true;
        elem_read->tok = node->tok;
        elem_read->type = elem;
        // 分解の元になる隠し変数は名前がなく、借りるだけ（葉が自分の共有を持つ）
        set_var->right_child = is_str_type(elem) && var->name ? bind_copy(elem_read, elem) : elem_read;
        set_var->no_bind_copy = !var->name;
        set_var->type = elem;
        set_var->tok = node->tok;
        Node* incr = create_node(ND_ASSIGN);
        incr->left_child = borrow_slot_node(node, node->idx_offset);
        Node* add = create_node(ND_BINOP);
        add->op.binop = OP_ADD;
        add->left_child = borrow_slot_node(node, node->idx_offset);
        Node* one = create_node(ND_NUM);
        one->val = 1;
        add->right_child = one;
        add->tok = node->tok;
        incr->right_child = add;
        incr->tok = node->tok;
        Node* loop_body = create_node(ND_BLOCK);
        loop_body->body = set_var;
        set_var->next = incr;
        incr->next = node->then;
        Node* cond = create_node(ND_BINOP);
        cond->op.binop = OP_LT;
        cond->left_child = borrow_slot_node(node, node->idx_offset);
        if (capture_copy) {
            // 複製形: 開始時点の長さ（隠しスロット）で固定
            cond->right_child = borrow_slot_node(node, len_off);
        } else {
            // 借用形: 捕捉したブロックの
            // 長さを毎周読む
            Node* len_node = create_node(ND_LEN);
            len_node->left_child = borrow_slot_node(node, node->offset);
            len_node->tok = node->tok;
            cond->right_child = len_node;
        }
        cond->tok = node->tok;
        Node* loop = create_node(ND_WHILE);
        loop->cond = cond;
        loop->then = loop_body;
        loop->tok = node->tok;
        loop->complexity_iter_off = node->offset;
        loop->complexity_array_loop = true;
        loop->complexity_live_length = !capture_copy;
        if (!capture_copy) {
            node->iteration_loop = loop;
        }
        if (!capture_copy && (node->init->kind == ND_LVAR || node->init->kind == ND_GVAR)) {
            loop->proof_array_source = node->init;
        }
        if (node->els) {
            // break しなかったときだけ else 節が動く（プロトコル経路
            // と同じフラグ機構）
            Node* flag_init = create_node(ND_ASSIGN);
            Node* flag_var = create_node(ND_LVAR);
            flag_var->offset = (int)node->val;
            flag_init->left_child = flag_var;
            Node* flag_one = create_node(ND_NUM);
            flag_one->val = 1;
            flag_init->right_child = flag_one;
            Node* if_node = create_node(ND_IF);
            Node* flag_cond = create_node(ND_LVAR);
            flag_cond->offset = (int)node->val;
            if_node->cond = flag_cond;
            if_node->then = node->els;
            node->body = flag_init;
            flag_init->next = arr_assign;
            arr_assign->next = capture_copy ? len_assign : idx_assign;
            if (capture_copy) {
                len_assign->next = idx_assign;
            }
            idx_assign->next = loop;
            loop->next = if_node;
        } else {
            node->body = arr_assign;
            arr_assign->next = capture_copy ? len_assign : idx_assign;
            if (capture_copy) {
                len_assign->next = idx_assign;
            }
            idx_assign->next = loop;
        }
        // 本体と else 節は書き換え後の連鎖の中へ移したので、元の
        // フィールドからは切り離す。残すと後段の全フィールド走査
        // （汚染・注釈・到達可能性）が同じ部分木を二重に辿り、
        // 入れ子の深さに対して指数時間になる
        node->then = NULL;
        node->els = NULL;
        return &ty_unknown;
    }
    // 文字列ループの特殊化: 対象が静的に str なら、
    // StrIter の生成と毎周の __has_next__ / __next__ 呼び出しでは
    // なく、捕捉した文字列の _chars を添え字で反復する
    //   __ensure_char_strs();
    //   s = 対象; chars = s._chars; len = chars.len; idx = 0;
    //   while (idx < len) { var = __char_strs[chars[idx]]; idx = idx + 1; 本体 }
    // 要素の読みは str.__getitem__ の本体そのまま（共有キャッシュ
    // 経由の1文字 str。コピーなし）。長さは開始時点で固定する
    // （StrIter.__has_next__ は対象の len を毎周読むが、文字列の
    // 長さを本体から変える手段は _chars の直接操作しかなく、それ
    // は「触った場合の意味は保証しない」対象）。
    // ループ変数への代入の書き戻しはプロトコル経路と同じ出口（本体の
    // 末尾と break / continue の直前。return では戻さない）で、
    // __set_current__ の意味論を chars への直接書き込みで実現する
    // （make_str_writeback）。書き戻しがある場合の共有ガード
    //は前段で適用済みで、pre_stmts と付け替え済みの
    // init をそのまま使う。部品（prelude の __ensure_char_strs /
    // __char_strs / _chars フィールド）が揃わない場合は特殊化
    // せず、従来のプロトコル経路へ落とす
    if (protocol_ok && is_str_type(iterable)) {
        Function* ensure_fn = find_callable(NULL, "__ensure_char_strs", 18);
        Node probe;
        memset(&probe, 0, sizeof(probe));
        probe.name = "__char_strs";
        probe.len = 11;
        Type* cache_type = find_global_type(&probe);
        Field* chars_field = NULL;
        for (Field* f = klass->fields; f; f = f->next) {
            if (f->len == 6 && !memcmp(f->name, "_chars", 6)) {
                chars_field = f;
                break;
            }
        }
        if (ensure_fn && cache_type && cache_type->kind == TY_ARRAY
                && chars_field) {
            int str_off = node->offset;
            // ループが持つ共有は、ブロックを抜けるときに手放す
            drop_snapshot_slot(node, str_off, iterable);
            int chars_off = tc_temp_slot();
            int len_off = tc_temp_slot();
            // 書き戻し文が check_node（本体）を通るときにスロットの
            // 型が引けるよう、先に記録しておく（借用モードと同じ）
            tc_set_slot_type(layout_frame_slot_index(str_off), iterable);
            tc_set_slot_type(layout_frame_slot_index(node->idx_offset), &ty_int);
            tc_set_slot_type(layout_frame_slot_index(chars_off), chars_field->type);
            tc_set_slot_type(layout_frame_slot_index(len_off), &ty_int);
            if (node->unpack_stmt) {
                // `.enum` 分解形の要素の葉への代入は、単独形と同じ
                // 文字の書き戻しで戻す。要素の葉が
                // グループや `_` の形は分解自体がエラーになるため
                // ここでは扱わない
                Node* leaf = loop_unpack_elem_target(node);
                if (leaf && leaf->kind != ND_TGROUP
                        && !is_discard_target(leaf)
                        && find_var_assign(loop_unpack_user_body(node), leaf)) {
                    StrWb wb = { node, chars_off, leaf, str_place };
                    wrap_loop_exits_maker(node->then, make_str_wb, &wb,
                            0, NULL);
                    append_loop_body_tail(node,
                            make_str_writeback(node, chars_off, leaf, str_place));
                }
            } else if (var->kind == ND_LVAR || var->kind == ND_GVAR) {
                Node* assign = find_var_assign(node->then, var);
                if (assign) {
                    wrap_loop_exits_str(node->then, node, chars_off, str_place, 0, NULL);
                    Node* tail = node->then;
                    while (tail->next) {
                        tail = tail->next;
                    }
                    tail->next = make_str_writeback(node, chars_off, var, str_place);
                }
            }
            if (node->els) {
                rewrite_breaks_stmt(node->then, (int)node->val, 0);
            }
            tc_loop_depth++;
            check_node(node->then);
            tc_loop_depth--;
            if (node->els) {
                check_node(node->els);
            }
            node->kind = ND_BLOCK;
            Node* ensure_call = create_node(ND_FUNCALL);
            ensure_call->name = "__ensure_char_strs";
            ensure_call->len = 18;
            ensure_call->func = ensure_fn;
            ensure_call->type = ensure_fn->return_type
                ? ensure_fn->return_type : &ty_unknown;
            ensure_call->tok = node->tok;
            Node* str_assign = create_node(ND_ASSIGN);
            str_assign->left_child = rl_slot_node(str_off, iterable, node->tok);
            // ループの間は対象を共有して持つ。本体が対象を書き換えても、
            // 反復は開始時点の文字を読み続ける
            str_assign->right_child = bind_copy(node->init, iterable);
            str_assign->tok = node->tok;
            Node* chars_assign = create_node(ND_ASSIGN);
            chars_assign->left_child = rl_slot_node(chars_off,
                chars_field->type, node->tok);
            chars_assign->right_child = rl_field_node(str_off, iterable,
                klass, "_chars", node->tok);
            chars_assign->tok = node->tok;
            Node* slen_assign = create_node(ND_ASSIGN);
            slen_assign->left_child = rl_slot_node(len_off, &ty_int, node->tok);
            Node* slen_node = create_node(ND_LEN);
            slen_node->left_child = rl_slot_node(chars_off,
                chars_field->type, node->tok);
            slen_node->tok = node->tok;
            slen_assign->right_child = slen_node;
            slen_assign->tok = node->tok;
            Node* sidx_assign = create_node(ND_ASSIGN);
            sidx_assign->left_child = rl_slot_node(node->idx_offset,
                &ty_int, node->tok);
            Node* szero = create_node(ND_NUM);
            szero->val = 0;
            sidx_assign->right_child = szero;
            sidx_assign->tok = node->tok;
            Node* set_var = create_node(ND_ASSIGN);
            set_var->left_child = rl_var_target(node->left_child, node->tok);
            Node* byte_read = create_node(ND_INDEX);
            byte_read->left_child = rl_slot_node(chars_off,
                chars_field->type, node->tok);
            byte_read->right_child = rl_slot_node(node->idx_offset,
                &ty_int, node->tok);
            // str 特殊化ループの文字読み: 添え字は 0 から長さ未満
            // までを数える内部変数のため範囲確認は混ぜない
            //
            byte_read->idx_trusted = true;
            byte_read->type = &ty_int;
            byte_read->tok = node->tok;
            Node* cache_read = create_node(ND_GVAR);
            cache_read->name = "__char_strs";
            cache_read->len = 11;
            cache_read->type = cache_type;
            cache_read->tok = node->tok;
            Node* elem_read = create_node(ND_INDEX);
            elem_read->left_child = cache_read;
            elem_read->right_child = byte_read;
            // 1文字キャッシュの読み: 添え字は文字コード（0〜255）
            // でキャッシュの長さ 256 の範囲内のため範囲確認は
            // 混ぜない
            elem_read->idx_trusted = true;
            elem_read->type = iterable;
            elem_read->tok = node->tok;
            set_var->right_child = elem_read;
            set_var->tok = node->tok;
            Node* sincr = create_node(ND_ASSIGN);
            sincr->left_child = rl_slot_node(node->idx_offset,
                &ty_int, node->tok);
            Node* sadd = create_node(ND_BINOP);
            sadd->op.binop = OP_ADD;
            sadd->left_child = rl_slot_node(node->idx_offset,
                &ty_int, node->tok);
            Node* sone = create_node(ND_NUM);
            sone->val = 1;
            sadd->right_child = sone;
            sadd->tok = node->tok;
            sincr->right_child = sadd;
            sincr->tok = node->tok;
            Node* sloop_body = create_node(ND_BLOCK);
            sloop_body->body = set_var;
            set_var->next = sincr;
            sincr->next = node->then;
            Node* scond = create_node(ND_BINOP);
            scond->op.binop = OP_LT;
            scond->left_child = rl_slot_node(node->idx_offset,
                &ty_int, node->tok);
            scond->right_child = rl_slot_node(len_off, &ty_int, node->tok);
            scond->tok = node->tok;
            Node* sloop = create_node(ND_WHILE);
            sloop->cond = scond;
            sloop->then = sloop_body;
            sloop->tok = node->tok;
            sloop->proof_string_scan_body = node->then;
            sloop->rl_hi = (AffForm){.n = 1,
                .atoms = {{.kind = AFF_VAR, .off = len_off}}, .coeff = {1}};
            Node* chain_head = ensure_call;
            ensure_call->next = str_assign;
            str_assign->next = chars_assign;
            chars_assign->next = slen_assign;
            slen_assign->next = sidx_assign;
            sidx_assign->next = sloop;
            if (node->els) {
                Node* flag_init = create_node(ND_ASSIGN);
                Node* flag_var = create_node(ND_LVAR);
                flag_var->offset = (int)node->val;
                flag_init->left_child = flag_var;
                Node* flag_one = create_node(ND_NUM);
                flag_one->val = 1;
                flag_init->right_child = flag_one;
                Node* if_node = create_node(ND_IF);
                Node* flag_cond = create_node(ND_LVAR);
                flag_cond->offset = (int)node->val;
                if_node->cond = flag_cond;
                if_node->then = node->els;
                flag_init->next = chain_head;
                sloop->next = if_node;
                chain_head = flag_init;
            }
            if (pre_stmts) {
                Node* tail = pre_stmts;
                while (tail->next) {
                    tail = tail->next;
                }
                tail->next = chain_head;
                node->body = pre_stmts;
            } else {
                node->body = chain_head;
            }
            // 配列ブランチと同じく、本体と else 節は連鎖の中へ
            // 移したので元のフィールドから切り離す
            node->then = NULL;
            node->els = NULL;
            return &ty_unknown;
        }
    }
    // ループ変数への代入があれば、その結果を現在の要素へ書き戻す。
    // 書き戻しはイテレータの任意メソッド __set_current__ で行い、本体の末尾と、
    // このループ宛の break / continue の直前に呼び出しを差し込む。
    // ponytail: return で抜ける場合は書き戻さない（要素はもう使われない）
    if (protocol_ok && node->unpack_stmt) {
        // ループ分解の葉への代入: 単独形と同じく、
        // __set_current__ が無ければエラー、あれば再構成した要素を
        // 隠し要素変数へ入れてから書き戻す
        Node* assign = loop_unpack_leaf_assign(node);
        // 伸長などで葉が付け替わる形は、書き戻せる型なら代入と同じに扱う
        bool rebound = false;
        if (set_current_fn) {
            Node* single = loop_unpack_elem_target(node);
            Node** leaves = NULL;
            int nleaves = 0;
            int leaves_cap = 0;
            collect_loop_target_leaves(single ? single : node->unpack_stmt->body,
                    &leaves, &nleaves, &leaves_cap);
            for (int i = 0; i < nleaves; i++) {
                rebound |= !is_discard_target(leaves[i])
                    && walk_rebinds(loop_unpack_user_body(node), leaves[i], NULL, NULL, NULL);
            }
            free(leaves);
        }
        if (assign && !set_current_fn) {
            error_node(assign, "`%s`型の反復ではループ変数への代入は要素に書き戻されないため、代入できません", type_text(iterable));
        } else if (assign || rebound) {
            tc_set_slot_type(layout_frame_slot_index(node->offset), iter_fn->return_type);
            LoopUnpackWb wb;
            if (loop_unpack_wb_prepare(&wb, node, elem, rebound)) {
                wb.iklass = iklass;
                wb.set_current_fn = set_current_fn;
                wrap_loop_exits_maker(node->then,
                        make_loop_unpack_wb_protocol, &wb, 0, NULL);
                append_loop_body_tail(node,
                        make_loop_unpack_wb_protocol(&wb));
                free(wb.pos);
            }
        }
    } else if (protocol_ok && (var->kind == ND_LVAR || var->kind == ND_GVAR)) {
        Node* assign = find_var_assign(node->then, var);
        if (assign && !set_current_fn) {
            error_node(assign, "`%s`型の反復ではループ変数への代入は要素に書き戻されないため、代入できません", type_text(iterable));
        } else if (assign || (set_current_fn && walk_rebinds(node->then, var, elem, NULL, NULL))) {
            tc_set_slot_type(layout_frame_slot_index(node->offset), iter_fn->return_type);
            wrap_loop_exits(node->then, node, iklass, set_current_fn, 0, NULL);
            Node* tail = node->then;
            while (tail->next) {
                tail = tail->next;
            }
            tail->next = make_set_current_call(node, iklass, set_current_fn);
        }
    }
    if (node->els) {
        rewrite_breaks_stmt(node->then, (int)node->val, 0);
    }
    tc_loop_depth++;
    check_node(node->then);
    tc_loop_depth--;
    if (node->els) {
        check_node(node->els);
    }

    if (!protocol_ok) {
        // プロトコルが壊れている場合は while への書き換えをしない
        // （診断があるので codegen は走らない）
        return &ty_unknown;
    }
    // 範囲ループの特殊化: 反復対象が静的に int / Range
    // なら、RangeIter の生成と毎周のメソッド呼び出しではなく、
    // カウンタだけのループへ落とす。ループ変数への代入の検査は
    // 上の書き戻し検査で済んでいる（RangeIter には __set_current__
    // が無いため、対象の形では書き戻しの差し込みは起きない）
    if (bits_mode != BITS_NONE) {
        build_bits_loop(node, bits_mode);
        return &ty_unknown;
    }
    if (iterable->kind == TY_INT
            || (iterable->kind == TY_CLASS && class_has_lang(klass, "range"))) {
        build_range_loop(node, iterable, klass);
        return &ty_unknown;
    }
    node->kind = ND_BLOCK;
    // 内包表記と同じく、prelude の __iter__ が返したイテレータはこの文だけが
    // 所有するので、抜けるとき（break / return を含む）にフィールドごと解放する
    if (iter_fn->from_prelude) {
        drop_snapshot_slot(node, (int)node->offset, iter_fn->return_type);
    }
    // 分解・`.enum` の隠し要素変数は無名で、付け替えや終了時の解放の
    // 対象にならないため、周回の終わりに解放する
    if (!var->name && iter_elem_owned(next_fn, elem)) {
        drop_snapshot_slot(loop_body, var->offset, elem);
    }
    Node* chain_head;
    if (node->els) {
        // break しなかったときだけ else 節が動くよう、フラグつきでつなぐ
        Node* flag_init = create_node(ND_ASSIGN);
        Node* flag_var = create_node(ND_LVAR);
        flag_var->offset = (int)node->val;
        flag_init->left_child = flag_var;
        Node* one = create_node(ND_NUM);
        one->val = 1;
        flag_init->right_child = one;
        Node* if_node = create_node(ND_IF);
        Node* cond = create_node(ND_LVAR);
        cond->offset = (int)node->val;
        if_node->cond = cond;
        if_node->then = node->els;
        flag_init->next = get_iter;
        get_iter->next = loop;
        loop->next = if_node;
        chain_head = flag_init;
    } else {
        get_iter->next = loop;
        chain_head = get_iter;
    }
    if (pre_stmts) {
        // 書き戻しガードの差し込み文（場所の退避と複製への付け
        // 替え）は、イテレータ取得より前に1回だけ実行する
        Node* tail = pre_stmts;
        while (tail->next) {
            tail = tail->next;
        }
        tail->next = chain_head;
        node->body = pre_stmts;
    } else {
        node->body = chain_head;
    }
    // 借用経路と同じく、本体と else 節は連鎖の中へ移したので元の
    // フィールドからは切り離す（二重辿りによる指数時間を避ける）
    node->then = NULL;
    node->els = NULL;
    return &ty_unknown;
}

// zip はループの頭でだけ使う糖衣。捕捉と束縛は対象ごとに行い、
// 添え字とループ出口は全対象で一つにする。
typedef struct ZipWriteback {
    Node lane;
    Type* elem;
    int chars_off;
    Node* place;
    struct ZipWriteback* next;
} ZipWriteback;

static Node* make_zip_writeback(void* ctx) {
    Node head = {0};
    Node* tail = &head;
    for (ZipWriteback* w = ctx; w; w = w->next) {
        tail->next = w->chars_off
            ? make_str_writeback(&w->lane, w->chars_off, w->lane.left_child, w->place)
            : make_borrow_writeback(&w->lane, w->elem);
        tail = tail->next;
    }
    return head.next;
}

static Node* iteration_index(Node* array, Node* index, Type* elem, Token* tok) {
    Node* read = create_node(ND_INDEX);
    read->left_child = array;
    read->right_child = index;
    read->type = elem;
    read->tok = tok;
    read->idx_trusted = true;
    return read;
}

static bool is_zip_header(Node* init) {
    return init->kind == ND_FUNCALL && init->len == 3
        && !memcmp(init->name, "zip", 3) && !init->ctor_targ_count;
}

static Type* check_zip_for(Node* node) {
    Node* sources = node->init->args;
    Node* targets = node->unpack_stmt ? node->unpack_stmt->body : NULL;
    int count = count_targets(sources);
    if (count < 2 || count_targets(targets) != count) {
        error_node(node, "zipには2個以上の反復対象と、同じ個数のループ変数が必要です");
        return &ty_unknown;
    }
    for (Node* target = targets; target; target = target->next) {
        if (target->kind != ND_LVAR) {
            error_node(target, "zipの代入先はループ変数または `_` にしてください");
            return &ty_unknown;
        }
    }

    Token* tok = node->tok;
    int idx_off = node->idx_offset;
    Node* user_body = node->unpack_stmt->next;
    Node* checked_body = rl_block_node(user_body, tok);
    Node setup = {0};
    Node bindings = {0};
    Node* setup_tail = &setup;
    Node* bind_tail = &bindings;
    Node* cond = NULL;
    ZipWriteback* writebacks = calloc(count, sizeof(ZipWriteback));
    ZipWriteback* first_wb = NULL;
    ZipWriteback** next_wb = &first_wb;
    bool chars_ready = false;
    bool has_borrowed_array = false;
    int wb_count = 0;
    tc_set_slot_type(layout_frame_slot_index(idx_off), &ty_int);

    // 同じ配列を回る組があると、片方の要素への追記がもう片方から見える
    Node** roots = calloc(count, sizeof(Node*));
    int nroots = 0;
    for (Node* source = sources; source; source = source->next) {
        roots[nroots++] = iteration_root(source);
    }

    for (Node* source = sources, *target = targets; source; target = target->next) {
        Node* next = source->next;
        source->next = NULL;
        Node lane = { .init = source, .tok = tok, .idx_offset = idx_off };
        Type* iterable;
        if (strip_enum_sugar(&lane, &iterable)) {
            error_node(source, "zipの反復対象では `.enum` 糖衣を使えません");
            free(writebacks);
            return &ty_unknown;
        }
        bool str = is_str_type(iterable);
        if (!str && iterable->kind != TY_ARRAY) {
            error_node(source, iterable->kind == TY_UNKNOWN
                    ? "型が分からない値は反復できません"
                    : "zipの反復対象には配列または文字列が必要です");
            free(writebacks);
            return &ty_unknown;
        }

        bool discard = is_discard_target(target);
        bool snapshot = !str && !(is_borrowable_place(lane.init)
                && place_borrow_kind(lane.init) != BORROW_RO);
        if (!discard && !str && !snapshot && !is_frozen_source(current_fn, lane.init)) {
            Node* root = iteration_root(lane.init);
            int same = 0;
            for (int i = 0; root && i < nroots; i++) {
                same += roots[i] && is_loop_var(roots[i], root);
            }
            if (same == 1) {
                mark_loop_iadd(user_body, target, iterable->elem, lane.init);
            }
        }
        Node* writeback = discard ? NULL : find_var_assign(user_body, target);
        bool writes = writeback != NULL;
        if (str) {
            pin_iteration_root(node, lane.init);
        }
        if (writes && !str && is_frozen_source(current_fn, lane.init)) {
            report_frozen_writeback(writeback, lane.init);
        }
        Node* str_place = NULL;
        if (str && writes) {
            reject_unmarked_write(current_fn, lane.init, source);
            lane.place_offset = tc_temp_slot();
            tc_temp_slot();
            setup_tail->next = stage_str_iteration(&lane, &str_place);
            setup_tail = stmt_chain_tail(setup_tail);
        }

        int source_off = tc_temp_slot();
        lane.offset = source_off;
        Node* captured = snapshot || str ? bind_copy(lane.init, iterable) : lane.init;
        setup_tail->next = make_capture_assign(source_off, captured);
        setup_tail = setup_tail->next;
        if (!snapshot && !str) {
            setup_tail->transfer_kind = TRANSFER_BORROW;
            has_borrowed_array = true;
        }
        if (snapshot || str) {
            drop_snapshot_slot(node, source_off, iterable);
        }
        int array_off = source_off;
        Type* array = iterable;
        Type* elem = iterable->elem;
        Node cache = { .kind = ND_GVAR, .name = "__char_strs", .len = 11, .tok = tok };
        if (str) {
            Class* klass = class_of(iterable);
            Node* chars = rl_field_node(source_off, iterable, klass, "_chars", tok);
            Function* ensure = find_callable(NULL, "__ensure_char_strs", 18);
            cache.type = find_global_type(&cache);
            if (!chars->type || !ensure || cache.type->kind != TY_ARRAY) {
                error_node(source, "zipの文字列反復に必要な prelude 定義がありません");
                free(writebacks);
                return &ty_unknown;
            }
            if (!discard && !chars_ready) {
                Node* call = create_node(ND_FUNCALL);
                call->name = "__ensure_char_strs";
                call->len = 18;
                call->func = ensure;
                call->type = ensure->return_type;
                call->tok = tok;
                setup_tail->next = call;
                setup_tail = call;
                chars_ready = true;
            }
            array_off = tc_temp_slot();
            array = chars->type;
            elem = iterable;
            setup_tail->next = make_capture_assign(array_off, chars);
            setup_tail = setup_tail->next;
        }

        Node* len = create_node(ND_LEN);
        len->left_child = rl_slot_node(array_off, array, tok);
        len->type = &ty_int;
        len->tok = tok;
        if (snapshot || str) {
            int len_off = tc_temp_slot();
            setup_tail->next = tc_slot_assign(len_off, len, &ty_int, tok);
            setup_tail = setup_tail->next;
            len = rl_slot_node(len_off, &ty_int, tok);
        }
        Node* bound = rl_bin_node(OP_LT, rl_slot_node(idx_off, &ty_int, tok),
                len, bool_type(), tok);
        cond = cond ? rl_bin_node(OP_AND, cond, bound, bool_type(), tok) : bound;

        if (!discard) {
            Node* var = dup_place(target, NULL, NULL);
            var->type = elem;
            tc_set_slot_type(layout_frame_slot_index(var->offset), elem);
            mark_borrow_local(current_fn, var->offset);
            record_borrow_source(current_fn, var, lane.init);
            record_borrow_slot_source(current_fn, source_off, lane.init);
            if (!snapshot && is_frozen_source(current_fn, lane.init)) {
                mark_slot(&current_fn->frozen_slots, var->offset);
            }
            Node* read = iteration_index(rl_slot_node(array_off, array, tok),
                    rl_slot_node(idx_off, &ty_int, tok), array->elem, tok);
            if (str) {
                read = iteration_index(dup_place(&cache, NULL, NULL), read, elem, tok);
            }
            if (is_str_type(elem) && var->name) {
                read = bind_copy(read, elem);
            }
            bind_tail->next = rl_assign_node(var, read, tok);
            bind_tail = bind_tail->next;

            if (!str && !snapshot && !is_frozen_source(current_fn, lane.init)) {
                Node lane_loop = { .tok = tok, .offset = source_off,
                    .idx_offset = idx_off, .left_child = var };
                attach_var_writeback(&lane_loop, user_body, elem);
            }

            if (writes) {
                ZipWriteback* w = &writebacks[wb_count++];
                w->lane = (Node){ .tok = tok, .offset = source_off,
                    .idx_offset = idx_off, .left_child = var,
                    .place_offset = lane.place_offset };
                w->place = str_place;
                w->elem = elem;
                w->chars_off = str ? array_off : 0;
                *next_wb = w;
                next_wb = &w->next;
            }
        }
        source = next;
    }

    if (first_wb) {
        wrap_loop_exits_maker(user_body, make_zip_writeback, first_wb, 0, NULL);
        stmt_chain_tail(user_body)->next = make_zip_writeback(first_wb);
    }
    free(writebacks);
    free(roots);
    if (node->els) {
        rewrite_breaks_stmt(user_body, (int)node->val, 0);
    }
    tc_loop_depth++;
    check_node(checked_body);
    tc_loop_depth--;

    bind_tail->next = enum_counter_incr(idx_off, tok);
    bind_tail->next->next = checked_body;
    Node* loop = create_node(ND_WHILE);
    loop->tok = tok;
    loop->cond = cond;
    loop->then = rl_block_node(bindings.next, tok);
    loop->complexity_zip = true;
    setup_tail->next = tc_slot_assign(idx_off, rl_num_node(0, tok), &ty_int, tok);
    setup_tail->next->next = loop;

    Node* body = setup.next;
    if (node->els) {
        check_node(node->els);
        int flag_off = (int)node->val;
        Node* flag = tc_slot_assign(flag_off, rl_num_node(1, tok), &ty_int, tok);
        flag->next = body;
        body = flag;
        Node* after = create_node(ND_IF);
        after->tok = tok;
        after->cond = rl_slot_node(flag_off, &ty_int, tok);
        after->then = node->els;
        loop->next = after;
    }
    node->kind = ND_BLOCK;
    if (has_borrowed_array) {
        node->iteration_loop = loop;
    }
    node->body = body;
    node->init = node->left_child = node->then = node->els = node->unpack_stmt = NULL;
    return &ty_unknown;
}

// for 文の入口。`.enum` 糖衣の判定と書き換えをここで
// 行い、本体・特殊化は check_for_rest に任せる。添字カウンタの
// 初期化は、書き換え後の文の連鎖の先頭へ差し込む（借用・文字列・
// 範囲・プロトコルのどの経路でも、ループより前に1回だけ動く。
// 増分は本体の先頭で分解・束縛の直後に置くため、continue /
// break で添字がずれることはない）
// 本体がループ変数（分解の葉）へ代入するか、伸長などで付け替えるか
static bool loop_writes_back(Node* node) {
    if (node->unpack_stmt) {
        Node** leaves = NULL;
        int nleaves = 0;
        int leaves_cap = 0;
        collect_loop_target_leaves(node->unpack_stmt->body, &leaves, &nleaves, &leaves_cap);
        bool rebound = false;
        for (int i = 0; i < nleaves; i++) {
            rebound |= !is_discard_target(leaves[i])
                && walk_rebinds(node->then, leaves[i], NULL, NULL, NULL);
        }
        free(leaves);
        if (rebound) {
            return true;
        }
        for (Node* t = node->unpack_stmt->body; t; t = t->next) {
            Node* leaf = t->kind == ND_ASSIGN ? t->left_child : t;
            if (leaf->name && find_var_assign(node->then, leaf)) {
                return true;
            }
        }
        return false;
    }
    return node->left_child && (find_var_assign(node->then, node->left_child)
            || walk_rebinds(node->then, node->left_child, NULL, NULL, NULL));
}

static bool has_return(Node* node) {
    if (!node || node->kind == ND_LAMBDA) {
        return false;
    }
    return node->kind == ND_RETURN || has_return(node->left_child) || has_return(node->right_child)
        || has_return(node->cond) || has_return(node->then) || has_return(node->els)
        || has_return(node->init) || has_return(node->inc) || has_return(node->body)
        || has_return(node->next);
}

// 書き戻すループの反復対象がクラスの添え字をまたぐときは、場所へ下ろす
static bool lower_loop(Node* node, Type** result) {
    Node** slots[8];
    int n = 0;
    if (is_zip_header(node->init)) {
        Node** link = &node->init->args;
        for (; *link && n < 8; link = &(*link)->next) {
            slots[n++] = link;
        }
    } else if (node->init && node->init->kind == ND_MEMBER && node->init->len == 4
            && !memcmp(node->init->name, "enum", 4)) {
        slots[n++] = &node->init->left_child;
    } else {
        slots[n++] = &node->init;
    }
    bool lower = false;
    for (int i = 0; i < n; i++) {
        Node* iter = *slots[i];
        lower = lower || (iter && place_needs_lowering(iter, PLACE_VIEW)
            && place_value_like(place_peek_type(iter)) && place_borrow_kind(iter) != BORROW_RO
            && !unmarked_param_root(current_fn, iter));
    }
    if (!lower || !loop_writes_back(node)) {
        return false;
    }
    Lowering lw;
    place_init(&lw);
    for (int i = 0; i < n; i++) {
        Node* iter = *slots[i];
        if (place_needs_lowering(iter, PLACE_VIEW) && place_value_like(place_peek_type(iter))
                && !unmarked_param_root(current_fn, iter)) {
            Node* next = iter->next;
            iter->next = NULL;
            *slots[i] = place_lower(iter, PLACE_VIEW, &lw);
            (*slots[i])->next = next;
        }
    }
    if (lw.post && has_return(node->then)) {
        error_node(node, "`__at__`の無いクラスの要素を書き換えるループの中では`return`できません");
    }
    Node* loop = create_node(ND_FOR);
    *loop = *node;
    loop->next = NULL;
    *result = place_finish(node, &lw, loop);
    return true;
}

Type* check_for(Node* node) {
    Type* lowered = NULL;
    if (lower_loop(node, &lowered)) {
        return lowered;
    }
    if (is_zip_header(node->init)) {
        return check_zip_for(node);
    }
    Type* iterable;
    int bits_mode = strip_bits_sugar(node, &iterable);
    bool is_enum = false;
    if (bits_mode == BITS_NONE) {
        is_enum = strip_enum_sugar(node, &iterable);
    } else if (bits_mode < 0) {
        bits_mode = BITS_NONE;
    }
    int counter_off = 0;
    if (is_enum) {
        counter_off = tc_temp_slot();
        tc_set_slot_type(layout_frame_slot_index(counter_off), &ty_int);
        if (node->unpack_stmt) {
            enum_rewrite_unpack(node, counter_off);
            Node* incr = enum_counter_incr(counter_off, node->tok);
            incr->next = node->unpack_stmt->next;
            node->unpack_stmt->next = incr;
        } else {
            enum_rewrite_single(node, counter_off);
        }
    }
    // ループ分解の葉は借用
    mark_loop_unpack_leaves(node);
    Type* result = check_for_rest(node, iterable, bits_mode);
    if (is_enum && node->kind == ND_BLOCK && node->body) {
        for (Node* part = node->body; part; part = part->next) {
            if (part->kind == ND_WHILE && part->complexity_array_loop) {
                part->proof_enum_counter = counter_off;
                break;
            }
        }
        Node* zero = create_node(ND_NUM);
        zero->val = 0;
        zero->tok = node->tok;
        zero->type = &ty_int;
        Node* init_counter = tc_slot_assign(counter_off, zero, &ty_int, node->tok);
        init_counter->next = node->body;
        node->body = init_counter;
    }
    return result;
}

// 内包表記: for 文と同じ部品で ND_BLOCK へ書き換える。
//   結果スロット = []
//   イテレータスロット = 対象.__iter__()
//   while (イテレータ.__has_next__()) {
//       変数 = イテレータ.__next__()
//       if (条件...) { 結果スロット.append(要素式) }
//   }
//   結果スロット（最後の文がブロックの値になる）
// 構築した部分は再検査しない（check_for と同じ規律）。append は
// ND_APPEND を直接構築する。結果配列の要素型は要素式の型で作る
// ため、check_append の引数照合は自明に満たされる
// イテレータを内包表記側で解放してよいかの判定は、
// イテレータの型ではなく、解決された
// __iter__ の定義元（Function.from_prelude）で決める。prelude の
// __iter__ は全て新しいイテレータを構築して返すため、その結果は
// 呼び出し側（内包表記の書き換え）が単独で所有する。ユーザー定義
// の __iter__ は、自分自身やフィールドに保持した共有イテレータを
// 返すことがありうる。その場合に戻り値の型だけを見て解放すると、
// 共有物を壊す use-after-free になる（初版は型で判定していて、
// 共有 RangeIter を返すユーザー定義 __iter__ で実際に踏んだ）。
// ユーザー定義 __iter__ 経由は戻り値の型によらず解放しない

Type* check_comprehension(Node* node, Type* expected) {
    // `.enum` 糖衣は for 文と同じ判定で剥がす
    Type* iterable;
    bool is_enum = strip_enum_sugar(node, &iterable);
    Class* klass = NULL;
    Class* iklass = NULL;
    Function* iter_fn = NULL;
    Function* has_next_fn = NULL;
    Function* next_fn = NULL;
    Function* set_current_fn = NULL;
    Type* elem = &ty_unknown;
    bool protocol_ok = check_iter_protocol(node, iterable, &klass, &iklass,
            &iter_fn, &has_next_fn, &next_fn, &set_current_fn, &elem);
    if (protocol_ok && !is_enum) {
        // `.enum` 形では分解対象は「添字と要素」で、要素型そのもの
        // の分解可否は問わない
        validate_loop_unpack(node, elem);
    }
    // ループ分解の葉は借用（内包表記では要素の
    // スナップショットの成分を借りるため、要素経由の書き換えは
    // 単独変数形と同じく元の容器へは届かない）
    mark_loop_unpack_leaves(node);

    Node* var = node->left_child;
    // ループ本体の先頭へ差し込む文（分解代入・タプル束縛と添字の
    // 増分）。要素式・条件の検査より前に検査して、葉の型を記録する
    Node* prefix = NULL;
    Node* prefix_tail = NULL;
    int counter_off = 0;
    // 分解形の葉は、分解代入の検査（対象ツリーの展開）で差し替わる
    // 前に控えておく（要素式・条件での葉への代入検出に使う）
    Node* leaf_copies = NULL;
    int nleaf_copies = 0;
    if (node->unpack_stmt) {
        Node** leaves = NULL;
        int nleaves = 0;
        int leaves_cap = 0;
        collect_loop_target_leaves(node->unpack_stmt->body, &leaves,
                &nleaves, &leaves_cap);
        leaf_copies = calloc(nleaves ? nleaves : 1, sizeof(Node));
        for (int i = 0; i < nleaves; i++) {
            leaf_copies[i] = *leaves[i];
        }
        nleaf_copies = nleaves;
        free(leaves);
    }
    if (is_enum) {
        counter_off = tc_temp_slot();
        tc_set_slot_type(layout_frame_slot_index(counter_off), &ty_int);
    }
    if (node->unpack_stmt) {
        // 分解形: var は隠し要素変数。分解代入を検査して葉の型を
        // 記録する（`.enum` なら「添字と要素」への束縛へ書き換え）
        if (elem->kind != TY_UNKNOWN) {
            tc_set_slot_type(layout_frame_slot_index(var->offset), elem);
        }
        var->type = elem;
        if (is_enum) {
            enum_rewrite_unpack(node, counter_off);
        }
        check_node(node->unpack_stmt);
        prefix = node->unpack_stmt;
        prefix_tail = prefix;
    } else if (is_enum) {
        // 単独変数形: 要素は隠し変数で受け、変数へは
        // `(添字, 要素)` のタプルを束縛する
        int hidden_off = tc_temp_slot();
        if (elem->kind != TY_UNKNOWN) {
            tc_set_slot_type(layout_frame_slot_index(hidden_off), elem);
        }
        Node* tuple = create_node(ND_TUPLE);
        tuple->tok = node->tok;
        Node* counter_read = tc_slot_node(counter_off, &ty_int, node->tok);
        Node* hidden_read = create_node(ND_LVAR);
        hidden_read->offset = hidden_off;
        hidden_read->tok = node->tok;
        counter_read->next = hidden_read;
        tuple->args = counter_read;
        tuple->array_len = 2;
        Node* bind = create_node(ND_ASSIGN);
        bind->left_child = var;
        bind->right_child = tuple;
        bind->tok = node->tok;
        check_node(bind);
        prefix = bind;
        prefix_tail = bind;
        Node* hidden = create_node(ND_LVAR);
        hidden->offset = hidden_off;
        hidden->tok = node->tok;
        hidden->type = elem;
        node->left_child = hidden;
        var = hidden;
    } else {
        if (elem->kind != TY_UNKNOWN) {
            tc_set_slot_type(layout_frame_slot_index(var->offset), elem);
        }
        var->type = elem;
    }
    if (is_enum && prefix_tail) {
        Node* incr = enum_counter_incr(counter_off, node->tok);
        prefix_tail->next = incr;
        prefix_tail = incr;
    }

    // ループ変数への代入は、for 文の __set_current__ 書き戻しを
    // 持ち込まず位置つきエラーにする（v1 の制限。黙って書き
    // 戻さないより明示する。複合代入と ++/-- は desugar 済みで
    // ND_ASSIGN になっているため、find_var_assign で拾える）。
    // 分解形では葉の全てが対象になる
    Node* assign = NULL;
    Node* assign_var = NULL;
    if (node->unpack_stmt) {
        for (int i = 0; i < nleaf_copies && !assign; i++) {
            Node* leaf = &leaf_copies[i];
            if (!leaf->name
                    || (leaf->len == 1 && leaf->name[0] == '_')) {
                continue;
            }
            assign = find_var_assign(node->right_child, leaf);
            if (!assign) {
                assign = find_var_assign(node->cond, leaf);
            }
            if (assign) {
                assign_var = leaf;
            }
        }
    } else {
        // 単独変数形の `.enum` では var が隠し変数へ差し替わって
        // いるため、元の変数は prefix の束縛対象から取る
        assign_var = (is_enum && prefix && prefix->kind == ND_ASSIGN)
            ? prefix->left_child : var;
        assign = find_var_assign(node->right_child, assign_var);
        if (!assign) {
            assign = find_var_assign(node->cond, assign_var);
        }
    }
    if (assign) {
        error_node(assign, "内包表記の中ではループ変数`%.*s`へ代入できません", assign_var->len, assign_var->name);
    }
    free(leaf_copies);

    // 要素式の検査。期待型が配列なら要素型を伝播する（配列
    // リテラルの要素と同じ）
    Type* elem_expected = expected && expected->kind == TY_ARRAY ? expected->elem : NULL;
    expected_type = elem_expected;
    Type* elem_t = check_node(node->right_child);
    expected_type = NULL;
    reject_void_value(node->right_child, elem_t);

    // 条件は1つずつ検査して真理値化する（ND_IF の条件と同じ扱い）
    for (Node** cp = &node->cond; *cp;) {
        Node* c = *cp;
        Node* nxt = c->next;
        c->next = NULL;
        Type* ct = check_node(c);
        Node* b = boolify(c, ct);
        b->next = nxt;
        *cp = b;
        cp = &b->next;
    }

    if (!protocol_ok) {
        // プロトコルが壊れている場合は書き換えをしない（for と同じ）
        return &ty_unknown;
    }
    // [char] を期待する位置では、int の要素式から [char] を作る
    // （配列リテラルと同じ扱い）
    Type* result_t = array_type(elem_expected && elem_expected->kind == TY_CHAR
            && elem_t->kind == TY_INT ? elem_expected : elem_t);
    tc_set_slot_type(layout_frame_slot_index((int)node->val), result_t);

    Node* result_ref = create_node(ND_LVAR);
    result_ref->offset = (int)node->val;
    result_ref->type = result_t;
    result_ref->tok = node->tok;
    Node* empty = create_node(ND_ARRAY);
    empty->array_len = 0;
    empty->type = result_t;
    empty->tok = node->tok;
    Node* init_result = create_node(ND_ASSIGN);
    init_result->left_child = result_ref;
    init_result->right_child = empty;
    init_result->tok = node->tok;

    Node* loop = create_node(ND_WHILE);
    Node* get_iter;
    Node* init_index = NULL;
    Node* read_item;
    bool std_iter = iter_fn->from_prelude && has_next_fn->from_prelude
        && next_fn->from_prelude;
    bool counted = ctx_current()->reuse_temps && std_iter && iterable->kind == TY_ARRAY
        && elem->kind != TY_UNKNOWN && type_strict_equals(iterable->elem, elem);
    if (counted) {
        // ArrayIter owns a snapshot. Keep that snapshot even when the
        // comprehension calls back into code that writes to the source.
        Token* tok = node->tok;
        int arr_off = node->offset;
        int idx_off = tc_temp_slot();
        get_iter = make_capture_assign(arr_off, bind_copy(node->init, iterable));
        init_index = tc_slot_assign(idx_off, rl_num_node(0, tok), &ty_int, tok);
        Node* len = create_node(ND_LEN);
        len->left_child = tc_slot_node(arr_off, iterable, tok);
        len->type = &ty_int;
        len->tok = tok;
        loop->cond = rl_bin_node(OP_LT, tc_slot_node(idx_off, &ty_int, tok),
            len, bool_type(), tok);
        loop->inc = enum_counter_incr(idx_off, tok);
        Node* item = iteration_index(tc_slot_node(arr_off, iterable, tok),
            tc_slot_node(idx_off, &ty_int, tok), elem, tok);
        read_item = bind_copy(item, elem);
        drop_snapshot_slot(node, arr_off, iterable);
    } else {
        get_iter = create_node(ND_ASSIGN);
        get_iter->left_child = iter_slot_node(node);
        get_iter->right_child = make_mcall(node->init, klass, iter_fn, "__iter__", 8);
        read_item = make_mcall(iter_slot_node(node), iklass, next_fn, "__next__", 8);
        read_item->type = elem;
        loop->cond = make_mcall(iter_slot_node(node), iklass, has_next_fn, "__has_next__", 12);
    }
    Node* set_var = rl_assign_node(var, read_item, node->tok);
    // 名前付きのループ変数は、for 文と同じく付け替えのたびに前の要素を解放する
    set_var->bind_real = var->name && iter_elem_owned(next_fn, elem);

    Node* append = create_node(ND_APPEND);
    Node* append_target = create_node(ND_LVAR);
    append_target->offset = (int)node->val;
    append_target->type = result_t;
    append_target->tok = node->tok;
    append->left_child = append_target;
    // 束縛コピー: 通常の append と同じく、追加する値が
    // 配列なら受け側と独立な複製を追加する（check_append と同じ
    // 扱い）。結果の消費側はコピーせずムーブするため、
    // この複製が要素の単独所有を担う。フレッシュな生成子は
    // bind_copy がそのまま通す
    append->args = bind_copy(node->right_child, elem_t);
    append->tok = node->tok;
    // 蓄積スロットは作られたばかりの配列を単独で所有し、アドレスが
    // 外へ出ることもないため、成長時の古いブロックは解放してよい
    //
    append->append_free_old = true;

    // 条件を内側から包む（並びの後ろの条件ほど内側になるため、
    // 評価は並び順に短絡する）
    Node* stmt = append;
    int nconds = 0;
    for (Node* c = node->cond; c; c = c->next) {
        nconds++;
    }
    if (nconds > 0) {
        Node** conds = malloc(sizeof(Node*) * nconds);
        int i = 0;
        for (Node* c = node->cond; c; c = c->next) {
            conds[i++] = c;
        }
        for (int j = nconds - 1; j >= 0; j--) {
            Node* if_node = create_node(ND_IF);
            if_node->cond = conds[j];
            if_node->cond->next = NULL;
            if_node->then = stmt;
            if_node->tok = conds[j]->tok;
            stmt = if_node;
        }
        free(conds);
    }

    Node* loop_body = create_node(ND_BLOCK);
    loop_body->body = set_var;
    // 無名の隠し要素変数は、周回の終わりに解放する
    if (!var->name && iter_elem_owned(next_fn, elem)) {
        drop_snapshot_slot(loop_body, var->offset, elem);
    }
    if (prefix) {
        // 分解・束縛（と添字の増分）は条件・要素式の評価より前に
        // 毎周実行する
        set_var->next = prefix;
        prefix_tail->next = stmt;
    } else {
        set_var->next = stmt;
    }

    // The standard integer iterator (and the counted-range sugar) yields
    // [0, count). Only a comprehension without conditions emits every item.
    Node* count = NULL;
    if (std_iter) {
        if (iterable->kind == TY_INT) {
            count = node->init;
        } else if (node->init->kind == ND_FUNCALL && node->init->func
                && node->init->func->from_prelude && !node->init->func->klass
                && node->init->func->len == 13
                && !memcmp(node->init->func->name, "__count_range", 13)) {
            count = node->init->args;
        }
    }
    if (count && aff_form_of_expr(count, &loop->rl_hi)) {
        node->proof_comp_expr = true;
        node->proof_comp_unfiltered = nconds == 0;
        node->rl_hi = loop->rl_hi;
        if (!is_enum && !prefix && (var->kind == ND_LVAR || var->kind == ND_GVAR)) {
            loop->proof_comp_iter = true;
            loop->rl_counter = true;
            loop->rl_var_global = var->kind == ND_GVAR;
            loop->rl_var_off = var->offset;
            loop->rl_var_name = var->name;
            loop->rl_var_nlen = var->len;
        }
    }
    loop->then = loop_body;
    loop->tok = node->tok;

    Node* read_result = create_node(ND_LVAR);
    read_result->offset = (int)node->val;
    read_result->type = result_t;
    read_result->tok = node->tok;
    // 蓄積スロットの配列はこの読み取りが唯一の所有者に
    // なる。ムーブ読み取りにして、読み取り直後にスロットを 0 に
    // する（残ったポインタが二重解放・再読み取りされるのを防ぐ）。
    // 受け手側の所有扱いは comp_block の印が担う
    read_result->move_read = true;
    read_result->transfer_kind = TRANSFER_OWNERSHIP;

    node->kind = ND_BLOCK;
    node->comp_block = true;
    // __iter__ が prelude 定義なら、返されたイテレータ
    // はこのブロックだけが所有するため、ブロックの終了ドロップで
    // 解放する（ArrayIter の場合はフィールドのスナップショット
    // 配列ごと解放される）。結果の配列はイテレータとは別の物な
    // ので、値の読み取り後に解放されても影響しない（gen_rax_block
    // が値を退避してからスコープドロップを出す）。ユーザー定義
    // __iter__ の結果は共有物の可能性があるため解放しない
    if (!counted && iter_fn->from_prelude) {
        DropVar* dv = calloc(1, sizeof(DropVar));
        dv->offset = (int)node->offset;
        dv->type = iter_fn->return_type;
        dv->next = node->scope_drops;
        node->scope_drops = dv;
    }
    if (prefix) {
        // 分解形・`.enum` 形: 隠し要素変数の最終周の
        // 値をブロック終了時に解放する。葉は借用で
        // 隠し要素の成分を指すため、葉自体は解放しない（隠し要素の
        // 解放が成分まで担う）。単独 `.enum` 形のタプル束縛は
        // 所有する値なので従来どおり解放する。配列・タプル型だけが
        // 対象で、単独変数形の従来の扱いは変えない
        Node** drop_slots = NULL;
        int nslots = 0;
        int slots_cap = 0;
        Node* hidden_node = create_node(ND_LVAR);
        hidden_node->offset = var->offset;
        collect_loop_target_leaves(hidden_node, &drop_slots, &nslots, &slots_cap);
        if (!node->unpack_stmt && prefix->kind == ND_ASSIGN) {
            collect_loop_target_leaves(prefix->left_child, &drop_slots,
                    &nslots, &slots_cap);
        }
        for (int i = 0; i < nslots; i++) {
            int off = drop_slots[i]->offset;
            if (off <= 0) {
                continue;
            }
            bool dup = false;
            for (int j = 0; j < i; j++) {
                if (drop_slots[j]->offset == off) {
                    dup = true;
                    break;
                }
            }
            Type* t = tc_slot_type(layout_frame_slot_index(off));
            if (dup || !t || (t->kind != TY_ARRAY && t->kind != TY_TUPLE && !is_str_type(t))
                    || tuple_inline_eligible(t)) {
                continue;
            }
            DropVar* dv = calloc(1, sizeof(DropVar));
            dv->offset = off;
            dv->type = t;
            dv->next = node->scope_drops;
            node->scope_drops = dv;
        }
        free(drop_slots);
    }
    node->body = init_result;
    init_result->next = get_iter;
    get_iter->next = init_index ? init_index : loop;
    if (init_index) {
        init_index->next = loop;
    }
    loop->next = read_result;
    if (is_enum) {
        Node* zero = create_node(ND_NUM);
        zero->val = 0;
        zero->tok = node->tok;
        zero->type = &ty_int;
        Node* init_counter = tc_slot_assign(counter_off, zero, &ty_int, node->tok);
        init_counter->next = node->body;
        node->body = init_counter;
    }
    return result_t;
}
