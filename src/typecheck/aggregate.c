#include "typecheck_internal.h"
#include "parse/parse_internal.h"

// ---- 内包表記の集約融合 ----
// `[要素式 変数@ソース].sum()` のように内包表記が直ちに集約
// メソッド（sum / len / min / max）のレシーバになる形では、結果
// 配列を実体化せず、反復しながら蓄積する形へ書き換える。内包
// 表記は check_comprehension が ND_BLOCK（comp_block の印つき）
// へ書き換え済みなので、その内部（蓄積スロットへの append）を
// 蓄積文へ差し替え、末尾の結果読み取りを蓄積スロットの読み取り
// へ差し替える。出来上がったブロックは通常の ND_BLOCK 式として
// 消費者へ差し込む（Dict の融合と同じ流儀）。
// ゲート:
//   - sum / min / max は要素型が int のときだけ。組み込みの加算と
//     比較は失敗も観測もされないため、実体化してから畳む順序と
//     完全に等価になる。クラス要素の __add__ / __lt__ はユーザー
//     コードで観測可能なため対象外（従来形に落とす）
//   - len は要素型を問わない。要素式は全て評価してから捨てる形
//     を保つ（副作用・エラーが消えない）
//   - 空のとき: len は 0。sum も 0（蓄積スロットの初期値 0 が
//     そのまま答えになる）。min /
//     max は実体化版（prelude の Array.min / max が先頭要素
//     self[0] を読む）が範囲外エラーで終わるため、融合形も同じ
//     実行時エラーで終わるよう、蓄積が一度も起きなかった場合は
//     長さ0の配列への添え字で同じエラーを踏ませる
// ソースのスナップショット意味論・要素の評価順は内包表記の
// 書き換えそのまま（イテレータ取得とループは無変更）。
// 環境変数 SPELL_DISABLE_COMP_FUSION で融合を止められる

bool comp_fusion_disabled(void) {
    static int cached = -1;
    if (cached < 0) {
        cached = getenv("SPELL_DISABLE_COMP_FUSION") ? 1 : 0;
    }
    return cached == 1;
}

static Node* comp_fusion_num(long v, Token* tok) {
    Node* n = create_number_node(v);
    n->type = &ty_int;
    n->tok = tok;
    return n;
}

static Node* comp_fusion_binop(BinOp op, Node* l, Node* r, Type* type,
        Token* tok) {
    Node* n = create_node(ND_BINOP);
    n->op.binop = op;
    n->left_child = l;
    n->right_child = r;
    n->type = type;
    n->tok = tok;
    return n;
}

static Node* comp_fusion_if(Node* cond, Node* then, Token* tok) {
    Node* n = create_node(ND_IF);
    n->cond = cond;
    n->then = then;
    n->type = &ty_unknown;
    n->tok = tok;
    return n;
}

// 集約の種別
enum { COMP_OP_SUM, COMP_OP_LEN, COMP_OP_MIN, COMP_OP_MAX };

// 検査済みの内包ブロック（comp_block）を集約形へ書き換え、消費者
// ノードへ差し込む。成功したら戻り値の型（常に int）を返し、形が
// 合わなければ NULL（consumer・block とも無変更）
static Type* comp_fuse_into(Node* consumer, Node* block, int op) {
    Token* tok = consumer->tok;
    // ブロックの内部構造を取り出す:
    //   body = [結果初期化, イテレータ/配列取得, (添字初期化), while, 結果読み取り]
    //   while 本体 = [変数代入, 条件 if 連鎖（末端が append）]
    Node* init_result = block->body;
    if (!init_result || init_result->kind != ND_ASSIGN) {
        return NULL;
    }
    Node* get_iter = init_result->next;
    if (!get_iter || get_iter->kind != ND_ASSIGN) {
        return NULL;
    }
    Node* loop = get_iter->next;
    if (loop && loop->kind == ND_ASSIGN) {
        loop = loop->next;
    }
    if (!loop || loop->kind != ND_WHILE) {
        return NULL;
    }
    Node* read_result = loop->next;
    if (!read_result || read_result->kind != ND_LVAR) {
        return NULL;
    }
    Node* loop_body = loop->then;
    if (!loop_body || loop_body->kind != ND_BLOCK) {
        return NULL;
    }
    Node* set_var = loop_body->body;
    if (!set_var || set_var->kind != ND_ASSIGN) {
        return NULL;
    }
    Node** leaf_at = &set_var->next;
    while (*leaf_at && (*leaf_at)->kind == ND_IF && (*leaf_at)->then) {
        leaf_at = &(*leaf_at)->then;
    }
    Node* append = *leaf_at;
    if (!append || append->kind != ND_APPEND) {
        return NULL;
    }
    Node* elem = append->args;
    if (!elem) {
        return NULL;
    }
    elem->next = NULL;

    // 蓄積先は内包表記の結果スロットをそのまま使う（型だけ int へ
    // 付け替える）。seen / tmp は一時スロットを借りる
    int acc_off = (int)block->val;
    tc_set_slot_type(layout_frame_slot_index(acc_off), &ty_int);
    int seen_off = -1;
    int tmp_off = -1;
    if (op == COMP_OP_MIN || op == COMP_OP_MAX) {
        // seen（蓄積回数）は min / max だけが使う（初回判定と空判定）。
        // sum は空でも 0 を返すため回数が要らない
        seen_off = tc_temp_slot();
        tc_set_slot_type(layout_frame_slot_index(seen_off), &ty_int);
    }
    if (op == COMP_OP_MIN || op == COMP_OP_MAX) {
        tmp_off = tc_temp_slot();
        tc_set_slot_type(layout_frame_slot_index(tmp_off), &ty_int);
    }

    // ループ末端の蓄積文を組み立てる
    Node* leaf = create_node(ND_BLOCK);
    leaf->type = &ty_int;
    leaf->tok = tok;
    if (op == COMP_OP_LEN) {
        // 要素式を評価して捨て、個数を数える
        Node* inc = tc_slot_assign(acc_off,
            comp_fusion_binop(OP_ADD, tc_slot_node(acc_off, &ty_int, tok),
                comp_fusion_num(1, tok), &ty_int, tok),
            &ty_int, tok);
        elem->next = inc;
        leaf->body = elem;
    } else if (op == COMP_OP_SUM) {
        Node* add = tc_slot_assign(acc_off,
            comp_fusion_binop(OP_ADD, tc_slot_node(acc_off, &ty_int, tok),
                elem, &ty_int, tok),
            &ty_int, tok);
        leaf->body = add;
    } else {
        // min / max: 要素式は一時スロットへ退避して1回だけ評価する
        Node* set_tmp = tc_slot_assign(tmp_off, elem, &ty_int, tok);
        // 初回は無条件に採用する（seen を立て、acc へ入れる）
        Node* set_acc = tc_slot_assign(acc_off,
            tc_slot_node(tmp_off, &ty_int, tok), &ty_int, tok);
        Node* set_seen = tc_slot_assign(seen_off,
            comp_fusion_num(1, tok), &ty_int, tok);
        set_acc->next = set_seen;
        Node* first_body = create_node(ND_BLOCK);
        first_body->body = set_acc;
        first_body->type = &ty_int;
        first_body->tok = tok;
        Node* first = comp_fusion_if(
            comp_fusion_binop(OP_EQ, tc_slot_node(seen_off, &ty_int, tok),
                comp_fusion_num(0, tok), bool_type(), tok),
            first_body, tok);
        // 更新判定。初回の代入直後はこの比較が偽になる（tmp と acc
        // が同値）ため、else 節は要らない
        Node* upd_cond = op == COMP_OP_MIN
            ? comp_fusion_binop(OP_LT, tc_slot_node(tmp_off, &ty_int, tok),
                    tc_slot_node(acc_off, &ty_int, tok), bool_type(), tok)
            : comp_fusion_binop(OP_LT, tc_slot_node(acc_off, &ty_int, tok),
                    tc_slot_node(tmp_off, &ty_int, tok), bool_type(), tok);
        Node* upd = comp_fusion_if(upd_cond,
            tc_slot_assign(acc_off, tc_slot_node(tmp_off, &ty_int, tok),
                &ty_int, tok),
            tok);
        set_tmp->next = first;
        first->next = upd;
        leaf->body = set_tmp;
    }
    *leaf_at = leaf;

    // 先頭文を蓄積スロット（と seen）の初期化へ差し替える
    Node* acc_init = tc_slot_assign(acc_off, comp_fusion_num(0, tok),
        &ty_int, tok);
    if (seen_off >= 0) {
        Node* seen_init = tc_slot_assign(seen_off,
            comp_fusion_num(0, tok), &ty_int, tok);
        acc_init->next = seen_init;
        seen_init->next = get_iter;
    } else {
        acc_init->next = get_iter;
    }
    block->body = acc_init;

    // 末尾: len は個数の読み取り、sum は蓄積値の読み取り（空でも
    // 初期値の 0 が答えになる）。min / max は空チェック
    // （実体化版と同じ専用エラーを出す）の後に蓄積値
    // の読み取り
    Node* acc_read = tc_slot_node(acc_off, &ty_int, tok);
    if (op == COMP_OP_LEN || op == COMP_OP_SUM) {
        loop->next = acc_read;
    } else {
        // 空なら prelude の専用エラー関数を呼ぶ（Deque / Heap と同じ
        // 「空の〜」の文言。実体化版の min / max と同じ）
        const char* err_name = op == COMP_OP_MIN ? "__empty_array_min" : "__empty_array_max";
        Node* idx = create_node(ND_FUNCALL);
        idx->name = (char*)err_name;
        idx->len = (int)strlen(err_name);
        idx->func = find_callable(NULL, idx->name, idx->len);
        idx->type = &ty_int;
        idx->tok = tok;
        Node* err_body = create_node(ND_BLOCK);
        err_body->body = idx;
        err_body->type = &ty_int;
        err_body->tok = tok;
        Node* err_if = comp_fusion_if(
            comp_fusion_binop(OP_EQ, tc_slot_node(seen_off, &ty_int, tok),
                comp_fusion_num(0, tok), bool_type(), tok),
            err_body, tok);
        err_if->next = acc_read;
        loop->next = err_if;
    }
    block->comp_block = false;
    block->type = &ty_int;

    // 消費者へ差し込む（read-through の融合と同じ流儀）
    Node* saved_next = consumer->next;
    *consumer = *block;
    consumer->next = saved_next;
    return &ty_int;
}

// メソッド呼び出し形の融合判定。node はレシーバ検査済みの
// ND_MCALL、block はそのレシーバ（内包ブロック）、obj はその型。
// 適用できなければ NULL
Type* comp_fusion_try_len(Node* node, Node* block) {
    return comp_fuse_into(node, block, COMP_OP_LEN);
}

Type* comp_fusion_try_mcall(Node* node, Node* block, Type* obj) {
    if (!obj || obj->kind != TY_ARRAY) {
        return NULL;
    }
    // 引数がある形は従来形へ落とす（個数エラーも従来形が出す）
    if (node->args) {
        return NULL;
    }
    if (node->len == 3 && !memcmp(node->name, "len", 3)) {
        return comp_fuse_into(node, block, COMP_OP_LEN);
    }
    if (obj->elem && obj->elem->kind == TY_INT) {
        if (node->len == 3 && !memcmp(node->name, "sum", 3)) {
            return comp_fuse_into(node, block, COMP_OP_SUM);
        }
        if (node->len == 3 && !memcmp(node->name, "min", 3)) {
            return comp_fuse_into(node, block, COMP_OP_MIN);
        }
        if (node->len == 3 && !memcmp(node->name, "max", 3)) {
            return comp_fuse_into(node, block, COMP_OP_MAX);
        }
    }
    return NULL;
}

// 空の sum は 0: [int] / [inf] 配列への `.sum()` 呼び
// 出しを「レシーバを一時スロットへ退避し、空なら 0、非空なら従来
// の prelude 呼び出し」というブロックへ包む。要素型が不明な配列
// （空リテラル等。実行時は int レイアウト）も対象に含める。
// ASM の標準 [int] では、ブロック内で空にも対応する専用走査を使う。
// prelude の Array.sum 本体では書けない: 本体はジェネリックで、
// 要素型 T に対して int リテラルの 0 を返す形は T が int / inf の
// ときしか型が通らず、本体は実体化のたびに丸ごと検査されるため、
// クラス・str 要素の非空 sum までコンパイルエラーになってしまう。
// そのため int / inf 要素に限ってコンパイラ側で包み、他の要素型は
// 従来どおり prelude 本体に任せる（空では従来の範囲外エラーの
// まま）。
// 包んだ内側の呼び出しは検査済みの元ノードそのもので、レシーバ
// だけ一時スロットの読み取りへ差し替える（一時変数
// 経由と同じ形）。レシーバの評価は1回だけ。レシーバがフレッシュ
// な生成子のときは、その所有が一時スロットへ移るため、ブロック
// の scope_drops へ解放を登録する（内包表記のイテレータと同じ
// 方式。借り物のレシーバは登録しない）。
// SPELL_DISABLE_COMP_FUSION で内包表記の融合と一緒に止まる
// （止めた場合は prelude の従来挙動に完全に戻る）
Type* sum_zero_wrap(Node* node, Type* obj) {
    if (!obj || obj->kind != TY_ARRAY || !obj->elem) {
        return NULL;
    }
    // 要素型が int / inf のものが対象。型不明（空リテラルの要素型
    // など）も、実行時のレイアウトは int として扱われるため対象に
    // 含める（結果の型は検査済み呼び出しの戻り型に合わせる）
    if (obj->elem->kind != TY_INT && obj->elem->kind != TY_INF
            && obj->elem->kind != TY_UNKNOWN) {
        return NULL;
    }
    if (node->kind != ND_MCALL || node->args) {
        return NULL;
    }
    if (node->len != 3 || memcmp(node->name, "sum", 3)) {
        return NULL;
    }
    if (!node->func || !node->func->from_prelude) {
        return NULL;
    }
    Token* tok = node->tok;
    Type* elem = obj->elem;
    Type* ret_t = elem->kind == TY_UNKNOWN
        ? (node->type ? node->type : &ty_int) : elem;
    Node* recv = node->left_child;

    int tmp_off = tc_temp_slot();
    int res_off = tc_temp_slot();

    Node* assign_tmp = tc_slot_assign(tmp_off, recv, obj, tok);
    Node* read_res = tc_slot_node(res_off, ret_t, tok);
    if (elem->kind == TY_INT && node->func->nparams == 1
            && node->func->klass && node->func->klass->origin
            && node->func->klass->type->kind == TY_ARRAY
            && node->func->klass->type->elem->kind == TY_INT) {
        // 専用走査は空配列にも対応する。
        Node* call = create_node(ND_FUNCALL);
        call->name = "__rt_spell_int_array_sum";
        call->len = (int)strlen(call->name);
        call->tok = tok;
        call->type = &ty_int;
        call->builtin = BUILTIN_INT_ARRAY_SUM;
        call->args = tc_slot_node(tmp_off, obj, tok);
        Node* assign_res = tc_slot_assign(res_off, call, ret_t, tok);
        assign_tmp->next = assign_res;
        assign_res->next = read_res;
    } else {
        Node* inner = create_node(node->kind);
        *inner = *node;
        inner->next = NULL;
        inner->left_child = tc_slot_node(tmp_off, obj, tok);

        // 本体: tmp = レシーバ; res = 0; if (0 < tmp.len) { res = 内側; } res
        Node* zero = comp_fusion_num(0, tok);
        zero->type = ret_t;
        Node* assign_res0 = tc_slot_assign(res_off, zero, ret_t, tok);
        Node* len_node = create_node(ND_LEN);
        len_node->left_child = tc_slot_node(tmp_off, obj, tok);
        len_node->type = &ty_int;
        len_node->tok = tok;
        Node* cond = comp_fusion_binop(OP_LT, comp_fusion_num(0, tok),
            len_node, bool_type(), tok);
        Node* then_block = create_node(ND_BLOCK);
        then_block->type = ret_t;
        then_block->tok = tok;
        then_block->body = tc_slot_assign(res_off, inner, ret_t, tok);
        Node* if_node = comp_fusion_if(cond, then_block, tok);
        assign_tmp->next = assign_res0;
        assign_res0->next = if_node;
        if_node->next = read_res;
    }

    Node* block = create_node(ND_BLOCK);
    block->type = ret_t;
    block->tok = tok;
    block->body = assign_tmp;
    if (expr_is_fresh(recv)) {
        DropVar* dv = calloc(1, sizeof(DropVar));
        dv->offset = tmp_off;
        dv->type = obj;
        dv->next = block->scope_drops;
        block->scope_drops = dv;
    }

    // 消費者へ差し込む（comp_fuse_into と同じ流儀）
    Node* saved_next = node->next;
    *node = *block;
    node->next = saved_next;
    return ret_t;
}

// ---- map / filter チェーン ----

typedef enum {
    CHAIN_SUM, CHAIN_LEN, CHAIN_MIN, CHAIN_MAX,
    CHAIN_ANY, CHAIN_ALL, CHAIN_COUNT, CHAIN_COUNT_IF, CHAIN_ARRAY,
} ChainOp;

typedef struct {
    Node* body;
    Function* fn;
} ChainLambda;

typedef struct {
    ChainLambda lambda;
    bool filter;
} ChainStage;

static bool chain_scalar(Type* type) {
    return type && (type->kind == TY_INT || type_equals(type, bool_type()));
}

static bool chain_input(Type* type) {
    return chain_scalar(type) || tuple_inline_eligible(type);
}

static Capture* chain_capture(Function* fn, int offset) {
    for (Capture* c = fn->captures; c; c = c->next) {
        if (c->env_offset == offset) {
            return c;
        }
    }
    return NULL;
}

// The effect summary only tracks writes. An expression whitelist also rules
// out I/O, divergence, and errors (including reads that may be out of bounds).
static bool chain_total(Node* n, Function* lambda) {
    if (!n || !chain_input(n->type)) {
        return false;
    }
    switch (n->kind) {
        case ND_NUM:
        case ND_BOOL:
        case ND_GVAR:
            return chain_scalar(n->type);
        case ND_LVAR:
            return !lambda || n->offset == layout_param_offset(0)
                || (lambda->nparams == 2 && n->offset == layout_param_offset(1));
        case ND_CAPVAR: {
            if (!lambda) {
                return chain_scalar(n->type);
            }
            Capture* c = chain_capture(lambda, n->offset);
            return c && !c->by_ref && (!c->src_is_env || c->src_cap) && chain_scalar(c->type);
        }
        case ND_TINDEX:
            return chain_scalar(n->type) && tuple_inline_eligible(n->left_child->type)
                && chain_total(n->left_child, lambda);
        case ND_CONDITIONAL:
            return chain_total(n->cond, lambda) && chain_total(n->then, lambda)
                && chain_total(n->els, lambda);
        case ND_UNARY:
            return (n->op.unop == OP_NOT || n->op.unop == OP_BITNOT
                    || n->op.unop == OP_POPCOUNT || n->op.unop == OP_CTZ)
                && chain_total(n->left_child, lambda);
        case ND_BINOP:
            if (!chain_scalar(n->left_child->type) || !chain_scalar(n->right_child->type)
                    || !chain_total(n->left_child, lambda) || !chain_total(n->right_child, lambda)) {
                return false;
            }
            switch (n->op.binop) {
                case OP_ADD: case OP_SUB: case OP_MUL:
                    // Ordinary arithmetic may trap on overflow in debug mode.
                    return !spell_debug_mode;
                case OP_DIV: case OP_MOD:
                    return n->right_child->kind == ND_NUM
                        && n->right_child->val != 0 && n->right_child->val != -1;
                case OP_EQ: case OP_NE: case OP_LT: case OP_LE:
                case OP_AND: case OP_OR: case OP_BITAND: case OP_BITOR: case OP_BITXOR:
                case OP_WADD: case OP_WSUB: case OP_WMUL:
                    return true;
                default:
                    return false;
            }
        default:
            return false;
    }
}

// param は要素の型。`(添え字, 要素)` を受ける 2 引数の形も認める
static bool chain_lambda(Node* value, Type* param, Type* result, ChainLambda* out) {
    if (!value || value->next || (value->kind != ND_LAMBDA && value->kind != ND_FUNCREF)) {
        return false;
    }
    Function* fn = value->func;
    if (!fn || !fn_body_checked(fn) || fn->klass || (fn->nparams != 1 && fn->nparams != 2)
            || !type_strict_equals(fn->return_type, result) || !effect_fn_writes_nothing(fn)) {
        return false;
    }
    if (fn->nparams == 2 && (fn->param_borrow[0] == BORROW_RW
            || !type_strict_equals(fn->param_types[0], &ty_int))) {
        return false;
    }
    if (fn->param_borrow[fn->nparams - 1] == BORROW_RW
            || !type_strict_equals(fn->param_types[fn->nparams - 1], param)) {
        return false;
    }
    for (Capture* c = fn->captures; c; c = c->next) {
        if (c->by_ref || !chain_scalar(c->type)) {
            return false;
        }
    }
    Node* ret = fn->body;
    if (!ret || ret->kind != ND_RETURN || ret->next || !chain_total(ret->left_child, fn)
            || !type_strict_equals(ret->left_child->type, result)) {
        return false;
    }
    *out = (ChainLambda){ret->left_child, fn};
    return true;
}

static bool chain_method(Node* n, const char* name) {
    return n->kind == ND_MCALL && n->func && n->func->from_prelude
        && n->left_child && n->left_child->type && n->left_child->type->kind == TY_ARRAY
        && n->func->len == (int)strlen(name) && !memcmp(n->func->name, name, n->func->len);
}

// sum_zero_wrap lowers a standard [int].sum into a block containing
// the wrapping runtime reduction. Its receiver is the first assignment.
static Node* chain_end(Node* n, ChainOp* op) {
    if (n->kind == ND_BLOCK && n->body && n->body->kind == ND_ASSIGN) {
        Node* sum = n->body->next;
        if (sum && sum->kind == ND_ASSIGN && sum->right_child
                && sum->right_child->builtin == BUILTIN_INT_ARRAY_SUM) {
            *op = CHAIN_SUM;
            return n->body->right_child;
        }
    }
    if (n->kind == ND_LEN) {
        *op = CHAIN_LEN;
    } else if (chain_method(n, "__sum_int")) {
        *op = CHAIN_SUM;
    } else if (chain_method(n, "min") && !n->args) {
        *op = CHAIN_MIN;
    } else if (chain_method(n, "max") && !n->args) {
        *op = CHAIN_MAX;
    } else if (chain_method(n, "any")) {
        *op = CHAIN_ANY;
    } else if (chain_method(n, "all")) {
        *op = CHAIN_ALL;
    } else if (chain_method(n, "count")) {
        *op = CHAIN_COUNT;
    } else if (chain_method(n, "count_if")) {
        *op = CHAIN_COUNT_IF;
    } else if (!n->result_unused && (chain_method(n, "map") || chain_method(n, "filter"))) {
        *op = CHAIN_ARRAY;
        return n;
    } else {
        return NULL;
    }
    return n->left_child;
}

static Node* chain_slot(int off, Type* type, Token* tok) {
    Node* n = create_node(ND_LVAR);
    n->offset = off;
    n->type = type;
    n->tok = tok;
    return n;
}

static Node* chain_assign(int off, Type* type, Node* value, Token* tok) {
    Node* n = create_node(ND_ASSIGN);
    n->left_child = chain_slot(off, type, tok);
    n->right_child = value;
    n->type = type;
    n->tok = tok;
    return n;
}

static int chain_temp(int* next) {
    int off = *next;
    *next = layout_next_frame_offset(off);
    return off;
}

// position は、2 引数の lambda の添え字引数へ差し込む値
static Node* chain_inline(Node* n, Function* lambda, Node* input, Node* position, bool masked) {
    Node* copy = create_node(n->kind);
    *copy = n->kind != ND_LVAR ? *n
        : lambda->nparams == 2 && n->offset == layout_param_offset(0) ? *position : *input;
    copy->next = NULL;
    if (n->kind == ND_LVAR) {
        return copy;
    } else if (n->kind == ND_CAPVAR) {
        Capture* c = chain_capture(lambda, n->offset);
        copy->kind = c->src_is_env ? ND_CAPVAR : ND_LVAR;
        copy->offset = c->src_is_env ? c->src_cap->env_offset : c->src_offset;
    }
    // A masked reduction can evaluate arithmetic on rejected elements. Use
    // wrapping operations there so an unused overflow cannot produce poison
    // that later feeds a filter. On accepted elements the defined results agree.
    if (masked && n->kind == ND_BINOP) {
        switch (n->op.binop) {
            case OP_ADD: copy->op.binop = OP_WADD; break;
            case OP_SUB: copy->op.binop = OP_WSUB; break;
            case OP_MUL: copy->op.binop = OP_WMUL; break;
            default: break;
        }
    }
    if (n->left_child) {
        copy->left_child = chain_inline(n->left_child, lambda, input, position, masked);
    }
    if (n->right_child) {
        copy->right_child = chain_inline(n->right_child, lambda, input, position, masked);
    }
    if (n->kind == ND_CONDITIONAL) {
        copy->cond = chain_inline(n->cond, lambda, input, position, masked);
        copy->then = chain_inline(n->then, lambda, input, position, masked);
        copy->els = chain_inline(n->els, lambda, input, position, masked);
    }
    return copy;
}

static Node* chain_block(Node* head, Type* type, Token* tok) {
    Node* block = create_node(ND_BLOCK);
    block->body = head;
    block->type = type;
    block->tok = tok;
    return block;
}

static Node* chain_select(Node* keep, Node* value, Token* tok) {
    Node* select = create_node(ND_CONDITIONAL);
    select->cond = keep;
    select->then = value;
    select->els = comp_fusion_num(0, tok);
    select->type = &ty_int;
    select->tok = tok;
    select->eager_select = true;
    return select;
}

static Node* chain_incr(int off, Node* amount, Token* tok) {
    return chain_assign(off, &ty_int, comp_fusion_binop(OP_WADD,
        chain_slot(off, &ty_int, tok), amount, &ty_int, tok), tok);
}

static Node* chain_len(int array, Type* type, Token* tok) {
    Node* len = create_node(ND_LEN);
    len->left_child = chain_slot(array, type, tok);
    len->type = &ty_int;
    len->tok = tok;
    return len;
}

static Node* chain_item(int array, int index, Type* type, Token* tok) {
    Node* item = create_node(ND_INDEX);
    item->left_child = chain_slot(array, type, tok);
    item->right_child = chain_slot(index, &ty_int, tok);
    item->type = type->elem;
    item->idx_trusted = true;
    item->tok = tok;
    return item;
}

static Node* chain_store(int acc, int index, Type* result, Node* value, bool filtered, Token* tok) {
    Node* store = create_node(filtered ? ND_APPEND : ND_ASSIGN);
    store->tok = tok;
    if (filtered) {
        store->left_child = chain_slot(acc, result, tok);
        store->args = value;
        store->append_free_old = true;
    } else {
        store->left_child = chain_item(acc, index, result, tok);
        store->right_child = value;
    }
    return store;
}

static void fuse_chain(Node* n, void* data) {
    int* next = data;
    ChainOp op;
    Node* recv = chain_end(n, &op);
    if (!recv || !recv->type || recv->type->kind != TY_ARRAY) {
        return;
    }
    Type* elem = recv->type->elem;
    // `sum(f)` は f が最後の map の段。f の入力にはタプルも使える
    bool sum_fn = op == CHAIN_SUM && n->kind == ND_MCALL && n->args;
    if (!sum_fn && (!chain_scalar(elem)
            || ((op == CHAIN_SUM || op == CHAIN_MIN || op == CHAIN_MAX) && elem->kind != TY_INT))) {
        return;
    }
    ChainLambda predicate = {0};
    if (op == CHAIN_COUNT) {
        if (!n->args || n->args->next || !chain_total(n->args, NULL)
                || !chain_scalar(n->args->type)) {
            return;
        }
    } else if (op == CHAIN_COUNT_IF || ((op == CHAIN_ANY || op == CHAIN_ALL) && n->args)) {
        if (!chain_lambda(n->args, elem, bool_type(), &predicate)) {
            return;
        }
    }

    ChainStage stages[64];
    int count = 0;
    bool filtered = false;
    Node* source = recv;
    if (sum_fn) {
        if (!chain_input(elem) || !chain_lambda(n->args, elem, &ty_int, &stages[0].lambda)) {
            return;
        }
        stages[count++].filter = false;
    }
    while (count < (int)(sizeof(stages) / sizeof(*stages))) {
        bool filter = chain_method(source, "filter");
        if (!filter && !chain_method(source, "map")) {
            break;
        }
        Type* in = source->left_child->type->elem;
        Type* out = source->type->elem;
        if (!chain_input(in) || !chain_input(out) || (!filter && !chain_scalar(out))
                || !chain_lambda(source->args, in, filter ? bool_type() : out, &stages[count].lambda)) {
            break;
        }
        stages[count++].filter = filter;
        filtered |= filter;
        source = source->left_child;
    }
    if (count < (op == CHAIN_ARRAY ? 2 : 1)) {
        return;
    }

    Token* tok = n->tok;
    int array = chain_temp(next);
    int index = chain_temp(next);
    int acc = chain_temp(next);
    Type* result = n->type;
    bool extreme = op == CHAIN_MIN || op == CHAIN_MAX;
    bool additive = op == CHAIN_SUM || op == CHAIN_LEN || op == CHAIN_COUNT || op == CHAIN_COUNT_IF;
    int seen = extreme ? chain_temp(next) : 0;
    int needle = op == CHAIN_COUNT ? chain_temp(next) : 0;
    Type* arr_type = source->type;
    Node* init = chain_assign(array, arr_type, source, tok);
    Node** setup = &init->next;
    if (needle) {
        *setup = chain_assign(needle, n->args->type, n->args, tok);
        setup = &(*setup)->next;
    }
    *setup = chain_assign(index, &ty_int, comp_fusion_num(0, tok), tok);
    setup = &(*setup)->next;
    long initial = op == CHAIN_MIN ? LONG_MAX : op == CHAIN_MAX ? LONG_MIN : op == CHAIN_ALL;
    Node* seed = comp_fusion_num(initial, tok);
    if (op == CHAIN_ARRAY) {
        seed = create_node(filtered ? ND_ARRAY : ND_NEWARRAY);
        seed->tok = tok;
        seed->type = result;
        if (!filtered) {
            seed->left_child = comp_fusion_num(0, tok);
            seed->right_child = chain_len(array, arr_type, tok);
        }
    }
    *setup = chain_assign(acc, result, seed, tok);
    setup = &(*setup)->next;
    if (extreme) {
        *setup = chain_assign(seen, &ty_int, comp_fusion_num(0, tok), tok);
        setup = &(*setup)->next;
    }

    // filter より後ろの段が受ける添え字は、そこまで残った要素の通し番号。
    // stages は後ろから実行する順に並んでいる
    int counters[65] = {0};
    bool counting = false;
    bool dropped = false;
    for (int i = count - 1; i >= -1; i--) {
        Function* fn = i >= 0 ? stages[i].lambda.fn : predicate.fn;
        if (dropped && fn && fn->nparams == 2) {
            counters[i + 1] = chain_temp(next);
            *setup = chain_assign(counters[i + 1], &ty_int, comp_fusion_num(0, tok), tok);
            setup = &(*setup)->next;
            counting = true;
        }
        dropped |= i >= 0 && stages[i].filter;
    }
    // カウンタを進める段があるときは、全要素を評価する形にしない
    bool selecting = additive && !counting;

    Node* loop = create_node(ND_WHILE);
    loop->tok = tok;
    loop->cond = comp_fusion_binop(OP_LT, chain_slot(index, &ty_int, tok),
        chain_len(array, arr_type, tok), bool_type(), tok);
    loop->inc = chain_incr(index, comp_fusion_num(1, tok), tok);
    *setup = loop;

    Node* item = chain_item(array, index, arr_type, tok);
    Node* body = chain_block(NULL, &ty_unknown, tok);
    loop->then = body;
    Node** tail = &body->body;
    Node* current = item;
    if (chain_scalar(item->type)) {
        int off = chain_temp(next);
        *tail = chain_assign(off, item->type, item, tok);
        tail = &(*tail)->next;
        current = chain_slot(off, item->type, tok);
    }
    Node* keep = NULL;
    for (int i = count - 1; i >= 0; i--) {
        int counter = counters[i + 1];
        Node* position = chain_slot(counter ? counter : index, &ty_int, tok);
        Node* value = chain_inline(stages[i].lambda.body, stages[i].lambda.fn, current,
            position, selecting && filtered);
        if (stages[i].filter) {
            if (counter) {
                // 添え字を読み終えてから進める
                int off = chain_temp(next);
                *tail = chain_assign(off, value->type, value, tok);
                tail = &(*tail)->next;
                value = chain_slot(off, value->type, tok);
                *tail = chain_incr(counter, comp_fusion_num(1, tok), tok);
                tail = &(*tail)->next;
            }
            if (selecting) {
                keep = keep ? comp_fusion_binop(OP_BITAND, keep, value, bool_type(), tok) : value;
            } else {
                Node* accepted = chain_block(NULL, &ty_unknown, tok);
                *tail = comp_fusion_if(value, accepted, tok);
                tail = &accepted->body;
            }
        } else {
            int off = chain_temp(next);
            *tail = chain_assign(off, value->type, value, tok);
            tail = &(*tail)->next;
            current = chain_slot(off, value->type, tok);
            if (counter) {
                *tail = chain_incr(counter, comp_fusion_num(1, tok), tok);
                tail = &(*tail)->next;
            }
        }
    }
    Node* value = current;
    Node* matched = NULL;
    if (predicate.fn) {
        int counter = counters[0];
        matched = chain_inline(predicate.body, predicate.fn, current,
            chain_slot(counter ? counter : index, &ty_int, tok), selecting && filtered);
        if (counter) {
            int off = chain_temp(next);
            *tail = chain_assign(off, matched->type, matched, tok);
            tail = &(*tail)->next;
            matched = chain_slot(off, matched->type, tok);
            *tail = chain_incr(counter, comp_fusion_num(1, tok), tok);
            tail = &(*tail)->next;
        }
    }
    if (op == CHAIN_ARRAY) {
        *tail = chain_store(acc, index, result, value, filtered, tok);
    } else if (additive) {
        Node* amount = keep ? keep : comp_fusion_num(1, tok);
        if (op == CHAIN_SUM) {
            amount = keep ? chain_select(keep, value, tok) : value;
        } else if (op == CHAIN_COUNT || op == CHAIN_COUNT_IF) {
            Node* match = op == CHAIN_COUNT
                ? comp_fusion_binop(OP_EQ, value, chain_slot(needle, n->args->type, tok), bool_type(), tok)
                : matched;
            amount = keep ? comp_fusion_binop(OP_BITAND, keep, match, bool_type(), tok) : match;
        }
        *tail = chain_incr(acc, amount, tok);
    } else if (extreme) {
        Node* best = chain_slot(acc, &ty_int, tok);
        Node* better = op == CHAIN_MIN
            ? comp_fusion_binop(OP_LT, value, best, bool_type(), tok)
            : comp_fusion_binop(OP_LT, best, value, bool_type(), tok);
        *tail = chain_assign(seen, &ty_int, comp_fusion_num(1, tok), tok);
        (*tail)->next = comp_fusion_if(better,
            chain_assign(acc, result, current, tok), tok);
    } else {
        Node* test = matched ? matched : value;
        if (op == CHAIN_ALL) {
            Node* neg = create_node(ND_UNARY);
            neg->type = bool_type();
            neg->tok = tok;
            neg->op.unop = OP_NOT;
            neg->left_child = test;
            test = neg;
        }
        Node* answer = chain_assign(acc, result, comp_fusion_num(op == CHAIN_ANY, tok), tok);
        answer->next = create_node(ND_BREAK);
        answer->next->tok = tok;
        *tail = comp_fusion_if(test, chain_block(answer, &ty_unknown, tok), tok);
    }

    Node* read = chain_slot(acc, result, tok);
    if (op == CHAIN_ARRAY) {
        read->move_read = true;
        read->transfer_kind = TRANSFER_OWNERSHIP;
    }
    loop->next = read;
    if (extreme) {
        const char* name = op == CHAIN_MIN ? "__empty_array_min" : "__empty_array_max";
        Node* error = create_node(ND_FUNCALL);
        error->tok = tok;
        error->name = (char*)name;
        error->len = (int)strlen(name);
        error->func = find_callable(NULL, error->name, error->len);
        error->type = &ty_int;
        loop->next = comp_fusion_if(comp_fusion_binop(OP_EQ, chain_slot(seen, &ty_int, tok),
            comp_fusion_num(0, tok), bool_type(), tok), error, tok);
        loop->next->next = read;
    }
    Node* block = chain_block(init, result, tok);
    block->comp_block = op == CHAIN_ARRAY;
    // A final map returns an exact-size array, including when its fused loop
    // had to append because an earlier filter made the size unknown.
    block->fit_array_capacity = block->comp_block && filtered && !stages[0].filter;
    if (temp_is_producer(source)) {
        DropVar* drop = calloc(1, sizeof(DropVar));
        drop->offset = array;
        drop->type = arr_type;
        block->scope_drops = drop;
    }
    block->next = n->next;
    block->result_unused = n->result_unused;
    *n = *block;
}

void fuse_array_chains(Function* fn) {
    if (!ctx_current()->reuse_temps || comp_fusion_disabled()) {
        return;
    }
    int next = layout_next_frame_offset(fn->stack_size);
    ast_walk_once(fn->body, fuse_chain, &next);
    fn->stack_size = layout_align_frame_bytes(next - layout_word_bytes());
}
