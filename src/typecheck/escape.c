#include "typecheck_internal.h"

// 式が「アドレス値」なら、その発生源（OP_ADDR ノード）を返す。
// アドレス ± int の形は透過する。それ以外は NULL
Node* addr_source(Node* e) {
    if (!e) {
        return NULL;
    }
    if (e->kind == ND_UNARY && e->op.unop == OP_ADDR) {
        return e;
    }
    if (e->kind == ND_BINOP && (e->op.binop == OP_ADD || e->op.binop == OP_SUB)) {
        Node* s = addr_source(e->left_child);
        if (s) {
            return s;
        }
        if (e->op.binop == OP_ADD) {
            return addr_source(e->right_child);
        }
    }
    return NULL;
}

// `&` の対象の所有者。ローカルなら *off（*gname は NULL）、
// グローバルなら *gname / *glen を設定して true を返す。フィールドや
// デリファレンス経由など、所有が変数スロットに閉じない形は false
// （指す先は変数のドロップ対象にならないため、汚染も不要）
bool addr_owner(Node* addr, int* off, char** gname, int* glen) {
    Node* t = addr->left_child;
    while (t && (t->kind == ND_INDEX || (t->kind == ND_MEMBER && !t->func))) {
        t = t->left_child;
    }
    if (!t) {
        return false;
    }
    if (t->kind == ND_LVAR && t->name) {
        *off = t->offset;
        *gname = NULL;
        return true;
    }
    if (t->kind == ND_GVAR && t->name) {
        *off = -1;
        *gname = t->name;
        *glen = t->len;
        return true;
    }
    return false;
}

// 引数の型が「被呼び出し側で束縛コピーがかかる」と保証するか。
// 配列型で中まで型が確定している場合だけ、プロローグのコピーが
// 値全体を独立させる。型不明を含む場合は内側が共有されうる
bool param_copies(Type* pt) {
    return pt && (pt->kind == TY_ARRAY || pt->kind == TY_TUPLE) && !type_has_unknown(pt);
}

// 呼び出しの引数 idx（メソッド・構築は self を除いた数え方）に
// 対応する引数の型。分からなければ NULL
Type* call_param_type(Node* call, int idx) {
    if (call->kind == ND_VCALL) {
        Type* lt = call->left_child ? call->left_child->type : NULL;
        if (lt && lt->kind == TY_FUNC && idx >= 0 && idx < lt->func_nparams) {
            return lt->func_params[idx];
        }
        return NULL;
    }
    Function* fn = call->func;
    if (!fn) {
        return NULL;
    }
    int pi = idx + ((call->kind == ND_MCALL || call->klass) ? 1 : 0);
    if (pi < 0 || pi >= MAX_PARAMS) {
        return NULL;
    }
    return fn->param_types[pi];
}

// 呼び出しの引数 idx へ渡したアドレスが、被呼び出し側で逃げるか。
// idx = -1 はメソッドのレシーバ（第0引数）。組み込みプリミティブは
// 値を保持しないため逃げない。関数値経由・extern・未解決は、
// 逃げる側に倒す
bool call_addr_escapes(Node* call, int idx) {
    if (call->builtin) {
        return false;
    }
    if (call->kind == ND_VCALL) {
        return true;
    }
    Function* fn = call->func;
    if (!fn) {
        return true;
    }
    int pi = idx + ((call->kind == ND_MCALL || call->klass) ? 1 : 0);
    if (pi < 0 || pi >= MAX_PARAMS) {
        return true;
    }
    int esc = fn->param_escape[pi];
    return esc == ESCAPE_YES || (esc == ESCAPE_RETURN && !call->result_unused);
}

// ---- エスケープ要約 ----
//
// 関数の引数の値が、関数の外へ逃げる（保存・返却・捕捉・逃がす
// 関数への受け渡し）かどうかを、引数ごとに求める。アドレス引数の
// 判定に使うが、値そのものの流れを追うため型は見ない（int の仮引数
// 経由で住所が洗浄されることはない: 受け渡しの連鎖のどこかで
// 型不明の引数に渡れば、そこでデリファレンス可能な住所として
// 扱われうるため、連鎖は全部たどる）

// 式が、追跡中のスロットの値そのもの（± int の演算越しを含む）か。
// ND_COPY は必ず独立した複製を作るので、元の値はそこで止まる
static bool is_tracked_value(Node* e, IntSet* slots) {
    if (!e) {
        return false;
    }
    if (e->kind == ND_LVAR) {
        return iset_has(slots, e->offset);
    }
    if (e->kind == ND_RANGESUM && e->val == 3) {
        return is_tracked_value(e->left_child, slots);
    }
    if (e->kind == ND_BINOP && (e->op.binop == OP_ADD || e->op.binop == OP_SUB)) {
        return is_tracked_value(e->left_child, slots)
            || is_tracked_value(e->right_child, slots);
    }
    return false;
}

typedef struct {
    IntSet* aliases;    // アドレスを保持するスロット（対象から伝播）
    bool escaped;       // 逃げが見つかった
    bool grew;          // 別名が増えた
    bool skip_return;   // return による逃げを数えない
} SummaryScan;

static void summary_scan_expr(Node* e, SummaryScan* sc, bool escape_pos);

// 場所（代入先・append 対象）の部分式をたどる。添え字の中の呼び出し
// などは通常の式として扱う
static void summary_scan_place(Node* n, SummaryScan* sc) {
    if (!n) {
        return;
    }
    if (n->kind == ND_INDEX) {
        summary_scan_place(n->left_child, sc);
        summary_scan_expr(n->right_child, sc, false);
        return;
    }
    if (n->kind == ND_MEMBER || n->kind == ND_UNARY) {
        summary_scan_expr(n->left_child, sc, false);
        return;
    }
    // LVAR / GVAR / CAPVAR は葉（読み取りではない）
}

// 文の並びをたどる
static void summary_scan_list(Node* n, SummaryScan* sc) {
    for (Node* m = n; m; m = m->next) {
        summary_scan_expr(m, sc, false);
    }
}

static void summary_scan_expr(Node* e, SummaryScan* sc, bool escape_pos) {
    if (!e || sc->escaped) {
        return;
    }
    if (escape_pos && is_tracked_value(e, sc->aliases)) {
        sc->escaped = true;
        return;
    }
    if (escape_pos && e->kind == ND_ASSIGN && e->right_child
            && is_tracked_value(e->right_child, sc->aliases)) {
        // 束縛式の値は、束縛式そのものが置かれた位置へも流れる
        // （連鎖比較の中間オペランド退避が、保持する演算子の
        // 引数になる形など）。ローカルへの別名伝播だけを見ると
        // この流れが漏れるため、エスケープ位置にある束縛式は
        // 右辺の追跡値をそのまま逃がしたものとして扱う
        sc->escaped = true;
        return;
    }
    switch (e->kind) {
        case ND_EXCHANGE_SLOTS: {
            Node* slots[] = {e->left_child, e->right_child};
            for (int i = 0; i < 2; i++) {
                Node* from = slots[i];
                Node* to = slots[1 - i];
                if (from->type->kind != TY_CLASS || !is_tracked_value(from, sc->aliases)) {
                    continue;
                }
                if (to->kind != ND_LVAR) {
                    sc->escaped = true;
                } else if (!iset_has(sc->aliases, to->offset)) {
                    iset_add(&sc->aliases, to->offset);
                    sc->grew = true;
                }
            }
            summary_scan_list(e->body, sc);
            return;
        }
        case ND_ASSIGN: {
            Node* t = e->left_child;
            if (t->kind == ND_LVAR) {
                // ローカルへの格納は別名の伝播（逃げではない）
                if (is_tracked_value(e->right_child, sc->aliases)
                        && !iset_has(sc->aliases, t->offset)) {
                    iset_add(&sc->aliases, t->offset);
                    sc->grew = true;
                }
                summary_scan_expr(e->right_child, sc, false);
            } else {
                // グローバル・フィールド・要素・捕捉変数への格納は逃げ
                summary_scan_expr(e->right_child, sc, true);
            }
            summary_scan_place(t, sc);
            return;
        }
        case ND_RETURN:
            summary_scan_expr(e->left_child, sc, !sc->skip_return);
            return;
        case ND_NEWARRAY:
            // [fill; n] の fill は全スロットで共有される格納
            summary_scan_expr(e->left_child, sc, true);
            summary_scan_expr(e->right_child, sc, false);
            return;
        case ND_FUNCALL:
        case ND_MCALL:
        case ND_VCALL: {
            if (e->kind == ND_MCALL) {
                // レシーバは第0引数として扱う
                summary_scan_expr(e->left_child, sc, call_addr_escapes(e, -1));
            } else if (e->kind == ND_VCALL) {
                summary_scan_expr(e->left_child, sc, false);
            }
            int i = 0;
            for (Node* a = e->args; a; a = a->next, i++) {
                // 束縛コピーされる引数は、呼び先が見るのが
                // 複製だけなので、保存・返却されても元の値は逃げない
                // （レシーバは借用なので対象外）
                bool esc = call_addr_escapes(e, i)
                    && !param_copies(call_param_type(e, i));
                summary_scan_expr(a, sc, esc);
            }
            return;
        }
        case ND_APPEND:
            // ヒープの配列への格納は逃げ
            summary_scan_expr(e->args, sc, true);
            summary_scan_place(e->left_child, sc);
            return;
        case ND_ARRAY:
        case ND_TUPLE:
        case ND_ENUM_MAKE:
            // 要素・成分・ペイロードは値の中へ格納され、値ごと外へ出うる
            for (Node* el = e->kind == ND_ARRAY ? e->body : e->args; el; el = el->next) {
                summary_scan_expr(el, sc, true);
            }
            return;
        case ND_LAMBDA:
            // 捕捉は環境への格納（逃げ）。本体は別の関数なので入らない
            for (Capture* c = e->captures; c; c = c->next) {
                if (!c->src_is_env && iset_has(sc->aliases, c->src_offset)) {
                    sc->escaped = true;
                    return;
                }
            }
            return;
        case ND_BLOCK: {
            Node* body = e->body;
            if (!body) {
                return;
            }
            if (!escape_pos) {
                summary_scan_list(body, sc);
                return;
            }
            // ブロックの値は最後の文の値
            Node* last = body;
            while (last->next) {
                last = last->next;
            }
            for (Node* s = body; s != last; s = s->next) {
                summary_scan_expr(s, sc, false);
            }
            summary_scan_expr(last, sc, true);
            return;
        }
        case ND_CONDITIONAL:
        case ND_IF:
            summary_scan_expr(e->cond, sc, false);
            summary_scan_expr(e->then, sc, escape_pos);
            summary_scan_expr(e->els, sc, escape_pos);
            return;
        case ND_RANGESUM:
            // 番兵化の包みは値をそのまま届ける
            summary_scan_expr(e->left_child, sc,
                e->val == 3 ? escape_pos : false);
            return;
        default:
            // その他の式では値はここで消費される。子を通常位置で辿る
            // （入れ子の呼び出し・代入はそれぞれの分岐で扱われる）
            summary_scan_expr(e->left_child, sc, false);
            summary_scan_expr(e->right_child, sc, false);
            summary_scan_expr(e->cond, sc, false);
            summary_scan_expr(e->then, sc, false);
            summary_scan_expr(e->els, sc, false);
            summary_scan_expr(e->init, sc, false);
            summary_scan_expr(e->inc, sc, false);
            summary_scan_list(e->body, sc);
            summary_scan_list(e->args, sc);
            return;
    }
}

static bool param_escapes(Function* fn, int pi, bool skip_return) {
    SummaryScan sc;
    sc.skip_return = skip_return;
    sc.aliases = NULL;
    sc.escaped = false;
    sc.grew = false;
    iset_add(&sc.aliases, layout_param_offset(pi));
    do {
        sc.grew = false;
        sc.escaped = false;
        summary_scan_list(fn->body, &sc);
    } while (sc.grew && !sc.escaped);
    while (sc.aliases) {
        IntSet* s = sc.aliases;
        sc.aliases = s->next;
        free(s);
    }
    return sc.escaped;
}

// fn の第 pi 引数についてエスケープ要約を求める
static int compute_param_escape(Function* fn, int pi) {
    if (!param_escapes(fn, pi, false)) {
        return ESCAPE_NO;
    }
    return param_escapes(fn, pi, true) ? ESCAPE_YES : ESCAPE_RETURN;
}

// 文の位置にある呼び出しに印を付ける。知らない形には入らない
static void mark_unused_results(Node* n) {
    for (; n; n = n->next) {
        switch (n->kind) {
            case ND_FUNCALL:
            case ND_MCALL:
                n->result_unused = true;
                break;
            case ND_BLOCK:
                if (!n->comp_block) {
                    mark_unused_results(n->body);
                }
                break;
            case ND_IF:
            case ND_WHILE:
                mark_unused_results(n->then);
                mark_unused_results(n->els);
                break;
            default:
                break;
        }
    }
}

static void compute_ret_owned(Function* prog);

void compute_summaries(Function* prog) {
    for (Function* fn = prog; fn; fn = fn->next) {
        if (fn_body_checked(fn)) {
            mark_unused_results(fn->body);
        }
    }
    bool changed = true;
    while (changed) {
        changed = false;
        for (Function* fn = prog; fn; fn = fn->next) {
            if (!fn_body_checked(fn)) {
                continue;
            }
            for (int pi = 0; pi < fn->nparams && pi < MAX_PARAMS; pi++) {
                if (fn->param_escape[pi] == ESCAPE_YES) {
                    continue;
                }
                int esc = compute_param_escape(fn, pi);
                if (esc > fn->param_escape[pi]) {
                    fn->param_escape[pi] = esc;
                    changed = true;
                }
            }
        }
    }
    // param_escape の確定後に returns_owned を求める
    compute_ret_owned(prog);
}

// ---- クラスインスタンスの「生成」判定と returns_owned 要約 ----

// 構築（コンストラクタ呼び出し）が生成として扱えるか。__init__ が
// self を保持（格納・返却・捕捉・保持する呼び出しへの受け渡し）する
// クラスの構築値は生成にしない（コンストラクタの門）。文字列
// リテラルの共有インスタンス（lit_id）は静的に共有されるため対象外
static bool construction_is_generation(Node* e) {
    if (e->kind != ND_FUNCALL || !e->klass || e->view_off || e->builtin) {
        return false;
    }
    if (e->lit_id != 0) {
        return false;
    }
    if (e->func) {
        return e->func->param_escape[0] == ESCAPE_NO;
    }
    // func が記録されていない構築は、check_construct が func に
    // __init__ を記録する作り上、__init__ を持たないクラスの構築
    // だけである。その場合は構築時に利用者コードが一切走らず、
    // self が公開されようがないため生成としてよい。それ以外の
    // 未解決は、正の証明が無い限り保守側（生成にしない）に倒す
    return !find_callable(e->klass, "__init__", 8);
}

// 式が「生成」を生むか: 門を通過した構築か、returns_owned 要約の
// 付いた呼び出しの戻り値。容器・フィールド・グローバルからの読み、
// 引数、共有キャッシュ、pop 結果、要約のない呼び出しの戻り値は
// 生成ではない（決して解放しない）
bool gen_is_generation_expr(Node* e) {
    if (e && e->kind == ND_RANGESUM && e->val == 3) {
        return gen_is_generation_expr(e->left_child);
    }
    if (!e || !e->type || e->type->kind != TY_CLASS) {
        return false;
    }
    if (is_str_type(e->type)) {
        // str の寿命は共有数が決める
        return false;
    }
    if (e->kind == ND_FUNCALL && e->klass) {
        return construction_is_generation(e);
    }
    if ((e->kind == ND_FUNCALL || e->kind == ND_MCALL) && e->func) {
        return e->func->ret_owned;
    }
    return false;
}

// 候補スロットの値がそのまま辿れる形か（SummaryScan と同じ追跡形）
static bool owned_is_tracked(Node* e, IntSet* aliases) {
    if (!e) {
        return false;
    }
    if (e->kind == ND_LVAR) {
        return iset_has(aliases, e->offset);
    }
    if (e->kind == ND_COPY
            || (e->kind == ND_RANGESUM && e->val == 3)) {
        return owned_is_tracked(e->left_child, aliases);
    }
    if (e->kind == ND_BINOP && (e->op.binop == OP_ADD || e->op.binop == OP_SUB)) {
        return owned_is_tracked(e->left_child, aliases)
            || owned_is_tracked(e->right_child, aliases);
    }
    return false;
}

// 候補値のエスケープ走査（SummaryScan の派生）。ND_RETURN で候補
// そのものを返す場合は移転として扱い、エスケープに数えない
typedef struct {
    IntSet* aliases;
    bool escaped;
} OwnedScan;

static void owned_scan_expr(Node* e, OwnedScan* sc, bool escape_pos);
static void owned_scan_list(Node* n, OwnedScan* sc);

static void owned_scan_place(Node* e, OwnedScan* sc) {
    if (!e) {
        return;
    }
    switch (e->kind) {
        case ND_INDEX:
            owned_scan_place(e->left_child, sc);
            owned_scan_expr(e->right_child, sc, false);
            return;
        case ND_MEMBER:
            owned_scan_place(e->left_child, sc);
            return;
        case ND_UNARY:
            if (e->op.unop == OP_DEREF) {
                owned_scan_expr(e->left_child, sc, false);
                return;
            }
            owned_scan_expr(e, sc, false);
            return;
        case ND_LVAR:
        case ND_GVAR:
        case ND_CAPVAR:
            return;
        default:
            owned_scan_expr(e, sc, false);
            return;
    }
}

static void owned_scan_expr(Node* e, OwnedScan* sc, bool escape_pos) {
    if (!e || sc->escaped) {
        return;
    }
    if (escape_pos && owned_is_tracked(e, sc->aliases)) {
        sc->escaped = true;
        return;
    }
    if (escape_pos && e->kind == ND_ASSIGN && e->right_child
            && owned_is_tracked(e->right_child, sc->aliases)) {
        // 束縛式の値は束縛式そのものの位置へも流れる（連鎖比較の
        // 中間オペランド退避が、保持する演算子の引数になる形
        // など）。summary_scan_expr と同じ扱い
        sc->escaped = true;
        return;
    }
    switch (e->kind) {
        case ND_BLOCK: {
            if (!escape_pos) {
                owned_scan_list(e->body, sc);
                return;
            }
            // ブロックの値は最後の文の値
            Node* last = e->body;
            if (!last) {
                return;
            }
            while (last->next) {
                last = last->next;
            }
            for (Node* s = e->body; s != last; s = s->next) {
                owned_scan_expr(s, sc, false);
            }
            owned_scan_expr(last, sc, true);
            return;
        }
        case ND_CONDITIONAL:
        case ND_IF:
            owned_scan_expr(e->cond, sc, false);
            owned_scan_expr(e->then, sc, escape_pos);
            owned_scan_expr(e->els, sc, escape_pos);
            return;
        case ND_RANGESUM:
            owned_scan_expr(e->left_child, sc,
                e->val == 3 ? escape_pos : false);
            return;
        case ND_EXCHANGE_SLOTS:
            // この要約は格納先ごとのフラグを持たないため、交換で
            // 追跡中の参照が移る場合は返り値の所有を保証しない。
            owned_scan_expr(e->left_child, sc, true);
            owned_scan_expr(e->right_child, sc, true);
            owned_scan_list(e->body, sc);
            return;
        case ND_ASSIGN: {
            Node* t = e->left_child;
            if (t && t->kind == ND_LVAR && !e->multi_bind) {
                owned_scan_place(t, sc);
                owned_scan_expr(e->right_child, sc, false);
                if (owned_is_tracked(e->right_child, sc->aliases)) {
                    iset_add(&sc->aliases, t->offset);
                }
            } else {
                owned_scan_place(t, sc);
                owned_scan_expr(e->right_child, sc, true);
            }
            return;
        }
        case ND_RETURN: {
            Node* c = e->left_child;
            if (c && owned_is_tracked(c, sc->aliases)) {
                // 候補そのものの返却は移転（エスケープではない）
                return;
            }
            owned_scan_expr(c, sc, true);
            return;
        }
        case ND_APPEND:
            owned_scan_place(e->left_child, sc);
            owned_scan_expr(e->args, sc, true);
            return;
        case ND_NEWARRAY:
            // fill は全スロットで共有される格納
            // （意味論）。候補が fill に現れたらエスケープとして扱う。
            // 個数側は通常の読み
            owned_scan_expr(e->left_child, sc, true);
            owned_scan_expr(e->right_child, sc, false);
            return;
        case ND_ARRAY:
        case ND_TUPLE:
        case ND_ENUM_MAKE:
            for (Node* a = e->kind == ND_ARRAY ? e->body : e->args; a; a = a->next) {
                owned_scan_expr(a, sc, true);
            }
            return;
        case ND_LAMBDA: {
            for (Capture* cap = e->captures; cap; cap = cap->next) {
                if (!cap->src_is_env
                        && iset_has(sc->aliases, cap->src_offset)) {
                    sc->escaped = true;
                    return;
                }
            }
            return;
        }
        case ND_FUNCALL:
        case ND_MCALL:
        case ND_VCALL: {
            if (e->kind == ND_MCALL) {
                owned_scan_expr(e->left_child, sc,
                    call_addr_escapes(e, -1));
            } else if (e->kind == ND_VCALL) {
                owned_scan_expr(e->left_child, sc, false);
            }
            int ai = 0;
            for (Node* a = e->args; a; a = a->next, ai++) {
                owned_scan_expr(a, sc, call_addr_escapes(e, ai));
            }
            return;
        }
        default:
            owned_scan_expr(e->left_child, sc, false);
            owned_scan_expr(e->right_child, sc, false);
            owned_scan_expr(e->cond, sc, false);
            owned_scan_expr(e->then, sc, false);
            owned_scan_expr(e->els, sc, false);
            owned_scan_expr(e->init, sc, false);
            owned_scan_expr(e->inc, sc, false);
            owned_scan_list(e->body, sc);
            owned_scan_list(e->args, sc);
            if (e->drop_frees) {
                owned_scan_list(e->drop_frees, sc);
            }
            return;
    }
}

static void owned_scan_list(Node* n, OwnedScan* sc) {
    for (Node* m = n; m; m = m->next) {
        owned_scan_expr(m, sc, false);
    }
}

// 文リストが全ての経路で return するか（保守的な構造判定。
// ループは数えない）
static bool owned_always_returns(Node* s) {
    if (!s) {
        return false;
    }
    if (s->next) {
        return owned_always_returns(s->next);
    }
    switch (s->kind) {
        case ND_RETURN:
            return true;
        case ND_BLOCK:
            return owned_always_returns(s->body);
        case ND_IF:
            return s->els && owned_always_returns(s->then)
                && owned_always_returns(s->els);
        default:
            return false;
    }
}

// 入場時コピーを省くには、引数自身の変更・流出と、
// 別名からの変更の両方を排除する。検査後の木の許可リストで証明する。
static bool implicit_ro_array(const Type* type) {
    if (!type || type->kind != TY_ARRAY) {
        return false;
    }
    do {
        type = type->elem;
    } while (type && type->kind == TY_ARRAY);
    return type && (type->kind == TY_INT || type->kind == TY_INF || type->kind == TY_CHAR);
}

static bool implicit_ro_read(const Function* fn, const Node* node) {
    if (!node || node->borrow_addr || node->move_read || node->gen_clear_off
            || node->scope_drops || node->drop_frees) {
        return false;
    }
    bool scalar = type_is_inline_scalar(node->type);
    switch (node->kind) {
        case ND_NUM:
        case ND_BOOL:
        case ND_INFLIT:
            return scalar;
        case ND_LVAR: {
            int i = layout_param_index(node->offset);
            if (i < 0 || i >= fn->nparams || node->offset != layout_param_offset(i)) {
                return false;
            }
            return (scalar && type_is_inline_scalar(fn->param_types[i]))
                || (implicit_ro_array(node->type) && implicit_ro_array(fn->param_types[i]));
        }
        case ND_LEN:
            return scalar && implicit_ro_array(node->left_child->type)
                && implicit_ro_read(fn, node->left_child);
        case ND_INDEX:
            return (scalar || implicit_ro_array(node->type))
                && implicit_ro_array(node->left_child->type)
                && type_is_inline_scalar(node->right_child->type)
                && implicit_ro_read(fn, node->left_child)
                && implicit_ro_read(fn, node->right_child);
        case ND_BINOP:
        case ND_SATOP:
        case ND_POW:
            return scalar && type_is_inline_scalar(node->left_child->type)
                && type_is_inline_scalar(node->right_child->type)
                && implicit_ro_read(fn, node->left_child)
                && implicit_ro_read(fn, node->right_child);
        case ND_UNARY:
            if (node->op.unop != OP_NOT && node->op.unop != OP_BITNOT) {
                return false;
            }
            // fall through
        case ND_WIDEN:
        case ND_TOINT:
            return scalar && type_is_inline_scalar(node->left_child->type)
                && implicit_ro_read(fn, node->left_child);
        case ND_CONDITIONAL:
            return scalar && type_is_inline_scalar(node->cond->type)
                && type_is_inline_scalar(node->then->type)
                && type_is_inline_scalar(node->els->type)
                && implicit_ro_read(fn, node->cond)
                && implicit_ro_read(fn, node->then)
                && implicit_ro_read(fn, node->els);
        default:
            return false;
    }
}

static bool implicit_ro_body(const Function* fn, const Node* node) {
    for (; node; node = node->next) {
        if (node->scope_drops || node->drop_frees) {
            return false;
        }
        switch (node->kind) {
            case ND_RETURN:
                if (node->ret_move_offset || !node->left_child
                        || !type_is_inline_scalar(node->left_child->type)
                        || !implicit_ro_read(fn, node->left_child)) {
                    return false;
                }
                break;
            case ND_IF:
                if (!type_is_inline_scalar(node->cond->type)
                        || !implicit_ro_read(fn, node->cond)
                        || !implicit_ro_body(fn, node->then)
                        || !implicit_ro_body(fn, node->els)) {
                    return false;
                }
                break;
            case ND_BLOCK:
                if (!implicit_ro_body(fn, node->body)) {
                    return false;
                }
                break;
            default:
                return false;
        }
    }
    return true;
}

// str 引数の読みが、共有数を持たなくてよい位置だけにあるか。持ち主は
// 呼び出し元で、この関数はどの場所も書き換えないので、呼び出し中は残る
static bool str_param_only_read(const Node* n, const Node* parent, int off) {
    for (; n; n = n->next) {
        if (n->kind == ND_LAMBDA) {
            for (Capture* c = n->captures; c; c = c->next) {
                if (!c->src_is_env && c->src_offset == off) {
                    return false;
                }
            }
        } else if (n->kind == ND_LVAR && n->offset == off) {
            if (n->move_read || !parent) {
                return false;
            }
            switch (parent->kind) {
                case ND_VCOPY:
                case ND_INDEX:
                    break;
                case ND_MEMBER:
                    break;
                case ND_MCALL:
                case ND_FUNCALL:
                case ND_VCALL:
                    if (parent->builtin == BUILTIN_STR_OWN || parent->builtin == BUILTIN_STR_APPEND
                            || parent->builtin == BUILTIN_STR_WRITEBACK) {
                        return false;
                    }
                    break;
                case ND_ASSIGN:
                    // 一時スロットへの借用だけを許す
                    if (parent->right_child != n || !parent->no_bind_copy
                            || parent->left_child->kind != ND_LVAR || parent->left_child->name) {
                        return false;
                    }
                    break;
                default:
                    return false;
            }
        }
        // for などを下ろした ND_BLOCK には、書き換え前のフィールドが残る
        if (n->kind == ND_BLOCK) {
            if (!str_param_only_read(n->body, NULL, off)) {
                return false;
            }
            continue;
        }
        const Node* kids[] = { n->left_child, n->right_child == n->args ? NULL : n->right_child,
            n->cond, n->then, n->els, n->init, n->inc, n->body, n->args, n->reresolve };
        for (int i = 0; i < (int)(sizeof(kids) / sizeof(kids[0])); i++) {
            // 文の列の中では、読みの値は使われない
            bool list = kids[i] && (i == 3 || i == 4 || i == 5 || i == 6 || i == 7);
            if (!str_param_only_read(kids[i], list ? NULL : n, off)) {
                return false;
            }
        }
    }
    return true;
}

static uint64_t implicit_ro_str_params(const Function* fn) {
    if (fn->is_lambda || !fn->name_tok || !effect_fn_writes_nothing((Function*)fn)) {
        return 0;
    }
    uint64_t params = 0;
    for (int i = fn->klass ? 1 : 0; i < fn->nparams && i < MAX_PARAMS; i++) {
        if (fn->param_borrow[i] == BORROW_NONE && fn->param_types[i] && is_str_type(fn->param_types[i])
                && str_param_only_read(fn->body, NULL, layout_param_offset(i))) {
            params |= 1ULL << i;
        }
    }
    return params;
}

static uint64_t implicit_ro_array_params(const Function* fn);

uint64_t implicit_ro_params(const Function* fn) {
    return implicit_ro_str_params(fn) | implicit_ro_array_params(fn);
}

static uint64_t implicit_ro_array_params(const Function* fn) {
    if (fn->klass || fn->is_lambda || !fn->name_tok
            || (fn->len == 4 && !memcmp(fn->name, "main", 4))
            || !type_is_inline_scalar(fn->return_type)) {
        return 0;
    }
    unsigned params = 0;
    for (int i = 0; i < fn->nparams; i++) {
        if (fn->param_borrow[i] == BORROW_RW) {
            return 0;
        }
        if (fn->param_borrow[i] == BORROW_NONE && implicit_ro_array(fn->param_types[i])) {
            params |= 1u << i;
        }
    }
    return params && owned_always_returns(fn->body) && implicit_ro_body(fn, fn->body)
        ? params : 0;
}

// 関数値呼び出しは実行時に借用する関数を指し得る。候補がある位置の
// 引数は呼び出し元に所有を残す。通常の直接呼び出しには宣言と要約を使う。
bool call_may_borrow(Function* prog, const Node* call, int index) {
    unsigned bit = 1u << index;
    if (call->kind != ND_VCALL) {
        const Function* fn = call->func;
        int pi = index + (call->kind == ND_MCALL || call->klass);
        return fn && pi < fn->nparams
            && (fn->param_borrow[pi] != BORROW_NONE || (fn->implicit_ro_params & (1ULL << pi)));
    }
    const Type* type = call->left_child->type;
    if (!type || type->kind != TY_FUNC) {
        return false;
    }
    for (const Function* fn = prog; fn; fn = fn->next) {
        if ((fn->implicit_ro_params & bit) && fn->nparams == type->func_nparams) {
            return true;
        }
    }
    return false;
}

void owned_collect_returns(Node* e, RetList** out) {
    if (!e) {
        return;
    }
    if (e->kind == ND_LAMBDA) {
        return;
    }
    if (e->kind == ND_RETURN) {
        RetList* r = calloc(1, sizeof(RetList));
        r->ret = e;
        r->next = *out;
        *out = r;
    }
    owned_collect_returns(e->left_child, out);
    owned_collect_returns(e->right_child, out);
    owned_collect_returns(e->cond, out);
    owned_collect_returns(e->then, out);
    owned_collect_returns(e->els, out);
    owned_collect_returns(e->init, out);
    owned_collect_returns(e->inc, out);
    owned_collect_returns(e->body, out);
    owned_collect_returns(e->args, out);
    owned_collect_returns(e->next, out);
    if (e->drop_frees) {
        owned_collect_returns(e->drop_frees, out);
    }
}

// 候補スロットへの束縛・アドレス取得を調べる走査
typedef struct {
    int slot;
    bool ok;         // 全ての束縛が生成束縛で、アドレス取得が無い
    bool any_bind;
} CandCheck;

static void cand_check_expr(Node* e, CandCheck* cc) {
    if (!e || !cc->ok) {
        return;
    }
    if (e->kind == ND_LAMBDA) {
        return;
    }
    if (e->kind == ND_UNARY && e->op.unop == OP_ADDR && !e->borrow_addr) {
        int off;
        char* gname;
        int glen;
        if (addr_owner(e, &off, &gname, &glen) && !gname
                && off == cc->slot) {
            cc->ok = false;
            return;
        }
    }
    if (e->kind == ND_ASSIGN && e->left_child
            && e->left_child->kind == ND_LVAR
            && e->left_child->offset == cc->slot) {
        if (e->multi_bind) {
            cc->ok = false;
            return;
        }
        cc->any_bind = true;
        if (!gen_is_generation_expr(e->right_child)) {
            cc->ok = false;
            return;
        }
    }
    cand_check_expr(e->left_child, cc);
    cand_check_expr(e->right_child, cc);
    cand_check_expr(e->cond, cc);
    cand_check_expr(e->then, cc);
    cand_check_expr(e->els, cc);
    cand_check_expr(e->init, cc);
    cand_check_expr(e->inc, cc);
    cand_check_expr(e->body, cc);
    cand_check_expr(e->args, cc);
    cand_check_expr(e->next, cc);
    if (e->drop_frees) {
        cand_check_expr(e->drop_frees, cc);
    }
}

// fn が returns_owned か判定する（現在の要約での単調判定）
static bool compute_ret_owned_one(Function* fn) {
    if (!owned_always_returns(fn->body)) {
        return false;
    }
    RetList* rets = NULL;
    owned_collect_returns(fn->body, &rets);
    if (!rets) {
        return false;
    }
    int cand = -1;
    for (RetList* r = rets; r; r = r->next) {
        Node* c = r->ret->left_child;
        if (!c) {
            return false;
        }
        if (c->kind == ND_VCOPY || gen_is_generation_expr(c)) {
            continue;
        }
        if (c->kind == ND_LVAR && c->offset > layout_param_area_bytes(fn->nparams)) {
            if (cand >= 0 && cand != c->offset) {
                return false;
            }
            cand = c->offset;
            continue;
        }
        return false;
    }
    if (cand < 0) {
        // 全ての return が構築か owned 呼び出し: 候補なしで owned
        return true;
    }
    CandCheck cc = { cand, true, false };
    cand_check_expr(fn->body, &cc);
    if (!cc.ok || !cc.any_bind) {
        return false;
    }
    OwnedScan sc = { NULL, false };
    iset_add(&sc.aliases, cand);
    owned_scan_list(fn->body, &sc);
    return !sc.escaped;
}

// returns_owned 要約の固定点。param_escape の確定後に呼ぶ
static void compute_ret_owned(Function* prog) {
    bool changed = true;
    while (changed) {
        changed = false;
        for (Function* fn = prog; fn; fn = fn->next) {
            if (!fn_body_checked(fn) || fn->ret_owned) {
                continue;
            }
            if (fn->klass && fn->len == 8
                    && !memcmp(fn->name, "__init__", 8)) {
                continue;
            }
            if (!fn->return_type || fn->return_type->kind != TY_CLASS) {
                continue;
            }
            if (compute_ret_owned_one(fn)) {
                fn->ret_owned = true;
                changed = true;
            }
        }
    }
}
