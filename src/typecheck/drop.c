#include "typecheck_internal.h"
#include "parse/parse_internal.h"
#include <limits.h>

// ---- Drop の後段解析 ----
//
// 全ての本体検査が終わった後に1回だけ走る。検査の書き換えで本体の
// 形が確定し、呼び出し先も解決済みになっていることが前提。やる事は:
//  1. エスケープ要約: 各関数のアドレス引数が外へ逃げるかを、
//     関数内の別名伝播と関数間の固定点で求める（fn->param_escape）
//  2. 汚染走査: 解放すると危ない変数を集める。汚染された変数は
//     付け替えでも関数終了でも解放しない（従来どおり漏れる）
//  3. 注釈: 安全と証明できた代入・append に解放を付け、各関数の
//     終了時ドロップ一覧（fn->drop_vars）を確定する
// 検査でエラーが出た本体（LSP のキャプチャ継続時）でも落ちないよう、
// 型や解決先が無いノードは保守側（解放しない）に倒す

static const void* iset_key(int v) {
    return (const void*)((intptr_t)v * 2 + 1);
}

bool iset_has(IntSet* s, int v) {
    if (s && s->index) {
        return ptr_map_get(s->index, iset_key(v)) != NULL;
    }
    for (; s; s = s->next) {
        if (s->v == v) {
            return true;
        }
    }
    return false;
}
void iset_add(IntSet** s, int v) {
    if (iset_has(*s, v)) {
        return;
    }
    IntSet* n = calloc(1, sizeof(IntSet));
    n->v = v;
    n->next = *s;
    n->count = *s ? (*s)->count + 1 : 1;
    n->index = *s ? (*s)->index : NULL;
    if (n->index) {
        ptr_map_put(n->index, iset_key(v), n);
    } else if (n->count > 16) {
        n->index = calloc(1, sizeof(PtrMap));
        for (IntSet* e = n; e; e = e->next) {
            ptr_map_put(n->index, iset_key(e->v), e);
        }
    }
    *s = n;
}

void iset_free(IntSet* s) {
    if (s && s->index) {
        ptr_map_free(s->index);
        free(s->index);
    }
    while (s) {
        IntSet* next = s->next;
        free(s);
        s = next;
    }
}

typedef struct NameSet NameSet;
struct NameSet {
    char* name;
    int len;
    NameSet* next;
};
static bool nset_has(NameSet* s, char* name, int len) {
    for (; s; s = s->next) {
        if (s->len == len && !memcmp(s->name, name, len)) {
            return true;
        }
    }
    return false;
}
static void nset_add(NameSet** s, char* name, int len) {
    if (nset_has(*s, name, len)) {
        return;
    }
    NameSet* n = calloc(1, sizeof(NameSet));
    n->name = name;
    n->len = len;
    n->next = *s;
    *s = n;
}

// 関数ごとの汚染スロットと、プログラム全体の汚染グローバル
typedef struct FnTaint FnTaint;
struct FnTaint {
    Function* fn;
    IntSet* slots;
    // slots のうち、`rw` の捕捉以外の事由があるもの（値が共有されうる）
    IntSet* shared;
    FnTaint* next;
};
static FnTaint* fn_taints;
static NameSet* tainted_globals;

bool global_is_tainted(char* name, int len) {
    return nset_has(tainted_globals, name, len);
}

static FnTaint* taint_of(Function* fn) {
    for (FnTaint* t = fn_taints; t; t = t->next) {
        if (t->fn == fn) {
            return t;
        }
    }
    FnTaint* t = calloc(1, sizeof(FnTaint));
    t->fn = fn;
    t->next = fn_taints;
    fn_taints = t;
    return t;
}

IntSet** taint_slots_of(Function* fn) {
    return &taint_of(fn)->slots;
}

static void taint_shared_slot(Function* fn, int offset) {
    FnTaint* t = taint_of(fn);
    iset_add(&t->slots, offset);
    iset_add(&t->shared, offset);
}

// 場所の読み取り（変数・要素・フィールド）の根の所有者。仕組みは
// addr_owner と同じ。捕捉変数や特定できない形は false
static bool place_owner(Node* e, int* off, char** gname, int* glen) {
    while (e && (e->kind == ND_INDEX || (e->kind == ND_MEMBER && !e->func)
            || (e->kind == ND_RANGESUM && e->val == 3))) {
        e = e->left_child;
    }
    if (!e) {
        return false;
    }
    if (e->kind == ND_LVAR && e->name) {
        *off = e->offset;
        *gname = NULL;
        return true;
    }
    if (e->kind == ND_GVAR && e->name) {
        *off = -1;
        *gname = e->name;
        *glen = e->len;
        return true;
    }
    return false;
}

// 式が「場所の読み取り」か（所有のある値がそのまま渡る形か）
static bool is_place_read(Node* e) {
    if (!e) {
        return false;
    }
    if (e->kind == ND_RANGESUM && e->val == 3) {
        return is_place_read(e->left_child);
    }
    switch (e->kind) {
        case ND_LVAR:
        case ND_GVAR:
        case ND_CAPVAR:
        case ND_INDEX:
            return true;
        case ND_MEMBER:
            return !e->func;
        default:
            return false;
    }
}

// temp_offset == 0 フォールバック由来の boundary_box を
// 生み出す式であれば元のタプル型を返す
static Type* expr_boundary_box_type(Node* e) {
    if (!e) {
        return NULL;
    }
    if (e->kind == ND_RANGESUM && e->val == 3) {
        return expr_boundary_box_type(e->left_child);
    }
    if (e->kind == ND_FUNCALL || e->kind == ND_MCALL || e->kind == ND_VCALL
            || (e->kind == ND_MEMBER && e->func)) {
        if (e->kind == ND_FUNCALL && (e->klass || e->builtin || e->lit_id > 0
                || (e->debug_call && !spell_debug_mode))) {
            return NULL;
        }
        if (e->temp_offset) {
            return NULL;
        }
        Type* ret = NULL;
        if (e->kind == ND_VCALL) {
            Type* lt = e->left_child ? e->left_child->type : NULL;
            if (lt && lt->kind == TY_FUNC) {
                ret = lt->func_ret;
            }
        } else if (e->func) {
            ret = e->func->return_type;
        }
        if (tuple_inline_eligible(ret)) {
            return ret;
        }
        if (e->kind != ND_VCALL && e->func && e->func->ret_boundary_box) {
            return e->func->ret_boundary_box;
        }
    }
    return NULL;
}

// 束縛される右辺が「束縛先が単独で所有する新しい値」か。ND_COPY
// 化済み・リテラル・[fill; n]・組み込みの生成物は常に所有。呼び出し
// 結果は、戻り型が配列と確定している場合だけ所有（被呼び出し側の
// 戻り値コピー／所有移転で独立性が保証されるため）。それ以外は
// 他と共有されうるので所有でない
static bool rhs_is_owned_fresh(Node* e) {
    if (!e) {
        return false;
    }
    if (e->kind == ND_RANGESUM && e->val == 3) {
        return rhs_is_owned_fresh(e->left_child);
    }
    if (expr_boundary_box_type(e)) {
        return true;
    }
    if (e->builtin || e->own_recv) {
        return true;
    }
    switch (e->kind) {
        case ND_CONDITIONAL:
        case ND_COPY:
        case ND_TCOPY:
        case ND_TBOX:
        case ND_TUPLE:
        case ND_ARRAY:
        case ND_NEWARRAY:
            return true;
        case ND_BLOCK:
            // 内包表記の書き換えブロック
            return e->comp_block;
        case ND_MEMBER:
            return expr_is_fresh(e);
        case ND_FUNCALL:
        case ND_MCALL:
            return e->func && e->func->return_type
                && (e->func->return_type->kind == TY_ARRAY
                    || e->func->return_type->kind == TY_TUPLE);
        case ND_VCALL: {
            Type* lt = e->left_child ? e->left_child->type : NULL;
            return lt && lt->kind == TY_FUNC && lt->func_ret
                && (lt->func_ret->kind == TY_ARRAY
                    || lt->func_ret->kind == TY_TUPLE);
        }
        default:
            return false;
    }
}

// 呼び出しが実際に str を返すか。`d[k] = v` の `__setitem__` 呼び出しは
// ノードの型が右辺の型でも戻り値が無いので、解放してはならない。
// 関数値の呼び出しと str の構築子は node の型のまま扱う
Type* checked_return_type(Function* fn);
static bool call_yields_str(Node* e) {
    if (!e->func || (e->kind == ND_FUNCALL && e->klass)) {
        return true;
    }
    return is_str_type(checked_return_type(e->func));
}

// str の場所へ入れてよい値か。共有数を1つ持つ（または不滅の）値だけが該当する。
// 借りた読みを受け取った変数は、解放すると他の持ち主の値を壊す
static bool str_value_owned(Node* e) {
    if (!e) {
        return false;
    }
    switch (e->kind) {
        case ND_VCOPY:
            return true;
        case ND_FUNCALL:
        case ND_MCALL:
        case ND_VCALL:
            return call_yields_str(e);
        case ND_MEMBER:
            return e->func != NULL && call_yields_str(e);
        case ND_CONDITIONAL:
            return str_value_owned(e->then) && str_value_owned(e->els);
        case ND_RANGESUM:
            return e->val == 3 && str_value_owned(e->left_child);
        case ND_BLOCK: {
            if (e->owned_result_block) {
                return true;
            }
            Node* last = e->body;
            while (last && last->next) {
                last = last->next;
            }
            return str_value_owned(last);
        }
        case ND_INDEX:
            // 1文字キャッシュは不滅
            return e->left_child->kind == ND_GVAR && e->left_child->len == 11
                && !memcmp(e->left_child->name, "__char_strs", 11);
        default:
            return false;
    }
}

// 解放の対象になる、新しい str を作る式か。不滅の値（リテラル・s[i]・chr）は
// 一時値として退避する必要がない
static bool str_temp_owned(Node* e) {
    switch (e->kind) {
        case ND_FUNCALL:
            if (e->lit_id > 0) {
                return false;
            }
            return call_yields_str(e) && !(e->func && e->func->from_prelude && !e->func->klass
                && e->func->len == 3 && !memcmp(e->func->name, "chr", 3));
        case ND_MCALL:
            return call_yields_str(e) && !(e->func && e->func->from_prelude && e->func->klass
                && is_str_type(e->left_child->type)
                && e->func->len == 11 && !memcmp(e->func->name, "__getitem__", 11));
        case ND_INDEX:
            return false;
        default:
            return str_value_owned(e);
    }
}

// 共有数を数える必要のない不滅の値（リテラル・1文字キャッシュ）か
static bool str_immortal_value(Node* e) {
    if (!e) {
        return false;
    }
    if (e->kind == ND_FUNCALL) {
        return e->lit_id > 0;
    }
    return e->kind == ND_INDEX && e->left_child->kind == ND_GVAR && e->left_child->len == 11
        && !memcmp(e->left_child->name, "__char_strs", 11);
}

// 不滅でない値が入りうるローカルを集める。ここに無い str は解放が要らない
static void collect_counted_str_slots(Node* n, IntSet** slots) {
    for (; n; n = n->next) {
        if (n->kind == ND_ASSIGN && n->left_child->kind == ND_LVAR && !str_immortal_value(n->right_child)) {
            iset_add(slots, n->left_child->offset);
        }
        if (n->kind == ND_UNARY && n->op.unop == OP_ADDR && n->left_child->kind == ND_LVAR) {
            iset_add(slots, n->left_child->offset);
        }
        if ((n->kind == ND_EXCHANGE || n->kind == ND_EXCHANGE_SLOTS) && n->left_child && n->right_child) {
            if (n->left_child->kind == ND_LVAR) {
                iset_add(slots, n->left_child->offset);
            }
            if (n->right_child->kind == ND_LVAR) {
                iset_add(slots, n->right_child->offset);
            }
        }
        if (n->kind == ND_LAMBDA) {
            for (Capture* c = n->captures; c; c = c->next) {
                if (!c->src_is_env) {
                    iset_add(slots, c->src_offset);
                }
            }
        }
        collect_counted_str_slots(n->left_child, slots);
        collect_counted_str_slots(n->right_child, slots);
        collect_counted_str_slots(n->cond, slots);
        collect_counted_str_slots(n->then, slots);
        collect_counted_str_slots(n->els, slots);
        collect_counted_str_slots(n->init, slots);
        collect_counted_str_slots(n->inc, slots);
        collect_counted_str_slots(n->body, slots);
        collect_counted_str_slots(n->args, slots);
    }
}

// str を渡された場所の値を受け取って（または手放して）返す組み込みか
static bool str_consumes_target(Node* e) {
    return e && (e->builtin == BUILTIN_STR_OWN || e->builtin == BUILTIN_STR_APPEND
        || e->builtin == BUILTIN_STR_WRITEBACK);
}

// str の名前付き変数への代入か
static bool is_str_var_assign(Node* n) {
    Node* t = n->left_child;
    return n->kind == ND_ASSIGN && t && (t->kind == ND_LVAR || t->kind == ND_GVAR) && t->name
        && (is_str_type(t->type) || (n->right_child && is_str_type(n->right_child->type)));
}


// fn の Drop 候補（最終型が配列の名前付きローカル・引数）かどうか
static bool is_drop_cand(Function* fn, int offset) {
    for (DropVar* dv = fn->drop_cands; dv; dv = dv->next) {
        if (dv->offset == offset) {
            return true;
        }
    }
    return false;
}

// ---- 汚染走査 ----
//
// 解放すると危ない変数を集める。汚染事由は:
//  - `&変数` / `&変数[...]` のアドレスが、保存・返却・捕捉されるか、
//    逃がす引数・関数値経由・extern へ渡る（直接の借用は除く）
//  - 型不明の値（他と共有されうる）を配列型の変数へ束縛した
//  - 所有のある配列値を、コピーが保証されない（型不明を含む）
//    引数へ渡した（被呼び出し側が別名で保持しうる）
// 汚染された変数は付け替えでも関数終了でも解放しない

typedef struct {
    Function* fn;
} TaintScan;

static void taint_scan_expr(Node* e, TaintScan* ts, bool addr_safe);
static void taint_scan_list(Node* n, TaintScan* ts);

static void taint_var(TaintScan* ts, int off, char* gname, int glen) {
    if (gname) {
        nset_add(&tainted_globals, gname, glen);
    } else {
        taint_shared_slot(ts->fn, off);
    }
}

// `&` の対象の部分式（添え字の中など）をたどる
static void taint_scan_addr_target(Node* t, TaintScan* ts) {
    if (!t) {
        return;
    }
    if (t->kind == ND_INDEX) {
        taint_scan_addr_target(t->left_child, ts);
        taint_scan_expr(t->right_child, ts, false);
        return;
    }
    if (t->kind == ND_MEMBER || t->kind == ND_UNARY) {
        taint_scan_expr(t->left_child, ts, false);
        return;
    }
    // LVAR / GVAR / CAPVAR は葉
}

static void taint_scan_place(Node* n, TaintScan* ts) {
    if (!n) {
        return;
    }
    if (n->kind == ND_INDEX) {
        taint_scan_place(n->left_child, ts);
        taint_scan_expr(n->right_child, ts, false);
        return;
    }
    if (n->kind == ND_MEMBER || n->kind == ND_UNARY) {
        taint_scan_expr(n->left_child, ts, false);
        return;
    }
}

static void taint_scan_list(Node* n, TaintScan* ts) {
    for (Node* m = n; m; m = m->next) {
        taint_scan_expr(m, ts, false);
    }
}

// addr_safe は「この位置に現れるアドレス値は借用で済む」かどうか
// （逃がさない引数への直接渡しと、デリファレンスの相手）。
// ± int の演算越しでも借用は借用のまま伝わる
static void taint_scan_expr(Node* e, TaintScan* ts, bool addr_safe) {
    if (!e) {
        return;
    }
    switch (e->kind) {
        case ND_UNARY: {
            if (e->op.unop == OP_ADDR) {
                // 借用引数への合成アドレス: 被呼び出し側の
                // 借用規律で逃がさないことが保証されるため、借用と
                // して扱い、所有者を汚染しない
                if (e->borrow_addr) {
                    taint_scan_addr_target(e->left_child, ts);
                    return;
                }
                if (!addr_safe) {
                    int off;
                    char* gname;
                    int glen;
                    if (addr_owner(e, &off, &gname, &glen)) {
                        taint_var(ts, off, gname, glen);
                    }
                }
                taint_scan_addr_target(e->left_child, ts);
                return;
            }
            if (e->op.unop == OP_DEREF) {
                // `*(&a + 8)` のような形は借用として扱う
                taint_scan_expr(e->left_child, ts, addr_source(e->left_child) != NULL);
                return;
            }
            taint_scan_expr(e->left_child, ts, false);
            return;
        }
        case ND_CONDITIONAL:
            taint_scan_expr(e->cond, ts, false);
            taint_scan_expr(e->then, ts, addr_safe);
            taint_scan_expr(e->els, ts, addr_safe);
            return;
        case ND_BINOP:
            if (e->op.binop == OP_ADD || e->op.binop == OP_SUB) {
                taint_scan_expr(e->left_child, ts, addr_safe);
                taint_scan_expr(e->right_child, ts, addr_safe);
            } else {
                taint_scan_expr(e->left_child, ts, false);
                taint_scan_expr(e->right_child, ts, false);
            }
            return;
        case ND_FUNCALL:
        case ND_MCALL:
        case ND_VCALL: {
            if (e->kind == ND_MCALL) {
                taint_scan_expr(e->left_child, ts, false);
            } else if (e->kind == ND_VCALL) {
                taint_scan_expr(e->left_child, ts, false);
            }
            int i = 0;
            for (Node* a = e->args; a; a = a->next, i++) {
                // 値渡しの汚染: コピーが保証されない引数へ、所有の
                // ある配列値（場所の読み取り）を渡すと、被呼び出し側が
                // 別名で保持しうる。型が int 等と確定している値は
                // 対象外（言葉として渡るだけで共有にならない）
                if (!e->builtin && !param_copies(call_param_type(e, i))
                        && !rhs_is_owned_fresh(a) && is_place_read(a)) {
                    Type* at = a->type;
                    if (!at || at->kind == TY_ARRAY || at->kind == TY_UNKNOWN) {
                        int off;
                        char* gname;
                        int glen = 0;
                        if (place_owner(a, &off, &gname, &glen)) {
                            taint_var(ts, off, gname, glen);
                        }
                    }
                }
                taint_scan_expr(a, ts, !call_addr_escapes(e, i));
            }
            return;
        }
        case ND_ASSIGN: {
            Node* t = e->left_child;
            // 束縛の汚染: 型不明の値（他と共有されうる）を配列型の
            // 変数へ入れると、その変数は共有先と運命を共にする
            if (e->bind_real && (t->kind == ND_LVAR || t->kind == ND_GVAR)) {
                bool array_var = false;
                if (t->kind == ND_LVAR && t->name) {
                    array_var = (t->type && t->type->kind == TY_ARRAY)
                        || is_drop_cand(ts->fn, t->offset);
                } else if (t->kind == ND_GVAR && t->name) {
                    Node probe;
                    memset(&probe, 0, sizeof(probe));
                    probe.name = t->name;
                    probe.len = t->len;
                    Type* gt = find_global_type(&probe);
                    array_var = (t->type && t->type->kind == TY_ARRAY)
                        || (gt && gt->kind == TY_ARRAY);
                }
                Type* rt = e->right_child ? e->right_child->type : NULL;
                if (array_var && !rhs_is_owned_fresh(e->right_child)
                        && (!rt || rt->kind == TY_UNKNOWN)) {
                    if (t->kind == ND_LVAR && t->name) {
                        taint_shared_slot(ts->fn, t->offset);
                    } else if (t->kind == ND_GVAR && t->name) {
                        nset_add(&tainted_globals, t->name, t->len);
                    }
                }
            }
            if (is_str_var_assign(e) && !e->multi_save && !e->multi_free
                    && !str_value_owned(e->right_child)) {
                if (t->kind == ND_LVAR) {
                    taint_shared_slot(ts->fn, t->offset);
                } else {
                    nset_add(&tainted_globals, t->name, t->len);
                }
            }
            taint_scan_expr(e->right_child, ts, false);
            taint_scan_place(t, ts);
            return;
        }
        case ND_APPEND:
            taint_scan_expr(e->args, ts, false);
            taint_scan_place(e->left_child, ts);
            return;
        case ND_LAMBDA:
            // 本体は別の関数。値コピーの捕捉は汚染事由にならないが、
            // `rw` で貸した変数は内側の関数が後から読み書きする
            for (Capture* c = e->captures; c; c = c->next) {
                if (c->by_ref && !c->src_is_env) {
                    iset_add(taint_slots_of(ts->fn), c->src_offset);
                }
            }
            return;
        case ND_RANGESUM:
            // 番兵化の包みは値をそのまま届ける
            taint_scan_expr(e->left_child, ts,
                e->val == 3 ? addr_safe : false);
            return;
        default:
            taint_scan_expr(e->left_child, ts, false);
            taint_scan_expr(e->right_child, ts, false);
            taint_scan_expr(e->cond, ts, false);
            taint_scan_expr(e->then, ts, false);
            taint_scan_expr(e->els, ts, false);
            taint_scan_expr(e->init, ts, false);
            taint_scan_expr(e->inc, ts, false);
            taint_scan_list(e->body, ts);
            taint_scan_list(e->args, ts);
            return;
    }
}

// ---- 注釈と確定 ----
//
// 終了時ドロップ一覧（fn->drop_vars）を候補から確定し（汚染・借用を
// 除く）、付け替えドロップと要素の上書きドロップ、append の成長
// 解放を、証明できたノードへだけ付ける。借用モードのループ本体の
// 中では、反復対象の根に対するドロップを付けない（ピンの仕組み）

typedef struct {
    Function* fn;
    IntSet* drop_slots;     // この関数の終了時ドロップ対象スロット
    IntSet* taints;         // この関数の汚染スロット
    IsolatedStore* isolated_stores; // 走査後に部分値を検査する代入
    Node* pins[32];
    int npins;
    // ピンが満杯で記録できなかった借用ループの本体を走査中である数。
    // 記録できていない反復対象への解放を避けるため、この間は部分木
    // 全体のドロップを禁止する（root_drop_blocked が見る）
    int unpinned;
} AnnotScan;

static bool global_droppable(char* name, int len) {
    if (nset_has(tainted_globals, name, len) || is_borrow_global(name, len)) {
        return false;
    }
    Node probe;
    memset(&probe, 0, sizeof(probe));
    probe.name = name;
    probe.len = len;
    Type* gt = find_global_type(&probe);
    return gt && (gt->kind == TY_ARRAY || gt->kind == TY_TUPLE || is_str_type(gt)
            || type_is_enum_class(gt))
        && !global_tuple_inline(&probe);
}

// ケースの終わりに、グローバルの現在の値を解放してよいか。汚染・借用の
// グローバルは安全側（解放しない）に倒す。解放の対象は、グローバルが
// 一意に所有する配列・非インラインのタプル・str・値クラスのインスタンス。
// 付け替え時の解放（global_droppable）と違い、ケースの本体が return した
// 後（そのケースの借用がすべて終わった時点）にだけ走るため、値クラスも
// 対象にできる
static bool case_reset_freeable(char* name, int len) {
    if (nset_has(tainted_globals, name, len) || is_borrow_global(name, len)) {
        return false;
    }
    Node probe;
    memset(&probe, 0, sizeof(probe));
    probe.name = name;
    probe.len = len;
    Type* gt = find_global_type(&probe);
    if (!gt) {
        return false;
    }
    if (gt->kind == TY_ARRAY || is_str_type(gt)) {
        return true;
    }
    if (gt->kind == TY_TUPLE) {
        return !global_tuple_inline(&probe);
    }
    return type_is_value_class(gt) || type_is_enum_class(gt);
}

void case_reset_finalize(void) {
    for (CaseResetVar* v = case_reset_vars; v; v = v->next) {
        v->free_it = case_reset_freeable(v->name, v->len);
    }
}

static bool root_is_pinned(AnnotScan* as, bool global, int off, char* name, int len) {
    for (int i = 0; i < as->npins; i++) {
        if ((as->pins[i]->kind == ND_GVAR) != global) {
            continue;
        }
        if (global) {
            if (as->pins[i]->len == len && !memcmp(as->pins[i]->name, name, len)) {
                return true;
            }
        } else if (as->pins[i]->offset == off) {
            return true;
        }
    }
    return false;
}

// その根へのドロップが現在の文脈で禁止されているか。ピン満杯で
// 反復対象を記録できていない借用ループの本体の中では、どの根が
// 反復対象か分からないため、全ての根を禁止側に倒す
static bool root_drop_blocked(AnnotScan* as, bool global, int off, char* name, int len) {
    if (as->unpinned > 0) {
        return true;
    }
    return root_is_pinned(as, global, off, name, len);
}

static bool rw_owns_slot(AnnotScan* as, int offset) {
    int i = layout_param_index(offset);
    return i >= 0 && i < as->fn->nparams && i < MAX_PARAMS
        && offset == layout_param_offset(i) && (as->fn->rw_exclusive >> i & 1);
}

// 場所（代入・append の対象）を根まで辿る。ND_INDEX とフィールド
// アクセス（メソッド参照でない ND_MEMBER）だけを降りる。経路に
// メンバを含むかどうかを has_member に返す
static Node* place_chain_root(Node* t, bool* has_member) {
    *has_member = false;
    Node* root = t;
    while (root->kind == ND_INDEX
            || (root->kind == ND_MEMBER && !root->func)) {
        if (root->kind == ND_MEMBER) {
            *has_member = true;
        }
        root = root->left_child;
    }
    return root;
}

// メンバを含む場所の根として認めるローカルか。
// クラス型の変数やメソッドの self は終了時ドロップ候補
// （drop_cands は配列型だけ）に入らないため、候補集合ではなく、
// drop_slots のフィルタから候補集合の条件だけを外した
// 「汚染されておらず、借用変数でもない」ことで判定する。
// 場所の現在の値はその場所が一意に所有する（フィールド・要素の
// 読み取りは常に複製を返すため、その値を指す別名は作れない）
// ので、根の値そのものの所有は問わない
static bool place_root_local_ok(AnnotScan* as, int off) {
    if (as->taints && iset_has(as->taints, off)) {
        return false;
    }
    return !is_borrow_local(as->fn, off);
}

// 根が解放の対象になりうる代入を控える。部分値の検査は走査後にまとめて行う
static void defer_isolated_store(AnnotScan* as, Node* assign, Node* root) {
    if (!root->type) {
        return;
    }
    bool eligible = root->type->kind == TY_ARRAY
        ? iset_has(as->drop_slots, root->offset)
        : type_is_value_class(root->type) && place_root_local_ok(as, root->offset);
    if (!eligible) {
        return;
    }
    IsolatedStore* s = malloc(sizeof(IsolatedStore));
    s->assign = assign;
    s->root = root;
    s->next = as->isolated_stores;
    as->isolated_stores = s;
}

// 配列クラス（array<T> / __array_ext<T, U> の実体）の書き換え可能な
// メソッドの self を根とする要素の場所か。self は
// 呼び出し側の配列を借りるため終了時ドロップ候補には入らないが、
// 配列の各要素はその配列が一意に所有する（要素の読み取りは常に
// 複製を返す）。メンバ経路（`self.vs[i] = v`）と同じ根拠で、
// 汚染されておらず借用変数でもなければ `self[i] = v` の旧要素を
// 解放する。これが無いと sort_by / sort_with の書き戻しや sort の
// 入れ替えが [[T]] や非インラインタプル要素で旧要素を毎回漏らす
static bool array_method_self_root_ok(AnnotScan* as, Node* root) {
    Function* fn = as->fn;
    if (!fn || !fn->klass || !fn->klass->type || fn->klass->type->kind != TY_ARRAY) {
        return false;
    }
    if (!root || root->kind != ND_LVAR || fn->nparams < 1
            || layout_param_index(root->offset) != 0
            || fn->param_borrow[0] != BORROW_NONE) {
        return false;
    }
    return place_root_local_ok(as, root->offset);
}

// メンバを含む場所の根として認めるグローバルか。
// global_droppable の型条件（グローバル自身が配列）は場所の所有
// とは無関係なので、汚染と借用だけを見る
static bool place_root_global_ok(char* name, int len) {
    return !nset_has(tainted_globals, name, len)
        && !is_borrow_global(name, len);
}

static void annot_scan(Node* n, AnnotScan* as);

static void annot_scan_children(Node* n, AnnotScan* as) {
    annot_scan(n->left_child, as);
    annot_scan(n->right_child, as);
    annot_scan(n->cond, as);
    annot_scan(n->then, as);
    annot_scan(n->els, as);
    annot_scan(n->init, as);
    annot_scan(n->inc, as);
    annot_scan(n->body, as);
    annot_scan(n->args, as);
}

// 複数代入の対象の同一性（ローカルはオフセット、グローバルは名前）
static bool multi_same_var(bool g1, int o1, char* n1, int l1,
                           bool g2, int o2, char* n2, int l2) {
    if (g1 != g2) {
        return false;
    }
    if (g1) {
        return l1 == l2 && !memcmp(n1, n2, l1);
    }
    return o1 == o2;
}

typedef struct {
    bool global;
    int off;
    char* name;
    int len;
    int save_off;
    Node* free_node;
    int refs;
} MultiOld;

// 部分木の中に、オフセット off のローカルスロットの読み取りが
// あるか（annot_multiassign の退避スロット消費判定用。ラムダ本体
// の中は別フレームなので入らない）
static bool multi_refs_offset(Node* n, int off) {
    if (!n || n->kind == ND_LAMBDA) {
        return false;
    }
    if (n->kind == ND_LVAR && n->offset == off) {
        return true;
    }
    return multi_refs_offset(n->left_child, off)
        || multi_refs_offset(n->right_child, off)
        || multi_refs_offset(n->cond, off)
        || multi_refs_offset(n->then, off)
        || multi_refs_offset(n->els, off)
        || multi_refs_offset(n->init, off)
        || multi_refs_offset(n->inc, off)
        || multi_refs_offset(n->body, off)
        || multi_refs_offset(n->args, off)
        || multi_refs_offset(n->named_args, off)
        || multi_refs_offset(n->next, off);
}

// 複数代入ブロックの後段処理: 束縛コピーを所有の移転（ムーブ）に
// 置き換えられる束縛を判定する。
//  - 一時スロットが右辺の評価で作られたばかりの値を持つ場合は、
//    一時スロットがその値を単独で所有しているのでムーブする
//  - 一時スロットが束縛対象自身の古い値と別名で、その値が右辺全体
//    でちょうど1回だけ現れる場合は、退避した古い値をムーブで
//    受け渡し、その古い値の解放を取り消す。受け渡しは、元の対象が
//    解放可能な場合（無汚染で、借用ループのピンでない）だけにする
// それ以外は従来どおり束縛コピーのままにする
// str 変数への代入に、前の値を手放す印を付ける
static void drop_old_str(Node* n, AnnotScan* as) {
    Node* t = n->left_child;
    if (!str_consumes_target(n->right_child)
            && (t->kind == ND_GVAR ? global_droppable(t->name, t->len)
                : (iset_has(as->drop_slots, t->offset) || rw_owns_slot(as, t->offset)))) {
        n->drop_old = true;
        // codegen は対象の型で解放ヘルパを選ぶ。合成した代入は型が空のことがある
        if (!is_str_type(t->type)) {
            t->type = n->right_child->type;
        }
    }
}

static void annot_loop_leaves(Node* n, AnnotScan* as) {
    for (; n; n = n->next) {
        if (is_str_var_assign(n)) {
            drop_old_str(n, as);
        } else if (n->kind == ND_BLOCK) {
            annot_loop_leaves(n->body, as);
        }
    }
}

static bool exchange_owns_slot(AnnotScan* as, Node* slot);

static bool same_multi_operand(Node* a, Node* b) {
    if (a->kind != b->kind) {
        return false;
    }
    switch (a->kind) {
        case ND_NUM:
            return a->val == b->val;
        case ND_LVAR:
            return a->offset == b->offset;
        case ND_GVAR:
            return a->len == b->len && !memcmp(a->name, b->name, a->len);
        default:
            return false;
    }
}

static bool multi_row_place(Node* n) {
    return n && n->kind == ND_INDEX && n->type && n->type->kind == TY_ARRAY
        && n->left_child->type && n->left_child->type->kind == TY_ARRAY
        && (n->left_child->kind == ND_LVAR || n->left_child->kind == ND_GVAR);
}

// 添え字が副作用を持たず、両方の行が同じ所有配列の中にある場合。
// RHS の順に場所を検査してから交換する。同じ場所でも所有は変わらない。
static bool multi_row_exchange(Node* block, AnnotScan* as) {
    Node* values[2];
    Node* places[2];
    Node* s = block->body;
    for (int i = 0; i < 2; i++, s = s->next) {
        if (!s || s->kind != ND_ASSIGN || s->bind_real || s->multi_bind
                || !s->right_child || s->right_child->kind != ND_COPY) {
            return false;
        }
        values[i] = s->right_child->left_child;
    }
    for (int i = 0; i < 2; i++, s = s->next) {
        if (!s || s->kind != ND_ASSIGN || !s->multi_bind) {
            return false;
        }
        places[i] = s->left_child;
    }
    Node* r0 = values[0];
    Node* r1 = values[1];
    Node* l0 = places[0];
    Node* l1 = places[1];
    if (s || !multi_row_place(r0) || !multi_row_place(r1)
            || !multi_row_place(l0) || !multi_row_place(l1)
            || !same_multi_operand(r0->left_child, r1->left_child)
            || !same_multi_operand(l1->left_child, r0->left_child)
            || !same_multi_operand(l0->left_child, r1->left_child)
            || !same_multi_operand(l1->right_child, r0->right_child)
            || !same_multi_operand(l0->right_child, r1->right_child)
            || !exchange_owns_slot(as, r0->left_child)) {
        return false;
    }
    Node* move = calloc(1, sizeof(Node));
    move->kind = ND_EXCHANGE_SLOTS;
    move->type = r1->type;
    move->tok = block->tok;
    move->left_child = r0;
    move->right_child = r1;
    r0->next = r1->next = NULL;
    block->body = move;
    block->args = NULL;
    return true;
}

static void annot_multiassign(Node* block, AnnotScan* as) {
    // ループ分解の葉は借用で、束縛コピーが無いため
    // ムーブ化の対象は無く、同名葉の重複束縛で先行する借用成分を
    // 解放してはいけない。退避スロットは隠し要素変数・添字
    // カウンタの読みを持つだけで生成値の所有も無い
    if (block->loop_unpack) {
        annot_loop_leaves(block->body, as);
        return;
    }
    int n = block->array_len;
    if (n <= 0) {
        return;
    }
    if (block->multi_snapshot && n == 2 && multi_row_exchange(block, as)) {
        return;
    }
    Node** temps = calloc(n, sizeof(Node*));
    Node** binds = calloc(n, sizeof(Node*));
    MultiOld* olds = calloc(n, sizeof(MultiOld));
    int ntemp = 0, nbind = 0, nold = 0;
    for (Node* s = block->body; s; s = s->next) {
        if (s->kind != ND_ASSIGN) {
            continue;
        }
        if (s->multi_bind) {
            if (nbind < n) {
                binds[nbind++] = s;
            }
        } else if (s->multi_save) {
            Node* r = s->right_child;
            if (!r || nold >= n) {
                continue;
            }
            MultiOld* o = &olds[nold++];
            o->global = (r->kind == ND_GVAR);
            o->off = r->offset;
            o->name = r->name;
            o->len = r->len;
            o->save_off = s->left_child ? s->left_child->offset : 0;
        } else if (!s->bind_real && s->left_child
                && s->left_child->kind == ND_LVAR) {
            if (ntemp < n) {
                temps[ntemp++] = s;
            }
        }
    }
    if (block->multi_snapshot) {
        // RHS は各式の評価時に確保済み。格納時点の旧値を各束縛で解放する。
        for (Node* s = block->body; s; s = s->next) {
            if (s->kind == ND_ASSIGN && s->multi_bind && multi_snapshot_type(s->left_child->type)
                    && !s->no_bind_copy) {
                s->multi_bind = false;
            }
        }
    }
    for (Node* f = block->drop_frees; f; f = f->next) {
        if (!f->multi_free) {
            continue;
        }
        for (int j = 0; j < nold; j++) {
            if (multi_same_var(olds[j].global, olds[j].off, olds[j].name,
                               olds[j].len, f->mf_global, f->mf_off,
                               f->mf_name, f->mf_len)) {
                olds[j].free_node = f;
                break;
            }
        }
    }
    // 右辺全体で、各対象の古い値が素の読み取りとして何回現れるか
    for (int k = 0; k < ntemp; k++) {
        Node* v = temps[k]->right_child;
        if (!v || (v->kind != ND_LVAR && v->kind != ND_GVAR)) {
            continue;
        }
        for (int j = 0; j < nold; j++) {
            if (multi_same_var(olds[j].global, olds[j].off, olds[j].name,
                               olds[j].len, v->kind == ND_GVAR, v->offset,
                               v->name, v->len)) {
                olds[j].refs++;
                break;
            }
        }
    }
    for (int k = 0; k < nbind; k++) {
        Node* b = binds[k];
        if (b->kind != ND_ASSIGN) {
            continue;
        }
        Node* rhs = b->right_child;
        if (!rhs || (rhs->kind != ND_COPY && !(block->multi_snapshot
                && (rhs->kind == ND_TCOPY || rhs->kind == ND_VCOPY)
                && multi_snapshot_type(rhs->type)))) {
            continue;
        }
        Node* core = rhs->left_child;
        if (!core || core->kind != ND_LVAR) {
            continue;
        }
        // 対応する退避は、束縛の並び順ではなく右辺スロットの
        // オフセットで引く（捨て葉 `_` の束縛が無いと、並び順では
        // 対応がずれるため）
        int ti = layout_frame_slot_index(core->offset - block->offset);
        if (ti < 0 || ti >= ntemp || !temps[ti]
                || !temps[ti]->left_child
                || temps[ti]->left_child->offset != core->offset) {
            continue;
        }
        Node* v = temps[ti]->right_child;
        if (!v) {
            continue;
        }
        if (rhs_is_owned_fresh(v) || (block->multi_snapshot && (temp_is_producer(v)
                || (is_str_type(v->type) && str_value_owned(v))))) {
            b->right_child = core;
            b->multi_move = true;
            b->transfer_kind = TRANSFER_OWNERSHIP;
            continue;
        }
        if ((v->kind != ND_LVAR && v->kind != ND_GVAR)
                || (b->left_child->kind != ND_LVAR
                    && b->left_child->kind != ND_GVAR)) {
            continue;
        }
        for (int j = 0; j < nold; j++) {
            if (!multi_same_var(olds[j].global, olds[j].off, olds[j].name,
                                olds[j].len, v->kind == ND_GVAR, v->offset,
                                v->name, v->len)) {
                continue;
            }
            if (olds[j].refs == 1) {
                bool eligible;
                if (olds[j].global) {
                    eligible = global_droppable(olds[j].name, olds[j].len)
                        && !root_drop_blocked(as, true, 0, olds[j].name,
                                              olds[j].len);
                } else {
                    eligible = iset_has(as->drop_slots, olds[j].off)
                        && !root_drop_blocked(as, false, olds[j].off,
                                              NULL, 0);
                }
                if (eligible) {
                    Node* rd = create_node(ND_LVAR);
                    rd->offset = olds[j].save_off;
                    rd->type = v->type;
                    rd->tok = b->tok;
                    b->right_child = rd;
                    b->multi_move = true;
                    b->transfer_kind = TRANSFER_OWNERSHIP;
                    if (olds[j].free_node) {
                        olds[j].free_node->multi_free = false;
                    }
                }
            }
            break;
        }
    }
    // 重複対象の上書きドロップ: 同じ変数が対象に2回以上現れる場合、
    // 2回目以降の束縛は、先行する束縛がスロットへ入れた値を上書き
    // する。複数代入の束縛は multi_bind のため付け替えドロップが
    // 付かず、その値が漏れていた。右辺は全て束縛前に評価され切って
    // おり、束縛と束縛の間にユーザーのコードは走らないため、先行
    // 束縛が入れた値はスロットが排他的に所有している（作りたての
    // ムーブ・コピー・退避した古い値のムーブのいずれでも）。通常の
    // 付け替えドロップと同じく、格納の直前に現在の値を解放する。
    // 退避した古い値をムーブで入れた場合はその退避の解放が取り消し
    // 済みなので、このドロップが唯一の解放になる。コピーで入れた
    // 場合はコピー元が退避の解放側で別途処理される（別の配列）
    for (int k = 0; !block->multi_snapshot && k < nbind; k++) {
        Node* b = binds[k];
        Node* t = b->left_child;
        if (!t || (t->kind != ND_LVAR && t->kind != ND_GVAR)
                || !t->type || (t->type->kind != TY_ARRAY && t->type->kind != TY_TUPLE
                    && !is_str_type(t->type))
                || (t->kind == ND_LVAR && tuple_inline_eligible(t->type))
                || (t->kind == ND_GVAR && global_tuple_inline(t))) {
            continue;
        }
        for (int j = 0; j < k; j++) {
            Node* pt = binds[j]->left_child;
            if (!pt || (pt->kind != ND_LVAR && pt->kind != ND_GVAR)) {
                continue;
            }
            if (multi_same_var(t->kind == ND_GVAR, t->offset, t->name,
                               t->len, pt->kind == ND_GVAR, pt->offset,
                               pt->name, pt->len)) {
                b->drop_old = true;
                b->drop_depth = array_depth(t->type);
                break;
            }
        }
    }
    // 退避スロットに残った生成値の解放: 捨て葉 `_` へ捨てた値や、
    // コピー束縛で消費された生成値は、退避スロットが所有したまま
    // 残るため、ブロックの scope_drops へ登録して解放する（文の
    // 一時値のドロップと同じ作法）。所有が移ったものは対象外で、
    // 移転の判定は型で分かれる: 配列の束縛はコピー（スロットに
    // 残る）かムーブ（移る）かだが、クラス実体の束縛は参照の
    // 受け渡しで、受け手のホルダが所有を引き継ぐため、束縛から
    // 参照された時点で移ったものとして扱う。スロットが所有して
    // いない場所読み（別名）は生成値でないため対象外。所有の
    // 判定（temp_is_producer）は要約解析の結果を使うため、この
    // 後段でだけ行う
    for (int j = 0; j < ntemp; j++) {
        Node* tv = temps[j]->right_child;
        if (!tv || !temps[j]->left_child
                || temps[j]->left_child->kind != ND_LVAR
                || !temp_is_producer(tv)
                || tuple_inline_eligible(tv->type)) {
            // インライン対象タプルの退避スロットは成分の複写を持ち、
            // 生成した箱は複写時点で解放済み
            continue;
        }
        int off = temps[j]->left_child->offset;
        bool referenced = false;
        bool moved = false;
        for (int k = 0; k < nbind; k++) {
            if (multi_refs_offset(binds[k]->right_child, off)) {
                referenced = true;
                if (binds[k]->multi_move) {
                    moved = true;
                }
            }
        }
        if (tv->type && tv->type->kind == TY_CLASS && !type_is_owned_class(tv->type)) {
            if (referenced) {
                continue;
            }
        } else if (moved) {
            continue;
        }
        DropVar* dv = calloc(1, sizeof(DropVar));
        dv->offset = off;
        dv->type = tv->type;
        dv->next = block->scope_drops;
        block->scope_drops = dv;
    }
    free(temps);
    free(binds);
    free(olds);
}

static bool exchange_owns_slot(AnnotScan* as, Node* slot) {
    if (slot->kind == ND_GVAR) {
        return global_droppable(slot->name, slot->len)
            && !root_drop_blocked(as, true, 0, slot->name, slot->len);
    }
    return (iset_has(as->drop_slots, slot->offset) || rw_owns_slot(as, slot->offset))
        && !root_drop_blocked(as, false, slot->offset, NULL, 0);
}

// 満杯なら、安全のためその部分木のドロップをすべて止める。
static bool push_loop_pins(Node* pin, Node** pins, int* count) {
    for (; pin; pin = pin->next) {
        if (*count == 32) {
            return true;
        }
        pins[(*count)++] = pin;
    }
    return false;
}

// ---- 配列の `+=` の追記化 ----
//
// `x = x.__add__(y)` の古いブロックを指す別名が無いと分かるときだけ、x の末尾へ
// その場で追記する。別名が無いことの根拠は、付け替えで古い値を解放してよい条件と
// 同じ。加えて、内側の関数へ `rw` で貸した変数（借り手は呼ばれている間しか
// 指さず、その間この代入は走らない）と、借用ループ変数の要素も追記にする

// 参照クラスを含みうる型か（そのフィールドは別の名前からも届く）
static bool type_reaches_shared(Type* t, int depth) {
    if (!t || depth > 8) {
        return true;
    }
    if (t->kind == TY_ARRAY) {
        return type_reaches_shared(t->elem, depth + 1);
    }
    if (t->kind == TY_TUPLE) {
        for (int i = 0; i < t->count; i++) {
            if (type_reaches_shared(t->elems[i], depth + 1)) {
                return true;
            }
        }
        return false;
    }
    return !(t->kind == TY_INT || t->kind == TY_INF || t->kind == TY_CHAR || t->kind == TY_FLOAT
        || t->kind == TY_I32 || t->kind == TY_U8 || is_str_type(t) || type_equals(t, bool_type()));
}

static int pin_count(AnnotScan* as, Node* root) {
    int count = 0;
    for (int i = 0; i < as->npins; i++) {
        Node* pin = as->pins[i];
        count += pin->kind == root->kind && (root->kind == ND_GVAR
            ? pin->len == root->len && !memcmp(pin->name, root->name, root->len)
            : pin->offset == root->offset);
    }
    return count;
}

static void annot_array_iadd(Node* n, AnnotScan* as) {
    if (!n->iadd_candidate) {
        return;
    }
    // 退避された基底をたどって、場所の根を求める
    Node* root = n->left_child;
    bool member = false, shared = false;
    while (root->kind == ND_INDEX || (root->kind == ND_MEMBER && !root->func)
            || (root->kind == ND_ASSIGN && root->no_bind_copy)) {
        if (root->kind == ND_ASSIGN) {
            root = root->right_child;
            continue;
        }
        if (root->kind == ND_MEMBER) {
            member = true;
            Type* owner = root->left_child->type;
            // str の実体は共有され、リテラルは静的領域にあるので、その場では足さない
            if (owner && is_str_type(owner)) {
                return;
            }
            shared |= !owner || !type_is_value_class(owner);
        }
        root = root->left_child;
    }
    if ((root->kind != ND_LVAR && root->kind != ND_GVAR && root->kind != ND_CAPVAR)
            || !root->name || as->unpinned > 0) {
        return;
    }
    bool direct = root == n->left_child;
    // 反復が参照クラスの中の配列を回っていると、別の名前が同じブロックを指しうる
    if (shared) {
        for (int i = 0; i < as->npins; i++) {
            if (type_reaches_shared(as->pins[i]->type, 0)) {
                return;
            }
        }
    }
    bool free_old = false;
    if (root->kind == ND_CAPVAR) {
        // 捕捉変数の反復は複製を回すので、この関数の中に借り手は無い
    } else if (root->kind == ND_GVAR ? is_borrow_global(root->name, root->len)
            : is_borrow_local(as->fn, root->offset)) {
        // ループ変数の指す要素。このループのほかに反復対象を回っていなければ、
        // ブロックを指すのは変数と要素の場所だけ（要素の場所は直後に格納し直す）
        if (!direct || !n->iadd_source || pin_count(as, root) > 0
                || pin_count(as, n->iadd_source) > 1) {
            return;
        }
    } else if (pin_count(as, root) > 0) {
        return;
    } else if (root->kind == ND_GVAR) {
        // rw 引数はグローバルの別名でありうる
        for (int i = 0; i < as->npins; i++) {
            if (as->pins[i]->kind == ND_LVAR && layout_param_index(as->pins[i]->offset) >= 0
                    && layout_param_index(as->pins[i]->offset) < as->fn->nparams) {
                return;
            }
        }
        free_old = member ? place_root_global_ok(root->name, root->len)
            : global_droppable(root->name, root->len);
        if (!free_old) {
            return;
        }
    } else {
        int pi = layout_param_index(root->offset);
        bool param = pi >= 0 && pi < as->fn->nparams;
        free_old = member ? place_root_local_ok(as, root->offset)
            : iset_has(as->drop_slots, root->offset) || rw_owns_slot(as, root->offset)
                || (!direct && array_method_self_root_ok(as, root));
        // `rw` の捕捉だけが理由で解放を控える変数は、追記はできる
        if (!free_old && (param || !as->taints || !iset_has(as->taints, root->offset)
                || iset_has(taint_of(as->fn)->shared, root->offset))) {
            return;
        }
    }
    n->iadd_inplace = true;
    n->right_child->iadd_inplace = true;
    // `rw self` が古いブロックの要素の場所を指したままかもしれない（append と同じ）
    n->iadd_free_old = free_old && !effect_slot_borrowed(n->left_child->type->elem);
    n->drop_old = false;
}

static void annot_scan(Node* n, AnnotScan* as) {
    if (!n) {
        return;
    }
    if (n->kind == ND_EXCHANGE_SLOTS && n->body) {
        if (exchange_owns_slot(as, n->left_child) && exchange_owns_slot(as, n->right_child)) {
            n->body = NULL;
        } else {
            n->kind = ND_BLOCK;
            n->left_child = n->right_child = NULL;
        }
    }
    if (n->loop_pins && (n->kind == ND_WHILE || n->kind == ND_BLOCK)) {
        if (n->kind == ND_WHILE) {
            annot_scan(n->cond, as);
        }
        int saved = as->npins;
        bool overflow = push_loop_pins(n->loop_pins, as->pins, &as->npins);
        as->unpinned += overflow;
        annot_scan(n->kind == ND_WHILE ? n->then : n->body, as);
        as->unpinned -= overflow;
        as->npins = saved;
        annot_scan(n->next, as);
        return;
    }
    if (n->kind == ND_BLOCK && n->multi_assign) {
        annot_multiassign(n, as);
    }
    if (n->kind == ND_ASSIGN && n->multi_free) {
        // 複数代入の事後解放: 元の束縛対象に対する通常の付け替え
        // ドロップと同じ条件（無汚染・借用ループのピンでないこと）
        // で判定する。drop_depth は合成時に設定済み
        if (n->mf_global) {
            if (root_drop_blocked(as, true, 0, n->mf_name, n->mf_len)) {
                n->drop_veto = true;
                n->drop_old = false;
            } else if (!n->drop_veto && global_droppable(n->mf_name, n->mf_len)) {
                n->drop_old = true;
            }
        } else {
            if (root_drop_blocked(as, false, n->mf_off, NULL, 0)) {
                n->drop_veto = true;
                n->drop_old = false;
            } else if (!n->drop_veto && iset_has(as->drop_slots, n->mf_off)) {
                n->drop_old = true;
            }
        }
    }
    if (is_str_var_assign(n) && !n->multi_bind && !n->multi_save && !n->multi_free) {
        drop_old_str(n, as);
    } else if (n->kind == ND_ASSIGN && n->bind_real && !n->multi_bind
            && !str_consumes_target(n->right_child)) {
        Node* t = n->left_child;
        if (t->kind == ND_LVAR && t->name) {
            // 付け替えドロップ: 終了時ドロップ対象の変数は、付け替え
            // 時点の値もそのスロットの所有である。ただし、その変数を
            // 反復中の借用ループの本体では解放しない（反復は開始時点
            // のブロックを読み続ける）
            if (root_drop_blocked(as, false, t->offset, NULL, 0)) {
                n->drop_veto = true;
                n->drop_old = false;
            } else if (!n->drop_veto && (iset_has(as->drop_slots, t->offset)
                    || rw_owns_slot(as, t->offset))) {
                n->drop_old = true;
                n->drop_depth = array_depth(t->type);
                if (!t->type || t->type->kind == TY_UNKNOWN) {
                    n->drop_box = true;
                }
            }
        } else if (t->kind == ND_GVAR && t->name) {
            if (root_drop_blocked(as, true, 0, t->name, t->len)) {
                n->drop_veto = true;
                n->drop_old = false;
            } else if (!n->drop_veto && global_droppable(t->name, t->len)) {
                n->drop_old = true;
                n->drop_depth = array_depth(t->type);
            }
        } else if (t->kind == ND_INDEX || t->kind == ND_MEMBER) {
            // 場所の上書きドロップ: 上書きされる値は、その場所が
            // 一意に所有する（根がドロップ対象で、借用ループの
            // 本体でないこと）。経路にメンバを含む場所（フィールド
            // への格納、`self.vs[i] = v` のようなフィールド配列の
            // 要素への格納）は対象にする: 根の値
            // そのものの所有ではなく、根の無汚染をもって場所の
            // 所有を根拠にする。生成コードの評価順は右辺が先で、
            // 対象のアドレスは右辺の評価後に計算し、解放は格納の
            // 直前に現在のスロット値に対して行う（gen_assign。
            // Python と同じ順）。そのため右辺が呼び
            // 出し等で基底やスロット自体を書き換えていても、解放
            // 対象は常に「その場所が今所有する値」であり、右辺の
                        // 値は束縛コピー済みで独立している。副作用のある
                        // 右辺でも付けないと、フィールド配列の
                        // 要素へ呼び出し結果を格納する形（LazySegTree の
                        // __apply_node 等）が反復ごとに旧値を漏らす
            Type* elem = t->type;
            // str の要素は、読んでいるループや式が自分の共有を持つのでピンしない
            bool str_elem = is_str_type(elem);
            // スカラーだけを持つ箱も配列・フィールドが一意に所有する。呼び出し中の
            // 受け手が指しうる型は effect.c が除く（他の借用は写しを受け取る）
            bool scalar_record = type_is_scalar_value_class(elem)
                && type_strict_equals(elem, n->right_child->type)
                && !effect_scalar_slots_pinned(elem);
            if (elem && (elem->kind == TY_ARRAY || elem->kind == TY_TUPLE || str_elem
                    || type_is_enum_class(elem) || scalar_record)
                    && !(t->kind == ND_INDEX && tuple_inline_eligible(elem))
                    && !field_tuple_inline(member_field(t))) {
                bool has_member;
                Node* root = place_chain_root(t, &has_member);
                if (!str_elem && root->kind == ND_LVAR && root->name
                        && root_drop_blocked(as, false, root->offset, NULL, 0)) {
                    n->drop_veto = true;
                    n->drop_old = false;
                } else if (!str_elem && root->kind == ND_GVAR && root->name
                        && root_drop_blocked(as, true, 0, root->name, root->len)) {
                    n->drop_veto = true;
                    n->drop_old = false;
                } else if (!n->drop_veto && root->kind == ND_LVAR && root->name
                        && (has_member
                            ? place_root_local_ok(as, root->offset)
                            : (iset_has(as->drop_slots, root->offset)
                                || rw_owns_slot(as, root->offset)
                                || array_method_self_root_ok(as, root)))) {
                    n->drop_old = true;
                    n->drop_depth = array_depth(elem);
                } else if (!n->drop_veto && str_elem && root->kind != ND_LVAR
                        && root->kind != ND_GVAR) {
                    // `__at__` が返すアドレス経由の場所も、今の値を所有している
                    n->drop_old = true;
                } else if (!n->drop_veto && root->kind == ND_GVAR && root->name
                        && (has_member
                            ? place_root_global_ok(root->name, root->len)
                            : global_droppable(root->name, root->len))) {
                    n->drop_old = true;
                    n->drop_depth = array_depth(elem);
                }
            } else if (type_is_value_class(elem)
                    && type_strict_equals(elem, n->right_child->type)) {
                // 排他的な配列借用か、部分値を外へ貸さないローカルの旧値を解放する。
                bool has_member;
                Node* root = place_chain_root(t, &has_member);
                if (root->kind == ND_LVAR && root->name
                        && !n->drop_veto && !root_drop_blocked(as, false, root->offset, NULL, 0)) {
                    if (!has_member && t->kind == ND_INDEX && rw_owns_slot(as, root->offset)) {
                        n->drop_old = true;
                    } else {
                        defer_isolated_store(as, n, root);
                    }
                }
            }
        }
    }
    if (n->kind == ND_ASSIGN) {
        annot_array_iadd(n, as);
    }
    if (n->kind == ND_APPEND && n->append_checked) {
        // 成長時の古いブロック解放: 根の変数が所有し、借用ループの
        // 本体でない場合だけ（浅い解放: 要素は新しいブロックへ移る）。
        // 経路にメンバを含む対象（`self._a.append` のようなフィールド
        // の配列への append）は対象にする: バッキング
        // はフィールドが一意に所有し、生成コードは引数の評価後に
        // スロットから現在のポインタを読み直す規約のため、右辺の
        // 干渉は問わない。根の判定は代入と同じく無汚染をもって行う
        bool has_member;
        Node* root = place_chain_root(n->left_child, &has_member);
        Type* array = n->left_child->type;
        if (array && effect_slot_borrowed(array->elem)) {
            // `rw self` が古いブロックの要素の場所を指したままかもしれない
            n->append_free_old = false;
        } else if (root && root->kind == ND_LVAR && root->name
                && root_drop_blocked(as, false, root->offset, NULL, 0)) {
            n->drop_veto = true;
            n->append_free_old = false;
        } else if (root && root->kind == ND_GVAR && root->name
                && root_drop_blocked(as, true, 0, root->name, root->len)) {
            n->drop_veto = true;
            n->append_free_old = false;
        } else if (!n->drop_veto && root && root->kind == ND_LVAR && root->name
                && (has_member
                    ? place_root_local_ok(as, root->offset)
                    : iset_has(as->drop_slots, root->offset))) {
            n->append_free_old = true;
        } else if (!n->drop_veto && root && root->kind == ND_GVAR && root->name
                && (has_member
                    ? place_root_global_ok(root->name, root->len)
                    : global_droppable(root->name, root->len))) {
            n->append_free_old = true;
        }
    }
    annot_scan_children(n, as);
    if (n->kind == ND_BLOCK && n->multi_assign) {
        annot_scan(n->drop_frees, as);
    }
    annot_scan(n->next, as);
}

// ---- 文の一時値のドロップ ----
// 変数に束縛されない配列の一時値（式の途中で作られて捨てられる
// 値）は、従来は誰も解放しなかった。文の中で作られた一時値を、
// 文頭の一時スロットへの束縛に退避し（相対的な評価順は維持する）、
// 文の終わりにブロック終了ドロップの仕組みで解放する。
// 所有が移る位置（束縛・return・格納・逃げる引数）にある値、
// 条件つきで評価される位置にある値、副作用のあるノードより
// 後ろにある値は退避しない（証明できるものだけを動かす）

typedef struct TempHoist TempHoist;
struct TempHoist {
    Function* fn;
    int next_offset;    // 次に使う一時スロットのオフセット
    Node* binds;        // 現在の文の退避束縛の鎖
    Node** binds_tail;
    DropVar* drops;     // 現在の文の一時スロット一覧
    bool seen_effect;   // 副作用のあるノードを通過したか
    bool changed;       // この関数で1つでも退避したか
    bool stash_in_place; // 条件式の一時値は評価位置で退避する
};

// ---- 所有一時値の使い回し ----

// 要素が値そのもので、複製や解放の処理を持たない型か
static bool is_plain_elem(Type* t) {
    return t && (t->kind == TY_INT || t->kind == TY_INF || t->kind == TY_CHAR
        || t->kind == TY_FLOAT || t->kind == TY_I32 || t->kind == TY_U8);
}

static bool is_array_method(Function* fn, const char* name) {
    return fn && fn->from_prelude && fn->klass && fn->klass->type
        && fn->klass->type->kind == TY_ARRAY
        && fn->len == (int)strlen(name) && !memcmp(fn->name, name, (size_t)fn->len);
}

// 配列メソッド fn（要素型 elem）を置き換える先。無ければ NULL
const ArrayReuse* array_reuse_method(Function* fn, Type* elem) {
    static const ArrayReuse sorted = {"sorted", "sort"};
    static const ArrayReuse rev = {"rev", "__rev_inplace"};
    static const ArrayReuse cumsum = {"cumsum", "__cumsum_inplace"};
    static const ArrayReuse unique = {"unique", "__unique_sorted"};
    if (is_array_method(fn, "sorted")) {
        return &sorted;
    }
    if (is_array_method(fn, "rev") && is_plain_elem(elem)) {
        return &rev;
    }
    if (is_array_method(fn, "cumsum") && is_plain_elem(elem)) {
        return &cumsum;
    }
    // 整列済みの列では、重複の除去は隣との比較で足りる。`==` とハッシュが
    // 一致する型に限る（float は -0.0 と 0.0、利用者の型は __eq__ が別）
    if (is_array_method(fn, "unique") && elem && (elem->kind == TY_INT || elem->kind == TY_INF
            || elem->kind == TY_CHAR || is_str_type(elem))) {
        return &unique;
    }
    return NULL;
}

static Function* inplace_array_method(Function* fn, const ArrayReuse* reuse) {
    Function* target = find_callable_arity(fn->klass, (char*)reuse->inplace,
        (int)strlen(reuse->inplace), 1);
    return target && target->tc_done ? target : NULL;
}

static void set_owned_receiver(Node* call, Function* target) {
    call->func = target;
    call->name = target->name;
    call->len = target->len;
    call->own_recv = true;
}

// drop_old already proves that the slot owns the buffer and no enclosing
// iteration pins it. A regular function can also run under a caller's
// borrow of a global. Only the script itself may reuse global buffers.
static void reuse_array_assignment(Node* assign, Function* fn) {
    if (assign->kind != ND_ASSIGN || !assign->drop_old || !assign->bind_real
            || assign->multi_bind || assign->multi_save || assign->multi_free
            || assign->drop_veto || assign->reresolve || assign->no_bind_copy) {
        return;
    }
    Node* lhs = assign->left_child;
    Node* call = assign->right_child;
    if (!lhs->name || !lhs->type || lhs->type->kind != TY_ARRAY
            || !is_plain_elem(lhs->type->elem)
            || (lhs->kind != ND_LVAR && !(lhs->kind == ND_GVAR && fn->is_script))
            || (lhs->kind == ND_LVAR && layout_param_index(lhs->offset) >= 0
                && layout_param_index(lhs->offset) < fn->nparams)
            || !call || call->kind != ND_MCALL || call->args || call->own_recv
            || !type_strict_equals(lhs->type, call->type)) {
        return;
    }
    Node* recv = call->left_child;
    if (!recv || recv->kind != lhs->kind || recv->move_read
            || !multi_same_var(lhs->kind == ND_GVAR, lhs->offset, lhs->name, lhs->len,
                recv->kind == ND_GVAR, recv->offset, recv->name, recv->len)) {
        return;
    }
    const ArrayReuse* reuse = array_reuse_method(call->func, lhs->type->elem);
    if (!reuse || !strcmp(reuse->name, "unique")
            || (spell_debug_mode && !strcmp(reuse->name, "cumsum"))) {
        return;
    }
    Function* target = inplace_array_method(call->func, reuse);
    if (target) {
        set_owned_receiver(call, target);
        call->fit_array_capacity = true;
        assign->drop_old = false;
    }
}

// 受け手がその場で作られた配列なら、呼び出しを受け手の書き換えに置き換える。
// 一時値は文の終わりに解放するもので他から参照されないため、書き換えは
// 観測できない。変数や要素の読みは temp_is_producer でないので対象外
static bool reuse_owned_receiver(Node* e) {
    if (e->own_recv) {
        return true;
    }
    Node* recv = e->left_child;
    if (!ctx_current()->reuse_temps || !recv || !e->func || !e->func->klass
            || !e->func->klass->type || e->func->klass->type->kind != TY_ARRAY || e->args) {
        return false;
    }
    Type* elem = e->func->klass->type->elem;
    const ArrayReuse* reuse = array_reuse_method(e->func, elem);
    if (!reuse || !temp_is_producer(recv)) {
        return false;
    }
    // unique は直前の sorted の結果にだけ使える。受け手は後で処理するので、
    // ここではまだ sorted の呼び出しのまま
    if (!strcmp(reuse->name, "unique")
            && !(recv->kind == ND_MCALL && is_array_method(recv->func, "sorted"))) {
        return false;
    }
    Function* target = inplace_array_method(e->func, reuse);
    if (!target) {
        return false;
    }
    set_owned_receiver(e, target);
    return true;
}

// 要素が値そのものの型の配列どうしの `+` か
static bool is_plain_concat(Node* e) {
    return e && e->kind == ND_MCALL && !e->builtin && !e->fstr_parts && !e->own_recv
        && is_array_method(e->func, "__add__") && is_plain_elem(e->func->klass->type->elem)
        && e->left_child && e->args && !e->args->next;
}

#define CONCAT_PARTS 64

// `a + b + c` を、長さの合計を1回だけ確保して写す連結にまとめる。元は
// `a + b` を作ってから c を評価するので、3項目以降が何かを書き換えうる
// ときは、それより前の項がすべて新しく作った配列の場合に限る
static bool flatten_concat(Node* e, Function* fn) {
    if (!ctx_current()->reuse_temps || !is_plain_concat(e) || !is_plain_concat(e->left_child)) {
        return false;
    }
    Node* parts[CONCAT_PARTS];  // 右端の項から並べる
    int n = 0;
    Node* cur = e;
    while (n < CONCAT_PARTS - 1 && is_plain_concat(cur)) {
        parts[n++] = cur->args;
        cur = cur->left_child;
    }
    parts[n++] = cur;
    for (int i = n - 3; i >= 0; i--) {
        if (!effect_expr_writes(fn, parts[i])) {
            continue;
        }
        for (int j = n - 1; j > i; j--) {
            if (!temp_is_producer(parts[j])) {
                return false;
            }
        }
    }
    Node* head = NULL;
    for (int i = 0; i < n; i++) {
        parts[i]->next = head;
        head = parts[i];
    }
    // メソッド呼び出しの解決結果（klass など）を残すと出力器が構築と
    // 取り違えるので、新しい呼び出しノードへ置き換える
    Node* call = create_node(ND_FUNCALL);
    call->builtin = BUILTIN_ARRAY_CONCAT;
    call->name = "__rt_spell_array_concat";
    call->len = (int)strlen(call->name);
    call->args = head;
    call->type = e->type;
    call->tok = e->tok;
    call->next = e->next;
    call->result_unused = e->result_unused;
    *e = *call;
    return true;
}

// 一時値として所有できる値を作る式か（所有の前提と
// 同じ集合: リテラル・複製・内包表記・配列を返す呼び出し）
bool temp_is_producer(Node* e) {
    if (!e || !e->type) {
        return false;
    }
    // クラスインスタンスの生成も文の一時値として持ち上げ、
    // 文スコープのドロップで解放する（無条件。エスケープ位置では
    // hoist 側の escape 追跡が持ち上げ自体を止める）
    if (is_str_type(e->type)) {
        return str_temp_owned(e);
    }
    if (e->kind == ND_BLOCK && e->owned_result_block) {
        return !tuple_inline_eligible(e->type);
    }
    if (e->type->kind == TY_CLASS) {
        if (e->kind == ND_RANGESUM && e->val == 3) {
            return temp_is_producer(e->left_child);
        }
        if (type_is_owned_class(e->type)) {
            switch (e->kind) {
                case ND_VCOPY:
                case ND_ENUM_MAKE:
                    return true;
                case ND_CONDITIONAL:
                    return temp_is_producer(e->then) && temp_is_producer(e->els);
                case ND_VCALL:
                    return e->left_child && e->left_child->type
                        && e->left_child->type->kind == TY_FUNC
                        && type_strict_equals(e->type, e->left_child->type->func_ret);
                case ND_FUNCALL:
                    if (e->klass) break;
                    // fall through
                case ND_MCALL:
                case ND_MEMBER:
                    return e->func && !e->func->returns_place && fn_body_checked(e->func)
                        && type_strict_equals(e->type, e->func->return_type);
                default:
                    break;
            }
        }
        return gen_is_generation_expr(e);
    }
    if (expr_boundary_box_type(e)) {
        return true;
    }
    if (e->type->kind != TY_ARRAY && e->type->kind != TY_TUPLE) {
        return false;
    }
    if (tuple_inline_eligible(e->type) && (e->kind == ND_TUPLE || e->kind == ND_TCOPY
            || ((e->kind == ND_FUNCALL || e->kind == ND_MCALL || e->kind == ND_VCALL
                || (e->kind == ND_MEMBER && e->func)) && e->temp_offset))) return false;
    switch (e->kind) {
        case ND_CONDITIONAL:
            return !tuple_inline_eligible(e->type);
        case ND_ARRAY:
        case ND_NEWARRAY:
        case ND_COPY:
        case ND_TUPLE:
        case ND_TCOPY:
        case ND_TBOX:
        case ND_COMPREHENSION:
            return true;
        case ND_BLOCK:
            // 内包表記の書き換えブロック
            return e->comp_block;
        case ND_FUNCALL:
        case ND_MCALL:
        case ND_VCALL:
        case ND_MEMBER:
            return rhs_is_owned_fresh(e);
        default:
            return false;
    }
}

// 評価順を変えてはいけない副作用のあるノードか
static bool temp_is_effect(Node* e) {
    // 内包表記の書き換えブロックは中へ入って走査できないが、反復
    // プロトコルの呼び出しと要素式の評価を必ず伴うため、副作用の
    // ある側に倒す（後ろの生成子がこのブロックを越えて
    // 退避されるのを防ぐ）
    if (e->kind == ND_BLOCK && e->comp_block) {
        return true;
    }
    // 共有文字列リテラルは静的な共有インスタンスへの
    // 参照を返すだけで、実行時の評価を持たない（生成コードは
    // アドレスの lea のみ）。呼び出しの形をしていても副作用は無い
    if (e->kind == ND_FUNCALL && e->lit_id > 0) {
        return false;
    }
    switch (e->kind) {
        case ND_MEMBER:
            return e->func != NULL;
        case ND_FUNCALL:
        case ND_MCALL:
        case ND_VCALL:
        case ND_ASSIGN:
        case ND_OPASSIGN:
        case ND_APPEND:
        case ND_RANGESUM:
        case ND_INPUT:
        case ND_ARROW_L:
        case ND_ARROW_R:
            return true;
        default:
            return false;
    }
}

// 呼び出しの引数（idx は引数の位置、レシーバは -1）の値が
// 呼び先へ逃げるか。束縛コピーされる引数は、呼び先が見るのが
// 複製だけなので逃げない。レシーバは借用なので常に逃げ判定に
// 従う
static bool temp_call_escapes(Node* call, int idx) {
    if (idx >= 0 && call_copies_value_arg(call, idx)) {
        return false;
    }
    // str は呼び先が持ち続けるなら自分で共有するので、呼び元の共有は残る
    if (idx >= 0 ? is_str_type(call_param_type(call, idx))
            : call->kind == ND_MCALL && is_str_type(call->left_child->type)) {
        return false;
    }
    return call_addr_escapes(call, idx);
}

// 射影（添え字・フィールド読み）の結果が、基底のバッキングを
// 生かし続ける必要があるか。スカラーは値そのものが
// 複製され、クラス参照と関数値はブロックの外の実体への参照
// （解放は生成管理や実体側の所有が担う）なので、
// 結果を確保した後は基底を解放してよい。配列の読みは深い
// ドロップで内側のブロックまで解放されるため、結果が基底の
// 内側を指す別名になりうる。型が確定しないものも継承側に倒す
static bool proj_result_keeps_base(Type* t) {
    if (!t) {
        return true;
    }
    switch (t->kind) {
        case TY_INT:
        case TY_INF:
        case TY_CHAR:
        case TY_CLASS:
        case TY_FUNC:
            return false;
        default:
            return true;
    }
}

static Node* hoist_expr(Node* e, TempHoist* th, bool escape, bool always);
static void hoist_reset_stmt(TempHoist* th);

// ノードの鎖（引数・要素など）を辿り、各要素を置き換える
static void hoist_chain(Node** headp, TempHoist* th, bool escape, bool always) {
    for (Node** cur = headp; *cur; cur = &(*cur)->next) {
        Node* a = *cur;
        // 退避は元のノードの next を切り離すため、先に控える
        Node* nxt = a->next;
        Node* r = hoist_expr(a, th, escape, always);
        if (r != a) {
            r->next = nxt;
            *cur = r;
        }
    }
}

static Node* hoist_stmt(Node* s, TempHoist* th);

// 値を持つブロック（内包表記とその集約融合）の中の一時値を退避する。
// 反復元は後続のループが読み続けるので、ブロックの終わりに解放する。
// 最後の文はブロックの値なので触らない
static void hoist_value_block(Node* block, TempHoist* th) {
    TempHoist saved = *th;
    DropVar* drops = NULL;
    for (Node** cur = &block->body; *cur && (*cur)->next; cur = &(*cur)->next) {
        Node* s = *cur;
        Node* next = s->next;
        hoist_reset_stmt(th);
        if (s->kind == ND_ASSIGN) {
            th->stash_in_place = true;
            th->drops = drops;
            s->right_child = hoist_expr(s->right_child, th, true, true);
            drops = th->drops;
        } else {
            s = hoist_stmt(s, th);
        }
        s->next = next;
        *cur = s;
    }
    DropVar** tail = &block->scope_drops;
    while (*tail) {
        tail = &(*tail)->next;
    }
    *tail = drops;
    saved.next_offset = th->next_offset;
    saved.changed = th->changed;
    *th = saved;
}

// 式の中の一時値を退避する。escape はこの式の値が所有の移る
// 位置にあること、always はこの式が必ず評価されることを示す。
// 退避した場合は一時スロットの読み取りノードを返す
static Node* hoist_expr(Node* e, TempHoist* th, bool escape, bool always) {
    if (!e) {
        return NULL;
    }
    // アセンブリでは共有リテラルを静的参照として出力する。
    // 構築用の文字配列を走査すると、使わない確保と解放が残る。
    if (e->kind == ND_FUNCALL && e->lit_id > 0) {
        return e;
    }
    bool effect_before = th->seen_effect;
    switch (e->kind) {
        case ND_LVAR:
        case ND_GVAR:
        case ND_CAPVAR:
        case ND_NUM:
        case ND_BOOL:
        case ND_FUNCREF:
        case ND_LAMBDA:
        case ND_BREAK:
        case ND_CONTINUE:
            // 子を持たないものと、ラムダ本体（別の関数として
            // 処理される）には入らない
            return e;
        case ND_ARRAY:
            // 要素はリテラルへ格納される（所有が移る）ため、
            // 要素の根は退避しない。中の一時値は通常どおり扱う
            hoist_chain(&e->body, th, true, always);
            break;
        case ND_ENUM_MAKE:
            // ペイロードは列挙の値へ格納される（所有が移る）
            hoist_chain(&e->args, th, true, always);
            break;
        case ND_TUPLE:
            for (Node** arg = &e->args; *arg; arg = &(*arg)->next) {
                Node* next = (*arg)->next;
                // スカラタプルの場所読みは成分複写なので、基底は逃げない。
                // 新規生成値は格納側が引き受ける。
                bool move = !tuple_inline_eligible((*arg)->type)
                    || expr_stable_tuple_addr(*arg);
                *arg = hoist_expr(*arg, th, move, always);
                (*arg)->next = next;
            }
            break;
        case ND_TCOPY:
        case ND_TBOX:
        case ND_VCOPY:
            // 複製元・箱詰め元の値は元の側が所有し続ける（ND_COPY と同じ）
            e->left_child = hoist_expr(e->left_child, th, false, always);
            break;
        case ND_TINDEX:
            // タプルの要素読み: 射影として ND_INDEX と
            // 同じ扱い（添え字は定数で子を持たない）
            e->left_child = hoist_expr(e->left_child, th,
                proj_result_keeps_base(e->type) ? escape : false, always);
            break;
        case ND_NEWARRAY:
            // 値型の fill は各スロットが複製する。参照クラスだけ共有する。
            e->left_child = hoist_expr(e->left_child, th,
                e->left_child->type
                    && e->left_child->type->kind == TY_CLASS
                    && !type_is_owned_class(e->left_child->type),
                always);
            e->right_child = hoist_expr(e->right_child, th, false, always);
            break;
        case ND_COPY:
            // 複製元の値は複製元が所有し続ける
            e->left_child = hoist_expr(e->left_child, th, false, always);
            break;
        case ND_INDEX:
        case ND_SAFEIDX: {
            // 射影の結果が何を生むかで切り分ける:
            // スカラー読みは値が複製され、クラス参照・関数値の
            // 読みはブロックの外の実体への参照なので、結果を
            // 確保すれば基底のバッキングを生かす必要はない。
            // 配列要素の読みは、値位置では ND_COPY に包まれる
            // ため、escape の文脈でここへ来るのは場所・借用の
            // 位置だけであり、そちらは従来どおり基底へ引き継ぐ
            bool keep_base = expr_boundary_box_type(e->left_child)
                ? false : proj_result_keeps_base(e->type);
            e->left_child = hoist_expr(e->left_child, th,
                keep_base ? escape : false, always);
            e->right_child = hoist_expr(e->right_child, th, false, always);
            break;
        }
        case ND_MEMBER:
            e->left_child = hoist_expr(e->left_child, th, expr_is_fresh(e)
                ? temp_call_escapes(e, -1) : proj_result_keeps_base(e->type) && escape,
                always);
            break;
        case ND_SLICE:
        case ND_LEN:
            e->left_child = hoist_expr(e->left_child, th, false, always);
            e->right_child = hoist_expr(e->right_child, th, false, always);
            break;
        case ND_MINMAX:
            // 結果はどちらかの引数の別名になる。タプル型では
            // ND_MINMAX 自体が fresh / 所有生成でないため、所有を
            // 取る消費側（束縛・格納・return・引数）は必ず複写し、
            // 別名そのものが文の外へ所有移転することはない。よって
            // 引数の一時値は escape の文脈でも文末解放へ回せる
            // （回さないと分解代入の値退避のように escape=true の
            // 位置で引数の箱が漏れる）。クラス型は参照の受け渡しで
            // 勝者がそのまま採用されうるため従来どおり伝播する
            hoist_chain(&e->args, th,
                e->type && e->type->kind == TY_TUPLE ? false : escape,
                always);
            break;
        case ND_BINOP:
            if (e->op.binop == OP_AND || e->op.binop == OP_OR) {
                // 右辺は条件つきでしか評価されない
                e->left_child = hoist_expr(e->left_child, th, false, always);
                e->right_child = hoist_expr(e->right_child, th, false, false);
            } else {
                e->left_child = hoist_expr(e->left_child, th, false, always);
                e->right_child = hoist_expr(e->right_child, th, false, always);
            }
            break;
        case ND_UNARY:
            // アドレス取得を含むため、対象は逃げとして扱う
            e->left_child = hoist_expr(e->left_child, th, true, always);
            break;
        case ND_CONDITIONAL: {
            bool saved = th->stash_in_place;
            th->stash_in_place = true;
            e->cond = hoist_expr(e->cond, th, false, always);
            // 複合値の枝は、合流点へ所有を渡す。
            bool carries_value = e->type->kind == TY_ARRAY || e->type->kind == TY_TUPLE
                || type_is_owned_class(e->type);
            e->then = hoist_expr(e->then, th, escape || carries_value, false);
            e->els = hoist_expr(e->els, th, escape || carries_value, false);
            th->stash_in_place = saved;
            break;
        }
        case ND_IF:
            e->cond = hoist_expr(e->cond, th, false, always);
            e->then = hoist_expr(e->then, th, escape, false);
            e->els = hoist_expr(e->els, th, escape, false);
            break;
        case ND_CHAIN:
            // 後続の比較は条件つきでしか評価されない。
            hoist_chain(&e->body, th, false, false);
            break;
        case ND_FUNCALL:
        case ND_MCALL:
        case ND_VCALL: {
            if (e->kind == ND_MCALL && e->fstr_parts) {
                // 融合した f-string は整数の式だけを評価し、合成した
                // __str__ と __add__ は呼ばない
                Node* chain = e;
                for (int i = e->fstr_parts - 1; i >= 0; i--) {
                    Node* part = i > 0 ? chain->args : chain;
                    if (part->lit_id <= 0) {
                        part->left_child = hoist_expr(part->left_child, th, false, always);
                    }
                    chain = chain->left_child;
                }
                break;
            }
            if (e->kind == ND_MCALL && flatten_concat(e, th->fn)) {
                int i = 0;
                for (Node** cur = &e->args; *cur; cur = &(*cur)->next, i++) {
                    Node* a = *cur;
                    Node* nxt = a->next;
                    Node* r = hoist_expr(a, th, false, always);
                    if (r != a) {
                        r->next = nxt;
                        *cur = r;
                    }
                    // 元は最初の2項の連結が副作用のある呼び出しだった。
                    // 3項目以降の一時値を前の項より先に評価しない
                    if (i == 1) {
                        th->seen_effect = true;
                    }
                }
                break;
            }
            if (e->kind == ND_MCALL && reuse_owned_receiver(e)) {
                // 受け手の所有は呼び出しの値へ移る
                e->left_child = hoist_expr(e->left_child, th, true, always);
                // 受け手は元は文頭へ退避される値だった。後ろの一時値が
                // 受け手より先に評価されないようにする
                th->seen_effect = true;
            } else if (e->kind == ND_MCALL) {
                e->left_child = hoist_expr(e->left_child, th, temp_call_escapes(e, -1), always);
            } else if (e->kind == ND_VCALL) {
                e->left_child = hoist_expr(e->left_child, th, true, always);
            }
            int i = 0;
            for (Node** cur = &e->args; *cur; cur = &(*cur)->next, i++) {
                Node* a = *cur;
                Node* nxt = a->next;
                Node* r = hoist_expr(a, th, temp_call_escapes(e, i), always);
                if (r != a) {
                    r->next = nxt;
                    *cur = r;
                }
            }
            break;
        }
        case ND_RANGESUM:
            if (e->val == 3) {
                // 番兵化の包みは値をそのまま届ける
                e->left_child = hoist_expr(e->left_child, th, escape, always);
            } else if (e->val == 4) {
                // 借用アドレス形はアドレス取得と同じ扱い
                e->left_child = hoist_expr(e->left_child, th, true, always);
            } else {
                e->left_child = hoist_expr(e->left_child, th, false, always);
                e->right_child = hoist_expr(e->right_child, th, false, always);
                hoist_chain(&e->args, th, false, always);
            }
            break;
        case ND_APPEND:
            // 追加する値はコンテナへ格納される（所有が移る）
            e->left_child = hoist_expr(e->left_child, th, false, always);
            hoist_chain(&e->args, th, true, always);
            break;
        case ND_ASSIGN:
        case ND_OPASSIGN:
            e->left_child = hoist_expr(e->left_child, th, true, always);
            e->right_child = hoist_expr(e->right_child, th, true, always);
            break;
        case ND_ARROW_L:
            e->left_child = hoist_expr(e->left_child, th, false, always);
            e->right_child = hoist_expr(e->right_child, th, true, always);
            break;
        case ND_ARROW_R:
            e->left_child = hoist_expr(e->left_child, th, true, always);
            e->right_child = hoist_expr(e->right_child, th, false, always);
            break;
        case ND_COMPREHENSION:
            // 内包表記の中には入らない（独自の仕組みがある）。
            // 内包表記そのものは一時値として扱える
            break;
        case ND_BLOCK:
            // 内包表記の書き換えブロックは、それ自体も一時値になる
            hoist_value_block(e, th);
            if (e->comp_block || e->owned_result_block) {
                break;
            }
            return e;
        case ND_WHILE:
        case ND_FOR:
        case ND_MULTIASSIGN:
        case ND_RETURN:
            // 文の形は hoist_stmt が扱う。式の位置に現れる場合は
            // 中に入らない（for の書き換えで ND_BLOCK になった
            // ノードには、書き換え前のフィールドが残っており、
            // 辿ると同じ部分木を二重に評価してしまう）
            return e;
        default:
            e->left_child = hoist_expr(e->left_child, th, false, always);
            e->right_child = hoist_expr(e->right_child, th, false, always);
            hoist_chain(&e->args, th, false, always);
            break;
    }
    // 文頭へ動かすと評価順や評価の有無が変わる値は、その場で退避する
    bool stash = th->stash_in_place || e->kind == ND_CONDITIONAL || !always || effect_before
        // 文頭へ動かすと、先に読む値を書き換えてしまう
        || (e->type && is_str_type(e->type) && temp_is_producer(e) && effect_expr_writes(th->fn, e));
    if (temp_is_producer(e) && !escape) {
        int off = th->next_offset;
        th->next_offset = layout_next_frame_offset(th->next_offset);
        th->changed = true;
        // 一時スロットは関数のドロップ対象にも入れる（プロローグの
        // 0 初期化と、関数終了時のバックストップのため）
        Type* drop_t = expr_boundary_box_type(e);
        if (!drop_t) {
            drop_t = e->type;
        }
        DropVar* dv = calloc(1, sizeof(DropVar));
        dv->offset = off;
        dv->type = drop_t;
        dv->next = th->fn->drop_vars;
        th->fn->drop_vars = dv;
        DropVar* sd = calloc(1, sizeof(DropVar));
        sd->offset = off;
        sd->type = drop_t;
        sd->next = th->drops;
        th->drops = sd;
        Node* slot = create_node(ND_LVAR);
        slot->offset = off;
        slot->type = e->type;
        Node* bind = create_node(ND_ASSIGN);
        bind->left_child = slot;
        bind->right_child = e;
        bind->type = e->type;
        bind->tok = e->tok;
        e->next = NULL;
        if (stash) {
            th->seen_effect = true;
            return bind;
        }
        *th->binds_tail = bind;
        th->binds_tail = &bind->next;
        Node* read = create_node(ND_LVAR);
        read->offset = off;
        read->type = e->type;
        read->tok = e->tok;
        return read;
    }
    if (e->kind == ND_CONDITIONAL || temp_is_effect(e)) {
        th->seen_effect = true;
    }
    return e;
}

static void hoist_reset_stmt(TempHoist* th) {
    th->binds = NULL;
    th->binds_tail = &th->binds;
    th->drops = NULL;
    th->seen_effect = false;
    th->stash_in_place = false;
}

// 退避した束縛がある場合、文を「束縛の並び＋元の文」のブロック
// で包む。ブロックの scope_drops が文の終わりの解放を担う
static Node* hoist_wrap(TempHoist* th, Node* s) {
    if (!th->drops) {
        return s;
    }
    Node* w = create_node(ND_BLOCK);
    w->tok = s->tok;
    s->next = NULL;
    *th->binds_tail = s;
    w->body = th->binds;
    w->scope_drops = th->drops;
    hoist_reset_stmt(th);
    return w;
}

static Node* hoist_stmt_list(Node* head, TempHoist* th) {
    Node* new_head = head;
    Node* prev = NULL;
    Node* s = head;
    while (s) {
        Node* next = s->next;
        Node* r = hoist_stmt(s, th);
        if (r != s) {
            r->next = next;
            if (prev) {
                prev->next = r;
            } else {
                new_head = r;
            }
            s = r;
        }
        prev = s;
        s = next;
    }
    return new_head;
}

static Node* hoist_stmt(Node* s, TempHoist* th) {
    if (!s) {
        return NULL;
    }
    switch (s->kind) {
        case ND_BLOCK: {
            if (s->owned_result_block) {
                // ブロックが作った値を文として捨てる場合も解放する
                hoist_reset_stmt(th);
                Node* r = hoist_expr(s, th, false, true);
                return hoist_wrap(th, r);
            }
            if (s->multi_assign) {
                // 複数代入のブロックは形を保つ。値の退避代入の
                // 右辺にある一時値だけを、ブロック全体の前に
                // 退避する（値は全て束縛より先に評価される）
                hoist_reset_stmt(th);
                for (Node* c = s->body; c; c = c->next) {
                    if (c->kind == ND_ASSIGN && !c->bind_real && !c->multi_bind
                            && !c->multi_save) {
                        c->right_child = hoist_expr(c->right_child, th, true, true);
                    }
                }
                return hoist_wrap(th, s);
            }
            for (Node* c = s->body; c; c = c->next) {
                if (!c->slot_owns_temp || !temp_is_producer(c->right_child)) {
                    continue;
                }
                DropVar* drop = calloc(1, sizeof(DropVar));
                drop->offset = c->left_child->offset;
                drop->type = c->right_child->type;
                drop->next = s->scope_drops;
                s->scope_drops = drop;
            }
            s->body = hoist_stmt_list(s->body, th);
            return s;
        }
        case ND_IF: {
            hoist_reset_stmt(th);
            s->cond = hoist_expr(s->cond, th, false, true);
            Node* cond_binds = th->binds;
            DropVar* cond_drops = th->drops;
            s->then = hoist_stmt(s->then, th);
            s->els = hoist_stmt(s->els, th);
            if (!cond_drops) {
                return s;
            }
            th->binds = cond_binds;
            th->binds_tail = &th->binds;
            while (*th->binds_tail) {
                th->binds_tail = &(*th->binds_tail)->next;
            }
            th->drops = cond_drops;
            return hoist_wrap(th, s);
        }
        case ND_WHILE: {
            hoist_reset_stmt(th);
            s->cond = hoist_expr(s->cond, th, false, true);
            if (!th->drops) {
                s->then = hoist_stmt(s->then, th);
                s->inc = hoist_stmt_list(s->inc, th);
                return s;
            }
            // 条件の中の一時値は、反復ごとに作り直して捨てる形へ
            // 書き換える: 条件の退避と評価をループ本体の先頭へ
            // 移し、本来の条件が偽なら break する
            Node* binds = th->binds;
            DropVar* drops = th->drops;
            hoist_reset_stmt(th);
            Node* orig_then = hoist_stmt(s->then, th);
            // C 形式 for の update も本体と同じ文として一時値を退避する
            s->inc = hoist_stmt_list(s->inc, th);
            int doff = th->next_offset;
            th->next_offset = layout_next_frame_offset(th->next_offset);
            th->changed = true;
            Node* dslot = create_node(ND_LVAR);
            dslot->offset = doff;
            dslot->type = s->cond->type;
            Node* dassign = create_node(ND_ASSIGN);
            dassign->left_child = dslot;
            dassign->right_child = s->cond;
            dassign->type = s->cond->type;
            dassign->tok = s->tok;
            Node* dread = create_node(ND_LVAR);
            dread->offset = doff;
            dread->type = s->cond->type;
            dread->tok = s->tok;
            Node* brk = create_node(ND_BREAK);
            brk->tok = s->tok;
            Node* els = create_node(ND_BLOCK);
            els->body = brk;
            Node* ifn = create_node(ND_IF);
            ifn->cond = dread;
            ifn->then = orig_then;
            ifn->els = els;
            ifn->tok = s->tok;
            Node** tail = &binds;
            while (*tail) {
                tail = &(*tail)->next;
            }
            *tail = dassign;
            dassign->next = ifn;
            Node* w2 = create_node(ND_BLOCK);
            w2->body = binds;
            w2->scope_drops = drops;
            w2->tok = s->tok;
            Node* one = create_node(ND_NUM);
            one->val = 1;
            one->type = &ty_int;
            one->tok = s->tok;
            s->cond = one;
            s->then = w2;
            Node* w1 = create_node(ND_BLOCK);
            s->next = NULL;
            w1->body = s;
            w1->tok = s->tok;
            return w1;
        }
        case ND_FOR: {
            // 検査後は ND_BLOCK へ書き換えられているはずだが、
            // 残っている場合は安全側に倒して処理する
            hoist_reset_stmt(th);
            s->init = hoist_expr(s->init, th, true, true);
            s->then = hoist_stmt(s->then, th);
            s->els = hoist_stmt(s->els, th);
            return hoist_wrap(th, s);
        }
        default: {
            hoist_reset_stmt(th);
            Node* r = s;
            if (s->kind == ND_RETURN) {
                s->left_child = hoist_expr(s->left_child, th, true, true);
            } else if (s->kind == ND_ASSIGN || s->kind == ND_OPASSIGN) {
                s->left_child = hoist_expr(s->left_child, th, true, true);
                s->right_child = hoist_expr(s->right_child, th, true, true);
            } else {
                // 標準の Deque/Heap の push ダンダーは更新して self を返す。
                // 文で使う場合は、同じ更新を行う void メソッドを直接呼ぶ。
                Function* fn = s->kind == ND_MCALL ? s->func : NULL;
                if (fn && fn->from_prelude && fn->klass && fn->nparams == 2) {
                    const char* push = NULL;
                    if (class_has_lang(fn->klass, "deque")) {
                        if (fn->len == 13 && !memcmp(fn->name, "__push_back__", 13)) {
                            push = "push_back";
                        } else if (fn->len == 14 && !memcmp(fn->name, "__push_front__", 14)) {
                            push = "push_front";
                        }
                    } else if (class_has_lang(fn->klass, "heap")
                            && fn->len == 13 && !memcmp(fn->name, "__push_back__", 13)) {
                        push = "push";
                    }
                    if (push) {
                        Function* update = find_callable_arity(fn->klass, (char*)push, strlen(push), 2);
                        if (update && update->tc_done) {
                            s->func = update;
                            s->name = update->name;
                            s->len = update->len;
                            s->type = update->return_type;
                        }
                    }
                }
                r = hoist_expr(s, th, false, true);
            }
            return hoist_wrap(th, r);
        }
    }
}

// 関数本体の全ての文へ一時値の退避を適用する
static void hoist_temporaries(Function* fn) {
    TempHoist th;
    th.fn = fn;
    th.next_offset = layout_next_frame_offset(fn->stack_size);
    th.changed = false;
    hoist_reset_stmt(&th);
    fn->body = hoist_stmt_list(fn->body, &th);
    if (th.changed) {
        int max_off = th.next_offset - 8;
        fn->stack_size = layout_align_frame_bytes(max_off);
    }
}

// ブロック終了ドロップの確定: scope_cands のうち、
// この関数のドロップ対象スロット（drop_slots）に残ったものだけを
// scope_drops へ移す
static void fill_scope_drop_node(Node* node, void* ctx) {
    AnnotScan* as = ctx;
    // A shared node may be reached both with and without an active
    // iteration pin. The annotation walk has now recorded every veto.
    if (ctx_current()->reuse_temps) {
        reuse_array_assignment(node, as->fn);
    }
    if (!node->scope_cands || node->scope_drops) {
        return;
    }
    for (DropVar* dv = node->scope_cands; dv; dv = dv->next) {
        if (!iset_has(as->drop_slots, dv->offset)) {
            continue;
        }
        DropVar* nd = calloc(1, sizeof(DropVar));
        nd->offset = dv->offset;
        nd->type = dv->type;
        nd->next = node->scope_drops;
        node->scope_drops = nd;
    }
}

// ---- last-use ムーブ ----
// 通常の束縛と引数渡しについて、源の変数がその地点の後に
// （ループの戻り辺を含む全ての実行経路で）二度と使われない
// ことが証明できる場合、束縛コピーをムーブに変える（源の
// スロットは 0 化される）。証明できない場合は必ずコピーに
// 倒す。汚染された変数（drop_slots に無いもの）と借用ピンの
// 対象は除外する

typedef struct LastUse LastUse;
struct LastUse {
    Node* site;          // 束縛文（ND_ASSIGN）または引数の読み取り
    bool site_is_assign;
    int src_off;         // ローカルの源のオフセット（グローバルなら 0）
    bool src_global;
    char* src_name;
    int src_len;
    bool passed;         // サイトを通過したか
    bool ok;             // まだ資格があるか
    bool site_pinned;    // サイトが借用ピンの内側にあるか
    Node* pins[32];
    int npins;
    int unpinned;
};

// ノードが源の出現（読み書き・ラムダの捕捉）か
static bool lu_is_occurrence(LastUse* lu, Node* n) {
    if (lu->src_global) {
        return n->kind == ND_GVAR && n->name && n->len == lu->src_len
            && !memcmp(n->name, lu->src_name, (size_t)lu->src_len);
    }
    if (n->kind == ND_LVAR && n->offset == lu->src_off) {
        return true;
    }
    if (n->kind == ND_LAMBDA && n->captures) {
        for (Capture* c = n->captures; c; c = c->next) {
            if (!c->src_is_env && c->src_offset == lu->src_off) {
                return true;
            }
        }
    }
    return false;
}

typedef struct LuScan LuScan;
struct LuScan {
    LastUse* lu;
    Node* target;
    bool found;
};

static void lu_contains_cb(Node* n, void* ctx) {
    LuScan* sc = ctx;
    if (n == sc->target) {
        sc->found = true;
    }
}

static bool lu_contains(Node* n, Node* target) {
    LuScan sc = { NULL, target, false };
    ast_walk_once(n, lu_contains_cb, &sc);
    return sc.found;
}

static void lu_occ_cb(Node* n, void* ctx) {
    LuScan* sc = ctx;
    if (lu_is_occurrence(sc->lu, n)) {
        sc->found = true;
    }
}

// 部分木の中に源の出現があるか
static bool lu_any_occurrence(Node* n, LastUse* lu) {
    LuScan sc = { lu, NULL, false };
    ast_walk_once(n, lu_occ_cb, &sc);
    return sc.found;
}

// 部分木の中に、サイトの転送読みを除く源の出現があるか。
// サイトの部分木では枝刈りする（束縛サイトなら、対象の場所の
// 部分式だけは転送より先に評価されるため走査する）
static bool lu_scan_except(Node* n, LastUse* lu) {
    if (!n) {
        return false;
    }
    if (n == lu->site) {
        if (lu->site_is_assign) {
            return lu_any_occurrence(n->left_child, lu);
        }
        return false;
    }
    if (lu_is_occurrence(lu, n)) {
        return true;
    }
    return lu_scan_except(n->left_child, lu)
        || lu_scan_except(n->right_child, lu)
        || lu_scan_except(n->cond, lu)
        || lu_scan_except(n->then, lu)
        || lu_scan_except(n->els, lu)
        || lu_scan_except(n->init, lu)
        || lu_scan_except(n->inc, lu)
        || lu_scan_except(n->args, lu)
        || lu_scan_except(n->body, lu)
        || lu_scan_except(n->next, lu);
}

// 源が現在のピンの対象か
static bool lu_src_pinned(LastUse* lu) {
    for (int i = 0; i < lu->npins; i++) {
        if (lu->src_global) {
            if (lu->pins[i]->kind == ND_GVAR && lu->pins[i]->len == lu->src_len
                    && !memcmp(lu->pins[i]->name, lu->src_name, (size_t)lu->src_len)) {
                return true;
            }
        } else if (lu->pins[i]->kind != ND_GVAR && lu->pins[i]->offset == lu->src_off) {
            return true;
        }
    }
    return false;
}

// サイトが借用ピンの内側にあるかを調べる（annot_scan と同じ規則）
static bool lu_pin_walk(Node* n, LastUse* lu) {
    if (!n) {
        return false;
    }
    if (n == lu->site) {
        lu->site_pinned = lu->unpinned > 0 || lu_src_pinned(lu);
        return true;
    }
    if (n->loop_pins && (n->kind == ND_WHILE || n->kind == ND_BLOCK)) {
        if (n->kind == ND_WHILE && lu_pin_walk(n->cond, lu)) {
            return true;
        }
        int saved = lu->npins;
        bool overflow = push_loop_pins(n->loop_pins, lu->pins, &lu->npins);
        lu->unpinned += overflow;
        bool found = lu_pin_walk(n->kind == ND_WHILE ? n->then : n->body, lu);
        lu->unpinned -= overflow;
        lu->npins = saved;
        return found || lu_pin_walk(n->next, lu);
    }
    return lu_pin_walk(n->left_child, lu)
        || lu_pin_walk(n->right_child, lu)
        || lu_pin_walk(n->cond, lu)
        || lu_pin_walk(n->then, lu)
        || lu_pin_walk(n->els, lu)
        || lu_pin_walk(n->init, lu)
        || lu_pin_walk(n->inc, lu)
        || lu_pin_walk(n->args, lu)
        || lu_pin_walk(n->body, lu)
        || lu_pin_walk(n->next, lu);
}

static void lu_walk(LastUse* lu, Node* n);

static void lu_walk_chain(LastUse* lu, Node* n) {
    for (; n && lu->ok; n = n->next) {
        lu_walk(lu, n);
    }
}

// 関数本体を実行順に辿り、サイトより後ろに源の出現が無いことを
// 確かめる。出現があれば lu->ok が偽になる
static void lu_walk(LastUse* lu, Node* n) {
    if (!n || !lu->ok) {
        return;
    }
    if (n == lu->site) {
        if (lu->site_is_assign) {
            // 対象の場所の部分式は転送より先に評価される
            lu_walk(lu, n->left_child);
            if (!lu->ok) {
                return;
            }
        }
        lu->passed = true;
        return;
    }
    if (lu_is_occurrence(lu, n)) {
        if (lu->passed) {
            lu->ok = false;
        }
        return;
    }
    switch (n->kind) {
        case ND_BLOCK:
            lu_walk_chain(lu, n->body);
            return;
        case ND_CONDITIONAL:
        case ND_IF: {
            lu_walk(lu, n->cond);
            bool p0 = lu->passed;
            lu_walk(lu, n->then);
            bool p1 = lu->passed;
            lu->passed = p0;
            lu_walk(lu, n->els);
            lu->passed = lu->passed || p1;
            return;
        }
        case ND_WHILE: {
            if (!lu->passed && lu_contains(n, lu->site)) {
                // サイトがループの中にある: 戻り辺によって
                // サイトより前の出現も「後」になりうるため、
                // 部分木全体（転送読みを除く）の出現を禁止する
                if (lu_scan_except(n, lu)) {
                    lu->ok = false;
                }
                lu->passed = true;
                return;
            }
            lu_walk(lu, n->cond);
            lu_walk(lu, n->then);
            lu_walk_chain(lu, n->inc);
            return;
        }
        case ND_FOR: {
            if (!lu->passed && lu_contains(n, lu->site)) {
                if (lu_scan_except(n, lu)) {
                    lu->ok = false;
                }
                lu->passed = true;
                return;
            }
            lu_walk(lu, n->init);
            lu_walk(lu, n->then);
            lu_walk(lu, n->els);
            return;
        }
        case ND_ASSIGN:
        case ND_OPASSIGN:
        case ND_APPEND: {
            // サイトが片側にある場合、もう片側の出現は評価順に
            // かかわらず禁止する（アドレス評価と値評価の順序が
            // 形によって違うため）
            bool in_left = lu_contains(n->left_child, lu->site);
            bool in_right = lu_contains(n->right_child, lu->site)
                || lu_contains(n->args, lu->site);
            if (in_left && in_right) {
                lu->ok = false;
                return;
            }
            if (in_left) {
                if (lu_any_occurrence(n->right_child, lu)
                        || lu_any_occurrence(n->args, lu)) {
                    lu->ok = false;
                    return;
                }
                lu_walk(lu, n->left_child);
                return;
            }
            if (in_right) {
                if (lu_any_occurrence(n->left_child, lu)) {
                    lu->ok = false;
                    return;
                }
                lu_walk(lu, n->right_child);
                lu_walk_chain(lu, n->args);
                return;
            }
            lu_walk(lu, n->right_child);
            lu_walk_chain(lu, n->args);
            lu_walk(lu, n->left_child);
            return;
        }
        case ND_FUNCALL:
        case ND_MCALL:
        case ND_VCALL:
            lu_walk(lu, n->left_child);
            lu_walk_chain(lu, n->args);
            return;
        case ND_LAMBDA:
            // 本体は別の関数。捕捉は出現として処理済み
            return;
        default:
            lu_walk(lu, n->left_child);
            lu_walk(lu, n->right_child);
            lu_walk(lu, n->cond);
            lu_walk(lu, n->init);
            lu_walk_chain(lu, n->args);
            lu_walk_chain(lu, n->body);
            return;
    }
}

// 他の関数の本体に、源グローバルの「読み」が残っているか。
// 代入の対象そのもの（葉の代入先）は書き込みであり、ムーブ済みの
// 値を読まないため数えない（初期化関数の代入を許すため）
static bool lu_scan_other_fn(Node* n, LastUse* lu) {
    if (!n) {
        return false;
    }
    if (lu_is_occurrence(lu, n)) {
        return true;
    }
    if ((n->kind == ND_ASSIGN || n->kind == ND_OPASSIGN)
            && n->left_child && n->left_child->kind == ND_GVAR) {
        return lu_scan_other_fn(n->right_child, lu)
            || lu_scan_other_fn(n->args, lu)
            || lu_scan_other_fn(n->next, lu);
    }
    return lu_scan_other_fn(n->left_child, lu)
        || lu_scan_other_fn(n->right_child, lu)
        || lu_scan_other_fn(n->cond, lu)
        || lu_scan_other_fn(n->then, lu)
        || lu_scan_other_fn(n->els, lu)
        || lu_scan_other_fn(n->init, lu)
        || lu_scan_other_fn(n->inc, lu)
        || lu_scan_other_fn(n->args, lu)
        || lu_scan_other_fn(n->body, lu)
        || lu_scan_other_fn(n->next, lu);
}

// サイトがループの繰り返し領域（条件・本体）の中にあるか。
// 繰り返し領域の中のサイトは戻り辺で再実行されるため、その転送
// 読み自身が「サイトより後の出現」になる
static bool lu_site_in_loop_region(Node* n, LastUse* lu) {
    if (!n) {
        return false;
    }
    if (n->kind == ND_WHILE || n->kind == ND_FOR) {
        if (lu_contains(n->cond, lu->site)
                || lu_contains(n->then, lu->site)
                || lu_contains(n->inc, lu->site)) {
            return true;
        }
        // else 節と初期化は1回だけ実行されるため繰り返し領域では
        // ない。内側のループは else 節と後続の文の中を探す
        return lu_site_in_loop_region(n->els, lu)
            || lu_site_in_loop_region(n->next, lu);
    }
    return lu_site_in_loop_region(n->left_child, lu)
        || lu_site_in_loop_region(n->right_child, lu)
        || lu_site_in_loop_region(n->cond, lu)
        || lu_site_in_loop_region(n->then, lu)
        || lu_site_in_loop_region(n->els, lu)
        || lu_site_in_loop_region(n->init, lu)
        || lu_site_in_loop_region(n->inc, lu)
        || lu_site_in_loop_region(n->args, lu)
        || lu_site_in_loop_region(n->body, lu)
        || lu_site_in_loop_region(n->next, lu);
}

// サイトの源について、ムーブできるかを判定する
static bool lu_eligible(Function* prog, Function* fn, LastUse* lu, AnnotScan* as) {
    if (lu->src_global) {
        if (!global_droppable(lu->src_name, lu->src_len)) {
            return false;
        }
        // 他の関数の本体に同じグローバルの読みがあれば、その関数が
        // ムーブの後に読むかもしれないため動かさない
        for (Function* f = prog; f; f = f->next) {
            if (f == fn || !f->body) {
                continue;
            }
            if (lu_scan_other_fn(f->body, lu)) {
                return false;
            }
        }
    } else {
        if (!iset_has(as->drop_slots, lu->src_off)) {
            return false;
        }
    }
    lu_pin_walk(fn->body, lu);
    if (lu->site_pinned) {
        return false;
    }
    lu->passed = false;
    lu->ok = true;
    lu_walk_chain(lu, fn->body);
    // サイトに到達しない（到達不能な場所にある）場合は動かさない
    if (!lu->ok || !lu->passed) {
        return false;
    }
    // サイトがループの繰り返し領域（条件・本体）の中にある場合は
    // 動かさない。サイト自身の転送読みは戻り辺で再実行されるが、
    // ループ内での源の束縛し直しは、代入先も出現として数える
    // lu_scan_except が既に禁止しているため起こりえず、ムーブで
    // ゼロ化した源を2周目に読み直してしまう（
    // back-edge を考慮しないと、束縛・引数・append の全サイト種別で
    // segfault する）
    if (lu_site_in_loop_region(fn->body, lu)) {
        return false;
    }
    return true;
}

static void lu_apply_bind(Node* assign) {
    Node* copy = assign->right_child;
    assign->right_child = copy->left_child;
    assign->multi_move = true;
    assign->transfer_kind = TRANSFER_OWNERSHIP;
}

// 候補サイトを探して、証明できたものをムーブに変える
static void lastuse_scan(Function* prog, Function* fn, Node* n, AnnotScan* as) {
    if (!n) {
        return;
    }
    // 束縛サイト: 本物の束縛で、右辺が変数の読み取りの複製
    if (n->kind == ND_ASSIGN && n->bind_real && !n->multi_bind
            && n->right_child && n->right_child->kind == ND_COPY) {
        Node* t = n->left_child;
        Node* src = n->right_child->left_child;
        if ((t->kind == ND_LVAR || t->kind == ND_GVAR)
                && src && (src->kind == ND_LVAR || src->kind == ND_GVAR)
                && src->type && src->type->kind == TY_ARRAY
                && !(t->kind == src->kind
                    && ((t->kind == ND_LVAR && t->offset == src->offset)
                        || (t->kind == ND_GVAR && t->len == src->len
                            && !memcmp(t->name, src->name, (size_t)t->len))))) {
            LastUse lu = { 0 };
            lu.site = n;
            lu.site_is_assign = true;
            lu.src_global = src->kind == ND_GVAR;
            lu.src_off = src->kind == ND_LVAR ? src->offset : 0;
            lu.src_name = src->name;
            lu.src_len = src->len;
            if (lu_eligible(prog, fn, &lu, as)) {
                lu_apply_bind(n);
            }
        }
    }
    // append サイト: 追加する値が変数の読み取りの複製。
    // コンテナ自身が源の場合は、成長で古いブロックが解放
    // されるため除く
    if (n->kind == ND_APPEND && n->append_checked
            && n->args && n->args->kind == ND_COPY) {
        Node* src = n->args->left_child;
        if (src && (src->kind == ND_LVAR || src->kind == ND_GVAR)
                && src->type && src->type->kind == TY_ARRAY) {
            LastUse lu = { 0 };
            lu.site = n->args;
            lu.site_is_assign = false;
            lu.src_global = src->kind == ND_GVAR;
            lu.src_off = src->kind == ND_LVAR ? src->offset : 0;
            lu.src_name = src->name;
            lu.src_len = src->len;
            if (!lu_any_occurrence(n->left_child, &lu)
                    && lu_eligible(prog, fn, &lu, as)) {
                Node* copy = n->args;
                n->args = copy->left_child;
                n->args->move_read = true;
                n->args->transfer_kind = TRANSFER_OWNERSHIP;
            }
        }
    }
    lastuse_scan(prog, fn, n->left_child, as);
    lastuse_scan(prog, fn, n->right_child, as);
    lastuse_scan(prog, fn, n->cond, as);
    lastuse_scan(prog, fn, n->then, as);
    lastuse_scan(prog, fn, n->els, as);
    lastuse_scan(prog, fn, n->init, as);
    lastuse_scan(prog, fn, n->inc, as);
    lastuse_scan(prog, fn, n->args, as);
    lastuse_scan(prog, fn, n->body, as);
    lastuse_scan(prog, fn, n->next, as);
}

// ---- temp_offset==0 フォールバック（boundary_box）の所有追跡 ----
// 未注釈再帰や未注釈相互再帰で temp_offset == 0 のままインライン対象タプル
// 返し関数を呼ぶと、codegen の emit_receive_inline_tuple_return がヒープ箱
// （boundary_box）を確保する。その箱を型不明ローカル経由や未注釈中継関数
// 経由で返す経路でもリークしないよう、エスケープしない型不明ローカルを
// drop_cands / scope_cands へ登録し、全経路で新鮮な boundary_box を返す
// 未注釈関数に ret_boundary_box 要約を付ける

typedef struct {
    Type** types;
    bool* bad;
    int nslots;
} BboxSlotScan;

static bool bbox_is_self_call(Function* fn, Node* e) {
    if (!e || !fn) return false;
    if (e->kind == ND_RANGESUM && e->val == 3) return bbox_is_self_call(fn, e->left_child);
    if ((e->kind == ND_FUNCALL || e->kind == ND_MCALL || (e->kind == ND_MEMBER && e->func))
            && e->func == fn && !e->temp_offset) {
        if (e->kind == ND_FUNCALL && (e->klass || e->builtin || e->lit_id > 0)) return false;
        return true;
    }
    return false;
}

static void bbox_mark_bad(BboxSlotScan* sc, int off) {
    int slot = layout_frame_slot_index(off);
    if (slot > 0 && slot < sc->nslots) {
        sc->bad[slot] = true;
    }
}

static void bbox_scan_node(Node* n, BboxSlotScan* sc);

static void bbox_scan_list(Node* head, BboxSlotScan* sc) {
    for (Node* cur = head; cur; cur = cur->next) {
        bbox_scan_node(cur, sc);
    }
}

static void bbox_scan_node(Node* n, BboxSlotScan* sc) {
    if (!n) return;
    if (n->kind == ND_FUNCALL && n->debug_call && !spell_debug_mode) {
        return;
    }
    switch (n->kind) {
        case ND_LAMBDA:
            for (Capture* c = n->captures; c; c = c->next) {
                if (!c->src_is_env) {
                    bbox_mark_bad(sc, c->src_offset);
                }
            }
            return;
        case ND_LVAR:
            bbox_mark_bad(sc, n->offset);
            return;
        case ND_ASSIGN: {
            Node* lhs = n->left_child;
            if (lhs && lhs->kind == ND_LVAR) {
                int slot = layout_frame_slot_index(lhs->offset);
                if (slot > 0 && slot < sc->nslots) {
                    Type* bt = expr_boundary_box_type(n->right_child);
                    if (lhs->name && n->bind_real && !n->multi_bind && !n->multi_save
                            && !n->multi_free && !n->no_bind_copy && bt) {
                        if (!sc->types[slot]) {
                            sc->types[slot] = bt;
                        }
                    } else {
                        sc->bad[slot] = true;
                    }
                }
            } else {
                bbox_scan_node(lhs, sc);
            }
            bbox_scan_node(n->right_child, sc);
            bbox_scan_node(n->reresolve, sc);
            return;
        }
        case ND_INDEX:
        case ND_SAFEIDX:
            if (!n->left_child || n->left_child->kind != ND_LVAR) {
                bbox_scan_node(n->left_child, sc);
            }
            bbox_scan_node(n->right_child, sc);
            return;
        case ND_RETURN:
            if (!n->left_child || n->left_child->kind != ND_LVAR) {
                bbox_scan_node(n->left_child, sc);
            }
            return;
        case ND_FUNCALL:
        case ND_MCALL:
        case ND_VCALL: {
            if (n->kind == ND_MCALL || n->kind == ND_VCALL) {
                bbox_scan_node(n->left_child, sc);
            }
            int i = 0;
            for (Node* a = n->args; a; a = a->next, i++) {
                Type* pt = call_param_type(n, i);
                int pi = i + ((n->kind == ND_MCALL || n->klass) ? 1 : 0);
                bool copies_inline = tuple_inline_eligible(pt)
                    && (n->kind == ND_VCALL || !n->func
                        || (pi >= 0 && pi < MAX_PARAMS && n->func->param_borrow[pi] == BORROW_NONE));
                if (!(a->kind == ND_LVAR && copies_inline)) {
                    bbox_scan_node(a, sc);
                }
            }
            return;
        }
        case ND_FOR:
            bbox_mark_bad(sc, n->offset);
            bbox_scan_node(n->left_child, sc);
            bbox_scan_node(n->right_child, sc);
            bbox_scan_node(n->cond, sc);
            bbox_scan_node(n->then, sc);
            bbox_scan_node(n->els, sc);
            bbox_scan_node(n->init, sc);
            bbox_scan_node(n->inc, sc);
            bbox_scan_list(n->body, sc);
            return;
        default:
            bbox_scan_node(n->left_child, sc);
            bbox_scan_node(n->right_child, sc);
            bbox_scan_node(n->cond, sc);
            bbox_scan_node(n->then, sc);
            bbox_scan_node(n->els, sc);
            bbox_scan_node(n->init, sc);
            bbox_scan_node(n->inc, sc);
            bbox_scan_list(n->body, sc);
            bbox_scan_list(n->args, sc);
            bbox_scan_list(n->drop_frees, sc);
            bbox_scan_node(n->reresolve, sc);
            return;
    }
}

static void bbox_scan_function(Function* fn, BboxSlotScan* sc) {
    sc->nslots = layout_frame_slot_index(fn->stack_size) + 1;
    sc->types = calloc(sc->nslots, sizeof(*sc->types));
    sc->bad = calloc(sc->nslots, sizeof(*sc->bad));
    if (!sc->types || !sc->bad) {
        free(sc->types);
        free(sc->bad);
        error_internal("境界箱のスロット表用のメモリを確保できませんでした");
    }
    for (int i = 1; i <= fn->nparams && i < sc->nslots; i++) {
        sc->bad[i] = true;
    }
    for (InlineLocal* il = fn->inline_locals; il; il = il->next) {
        bbox_mark_bad(sc, il->slot_offset);
    }
    for (DropVar* dv = fn->drop_cands; dv; dv = dv->next) {
        bbox_mark_bad(sc, dv->offset);
    }
    mark_borrow_locals(fn, sc->bad, sc->nslots);
    bbox_scan_list(fn->body, sc);
}

static Type* bbox_slot_type(const BboxSlotScan* sc, int slot) {
    return slot > 0 && slot < sc->nslots && !sc->bad[slot] ? sc->types[slot] : NULL;
}

typedef struct {
    Function* fn;
    BboxSlotScan* slots;
    bool ok;
    Type* found_type;
} BboxRetScan;

static void bbox_check_returns(Node* n, BboxRetScan* rs) {
    if (!n || !rs->ok) return;
    if (n->kind == ND_LAMBDA) {
        bbox_check_returns(n->next, rs);
        return;
    }
    if (n->kind == ND_RETURN) {
        if (!n->left_child) {
            rs->ok = false;
            return;
        }
        Type* bt = expr_boundary_box_type(n->left_child);
        if (bt) {
            if (!rs->found_type) rs->found_type = bt;
        } else if (bbox_is_self_call(rs->fn, n->left_child)) {
            // 自己再帰呼び出しは他経路に基底があれば境界箱返しを維持する
        } else if (n->left_child->kind == ND_LVAR) {
            int slot = layout_frame_slot_index(n->left_child->offset);
            Type* type = bbox_slot_type(rs->slots, slot);
            if (type) {
                if (!rs->found_type) rs->found_type = type;
            } else {
                rs->ok = false;
            }
        } else {
            rs->ok = false;
        }
        bbox_check_returns(n->next, rs);
        return;
    }
    bbox_check_returns(n->left_child, rs);
    bbox_check_returns(n->right_child, rs);
    bbox_check_returns(n->cond, rs);
    bbox_check_returns(n->then, rs);
    bbox_check_returns(n->els, rs);
    bbox_check_returns(n->init, rs);
    bbox_check_returns(n->inc, rs);
    bbox_check_returns(n->body, rs);
    bbox_check_returns(n->args, rs);
    bbox_check_returns(n->next, rs);
}

static void bbox_add_scope_cands(Node* node, void* ctx) {
    BboxSlotScan* sc = ctx;
    if (!node->scope_vars) return;
    for (ScopeVar* sv = node->scope_vars; sv; sv = sv->next) {
        int slot = layout_frame_slot_index(sv->offset);
        Type* type = bbox_slot_type(sc, slot);
        if (!type) continue;
        bool dup = false;
        for (DropVar* dv = node->scope_cands; dv; dv = dv->next) {
            if (dv->offset == sv->offset) {
                dup = true;
                break;
            }
        }
        if (dup) continue;
        DropVar* dv = calloc(1, sizeof(DropVar));
        dv->offset = sv->offset;
        dv->type = type;
        dv->next = node->scope_cands;
        node->scope_cands = dv;
    }
}

static void bbox_mark_ret_moves(Node* n, BboxSlotScan* sc) {
    if (!n) return;
    if (n->kind == ND_LAMBDA) {
        bbox_mark_ret_moves(n->next, sc);
        return;
    }
    if (n->kind == ND_RETURN && !n->ret_move_offset
            && n->left_child && n->left_child->kind == ND_LVAR) {
        int slot = layout_frame_slot_index(n->left_child->offset);
        if (bbox_slot_type(sc, slot)) {
            n->ret_move_offset = n->left_child->offset;
        }
    }
    bbox_mark_ret_moves(n->left_child, sc);
    bbox_mark_ret_moves(n->right_child, sc);
    bbox_mark_ret_moves(n->cond, sc);
    bbox_mark_ret_moves(n->then, sc);
    bbox_mark_ret_moves(n->els, sc);
    bbox_mark_ret_moves(n->init, sc);
    bbox_mark_ret_moves(n->inc, sc);
    bbox_mark_ret_moves(n->body, sc);
    bbox_mark_ret_moves(n->args, sc);
    bbox_mark_ret_moves(n->next, sc);
}

static void boundary_box_analysis(Function* prog) {
    bool changed = true;
    while (changed) {
        changed = false;
        for (Function* fn = prog; fn; fn = fn->next) {
            if (!fn_body_checked(fn) || fn->ret_boundary_box || fn->is_lambda) {
                continue;
            }
            if (fn->return_type && fn->return_type->kind != TY_UNKNOWN) {
                continue;
            }
            if (fn->klass && fn->len == 8 && !memcmp(fn->name, "__init__", 8)) {
                continue;
            }
            if (function_is_main(fn)) {
                continue;
            }
            if (seq_falls_through(fn->body)) {
                continue;
            }
            BboxSlotScan sc;
            bbox_scan_function(fn, &sc);
            BboxRetScan rs = { fn, &sc, true, NULL };
            bbox_check_returns(fn->body, &rs);
            free(sc.types);
            free(sc.bad);
            if (rs.ok && rs.found_type) {
                fn->ret_boundary_box = rs.found_type;
                changed = true;
            }
        }
    }
    for (Function* fn = prog; fn; fn = fn->next) {
        if (!fn_body_checked(fn)) {
            continue;
        }
        BboxSlotScan sc;
        bbox_scan_function(fn, &sc);
        bool any = false;
        for (int slot = 1; slot < sc.nslots; slot++) {
            Type* type = bbox_slot_type(&sc, slot);
            if (!type) {
                continue;
            }
            int off = layout_frame_slot_offset(slot);
            DropVar* dv = calloc(1, sizeof(DropVar));
            dv->offset = off;
            dv->type = type;
            dv->next = fn->drop_cands;
            fn->drop_cands = dv;
            any = true;
        }
        if (any) {
            ast_walk_once(fn->body, bbox_add_scope_cands, &sc);
            if (!tuple_inline_eligible(fn->return_type)) {
                bbox_mark_ret_moves(fn->body, &sc);
            }
        }
        free(sc.types);
        free(sc.bad);
    }
}

// ---- 標準最適化パス 1: 暗黙借用パス ----
// 読み取りしかしない str 引数を借用渡しにする。配列引数は効果解析より
// 前に borrow_array_params_pass が fn->implicit_ro_params へ印を付ける。
void run_implicit_borrow_pass(Function* prog) {
    for (Function* fn = prog; fn; fn = fn->next) {
        if (fn_body_checked(fn)) {
            fn->implicit_ro_params |= implicit_ro_str_params(fn);
        }
    }
}

// ---- 標準最適化パス 2: 最終使用ムーブパス ----
// Drop 注釈確定後に、源が二度と使われないことが証明できる束縛・引数を
// コピーからムーブへ変換する。
static void lastuse_move_for_fn(Function* prog, Function* fn, IntSet* taints) {
    AnnotScan as;
    as.fn = fn;
    as.drop_slots = NULL;
    as.taints = taints;
    as.npins = 0;
    as.unpinned = 0;
    for (DropVar* dv = fn->drop_vars; dv; dv = dv->next) {
        iset_add(&as.drop_slots, dv->offset);
    }
    lastuse_scan(prog, fn, fn->body, &as);
    iset_free(as.drop_slots);
}

void run_lastuse_move_pass(Function* prog) {
    for (Function* fn = prog; fn; fn = fn->next) {
        if (!fn_body_checked(fn)) {
            continue;
        }
        IntSet* taints = NULL;
        for (FnTaint* t = fn_taints; t; t = t->next) {
            if (t->fn == fn) {
                taints = t->slots;
                break;
            }
        }
        lastuse_move_for_fn(prog, fn, taints);
    }
}

// 所有権・借用最適化パイプライン:
//   1. 暗黙借用パス（run_implicit_borrow_pass）
//   2. 境界ボックス解析・エスケープ要約・汚染解析
//   3. 一時値退避・Drop 注釈・ブロック終了ドロップ確定
//   4. 最終使用ムーブパス（run_lastuse_move_pass）
// 括弧なしのプロパティ呼び出しを通常のメソッド呼び出しへ揃える
static void property_to_mcall(Node* n, void* ctx) {
    (void)ctx;
    if (n->kind == ND_MEMBER && n->func) {
        n->kind = ND_MCALL;
    }
}

void drop_analysis(Function* prog) {
    // 状態を作り直す（同一プロセスで複数回コンパイルされても、
    // 前のソースの判定が残らないように）
    while (fn_taints) {
        FnTaint* t = fn_taints;
        fn_taints = t->next;
        iset_free(t->slots);
        iset_free(t->shared);
        free(t);
    }
    while (tainted_globals) {
        NameSet* s = tainted_globals;
        tainted_globals = s->next;
        free(s);
    }
    for (Function* fn = prog; fn; fn = fn->next) {
        fn->drop_vars = NULL;
        fn->ret_owned = false;
        fn->ret_boundary_box = NULL;
        while (fn->gen_flags) {
            GenFlagSlot* g = fn->gen_flags;
            fn->gen_flags = g->next;
            free(g);
        }
        for (int i = 0; i < MAX_PARAMS; i++) {
            fn->param_escape[i] = ESCAPE_NO;
        }
        if (fn_body_checked(fn)) {
            ast_walk_once(fn->body, property_to_mcall, NULL);
        }
    }
    run_implicit_borrow_pass(prog);
    boundary_box_analysis(prog);
    compute_summaries(prog);
    for (Function* fn = prog; fn; fn = fn->next) {
        if (fn_body_checked(fn)) {
            fuse_array_chains(fn);
        }
    }
    for (Function* fn = prog; fn; fn = fn->next) {
        if (!fn_body_checked(fn)) {
            continue;
        }
        TaintScan ts;
        ts.fn = fn;
        taint_scan_list(fn->body, &ts);
    }
    rw_drop_analysis(prog);
    for (Function* fn = prog; fn; fn = fn->next) {
        if (!fn_body_checked(fn)) {
            continue;
        }
        IntSet* taints = NULL;
        for (FnTaint* t = fn_taints; t; t = t->next) {
            if (t->fn == fn) {
                taints = t->slots;
                break;
            }
        }
        // 文の一時値のドロップ: 一時値を文頭の
        // スロット束縛へ退避する。汚染走査は元の木で済んでいる
        // ため、退避先のスロットは無条件にドロップ対象になる
        hoist_temporaries(fn);
        AnnotScan as;
        as.fn = fn;
        as.drop_slots = NULL;
        as.taints = taints;
        as.isolated_stores = NULL;
        as.npins = 0;
        as.unpinned = 0;
        IntSet* counted = NULL;
        collect_counted_str_slots(fn->body, &counted);
        for (DropVar* dv = fn->drop_cands; dv; dv = dv->next) {
            int i = layout_param_index(dv->offset);
            bool param = i >= 0 && i < fn->nparams && dv->offset == layout_param_offset(i);
            if (param && (fn->implicit_ro_params & (1ULL << i))) {
                continue;
            }
            if (!param && is_str_type(dv->type) && !iset_has(counted, dv->offset)) {
                continue;
            }
            if (iset_has(taints, dv->offset)
                    || (is_borrow_local(fn, dv->offset) && !is_str_type(dv->type))) {
                continue;
            }
            iset_add(&as.drop_slots, dv->offset);
            DropVar* nd = calloc(1, sizeof(DropVar));
            nd->offset = dv->offset;
            nd->type = dv->type;
            nd->next = fn->drop_vars;
            fn->drop_vars = nd;
        }
        iset_free(counted);
        annot_scan(fn->body, &as);
        // annot_scan は木を書き換えるため、部分値の検査は走査後の木で行う
        gen_mark_isolated_stores(fn, as.isolated_stores);
        while (as.isolated_stores) {
            IsolatedStore* s = as.isolated_stores;
            as.isolated_stores = s->next;
            free(s);
        }
        // ブロック終了ドロップ: 候補のうち、この関数の
        // ドロップ対象スロットに残ったものだけを、そのブロックの
        // scope_drops として確定する。汚染・借用変数の veto は
        // 終了時ドロップと同じ drop_slots の集合で効く。一時値の退避が
        // 直接 scope_drops を付けたノード（一時値の束縛ブロック）は
        // scope_cands を持たないため、ここでは触らない
        ast_walk_once(fn->body, fill_scope_drop_node, &as);
        iset_free(as.drop_slots);
    }
    run_lastuse_move_pass(prog);
    case_reset_finalize();
}
