#include "typecheck_internal.h"
#include "parse/parse_internal.h"

// ---- クラスインスタンスの生成管理（後段解析） ----
//
// 保持変数（holder）: クラス型の名前付きローカル変数と、単一の
// エントリ関数だけが触ると証明できたグローバル。保持変数への
// 束縛のうち「生成」（門を通過した構築か returns_owned 呼び出しの
// 戻り値）を所有として記録し、死亡地点（付け替え・スコープ終了・
// 関数終了）で解放する。エスケープ事象（格納・別名束縛・捕捉・
// アドレス取得・保持しうる呼び出しへの受け渡し等）が構文的にあり
// うる保持変数には実行時所有フラグ（フレームスロット）を割り、
// エスケープ位置の読み取り直後にフラグを落とす注釈を付ける。
// フラグ無しにできるのは、生成束縛のみでエスケープ事象が皆無の
// 非引数ローカルだけ（無条件解放）。引数は入口状態が非所有のため
// 常にフラグ付きにする

typedef struct GenHolder GenHolder;
struct GenHolder {
    bool global;
    int off;              // ローカル: スロットオフセット
    char* name;           // グローバル: 名前
    int len;
    Type* type;           // TY_CLASS
    int flag_off;         // 所有フラグのフレームオフセット（0 = 無し）
    bool disqualified;
    bool is_param;
    bool has_gen_bind;
    bool has_other_bind;
    bool has_escape;
    bool has_return_read;
    GenHolder* next;
};

typedef struct GenBind GenBind;
struct GenBind {
    Node* assign;         // ND_ASSIGN
    GenHolder* holder;
    bool is_gen;
    // 束縛された生成が、束縛式の値として格納位置へそのまま流れ
    // る形（[(x = C(5)); n] など）。格納の直後にフラグを落とす
    bool escape_after;
    GenBind* next;
};

typedef struct GenClearSite GenClearSite;
struct GenClearSite {
    Node* node;           // 読み取りノード（または OP_ADDR の単項ノード）
    GenHolder* holder;
    GenClearSite* next;
};

typedef struct GenRetSite GenRetSite;
struct GenRetSite {
    Node* ret;            // ND_RETURN
    Node* read;           // その子の素の読み取り
    GenHolder* holder;
    GenRetSite* next;
};

typedef struct GenLambdaSite GenLambdaSite;
struct GenLambdaSite {
    Node* lambda;         // ND_LAMBDA
    Capture* capture;
    GenHolder* holder;
    GenLambdaSite* next;
};

typedef struct GenExchange GenExchange;
struct GenExchange {
    Node* node;
    GenHolder* left;
    GenHolder* right;
    GenExchange* next;
};

// 退避束縛の候補の一覧。list を全件の処理に、index をスロット番号からの検索に使う
typedef struct TempSlot TempSlot;
typedef struct {
    TempSlot* list;
    PtrMap index;
} TempSlots;

// 読みを囲むノードの連鎖（内側から外側へ）。文の境界で切る
typedef struct CopyPath CopyPath;
struct CopyPath {
    Node* node;
    const CopyPath* parent;
    CopyPath* next_alloc;
};

// 関数本体で各スロットが読まれる位置。node が NULL ならラムダによる捕捉
typedef struct CopySite CopySite;
struct CopySite {
    Node* node;
    const CopyPath* path;
    bool by_ref;     // 捕捉が参照か
    CopySite* next;
};

typedef struct {
    PtrMap sites;    // スロット → CopySite の列
    CopyPath* paths; // 解放するための一覧
    bool isolated;   // 上書き時の解放用。分岐やブロックの値が使われる文脈も残す
} CopyIndex;

typedef struct GenScan GenScan;
struct GenScan {
    Function* fn;
    TempSlots temps;
    CopyIndex copy_index; // gen_scan_owned_slot が作る
    bool copy_indexed;
    GenHolder* holders;
    GenBind* binds;
    GenClearSite* clears;
    GenRetSite* rets;
    GenLambdaSite* lambdas;
    GenExchange* exchanges;
};

// 単一エントリだけが触るグローバルの門（昇格解析と同じ
// 証明を、型検査側で持ち直す）。gate_fn(name) が、そのグローバルを
// 保持対象にできる関数（無ければ NULL）を返すための事前計算
typedef struct GAccess GAccess;
struct GAccess {
    char* name;
    int len;
    Function* fn;
    GAccess* next;
};

static GAccess* gen_gaccess;
static Function** gen_entries;
static int gen_nentries;

static void gen_note_gvar(Node* e, Function* fn) {
    if (e->kind != ND_GVAR || !e->name) {
        return;
    }
    for (GAccess* a = gen_gaccess; a; a = a->next) {
        if (a->fn == fn && a->len == e->len
                && !memcmp(a->name, e->name, e->len)) {
            return;
        }
    }
    GAccess* a = calloc(1, sizeof(GAccess));
    a->name = e->name;
    a->len = e->len;
    a->fn = fn;
    a->next = gen_gaccess;
    gen_gaccess = a;
}

static void gen_collect_walk(Node* e, Function* fn) {
    if (!e) {
        return;
    }
    if (e->kind == ND_LAMBDA) {
        return;
    }
    gen_note_gvar(e, fn);
    gen_collect_walk(e->left_child, fn);
    gen_collect_walk(e->right_child, fn);
    gen_collect_walk(e->cond, fn);
    gen_collect_walk(e->then, fn);
    gen_collect_walk(e->els, fn);
    gen_collect_walk(e->init, fn);
    gen_collect_walk(e->inc, fn);
    gen_collect_walk(e->body, fn);
    gen_collect_walk(e->args, fn);
    gen_collect_walk(e->next, fn);
    if (e->drop_frees) {
        gen_collect_walk(e->drop_frees, fn);
    }
}

// fn が他から呼ばれているか（gp_walk と同じ走査）
static bool gen_called_walk(Node* e, Function* target) {
    if (!e) {
        return false;
    }
    if (e->kind == ND_LAMBDA) {
        return false;
    }
    if ((e->kind == ND_FUNCALL || e->kind == ND_FUNCREF)
            && e->func == target) {
        return true;
    }
    return gen_called_walk(e->left_child, target)
        || gen_called_walk(e->right_child, target)
        || gen_called_walk(e->cond, target)
        || gen_called_walk(e->then, target)
        || gen_called_walk(e->els, target)
        || gen_called_walk(e->init, target)
        || gen_called_walk(e->inc, target)
        || gen_called_walk(e->body, target)
        || gen_called_walk(e->args, target)
        || gen_called_walk(e->next, target)
        || (e->drop_frees && gen_called_walk(e->drop_frees, target));
}

static bool gen_entry_called(Function* prog, Function* target) {
    for (Function* f = prog; f; f = f->next) {
        if (!f->body) {
            continue;
        }
        if (gen_called_walk(f->body, target)) {
            return true;
        }
    }
    return false;
}

static bool gen_is_entry(Function* fn) {
    for (int i = 0; i < gen_nentries; i++) {
        if (gen_entries[i] == fn) {
            return true;
        }
    }
    return false;
}

// グローバル name の保持対象関数（門を通過すればその関数、
// しなければ NULL）
static Function* gen_global_holder_fn(char* name, int len) {
    Function* only = NULL;
    for (GAccess* a = gen_gaccess; a; a = a->next) {
        if (a->len == len && !memcmp(a->name, name, len)) {
            if (only && only != a->fn) {
                return NULL;
            }
            only = a->fn;
        }
    }
    if (!only || !gen_is_entry(only)) {
        return NULL;
    }
    if (global_is_tainted(name, len)) {
        return NULL;
    }
    return only;
}

static void gen_prepare_globals(Function* prog) {
    gen_gaccess = NULL;
    int n = 0;
    for (Function* fn = prog; fn; fn = fn->next) {
        n++;
    }
    gen_entries = calloc(n > 0 ? n : 1, sizeof(Function*));
    gen_nentries = 0;
    for (Function* fn = prog; fn; fn = fn->next) {
        if (!fn->body) {
            continue;
        }
        gen_collect_walk(fn->body, fn);
        bool entry = (fn->len == 12 && !memcmp(fn->name, "__spell_init", 12))
            || (name_is_main(fn->name, fn->len)
                && fn->nparams == 0);
        if (entry) {
            gen_entries[gen_nentries++] = fn;
        }
    }
    // 呼ばれているエントリは対象から外す
    int w = 0;
    for (int i = 0; i < gen_nentries; i++) {
        if (!gen_entry_called(prog, gen_entries[i])) {
            gen_entries[w++] = gen_entries[i];
        }
    }
    gen_nentries = w;
}

static GenHolder* gen_find_local(GenScan* gs, int off) {
    for (GenHolder* h = gs->holders; h; h = h->next) {
        if (!h->global && h->off == off) {
            return h;
        }
    }
    return NULL;
}

static GenHolder* gen_find_global(GenScan* gs, char* name, int len) {
    for (GenHolder* h = gs->holders; h; h = h->next) {
        if (h->global && h->len == len && !memcmp(h->name, name, len)) {
            return h;
        }
    }
    return NULL;
}

static GenHolder* gen_holder_of_read(GenScan* gs, Node* e) {
    if (!e) {
        return NULL;
    }
    if (e->kind == ND_LVAR) {
        return gen_find_local(gs, e->offset);
    }
    if (e->kind == ND_GVAR && e->name) {
        return gen_find_global(gs, e->name, e->len);
    }
    return NULL;
}

static GenHolder* gen_new_local(GenScan* gs, int off, Type* type) {
    GenHolder* h = calloc(1, sizeof(GenHolder));
    h->global = false;
    h->off = off;
    h->type = type;
    h->is_param = off <= layout_param_area_bytes(gs->fn->nparams);
    h->next = gs->holders;
    gs->holders = h;
    return h;
}

static GenHolder* gen_new_global(GenScan* gs, char* name, int len,
        Type* type) {
    GenHolder* h = calloc(1, sizeof(GenHolder));
    h->global = true;
    h->name = name;
    h->len = len;
    h->type = type;
    h->next = gs->holders;
    gs->holders = h;
    return h;
}

// ---- 値クラスの複製の解放 ----
//
// 値クラスの戻り値や要素の読み出しは、複製せず元の実体を指すことが
// ある。そのため解放してよい複製は、次の条件を満たす変数のものだけ:
//   - 複製が所有する部分に参照クラスがない
//   - 読みが全て、別名を外へ出さない位置にある

// 値の中にも結果にも、インスタンスを指しうる参照が無い型
static bool gen_flat_type_at(Type* t, int depth, bool nested_values) {
    if (!t || depth > 8) {
        return false;
    }
    if (is_str_type(t) || type_is_inline_scalar(t)) {
        return true;
    }
    switch (t->kind) {
        case TY_CHAR:
        // [i32] / [u8] の要素
        case TY_I32:
        case TY_U8:
        case TY_VOID:
            return true;
        case TY_ARRAY:
            return gen_flat_type_at(t->elem, depth + 1, nested_values);
        case TY_TUPLE:
            for (int i = 0; i < t->count; i++) {
                if (!gen_flat_type_at(t->elems[i], depth + 1, nested_values)) {
                    return false;
                }
            }
            return true;
        case TY_FUNC:
            return nested_values;
        case TY_CLASS:
            if (!nested_values || !type_is_value_class(t)) return false;
            for (Field* field = layout_class(t)->fields; field; field = field->next) {
                if (!gen_flat_type_at(field->type, depth + 1, true)) return false;
            }
            return true;
        default:
            return false;
    }
}

static bool gen_flat_type(Type* t) {
    return gen_flat_type_at(t, 0, false);
}

static bool gen_flat_value_class(Type* t) {
    return type_is_value_class(t) && gen_flat_type_at(t, 0, true);
}

typedef struct {
    IntSet* seen;    // 調べる値を持つスロット（途中で借りた一時スロットを含む）
    int* slots;      // seen を見つけた順に並べたもの
    int nslots;
    int cap;
    bool unsafe;
    bool allow_rw;
} GenCopyUse;

static const void* copy_site_key(int off) {
    return (const void*)((intptr_t)off + 1);
}

static void gen_copy_add_site(CopyIndex* ci, int off, Node* node,
                              const CopyPath* path, bool by_ref) {
    CopySite* site = calloc(1, sizeof(CopySite));
    site->node = node;
    site->path = path;
    site->by_ref = by_ref;
    site->next = ptr_map_get(&ci->sites, copy_site_key(off));
    ptr_map_put(&ci->sites, copy_site_key(off), site);
}

static void gen_copy_index(Node* e, const CopyPath* path, CopyIndex* ci);

static void gen_copy_index_list(Node* n, const CopyPath* path, CopyIndex* ci) {
    for (; n; n = n->next) {
        gen_copy_index(n, path, ci);
    }
}

static void gen_copy_index(Node* e, const CopyPath* path, CopyIndex* ci) {
    if (!e) {
        return;
    }
    if (e->kind == ND_LAMBDA) {
        for (Capture* cap = e->captures; cap; cap = cap->next) {
            if (!cap->src_is_env) {
                gen_copy_add_site(ci, cap->src_offset, NULL, NULL, cap->by_ref);
            }
        }
        return;
    }
    if (e->kind == ND_LVAR) {
        gen_copy_add_site(ci, e->offset, e, path, false);
    }
    CopyPath* here = calloc(1, sizeof(CopyPath));
    here->node = e;
    here->parent = path;
    here->next_alloc = ci->paths;
    ci->paths = here;
    gen_copy_index(e->left_child, here, ci);
    if (e->right_child != e->args) {
        gen_copy_index(e->right_child, here, ci);
    }
    gen_copy_index(e->cond, here, ci);
    // 文の列。値として読まれる位置ではないので親を渡さない
    const CopyPath* branch = ci->isolated && (path || e->kind == ND_CONDITIONAL)
        ? here : NULL;
    gen_copy_index_list(e->then, branch, ci);
    gen_copy_index_list(e->els, branch, ci);
    // ブロックの init は for / 内包表記を書き換える前の反復元で、評価は body の
    // 側にある。辿ると値を単独で読んでいると数え、複製が解放されなくなる
    if (e->kind == ND_BLOCK) {
        for (Node* s = e->body; s; s = s->next) {
            gen_copy_index(s, ci->isolated && path && !s->next ? here : NULL, ci);
        }
        if (ci->isolated) {
            gen_copy_index_list(e->drop_frees, NULL, ci);
        }
        return;
    }
    gen_copy_index_list(e->init, NULL, ci);
    gen_copy_index_list(e->inc, NULL, ci);
    gen_copy_index_list(e->body, ci->isolated ? here : NULL, ci);
    gen_copy_index_list(e->args, here, ci);
    if (ci->isolated) {
        gen_copy_index(e->reresolve, here, ci);
    }
}

static void gen_copy_index_free(CopyIndex* ci) {
    for (size_t i = 0; i < ci->sites.cap; i++) {
        for (CopySite* site = ci->sites.pairs[i].key ? ci->sites.pairs[i].value : NULL; site;) {
            CopySite* next = site->next;
            free(site);
            site = next;
        }
    }
    ptr_map_free(&ci->sites);
    while (ci->paths) {
        CopyPath* next = ci->paths->next_alloc;
        free(ci->paths);
        ci->paths = next;
    }
}

static void gen_copy_add_slot(GenCopyUse* cu, int off) {
    if (iset_has(cu->seen, off)) {
        return;
    }
    iset_add(&cu->seen, off);
    if (cu->nslots == cu->cap) {
        cu->cap = cu->cap ? cu->cap * 2 : 8;
        cu->slots = realloc(cu->slots, cu->cap * sizeof(int));
    }
    cu->slots[cu->nslots++] = off;
}

// 呼び出し parent の位置 e（受け手か引数）が別名を外へ出さないか
static bool gen_copy_call_ok(Node* e, Node* parent) {
    if (parent->builtin) {
        return false;
    }
    if (parent->kind == ND_MCALL && parent->left_child == e) {
        Function* f = parent->func;
        // 反復子は変数の生きている間だけ使う
        return !call_addr_escapes(parent, -1) || gen_flat_type(parent->type)
            || (f && f->from_prelude && f->len == 8 && !memcmp(f->name, "__iter__", 8));
    }
    int pi = parent->kind == ND_MCALL || (parent->kind == ND_FUNCALL && parent->klass) ? 1 : 0;
    for (Node* a = parent->args; a; a = a->next, pi++) {
        if (a != e) {
            continue;
        }
        // 無印の引数は呼び出し先が複製する
        if (parent->kind != ND_VCALL && parent->func && pi < MAX_PARAMS
                && parent->func->param_borrow[pi] == BORROW_NONE) {
            return true;
        }
        return gen_flat_type(parent->type);
    }
    return false;
}

static void gen_copy_use(Node* e, Node* parent, GenCopyUse* cu) {
    if (parent && parent->kind == ND_ASSIGN && parent->left_child == e) {
        if (cu->allow_rw && e->name
                && (!parent->bind_real || !parent->right_child
                    || !type_strict_equals(e->type, parent->right_child->type))) {
            cu->unsafe = true;
        }
        return;
    }
    if (parent && parent->kind == ND_ASSIGN && parent->right_child == e && parent->no_bind_copy
            && parent->left_child->kind == ND_LVAR && !parent->left_child->name) {
        gen_copy_add_slot(cu, parent->left_child->offset);
        return;
    }
    if (parent && (parent->kind == ND_VCOPY
            || (parent->kind == ND_NEWARRAY && parent->left_child == e)
            || (parent->kind == ND_MINMAX && parent->func
                && parent->func->param_escape[0] == ESCAPE_NO
                && parent->func->param_escape[1] == ESCAPE_NO)
            || (parent->kind == ND_RETURN && parent->ret_move_offset == e->offset))) {
        return;
    }
    if (cu->allow_rw && parent && parent->kind == ND_UNARY && parent->op.unop == OP_ADDR
            && parent->borrow_addr) {
        return;
    }
    if (parent && parent->kind == ND_MEMBER && !parent->func && gen_flat_type(parent->type)) {
        return;
    }
    if (parent && (parent->kind == ND_MCALL || parent->kind == ND_FUNCALL || parent->kind == ND_VCALL)
            && gen_copy_call_ok(e, parent)) {
        return;
    }
    cu->unsafe = true;
}

static bool gen_projection(Node* e, Node* base) {
    return e->left_child == base
        && ((e->kind == ND_MEMBER && !e->func)
            || (e->kind == ND_INDEX && base->type && base->type->kind == TY_ARRAY));
}

static bool gen_scalar_read(Type* type) {
    return type && (type_is_inline_scalar(type)
        || type->kind == TY_CHAR || type->kind == TY_I32 || type->kind == TY_U8);
}

// 上書きする場所の実体は、外からも式の途中からも使われていない必要が
// ある。場所の読みはスカラー、複製、またはその場への束縛だけを認める。
static bool gen_isolated_use(Node* e, const CopyPath* path, bool allow_store) {
    Node* root = e;
    while (path && gen_projection(path->node, e)) {
        e = path->node;
        path = path->parent;
    }
    if (!path) {
        return gen_scalar_read(e->type);
    }
    Node* parent = path->node;
    if (gen_scalar_read(e->type)) {
        return parent->kind != ND_UNARY || parent->op.unop != OP_ADDR;
    }
    switch (parent->kind) {
        case ND_ASSIGN:
            return allow_store && !path->parent && parent->left_child == e
                && parent->bind_real && !parent->no_bind_copy && parent->right_child
                && type_strict_equals(e->type, parent->right_child->type);
        case ND_COPY:
        case ND_TCOPY:
        case ND_VCOPY:
        case ND_LEN:
            return parent->left_child == e;
        case ND_RETURN:
            return e == root && parent->left_child == e;
        case ND_EXCHANGE_SLOTS:
            // 要素を渡すのは同じ配列内の行の入れ替えだけで、別名は増えない。
            // 変数ごとの交換は実体が別の変数へ移る
            return e != root;
        default:
            return false;
    }
}

static void gen_copy_read(const CopySite* site, GenCopyUse* cu) {
    Node* e = site->node;
    Node* parent = site->path ? site->path->node : NULL;
    // 入れ子の値フィールドを通る読みは、末端まで辿って別名の
    // 有無を確かめる。排他的な rw の判定には従来の規則を使う。
    if (cu->allow_rw || !parent || parent->kind != ND_MEMBER
            || !gen_projection(parent, e) || !type_is_value_class(parent->type)
            || !gen_isolated_use(e, site->path, false)) {
        gen_copy_use(e, parent, cu);
    }
}

// スロット off が持つ値クラスの複製を、そのスロットだけが指し続けるか。
// ci は関数本体の索引
static bool gen_copy_owned_slot(const CopyIndex* ci, int off, Type* type, bool allow_rw) {
    if (!gen_flat_value_class(type)) {
        return false;
    }
    GenCopyUse cu = { .allow_rw = allow_rw };
    gen_copy_add_slot(&cu, off);
    for (int i = 0; i < cu.nslots && !cu.unsafe; i++) {
        for (CopySite* site = ptr_map_get(&ci->sites, copy_site_key(cu.slots[i]));
                site && !cu.unsafe; site = site->next) {
            if (site->node) {
                gen_copy_read(site, &cu);
            } else {
                cu.unsafe = site->by_ref || allow_rw;
            }
        }
    }
    iset_free(cu.seen);
    free(cu.slots);
    return !cu.unsafe;
}

// 根のスロットの部分値が、外にも式の途中にも残らないか
static bool gen_isolated_value_slot(Function* fn, const CopyIndex* ci, Node* root) {
    if (root->offset <= layout_param_area_bytes(fn->nparams)
            || !gen_flat_type_at(root->type, 0, true)) {
        return false;
    }
    for (CopySite* site = ptr_map_get(&ci->sites, copy_site_key(root->offset));
            site; site = site->next) {
        if (!site->node || !type_strict_equals(site->node->type, root->type)
                || !gen_isolated_use(site->node, site->path, true)) {
            return false;
        }
    }
    return true;
}

void gen_mark_isolated_stores(Function* fn, const IsolatedStore* stores) {
    if (!stores) {
        return;
    }
    CopyIndex ci = { .isolated = true };
    gen_copy_index_list(fn->body, NULL, &ci);
    // 同じ根に対する上書きが複数あっても、検査は一度で済ませる
    PtrMap results = {0}; // 根のスロット → 1: 解放できる、2: できない
    for (const IsolatedStore* s = stores; s; s = s->next) {
        if (s->assign->drop_veto) {
            continue;
        }
        const void* key = copy_site_key(s->root->offset);
        intptr_t result = (intptr_t)ptr_map_get(&results, key);
        if (!result) {
            result = gen_isolated_value_slot(fn, &ci, s->root) ? 1 : 2;
            ptr_map_put(&results, key, (void*)result);
        }
        if (result == 1) {
            s->assign->drop_old = true;
        }
    }
    ptr_map_free(&results);
    gen_copy_index_free(&ci);
}

bool rw_value_class_slot(Function* fn, int off, Type* type) {
    if (!gen_flat_value_class(type)) {
        return false;
    }
    CopyIndex ci = {0};
    gen_copy_index_list(fn->body, NULL, &ci);
    bool owned = gen_copy_owned_slot(&ci, off, type, true);
    gen_copy_index_free(&ci);
    return owned;
}

// この解析中は木の形が変わらないので、読み位置の索引は一度だけ作る
static bool gen_scan_owned_slot(GenScan* gs, int off, Type* type) {
    if (!gs->copy_indexed) {
        gs->copy_indexed = true;
        gen_copy_index_list(gs->fn->body, NULL, &gs->copy_index);
    }
    return gen_copy_owned_slot(&gs->copy_index, off, type, false);
}

// ---- 走査1: 保持変数の登録と束縛の分類 ----

static void gen_record_bind(GenScan* gs, Node* assign, GenHolder* h) {
    Node* rhs = assign->right_child;
    // 自分自身への束縛（x = x）はコピーが生じないため対象外
    if (rhs && ((rhs->kind == ND_LVAR && !h->global && rhs->offset == h->off)
            || (rhs->kind == ND_GVAR && h->global && rhs->name
                && rhs->len == h->len
                && !memcmp(rhs->name, h->name, h->len)))) {
        return;
    }
    bool is_gen = gen_is_generation_expr(rhs)
        || (type_is_value_class(h->type) && (assign->multi_move || temp_is_producer(rhs)) && !h->global
            && gen_scan_owned_slot(gs, h->off, h->type));
    if (is_gen) {
        h->has_gen_bind = true;
    } else {
        h->has_other_bind = true;
    }
    GenBind* b = calloc(1, sizeof(GenBind));
    b->assign = assign;
    b->holder = h;
    b->is_gen = is_gen;
    b->next = gs->binds;
    gs->binds = b;
}

static void gen_walk1(Node* e, GenScan* gs) {
    if (!e) {
        return;
    }
    if (e->kind == ND_LAMBDA) {
        return;
    }
    if (e->kind == ND_LVAR && e->name && e->type
            && e->type->kind == TY_CLASS && !is_str_type(e->type)
            && !type_is_enum_class(e->type)) {
        if (!gen_find_local(gs, e->offset)) {
            gen_new_local(gs, e->offset, e->type);
        }
    }
    if (e->kind == ND_GVAR && e->name && e->type
            && e->type->kind == TY_CLASS && !is_str_type(e->type)
            && !type_is_enum_class(e->type)) {
        if (!gen_find_global(gs, e->name, e->len)
                && gen_global_holder_fn(e->name, e->len) == gs->fn) {
            gen_new_global(gs, e->name, e->len, e->type);
        }
    }
    if (e->kind == ND_ASSIGN && e->left_child && !e->multi_save
            && !e->multi_free) {
        Node* t = e->left_child;
        GenHolder* h = NULL;
        if (t->kind == ND_LVAR) {
            h = gen_find_local(gs, t->offset);
            if (!h && t->name && t->type && t->type->kind == TY_CLASS
                    && !type_is_enum_class(t->type)) {
                h = gen_new_local(gs, t->offset, t->type);
            }
        } else if (t->kind == ND_GVAR && t->name) {
            h = gen_find_global(gs, t->name, t->len);
            if (!h && t->type && t->type->kind == TY_CLASS && !is_str_type(t->type)
                    && !type_is_enum_class(t->type)
                    && gen_global_holder_fn(t->name, t->len) == gs->fn) {
                h = gen_new_global(gs, t->name, t->len, t->type);
            }
        }
        if (h) {
            if (e->multi_bind) {
                h->disqualified = true;
            } else {
                gen_record_bind(gs, e, h);
            }
        }
    }
    gen_walk1(e->left_child, gs);
    gen_walk1(e->right_child, gs);
    gen_walk1(e->cond, gs);
    gen_walk1(e->then, gs);
    gen_walk1(e->els, gs);
    gen_walk1(e->init, gs);
    gen_walk1(e->inc, gs);
    gen_walk1(e->body, gs);
    gen_walk1(e->args, gs);
    gen_walk1(e->next, gs);
    if (e->drop_frees) {
        gen_walk1(e->drop_frees, gs);
    }
}

// ---- 一時スロットの透過性 ----
//
// コンパイラが合成する退避束縛（安全添え字・Pos 添字・Dict 複合
// 代入など）は、保持変数の素読みを無名の一時スロットへ移す。
// そのスロットの読みが全て「保持しない位置」（非保持メソッドの
// レシーバ・フィールド読み・添え字位置・別の一時スロットへの
// 再退避）に限られる場合、その退避はエスケープではない（透過）。
// 透過でない退避束縛の右辺読みは、通常の別名束縛と同じく
// エスケープとして扱う

typedef struct TempSlot TempSlot;
struct TempSlot {
    int slot;
    bool transparent;
    bool bad;             // 読みの位置に保持しうるものがあった
    TempSlot* next;
};

static TempSlot* gen_temp_find(const TempSlots* temps, int slot) {
    return ptr_map_get(&temps->index, (const void*)((intptr_t)slot + 1));
}

// 退避束縛の候補（一時スロットへの代入）を集める
static void gen_temp_collect(Node* e, TempSlots* temps) {
    if (!e) {
        return;
    }
    if (e->kind == ND_LAMBDA) {
        return;
    }
    if (e->kind == ND_ASSIGN && e->left_child
            && e->left_child->kind == ND_LVAR && !e->left_child->name
            && !e->multi_bind && !e->multi_save && !e->multi_free) {
        int slot = e->left_child->offset;
        if (!gen_temp_find(temps, slot)) {
            TempSlot* t = calloc(1, sizeof(TempSlot));
            t->slot = slot;
            t->next = temps->list;
            temps->list = t;
            ptr_map_put(&temps->index, (const void*)((intptr_t)slot + 1), t);
        }
    }
    gen_temp_collect(e->left_child, temps);
    gen_temp_collect(e->right_child, temps);
    gen_temp_collect(e->cond, temps);
    gen_temp_collect(e->then, temps);
    gen_temp_collect(e->els, temps);
    gen_temp_collect(e->init, temps);
    gen_temp_collect(e->inc, temps);
    gen_temp_collect(e->body, temps);
    gen_temp_collect(e->args, temps);
    gen_temp_collect(e->next, temps);
    if (e->drop_frees) {
        gen_temp_collect(e->drop_frees, temps);
    }
}

// スロットの読みの位置を親ノードで判定し、保持しうる位置が
// あれば bad にする。再退避先の一時スロットは、その透過性が
// 確定してから判定するため、呼び出し側で固定点を回す
static void gen_temp_check_reads(Node* e, Node* parent, const TempSlots* temps) {
    if (!e) {
        return;
    }
    if (e->kind == ND_LAMBDA) {
        // 捕捉は保持（src_offset が一致するスロットは不透過）
        for (Capture* cap = e->captures; cap; cap = cap->next) {
            if (cap->src_is_env) {
                continue;
            }
            TempSlot* t = gen_temp_find(temps, cap->src_offset);
            if (t) {
                t->bad = true;
            }
        }
        return;
    }
    if (e->kind == ND_LVAR) {
        TempSlot* t = gen_temp_find(temps, e->offset);
        if (t && parent) {
            bool is_target = parent->kind == ND_ASSIGN
                && parent->left_child == e;
            if (!is_target) {
                bool safe = false;
                if (parent->kind == ND_MCALL
                        && parent->left_child == e) {
                    safe = !call_addr_escapes(parent, -1);
                } else if (parent->kind == ND_BINOP
                        || parent->kind == ND_MEMBER
                        || parent->kind == ND_SAFEIDX) {
                    // ND_BINOP の被演算子読みが安全なのは、クラス型の
                    // 二項演算が検査の段階で全て ND_MCALL へ書き換え
                    // られる（rewrite_to_mcall。合成された二項演算も
                    // check_node を通る）ため、解析時点で残る
                    // ND_BINOP の被演算子は int / inf / アドレスだけ
                    // で、保持されようがないことによる。クラス値が
                    // ND_MCALL の被演算子になる形は上の分岐と、
                    // 束縛式が被演算子になる形（連鎖比較の退避）は
                    // 下の ND_ASSIGN の分類で扱う
                    safe = true;
                } else if (parent->kind == ND_INDEX
                        && parent->right_child == e) {
                    safe = true;
                } else if (parent->kind == ND_ASSIGN
                        && parent->right_child == e
                        && parent->left_child
                        && parent->left_child->kind == ND_LVAR
                        && !parent->left_child->name) {
                    // 別の一時スロットへの再退避: 退避先が透過なら安全
                    TempSlot* dst = gen_temp_find(temps,
                        parent->left_child->offset);
                    safe = dst && dst->transparent;
                }
                if (!safe) {
                    t->bad = true;
                }
            }
        }
    }
    if (e->kind == ND_ASSIGN && parent && e->left_child
            && e->left_child->kind == ND_LVAR) {
        TempSlot* t = gen_temp_find(temps, e->left_child->offset);
        // 退避束縛そのものが式の被演算子になっている形（連鎖比較
        // の中間オペランド退避が比較＝メソッド呼び出しの被演算子
        // になる）: 束縛式の値はそのまま親の位置へ流れるため、
        // スロットの読みを親の位置で分類する。文として現れる
        // 束縛（値は捨てられる）は、親の子フィールドにこの束縛が
        // 入っている場合にだけ現れるので、被演算子の場合だけを
        // 対象にする
        bool operand = parent->left_child == e
            || parent->right_child == e
            || parent->cond == e
            || parent->args == e;
        if (t && operand) {
            bool safe = false;
            if (parent->kind == ND_MCALL
                    && parent->left_child == e) {
                safe = !call_addr_escapes(parent, -1);
            } else if (parent->kind == ND_BINOP
                    || parent->kind == ND_MEMBER
                    || parent->kind == ND_SAFEIDX) {
                safe = true;
            } else if (parent->kind == ND_INDEX
                    && parent->right_child == e) {
                safe = true;
            } else if (parent->kind == ND_ASSIGN
                    && parent->right_child == e
                    && parent->left_child
                    && parent->left_child->kind == ND_LVAR
                    && !parent->left_child->name) {
                TempSlot* dst = gen_temp_find(temps,
                    parent->left_child->offset);
                safe = dst && dst->transparent;
            }
            if (!safe) {
                t->bad = true;
            }
        }
    }
    if (e->kind == ND_UNARY && e->op.unop == OP_ADDR && !e->borrow_addr) {
        int off;
        char* gname;
        int glen;
        if (addr_owner(e, &off, &gname, &glen) && !gname) {
            TempSlot* t = gen_temp_find(temps, off);
            if (t) {
                t->bad = true;
            }
        }
    }
    gen_temp_check_reads(e->left_child, e, temps);
    gen_temp_check_reads(e->right_child, e, temps);
    gen_temp_check_reads(e->cond, e, temps);
    gen_temp_check_reads(e->then, e, temps);
    gen_temp_check_reads(e->els, e, temps);
    gen_temp_check_reads(e->init, e, temps);
    gen_temp_check_reads(e->inc, e, temps);
    gen_temp_check_reads(e->body, e, temps);
    gen_temp_check_reads(e->args, e, temps);
    gen_temp_check_reads(e->next, e, temps);
    if (e->drop_frees) {
        gen_temp_check_reads(e->drop_frees, e, temps);
    }
}

static TempSlots gen_transparent_temps(Function* fn) {
    TempSlots temps = {0};
    gen_temp_collect(fn->body, &temps);
    TempSlot* list = temps.list;
    // 全スロットを透過と仮置きし、悪い読みが見つかったものと、
    // 悪いスロットへ再退避するものを単調に落とす
    for (TempSlot* t = list; t; t = t->next) {
        t->transparent = true;
    }
    bool changed = true;
    while (changed) {
        changed = false;
        for (TempSlot* t = list; t; t = t->next) {
            t->bad = false;
        }
        gen_temp_check_reads(fn->body, NULL, &temps);
        for (TempSlot* t = list; t; t = t->next) {
            if (t->transparent && t->bad) {
                t->transparent = false;
                changed = true;
            }
        }
    }
    return temps;
}

// ---- 走査2: エスケープ事象の注釈 ----

static void gen_add_clear(GenScan* gs, Node* node, GenHolder* h) {
    h->has_escape = true;
    GenClearSite* s = calloc(1, sizeof(GenClearSite));
    s->node = node;
    s->holder = h;
    s->next = gs->clears;
    gs->clears = s;
}

static void gen_scan_expr(Node* e, GenScan* gs);
static void gen_scan_list(Node* n, GenScan* gs);
static void gen_scan_place(Node* e, GenScan* gs);
static void gen_scan_store_value(Node* e, GenScan* gs);
static bool gen_bare_read(Node* e, GenScan* gs, bool store_pos);

// 束縛されたばかりの生成が、束縛式の値として格納位置へそのまま
// 流れる場合の記録。対象保持者のこの束縛は「束縛直後にエスケー
// プ」として印を付け、注釈側で gen_arm を落とす（格納の直後に
// フラグを 0 にする）。束縛記録が無い形（multi_bind で失格した
// 保持者など）は、保持者側の has_escape だけで保守側に倒れる。
// 一致する記録は全てに印を付ける: 書き換え後の呼び出しノードは
// args と right_child の両方から同じ子に届くため（rewrite_to_mcall
// は args = right_child とし、right_child を消さない）、走査1は
// 同じ束縛を複数件記録しうる。1件だけに印を付けると、注釈側で
// 印の無い記録が gen_arm を上書きしてしまう
static void gen_mark_bind_escape(GenScan* gs, Node* assign,
        GenHolder* h) {
    h->has_escape = true;
    for (GenBind* b = gs->binds; b; b = b->next) {
        if (b->assign == assign && b->holder == h) {
            b->escape_after = true;
        }
    }
}

// 式が「置かれた位置へ値をそのまま届ける」形か（束縛式・
// ブロック・条件式）。summary_scan_expr / owned_scan_expr が
// escape_pos を伝播させる形と対応する
static bool gen_is_value_form(Node* e) {
    return e && (e->kind == ND_ASSIGN || e->kind == ND_BLOCK
        || e->kind == ND_IF || e->kind == ND_CONDITIONAL || e->kind == ND_MINMAX
        || (e->kind == ND_RANGESUM && e->val == 3));
}

// 格納位置（fill・配列リテラルの要素・append の引数・矢印の値・
// 保持する呼び出しの引数など）に置かれた式の走査。その位置へ
// 届いた値はヒープ側へ格納されるため、保持変数の素読みは
// エスケープとして扱い、値を届ける複合形（束縛式・ブロック・
// 条件式）の中へも格納の文脈を伝播させる。素読みだけを特別
// 扱いして複合形を通常走査に落とすと、束縛式が束縛した新規
// 生成が格納で落ちず、束縛先の死亡処理で解放されてしまう
static void gen_scan_store_value(Node* e, GenScan* gs) {
    if (!e) {
        return;
    }
    if (e->kind == ND_LVAR || e->kind == ND_GVAR) {
        gen_bare_read(e, gs, true);
        return;
    }
    if (e->kind == ND_ASSIGN) {
        Node* t = e->left_child;
        Node* rhs = e->right_child;
        if (t && t->kind == ND_LVAR && !t->name) {
            // コンパイラの一時スロットへの退避束縛は、透過性解析
            // が読みの位置を別途分類しているため通常走査に任せる
            gen_scan_expr(e, gs);
            return;
        }
        gen_scan_place(t, gs);
        gen_scan_store_value(rhs, gs);
        // 束縛されたばかりの生成がそのまま格納へ流れる形:
        // 対象保持者のこの束縛に印を付ける
        if (rhs && t && (t->kind == ND_LVAR || t->kind == ND_GVAR)
                && (gen_is_generation_expr(rhs) || type_is_value_class(t->type))) {
            GenHolder* h = gen_holder_of_read(gs, t);
            if (h) {
                gen_mark_bind_escape(gs, e, h);
            }
        }
        return;
    }
    if (e->kind == ND_BLOCK) {
        // ブロックの値は最後の文の値（summary / owned と同じ）
        Node* last = e->body;
        if (!last) {
            return;
        }
        while (last->next) {
            last = last->next;
        }
        for (Node* s = e->body; s != last; s = s->next) {
            gen_scan_expr(s, gs);
        }
        gen_scan_store_value(last, gs);
        return;
    }
    if (e->kind == ND_IF || e->kind == ND_CONDITIONAL) {
        gen_scan_expr(e->cond, gs);
        gen_scan_store_value(e->then, gs);
        gen_scan_store_value(e->els, gs);
        return;
    }
    if (e->kind == ND_MINMAX) {
        for (Node* arg = e->args; arg; arg = arg->next) {
            gen_scan_store_value(arg, gs);
        }
        return;
    }
    if (e->kind == ND_RANGESUM && e->val == 3) {
        gen_scan_store_value(e->left_child, gs);
        return;
    }
    gen_scan_expr(e, gs);
}

// 素の保持変数読み取りが値位置に現れた場合の処理。
// store_pos ならエスケープ（フラグを落とす）
static bool gen_bare_read(Node* e, GenScan* gs, bool store_pos) {
    GenHolder* h = gen_holder_of_read(gs, e);
    if (!h) {
        return false;
    }
    if (store_pos) {
        gen_add_clear(gs, e, h);
    }
    return true;
}

// 内包表記の中は保守的に扱う（要素式の読み取りは全てエスケープ側）
static void gen_clear_all_reads(Node* e, GenScan* gs) {
    if (!e) {
        return;
    }
    if (e->kind == ND_LAMBDA) {
        return;
    }
    GenHolder* h = gen_holder_of_read(gs, e);
    if (h) {
        gen_add_clear(gs, e, h);
    }
    gen_clear_all_reads(e->left_child, gs);
    gen_clear_all_reads(e->right_child, gs);
    gen_clear_all_reads(e->cond, gs);
    gen_clear_all_reads(e->then, gs);
    gen_clear_all_reads(e->els, gs);
    gen_clear_all_reads(e->init, gs);
    gen_clear_all_reads(e->inc, gs);
    gen_clear_all_reads(e->body, gs);
    gen_clear_all_reads(e->args, gs);
    gen_clear_all_reads(e->next, gs);
    if (e->drop_frees) {
        gen_clear_all_reads(e->drop_frees, gs);
    }
}

static void gen_scan_place(Node* e, GenScan* gs) {
    if (!e) {
        return;
    }
    switch (e->kind) {
        case ND_INDEX:
            gen_scan_place(e->left_child, gs);
            gen_scan_expr(e->right_child, gs);
            return;
        case ND_MEMBER:
            gen_scan_place(e->left_child, gs);
            return;
        case ND_UNARY:
            if (e->op.unop == OP_DEREF) {
                gen_scan_expr(e->left_child, gs);
                return;
            }
            gen_scan_expr(e, gs);
            return;
        case ND_LVAR:
        case ND_GVAR:
        case ND_CAPVAR:
            return;
        default:
            gen_scan_expr(e, gs);
            return;
    }
}

static void gen_scan_expr(Node* e, GenScan* gs) {
    if (!e) {
        return;
    }
    switch (e->kind) {
        case ND_EXCHANGE_SLOTS: {
            if (e->body) {
                gen_scan_list(e->body, gs);
                return;
            }
            GenExchange* exchange = calloc(1, sizeof(GenExchange));
            exchange->node = e;
            exchange->left = gen_holder_of_read(gs, e->left_child);
            exchange->right = gen_holder_of_read(gs, e->right_child);
            exchange->next = gs->exchanges;
            gs->exchanges = exchange;
            return;
        }
        case ND_LVAR:
        case ND_GVAR:
            gen_bare_read(e, gs, false);
            return;
        case ND_ASSIGN: {
            gen_scan_place(e->left_child, gs);
            Node* rhs = e->right_child;
            if (rhs && (rhs->kind == ND_LVAR || rhs->kind == ND_GVAR)) {
                // 束縛の右辺の素読みは別名・格納（エスケープ）。
                // 対象自身への束縛と、透過な一時スロットへの
                // 退避だけは例外
                Node* t = e->left_child;
                bool self_bind = (t->kind == rhs->kind)
                    && ((rhs->kind == ND_LVAR && t->offset == rhs->offset)
                        || (rhs->kind == ND_GVAR && rhs->name && t->name
                            && rhs->len == t->len
                            && !memcmp(rhs->name, t->name, t->len)));
                bool stash = t->kind == ND_LVAR && !t->name
                    && gen_temp_find(&gs->temps, t->offset)
                    && gen_temp_find(&gs->temps, t->offset)->transparent;
                if (!self_bind && !stash) {
                    gen_bare_read(rhs, gs, true);
                }
            } else if (gen_is_value_form(rhs)) {
                // 束縛式・ブロック・条件式が値を届ける形では、
                // 届いた値がこの束縛先へ別名として入る（格納と
                // 同じ）ため、格納の文脈で辿る。透過な一時
                // スロットへの退避だけは例外として通常走査に
                // 任せる（対象自身への束縛にあたる例外は、
                // 届ける側の内側の束縛ごとに判定される）
                Node* t = e->left_child;
                bool stash = t->kind == ND_LVAR && !t->name
                    && gen_temp_find(&gs->temps, t->offset)
                    && gen_temp_find(&gs->temps, t->offset)->transparent;
                if (stash) {
                    gen_scan_expr(rhs, gs);
                } else {
                    gen_scan_store_value(rhs, gs);
                }
            } else {
                gen_scan_expr(rhs, gs);
            }
            return;
        }
        case ND_RETURN: {
            Node* c = e->left_child;
            if (c && (c->kind == ND_LVAR || c->kind == ND_GVAR)) {
                GenHolder* h = gen_holder_of_read(gs, c);
                if (h) {
                    h->has_return_read = true;
                    GenRetSite* s = calloc(1, sizeof(GenRetSite));
                    s->ret = e;
                    s->read = c;
                    s->holder = h;
                    s->next = gs->rets;
                    gs->rets = s;
                    return;
                }
            }
            if (gen_is_value_form(c)) {
                // 束縛式などが届ける値を返す形: 届いた生成は
                // 呼び出し側へ渡るため、この関数では解放しない
                // （素読みの移転候補にはせず、保守側の格納扱い
                // にする）
                gen_scan_store_value(c, gs);
                return;
            }
            gen_scan_expr(c, gs);
            return;
        }
        case ND_FUNCALL:
        case ND_MCALL:
        case ND_VCALL: {
            if (e->kind == ND_MCALL) {
                Node* r = e->left_child;
                if (r && (r->kind == ND_LVAR || r->kind == ND_GVAR)) {
                    gen_bare_read(r, gs, call_addr_escapes(e, -1));
                } else if (r && call_addr_escapes(e, -1)
                        && gen_is_value_form(r)) {
                    // 保持するメソッドのレシーバに、束縛式などが
                    // 届ける値を渡す形は格納と同じ扱い
                    gen_scan_store_value(r, gs);
                } else {
                    gen_scan_expr(r, gs);
                }
            } else if (e->kind == ND_VCALL) {
                gen_scan_expr(e->left_child, gs);
            }
            int ai = 0;
            for (Node* a = e->args; a; a = a->next, ai++) {
                bool escapes = call_addr_escapes(e, ai) && !call_copies_value_arg(e, ai);
                if (a->kind == ND_LVAR || a->kind == ND_GVAR) {
                    gen_bare_read(a, gs, escapes);
                } else if (escapes && gen_is_value_form(a)) {
                    // 保持する呼び出しの引数に、束縛式などが
                    // 届ける値を渡す形は格納と同じ扱い
                    gen_scan_store_value(a, gs);
                } else {
                    gen_scan_expr(a, gs);
                }
            }
            return;
        }
        case ND_APPEND: {
            gen_scan_place(e->left_child, gs);
            gen_scan_store_value(e->args, gs);
            return;
        }
        case ND_ARRAY:
        case ND_TUPLE:
        case ND_ENUM_MAKE:
            for (Node* a = e->kind == ND_ARRAY ? e->body : e->args; a; a = a->next) {
                gen_scan_store_value(a, gs);
            }
            return;
        case ND_NEWARRAY: {
            Type* elem = e->type ? e->type->elem : NULL;
            if (type_is_owned_class(elem) || (elem && (elem->kind == TY_ARRAY
                    || elem->kind == TY_TUPLE))) {
                gen_scan_expr(e->left_child, gs);
            } else {
                gen_scan_store_value(e->left_child, gs);
            }
            gen_scan_expr(e->right_child, gs);
            return;
        }
        case ND_MINMAX: {
            bool keeps_operands = !type_is_value_class(e->type) || !e->func
                || e->func->param_escape[0] != ESCAPE_NO
                || e->func->param_escape[1] != ESCAPE_NO;
            for (Node* a = e->args; a; a = a->next) {
                if (keeps_operands) gen_scan_store_value(a, gs);
                else gen_scan_expr(a, gs);
            }
            return;
        }
        case ND_ARROW_L:
            gen_scan_place(e->left_child, gs);
            gen_scan_store_value(e->right_child, gs);
            return;
        case ND_ARROW_R:
            gen_scan_store_value(e->left_child, gs);
            gen_scan_place(e->right_child, gs);
            return;
        case ND_LAMBDA: {
            for (Capture* cap = e->captures; cap; cap = cap->next) {
                GenHolder* h = cap->src_is_env ? NULL : gen_find_local(gs, cap->src_offset);
                if (!h) {
                    continue;
                }
                h->has_escape = true;
                if (cap->by_ref) {
                    h->disqualified = true;
                    continue;
                }
                GenLambdaSite* s = calloc(1, sizeof(GenLambdaSite));
                s->lambda = e;
                s->capture = cap;
                s->holder = h;
                s->next = gs->lambdas;
                gs->lambdas = s;
            }
            return;
        }
        case ND_UNARY: {
            if (e->op.unop == OP_ADDR && !e->borrow_addr) {
                int off;
                char* gname;
                int glen;
                if (addr_owner(e, &off, &gname, &glen)) {
                    GenHolder* h = gname
                        ? gen_find_global(gs, gname, glen)
                        : gen_find_local(gs, off);
                    if (h) {
                        gen_add_clear(gs, e, h);
                    }
                }
                gen_scan_place(e->left_child, gs);
                return;
            }
            gen_scan_expr(e->left_child, gs);
            return;
        }
        case ND_COMPREHENSION:
            gen_clear_all_reads(e->left_child, gs);
            gen_clear_all_reads(e->right_child, gs);
            gen_clear_all_reads(e->cond, gs);
            gen_clear_all_reads(e->then, gs);
            gen_clear_all_reads(e->els, gs);
            gen_clear_all_reads(e->init, gs);
            gen_clear_all_reads(e->inc, gs);
            gen_clear_all_reads(e->body, gs);
            gen_clear_all_reads(e->args, gs);
            return;
        default:
            gen_scan_expr(e->left_child, gs);
            gen_scan_expr(e->right_child, gs);
            gen_scan_expr(e->cond, gs);
            gen_scan_expr(e->then, gs);
            gen_scan_expr(e->els, gs);
            gen_scan_expr(e->init, gs);
            gen_scan_expr(e->inc, gs);
            gen_scan_list(e->body, gs);
            gen_scan_list(e->args, gs);
            if (e->drop_frees) {
                gen_scan_list(e->drop_frees, gs);
            }
            return;
    }
}

static void gen_scan_list(Node* n, GenScan* gs) {
    for (Node* m = n; m; m = m->next) {
        gen_scan_expr(m, gs);
    }
}

// ---- スコープ終了ドロップの付与 ----

typedef struct {
    GenScan* gs;
} GenScopeCtx;

static void gen_scope_drop_node(Node* node, void* ctx) {
    GenScan* gs = ((GenScopeCtx*)ctx)->gs;
    if (!node->scope_vars) {
        return;
    }
    for (ScopeVar* sv = node->scope_vars; sv; sv = sv->next) {
        GenHolder* h = gen_find_local(gs, sv->offset);
        if (!h || h->disqualified) {
            continue;
        }
        DropVar* dv = calloc(1, sizeof(DropVar));
        dv->offset = sv->offset;
        dv->type = h->type;
        dv->flag_off = h->flag_off;
        dv->next = node->scope_drops;
        node->scope_drops = dv;
    }
}

// ---- 退避一時スロットの文末解放 ----
//
// 合成した退避束縛のうち、対象スロットの読みが所有の所在を追える
// 位置に限られるものを、文末で解放する。文を ND_BLOCK で包み
// scope_drops に載せる。対象は2種類で、走査は分けてある:
//   - クラス実体の生成（check_pos_index の退避）: stash_scan。
//     読みは保持しないメソッドのレシーバ位置だけを許す
//   - タプル値の生成（比較・文字列化・ハッシュ書き換え
//     の退避）: tuple_stash_scan。右辺がその式のために新規生成
//     された所有値（temp_is_producer）のときだけ。読みは要素
//     取り出し（ND_TINDEX の対象）か、入れ子のタプル退避への
//     格納だけを許す。場所読み（変数・添え字など別名）は生成値
//     でないため対象外で、解放してはいけない

typedef struct StashInfo StashInfo;
struct StashInfo {
    Node* assign;
    int slot;
    Type* type;
    bool ok;
    int reads;
    StashInfo* next;
};

static void stash_scan(Node* e, Node* parent, StashInfo** list,
        bool is_root) {
    if (!e) {
        return;
    }
    if (e->kind == ND_LAMBDA) {
        return;
    }
    // 文の根にある代入は対象にしない（hoist の一時束縛文がこれに
    // 当たる。その読みは後続の文にあり、文単位の包みでは使用前に
    // 解放してしまう）。Pos 添字の退避束縛は式の内部に埋まって
    // いるため、根でなければよい
    if (!is_root && e->kind == ND_ASSIGN && e->left_child
            && e->left_child->kind == ND_LVAR && !e->left_child->name
            && !e->bind_real && !e->multi_bind
            && e->left_child->type && e->left_child->type->kind == TY_CLASS
            && gen_is_generation_expr(e->right_child)) {
        StashInfo* si = calloc(1, sizeof(StashInfo));
        si->assign = e;
        si->slot = e->left_child->offset;
        si->type = e->left_child->type;
        si->ok = true;
        si->next = *list;
        *list = si;
    }
    if (e->kind == ND_LVAR) {
        for (StashInfo* si = *list; si; si = si->next) {
            if (si->slot == e->offset && si->assign->left_child != e) {
                // 読みは保持しないメソッドのレシーバ位置だけを許す
                if (!parent || parent->kind != ND_MCALL
                        || parent->left_child != e
                        || call_addr_escapes(parent, -1)) {
                    si->ok = false;
                }
            }
        }
    }
    stash_scan(e->left_child, e, list, false);
    stash_scan(e->right_child, e, list, false);
    stash_scan(e->cond, e, list, false);
    stash_scan(e->then, e, list, false);
    stash_scan(e->els, e, list, false);
    stash_scan(e->init, e, list, false);
    stash_scan(e->inc, e, list, false);
    stash_scan(e->body, e, list, false);
    stash_scan(e->args, e, list, false);
    // 後続の文の退避は、その文を処理するときに回収する。
    // 式の内部では引数などの並びも走査する。
    if (!is_root) {
        stash_scan(e->next, e, list, false);
    }
    if (e->drop_frees) {
        stash_scan(e->drop_frees, e, list, false);
    }
}

// タプル退避専用の走査。stash_scan と違い、文の
// 並び（next）を辿って兄弟文へ漏れてはいけない: hoist が作る
// 束縛文と本体文は兄弟として並び、退避の実体が束縛文側の部分木に
// あっても読みは本体文側にあるため、漏れて先に解放すると使用前
// 解放になる。辿るのは式内部の並び（引数・要素の args 連鎖と、
// 連鎖比較の body 連鎖）だけにする。2段に分け、第1段で退避束縛を
// 集め、第2段で読みを検証する（評価順に依存しないため）。
// 読みが1つも見つからない退避は、この単位の外（兄弟文など）で
// 読まれている可能性があるため対象外に倒す
static void tuple_stash_walk(Node* e, Node* parent, StashInfo** list,
        bool is_root, bool collect, StashInfo* bound) {
    if (!e) {
        return;
    }
    if (e->kind == ND_LAMBDA) {
        return;
    }
    if (collect) {
        if (!is_root && e->kind == ND_ASSIGN && e->left_child
                && e->left_child->kind == ND_LVAR && !e->left_child->name
                && !e->bind_real && !e->multi_bind
                && e->left_child->type
                && e->left_child->type->kind == TY_TUPLE
                && !tuple_inline_eligible(e->left_child->type)
                && temp_is_producer(e->right_child)) {
            bool dup = false;
            for (StashInfo* si = *list; si; si = si->next) {
                if (si->assign == e) {
                    dup = true;
                    break;
                }
            }
            if (!dup) {
                StashInfo* si = calloc(1, sizeof(StashInfo));
                si->assign = e;
                si->slot = e->left_child->offset;
                si->type = e->left_child->type;
                si->ok = true;
                si->next = *list;
                *list = si;
            }
        }
    } else if (e->kind == ND_LVAR) {
        // 検証は、この走査が集めた分（bound より前）だけを対象に
        // する。stash_scan が集めたクラス分と一覧を共有する呼び方
        // では、そちらへタプルの読み規則を誤って適用しないため
        for (StashInfo* si = *list; si && si != bound; si = si->next) {
            if (si->slot != e->offset || si->assign->left_child == e) {
                continue;
            }
            si->reads++;
            // 読みは要素取り出しの対象か、入れ子のタプル退避への
            // 格納だけを許す。それ以外の読み（関数への引数渡し・
            // 戻り値・普通の束縛など）は所有が移る可能性がある
            // ため不許可に倒す
            bool ok_read = false;
            if (parent && parent->kind == ND_TINDEX
                    && parent->left_child == e) {
                ok_read = true;
            } else if (parent && parent->kind == ND_ASSIGN
                    && parent->right_child == e
                    && parent->left_child
                    && parent->left_child->kind == ND_LVAR
                    && !parent->left_child->name
                    && parent->left_child->type
                    && parent->left_child->type->kind == TY_TUPLE) {
                ok_read = true;
            }
            if (!ok_read) {
                si->ok = false;
            }
        }
    }
    tuple_stash_walk(e->left_child, e, list, false, collect, bound);
    tuple_stash_walk(e->right_child, e, list, false, collect, bound);
    tuple_stash_walk(e->cond, e, list, false, collect, bound);
    tuple_stash_walk(e->then, e, list, false, collect, bound);
    tuple_stash_walk(e->els, e, list, false, collect, bound);
    tuple_stash_walk(e->init, e, list, false, collect, bound);
    tuple_stash_walk(e->inc, e, list, false, collect, bound);
    // body は連鎖比較の対の並び（next 連鎖）を持つことがある。
    // 文の並びとしての body（ブロック本体）は先頭の文だけを見る
    // （兄弟文は呼び出し側が1文ずつ処理する）
    if (e->kind == ND_CHAIN) {
        for (Node* p = e->body; p; p = p->next) {
            tuple_stash_walk(p, e, list, false, collect, bound);
        }
    } else {
        tuple_stash_walk(e->body, e, list, false, collect, bound);
    }
    // 引数・要素の並びは式内部の連鎖なので next を辿る
    for (Node* a = e->args; a; a = a->next) {
        tuple_stash_walk(a, e, list, false, collect, bound);
    }
}

static void tuple_stash_scan(Node* e, StashInfo** list) {
    StashInfo* old_head = *list;
    tuple_stash_walk(e, NULL, list, true, true, old_head);
    tuple_stash_walk(e, NULL, list, true, false, old_head);
    // 読みゼロの不許可化は、この走査で足した分（old_head より前）
    // だけに適用する（stash_scan のクラス分は reads を数えない）
    for (StashInfo* si = *list; si && si != old_head; si = si->next) {
        if (si->reads == 0) {
            si->ok = false;
        }
    }
}

// 文の並び全体を1単位とする走査: hoist が作る
// 束縛文と本体文が兄弟として並ぶ形（print の変換など）では、
// 退避の実体と読みが別の文に分かれるため、文単位の走査では
// どちらも認定できない。ブロックの文全部を集めてから読みを
// 検証し、解放はブロックの scope_drops へ載せる
static void tuple_stash_scan_list(Node* body, StashInfo** list) {
    StashInfo* old_head = *list;
    for (Node* s = body; s; s = s->next) {
        tuple_stash_walk(s, NULL, list, true, true, old_head);
    }
    for (Node* s = body; s; s = s->next) {
        tuple_stash_walk(s, NULL, list, true, false, old_head);
    }
    for (StashInfo* si = *list; si && si != old_head; si = si->next) {
        if (si->reads == 0) {
            si->ok = false;
        }
    }
}

static void gen_stash_stmt(Node** sp, GenScan* gs);

static void gen_stash_list(Node** headp, GenScan* gs) {
    for (Node** p = headp; *p; p = &(*p)->next) {
        gen_stash_stmt(p, gs);
    }
}

// 退避一覧のうち解放可能なものを DropVar の並びにし、関数終了時の
// 受け皿（プロローグの 0 初期化も兼ねる）へも登録する。解放は
// スロットを 0 化するため、条件式の短絡で退避が走らなかった経路や
// 早期離脱の経路でも、受け皿側の解放は 0 に対して無害になる
static DropVar* stash_collect_drops(StashInfo* list, GenScan* gs) {
    DropVar* dvs = NULL;
    for (StashInfo* si = list; si; si = si->next) {
        if (!si->ok) {
            continue;
        }
        DropVar* dv = calloc(1, sizeof(DropVar));
        dv->offset = si->slot;
        dv->type = si->type;
        dv->next = dvs;
        dvs = dv;
        DropVar* back = calloc(1, sizeof(DropVar));
        back->offset = si->slot;
        back->type = si->type;
        back->next = gs->fn->drop_vars;
        gs->fn->drop_vars = back;
    }
    return dvs;
}

// 文を ND_BLOCK で包み、包みの scope_drops に解放を載せる
static void stash_wrap_stmt(Node** sp, DropVar* dvs) {
    Node* s = *sp;
    Node* w = calloc(1, sizeof(Node));
    w->kind = ND_BLOCK;
    w->body = s;
    w->next = s->next;
    w->scope_drops = dvs;
    s->next = NULL;
    *sp = w;
}

static void gen_stash_stmt(Node** sp, GenScan* gs) {
    Node* s = *sp;
    if (!s) {
        return;
    }
    switch (s->kind) {
        case ND_BLOCK: {
            // ブロック単位のタプル退避の回収:
            // 退避の実体と読みがブロック内の別々の文に分かれる
            // 形に備え、先にブロック全体で集めて検証し、解放を
            // このブロックの scope_drops へ足す。文単位の回収と
            // 重なっても、解放がスロットを 0 化するため二重解放
            // にはならない
            StashInfo* blist = NULL;
            tuple_stash_scan_list(s->body, &blist);
            DropVar* bdvs = stash_collect_drops(blist, gs);
            if (bdvs) {
                if (!s->scope_drops) {
                    s->scope_drops = bdvs;
                } else {
                    DropVar* tail = s->scope_drops;
                    while (tail->next) {
                        tail = tail->next;
                    }
                    tail->next = bdvs;
                }
            }
            gen_stash_list(&s->body, gs);
            return;
        }
        case ND_IF:
            gen_stash_stmt(&s->then, gs);
            gen_stash_stmt(&s->els, gs);
            // 条件式の中の退避: 条件は文の形を
            // していないため、本体側の再帰では拾えない。条件の
            // 評価後に解放したいので、if 文全体を包んで後始末する。
            // 短絡で退避が評価されなかった場合はスロットが 0 の
            // ままで、解放は無害
            {
                StashInfo* clist = NULL;
                tuple_stash_scan(s->cond, &clist);
                DropVar* cdvs = stash_collect_drops(clist, gs);
                if (cdvs) {
                    stash_wrap_stmt(sp, cdvs);
                }
            }
            return;
        case ND_WHILE:
            gen_stash_stmt(&s->then, gs);
            gen_stash_list(&s->inc, gs);
            // 条件式の中の退避: 条件は反復のたびに
            // 評価されるため、後始末は本体の末尾に付ける。本体が
            // ブロックならその scope_drops へ足し、そうでなければ
            // 本体を包む。解放はスロットを 0 化するため、次の
            // 条件評価で退避が走らなかった経路でも無害
            {
                StashInfo* clist = NULL;
                tuple_stash_scan(s->cond, &clist);
                DropVar* cdvs = stash_collect_drops(clist, gs);
                if (cdvs && s->then) {
                    if (s->then->kind == ND_BLOCK) {
                        if (!s->then->scope_drops) {
                            s->then->scope_drops = cdvs;
                        } else {
                            DropVar* tail = s->then->scope_drops;
                            while (tail->next) {
                                tail = tail->next;
                            }
                            tail->next = cdvs;
                        }
                    } else {
                        Node* w = calloc(1, sizeof(Node));
                        w->kind = ND_BLOCK;
                        w->body = s->then;
                        w->scope_drops = cdvs;
                        s->then->next = NULL;
                        s->then = w;
                    }
                }
            }
            return;
        case ND_FOR:
            gen_stash_stmt(&s->body, gs);
            // for の初期化・条件・増分の中の退避は文の形をして
            // いないため包めない。受け皿（関数終了時のドロップと
            // プロローグの 0 初期化）だけ登録する。初期化は一度
            // だけ走り、増分の退避は合成式で所有値が残らない形の
            // ため、実害は受け皿で足りる
            {
                StashInfo* clist = NULL;
                tuple_stash_scan(s->init, &clist);
                tuple_stash_scan(s->cond, &clist);
                tuple_stash_scan(s->inc, &clist);
                for (StashInfo* si = clist; si; si = si->next) {
                    if (!si->ok) {
                        continue;
                    }
                    DropVar* back = calloc(1, sizeof(DropVar));
                    back->offset = si->slot;
                    back->type = si->type;
                    back->next = gs->fn->drop_vars;
                    gs->fn->drop_vars = back;
                }
            }
            return;
        default:
            break;
    }
    StashInfo* list = NULL;
    stash_scan(s, NULL, &list, true);
    tuple_stash_scan(s, &list);
    DropVar* dvs = stash_collect_drops(list, gs);
    if (!dvs) {
        return;
    }
    stash_wrap_stmt(sp, dvs);
}

// ---- 関数ごとの確定 ----

static int gen_transfer_candidate(Function* fn) {
    if (!fn->ret_owned) {
        return -1;
    }
    RetList* rets = NULL;
    owned_collect_returns(fn->body, &rets);
    int cand = -1;
    for (RetList* r = rets; r; r = r->next) {
        Node* c = r->ret->left_child;
        if (!c || gen_is_generation_expr(c)) {
            continue;
        }
        if (c->kind == ND_LVAR) {
            if (cand >= 0 && cand != c->offset) {
                return -1;
            }
            cand = c->offset;
        } else {
            return -1;
        }
    }
    return cand;
}

static void gen_analysis_fn(Function* fn) {
    GenScan gs;
    memset(&gs, 0, sizeof(gs));
    gs.fn = fn;
    for (int i = fn->klass ? 1 : 0; i < fn->nparams; i++) {
        if (fn->param_borrow[i] == BORROW_NONE && !(fn->implicit_ro_params & (1ULL << i))
                && type_is_value_class(fn->param_types[i])) {
            gen_new_local(&gs, layout_param_offset(i), fn->param_types[i]);
        }
    }
    gen_walk1(fn->body, &gs);
    gs.temps = gen_transparent_temps(fn);
    gen_scan_list(fn->body, &gs);
    IntSet* taints = *taint_slots_of(fn);
    for (GenHolder* h = gs.holders; h; h = h->next) {
        if (h->disqualified) {
            continue;
        }
        if (!h->global) {
            if (iset_has(taints, h->off) || is_borrow_local(fn, h->off)) {
                h->disqualified = true;
                continue;
            }
            if (fn->klass && h->off == layout_param_offset(0)) {
                // メソッドの self は借用
                h->disqualified = true;
                continue;
            }
            int i = layout_param_index(h->off);
            if (h->is_param && i >= 0 && i < fn->nparams && i < MAX_PARAMS
                    && h->off == layout_param_offset(i) && (fn->rw_exclusive >> i & 1)) {
                h->disqualified = true;
                continue;
            }
        }
    }
    // 交換相手から所有を受け取れる。片側が追跡外なら、追跡できる
    // 側のフラグを落とす（追跡外の参照は所有として受け取らない）。
    bool changed;
    do {
        changed = false;
        for (GenExchange* e = gs.exchanges; e; e = e->next) {
            GenHolder* a = e->left;
            GenHolder* b = e->right;
            if (!a || !b || a->disqualified || b->disqualified) {
                continue;
            }
            if (a->has_gen_bind != b->has_gen_bind) {
                a->has_gen_bind = b->has_gen_bind = true;
                changed = true;
            }
        }
    } while (changed);
    for (GenExchange* e = gs.exchanges; e; e = e->next) {
        if (e->left) e->left->has_other_bind = true;
        if (e->right) e->right->has_other_bind = true;
    }
    // フラグの割り当て
    int cursor = fn->stack_size;
    for (GenHolder* h = gs.holders; h; h = h->next) {
        if (h->disqualified) {
            continue;
        }
        if (!h->has_gen_bind) {
            h->disqualified = true;
            // 無印の値クラス引数は、入口の複製を呼び出し先が持つ
            int i = layout_param_index(h->off);
            if (h->is_param && !h->has_other_bind && i >= 0 && i < fn->nparams && i < MAX_PARAMS
                    && h->off == layout_param_offset(i) && fn->param_borrow[i] == BORROW_NONE
                    && gen_scan_owned_slot(&gs, h->off, h->type)) {
                DropVar* dv = calloc(1, sizeof(DropVar));
                dv->offset = h->off;
                dv->type = h->type;
                dv->next = fn->drop_vars;
                fn->drop_vars = dv;
            }
            continue;
        }
        bool needs_flag = h->global || h->is_param || h->has_escape
            || h->has_other_bind || h->has_return_read;
        if (needs_flag) {
            cursor = layout_next_frame_offset(cursor);
            h->flag_off = cursor;
            GenFlagSlot* g = calloc(1, sizeof(GenFlagSlot));
            g->offset = cursor;
            g->next = fn->gen_flags;
            fn->gen_flags = g;
        }
    }
    if (cursor != fn->stack_size) {
        fn->stack_size = layout_align_frame_bytes(cursor);
    }
    for (GenExchange* e = gs.exchanges; e;) {
        GenExchange* next = e->next;
        e->node->gen_flag_off = e->left && !e->left->disqualified ? e->left->flag_off : 0;
        e->node->save_offset = e->right && !e->right->disqualified ? e->right->flag_off : 0;
        free(e);
        e = next;
    }
    // 束縛への注釈
    for (GenBind* b = gs.binds; b; b = b->next) {
        if (b->holder->disqualified) {
            continue;
        }
        b->assign->gen_old = true;
        b->assign->gen_flag_off = b->holder->flag_off;
        // escape_after の束縛は、生成を束縛しても格納の直後に
        // フラグが落ちるため、最初から arm しない（gen_arm = 2）
        b->assign->gen_arm = b->holder->flag_off
            ? ((b->is_gen && !b->escape_after) ? 1 : 2) : 0;
    }
    // エスケープ読み取りへの注釈
    for (GenClearSite* s = gs.clears; s; s = s->next) {
        if (s->holder->disqualified || !s->holder->flag_off) {
            continue;
        }
        s->node->gen_clear_off = s->holder->flag_off;
    }
    // ラムダ捕捉への注釈
    for (GenLambdaSite* s = gs.lambdas; s; s = s->next) {
        if (s->holder->disqualified || !s->holder->flag_off) {
            continue;
        }
        GenClear* gc = calloc(1, sizeof(GenClear));
        gc->flag_off = s->holder->flag_off;
        gc->capture = s->capture;
        gc->next = s->lambda->gen_clears;
        s->lambda->gen_clears = gc;
    }
    // return の移転またはフラグ落とし
    int cand = gen_transfer_candidate(fn);
    for (GenRetSite* s = gs.rets; s; s = s->next) {
        GenHolder* h = s->holder;
        if (h->disqualified) {
            continue;
        }
        if (!h->global && cand == h->off && !h->has_escape
                && !h->has_other_bind) {
            s->ret->ret_move_offset = h->off;
            s->ret->transfer_kind = TRANSFER_OWNERSHIP;
        } else if (h->flag_off) {
            s->read->gen_clear_off = h->flag_off;
        }
    }
    // 死亡地点: 関数終了
    for (GenHolder* h = gs.holders; h; h = h->next) {
        if (h->disqualified || h->global) {
            continue;
        }
        DropVar* dv = calloc(1, sizeof(DropVar));
        dv->offset = h->off;
        dv->type = h->type;
        dv->flag_off = h->flag_off;
        dv->next = fn->drop_vars;
        fn->drop_vars = dv;
    }
    // 死亡地点: スコープ終了
    GenScopeCtx ctx;
    ctx.gs = &gs;
    ast_walk_once(fn->body, gen_scope_drop_node, &ctx);
    // Pos 添字の一時スロット
    Node* body_holder = fn->body;
    (void)body_holder;
    gen_stash_list(&fn->body, &gs);
    gen_copy_index_free(&gs.copy_index);
    ptr_map_free(&gs.temps.index);
}

void gen_analysis(Function* prog) {
    gen_prepare_globals(prog);
    for (Function* fn = prog; fn; fn = fn->next) {
        if (!fn_body_checked(fn)) {
            continue;
        }
        gen_analysis_fn(fn);
    }
}
