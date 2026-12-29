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
    if (layout_frame_slot_index(acc_off) >= 0 && layout_frame_slot_index(acc_off) < 1024) {
        local_types[layout_frame_slot_index(acc_off)] = &ty_int;
    }
    int seen_off = -1;
    int tmp_off = -1;
    if (op == COMP_OP_MIN || op == COMP_OP_MAX) {
        // seen（蓄積回数）は min / max だけが使う（初回判定と空判定）。
        // sum は空でも 0 を返すため回数が要らない
        seen_off = tc_temp_slot();
        if (layout_frame_slot_index(seen_off) >= 0 && layout_frame_slot_index(seen_off) < 1024) {
            local_types[layout_frame_slot_index(seen_off)] = &ty_int;
        }
    }
    if (op == COMP_OP_MIN || op == COMP_OP_MAX) {
        tmp_off = tc_temp_slot();
        if (layout_frame_slot_index(tmp_off) >= 0 && layout_frame_slot_index(tmp_off) < 1024) {
            local_types[layout_frame_slot_index(tmp_off)] = &ty_int;
        }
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
