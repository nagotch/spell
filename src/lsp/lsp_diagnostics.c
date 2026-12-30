#include "lsp_diagnostics.h"

// ===== 未定義変数の検出 =====
//
// 型検査は大半の未定義読みを拾うが、複合代入の対象
// （`x += 1` や `x++` の x）は「読み＋書き」であるにもかかわらず、
// 型検査が対象へ型を記録する都合で未定義検査をすり抜け、未初期化の
// 読みが静かに通ってしまう。そこで診断の子プロセスでは、パース
// 直後の木を独自に歩いて「束縛が一度も無い変数の読み」を集め、
// 型検査由来の診断と位置で突き合わせて、漏れている分だけを
// severity Error の診断として追加する（先輩指示: LSP でのみ出す。
// コンパイラ本体の挙動は変えない）。
//
// 判定はフロー非感応: 束縛（引数・代入の対象・入力の対象・型注釈
// つき宣言・for / 内包表記のループ変数・複数代入の対象・矢印の
// 格納側）が関数全体（ローカルはオフセット単位）／プログラム全体
// （グローバルは名前単位）に1つでもあれば、その読みは定義済みと
// する。複合代入の対象だけは束縛に数えず、読みとして扱う。
// ローカルをオフセットだけで照合できるのは、パーサが関数の中で
// オフセットを再利用しないため（parse.c の locals_hw: 高水位より
// 小さいオフセットは割り当て直す）。兄弟ブロックの別変数と衝突は
// しないが、この前提はパーサ側の性質に依存する。
// パースが通れば型検査の成否によらず集められる（run_check_child が
// desugar の前に呼ぶ）。位置が利用者の文書内にある読みだけを出す。

typedef struct {
    long start; // バイトオフセット
    long end;
    const char* name; // ソース本文を指す（tok->str）。コピーは持たない
    int name_len;
} UndefUse;

static const char* undef_src;
static long undef_src_len;
static SemParams* (*find_params)(Function*);
static void (*walk_lambda_def)(Node*);

// 文書が prelude.sp 自身の場合、公開グローバルの未使用警告を省く。
static bool unused_doc_is_prelude;

static bool undef_ptr_in_user(const char* p) {
    uintptr_t u = (uintptr_t)p;
    uintptr_t lo = (uintptr_t)undef_src;
    return u >= lo && u < lo + (uintptr_t)undef_src_len;
}

static UndefUse* undef_uses;
static long undef_use_count;
static long undef_use_cap;
// print の名前つき引数の対象を束縛として扱うか。
// 利用者定義の print がある場合、名前つき引数は代入式の位置引数
// へ戻されるため対象も束縛になる。組み込み print の場合は
// オプション名にすぎず、対象は束縛でも読みでもない
static bool undef_print_shadowed;

// 名前つき引数の列の要素が、名前つき引数の形（対象が素の変数な
// 代入式）かどうか。parse は名前つき引数の後に置かれた位置引数も
// 並び順を保って同じ列へ繋ぐため、形で見分ける（型検査側の
// print_named_shape と同じ判定）
static bool undef_named_shape(Node* na) {
    if (!na || na->kind != ND_ASSIGN || na->from_opassign || !na->left_child) {
        return false;
    }
    return na->left_child->kind == ND_LVAR
        || na->left_child->kind == ND_GVAR
        || na->left_child->kind == ND_CAPVAR;
}

typedef struct UndefCtx UndefCtx;
struct UndefCtx {
    Function* fn;
    UndefCtx* outer;
    UndefCtx* next_all;
    int* offs; // 束縛されたローカルのオフセット
    long noffs;
    long capoffs;
    char** names; // 束縛されたローカルの名前（捕捉の照合用）
    int* name_lens;
    long nnames;
    long capnames;
    int param_offs[MAX_PARAMS]; // 引数のオフセット（未使用判定の引数除外用）
    int nparam_offs;
};

static UndefCtx* undef_ctxs;

// プログラム全体で束縛されたグローバルの名前
static char** undef_gnames;
static int* undef_gname_lens;
static long undef_gname_count;
static long undef_gname_cap;

static int undef_depth;
#define UNDEF_MAX_DEPTH 1000

// ループ分解の合成された分解代入。for 文の本体先頭に
// 置かれるため判定走査でも辿られるが、その書き込みは束縛そのもの
// であって本体での使用ではない（未使用警告のループ変数救済に
// 数えると葉が常に使用済みになってしまう）
static Node** undef_synthetic_unpacks;
static long undef_synthetic_unpack_count;
static long undef_synthetic_unpack_cap;

static void undef_note_synthetic_unpack(Node* n) {
    if (undef_synthetic_unpack_count == undef_synthetic_unpack_cap) {
        undef_synthetic_unpack_cap = undef_synthetic_unpack_cap
            ? undef_synthetic_unpack_cap * 2 : 16;
        undef_synthetic_unpacks = realloc(undef_synthetic_unpacks,
                (size_t)undef_synthetic_unpack_cap * sizeof(Node*));
    }
    undef_synthetic_unpacks[undef_synthetic_unpack_count++] = n;
}

static bool undef_is_synthetic_unpack(Node* n) {
    for (long i = 0; i < undef_synthetic_unpack_count; i++) {
        if (undef_synthetic_unpacks[i] == n) {
            return true;
        }
    }
    return false;
}

static void undef_ctx_add_off(UndefCtx* ctx, int off) {
    for (long i = 0; i < ctx->noffs; i++) {
        if (ctx->offs[i] == off) {
            return;
        }
    }
    if (ctx->noffs == ctx->capoffs) {
        ctx->capoffs = ctx->capoffs ? ctx->capoffs * 2 : 16;
        ctx->offs = realloc(ctx->offs, (size_t)ctx->capoffs * sizeof(int));
    }
    ctx->offs[ctx->noffs++] = off;
}

static void undef_ctx_add_name(UndefCtx* ctx, char* name, int len) {
    for (long i = 0; i < ctx->nnames; i++) {
        if (ctx->name_lens[i] == len && !memcmp(ctx->names[i], name, (size_t)len)) {
            return;
        }
    }
    if (ctx->nnames == ctx->capnames) {
        ctx->capnames = ctx->capnames ? ctx->capnames * 2 : 16;
        ctx->names = realloc(ctx->names, (size_t)ctx->capnames * sizeof(char*));
        ctx->name_lens = realloc(ctx->name_lens, (size_t)ctx->capnames * sizeof(int));
    }
    ctx->names[ctx->nnames] = name;
    ctx->name_lens[ctx->nnames] = len;
    ctx->nnames++;
}

static bool undef_gname_has(const char* name, int len) {
    for (long i = 0; i < undef_gname_count; i++) {
        if (undef_gname_lens[i] == len && !memcmp(undef_gnames[i], name, (size_t)len)) {
            return true;
        }
    }
    return false;
}

static void undef_gname_add(char* name, int len) {
    if (undef_gname_has(name, len)) {
        return;
    }
    if (undef_gname_count == undef_gname_cap) {
        undef_gname_cap = undef_gname_cap ? undef_gname_cap * 2 : 32;
        undef_gnames = realloc(undef_gnames, (size_t)undef_gname_cap * sizeof(char*));
        undef_gname_lens = realloc(undef_gname_lens, (size_t)undef_gname_cap * sizeof(int));
    }
    undef_gnames[undef_gname_count] = name;
    undef_gname_lens[undef_gname_count] = len;
    undef_gname_count++;
}

// ===== 未使用変数の警告 =====
//
// 未定義変数検出の2段走査に相乗りし、「束縛されたのに読みが一度も無い
// 変数」を severity Warning で出す（先輩指示: LSP でのみ出す。
// コンパイラ本体の挙動は変えない）。第1段（束縛の収集）で束縛
// ごとに最初の束縛位置を記録し、第2段（読みの判定）で読み・書き
// の出現を束縛へ対応づけ、最後に読みが無い束縛を警告に変える。
//
// 対象はローカル変数（トップレベルのグローバルを含む）とループ
// 変数。引数（self を含む）は、コールバック等の都合で意図的に
// 使わないことが多いため対象外。名前が `_` で始まる変数も、
// 捨てるつもりの名前の慣習として警告しない。
// 読みには、通常の読み・複合代入の対象・append の対象（矢印の
// 格納側）・添字やメンバの受け手・メソッド呼び出しの受け手・
// 借用引数としての渡し・ラムダからの捕捉を含める（第2段が読みと
// して辿る出現がそのまま読みになる）。代入の対象としてだけ現れる
// ものは読みではない。ただしループ変数だけは、本体での代入
// （書き戻しループの書き込み先として使う形）を読みの代わりに
// 使用とみなす。判定は未定義変数の検出と同じくフロー非感応。

typedef struct UnusedBind UnusedBind;
struct UnusedBind {
    UndefCtx* ctx; // ローカルの所属文脈。グローバルは NULL
    int off; // ローカルのオフセット。グローバルは -1
    const char* name; // ソース本文を指す（tok->str）。コピーは持たない
    int name_len;
    long start, end; // 最初の束縛トークンの範囲（バイトオフセット）
    bool is_loop; // for / 内包表記のループ変数
    bool read; // 読みが1回でもあった
    bool written; // 代入の対象として現れた（ループ変数の救済用）
    UnusedBind* next;
};

static UnusedBind* unused_binds;

// 束縛を1件記録する。同じ変数の2回目以降の束縛は、報告位置を
// 最初の束縛に固定するため記録しない
static void unused_record_bind(UndefCtx* ctx, Node* v, bool is_loop) {
    if (!v || !v->name || !v->tok || v->tok->kind != TK_IDENT
            || !undef_ptr_in_user(v->tok->str)) {
        return;
    }
    if (v->tok->len >= 1 && v->tok->str[0] == '_') {
        return; // 捨てるつもりの名前は警告しない
    }
    bool global = (v->kind == ND_GVAR);
    if (!global && v->kind != ND_LVAR) {
        return;
    }
    if (global && unused_doc_is_prelude) {
        return; // prelude の公開グローバルは利用者向け API
    }
    if (!global) {
        for (int i = 0; i < ctx->nparam_offs; i++) {
            if (ctx->param_offs[i] == v->offset) {
                return; // 引数は対象外
            }
        }
        for (UnusedBind* b = unused_binds; b; b = b->next) {
            if (b->ctx == ctx && b->off == v->offset) {
                return;
            }
        }
    } else {
        for (UnusedBind* b = unused_binds; b; b = b->next) {
            if (!b->ctx && b->name_len == v->tok->len
                    && !memcmp(b->name, v->tok->str, (size_t)v->tok->len)) {
                return;
            }
        }
    }
    UnusedBind* b = calloc(1, sizeof(UnusedBind));
    b->ctx = global ? NULL : ctx;
    b->off = global ? -1 : v->offset;
    b->name = v->tok->str;
    b->name_len = v->tok->len;
    b->start = (long)((uintptr_t)v->tok->str - (uintptr_t)undef_src);
    b->end = b->start + v->tok->len;
    b->is_loop = is_loop;
    b->next = unused_binds;
    unused_binds = b;
}

// 文脈がその名前を束縛しているか（未定義変数検出の束縛情報で判定する。
// 引数や `_` 始まりの名前など、警告対象として記録されない束縛も含む）
static bool undef_ctx_has_name(UndefCtx* ctx, const char* name, int len) {
    for (long i = 0; i < ctx->nnames; i++) {
        if (ctx->name_lens[i] == len && !memcmp(ctx->names[i], name, (size_t)len)) {
            return true;
        }
    }
    return false;
}

// 変数ノードの出現を、記録済みの束縛へ対応づける。捕捉変数は
// 未定義変数の照合と同じく、内側の文脈から順に名前で探し、
// 無ければグローバルを探す。ただし、外側の文脈に同名の束縛が
// あれば（引数や `_` 始まりなど警告対象でない束縛でも）捕捉は
// その束縛を指すので、そこで探索を止め、無関係な同名グローバル
// へフォールバックしない
static UnusedBind* unused_find_var(UndefCtx* ctx, Node* v) {
    if (!v || !v->name) {
        return NULL;
    }
    if (v->kind == ND_LVAR) {
        for (UnusedBind* b = unused_binds; b; b = b->next) {
            if (b->ctx == ctx && b->off == v->offset) {
                return b;
            }
        }
        return NULL;
    }
    if (v->kind == ND_GVAR) {
        for (UnusedBind* b = unused_binds; b; b = b->next) {
            if (!b->ctx && b->name_len == v->len
                    && !memcmp(b->name, v->name, (size_t)v->len)) {
                return b;
            }
        }
        return NULL;
    }
    if (v->kind == ND_CAPVAR) {
        for (UndefCtx* c = ctx; c; c = c->outer) {
            if (!undef_ctx_has_name(c, v->name, v->len)) {
                continue;
            }
            for (UnusedBind* b = unused_binds; b; b = b->next) {
                if (b->ctx == c && b->name_len == v->len
                        && !memcmp(b->name, v->name, (size_t)v->len)) {
                    return b;
                }
            }
            return NULL; // この文脈の束縛が捕捉先。警告対象でなくても止める
        }
        for (UnusedBind* b = unused_binds; b; b = b->next) {
            if (!b->ctx && b->name_len == v->len
                    && !memcmp(b->name, v->name, (size_t)v->len)) {
                return b;
            }
        }
    }
    return NULL;
}

static void unused_mark_read(UndefCtx* ctx, Node* v) {
    UnusedBind* b = unused_find_var(ctx, v);
    if (b) {
        b->read = true;
    }
}

static void unused_mark_write(UndefCtx* ctx, Node* v) {
    UnusedBind* b = unused_find_var(ctx, v);
    if (b) {
        b->written = true;
    }
}

// 関数の文脈を作る。引数（オフセット layout_param_offset(i)）は束縛として登録し、
// 引数名は意味ハイライトの収集（sem_collect_defs /
// sem_walk_lambda_def）が控えた一覧から引いて捕捉の照合に使う
static UndefCtx* undef_ctx_new(Function* fn, UndefCtx* outer) {
    UndefCtx* ctx = calloc(1, sizeof(UndefCtx));
    ctx->fn = fn;
    ctx->outer = outer;
    ctx->next_all = undef_ctxs;
    undef_ctxs = ctx;
    for (int i = 0; i < fn->nparams && i < MAX_PARAMS; i++) {
        undef_ctx_add_off(ctx, layout_param_offset(i));
        ctx->param_offs[ctx->nparam_offs++] = layout_param_offset(i);
    }
    SemParams* sp = find_params(fn);
    if (sp) {
        for (int i = 0; i < sp->count; i++) {
            undef_ctx_add_name(ctx, (char*)sp->names[i], (int)sp->lens[i]);
        }
    }
    return ctx;
}

// ---- 第1段: 束縛の収集 ----

static void undef_bind_var(UndefCtx* ctx, Node* v, bool is_loop) {
    if (!v || !v->name) {
        return;
    }
    if (v->kind == ND_LVAR) {
        undef_ctx_add_off(ctx, v->offset);
        undef_ctx_add_name(ctx, v->name, v->len);
    } else if (v->kind == ND_GVAR) {
        undef_gname_add(v->name, v->len);
    }
    // 未使用変数の警告: 束縛の位置も併せて記録する
    unused_record_bind(ctx, v, is_loop);
}

// 多重代入の対象を束縛として記録する。分解代入の対象グループ
//は葉まで再帰する。is_loop はループ分解
// の葉をループ変数として記録するための印
static void undef_bind_target(UndefCtx* ctx, Node* t, bool is_loop) {
    if (!t) {
        return;
    }
    if (t->kind == ND_TGROUP) {
        for (Node* c = t->body; c; c = c->next) {
            undef_bind_target(ctx, c, is_loop);
        }
        return;
    }
    // 対象位置の `_` は捨て葉で束縛にならない（コンパイラの
    // collect_def_target と同じ扱い）
    if ((t->kind == ND_LVAR || t->kind == ND_GVAR)
            && t->name && t->len == 1 && t->name[0] == '_') {
        return;
    }
    undef_bind_var(ctx, t, is_loop);
}

static void undef_collect_chain(Node* n, UndefCtx* ctx);

static void undef_collect_node(Node* n, UndefCtx* ctx) {
    if (!n || undef_depth >= UNDEF_MAX_DEPTH) {
        return;
    }
    if (n->kind == ND_LAMBDA) {
        // ラムダ本体は別の関数として個別に集める（next は呼び出し側で）
        if (n->func) {
            walk_lambda_def(n);
            UndefCtx* child = undef_ctx_new(n->func, ctx);
            // 再帰するローカル def が、本体で自分を呼ぶ束縛
            if (n->func->local_def_self_offset && n->func->name_tok) {
                undef_ctx_add_off(child, n->func->local_def_self_offset);
                undef_ctx_add_name(child, n->func->name_tok->str, n->func->name_tok->len);
            }
            undef_collect_chain(n->func->body, child);
        }
        return;
    }
    undef_depth++;
    switch (n->kind) {
    case ND_ASSIGN:
        if (!n->from_opassign) {
            undef_bind_var(ctx, n->left_child, false);
        }
        break;
    case ND_MULTIASSIGN:
        for (Node* t = n->body; t; t = t->next) {
            undef_bind_target(ctx, t, false);
        }
        break;
    case ND_FOR:
    case ND_COMPREHENSION:
        undef_bind_var(ctx, n->left_child, true);
        // ループ分解の葉もループ変数として記録する
        // （for 文では本体先頭の分解代入からも拾われるが、未使用
        // 警告の記録は最初のものが残るため、ここで先に記録する）
        if (n->unpack_stmt) {
            undef_note_synthetic_unpack(n->unpack_stmt);
            for (Node* t = n->unpack_stmt->body; t; t = t->next) {
                undef_bind_target(ctx, t, true);
            }
        }
        break;
    case ND_MATCH:
        // `case V(a, b)` の束縛
        for (Node* arm = n->body; arm; arm = arm->next) {
            for (Node* b = arm->args; b; b = b->next) {
                undef_bind_var(ctx, b, false);
            }
        }
        break;
    case ND_ARROW_L:
        // 矢印の格納側は束縛（型検査の collect_defs と同じ扱い）
        undef_bind_var(ctx, n->left_child, false);
        break;
    case ND_ARROW_R:
        undef_bind_var(ctx, n->right_child, false);
        break;
    default:
        break;
    }
    undef_collect_chain(n->left_child, ctx);
    Node* right = n->from_opassign ? n->right_child->right_child : n->right_child;
    undef_collect_chain(right, ctx);
    undef_collect_chain(n->cond, ctx);
    undef_collect_chain(n->then, ctx);
    undef_collect_chain(n->els, ctx);
    undef_collect_chain(n->init, ctx);
    undef_collect_chain(n->inc, ctx);
    undef_collect_chain(n->body, ctx);
    undef_collect_chain(n->args, ctx);
    // print の名前つき引数: 組み込み print では値だけを
    // たどる（対象は束縛ではない）。利用者定義の print がある場合は
    // 代入式そのものとしてたどる。名前つき引数の形でない要素
    // （後に置かれた位置引数）は式そのものとしてたどる
    if (n->named_args) {
        if (undef_print_shadowed) {
            undef_collect_chain(n->named_args, ctx);
        } else {
            for (Node* na = n->named_args; na; na = na->next) {
                if (undef_named_shape(na)) {
                    undef_collect_chain(na->right_child, ctx);
                } else {
                    undef_collect_node(na, ctx);
                }
            }
        }
    }
    undef_depth--;
}

static void undef_collect_chain(Node* n, UndefCtx* ctx) {
    for (Node* c = n; c; c = c->next) {
        undef_collect_node(c, ctx);
    }
}

// ---- 第2段: 読みの判定 ----

static void undef_record_use(Node* v) {
    if (!v->name || !v->tok || v->tok->kind != TK_IDENT || !undef_ptr_in_user(v->tok->str)) {
        return;
    }
    // None のような、payload の無い enum のバリアントは裸の識別子で書く。
    // 変数に見えるが定義済みなので、未定義の読みには数えない
    if (find_any_enum_variant(v->name, v->len, NULL)) {
        return;
    }
    long start = (long)((uintptr_t)v->tok->str - (uintptr_t)undef_src);
    for (long i = 0; i < undef_use_count; i++) {
        if (undef_uses[i].start == start) {
            return;
        }
    }
    if (undef_use_count == undef_use_cap) {
        undef_use_cap = undef_use_cap ? undef_use_cap * 2 : 64;
        undef_uses = realloc(undef_uses, (size_t)undef_use_cap * sizeof(UndefUse));
    }
    UndefUse* u = &undef_uses[undef_use_count++];
    u->start = start;
    u->end = start + v->tok->len;
    u->name = v->tok->str;
    u->name_len = v->tok->len;
}

static bool undef_ctx_has_off(UndefCtx* ctx, int off) {
    for (long i = 0; i < ctx->noffs; i++) {
        if (ctx->offs[i] == off) {
            return true;
        }
    }
    return false;
}

// 捕捉変数の照合: 内側の文脈から順に、束縛された名前とグローバルで探す
static bool undef_name_bound(UndefCtx* ctx, char* name, int len) {
    for (UndefCtx* c = ctx; c; c = c->outer) {
        for (long i = 0; i < c->nnames; i++) {
            if (c->name_lens[i] == len && !memcmp(c->names[i], name, (size_t)len)) {
                return true;
            }
        }
    }
    return undef_gname_has(name, len);
}

static void undef_judge_chain(Node* n, UndefCtx* ctx);

// 代入先として現れた場所の内側の読み（添え字・基底など）だけを判定する。
// 素の変数が対象そのものなら束縛なので判定しない
static void undef_judge_target_inner(Node* t, UndefCtx* ctx) {
    if (!t || t->kind == ND_LVAR || t->kind == ND_GVAR) {
        return;
    }
    undef_judge_chain(t, ctx);
}

// 多重代入の対象を書き込みとして判定する。分解代入の対象グループ
//は葉まで再帰する
static void undef_judge_target(UndefCtx* ctx, Node* t) {
    if (!t) {
        return;
    }
    if (t->kind == ND_TGROUP) {
        for (Node* c = t->body; c; c = c->next) {
            undef_judge_target(ctx, c);
        }
        return;
    }
    unused_mark_write(ctx, t);
    undef_judge_target_inner(t, ctx);
}

static void undef_judge_node(Node* n, UndefCtx* ctx) {
    if (!n || undef_depth >= UNDEF_MAX_DEPTH) {
        return;
    }
    switch (n->kind) {
    case ND_LAMBDA:
        // 本体はその関数の文脈で別途判定する（undef_analyze の後段）
        return;
    case ND_LVAR:
        unused_mark_read(ctx, n);
        // 手元に束縛が無くても、同名のグローバルがあれば型検査と同じく
        // 後方のグローバルの前方参照（トップレベルの定義前参照は除く）
        if (n->name && !undef_ctx_has_off(ctx, n->offset)
                && !(undef_gname_has(n->name, n->len)
                     && !(n->tok && n->tok->global_bound_by))) {
            undef_record_use(n);
        }
        return;
    case ND_GVAR:
        unused_mark_read(ctx, n);
        if (n->name && !undef_gname_has(n->name, n->len)) {
            undef_record_use(n);
        }
        return;
    case ND_CAPVAR:
        unused_mark_read(ctx, n);
        if (n->name && !undef_name_bound(ctx, n->name, n->len)) {
            undef_record_use(n);
        }
        return;
    case ND_EXCHANGE:
        unused_mark_write(ctx, n->left_child);
        unused_mark_write(ctx, n->right_child);
        undef_judge_chain(n->left_child, ctx);
        undef_judge_chain(n->right_child, ctx);
        return;
    case ND_ASSIGN:
        unused_mark_write(ctx, n->left_child);
        if (n->from_opassign) {
            // 展開した二項演算から元の右辺だけを辿り、対象の読みは一度数える。
            if (n->left_child && (n->left_child->kind == ND_LVAR
                    || n->left_child->kind == ND_GVAR
                    || n->left_child->kind == ND_CAPVAR)) {
                undef_judge_node(n->left_child, ctx);
            } else {
                undef_judge_target_inner(n->left_child, ctx);
            }
            undef_judge_chain(n->right_child->right_child, ctx);
        } else {
            undef_judge_target_inner(n->left_child, ctx);
            undef_judge_chain(n->right_child, ctx);
        }
        return;
    case ND_MULTIASSIGN:
        if (!undef_is_synthetic_unpack(n)) {
            for (Node* t = n->body; t; t = t->next) {
                undef_judge_target(ctx, t);
            }
        }
        undef_judge_chain(n->args, ctx);
        return;
    case ND_FOR:
        // ループ変数（left_child）は束縛。反復対象と本体・else を判定
        undef_judge_chain(n->init, ctx);
        undef_judge_chain(n->then, ctx);
        undef_judge_chain(n->els, ctx);
        return;
    case ND_COMPREHENSION:
        // ループ変数（left_child）は束縛。対象式は外側の評価だが、
        // オフセットが外側の変数を指すため同じ文脈で判定できる
        undef_judge_chain(n->init, ctx);
        undef_judge_chain(n->right_child, ctx);
        undef_judge_chain(n->cond, ctx);
        return;
    case ND_ARROW_L:
        // 矢印 append の格納側は、容器を読む出現でもある
        unused_mark_read(ctx, n->left_child);
        undef_judge_target_inner(n->left_child, ctx);
        undef_judge_chain(n->right_child, ctx);
        return;
    case ND_ARROW_R:
        undef_judge_chain(n->left_child, ctx);
        // 取り出し側の格納先は書き込み
        unused_mark_write(ctx, n->right_child);
        undef_judge_target_inner(n->right_child, ctx);
        return;
    default:
        break;
    }
    undef_depth++;
    undef_judge_chain(n->left_child, ctx);
    undef_judge_chain(n->right_child, ctx);
    undef_judge_chain(n->cond, ctx);
    undef_judge_chain(n->then, ctx);
    undef_judge_chain(n->els, ctx);
    undef_judge_chain(n->init, ctx);
    undef_judge_chain(n->inc, ctx);
    undef_judge_chain(n->body, ctx);
    undef_judge_chain(n->args, ctx);
    // print の名前つき引数: collect 側と同じ方針で、
    // 組み込み print では値の読みだけを数える。名前つき引数の形
    // でない要素（後に置かれた位置引数）は式そのものとして判定する
    if (n->named_args) {
        if (undef_print_shadowed) {
            undef_judge_chain(n->named_args, ctx);
        } else {
            for (Node* na = n->named_args; na; na = na->next) {
                if (undef_named_shape(na)) {
                    undef_judge_chain(na->right_child, ctx);
                } else {
                    undef_judge_node(na, ctx);
                }
            }
        }
    }
    undef_depth--;
}

static void undef_judge_chain(Node* n, UndefCtx* ctx) {
    for (Node* c = n; c; c = c->next) {
        undef_judge_node(c, ctx);
    }
}

// 診断の子プロセス用エントリ: 脱糖後の木（user_prog）から
// 未定義の読みを集める。第1段で全関数の束縛を集めてから、第2段で
// 文脈ごとに判定する（ラムダの文脈は第1段で作られたものを引く）
void lsp_collect_variable_diagnostics(Function* user_prog, const char* text, bool is_prelude,
                                      SemParams* (*params_for)(Function*),
                                      void (*collect_lambda_def)(Node*)) {
    unused_doc_is_prelude = is_prelude;
    find_params = params_for;
    walk_lambda_def = collect_lambda_def;
    undef_src = text;
    undef_src_len = (long)strlen(text);
    undef_use_count = 0;
    undef_ctxs = NULL;
    undef_gname_count = 0;
    undef_depth = 0;
    undef_synthetic_unpack_count = 0;
    unused_binds = NULL;
    undef_print_shadowed = false;
    for (Function* f = user_prog; f; f = f->next) {
        if (f->name && f->len == 5 && !memcmp(f->name, "print", 5)) {
            undef_print_shadowed = true;
        }
    }
    // 型検査側（check_funcall）のシャドウ判定と条件を揃える:
    // 関数だけでなく、クラス `print` の定義でも組み込み print は
    // シャドウされる
    if (find_class("print", 5)) {
        undef_print_shadowed = true;
    }
    for (Function* f = user_prog; f; f = f->next) {
        if (f->is_lambda) {
            continue;
        }
        UndefCtx* ctx = undef_ctx_new(f, NULL);
        undef_collect_chain(f->body, ctx);
    }
    for (UndefCtx* c = undef_ctxs; c; c = c->next_all) {
        undef_depth = 0;
        undef_judge_chain(c->fn->body, c);
    }
}

// 集めた未定義の読みを、型検査由来の診断（error_diags）と突き合わ
// せて、漏れている分だけを結果へ足す。型検査が同じ位置に
// 「は定義されていません」を出していれば、そちらを正とする
static void undef_merge(CheckResult* res, const char* text) {
    for (long i = 0; i < undef_use_count; i++) {
        UndefUse* u = &undef_uses[i];
        bool covered = false;
        for (int j = 0; j < error_diag_count; j++) {
            ErrorDiag* d = &error_diags[j];
            if (d->has_pos && d->src == text && d->start == u->start
                    && strstr(d->message, "は定義されていません")) {
                covered = true;
                break;
            }
        }
        if (covered) {
            continue;
        }
        OneDiag od;
        memset(&od, 0, sizeof(od));
        od.severity = 1;
        snprintf(od.message, sizeof(od.message), "変数`%.*s`は定義されていません",
                 u->name_len, u->name);
        od.start_off = u->start;
        od.end_off = u->end;
        bool dup = false;
        for (int j = 0; j < res->count; j++) {
            OneDiag* e = &res->diags[j];
            if (e->start_off == od.start_off && e->end_off == od.end_off
                    && !strcmp(e->message, od.message)) {
                dup = true;
                break;
            }
        }
        if (!dup && res->count < ERROR_DIAG_MAX) {
            res->diags[res->count++] = od;
        }
    }
}

// 未使用変数の警告: 解析が記録した束縛のうち、
// 読みが一度も無いもの（ループ変数は本体での代入でも使用とみなす）
// を、最初の束縛位置へ severity Warning の診断として追加する
static void unused_merge(CheckResult* res, const char* text) {
    long n = 0;
    for (UnusedBind* b = unused_binds; b; b = b->next) {
        n++;
    }
    if (n == 0) {
        return;
    }
    UnusedBind** arr = malloc((size_t)n * sizeof(UnusedBind*));
    long i = 0;
    for (UnusedBind* b = unused_binds; b; b = b->next) {
        arr[i++] = b;
    }
    // 記録は新しい順に積まれているため、開始位置の昇順に並べ替えて
    // ソース順に出す（件数は小さいので単純な選択ソートで足りる）
    for (long a = 0; a < n; a++) {
        for (long c = a + 1; c < n; c++) {
            if (arr[c]->start < arr[a]->start) {
                UnusedBind* tmp = arr[a];
                arr[a] = arr[c];
                arr[c] = tmp;
            }
        }
    }
    for (long k = 0; k < n; k++) {
        UnusedBind* b = arr[k];
        if (b->read || (b->is_loop && b->written)) {
            continue;
        }
        OneDiag od;
        memset(&od, 0, sizeof(od));
        od.severity = 2;
        od.unused_var = true;
        snprintf(od.message, sizeof(od.message), "変数`%.*s`は使われていません",
                 b->name_len, b->name);
        od.start_off = b->start;
        od.end_off = b->end;
        bool dup = false;
        for (int j = 0; j < res->count; j++) {
            OneDiag* e = &res->diags[j];
            if (e->start_off == od.start_off && e->end_off == od.end_off
                    && !strcmp(e->message, od.message)) {
                dup = true;
                break;
            }
        }
        if (!dup && res->count < ERROR_DIAG_MAX) {
            res->diags[res->count++] = od;
        }
    }
    free(arr);
}

void lsp_merge_variable_diagnostics(CheckResult* res, const char* text) {
    undef_merge(res, text);
    unused_merge(res, text);
}
