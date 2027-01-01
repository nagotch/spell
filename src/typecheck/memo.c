#include "typecheck_internal.h"

// ---- #[memo] ----
//
// `#[memo] def f(...)` は、引数タプル→戻り値をキャッシュするラッパーと
// 本体の実装関数への分解として実現する。parse は Function.memo の印
// だけを付け、分解はここで行う:
//   1. 冒頭（memo_transform）: 本体を __memo_impl_<名前>_<連番> へ
//      改名し、元の名前・署名を持つラッパーをその位置へ挿入する。
//      再帰呼び出しも利用者の呼び出しもラッパーへ解決される。
//      注釈のない引数と戻り値は int として扱う（注釈なし引数の演算が
//      int 前提で検査される現行の流儀に合わせる。戻り値の推論が
//      int 以外になった場合は注釈へ誘導する）。引数型がハッシュ
//      できない場合はここで止める
//   2. ラッパーの本体検査の直前（memo_synthesize_wrapper）: 実装の
//      本体を先に検査して戻り型を確定させてから、キャッシュを引く
//      本体を合成する。キャッシュは関数ごとのグローバル Dict で、
//      初回呼び出し時に遅延構築する（トップレベルの初期化順に
//      依存しないため）。無効化はしない（純粋関数前提）
//
// キーは引数が1個ならその値、複数なら引数タプル、0個なら定数 0。
// キャッシュの読み取りは Dict の読み取り（深いコピー）そのままで、
// 格納も束縛コピー規則に従うため、返した値を呼び出し側が書き
// 換えてもキャッシュは汚れない。戻り値が void の関数は、実行済みの
// 印としてダミーの int を格納する

typedef struct MemoInfo MemoInfo;
struct MemoInfo {
    Function* wrapper;
    Function* impl;
    char* cache_name;
    int cache_len;
    char* ready_name;
    int ready_len;
    bool synthesized;
    bool has_cache;
    // 戻り値注釈が無く、ラッパーの戻り型を int と既定したか。
    // トップレベル文はラッパーより先に検査されるため、呼び出し側が
    // 戻り型を見られるよう第1段階で確定させておく必要がある。
    // 本体の推論が int 以外になった場合は注釈へ誘導するエラーにする
    bool return_defaulted;
    // 引数がハッシュ不能でエラー済み。ラッパーはキャッシュなしの
    // 素通し本体にし、診断のカスケードを止める
    bool bad;
    MemoInfo* next;
};
static MemoInfo* memo_infos;

static MemoInfo* memo_info_of(const Function* fn) {
    for (MemoInfo* info = memo_infos; info; info = info->next) {
        if (info->wrapper == fn) {
            return info;
        }
    }
    return NULL;
}

// キャッシュのキーに使える型か。Dict のキーと同じ条件で、タプルと
// 配列は要素を再帰的に見る（配列は内容ハッシュ・内容等価が prelude
// にあるためキーに使える）。inf は Dict のキーにできるが、memo では
// 引数の型として受け付けていない。bool は __hash__ を持ち、等価は
// スカラ比較で効く（__eq__ は定義されていない）ため例外として許可
// する。str・mint99・frac・Pos2 等の値クラスは __hash__ と __eq__
// の両方を持つので通常のクラス条件で通る
static bool memo_type_hashable(Type* t) {
    if (!t) {
        return false;
    }
    switch (t->kind) {
        case TY_INT:
            return true;
        case TY_TUPLE:
            for (int i = 0; i < t->count; i++) {
                if (!memo_type_hashable(t->elems[i])) {
                    return false;
                }
            }
            return true;
        case TY_ARRAY:
            return memo_type_hashable(t->elem);
        case TY_CLASS: {
            Class* klass = class_of(t);
            if (!klass || !find_callable_arity(klass, "__hash__", 8, 1)) {
                return false;
            }
            if (klass->len == 4 && !memcmp(klass->name, "bool", 4)) {
                return true;
            }
            return find_callable_arity(klass, "__eq__", 6, 2) != NULL;
        }
        default:
            return false;
    }
}

static char* memo_synth_name(const char* prefix, Function* fn, int counter) {
    int cap = (int)strlen(prefix) + fn->len + 24;
    char* name = malloc(cap);
    snprintf(name, cap, "%s%.*s_%d", prefix, fn->len, fn->name, counter);
    return name;
}

// 合成名が既存の定義と衝突するか。利用者が __memo_impl_f_0 のような
// 名前を自分で定義していても壊れないよう、関数（メソッド含む）・
// グローバル変数・クラスの全名前と照合する。先に合成した memo の
// 実装関数とキャッシュ用グローバルは、それぞれ関数一覧と globals
// へ登録済みなので、この照合で自然に避けられる
static bool memo_name_taken(Function* prog, const char* name) {
    int len = (int)strlen(name);
    for (Function* fn = prog; fn; fn = fn->next) {
        if (fn->len == len && !memcmp(fn->name, name, len)) {
            return true;
        }
    }
    for (LVar* var = globals; var; var = var->next) {
        if (var->len == len && !memcmp(var->name, name, len)) {
            return true;
        }
    }
    return find_class((char*)name, len) != NULL;
}

// #[memo] の分解（第1段階）。再定義検査より前に走らせ、ラッパーが
// 元の名前・署名で検査対象になるようにする。連鎖の先頭が #[memo]
// でも壊れないよう、元のノード自体をラッパーにし、本体は複製した
// 実装ノードへ移して直後へ挿入する
void memo_transform(Function* prog) {
    memo_infos = NULL;
    int counter = 0;
    // TESTCASE / @@ があるプログラムでは、キャッシュをケースごとに捨てる
    // （@@ 以降のメモ関数はケースごとの入力を読めるため、ケースを
    // またいで残すと誤答する）
    bool per_case = false;
    for (Function* fn = prog; fn; fn = fn->next) {
        if (!fn->klass && fn->len == 16 && !memcmp(fn->name, "__spell_testcase", 16)) {
            per_case = true;
            break;
        }
    }
    for (Function* fn = prog; fn; fn = fn->next) {
        if (!fn->memo || fn->klass || fn->is_lambda) {
            continue;
        }
        fn->memo = false;
        bool bad = false;
        for (int i = 0; i < fn->nparams && i < MAX_PARAMS; i++) {
            if (!fn->param_types[i]) {
                fn->param_types[i] = &ty_int;
            }
            if (!memo_type_hashable(fn->param_types[i])) {
                bad = true;
                error_at_token(fn->name_tok,
                    "`#[memo]`の関数の引数%dの型`%s`はハッシュできないため、キャッシュのキーに使えません。int・str・タプルなどハッシュ可能な型に注釈してください",
                    i + 1, type_text(fn->param_types[i]));
            }
        }
        Function* impl = calloc(1, sizeof(Function));
        *impl = *fn;
        MemoInfo* info = calloc(1, sizeof(MemoInfo));
        info->wrapper = fn;
        info->impl = impl;
        info->bad = bad;
        // 合成名3つ（実装関数・キャッシュ・初期化済みフラグ）が
        // すべて既存定義と衝突しない連番を選ぶ
        char* impl_name;
        for (;;) {
            impl_name = memo_synth_name("__memo_impl_", fn, counter);
            info->cache_name = memo_synth_name("__memo_cache_", fn, counter);
            info->ready_name = memo_synth_name("__memo_ready_", fn, counter);
            if (!memo_name_taken(prog, impl_name)
                && !memo_name_taken(prog, info->cache_name)
                && !memo_name_taken(prog, info->ready_name)) {
                break;
            }
            free(impl_name);
            free(info->cache_name);
            free(info->ready_name);
            counter++;
        }
        counter++;
        info->cache_len = (int)strlen(info->cache_name);
        info->ready_len = (int)strlen(info->ready_name);
        info->next = memo_infos;
        memo_infos = info;
        // キャッシュと初期化済みフラグは .bss のグローバルとして
        // 出力されるよう、parse が集める globals 一覧へ登録する
        {
            LVar* cache_var = calloc(1, sizeof(LVar));
            cache_var->name = info->cache_name;
            cache_var->len = info->cache_len;
            cache_var->next = globals;
            globals = cache_var;
            LVar* ready_var = calloc(1, sizeof(LVar));
            ready_var->name = info->ready_name;
            ready_var->len = info->ready_len;
            ready_var->next = globals;
            globals = ready_var;
            if (per_case) {
                case_reset_add(info->cache_name, info->cache_len);
                case_reset_add(info->ready_name, info->ready_len);
            }
        }
        impl->name = impl_name;
        impl->len = (int)strlen(impl_name);
        // 合成名の関数は定義位置を持たない（LSP の定義トークンと
        // 重ならないようにする。本体内のエラー位置は各ノードの
        // トークンが持つ）
        impl->name_tok = NULL;
        impl->next = fn->next;
        fn->next = impl;
        // 元のノードはラッパーになる。本体は合成時に作る。合成した本体は
        // キャッシュのグローバルを書き換えるため、書き込み先の検査の対象外
        fn->is_script = true;
        fn->body = NULL;
        fn->stack_size = 0;
        if (!fn->return_type) {
            fn->return_type = &ty_int;
            info->return_defaulted = true;
        }
        fn = impl;
    }
}

static Node* memo_node(NodeKind kind, Token* tok) {
    Node* node = create_node(kind);
    node->tok = tok;
    return node;
}

static Node* memo_lvar(char* name, int offset, Token* tok) {
    Node* node = memo_node(ND_LVAR, tok);
    node->name = name;
    node->len = (int)strlen(name);
    node->offset = offset;
    return node;
}

static Node* memo_gvar(char* name, int len, Token* tok) {
    Node* node = memo_node(ND_GVAR, tok);
    node->name = name;
    node->len = len;
    return node;
}

static Node* memo_num(long val, Token* tok) {
    Node* node = memo_node(ND_NUM, tok);
    node->val = val;
    return node;
}

static Node* memo_assign(Node* target, Node* value, Type* anno, Token* tok) {
    Node* node = memo_node(ND_ASSIGN, tok);
    node->left_child = target;
    node->right_child = value;
    node->anno = anno;
    return node;
}

static Node* memo_block(Node* body, Token* tok) {
    Node* node = memo_node(ND_BLOCK, tok);
    node->body = body;
    return node;
}

// ラッパー本体の合成（第2段階）。実装の本体検査が済み、戻り型が
// 確定していることが前提
static void memo_synthesize_wrapper(MemoInfo* info) {
    Function* wrapper = info->wrapper;
    Function* impl = info->impl;
    Token* tok = wrapper->name_tok;
    info->synthesized = true;
    Type* ret = impl->return_type;
    if (info->return_defaulted && ret && ret->kind != TY_INT) {
        // 注釈なし戻り値は int 既定で呼び出し側へ見せているため、
        // 本体の推論がそれ以外になったら注釈へ誘導する
        error_at_token(tok,
            "`#[memo]`の関数の戻り値は注釈がない場合 int として扱われますが、本体からは`%s`が返されています。`-> %s`のように戻り値の型を注釈してください",
            type_text(ret), type_text(ret));
    }
    bool is_void = ret && ret->kind == TY_VOID;
    if (!ret) {
        // 値あり return の型が最後まで決まらなかった場合（引数を
        // そのまま返す等）は、注釈なし引数と同じく int として扱う
        ret = &ty_int;
        impl->return_type = ret;
    }
    wrapper->return_type = ret;
    Type* vtype = is_void ? &ty_int : ret;
    Type* ktype;
    if (wrapper->nparams == 0) {
        ktype = &ty_int;
    } else if (wrapper->nparams == 1) {
        ktype = wrapper->param_types[0];
    } else {
        ktype = tuple_type(wrapper->param_types, wrapper->nparams);
    }
    // 引数参照の並び（キー構築と実装呼び出しで別々に作る）
    // ローカル配置: 引数の直後にキー、結果、キャッシュ要素番号の
    // 3スロット
    int key_off = layout_param_offset(wrapper->nparams);
    int res_off = layout_param_offset(wrapper->nparams + 1);
    int entry_off = layout_param_offset(wrapper->nparams + 2);
    wrapper->stack_size = layout_align_frame_bytes(entry_off);

    Node* factory = info->bad ? NULL
        : make_zero_value_factory(memo_node(ND_NUM, tok), vtype);
    if (!factory) {
        if (!info->bad) {
            error_at_token(tok,
                "`#[memo]`の関数の戻り値型`%s`のゼロ値が自動で作れないため、キャッシュを作れません。戻り値の型注釈を見直してください",
                type_text(vtype));
        }
        // キャプチャ継続時は、キャッシュなしで実装を呼ぶ本体にして
        // 検査を続けられるようにする
        Node* call = memo_node(ND_FUNCALL, tok);
        call->name = impl->name;
        call->len = impl->len;
        Node head;
        head.next = NULL;
        Node* cur = &head;
        for (int i = 0; i < wrapper->nparams; i++) {
            cur->next = memo_lvar("__memo_param", layout_param_offset(i), tok);
            cur = cur->next;
        }
        call->args = head.next;
        Node* ret_node = memo_node(ND_RETURN, tok);
        if (!is_void) {
            ret_node->left_child = call;
            wrapper->body = memo_block(ret_node, tok);
        } else {
            call->next = ret_node;
            wrapper->body = memo_block(call, tok);
        }
        return;
    }

    // Dict<K, V> 型（キャッシュ変数の注釈用）
    Type* dtype = calloc(1, sizeof(Type));
    dtype->kind = TY_CLASS;
    dtype->klass = find_class_by_lang("dict");
    dtype->targs[0] = ktype;
    dtype->targs[1] = vtype;
    dtype->targ_count = 2;

    Node head;
    head.next = NULL;
    Node* cur = &head;
    // 初回だけキャッシュを構築する
    {
        Node* ctor = memo_node(ND_FUNCALL, tok);
        ctor->name = dtype->klass->name;
        ctor->len = dtype->klass->len;
        ctor->ctor_targs[0] = ktype;
        ctor->ctor_targs[1] = vtype;
        ctor->ctor_targ_count = 2;
        ctor->args = factory;
        Node* init_cache = memo_assign(
            memo_gvar(info->cache_name, info->cache_len, tok), ctor, dtype, tok);
        Node* init_ready = memo_assign(
            memo_gvar(info->ready_name, info->ready_len, tok),
            memo_num(1, tok), &ty_int, tok);
        init_cache->next = init_ready;
        Node* cond = memo_node(ND_BINOP, tok);
        cond->op.binop = OP_EQ;
        cond->left_child = memo_gvar(info->ready_name, info->ready_len, tok);
        cond->right_child = memo_num(0, tok);
        Node* if_node = memo_node(ND_IF, tok);
        if_node->cond = cond;
        if_node->then = memo_block(init_cache, tok);
        cur->next = if_node;
        cur = if_node;
    }
    // キーを作る
    {
        Node* key_expr;
        if (wrapper->nparams == 0) {
            key_expr = memo_num(0, tok);
        } else if (wrapper->nparams == 1) {
            key_expr = memo_lvar("__memo_param", layout_param_offset(0), tok);
        } else {
            key_expr = memo_node(ND_TUPLE, tok);
            key_expr->array_len = wrapper->nparams;
            Node ahead;
            ahead.next = NULL;
            Node* acur = &ahead;
            for (int i = 0; i < wrapper->nparams; i++) {
                acur->next = memo_lvar("__memo_param", layout_param_offset(i), tok);
                acur = acur->next;
            }
            key_expr->args = ahead.next;
        }
        Node* key_assign = memo_assign(
            memo_lvar("__memo_key", key_off, tok), key_expr, ktype, tok);
        cur->next = key_assign;
        cur = key_assign;
    }
    // キャッシュにあれば返す。Dict の内部探査 __probe_view__ で
    // 要素番号を1回だけ引き、ヒット時は __entry__ で値を読む
    // （has + 添え字の二重プローブにしない。__hash__ / __eq__ に
    // 副作用があるキーでも、ヒット時の呼び出しは1回分で済む。
    // ミス時はこの探査に加えて格納時の __setitem__ がもう1回
    // 探査するが、これは従来の has ミス + 格納と同じ回数）
    {
        Node* probe = memo_node(ND_MCALL, tok);
        probe->left_child = memo_gvar(info->cache_name, info->cache_len, tok);
        probe->name = "__probe_view__";
        probe->len = 14;
        probe->args = memo_lvar("__memo_key", key_off, tok);
        Node* entry_assign = memo_assign(
            memo_lvar("__memo_entry", entry_off, tok), probe, &ty_int, tok);
        cur->next = entry_assign;
        cur = entry_assign;
        Node* cond = memo_node(ND_BINOP, tok);
        cond->op.binop = OP_LE;
        cond->left_child = memo_num(0, tok);
        cond->right_child = memo_lvar("__memo_entry", entry_off, tok);
        Node* ret_node = memo_node(ND_RETURN, tok);
        if (!is_void) {
            Node* entry = memo_node(ND_MCALL, tok);
            entry->left_child = memo_gvar(info->cache_name, info->cache_len, tok);
            entry->name = "__entry__";
            entry->len = 9;
            entry->args = memo_lvar("__memo_entry", entry_off, tok);
            ret_node->left_child = entry;
        }
        Node* if_node = memo_node(ND_IF, tok);
        if_node->cond = cond;
        if_node->then = memo_block(ret_node, tok);
        cur->next = if_node;
        cur = if_node;
    }
    // 実装を呼ぶ
    {
        Node* call = memo_node(ND_FUNCALL, tok);
        call->name = impl->name;
        call->len = impl->len;
        Node ahead;
        ahead.next = NULL;
        Node* acur = &ahead;
        for (int i = 0; i < wrapper->nparams; i++) {
            acur->next = memo_lvar("__memo_param", layout_param_offset(i), tok);
            acur = acur->next;
        }
        call->args = ahead.next;
        if (!is_void) {
            Node* res_assign = memo_assign(
                memo_lvar("__memo_result", res_off, tok), call, ret, tok);
            cur->next = res_assign;
            cur = res_assign;
        } else {
            cur->next = call;
            cur = call;
        }
    }
    // キャッシュへ格納して返す
    {
        Node* idx = memo_node(ND_INDEX, tok);
        idx->left_child = memo_gvar(info->cache_name, info->cache_len, tok);
        idx->right_child = memo_lvar("__memo_key", key_off, tok);
        Node* value = is_void ? memo_num(0, tok)
                              : memo_lvar("__memo_result", res_off, tok);
        Node* store = memo_assign(idx, value, NULL, tok);
        cur->next = store;
        cur = store;
        Node* ret_node = memo_node(ND_RETURN, tok);
        if (!is_void) {
            ret_node->left_child = memo_lvar("__memo_result", res_off, tok);
        }
        cur->next = ret_node;
        cur = ret_node;
    }
    info->has_cache = true;
    wrapper->body = memo_block(head.next, tok);
    tc_collect_synthesized_defs(wrapper);
}

Function* memo_pending_impl(Function* wrapper) {
    MemoInfo* info = memo_info_of(wrapper);
    return info && !info->synthesized ? info->impl : NULL;
}

Function* memo_cached_impl(const Function* wrapper) {
    MemoInfo* info = memo_info_of(wrapper);
    return info && info->has_cache ? info->impl : NULL;
}

void memo_synthesize(Function* wrapper) {
    memo_synthesize_wrapper(memo_info_of(wrapper));
}
