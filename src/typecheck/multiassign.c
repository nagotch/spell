#include "typecheck_internal.h"

// 複数代入・分解代入の対象位置に現れた `_` か（捨て葉の判定）。
// 対象位置の `_` は経路によらず常に捨て葉で、定義として数えず
// 書き込みもしない。したがって
// その後で `_` を読むと未定義変数エラーになる。単独代入の `_`
// （`_ = 5`）は対象外で、従来どおり通常の変数として扱う
bool is_discard_target(Node* t) {
    return t && (t->kind == ND_LVAR || t->kind == ND_GVAR)
        && t->name && t->len == 1 && t->name[0] == '_';
}

// 複数代入の束縛対象（変数）を読み取るノードを新しく作る。古い値の
// 退避用で、対象ノード自体は束縛の左辺として使うため共有しない
static Node* multi_target_read(Node* target) {
    Node* r = create_node(target->kind);
    r->offset = target->offset;
    r->name = target->name;
    r->len = target->len;
    r->type = target->type;
    r->tok = target->tok;
    return r;
}

static bool multi_needs_snapshot(Node** binds, int count) {
    for (int i = 0; i < count; i++) {
        Node* bind = binds[i];
        if (bind && (bind->kind != ND_ASSIGN
                || (bind->left_child->kind != ND_LVAR && bind->left_child->kind != ND_GVAR)
                || (type_is_owned_class(bind->left_child->type) && !is_str_type(bind->left_child->type))
                || place_borrow_kind(bind->left_child) == BORROW_RW)) {
            return true;
        }
    }
    return false;
}

bool multi_snapshot_type(Type* type) {
    return type && (type->kind == TY_ARRAY || type_is_owned_class(type)
        || (type->kind == TY_TUPLE && !tuple_inline_eligible(type)));
}

static void multi_snapshot_values(Node* values) {
    for (Node* s = values; s; s = s->next) {
        Node* value = s->right_child;
        if (multi_snapshot_type(value->type)) {
            s->right_child = bind_copy(value, value->type);
        }
    }
}

// 束縛対象（配列型の変数）の古い値を退避・解放する代入の列を作る
// （平坦な複数代入と分解代入で
// 共有するために切り出したもの）。save_base は隠しスロット群の
// 先頭オフセット。退避の意味は check_multiassign_flat 側のコメント
// を参照
static void build_multi_saves(Node* node, Node** binds, int nbinds, int save_base,
                              Node** saves_out, Node** frees_out) {
    Node* saves = NULL;
    Node** stail = &saves;
    Node* frees = NULL;
    Node** ftail = &frees;
    int* saved_off = calloc(nbinds > 0 ? nbinds : 1, sizeof(int));
    char** saved_name = calloc(nbinds > 0 ? nbinds : 1, sizeof(char*));
    int* saved_len = calloc(nbinds > 0 ? nbinds : 1, sizeof(int));
    bool* saved_global = calloc(nbinds > 0 ? nbinds : 1, sizeof(bool));
    int nsaved = 0;
    for (int i = 0; i < nbinds; i++) {
        Node* a = binds[i];
        if (!a || a->kind != ND_ASSIGN) {
            continue;
        }
        Node* t = a->left_child;
        if (!t || (t->kind != ND_LVAR && t->kind != ND_GVAR)
                || !t->type || (t->type->kind != TY_ARRAY && t->type->kind != TY_TUPLE && !is_str_type(t->type))
                || (t->kind == ND_LVAR && tuple_inline_eligible(t->type))) {
            continue;
        }
        bool dup = false;
        for (int j = 0; j < nsaved; j++) {
            if (saved_global[j] != (t->kind == ND_GVAR)) {
                continue;
            }
            if (saved_global[j]) {
                if (saved_len[j] == t->len
                        && !memcmp(saved_name[j], t->name, t->len)) {
                    dup = true;
                    break;
                }
            } else if (saved_off[j] == t->offset) {
                dup = true;
                break;
            }
        }
        if (dup) {
            continue;
        }
        saved_global[nsaved] = (t->kind == ND_GVAR);
        saved_off[nsaved] = t->offset;
        saved_name[nsaved] = t->name;
        saved_len[nsaved] = t->len;
        Node* sslot = create_node(ND_LVAR);
        sslot->offset = layout_frame_offset_after(save_base, nsaved);
        Node* sa = create_node(ND_ASSIGN);
        sa->left_child = sslot;
        sa->right_child = multi_target_read(t);
        sa->multi_save = true;
        sa->tok = node->tok;
        *stail = sa;
        stail = &sa->next;
        Node* fslot = create_node(ND_LVAR);
        fslot->offset = layout_frame_offset_after(save_base, nsaved);
        Node* fa = create_node(ND_ASSIGN);
        fa->left_child = fslot;
        Node* zero = create_node(ND_NUM);
        zero->val = 0;
        fa->right_child = zero;
        fa->multi_free = true;
        fa->mf_global = (t->kind == ND_GVAR);
        fa->mf_off = t->offset;
        fa->mf_name = t->name;
        fa->mf_len = t->len;
        fa->drop_depth = array_depth(t->type);
        // 解放側（codegen）が値の型で解放ヘルパーを選べるよう、
        // 退避スロットと解放ノードに対象の型を持たせる（
        // タプル型。要素にタプルを含む配列型も、
        // 型が無いと深さ 0 の汎用解放になり要素が漏れるため同様に）
        fslot->type = t->type;
        fa->type = t->type;
        fa->tok = node->tok;
        *ftail = fa;
        ftail = &fa->next;
        nsaved++;
    }
    free(saved_off);
    free(saved_name);
    free(saved_len);
    free(saved_global);
    *saves_out = saves;
    *frees_out = frees;
}

// 複数代入: 値を全部評価して一時置き場へ退避し、それから対象へ1つずつ代入する
static Type* check_multiassign_flat(Node* node) {
    int i = 0;
    for (Node* v = node->args; v; v = v->next, i++) {
        Type* vt = check_node(v);
        reject_void_value(v, vt);
        tc_set_slot_type(layout_frame_slot_index(layout_frame_offset_after(node->offset, i)), vt);
    }
    Node* head = NULL;
    Node** tail = &head;
    i = 0;
    for (Node* v = node->args; v; v = v->next, i++) {
        Node* slot = create_node(ND_LVAR);
        slot->offset = layout_frame_offset_after(node->offset, i);
        Node* a = create_node(ND_ASSIGN);
        a->left_child = slot;
        a->right_child = v;
        *tail = a;
        tail = &a->next;
    }
    // 束縛は先に全部作って検査する（退避と解放の合成を、束縛の前後に
    // 差し込むため）
    int n = node->array_len;
    Node** binds = calloc(n > 0 ? n : 1, sizeof(Node*));
    i = 0;
    for (Node* target = node->body; target; target = target->next, i++) {
        // 対象位置の `_` は捨て葉:
        // 束縛を作らない。捨てた値の解放は annot_multiassign が
        // 退避スロットをブロックの scope_drops へ登録して担う
        // （所有の判定は要約解析の後でないと確定しないため、検査
        // 時点では登録しない）
        if (is_discard_target(target)) {
            binds[i] = NULL;
            continue;
        }
        Node* slot = create_node(ND_LVAR);
        slot->offset = layout_frame_offset_after(node->offset, i);
        Node* a = create_node(ND_ASSIGN);
        a->left_child = target;
        a->right_child = slot;
        // Drop: 一時スロットが対象の現在の値を別名で
        // 持つため、この束縛では付け替えドロップをしない。古い値の
        // 解放は下の退避＋事後解放が担う
        a->multi_bind = true;
        // ループ分解の葉は単独ループ変数と同じ借用で、
        // 要素の成分をコピーせずそのまま借りる
        if (node->loop_unpack) {
            a->no_bind_copy = true;
        }
        check_node(a);
        binds[i] = a;
    }
    // Drop: 配列型の変数対象については、束縛の前に
    // 現在の値（ポインタ）を隠しスロットへ退避し、束縛が全部終わって
    // から退避した値を解放する。束縛はコピーで行われるため、古い値
    // そのものが新しい束縛に取り込まれることはなく（読み取られる
    // だけ）、束縛完了時点で退避した値はどこからも参照されていない。
    // 退避は右辺の評価（一時置き場への退避）が済んだ後なので、右辺の
    // 評価順は乱さない。同じ変数が対象に2回現れる場合は退避を1つに
    // まとめ、二重解放を避ける。解放の可否は後段解析が multi_free の
    // 印を見て、通常の付け替えドロップと同じ条件で判定する。
    // 添え字・フィールド・rw 引数がある場合は格納先が実行時に
    // 重なりうるため、右辺を独立させてから格納ごとに旧値を解放する。
    Node* saves = NULL;
    Node* frees = NULL;
    // ループ分解の葉は借用で、古い葉の値は容器の成分そのもの
    // （または前周の再束縛値）なので、退避・解放はしない
    // （単独ループ変数の付け替えと同じ扱い）
    node->multi_snapshot = !node->loop_unpack && multi_needs_snapshot(binds, n);
    if (node->multi_snapshot) {
        multi_snapshot_values(head);
    }
    if (node->save_offset != 0 && !node->loop_unpack && !node->multi_snapshot) {
        build_multi_saves(node, binds, n, node->save_offset, &saves, &frees);
    }
    *tail = saves;
    for (Node* s = saves; s; s = s->next) {
        tail = &s->next;
    }
    for (i = 0; i < n; i++) {
        if (!binds[i]) {
            continue;
        }
        *tail = binds[i];
        tail = &binds[i]->next;
    }
    free(binds);
    // 解放は本体の連鎖に入れず、ブロックの値（最後の束縛の値）を
    // 保ったまま codegen が本体の後に生成できるよう、別に持つ
    node->drop_frees = frees;
    node->multi_assign = true;
    node->kind = ND_BLOCK;
    node->body = head;
    return &ty_unknown;
}

// ---- 分解代入 ----
// 対象は木（葉＝従来の代入先、ND_TGROUP＝括弧グループ）で、値との
// 対応付けは再帰的に行う:
//   - 値の個数 ＝ その階層の対象の個数なら一対一に対応させ、
//     グループには対応する値を再帰的に分解する
//   - 値が1個で対象が2個以上なら、その1個をその階層へ分解する
// 分解できるのは Pos2 / Pos3 とタプル（要素数は静的に
// 決まるため個数違いはコンパイルエラー）と配列（長さは実行時に
// 検査し、合わなければその階層の書き込みを始める前に実行時
// エラー）だけ。それ以外はコンパイルエラー。値は平坦な形と同じく先に全部評価して一時
// 置き場へ退避し、分解対象は一時スロットへ1回だけ実体化してから
// 要素を取り出す（対象式を要素ごとに再評価しない）。全ての長さ
// 検査は束縛より前に置くため、検査に失敗した階層では書き込みは
// 一切始まらない（外側の階層の束縛も同様）

typedef struct {
    Node* stmt;         // ND_MULTIASSIGN 本体（位置と値スロットの基準）
    int ntargets_top;   // 最上位の対象数（エラーメッセージ用）
    int nvalues_top;    // 最上位の値の数（エラーメッセージ用）
    Node* pre;          // 前置文（コンテナ退避・長さ検査）の並び
    Node** pre_tail;
    Node** binds;       // 完成した束縛（ND_ASSIGN）の配列
    int nbinds;
    int binds_cap;
} UnpackCtx;

// 展開中の値の扱い（式ノードとその型）
typedef struct {
    Node* expr;
    Type* type;
} UnpackVal;

static void unpack_add_pre(UnpackCtx* u, Node* s) {
    *u->pre_tail = s;
    u->pre_tail = &s->next;
}

static void unpack_add_bind(UnpackCtx* u, Node* target, Node* rhs) {
    // `_` は捨て専用の葉: 束縛を作らない（個数検査には数え済み。
    // 要素の取り出し自体に副作用は無いため、作らないことで足りる）
    if (is_discard_target(target)) {
        return;
    }
    Node* a = create_node(ND_ASSIGN);
    a->left_child = target;
    a->right_child = rhs;
    a->tok = target->tok ? target->tok : u->stmt->tok;
    // Drop: 平坦な形の束縛と同じく、一時置き場が対象の
    // 現在の値を別名で持つため付け替えドロップはしない
    a->multi_bind = true;
    // ループ分解の葉は成分をコピーせず借りる
    if (u->stmt->loop_unpack) {
        a->no_bind_copy = true;
    }
    check_node(a);
    if (u->nbinds >= u->binds_cap) {
        u->binds_cap = u->binds_cap ? u->binds_cap * 2 : 16;
        u->binds = realloc(u->binds, u->binds_cap * sizeof(Node*));
    }
    u->binds[u->nbinds++] = a;
}

// 値をコンテナとして使える形にする。既にスロット読み（一時置き場
// や実体化済みのコンテナ）ならそのまま。要素式なら、ここで一度
// だけ検査してから一時スロットへ退避する文を前置し、スロット読み
// を返す（束縛の右辺として使う要素式は束縛側の check_node が
// 検査するため、二重に検査しないよう経路を分けている）
static UnpackVal unpack_materialize(UnpackCtx* u, UnpackVal v, Token* tok) {
    if (v.expr->kind == ND_LVAR || v.expr->kind == ND_GVAR) {
        return v;
    }
    Type* t = check_node(v.expr);
    int off = tc_temp_slot();
    unpack_add_pre(u, tc_slot_assign(off, v.expr, t, tok));
    UnpackVal r;
    r.expr = tc_slot_node(off, t, tok);
    r.type = t;
    return r;
}

// コンテナのスロット読みから要素を取り出す式（未検査。使う側が
// 束縛の check_node か unpack_materialize で一度だけ検査する）
static Node* unpack_index_expr(Node* cont_read, int i, Token* tok) {
    Node* num = create_node(ND_NUM);
    num->val = i;
    num->tok = tok;
    Node* idx = create_node(ND_INDEX);
    idx->left_child = cont_read;
    idx->right_child = num;
    idx->tok = tok;
    return idx;
}

// 配列の長さ検査: 専用ノード（ND_UNPACK_LEN）として置き、codegen
// が添え字の範囲外と同じ作法の実行時エラースタブへ飛ばす（prelude
// に文字列リテラルを足すと、使わないプログラムの生成物まで変わって
// しまうため、prelude 経由にはしない）
static Node* unpack_len_check(UnpackVal cont, int expected, Token* tok) {
    Node* chk = create_node(ND_UNPACK_LEN);
    chk->left_child = tc_slot_node(cont.expr->offset, cont.type, tok);
    chk->val = expected;
    chk->tok = tok;
    check_node(chk);
    return chk;
}

static void unpack_expand(UnpackCtx* u, Node* targets, UnpackVal* vals, int nvals);

// 値1個を対象の並びへ分解する。count_style は最上位の「値1個・
// 対象複数」の経路で、分解できない型なら従来の個数エラーを出す
static void unpack_into(UnpackCtx* u, UnpackVal v, Node* targets, bool count_style) {
    Token* tok = u->stmt->tok;
    int nt = 0;
    for (Node* t = targets; t; t = t->next) {
        nt++;
    }
    Type* vt = v.type;
    int dim = vt ? pos_dim(vt) : 0;
    if (dim > 0) {
        if (dim != nt) {
            error_node(v.expr, "`Pos%d`は%d個の要素を持ちますが、%d個の代入先へは分解できません", dim, dim, nt);
            return;
        }
        UnpackVal cont = unpack_materialize(u, v, tok);
        int i = 0;
        for (Node* t = targets; t; t = t->next, i++) {
            Node* elem = unpack_index_expr(tc_slot_node(cont.expr->offset, cont.type, tok), i, tok);
            UnpackVal ev;
            ev.expr = elem;
            ev.type = &ty_int;
            if (t->kind == ND_TGROUP) {
                unpack_expand(u, t->body, &ev, 1);
            } else {
                unpack_add_bind(u, t, elem);
            }
        }
        return;
    }
    if (vt && vt->kind == TY_TUPLE) {
        // タプル: 要素数は静的に決まるため、個数違いは
        // コンパイルエラー。要素読みは定数添え字（ND_TINDEX へ
        // 書き換わる）で取り出す
        if (vt->count != nt) {
            error_node(v.expr, "`%s`は%d個の要素を持ちますが、%d個の代入先へは分解できません", type_text(vt), vt->count, nt);
            return;
        }
        UnpackVal cont = unpack_materialize(u, v, tok);
        int i = 0;
        for (Node* t = targets; t; t = t->next, i++) {
            Node* elem = unpack_index_expr(tc_slot_node(cont.expr->offset, cont.type, tok), i, tok);
            UnpackVal ev;
            ev.expr = elem;
            ev.type = vt->elems[i];
            if (t->kind == ND_TGROUP) {
                unpack_expand(u, t->body, &ev, 1);
            } else {
                unpack_add_bind(u, t, elem);
            }
        }
        return;
    }
    if (vt && vt->kind == TY_ARRAY) {
        UnpackVal cont = unpack_materialize(u, v, tok);
        unpack_add_pre(u, unpack_len_check(cont, nt, tok));
        Type* et = elem_value_type(vt->elem);
        int i = 0;
        for (Node* t = targets; t; t = t->next, i++) {
            Node* elem = unpack_index_expr(tc_slot_node(cont.expr->offset, cont.type, tok), i, tok);
            UnpackVal ev;
            ev.expr = elem;
            ev.type = et;
            if (t->kind == ND_TGROUP) {
                unpack_expand(u, t->body, &ev, 1);
            } else {
                unpack_add_bind(u, t, elem);
            }
        }
        return;
    }
    if (count_style) {
        error_at(token_start(tok), token_end(tok), "代入先と値の個数が一致しません（代入先%d個、値%d個）", u->ntargets_top, u->nvalues_top);
    } else {
        error_node(v.expr, "型`%s`は分解できません（分解できるのは`Pos2` / `Pos3`、タプルと配列だけです）", vt ? type_text(vt) : "?");
    }
}

// 対象の並びと値の並びの対応付け
static void unpack_expand(UnpackCtx* u, Node* targets, UnpackVal* vals, int nvals) {
    int nt = 0;
    for (Node* t = targets; t; t = t->next) {
        nt++;
    }
    if (nvals == nt) {
        int i = 0;
        for (Node* t = targets; t; t = t->next, i++) {
            if (t->kind == ND_TGROUP) {
                unpack_expand(u, t->body, &vals[i], 1);
            } else {
                unpack_add_bind(u, t, vals[i].expr);
            }
        }
        return;
    }
    if (nvals == 1 && nt >= 2) {
        unpack_into(u, vals[0], targets, false);
        return;
    }
    // ここへ来るのは最上位の個数不一致だけ（入れ子の対応付けは
    // 上の2形に必ず収まる）
    error_at(token_start(u->stmt->tok), token_end(u->stmt->tok), "代入先と値の個数が一致しません（代入先%d個、値%d個）", u->ntargets_top, u->nvalues_top);
}

// 対象ツリーの葉の数（退避スロットの確保数に使う）
static int count_target_leaves(Node* t) {
    int n = 0;
    for (; t; t = t->next) {
        if (t->kind == ND_TGROUP) {
            n += count_target_leaves(t->body);
        } else {
            n++;
        }
    }
    return n;
}

// 分解代入を含む複数代入の検査。値の退避までは平坦な形と同じ作法で、
// その先は対象ツリーを再帰的に展開して平坦な束縛の列へ帰着させる
static Type* check_unpack_multiassign(Node* node, int ntargets, int nvalues) {
    Type** vtypes = calloc(nvalues > 0 ? nvalues : 1, sizeof(Type*));
    int i = 0;
    for (Node* v = node->args; v; v = v->next, i++) {
        Type* vt = check_node(v);
        reject_void_value(v, vt);
        tc_set_slot_type(layout_frame_slot_index(layout_frame_offset_after(node->offset, i)), vt);
        vtypes[i] = vt;
    }
    Node* head = NULL;
    Node** tail = &head;
    i = 0;
    for (Node* v = node->args; v; v = v->next, i++) {
        Node* slot = create_node(ND_LVAR);
        slot->offset = layout_frame_offset_after(node->offset, i);
        Node* a = create_node(ND_ASSIGN);
        a->left_child = slot;
        a->right_child = v;
        *tail = a;
        tail = &a->next;
    }
    UnpackCtx u;
    memset(&u, 0, sizeof(u));
    u.stmt = node;
    u.ntargets_top = ntargets;
    u.nvalues_top = nvalues;
    u.pre_tail = &u.pre;
    UnpackVal* vals = calloc(nvalues > 0 ? nvalues : 1, sizeof(UnpackVal));
    for (i = 0; i < nvalues; i++) {
        vals[i].expr = tc_slot_node(layout_frame_offset_after(node->offset, i), vtypes[i], node->tok);
        vals[i].type = vtypes[i];
    }
    // 最上位の「値1個・対象複数」は、その値が分解できる場合だけ
    // 分解代入になる。分解できない型なら従来の個数エラーにする
    // （parse はこの形の確定を型検査へ遅らせている）
    bool top_single_unpackable = false;
    if (nvalues == 1 && ntargets >= 2) {
        Type* vt = vtypes[0];
        int dim = vt ? pos_dim(vt) : 0;
        top_single_unpackable = dim > 0 || (vt && (vt->kind == TY_ARRAY || vt->kind == TY_TUPLE));
    }
    if (nvalues == 1 && ntargets >= 2 && !top_single_unpackable) {
        error_at(token_start(node->tok), token_end(node->tok), "代入先と値の個数が一致しません（代入先%d個、値%d個）", ntargets, nvalues);
        // 通常モードでは error_at は戻らない。キャプチャモードで
        // 戻ってきた場合は、値の退避だけのブロックに倒して続行する
        node->multi_assign = true;
        node->kind = ND_BLOCK;
        node->body = head;
        free(vals);
        free(vtypes);
        return &ty_unknown;
    }
    if (nvalues == 1 && ntargets >= 2) {
        unpack_into(&u, vals[0], node->body, true);
    } else {
        unpack_expand(&u, node->body, vals, nvalues);
    }
    free(vals);
    free(vtypes);
    // 退避・解放は平坦な形と同じ作法。隠しスロットは parse の確保
    // （値の個数分）では足りないため、型検査の一時枠から取る
    Node* saves = NULL;
    Node* frees = NULL;
    // ループ分解の葉は借用なので古い葉の値の退避・解放はしない
    // （平坦な形と同じ）
    node->multi_snapshot = !node->loop_unpack && multi_needs_snapshot(u.binds, u.nbinds);
    if (node->multi_snapshot) {
        multi_snapshot_values(head);
    }
    if (u.nbinds > 0 && !node->loop_unpack && !node->multi_snapshot) {
        int nleaves = count_target_leaves(node->body);
        int save_base = tc_temp_slot();
        for (int k = 1; k < nleaves; k++) {
            tc_temp_slot();
        }
        build_multi_saves(node, u.binds, u.nbinds, save_base, &saves, &frees);
    }
    *tail = u.pre;
    for (Node* s = u.pre; s; s = s->next) {
        tail = &s->next;
    }
    *tail = saves;
    for (Node* s = saves; s; s = s->next) {
        tail = &s->next;
    }
    for (i = 0; i < u.nbinds; i++) {
        *tail = u.binds[i];
        tail = &u.binds[i]->next;
    }
    free(u.binds);
    node->drop_frees = frees;
    node->multi_assign = true;
    node->kind = ND_BLOCK;
    node->body = head;
    return &ty_unknown;
}

// 複数代入の振り分け: グループを含まない平坦な形（個数一致）は
// 従来の経路、それ以外（対象グループ・値1個の分解候補）は分解代入
// の経路で検査する
Type* check_multiassign(Node* node) {
    int ntargets = 0;
    bool has_group = false;
    for (Node* t = node->body; t; t = t->next) {
        ntargets++;
        if (t->kind == ND_TGROUP) {
            has_group = true;
        }
    }
    int nvalues = 0;
    for (Node* v = node->args; v; v = v->next) {
        nvalues++;
    }
    Type* result;
    if (!has_group && nvalues == ntargets) {
        result = check_multiassign_flat(node);
    } else {
        result = check_unpack_multiassign(node, ntargets, nvalues);
    }
    // 値の検査が終わって初めて対象は初期化済みになる。
    // 右辺のラムダが対象自身を捕捉する形は check_lambda で止まる。
    // 書き換えで対象の連鎖が移っている場合に備え、元の対象も辿る
    for (Node* t = node->body; t; t = t->next) {
        tc_mark_assigned_target(t);
    }
    return result;
}
