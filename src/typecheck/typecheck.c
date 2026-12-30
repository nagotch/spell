#include "spell.h"
#include "typecheck_internal.h"
#include "parse/parse_internal.h"
#include <limits.h>

// 型検査: AST を歩いて各ノードに型を付け、演算子を dunder メソッド呼び出しへ
// 書き換える。main からコード生成の直前に呼ばれる。
// 型の道具は types.c、ジェネリクスの実体化は generics.c、
// memo def の合成は memo.c、ここは検査本体。

Function* current_fn;
// 検査中の関数のフレームスロットごとの状態。内包表記や複合代入の一時
// スロットは利用者の文の数に比例して増えるので、必要に応じて伸ばす
typedef struct {
    Type** types;    // ローカル・一時スロットの型
    bool* assigned;  // 代入済みの印（下の tc_assigned_snapshot を参照）
    int ntypes;
    int nassigned;
    int cap;
} TcSlots;
static TcSlots tc_slots;

static void tc_reserve_slot(int slot) {
    if (slot < tc_slots.cap) {
        return;
    }
    int cap = tc_slots.cap ? tc_slots.cap : 64;
    // slot は int のバイトオフセットをワード数に直した値。
    // 2 の累乗に切り上げても int に収まる
    while (cap <= slot) {
        cap *= 2;
    }
    int added = cap - tc_slots.cap;
    Type** types = realloc(tc_slots.types, cap * sizeof(*types));
    if (!types) {
        error_internal("型検査のスロット表用のメモリを確保できませんでした");
    }
    tc_slots.types = types;
    bool* assigned = realloc(tc_slots.assigned, cap * sizeof(*assigned));
    if (!assigned) {
        error_internal("型検査のスロット表用のメモリを確保できませんでした");
    }
    tc_slots.assigned = assigned;
    memset(tc_slots.types + tc_slots.cap, 0, added * sizeof(Type*));
    memset(tc_slots.assigned + tc_slots.cap, 0, added * sizeof(bool));
    tc_slots.cap = cap;
}

Type* tc_slot_type(int slot) {
    return slot >= 0 && slot < tc_slots.ntypes ? tc_slots.types[slot] : NULL;
}

void tc_set_slot_type(int slot, Type* type) {
    if (slot >= 0) {
        tc_reserve_slot(slot);
        tc_slots.types[slot] = type;
        if (slot >= tc_slots.ntypes) {
            tc_slots.ntypes = slot + 1;
        }
    }
}

static void tc_set_assigned(int slot) {
    if (slot >= 0) {
        tc_reserve_slot(slot);
        tc_slots.assigned[slot] = true;
        if (slot >= tc_slots.nassigned) {
            tc_slots.nassigned = slot + 1;
        }
    }
}

static bool tc_is_assigned(int slot) {
    return slot >= 0 && slot < tc_slots.nassigned && tc_slots.assigned[slot];
}

static void tc_trim_assigned(int len) {
    if (len < tc_slots.nassigned) {
        memset(tc_slots.assigned + len, 0, (tc_slots.nassigned - len) * sizeof(bool));
    }
    tc_slots.nassigned = len;
}

static void tc_clear_slots(void) {
    if (tc_slots.ntypes) {
        memset(tc_slots.types, 0, tc_slots.ntypes * sizeof(Type*));
        tc_slots.ntypes = 0;
    }
    tc_trim_assigned(0);
}

typedef struct {
    bool* bits;
    int len;
} TcAssigned;
// 検査中の（ラムダでない）関数と、検査中の実体（診断の併記用）
static Function* tc_body_owner;
static Function* tc_instance;
// 戻り型が未確定の呼び出し結果を使った回数
static int tc_unknown_uses;
static Function* specialize(Node* node, Function* fn, Type** args, int nargs);
static Type* current_return;
// 戻り型が未確定のまま値なし return を見た印。値なし
// return は void への確定として記録し、後続の値あり return を
// エラーにする（逆順は current_return の確定で既にエラーになる
// ため、両順序で対称になる）
static bool current_bare_return;
// 値あり return を1つでも見た印。戻り型が型不明の
// まま確定しない値あり return（引数をそのまま返す等）がある関数を、
// 「return が無いので void」と誤って確定させないために使う
static bool current_valued_return;
// break / continue の深さ検証: 検査中のループの
// 入れ子段数。ループ本体の検査の間だけ増やし、関数・ラムダの
// 境界では 0 に戻す（check_lambda が退避・復元する）
int tc_loop_depth = 0;
// 検査中のラムダを囲む関数の積み重ね（内側が先頭）。
// ラムダ本体で未定義になった名前が、外側の関数で後から束縛される
// ローカル（相互参照・初期化前参照）かどうかを判定するために使う
static Function* tc_enclosing[64];
static int tc_enclosing_depth = 0;

static void tc_mark_assigned_offset(int offset) {
    tc_set_assigned(layout_frame_slot_index(offset));
}

// ラムダ捕捉は作成時点の値のコピーなので、合流点では全経路で
// 代入済みの印だけを残す。フレームスロットは関数内で再利用しない
static TcAssigned tc_assigned_snapshot(void) {
    TcAssigned snap = { .len = tc_slots.nassigned };
    if (snap.len) {
        snap.bits = malloc(snap.len * sizeof(bool));
        if (!snap.bits) {
            error_internal("代入状態の控え用のメモリを確保できませんでした");
        }
        memcpy(snap.bits, tc_slots.assigned, snap.len * sizeof(bool));
    }
    return snap;
}

// 控えより後ろのスロットは、控えた時点では未代入
static void tc_assigned_restore(TcAssigned snap) {
    if (snap.len) {
        memcpy(tc_slots.assigned, snap.bits, snap.len * sizeof(bool));
    }
    tc_trim_assigned(snap.len);
    free(snap.bits);
}

// 分岐の合流: 現在の状態と控えの両方で代入済みのものだけを残す
static void tc_assigned_intersect(TcAssigned snap) {
    if (snap.len < tc_slots.nassigned) {
        tc_trim_assigned(snap.len);
    }
    for (int i = 0; i < tc_slots.nassigned; i++) {
        tc_slots.assigned[i] = tc_slots.assigned[i] && snap.bits[i];
    }
}

static void tc_mark_assigned_target(Node* target) {
    if (!target) {
        return;
    }
    if (target->kind == ND_TGROUP) {
        for (Node* c = target->body; c; c = c->next) {
            tc_mark_assigned_target(c);
        }
        return;
    }
    if (target->kind == ND_LVAR) {
        tc_mark_assigned_offset(target->offset);
    }
}

// ND_BREAK / ND_CONTINUE の深さ。0（未設定）は1として読む
int exit_depth_of(Node* node) {
    return node->exit_depth > 0 ? node->exit_depth : 1;
}Function* functions;

// 本体末尾の暗黙リターンを return 文へ書き換える（定義は
// check_function_body の直前）

// プリミティブの署名表。引数と戻り値の型は呼び出しのたびに組み立てる
// （[int] は array_type で新しく作る。型の同一性は構造で判定される）
Type* bool_type();
typedef struct {
    char* name;
    int id;         // SpellBuiltin
    int nparams;
    Type* params[2];
    Type* ret;
} BuiltinInfo;

static BuiltinInfo* find_builtin(char* name, int len) {
    static BuiltinInfo table[12];
    static bool initialized = false;
    if (!initialized) {
        // 文字列の受け渡しは [char]（1バイト/要素）
        Type* chars = array_type(&ty_char);
        Type* bool_ty = bool_type();
        Type* read_file_elems[2] = { bool_ty, chars };
        Type* read_file_ret = tuple_type(read_file_elems, 2);
        table[0] = (BuiltinInfo){ "__spell_argc", BUILTIN_ARGC, 0, { NULL, NULL }, &ty_int };
        table[1] = (BuiltinInfo){ "__spell_argv_chars", BUILTIN_ARGV_CHARS, 1, { &ty_int, NULL }, chars };
        table[2] = (BuiltinInfo){ "__spell_read_file_chars", BUILTIN_READ_FILE_CHARS, 1, { chars, NULL }, read_file_ret };
        table[3] = (BuiltinInfo){ "__spell_write_file_chars", BUILTIN_WRITE_FILE_CHARS, 2, { chars, chars }, &ty_int };
        table[4] = (BuiltinInfo){ "__spell_stderr_chars", BUILTIN_STDERR_CHARS, 1, { chars, NULL }, &ty_int };
        // __spell_exit は戻らない。戻り値の型は unknown にして、文としての
        // 使用を妨げない（式の位置で使うと型は分からないものとして扱う）
        table[5] = (BuiltinInfo){ "__spell_exit", BUILTIN_EXIT, 1, { &ty_int, NULL }, &ty_unknown };
        // 標準入力の全内容を [char] で返す（一括読み用）
        table[6] = (BuiltinInfo){ "__spell_read_stdin_chars", BUILTIN_READ_STDIN_CHARS, 0, { NULL, NULL }, chars };
        table[7] = (BuiltinInfo){ "__spell_stdin_char", BUILTIN_STDIN_CHAR, 0, { NULL, NULL }, &ty_int };
        table[8] = (BuiltinInfo){ "__spell_array_shrink", BUILTIN_ARRAY_SHRINK, 1, { NULL, NULL }, &ty_int };
        table[9] = (BuiltinInfo){ "__spell_str_to_float", BUILTIN_STR_TO_FLOAT, 1, { chars, NULL }, &ty_float };
        // str をどれだけ手放しても解放も書き換えもされない値にする
        table[10] = (BuiltinInfo){ "__spell_str_pin", BUILTIN_STR_PIN, 1, { NULL, NULL }, &ty_void };
        // Dict がキーの位置を決めるときに混ぜる乱数（提出モードだけ。debug は定数 0）
        table[11] = (BuiltinInfo){ "__spell_hash_seed", BUILTIN_HASH_SEED, 0, { NULL, NULL }, &ty_int };
        initialized = true;
    }
    for (size_t i = 0; i < sizeof(table) / sizeof(table[0]); i++) {
        int nlen = (int)strlen(table[i].name);
        if (nlen == len && !memcmp(table[i].name, name, len)) {
            return &table[i];
        }
    }
    return NULL;
}

// 定義なしで呼べる外部関数の署名表。未定義の関数呼び出しは
// 原則としてコンパイルエラーにするが、プログラムの外（libc や、リンク
// 相手の C コード）に実体がある名前は、ここに署名つきで載せたものだけ
// 通す。codegen はこれらの名前を外部シンボルとしてそのまま出す。
// 載せた根拠（prelude・suite・ドキュメントの例を全数調査した結果、
// 定義なしで呼ばれている名前はこの8件だけだった）:
//   getchar / putchar … prelude が使う libc 関数。利用者向けの API ではない
//     （出力は print、入力は in を使う。getchar を直接呼ぶと、in の一括読みの
//     読み位置とずれる）。tests/suites が putchar を使っているため、名前としては通す
//   fflush … テスト群（tests/suites/*.sp）が使う libc 関数（fflush(0) の形）
//   ret3 / add / sub / add6 / sub6 … tests/funcs.c が提供する C 側の
//     テストヘルパ。test_func.sp の C ABI 連携テスト（t001〜t009）が
//     実際に呼んでいる
static const ExternInfo spell_externs[] = {
    {"getchar", 0, {NULL}, &ty_int, "", 'w'},
    {"putchar", 1, {&ty_int}, &ty_int, "w", 'w'},
    {"fflush", 1, {&ty_int}, &ty_int, "p", 'w'},
    {"ret3", 0, {NULL}, &ty_int, "", 'w'},
    {"add", 2, {&ty_int, &ty_int}, &ty_int, "ww", 'w'},
    {"sub", 2, {&ty_int, &ty_int}, &ty_int, "ww", 'w'},
    {"add6", 6, {&ty_int, &ty_int, &ty_int, &ty_int, &ty_int, &ty_int}, &ty_int, "wwwwww", 'w'},
    {"sub6", 6, {&ty_int, &ty_int, &ty_int, &ty_int, &ty_int, &ty_int}, &ty_int, "wwwwww", 'w'},
};

const ExternInfo* find_spell_extern(const char* name, int len) {
    for (size_t i = 0; i < sizeof(spell_externs) / sizeof(spell_externs[0]); i++) {
        int nlen = (int)strlen(spell_externs[i].name);
        if (nlen == len && !memcmp(spell_externs[i].name, name, len)) {
            return &spell_externs[i];
        }
    }
    return NULL;
}

bool is_extern_name(char* name, int len) {
    return find_spell_extern(name, len) != NULL;
}

// 未定義の関数呼び出しの報告（定義はファイル後方。変数の error_undef と
// 同じ基準で typo の候補を添える）
static void error_undef_func(Node* node);
static bool is_inf_type(Type* t);
static void widen_in_place(Node* e);
static Type* widen_inf_key(Type* container, Node* key, Type* kt);
static bool is_ordered_map_class(Class* klass);

// 式に期待される型（双方向の型制約）。注釈つき代入の右辺・呼び出しの引数・
// 戻り値など、期待が分かる場所でだけ直前にセットし、ND_LAMBDA が消費する。
// check_node は入口でこれを取り込み、それ以外のノードでは子へ漏らさない
Type* expected_type;

// ラムダ本体の検査中に、その関数が捕まえた変数の一覧
static Capture* current_captures;

static bool type_has_defaulted_lambda(Type* t) {
    if (!t) {
        return false;
    }
    switch (t->kind) {
        case TY_FUNC:
            if (t->func_param_defaulted) {
                return true;
            }
            for (int i = 0; i < t->func_nparams && i < MAX_PARAMS; i++) {
                if (type_has_defaulted_lambda(t->func_params[i])) {
                    return true;
                }
            }
            return type_has_defaulted_lambda(t->func_ret);
        case TY_ARRAY:
        case TY_ADDR:
            return type_has_defaulted_lambda(t->elem);
        case TY_TUPLE:
            for (int i = 0; i < t->count; i++) {
                if (type_has_defaulted_lambda(t->elems[i])) {
                    return true;
                }
            }
            return false;
        case TY_CLASS:
            for (int i = 0; i < t->targ_count; i++) {
                if (type_has_defaulted_lambda(t->targs[i])) {
                    return true;
                }
            }
            return false;
        default:
            return false;
    }
}

static const char* defaulted_lambda_suffix(Type* t) {
    if (type_has_defaulted_lambda(t)) {
        return "（ラムダの引数は数値文脈のため int と既定しました。別の型で使う場合は型注釈を付けてください）";
    }
    return "";
}

static const char* defaulted_lambda_suffix_pair(Type* a, Type* b) {
    if (type_has_defaulted_lambda(a) || type_has_defaulted_lambda(b)) {
        return "（ラムダの引数は数値文脈のため int と既定しました。別の型で使う場合は型注釈を付けてください）";
    }
    return "";
}

static const char* defaulted_lambda_args_suffix(Type* arg_types[], int nargs) {
    for (int i = 0; i < nargs && i < MAX_PARAMS; i++) {
        if (type_has_defaulted_lambda(arg_types[i])) {
            return "（ラムダの引数は数値文脈のため int と既定しました。別の型で使う場合は型注釈を付けてください）";
        }
    }
    return "";
}

// ノードの代表トークンが現在のソース（利用者のファイル）の範囲内にあれば
// 位置つきで、なければ位置なしでエラーを出す。prelude 由来のノードや
// そのジェネリクスクローンは prelude のバッファを指すため、範囲チェック
// なしに error_at へ渡すと範囲外を読みに行ってしまう
void error_node(Node* node, char* fmt, ...) {
    // 実体の検査中のエラーには、起点の呼び出しを併記する
    static char with_instance[1024];
    if (tc_instance && tc_instance->instance_tok && strlen(fmt) < 700) {
        int off = tc_instance->klass ? 1 : 0;
        char types[256] = "";
        size_t used = 0;
        for (int k = off; k < tc_instance->nparams && k < MAX_PARAMS && used < sizeof(types) - 1; k++) {
            int w = snprintf(types + used, sizeof(types) - used, "%s%s", k == off ? "" : ", ", type_text(tc_instance->param_types[k]));
            used += w < 0 ? 0 : (size_t)w;
        }
        snprintf(with_instance, sizeof(with_instance), "%s（%d行目の呼び出し`%.*s(%s)`の型で検査中）",
            fmt, tc_instance->instance_tok->line, tc_instance->len, tc_instance->name, types);
        fmt = with_instance;
    }
    va_list ap;
    va_start(ap, fmt);
    bool annotate_defaulted = current_fn && current_fn->is_lambda
        && current_fn->param_int_defaulted != 0;
    char msg[4096];
    if (annotate_defaulted) {
        vsnprintf(msg, sizeof(msg), fmt, ap);
        va_end(ap);
        if (strstr(msg, "`int`") && !strstr(msg, "int と既定")) {
            size_t cur = strlen(msg);
            snprintf(msg + cur, sizeof(msg) - cur,
                "（ラムダの引数は数値文脈のため int と既定しました。別の型で使う場合は型注釈を付けてください）");
        }
        Token* tok = node ? node->tok : NULL;
        if (tok && tok->str && src) {
            uintptr_t p = (uintptr_t)tok->str;
            uintptr_t lo = (uintptr_t)src;
            uintptr_t hi = lo + (uintptr_t)strlen(src);
            if (p >= lo && p + (uintptr_t)tok->len <= hi) {
                long start = (long)(p - lo);
                error_at(start, start + tok->len, "%s", msg);
                return;
            }
        }
        if (tok && tok->kind == TK_STR && tok->val > 0 && src
                && tok->val - 1 < (long)strlen(src)) {
            error_at(tok->val - 1, tok->val, "%s", msg);
            return;
        }
        error_plain("%s", msg);
        return;
    }
    Token* tok = node ? node->tok : NULL;
    if (tok && tok->str && src) {
        // 別バッファを指すトークンとの比較になるため、ポインタのままではなく
        // 整数化してから範囲を判定する
        uintptr_t p = (uintptr_t)tok->str;
        uintptr_t lo = (uintptr_t)src;
        uintptr_t hi = lo + (uintptr_t)strlen(src);
        if (p >= lo && p + (uintptr_t)tok->len <= hi) {
            long start = (long)(p - lo);
            error_at_v(start, start + tok->len, fmt, ap);
            // 通常モードでは error_at_v は戻らない。キャプチャ有効時に
            // 戻ってきた場合は記録済みなので、位置なしで出し直さない
            va_end(ap);
            return;
        }
    }
    if (tok && tok->kind == TK_STR && tok->val > 0 && src
            && tok->val - 1 < (long)strlen(src)) {
        // 文字列トークンは str がデコード済みバッファのため上の範囲
        // チェックでは位置を復元できない。字句解析時に val へ残した
        // 開始クォートのオフセット（1 始まり）から位置を出す
        error_at_v(tok->val - 1, tok->val, fmt, ap);
        va_end(ap);
        return;
    }
    error_plain_v(fmt, ap);
    va_end(ap);
}

void error_input_shadow(Token* tok) {
    Node site = { .tok = tok };
    error_node(&site,
             "入力先`%.*s`は外側の変数と同名です（先に`:=`か型注釈で宣言するか、`= in` / `= in<str>`で代入してください）",
             tok->len, tok->str);
}

// 本体（検査前・検査後のどちらでもよい）に値あり return があるか。
//入れ子のラムダの中の return は数えない。戻り型が
// まだ確定していない関数の void 判定と、戻り経路検査の前提に使う
static bool body_has_valued_return(Node* node) {
    for (Node* cur = node; cur; cur = cur->next) {
        if (cur->kind == ND_RETURN && cur->left_child) {
            return true;
        }
        if (cur->kind == ND_LAMBDA) {
            continue;
        }
        if (body_has_valued_return(cur->left_child)
                || body_has_valued_return(cur->right_child)
                || body_has_valued_return(cur->cond)
                || body_has_valued_return(cur->then)
                || body_has_valued_return(cur->els)
                || body_has_valued_return(cur->init)
                || body_has_valued_return(cur->inc)
                || body_has_valued_return(cur->body)
                || body_has_valued_return(cur->args)
                || body_has_valued_return(cur->named_args)
                || body_has_valued_return(cur->unpack_stmt)) {
            return true;
        }
    }
    return false;
}

// 呼び出し側から見た戻り型。注釈・推論で確定していれば
// それを返し、未確定でも値あり return が1つも無い本体は void と
// して扱う。従来は本体検査の順序次第で未確定＝型不明のまま呼び出し
// 側へ渡り、`f = a.sort`（括弧なしでも呼び出しで、戻り値は無い）
// のような代入が素通りして、ゴミの値を関数として呼ぶ形で落ちていた。
// 値あり return があるのに型が決まらない場合（型不明の値を返す等）
// は従来どおり型不明にする
static Type* effective_return_type(Function* fn) {
    if (!fn) {
        return &ty_unknown;
    }
    if (fn->return_type) {
        return fn->return_type;
    }
    if (!body_has_valued_return(fn->body)) {
        return &ty_void;
    }
    return &ty_unknown;
}

// メソッドを関数値として取り出そうとした形への案内。
// 括弧なしの参照は #[property] の呼び出しか、エラーになる形で、
// 関数値の位置に置いてもメソッドそのものは得られない。読み取り専用（ro self、または
// 不変な str / bool / int のメソッド）ならラムダで包む形が使えるが、
// 対象は捕捉時点のコピーで固定される。変更しうるメソッドを包むと
// コピーへの変更になって元の値へ反映されないため、直接呼び出しへ
// 誘導する
static void error_method_value(Node* node, Function* method, Type* obj) {
    bool readonly = method->nparams > 0
        && method->param_borrow[0] == BORROW_RO;
    if (!readonly && obj && obj->kind == TY_CLASS && obj->klass) {
        Class* o = obj->klass->origin ? obj->klass->origin : obj->klass;
        readonly = (o->len == 3 && !memcmp(o->name, "str", 3))
            || (o->len == 4 && !memcmp(o->name, "bool", 4))
            || (o->len == 3 && !memcmp(o->name, "int", 3));
    }
    if (readonly) {
        error_node(node, "メソッド`%.*s`を関数値として取り出すことはできません。ラムダで包んでください（対象は捕捉時点のコピーで固定されます）",
            node->len, node->name);
    } else {
        error_node(node, "メソッド`%.*s`を関数値として取り出すことはできません。self が ro でないメソッドは対象を変更する可能性があり、ラムダで包むと捕捉したコピーへの変更になって元の値には反映されません。直接呼んでください",
            node->len, node->name);
    }
}

// ラムダ本体の中で捕捉変数が使われている最初の位置を探す
// （初期化前捕捉のエラー位置に使う）
static Node* find_capvar_use(Node* node, int env_offset, char* name, int len) {
    for (Node* cur = node; cur; cur = cur->next) {
        if (cur->kind == ND_CAPVAR && (cur->offset == env_offset
            || (name && cur->name && cur->len == len && !memcmp(cur->name, name, len)))) {
            return cur;
        }
        if (cur->kind == ND_LAMBDA) {
            // 入れ子のラムダの中の使用も位置として指す（env の
            // オフセットは段ごとに違うため名前で照合する）
            Node* found = cur->func ? find_capvar_use(cur->func->body, -1, name, len) : NULL;
            if (found) return found;
            continue;
        }
        Node* found;
        if ((found = find_capvar_use(cur->left_child, env_offset, name, len))) return found;
        if ((found = find_capvar_use(cur->right_child, env_offset, name, len))) return found;
        if ((found = find_capvar_use(cur->cond, env_offset, name, len))) return found;
        if ((found = find_capvar_use(cur->then, env_offset, name, len))) return found;
        if ((found = find_capvar_use(cur->els, env_offset, name, len))) return found;
        if ((found = find_capvar_use(cur->init, env_offset, name, len))) return found;
        if ((found = find_capvar_use(cur->inc, env_offset, name, len))) return found;
        if ((found = find_capvar_use(cur->body, env_offset, name, len))) return found;
        if ((found = find_capvar_use(cur->args, env_offset, name, len))) return found;
        if ((found = find_capvar_use(cur->named_args, env_offset, name, len))) return found;
        if ((found = find_capvar_use(cur->unpack_stmt, env_offset, name, len))) return found;
    }
    return NULL;
}

// 関数・メソッドを探す。klass が NULL なら通常の関数
Function* find_callable(Class* klass, char* name, int len) {
    for (Function* fn = fn_index_bucket(name, len); fn; fn = fn->name_next) {
        if (!fn->instance_of && fn->klass == klass && fn->len == len && !memcmp(fn->name, name, len)) {
            return fn;
        }
    }
    return NULL;
}

// 名前と引数の個数（self を含む）が合う最初の定義。署名がプロトコルで
// 固定のメソッド（__iter__ 等）を引くときに使い、同名のオーバーロード
// の中からプロトコル形のものを優先する。個数が合うものが無ければ
// 従来の最初の一致に落とす（検証エラーは呼び出し側が出す）
Function* find_callable_arity(Class* klass, char* name, int len, int nparams) {
    Function* first = NULL;
    for (Function* fn = fn_index_bucket(name, len); fn; fn = fn->name_next) {
        if (!fn->instance_of && fn->klass == klass && fn->len == len && !memcmp(fn->name, name, len)) {
            if (fn->nparams == nparams) {
                return fn;
            }
            if (!first) {
                first = fn;
            }
        }
    }
    return first;
}

// ---- 同名再定義の禁止とオーバーロード解決 ----

// 関数参照の解決保留。オーバーロードされた呼び出しの引数を検査して
// いる間だけ立て、候補が複数ある名前の関数参照はその場では決めず、
// 呼び出し側が勝者を決めてから期待型で検査し直す
static bool defer_funcref;

// トークンが現在のソース（利用者のファイル）の範囲内にあるか。
// prelude 由来のトークンは別バッファを指すため、位置つきエラーに
// 使えるのは利用者のファイル内のものだけ（error_node と同じ判定）
bool tok_in_src(Token* tok) {
    if (!tok || !tok->str || !src) {
        return false;
    }
    uintptr_t p = (uintptr_t)tok->str;
    uintptr_t lo = (uintptr_t)src;
    uintptr_t hi = lo + (uintptr_t)strlen(src);
    return p >= lo && p + (uintptr_t)tok->len <= hi;
}

// トークンの位置でエラーを出す。範囲外（prelude 由来等）なら位置なし
// （generics.c の実体化時チェックからも使う）
void error_at_token(Token* tok, char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    if (tok_in_src(tok)) {
        long start = (long)((uintptr_t)tok->str - (uintptr_t)src);
        error_at_v(start, start + tok->len, fmt, ap);
        va_end(ap);
        return;
    }
    error_plain_v(fmt, ap);
    va_end(ap);
}

// 引数の型を取り出す（注釈なしは NULL なので unknown として扱う）
Type* fn_param(Function* fn, int i) {
    Type* t = fn->param_types[i];
    return t ? t : &ty_unknown;
}

// シグネチャ（引数の個数と型列）が一致するか。メソッドは self を
// 含めた全引数で比べる（同じクラス内では self の型は常に同じため、
// 実質の比較は self 以降になる）。型の一致は厳密な方を使う:
// 注釈なし（unknown）同士は一致し、型変数は名前まで一致を要求する
bool sig_equal(Function* a, Function* b) {
    if (a->nparams != b->nparams) {
        return false;
    }
    for (int i = 0; i < a->nparams; i++) {
        if (!type_strict_equals(fn_param(a, i), fn_param(b, i))) {
            return false;
        }
    }
    return true;
}

// (klass, 名前) の定義の数を数える。klass が NULL なら素の関数
static int count_callables(Class* klass, char* name, int len) {
    int n = 0;
    for (Function* fn = fn_index_bucket(name, len); fn; fn = fn->name_next) {
        if (!fn->instance_of && fn->klass == klass && fn->len == len && !memcmp(fn->name, name, len)) {
            n++;
        }
    }
    return n;
}

// ---- 戻り経路検査 ----
// ブロック本体は明示 return のみで値を返す（暗黙リターンは
// 無い）。従来は末尾の式文の値が rax に残って
// そのまま戻り値として返る形があり、宣言・推論された戻り型と
// 食い違っていた。非 void の関数（注釈がある、または値あり
// return から推論される）は、全ての経路で値を返すか、戻らない
// （exit・無限ループ）ことを検査する。判定は本体検査の前に
// 元の AST で行う（for の書き換え後の形では for-else の
// 「break しなければ else」という構造が失われるため）

static bool stmt_falls_through(Node* node);
bool seq_falls_through(Node* node) {
    for (Node* cur = node; cur; cur = cur->next) {
        if (!stmt_falls_through(cur)) {
            return false;
        }
    }
    return true;
}

// 定数として真偽が決まる条件か。決まれば *out に真偽を入れて真を返す
static bool const_cond_value(Node* node, bool* out) {
    if (!node) {
        return false;
    }
    if (node->kind == ND_BOOL) {
        *out = node->val != 0;
        return true;
    }
    long v;
    if (const_int_value(node, &v)) {
        *out = v != 0;
        return true;
    }
    if (node->kind == ND_UNARY && node->op.unop == OP_NOT) {
        bool inner;
        if (const_cond_value(node->left_child, &inner)) {
            *out = !inner;
            return true;
        }
        return false;
    }
    if (node->kind == ND_BINOP) {
        long a, b;
        bool av, bv;
        switch (node->op.binop) {
            case OP_EQ: case OP_NE: case OP_LT: case OP_LE:
                if (const_int_value(node->left_child, &a)
                        && const_int_value(node->right_child, &b)) {
                    *out = node->op.binop == OP_EQ ? a == b
                        : node->op.binop == OP_NE ? a != b
                        : node->op.binop == OP_LT ? a < b : a <= b;
                    return true;
                }
                return false;
            case OP_AND:
                if (const_cond_value(node->left_child, &av)) {
                    if (!av) {
                        *out = false;
                        return true;
                    }
                    return const_cond_value(node->right_child, out);
                }
                return false;
            case OP_OR:
                if (const_cond_value(node->left_child, &av)) {
                    if (av) {
                        *out = true;
                        return true;
                    }
                    return const_cond_value(node->right_child, out);
                }
                return false;
            default:
                (void)bv;
                return false;
        }
    }
    return false;
}

// 本体の中に、深さ depth のループ（0 = いま見ているループ）を
// 抜ける break があるか。入れ子のループの中では対象の深さが
// 1つ増え、ラムダの中は数えない
static bool has_break_to(Node* node, int depth) {
    for (Node* cur = node; cur; cur = cur->next) {
        if (cur->kind == ND_BREAK && exit_depth_of(cur) == depth + 1) {
            return true;
        }
        if (cur->kind == ND_LAMBDA) {
            continue;
        }
        if (cur->kind == ND_WHILE || cur->kind == ND_FOR) {
            if (has_break_to(cur->then, depth + 1)) {
                return true;
            }
            // for-else の else 節の break は外側のループを抜ける
            if (has_break_to(cur->els, depth)) {
                return true;
            }
            continue;
        }
        if (has_break_to(cur->left_child, depth)
                || has_break_to(cur->right_child, depth)
                || has_break_to(cur->cond, depth)
                || has_break_to(cur->then, depth)
                || has_break_to(cur->els, depth)
                || has_break_to(cur->init, depth)
                || has_break_to(cur->inc, depth)
                || has_break_to(cur->body, depth)
                || has_break_to(cur->args, depth)) {
            return true;
        }
    }
    return false;
}

static bool stmt_falls_through(Node* node) {
    if (!node) {
        return true;
    }
    switch (node->kind) {
        case ND_ASSERT:
            return true;
        case ND_RETURN:
        case ND_BREAK:
        case ND_CONTINUE:
            return false;
        case ND_FUNCALL:
            // 組み込み exit は戻らない。利用者定義の exit があれば
            // 通常の呼び出しとして扱う（検査後の builtin の印でも判定）
            if (node->builtin == BUILTIN_EXIT) {
                return false;
            }
            return !(node->len == 4 && !memcmp(node->name, "exit", 4)
                && count_callables(NULL, node->name, node->len) == 0);
        case ND_BLOCK:
            return seq_falls_through(node->body);
        case ND_IF: {
            bool cond;
            if (const_cond_value(node->cond, &cond)) {
                return cond ? seq_falls_through(node->then)
                    : (node->els ? seq_falls_through(node->els) : true);
            }
            if (!node->els) {
                return true;
            }
            return seq_falls_through(node->then)
                || seq_falls_through(node->els);
        }
        case ND_MATCH:
            if (!node->body) {
                return true;
            }
            for (Node* arm = node->body; arm; arm = arm->next) {
                if (seq_falls_through(arm->then)) {
                    return true;
                }
            }
            return false;
        case ND_WHILE: {
            bool cond;
            if (const_cond_value(node->cond, &cond) && cond) {
                return has_break_to(node->then, 0);
            }
            return true;
        }
        case ND_FOR:
            // 空の反復では本体が1回も動かない。else 節がある場合は
            // break せずに終わる経路が else へ進むため、落ちるのは
            // break する経路か、else 自体が落ちる場合だけ
            if (node->els) {
                return has_break_to(node->then, 0)
                    || seq_falls_through(node->els);
            }
            return true;
        default:
            return true;
    }
}

// 本体の末尾で「戻り値のつもりで書かれた」可能性のある式文を探す
// （移行診断のヒント用）。代入文や制御文は対象にしない
static Node* tail_expr_candidate(Node* body) {
    Node* last = NULL;
    for (Node* cur = body; cur; cur = cur->next) {
        last = cur;
        if (!stmt_falls_through(cur)) {
            break;
        }
    }
    if (!last) {
        return NULL;
    }
    if (last->kind == ND_BLOCK) {
        return tail_expr_candidate(last->body);
    }
    switch (last->kind) {
        case ND_BINOP: case ND_UNARY: case ND_LVAR: case ND_GVAR:
        case ND_CAPVAR: case ND_NUM: case ND_BOOL: case ND_FUNCALL:
        case ND_MCALL: case ND_VCALL: case ND_MEMBER: case ND_INDEX:
        case ND_ARRAY: case ND_TUPLE: case ND_LAMBDA: case ND_FUNCREF:
        case ND_LEN: case ND_SLICE: case ND_SAFEIDX:
        case ND_COMPREHENSION: case ND_FSTR: case ND_CHAIN:
        case ND_INFLIT: case ND_DICTLIT:
            return last;
        default:
            return NULL;
    }
}

// 戻り経路検査の対象外か（main の末尾落ちは 0、__init__ の
// 戻り値は構築されるインスタンス、入口関数はトップレベル文）
static bool return_path_exempt(Function* fn) {
    if (!fn->klass && fn->nparams == 0 && fn->len == 4
            && !memcmp(fn->name, "main", 4)) {
        return true;
    }
    if (fn->klass && fn->len == 8 && !memcmp(fn->name, "__init__", 8)) {
        return true;
    }
    if (!fn->klass && ((fn->len == 12 && !memcmp(fn->name, "__spell_init", 12))
            || (fn->len == 20 && !memcmp(fn->name, "__spell_prelude_init", 20))
            || (fn->len == 16 && !memcmp(fn->name, "__spell_testcase", 16)))) {
        return true;
    }
    return false;
}

// 本体検査の後に呼ぶ。falls は検査前に元の AST で判定した
// 「値を返さずに末尾へ落ちる経路があるか」、tail は末尾式の候補、
// valued は値あり return を見たか、at はエラー位置の候補
static void check_return_path(Function* fn, bool falls, Node* tail,
        bool valued, Token* at) {
    if (!falls || return_path_exempt(fn)) {
        return;
    }
    Type* ret = fn->return_type;
    if (ret && ret->kind == TY_VOID) {
        return;
    }
    if (!ret && !valued) {
        // 値あり return が無い関数は void として確定する
        return;
    }
    bool tail_hint = tail && tail->type && tail->type->kind != TY_VOID;
    const char* hint = tail_hint
        ? "（末尾の式は戻り値になりません。値を返すなら、その式に return を付けてください）"
        : "（全ての経路に return を書いてください）";
    Token* tok = fn->name_tok ? fn->name_tok
        : (tail && tail->tok ? tail->tok : at);
    if (fn->is_lambda) {
        if (ret) {
            error_at_token(tok, "ラムダは、戻り値`%s`を返さずに本体の末尾へ落ちる経路があります%s",
                type_text(ret), hint);
        } else {
            error_at_token(tok, "ラムダは値あり return があるため全ての経路で値を返す必要がありますが、値を返さずに本体の末尾へ落ちる経路があります%s",
                hint);
        }
    } else if (ret) {
        error_at_token(tok, "%s`%.*s`は、戻り値`%s`を返さずに本体の末尾へ落ちる経路があります%s",
            fn->klass ? "メソッド" : "関数", fn->len, fn->name,
            type_text(ret), hint);
    } else {
        error_at_token(tok, "%s`%.*s`は値あり return があるため全ての経路で値を返す必要がありますが、値を返さずに本体の末尾へ落ちる経路があります%s",
            fn->klass ? "メソッド" : "関数", fn->len, fn->name, hint);
    }
}

// シグネチャの表示（エラー文用）: `f(int, str)`。メソッドは self を省く
static void sig_text(char* buf, size_t cap, Function* fn) {
    int off = fn->klass ? 1 : 0;
    size_t used = 0;
    used += snprintf(buf + used, cap - used, "%.*s(", fn->len, fn->name);
    for (int i = off; i < fn->nparams; i++) {
        if (used >= cap) {
            break;
        }
        // type_text は使い回しバッファを返すため、その場で写し取る
        char t[256];
        snprintf(t, sizeof(t), "%s", type_text(fn_param(fn, i)));
        used += snprintf(buf + used, cap - used, "%s%s", i > off ? ", " : "", t);
    }
    if (used < cap) {
        snprintf(buf + used, cap - used, ")");
    }
}

// 候補のシグネチャ一覧を `f(int) / f(str)` の形で組み立てる
// （エラー文用）。arity >= 0 なら引数の個数が合うものだけを載せる
static void candidates_text(char* buf, size_t cap, Class* klass, char* name, int len, int arity) {
    buf[0] = '\0';
    size_t used = 0;
    bool first = true;
    for (Function* fn = fn_index_bucket(name, len); fn; fn = fn->name_next) {
        if (fn->instance_of || fn->klass != klass || fn->len != len || memcmp(fn->name, name, len)) {
            continue;
        }
        int off = fn->klass ? 1 : 0;
        if (arity >= 0 && fn->nparams - off != arity) {
            continue;
        }
        if (used >= cap) {
            break;
        }
        char sig[512];
        sig_text(sig, sizeof(sig), fn);
        int w = snprintf(buf + used, cap - used, "%s%s", first ? "" : " / ", sig);
        if (w < 0) {
            break;
        }
        used += (size_t)w;
        first = false;
    }
}

typedef enum {
    RES_OK,        // 一意に決まった
    RES_NONE,      // 名前自体が無い
    RES_NO_ARITY,  // 名前はあるが、引数の個数が合うものが無い
    RES_AMBIGUOUS, // 完全一致・緩い一致のどちらでも複数が残った
    RES_NO_MATCH   // 個数は合うが、型が合うものが無い
} ResKind;

static bool is_int_array_type(Type* t) {
    return t && t->kind == TY_ARRAY && t->elem && t->elem->kind == TY_INT;
}

static bool is_inf_array_type(Type* t) {
    return t && t->kind == TY_ARRAY && t->elem && t->elem->kind == TY_INF;
}

static const char* rw_widen_suffix(bool is_rw, Type* pt, Type* at) {
    if (is_rw && is_inf_array_type(pt) && is_int_array_type(at)) {
        return "（`rw`引数では`[int]`から`[inf]`への暗黙変換はできません）";
    }
    return "";
}

// 候補1件と引数列の合い具合: 2=完全（両方とも判明していて厳密一致）、
// 1=緩い（unknown を含みつつ type_equals で一致）、0=不適合。
// bool と int は type_equals でも一致しないため、別型として区別される
static int score_candidate(Function* fn, Type* arg_types[], int nargs) {
    int off = fn->klass ? 1 : 0;
    bool exact = true;
    bool loose = true;
    for (int i = 0; i < nargs; i++) {
        Type* at = arg_types[i];
        Type* pt = fn_param(fn, off + i);
        bool is_rw = fn->param_borrow[off + i] == BORROW_RW;
        if (type_has_unknown(at) || type_has_unknown(pt) || !type_strict_equals(at, pt)) {
            exact = false;
        }
        // int → inf および（rw でない）[int] → [inf] の広げ変換は
        // 緩い一致として数える。厳密一致があればそちらが勝つ
        bool can_widen = !is_rw && ((at->kind == TY_INT && pt && pt->kind == TY_INF)
            || (is_int_array_type(at) && is_inf_array_type(pt)));
        if (!type_equals(at, pt) && !can_widen) {
            loose = false;
        }
    }
    if (exact) {
        return 2;
    }
    if (loose) {
        return 1;
    }
    return 0;
}

// (klass, 名前) の候補から、引数の個数と型で1件に絞る。完全一致が
// 1件だけあればそれを選び、無ければ緩い一致が1件だけのときに選ぶ。
// それ以外は NULL を返し、理由を *kind に入れる
static Function* resolve_callable(Class* klass, char* name, int len,
                                  Type* arg_types[], int nargs, ResKind* kind) {
    bool any = false;
    bool any_arity = false;
    Function* exact_fn = NULL;
    int exact_n = 0;
    Function* loose_fn = NULL;
    int loose_n = 0;
    for (Function* fn = fn_index_bucket(name, len); fn; fn = fn->name_next) {
        if (fn->instance_of || fn->klass != klass || fn->len != len || memcmp(fn->name, name, len)) {
            continue;
        }
        any = true;
        int off = fn->klass ? 1 : 0;
        if (fn->nparams - off != nargs) {
            continue;
        }
        any_arity = true;
        int s = score_candidate(fn, arg_types, nargs);
        if (s == 2) {
            exact_n++;
            exact_fn = fn;
        } else if (s == 1) {
            loose_n++;
            loose_fn = fn;
        }
    }
    if (exact_n == 1) {
        *kind = RES_OK;
        return exact_fn;
    }
    if (exact_n > 1) {
        *kind = RES_AMBIGUOUS;
        return NULL;
    }
    if (loose_n == 1) {
        *kind = RES_OK;
        return loose_fn;
    }
    if (loose_n > 1) {
        *kind = RES_AMBIGUOUS;
        return NULL;
    }
    if (any_arity) {
        *kind = RES_NO_MATCH;
        return NULL;
    }
    if (any) {
        *kind = RES_NO_ARITY;
        return NULL;
    }
    *kind = RES_NONE;
    return NULL;
}

// dunder や添え字など、コンパイラ内部から引くメソッドの解決。定義が
// 1件以下なら従来どおり最初の一致（または NULL）を返し、診断は呼び
// 出し側の既存チェックに委ねる。複数ある場合は引数型で選び、曖昧・
// 不適合なら node の位置でエラーを出して *errored を立て、NULL を返す
static Function* resolve_method_soft(Node* node, Class* klass, char* name, int len,
                                     Type* arg_types[], int nargs, bool* errored) {
    *errored = false;
    if (count_callables(klass, name, len) <= 1) {
        return specialize(node, find_callable(klass, name, len), arg_types, nargs);
    }
    ResKind rk;
    Function* fn = resolve_callable(klass, name, len, arg_types, nargs, &rk);
    if (fn) {
        return specialize(node, fn, arg_types, nargs);
    }
    if (rk == RES_NO_ARITY) {
        // 個数が合うものが無い場合は、個数エラーの診断を呼び出し側の
        // 従来チェックに委ねるため、最初の一致を返す
        return find_callable(klass, name, len);
    }
    char cands[1024];
    candidates_text(cands, sizeof(cands), klass, name, len, nargs);
    if (rk == RES_AMBIGUOUS) {
        error_node(node, "クラス`%.*s`のメソッド`%.*s`の呼び出しが曖昧です（候補: %s）", klass->len, klass->name, len, name, cands);
    } else {
        error_node(node, "クラス`%.*s`のメソッド`%.*s`に合うオーバーロードがありません（候補: %s）%s", klass->len, klass->name, len, name, cands, defaulted_lambda_args_suffix(arg_types, nargs));
    }
    *errored = true;
    return NULL;
}

// 同名・同じ引数シグネチャの再定義を止める。typecheck の冒頭（実体化
// で複製が増える前）に、連結済みの全定義を走査する。prelude の定義も
// 対象で、利用者が prelude と同じ署名を再定義してもここで止まる
// （エラー位置は、後から現れた定義=通常は利用者側に出る）
static void check_redefinitions(void) {
    for (Function* fn = functions; fn; fn = fn->next) {
        if (fn->is_lambda) {
            continue;  // ラムダや合成関数の名前は一意に作られている
        }
        for (Function* prev = fn_index_bucket(fn->name, fn->len); prev != fn; prev = prev->name_next) {
            // クラス本体の `if` で分かれた定義は、実体化のあとに照合する
            if (prev->is_lambda || prev->klass != fn->klass || prev->guard || fn->guard) {
                continue;
            }
            if (prev->len != fn->len || memcmp(prev->name, fn->name, fn->len)) {
                continue;
            }
            if (!sig_equal(prev, fn)) {
                continue;
            }
            char sig[512];
            sig_text(sig, sizeof(sig), fn);
            bool both_here = tok_in_src(prev->name_tok) && tok_in_src(fn->name_tok);
            if (fn->klass) {
                if (both_here) {
                    error_at_token(fn->name_tok, "クラス`%.*s`のメソッド`%s`は既に定義されています（%d行目）", fn->klass->len, fn->klass->name, sig, prev->name_tok->line);
                } else {
                    error_at_token(fn->name_tok, "クラス`%.*s`のメソッド`%s`は既に定義されています", fn->klass->len, fn->klass->name, sig);
                }
            } else {
                if (both_here) {
                    error_at_token(fn->name_tok, "関数`%s`は既に定義されています（%d行目）", sig, prev->name_tok->line);
                } else {
                    error_at_token(fn->name_tok, "関数`%s`は既に定義されています", sig);
                }
            }
            break;
        }
    }
}

Type* bool_type() {
    Class* klass = find_class("bool", 4);
    return klass ? klass->type : &ty_int;
}

static Type* scalar_cmp_result(const char* dunder) {
    Class* klass = find_class("int", 3);
    if (klass) {
        Function* method = find_callable_arity(klass, (char*)dunder, 6, 2);
        if (method && method->return_type) {
            return method->return_type;
        }
    }
    return &ty_int;
}

static const char* arith_dunder(BinOp op) {
    switch (op) {
        case OP_ADD: return "__add__";
        case OP_SUB: return "__sub__";
        case OP_MUL: return "__mul__";
        case OP_DIV: return "__div__";
        case OP_MOD: return "__mod__";
        case OP_POW: return "__pow__";
        default: return NULL;
    }
}

static const char* op_text(BinOp op) {
    switch (op) {
        case OP_ADD: return "+";
        case OP_SUB: return "-";
        case OP_MUL: return "*";
        case OP_WADD: return "+%";
        case OP_WSUB: return "-%";
        case OP_WMUL: return "*%";
        case OP_DIV: return "/";
        case OP_FDIV: return "//";
        case OP_CEILDIV: return "/^";
        case OP_IN: return "in";
        case OP_NOTIN: return "not in";
        case OP_MOD: return "%";
        case OP_POW: return "**";
        case OP_EQ: return "==";
        case OP_NE: return "!=";
        case OP_LT: return "<";
        case OP_LE: return "<=";
        case OP_BITAND: return "&";
        case OP_BITOR: return "|";
        case OP_BITXOR: return "^";
        case OP_SHL: return "<<";
        case OP_SHR: return ">>";
        default: return "?";
    }
}

static const char* cmp_dunder(BinOp op) {
    switch (op) {
        case OP_EQ: return "__eq__";
        case OP_NE: return "__ne__";
        case OP_LT: return "__lt__";
        case OP_LE: return "__le__";
        default: return NULL;
    }
}

static Node* prepare_boundary_arg(Node* arg, Type* param);
Type* checked_return_type(Function* fn);
static Type* rewrite_to_mcall(Node* node, Type* lt, Type* rt, const char* name, int len, Function* method) {
    Class* klass = class_of(lt);
    if (method->nparams != 2) {
        error_node(node, "クラス`%.*s`のメソッド`%.*s`の引数は1個ですが、%d個が定義されています", klass->len, klass->name, len, name, method->nparams - 1);
    }
    if (method->param_types[1] && rt->kind != TY_UNKNOWN && !type_equals(method->param_types[1], rt)) {
        error_node(node, "クラス`%.*s`のメソッド`%.*s`の引数には`%s`が必要ですが、`%s`が指定されています%s", klass->len, klass->name, len, name, type_text(method->param_types[1]), type_text(rt), defaulted_lambda_suffix(rt));
    }
    node->right_child = prepare_boundary_arg(node->right_child, method->nparams > 1 ? method->param_types[1] : NULL);
    node->kind = ND_MCALL;
    node->name = (char*)name;
    node->len = len;
    node->func = method;
    node->klass = klass;
    node->args = node->right_child;
    node->args->next = NULL;
    return checked_return_type(method);
}

static void rewrite_to_setitem(Node* node, Class* klass, Node* base, Node* index, Type* it, Type* rhs, Node* value) {
    Type* margs[2] = { it, rhs };
    bool merr = false;
    Function* method = resolve_method_soft(node, klass, "__setitem__", 11, margs, 2, &merr);
    if (merr) {
        return;
    }
    if (!method) {
        error_node(node, "クラス`%.*s`に`__setitem__`は定義されていません", klass->len, klass->name);
        // 通常モードでは error_node は戻らない。キャプチャ有効時に
        // 戻ってきた場合は、メソッドなしでは書き換えを続けられない
        return;
    }
    if (method->nparams != 3) {
        error_node(node, "クラス`%.*s`のメソッド`__setitem__`の引数は2個ですが、%d個が定義されています", klass->len, klass->name, method->nparams - 1);
    }
    if (method->param_types[1] && it->kind != TY_UNKNOWN && !type_equals(method->param_types[1], it)) {
        error_node(node, "クラス`%.*s`のメソッド`__setitem__`の引数には`%s`が必要ですが、`%s`が指定されています%s", klass->len, klass->name, type_text(method->param_types[1]), type_text(it), defaulted_lambda_suffix(it));
    }
    // inf 型の値への int の格納は広げる
    if (method->param_types[2] && is_inf_type(method->param_types[2]) && rhs->kind == TY_INT) {
        widen_in_place(value);
        rhs = &ty_inf;
    }
    if (method->param_types[2] && rhs->kind != TY_UNKNOWN && !type_equals(method->param_types[2], rhs)) {
        error_node(node, "クラス`%.*s`のメソッド`__setitem__`の引数には`%s`が必要ですが、`%s`が指定されています%s", klass->len, klass->name, type_text(method->param_types[2]), type_text(rhs), defaulted_lambda_suffix(rhs));
    }
    index = prepare_boundary_arg(index, method->nparams > 1 ? method->param_types[1] : NULL);
    value = prepare_boundary_arg(value, method->nparams > 2 ? method->param_types[2] : NULL);
    index->next = value;
    node->kind = ND_MCALL;
    node->name = "__setitem__";
    node->len = 11;
    node->func = method;
    node->klass = klass;
    node->left_child = base;
    node->args = index;
}

Type* check_node(Node* node);
static bool is_dict_class(Class* klass);
static const char* dict_get_name(Type* dt);
static Node* dict_proj_undo(Node* block);
Node* tc_slot_node(int off, Type* type, Token* tok);
Node* tc_slot_assign(int off, Node* value, Type* type, Token* tok);
Type* elem_value_type(Type* elem);
static Type* check_fstr(Node* node);
static void check_index_input(Node* index, Type* base);
static Type* check_funcref(Node* node, Type* expected);
// タプル: ネイティブな書き換え式の組み立て。本体は
// print 変換の後ろ（make_mcall / print_value_conv_expr の後）に置く
static Type* check_tuple_binop(Node* node, Type* lt, Type* rt);
static Node* tuple_str_expr(Node* recv, Type* tt, Token* tok);
static Node* tuple_hash_expr(Node* recv, Type* tt, Token* tok);
static Node* inf_hash_expr(Node* e, Token* tok);
static Type* check_bare_reduction(Node* node, Type* obj, Type* expected);
Node* make_mcall(Node* receiver, Class* klass, Function* fn, const char* name, int len);
Node* boolify(Node* expr, Type* t);
static void ensure_defs(Function* fn);
// 安全添え字: 部品の組み立てと比較への横取り
static Type* build_safe_parts(Node* node, Node** guard_out, Node** value_out);
static Type* check_safe_cmp(Node* node);
// 可変引数の min / max
static Type* check_minmax(Node* node, bool is_min, Type* expected);
static Type* check_array_ext_mcall(Node* node, Type* obj, Type* outer_expected);
static Type* check_keyed_heap(Node* node, Class* klass, Type* expected);
static Type* check_lt_if_ordered(Node* node);
static Type* check_print_multi(Node* node);
// Dict 要素へのメソッド呼び出し（定義はファイル後方）
static Type* check_mcall_dict_elem(Node* node, Type* obj, Type* outer_expected);
static bool expr_has_placeholder(Node* node);
static bool lift_placeholder_lambda(Node* node);
static void check_function_body(Function* fn);
static void check_function_body_nested(Function* fn);
static bool type_has_var(Type* t);
static void collect_wanted(Node* n);
// str への添字代入の値セマンティクスガードで使う部品
// （定義はファイル後方）
int tc_temp_slot();
bool is_str_type(Type* t);

// str への添字代入: prelude の `__setitem__` は
// self._chars をその場で書き換えるため、受け手が共有インスタンス
// （文字列リテラル・別名経由の参照・`s[i]` の共有1文字 str など）
// だと、書き換えが共有先まで届いてしまう。書き戻し反復のガード
//と同じ方針で、書き込む前に受け手を私物の複製へ
// 付け替える:
//   - 受け手が実在の格納場所なら、その場所自体を `__copy_str` で
//     付け替えてから、付け替え先へ `__setitem__` する
//   - 受け手が一時式なら、式の複製へ `__setitem__` する
//     （書き込み自体は捨てられるが、共有先は無事）
// 評価順序は通常の添字代入と同じ Python 順（右辺 → 対象 → 添字
// → 格納）に揃える。全体を ND_BLOCK に組み替え、右辺・対象
// （場所の動的部分、または一時式そのもの）・添字の順に一時
// スロットへ退避してから、付け替えと `__setitem__` を行う。
// 付け替えを退避より先に行うと、添字式や右辺式の副作用（受け手
// 自身への書き込み）が付け替え前の複製へ届き、本来の書き込みが
// 失われる
static void rewrite_str_setitem(Node* node, Class* klass, Node* base, Node* index, Type* it, Type* rhs, Node* value, Type* str_type) {
    Function* copy_fn = find_callable(NULL, "__copy_str", 10);
    if (!copy_fn) {
        rewrite_to_setitem(node, klass, base, index, it, rhs, value);
        return;
    }
    // 複合代入の巻き上げ形（check_assign が対象の動的部分を退避
    // 済みで、node に opassign_hoisted と再解決木が載っている）は
    // 従来の一時式形のままにする。ブロックへ組み替えると巻き上げ
    // の構造（再解決木）が壊れてしまう。str の複合代入は連結・
    // 繰り返しの先頭文字を変えられないため、この形で評価順序の
    // 差は観測できない
    if (node->opassign_hoisted) {
        rewrite_to_setitem(node, klass, make_copy_str_call(base, str_type, copy_fn), index, it, rhs, value);
        return;
    }
    Token* tok = node->tok;
    bool is_place = is_assignable_place(base);
    bool via_slots = is_place && (base->kind == ND_MEMBER || base->kind == ND_INDEX);
    int val_off = tc_temp_slot();
    int idx_off = tc_temp_slot();
    // 1. 右辺を退避する
    Node* head = tc_slot_assign(val_off, value, rhs, tok);
    Node* tail = head;
    // 2. 対象を退避する（場所の動的部分、または一時式そのもの）
    int base_off = 0;
    Node* receiver = NULL;
    if (via_slots) {
        base_off = tc_temp_slot();
        Node* cap1 = make_capture_assign(base_off, base->left_child);
        tail->next = cap1;
        tail = cap1;
        if (base->kind == ND_INDEX) {
            // place_via_slots_off が base_off の次のスロットも使う
            tc_temp_slot();
            Node* cap2 = make_capture_assign(layout_next_frame_offset(base_off), base->right_child);
            tail->next = cap2;
            tail = cap2;
        }
    } else if (!is_place) {
        base_off = tc_temp_slot();
        Node* cap = tc_slot_assign(base_off, base, str_type, tok);
        tail->next = cap;
        tail = cap;
        receiver = make_copy_str_call(tc_slot_node(base_off, str_type, tok), str_type, copy_fn);
    }
    // 3. 添字を退避する
    Node* idx_cap = tc_slot_assign(idx_off, index, it, tok);
    tail->next = idx_cap;
    tail = idx_cap;
    // 4. 実在の場所なら付け替える: place = __copy_str(place)
    if (is_place) {
        Node* rebind = create_node(ND_ASSIGN);
        rebind->tok = base->tok;
        rebind->type = str_type;
        rebind->left_child = via_slots ? place_via_slots_off(base_off, base) : dup_place(base, NULL, NULL);
        rebind->right_child = make_str_own_call(via_slots ? place_via_slots_off(base_off, base) : dup_place(base, NULL, NULL), str_type);
        tail->next = rebind;
        tail = rebind;
        receiver = via_slots ? place_via_slots_off(base_off, base) : dup_place(base, NULL, NULL);
    }
    // 5. `__setitem__` 本体（退避した添字・右辺で呼ぶ）
    Node* setnode = create_node(ND_MCALL);
    setnode->tok = tok;
    rewrite_to_setitem(setnode, klass, receiver, tc_slot_node(idx_off, it, tok), it, rhs, tc_slot_node(val_off, rhs, tok));
    if (!setnode->func) {
        // `__setitem__` の解決に失敗した場合は組み替えを続けられない
        // （通常モードでは error_node は戻らない。キャプチャ有効時
        // のみここへ来る）。setnode の状態を node へ移して従来の
        // 形に落とす
        Node* saved_next = node->next;
        *node = *setnode;
        node->next = saved_next;
        return;
    }
    tail->next = setnode;
    Node* block = create_node(ND_BLOCK);
    block->tok = tok;
    block->type = rhs;
    block->body = head;
    Node* saved_next = node->next;
    *node = *block;
    node->next = saved_next;
}

// 値として消費される位置に void の値が来たらエラーにする。
//消費側の型が未確定な位置（型なし引数・
// 配列リテラルの要素など）では、型の不一致としては現れず void が
// そのまま流れ込んでしまうため、消費の境界で一律に止める。文として
// 捨てられる位置（式文としての呼び出し）だけが void を持ちうる
void reject_void_value(Node* node, Type* t) {
    if (t && t->kind == TY_VOID) {
        // 括弧なしメソッドはメソッド値の取り出しと誤解されやすい
        // ため専用の案内にする
        if (node->kind == ND_MEMBER && node->func) {
            error_method_value(node, node->func,
                node->left_child ? node->left_child->type : NULL);
        } else {
            error_node(node, "戻り値のない呼び出しは値として使えません");
        }
    }
}

// 引数を全部検査し、型を最大 6 個まで記録する。引数の数を返す。
// expected_list があれば、各引数の期待型として渡す（ラムダの型決定用）
static int check_args_with_defer(Node* args, Type* arg_types[MAX_PARAMS],
                                 Type* expected_list[MAX_PARAMS],
                                 const bool defer_lambda_pos[MAX_PARAMS],
                                 const bool defer_use_unknown[MAX_PARAMS],
                                 bool deferred_out[MAX_PARAMS]) {
    int nargs = 0;
    for (Node* arg = args; arg; arg = arg->next) {
        // 保留位置にプレースホルダ式が来た場合は先にラムダへリフトし、
        // 通常のラムダと同じく型引数の確定後（Pass 2）に検査する
        if (nargs < MAX_PARAMS && defer_lambda_pos && defer_lambda_pos[nargs]
                && arg->kind != ND_LAMBDA && expr_has_placeholder(arg)) {
            lift_placeholder_lambda(arg);
        }
        if (nargs < MAX_PARAMS && defer_lambda_pos && defer_lambda_pos[nargs]
                && arg->kind == ND_LAMBDA && arg->func && !arg->func->lambda_checked) {
            if (deferred_out) {
                deferred_out[nargs] = true;
            }
            if (defer_use_unknown && defer_use_unknown[nargs]) {
                arg_types[nargs] = &ty_unknown;
            } else {
                Type* params[MAX_PARAMS] = {};
                int np = arg->func->nparams;
                for (int j = 0; j < np && j < MAX_PARAMS; j++) {
                    params[j] = &ty_unknown;
                }
                arg_types[nargs] = func_type(params, np, &ty_unknown);
            }
            nargs++;
            continue;
        }
        expected_type = expected_list && nargs < MAX_PARAMS ? expected_list[nargs] : NULL;
        Type* at = check_node(arg);
        expected_type = NULL;
        reject_void_value(arg, at);
        if (nargs < MAX_PARAMS) {
            arg_types[nargs] = at;
        }
        nargs++;
    }
    return nargs;
}

static int check_args_expected(Node* args, Type* arg_types[MAX_PARAMS], Type* expected_list[MAX_PARAMS]) {
    return check_args_with_defer(args, arg_types, expected_list, NULL, NULL, NULL);
}

// Pass 1 で保留したラムダ引数を、実体化後の具体的な期待型で検査する（Pass 2）
static void check_deferred_lambdas(Node* args, Function* fn, int param_off,
                                   Type* arg_types[MAX_PARAMS], int nargs,
                                   const bool deferred[MAX_PARAMS]) {
    if (!deferred) {
        return;
    }
    int i = 0;
    for (Node* arg = args; arg && i < nargs && i < MAX_PARAMS; arg = arg->next, i++) {
        if (!deferred[i]) {
            continue;
        }
        Type* pt = (fn && i + param_off < fn->nparams) ? fn->param_types[i + param_off] : NULL;
        expected_type = pt;
        Type* at = check_node(arg);
        expected_type = NULL;
        reject_void_value(arg, at);
        arg_types[i] = at;
    }
}

static int check_args(Node* args, Type* arg_types[MAX_PARAMS]) {
    return check_args_expected(args, arg_types, NULL);
}

// ---- inf 型 ----

static bool is_inf_type(Type* t) {
    return t && t->kind == TY_INF;
}

// int 型の式を inf 型へ広げる変換（ND_WIDEN）で包む。式は検査済みの
// 前提。値は実行時に ±INF へクランプされる（int → inf の変換の
// 意味論: |x| > INF の値は ±INF へ飽和する）
static Node* widen_to_inf(Node* expr) {
    Node* w = create_node(ND_WIDEN);
    w->left_child = expr;
    w->type = &ty_inf;
    w->tok = expr->tok;
    return w;
}

// 連結リストの途中にある int 型の式を、その場で ND_WIDEN に包む版
// （bind_copy_in_place と同じ書き換え方）
static void widen_in_place(Node* e) {
    Node* inner = malloc(sizeof(Node));
    *inner = *e;
    inner->next = NULL;
    Node* nxt = e->next;
    Token* tok = e->tok;
    memset(e, 0, sizeof(Node));
    e->kind = ND_WIDEN;
    e->left_child = inner;
    e->type = &ty_inf;
    e->tok = tok;
    e->next = nxt;
}

// Dict<inf, V> / OrderedMap<inf, V> の添え字に int を書いたら、メソッドの
// 引数と同じく inf へ広げる。広げた後のキーの型を返す
static Type* widen_inf_key(Type* container, Node* key, Type* kt) {
    if (!kt || kt->kind != TY_INT || !container || container->kind != TY_CLASS
            || container->targ_count != 2 || !is_inf_type(container->targs[0])
            || !(is_dict_class(class_of(container)) || is_ordered_map_class(class_of(container)))) {
        return kt;
    }
    widen_in_place(key);
    return &ty_inf;
}

// 値が ±INF かどうか（内部表現との一致）
static bool inf_is_inf(long v) {
    return v == SPELL_INF_VALUE || v == -SPELL_INF_VALUE;
}

// inf の飽和演算を C の値で計算する（定数の畳み込み用）。
// エラー形（inf + (-inf)、同符号同士の inf - inf、inf * 0、
// inf / inf と inf % inf）に当たれば *err を立てて false を返す。
// ゼロ除算は int と同じく対象外のため、定数としては扱わない
// （false を返し、実行時の振る舞いに委ねる）
static bool inf_apply_op(BinOp op, long a, long b, long* out, bool* err) {
    switch (op) {
        case OP_ADD:
            if ((a == SPELL_INF_VALUE && b == -SPELL_INF_VALUE)
                    || (a == -SPELL_INF_VALUE && b == SPELL_INF_VALUE)) {
                *err = true;
                return false;
            }
            *out = (long)((unsigned long)a + (unsigned long)b);
            if ((a > 0 && b > 0 && *out < 0) || (a < 0 && b < 0 && *out >= 0)) {
                *out = a > 0 ? SPELL_INF_VALUE : -SPELL_INF_VALUE;
            } else if (*out > SPELL_INF_VALUE) {
                *out = SPELL_INF_VALUE;
            } else if (*out < -SPELL_INF_VALUE) {
                *out = -SPELL_INF_VALUE;
            }
            return true;
        case OP_SUB:
            if (a == b && inf_is_inf(a)) {
                *err = true;
                return false;
            }
            *out = (long)((unsigned long)a - (unsigned long)b);
            if ((a > 0 && b < 0 && *out < 0) || (a < 0 && b > 0 && *out >= 0)) {
                *out = a > 0 ? SPELL_INF_VALUE : -SPELL_INF_VALUE;
            } else if (*out > SPELL_INF_VALUE) {
                *out = SPELL_INF_VALUE;
            } else if (*out < -SPELL_INF_VALUE) {
                *out = -SPELL_INF_VALUE;
            }
            return true;
        case OP_MUL: {
            if ((inf_is_inf(a) && b == 0) || (inf_is_inf(b) && a == 0)) {
                *err = true;
                return false;
            }
            if (a == 0 || b == 0) {
                *out = 0;
                return true;
            }
            // 溢れを避けるため、積は __int128 で計算してから飽和させる
            __int128 p = (__int128)a * (__int128)b;
            if (p > SPELL_INF_VALUE) {
                *out = SPELL_INF_VALUE;
            } else if (p < -SPELL_INF_VALUE) {
                *out = -SPELL_INF_VALUE;
            } else {
                *out = (long)p;
            }
            return true;
        }
        case OP_DIV:
        case OP_MOD: {
            if (b == 0) {
                return false;
            }
            if (inf_is_inf(a) && inf_is_inf(b)) {
                *err = true;
                return false;
            }
            if (inf_is_inf(b)) {
                // 有限 / inf = 0、有限 % inf = 被除数そのもの
                *out = op == OP_DIV ? 0 : a;
                return true;
            }
            if (inf_is_inf(a)) {
                if (op == OP_DIV) {
                    // inf / 有限 = 符号で ±inf
                    *out = (a < 0) != (b < 0) ? -SPELL_INF_VALUE : SPELL_INF_VALUE;
                    return true;
                }
                // inf % 有限 は v1 では内部表現の数値としての剰余
                // 
                long q = a / b;
                long r = a % b;
                if (r != 0 && ((r < 0) != (b < 0))) {
                    r += b;
                }
                (void)q;
                *out = r;
                return true;
            }
            // 有限同士は int と同じ床除算系
            long q = a / b;
            long r = a % b;
            if (r != 0 && ((r < 0) != (b < 0))) {
                if (op == OP_DIV) {
                    q -= 1;
                } else {
                    r += b;
                }
            }
            *out = op == OP_DIV ? q : r;
            return true;
        }
        default:
            return false;
    }
}

// 式が inf の定数形かどうかを判定し、定数形なら飽和演算で畳んだ
// 値を返す。畳み込みの対象は ND_INFLIT と、int の
// 定数（const_int_value が畳める形。値は inf へ広げて飽和させる）、
// その二項演算（単項マイナスは 0 - x の二項なので含まれる）。
// エラー形の定数に当たれば *err を立てて false を返す
static bool const_inf_value(Node* node, long* out, bool* err) {
    if (!node) {
        return false;
    }
    if (node->kind == ND_INFLIT) {
        *out = node->val;
        return true;
    }
    if (node->kind == ND_BINOP) {
        // int 型の部分木は int の回り込み意味論で畳んでから広げる
        // （飽和意味論で畳むと、溢れる int 定数を未定義演算と
        // 誤判定する。例: -INF + (9223372036854775807 + 1) は
        // 内側が INT64_MIN に回り込んで -INF へ広がり、全体は
        // -INF として正当）
        if (node->type && node->type->kind == TY_INT) {
            long v;
            if (!const_int_value(node, &v)) {
                return false;
            }
            if (v > SPELL_INF_VALUE) {
                v = SPELL_INF_VALUE;
            } else if (v < -SPELL_INF_VALUE) {
                v = -SPELL_INF_VALUE;
            }
            *out = v;
            return true;
        }
        long l;
        long r;
        if (!const_inf_value(node->left_child, &l, err) || *err) {
            return false;
        }
        if (!const_inf_value(node->right_child, &r, err) || *err) {
            return false;
        }
        return inf_apply_op(node->op.binop, l, r, out, err);
    }
    if (node->kind == ND_SATOP) {
        // 検査済みの飽和演算（内側の式が先に書き換えられている）を
        // さらに外側の定数判定でも畳めるようにする
        long l;
        long r;
        if (!const_inf_value(node->left_child, &l, err) || *err) {
            return false;
        }
        if (!const_inf_value(node->right_child, &r, err) || *err) {
            return false;
        }
        return inf_apply_op(node->op.binop, l, r, out, err);
    }
    if (node->kind == ND_WIDEN) {
        long v;
        if (!const_inf_value(node->left_child, &v, err)) {
            return false;
        }
        *out = v;
        return true;
    }
    long v;
    if (const_int_value(node, &v)) {
        // int の定数は inf へ広げる（|x| > INF は ±INF へ飽和）
        if (v > SPELL_INF_VALUE) {
            v = SPELL_INF_VALUE;
        } else if (v < -SPELL_INF_VALUE) {
            v = -SPELL_INF_VALUE;
        }
        *out = v;
        return true;
    }
    return false;
}

// 連結リストの途中にある [int] 型の式を、その場で
// __rt_spell_widen_int_array 呼び出し（新しい [inf] 配列を返す）に包む
static void widen_int_array_in_place(Node* e) {
    Node* inner = malloc(sizeof(Node));
    *inner = *e;
    inner->next = NULL;
    Node* nxt = e->next;
    Token* tok = e->tok;
    memset(e, 0, sizeof(Node));
    e->kind = ND_FUNCALL;
    e->name = "__rt_spell_widen_int_array";
    e->len = 26;
    e->builtin = BUILTIN_WIDEN_INT_ARRAY;
    e->args = inner;
    e->type = array_type(&ty_inf);
    e->tok = tok;
    e->next = nxt;
}

// 引数リストのうち、対応する引数の型が inf で実引数が int のもの、
// および rw でない [inf] の引数に [int] が渡されたものをその場で
// 広げ変換に包む。params は引数の型の並び（args と位置が対応するもの。
// メソッドは self を除いた並び）、param_borrow は対応する借用種別（NULL 可）、
// arg_types は検査済みの型の並びで、包んだ引数の型を更新する
static void widen_args(Node* args, Type* params[], const int param_borrow[],
                       Type* arg_types[MAX_PARAMS], int nargs) {
    int i = 0;
    for (Node* a = args; a && i < nargs && i < MAX_PARAMS; a = a->next, i++) {
        Type* pt = params ? params[i] : NULL;
        bool is_rw = param_borrow && param_borrow[i] == BORROW_RW;
        if (is_rw) {
            continue;
        }
        if (pt && is_inf_type(pt) && arg_types[i] && arg_types[i]->kind == TY_INT) {
            widen_in_place(a);
            arg_types[i] = &ty_inf;
        } else if (pt && is_inf_array_type(pt) && arg_types[i] && is_int_array_type(arg_types[i])) {
            widen_int_array_in_place(a);
            arg_types[i] = array_type(&ty_inf);
        }
    }
}

// inf 型の値の文字列化: prelude の `__inf_str` への
// 関数呼び出し（検査済みの形）を作る。print / f-string /
// `__str__` メソッド呼び出しの変換地点で共用する
static Node* make_inf_str_call(Node* expr) {
    Node* call = create_node(ND_FUNCALL);
    call->name = "__inf_str";
    call->len = 9;
    call->tok = expr->tok;
    call->args = expr;
    call->func = find_callable(NULL, "__inf_str", 9);
    Class* str_class = find_class("str", 3);
    call->type = str_class ? str_class->type : &ty_unknown;
    return call;
}

static Node* to_float_node(Node* expr) {
    Node* n = create_node(ND_TOFLOAT);
    n->left_child = expr;
    n->type = &ty_float;
    n->tok = expr->tok;
    return n;
}

static Node* make_float_str_call(Node* expr) {
    Node* call = create_node(ND_FUNCALL);
    call->name = "__rt_spell_float_to_str";
    call->len = (int)strlen(call->name);
    call->tok = expr->tok;
    call->builtin = BUILTIN_FLOAT_TO_STR;
    call->args = expr;
    Class* str_class = find_class("str", 3);
    call->type = str_class ? str_class->type : &ty_unknown;
    return call;
}

// 具体的な関数型の引数や変数へ、引数型・戻り型が不明な関数値（例: 未注釈の
// 名前付き関数を一旦変数へ入れた値や再帰で戻り型が決まらない関数）が
// 渡された場合に `type_equals` の TY_UNKNOWN 素通りを防ぐ
static void check_callback_type(Node* loc, Type* pt, Type* at) {
    if (!pt || pt->kind != TY_FUNC || !at || at->kind != TY_FUNC
            || pt->func_nparams != at->func_nparams) {
        return;
    }
    for (int i = 0; i < pt->func_nparams && i < MAX_PARAMS; i++) {
        Type* ep = pt->func_params[i];
        Type* ap = at->func_params[i];
        if (ep && ep->kind != TY_UNKNOWN && !type_has_var(ep)
                && (!ap || ap->kind == TY_UNKNOWN)) {
            error_node(loc, "渡された関数の引数%dには型注釈が必要です（`%s`の型注釈を付けるか、ラムダを使ってください）",
                i + 1, type_text(ep));
            return;
        }
    }
    Type* er = pt->func_ret;
    Type* ar = at->func_ret;
    if (er && er->kind != TY_UNKNOWN && !type_has_var(er)
            && (!ar || ar->kind == TY_UNKNOWN)) {
        error_node(loc, "渡された関数の戻り型が分かりません（戻り型を`-> %s`で注釈してください）",
            type_text(er));
    }
}

// 変数の型（注釈または記録済み）と代入する値の型が食い違えばエラー
void check_assign_type(Node* lhs, Type* expected, Type* rhs) {
    if (expected && expected->kind != TY_UNKNOWN && rhs->kind != TY_UNKNOWN && !type_equals(expected, rhs)) {
        error_node(lhs, "変数`%.*s`の型は`%s`ですが、`%s`が代入されています%s", lhs->len, lhs->name, type_text(expected), type_text(rhs), defaulted_lambda_suffix_pair(expected, rhs));
    } else {
        check_callback_type(lhs, expected, rhs);
    }
}

static Type* check_array_arith(Node* node, Type* lt, Type* rt) {
    Type* ot = lt->kind == TY_ARRAY ? rt : lt;
    if (lt->kind != TY_ARRAY) {
        Node* tn = node->left_child;
        node->left_child = node->right_child;
        node->right_child = tn;
        Type* tt = lt;
        lt = rt;
        rt = tt;
    }
    if (node->op.binop == OP_ADD) {
        if (ot->kind != TY_ARRAY && ot->kind != TY_UNKNOWN) {
            error_node(node, "`%s`型の値に演算子`%s`は使えません", type_text(lt), op_text(node->op.binop));
        }
        Type* margs[1] = { rt };
        bool merr = false;
        Function* method = resolve_method_soft(node, class_of(lt), "__add__", 7, margs, 1, &merr);
        Type* result = merr ? &ty_unknown : rewrite_to_mcall(node, lt, rt, "__add__", 7, method);
        if (result->kind == TY_UNKNOWN) { result = lt; }
        // 両辺とも空リテラル由来で要素型に不明を含むなら、実体化
        // で既定化された戻り型ではなく被演算子の型をそのまま返し、
        // 不明を残す（fill形 [fill; n] と同じ扱い。期待型のある
        // 場所では adopt や緩い照合が不明を埋める）。片方だけが
        // 不明を含む場合は、確定している側が要素型を決めるので
        // 従来どおりメソッドの戻り型を使う
        else if (type_has_unknown(lt) && rt->kind == TY_ARRAY && type_has_unknown(rt)) { result = lt; }
        return result;
    }
    if (node->op.binop == OP_MUL) {
        if (ot->kind != TY_INT && ot->kind != TY_UNKNOWN) {
            error_node(node, "`%s`型の値に演算子`%s`は使えません", type_text(lt), op_text(node->op.binop));
        }
        Type* margs[1] = { rt };
        bool merr = false;
        Function* method = resolve_method_soft(node, class_of(lt), "__mul__", 7, margs, 1, &merr);
        Type* result = merr ? &ty_unknown : rewrite_to_mcall(node, lt, rt, "__mul__", 7, method);
        if (result->kind == TY_UNKNOWN) { result = lt; }
        // 被演算子が空リテラル由来で要素型に不明を含むなら、実体
        // 化で既定化された戻り型ではなく被演算子の型をそのまま
        // 返し、不明を残す（fill形 [fill; n] と同じ扱い。期待型の
        // ある場所では adopt や緩い照合が不明を埋める）。不明を
        // 含まない場合（[[0]] * n 等）は従来どおりで、本物の型の
        // 不一致はそのままエラーになる
        else if (type_has_unknown(lt)) { result = lt; }
        return result;
    }
    error_node(node, "`%s`型の値に演算子`%s`は使えません", type_text(lt), op_text(node->op.binop));
    return &ty_unknown;
}

// bool クラスかどうか（`==` の相性判定で int との組を許すために使う）
static bool is_bool_type(Type* t) {
    if (!t || t->kind != TY_CLASS || !t->klass) {
        return false;
    }
    Class* o = t->klass->origin ? t->klass->origin : t->klass;
    return o->len == 4 && !memcmp(o->name, "bool", 4);
}

// `==` / `!=` の両辺が、両方とも型が判明したうえで相容れない組み
// 合わせかどうか。unknown や型変数が絡む場合と、内側に
// unknown を含む型（[unknown] など）は、従来どおり緩く通すため対象
// 外。bool と int は実体が同じ（0/1 の int 値）なので相容れる
static bool eq_mismatch(Type* lt, Type* rt) {
    if (lt->kind == TY_UNKNOWN || rt->kind == TY_UNKNOWN) {
        return false;
    }
    if (lt->kind == TY_VAR || rt->kind == TY_VAR) {
        return false;
    }
    if (type_has_unknown(lt) || type_has_unknown(rt)) {
        return false;
    }
    if (type_equals(lt, rt)) {
        return false;
    }
    if ((is_bool_type(lt) && rt->kind == TY_INT) || (lt->kind == TY_INT && is_bool_type(rt))) {
        return false;
    }
    return true;
}

static void eq_type_error(Node* node, Type* lt, Type* rt) {
    error_node(node, "`%s`型と`%s`型の値に演算子`%s`は使えません", type_text(lt), type_text(rt), op_text(node->op.binop));
}

static Type* check_array_cmp(Node* node, Type* lt, Type* rt) {
    if (lt->kind == TY_ARRAY && rt->kind == TY_ARRAY) {
        // 配列同士は __eq__ / __ne__ / __lt__ / __le__ へ書き換える。
        // 要素型の不一致は rewrite_to_mcall の引数照合が止める
        Type* margs[1] = { rt };
        bool merr = false;
        const char* name = "__ne__";
        if (node->op.binop == OP_EQ) {
            name = "__eq__";
        } else if (node->op.binop == OP_LT) {
            name = "__lt__";
        } else if (node->op.binop == OP_LE) {
            name = "__le__";
        }
        int nlen = (int)strlen(name);
        Function* method = resolve_method_soft(node, class_of(lt), (char*)name, nlen, margs, 1, &merr);
        if (!merr) {
            rewrite_to_mcall(node, lt, rt, (char*)name, nlen, method);
        }
        return bool_type();
    }
    if (node->op.binop == OP_LT || node->op.binop == OP_LE) {
        if (lt->kind != TY_UNKNOWN && rt->kind != TY_UNKNOWN) {
            Type* at = lt->kind == TY_ARRAY ? lt : rt;
            error_node(node, "`%s`型の値に演算子`%s`は使えません", type_text(at), op_text(node->op.binop));
        }
        return bool_type();
    }
    // 配列は片方だけ。もう一方が判明していて配列でなければ異型
    if (eq_mismatch(lt, rt)) {
        eq_type_error(node, lt, rt);
        return bool_type();
    }
    if (lt->kind != TY_ARRAY) {
        // 左辺が配列でない（相手の型が分からないため緩く通す形）は、
        // 書き換えずに素の比較として通す。以前はここで左辺の型から
        // メソッドを探してコンパイラが落ちていた
        return bool_type();
    }
    // 左辺が配列で、右辺は型が分からない: 従来どおり書き換える
    Type* margs[1] = { rt };
    bool merr = false;
    if (node->op.binop == OP_EQ) {
        Function* method = resolve_method_soft(node, class_of(lt), "__eq__", 6, margs, 1, &merr);
        if (!merr) {
            rewrite_to_mcall(node, lt, rt, "__eq__", 6, method);
        }
    } else {
        Function* method = resolve_method_soft(node, class_of(lt), "__ne__", 6, margs, 1, &merr);
        if (!merr) {
            rewrite_to_mcall(node, lt, rt, "__ne__", 6, method);
        }
    }
    return bool_type();
}

// 両辺の型が確定した後の二項演算の検査。子は検査しない
static Type* check_binop_rest(Node* node, Type* lt, Type* rt);

// int の被演算子を frac の構築で包む（make_copy_str_call
// と同じ流儀で、検査済みの形として合成する）。構築先の `__init__`
// は引数の型で選び、func / klass / type を記録する
static Node* wrap_frac_ctor(Node* node, Node* child, Class* frac_class) {
    Type* margs[1] = { child->type };
    ResKind rk;
    Function* init = resolve_callable(frac_class, "__init__", 8, margs, 1, &rk);
    if (!init) {
        error_node(node, "クラス`frac`の構築を解決できません");
        return child;
    }
    Node* call = create_node(ND_FUNCALL);
    call->name = "frac";
    call->len = 4;
    call->tok = node->tok;
    child->next = NULL;
    call->args = child;
    call->func = init;
    call->klass = frac_class;
    call->type = frac_class->type;
    return call;
}

// 分数演算子 `//`: 意味は `frac(x) / frac(y)`。被演算子
// が int なら frac の構築で包み、frac ならそのままにして、演算子を
// 通常の `/` に差し替えて frac の `__div__` へ委ねる。それ以外の型
// （int・frac 以外のクラス、配列、inf、型不明など）は使えない
static Type* check_fdiv(Node* node, Type* lt, Type* rt) {
    Class* frac_class = find_class("frac", 4);
    if (!frac_class) {
        return &ty_unknown;
    }
    bool lok = lt->kind == TY_INT || (lt->kind == TY_CLASS && class_of(lt) == frac_class);
    bool rok = rt->kind == TY_INT || (rt->kind == TY_CLASS && class_of(rt) == frac_class);
    if (!lok || !rok) {
        error_node(node, "`%s`型と`%s`型の値に演算子`//`は使えません", type_text(lt), type_text(rt));
        return &ty_unknown;
    }
    if (lt->kind == TY_INT) {
        node->left_child = wrap_frac_ctor(node, node->left_child, frac_class);
        lt = frac_class->type;
    }
    if (rt->kind == TY_INT) {
        node->right_child = wrap_frac_ctor(node, node->right_child, frac_class);
        rt = frac_class->type;
    }
    node->op.binop = OP_DIV;
    return check_binop_rest(node, lt, rt);
}

// 所属判定 `in` / `not in`: `x in a` は `a.__contains__(x)`
// への展開（ダンダーメソッド規約）。他の二項演算と違い、レシーバは
// 右辺（容器）で、左辺（値）が引数になる。書き換え後の形は通常の
// メソッド呼び出しと全く同じなので、評価は「容器→値」の順・各1回
// （メソッド呼び出しの作法どおり）になる。`not in` は書き換えた
// 呼び出しを単項 `!` で包む
static Type* check_in(Node* node, Type* lt, Type* rt) {
    bool negate = node->op.binop == OP_NOTIN;
    if (rt->kind == TY_UNKNOWN || rt->kind == TY_VAR) {
        // 容器の型が分からなければ `__contains__` を引けない。
        // 型不明のレシーバへのメソッド呼び出しと同じ扱いにする
        error_node(node, "型が分からない値に演算子`in`は使えません（型注釈で型を明示してください）");
        return bool_type();
    }
    Class* klass = class_of(rt);
    if (!klass) {
        error_node(node, "`%s`型の値に演算子`in`は使えません", type_text(rt));
        return bool_type();
    }
    Type* margs[1] = { lt };
    bool merr = false;
    Function* method = resolve_method_soft(node, klass, "__contains__", 12, margs, 1, &merr);
    if (merr) {
        return bool_type();
    }
    if (!method) {
        error_node(node, "クラス`%.*s`に`__contains__`は定義されていません", klass->len, klass->name);
        return bool_type();
    }
    if (method->nparams != 2) {
        error_node(node, "クラス`%.*s`のメソッド`__contains__`の引数は1個ですが、%d個が定義されています", klass->len, klass->name, method->nparams - 1);
        // キャプチャ有効時（error_node から戻る場合）は、個数の合わない
        // メソッドの仮引数情報へ進まない
        return bool_type();
    }
    // inf 型の引数への int の値は広げる（__setitem__ の
    // 書き換えと同じ作法）
    if (method->param_types[1] && is_inf_type(method->param_types[1]) && lt->kind == TY_INT) {
        widen_in_place(node->left_child);
        lt = &ty_inf;
    }
    if (method->param_types[1] && lt->kind != TY_UNKNOWN && !type_equals(method->param_types[1], lt)) {
        error_node(node, "クラス`%.*s`のメソッド`__contains__`の引数には`%s`が必要ですが、`%s`が指定されています", klass->len, klass->name, type_text(method->param_types[1]), type_text(lt));
    }
    if (method->return_type && method->return_type->kind != TY_UNKNOWN
            && !type_equals(method->return_type, bool_type())) {
        error_node(node, "クラス`%.*s`のメソッド`__contains__`の戻り値は`bool`でなければなりません", klass->len, klass->name);
    }
    Node* value = prepare_boundary_arg(node->left_child, method->nparams > 1 ? method->param_types[1] : NULL);
    Node* container = node->right_child;
    node->kind = ND_MCALL;
    node->name = "__contains__";
    node->len = 12;
    node->func = method;
    node->klass = klass;
    node->left_child = container;
    value->next = NULL;
    node->args = value;
    // `in` の結果型は定義として bool。戻り値の型が不明な場合は検証を
    // 省く代わりに bool として扱い、`not in`（常に bool）と揃える
    Type* result = (method->return_type && method->return_type->kind != TY_UNKNOWN)
        ? method->return_type : bool_type();
    if (negate) {
        Node* inner = create_node(ND_MCALL);
        *inner = *node;
        inner->next = NULL;
        inner->type = result;
        node->kind = ND_UNARY;
        node->op.unop = OP_NOT;
        node->left_child = inner;
        node->right_child = NULL;
        node->args = NULL;
        node->func = NULL;
        node->klass = NULL;
        node->name = NULL;
        node->len = 0;
        return bool_type();
    }
    return result;
}

static Type* check_binop_rest(Node* node, Type* lt, Type* rt) {
    if (node->op.binop == OP_FDIV) {
        return check_fdiv(node, lt, rt);
    }
    if (node->op.binop == OP_CEILDIV) {
        if (lt->kind != TY_INT || rt->kind != TY_INT) {
            error_node(node, "演算子`/^`はint同士にのみ使えます");
            return &ty_unknown;
        }
        Node* left = node->left_child;
        Node* right = node->right_child;
        left->next = right;
        right->next = NULL;
        node->kind = ND_FUNCALL;
        node->name = "ceil_div";
        node->len = 8;
        node->args = left;
        node->func = find_callable(NULL, "ceil_div", 8);
        node->left_child = node->right_child = NULL;
        return &ty_int;
    }
    if (node->op.binop == OP_IN || node->op.binop == OP_NOTIN) {
        return check_in(node, lt, rt);
    }
    if (node->op.binop == OP_WADD || node->op.binop == OP_WSUB
            || node->op.binop == OP_WMUL) {
        bool lok = lt->kind == TY_INT || lt->kind == TY_UNKNOWN || lt->kind == TY_VAR;
        bool rok = rt->kind == TY_INT || rt->kind == TY_UNKNOWN || rt->kind == TY_VAR;
        if (!lok || !rok) {
            error_node(node, "`%s`型と`%s`型の値に演算子`%s`は使えません（巻き戻り演算は`int`同士だけです）", type_text(lt), type_text(rt), op_text(node->op.binop));
            return &ty_unknown;
        }
        return &ty_int;
    }
    if (node->op.binop == OP_BITAND || node->op.binop == OP_BITOR
            || node->op.binop == OP_BITXOR || node->op.binop == OP_SHL
            || node->op.binop == OP_SHR) {
        // ビット演算は int 同士だけ。bool・inf・配列・
        // クラス（dunder 委譲もしない）・アドレスは明示エラー。
        // 型不明・型変数は他の int 演算と同じく緩く通す
        bool lok = lt->kind == TY_INT || lt->kind == TY_UNKNOWN || lt->kind == TY_VAR;
        bool rok = rt->kind == TY_INT || rt->kind == TY_UNKNOWN || rt->kind == TY_VAR;
        if (!lok || !rok) {
            error_node(node, "`%s`型と`%s`型の値に演算子`%s`は使えません（ビット演算は`int`同士だけです）", type_text(lt), type_text(rt), op_text(node->op.binop));
            return &ty_unknown;
        }
        if (node->op.binop == OP_SHL || node->op.binop == OP_SHR) {
            // 負のシフト量は、定数ならコンパイルエラー、実行時に
            // 決まる場合は生成コードが実行時エラーにする。
            // 64以上はエラーにせず、左シフトは 0、右シフトは符号
            // 拡張の結果（0 か -1）に丸める
            long cv;
            if (const_int_value(node->right_child, &cv) && cv < 0) {
                error_node(node, "シフト量に負の定数は指定できません");
                return &ty_unknown;
            }
        }
        return &ty_int;
    }
    if (node->op.binop == OP_AND || node->op.binop == OP_OR) {
        // 論理演算の被演算子は真理値として解釈する
        node->left_child = boolify(node->left_child, lt);
        node->right_child = boolify(node->right_child, rt);
        return bool_type();
    }
    if (lt->kind == TY_ADDR || rt->kind == TY_ADDR) {
        // アドレスの算術と比較。アドレス ± int はアドレス、
        // アドレス − アドレスは int、int やアドレスとの比較は bool。
        // 相手がそれ以外の確定した型なら、通常の経路（異型エラー等）
        // に落とす
        Type* at = lt->kind == TY_ADDR ? lt : rt;
        Type* ot = lt->kind == TY_ADDR ? rt : lt;
        bool partner_ok = ot->kind == TY_INT || ot->kind == TY_ADDR
            || ot->kind == TY_UNKNOWN || ot->kind == TY_VAR;
        if (partner_ok) {
            if (node->op.binop == OP_ADD) {
                if (ot->kind == TY_ADDR) {
                    // アドレス同士の加算は意味を持たない。型不明として
                    // 通すと `*` の検査を迂回できるため、ここで止める
                    error_node(node, "`%s`型と`%s`型の値に演算子`%s`は使えません", type_text(lt), type_text(rt), op_text(node->op.binop));
                    return &ty_unknown;
                }
                return at;
            }
            if (node->op.binop == OP_SUB) {
                if (lt->kind != TY_ADDR) {
                    // int − アドレスはアドレスではない（生の int の計算）
                    return &ty_int;
                }
                return ot->kind == TY_ADDR ? &ty_int : at;
            }
            if (node->op.binop == OP_EQ || node->op.binop == OP_NE
                    || node->op.binop == OP_LT || node->op.binop == OP_LE) {
                return bool_type();
            }
        }
    }
    if (lt->kind == TY_FLOAT || rt->kind == TY_FLOAT) {
        reject_default_int_input(node->left_child);
        reject_default_int_input(node->right_child);
        Type* ot = lt->kind == TY_FLOAT ? rt : lt;
        bool other_ok = ot->kind == TY_FLOAT || ot->kind == TY_INT || ot->kind == TY_UNKNOWN;
        if (node->op.binop == OP_LT || node->op.binop == OP_LE) {
            if (!other_ok) {
                error_node(node, "`%s`型と`%s`型の値は比較できません", type_text(lt), type_text(rt));
                return bool_type();
            }
            if (lt->kind == TY_INT) {
                node->left_child = to_float_node(node->left_child);
            }
            if (rt->kind == TY_INT) {
                node->right_child = to_float_node(node->right_child);
            }
            node->kind = ND_FLOP;
            node->type = bool_type();
            return bool_type();
        }
        if (node->op.binop == OP_EQ || node->op.binop == OP_NE) {
            if (!other_ok && eq_mismatch(lt, rt)) {
                eq_type_error(node, lt, rt);
            }
            if (lt->kind == TY_INT) {
                node->left_child = to_float_node(node->left_child);
            }
            if (rt->kind == TY_INT) {
                node->right_child = to_float_node(node->right_child);
            }
            node->kind = ND_FLOP;
            node->type = bool_type();
            return bool_type();
        }
        if (node->op.binop == OP_ADD || node->op.binop == OP_SUB
                || node->op.binop == OP_MUL || node->op.binop == OP_DIV) {
            if (!other_ok) {
                error_node(node, "`%s`型と`%s`型の値に演算子`%s`は使えません", type_text(lt), type_text(rt), op_text(node->op.binop));
                return &ty_unknown;
            }
            if (lt->kind == TY_INT) {
                node->left_child = to_float_node(node->left_child);
            }
            if (rt->kind == TY_INT) {
                node->right_child = to_float_node(node->right_child);
            }
            node->kind = ND_FLOP;
            node->type = &ty_float;
            return &ty_float;
        }
        error_node(node, "`%s`型と`%s`型の値に演算子`%s`は使えません", type_text(lt), type_text(rt), op_text(node->op.binop));
        return &ty_unknown;
    }
    if (lt->kind == TY_INF || rt->kind == TY_INF) {
        // inf 型の二項演算。相手は inf / int / 型不明 /
        // 型変数だけを許し、それ以外の確定した型は通常の異型
        // エラーに落とす
        Type* ot = lt->kind == TY_INF ? rt : lt;
        bool other_ok = ot->kind == TY_INF || ot->kind == TY_INT
            || ot->kind == TY_UNKNOWN || ot->kind == TY_VAR;
        if (node->op.binop == OP_POW) {
            // 累乗に inf が絡む形は v1 では対象外（設計メモ参照）
            error_node(node, "`inf`型の値に演算子`**`は使えません");
            return &ty_unknown;
        }
        const char* cd = cmp_dunder(node->op.binop);
        if (cd || node->op.binop == OP_EQ || node->op.binop == OP_NE) {
            // 比較は通常の整数演算のまま（値の順序がそのまま正しい
            // 表現のため、特別な生成も変換もしない）
            if (!other_ok && eq_mismatch(lt, rt)) {
                eq_type_error(node, lt, rt);
            }
            return bool_type();
        }
        if (arith_dunder(node->op.binop)) {
            if (!other_ok) {
                error_node(node, "`%s`型と`%s`型の値に演算子`%s`は使えません", type_text(lt), type_text(rt), op_text(node->op.binop));
                return &ty_unknown;
            }
            // エラー形が定数として判明する場合はコンパイルエラー
            long cv;
            bool cerr = false;
            if (const_inf_value(node, &cv, &cerr) || cerr) {
                if (cerr) {
                    error_node(node, "`inf`の未定義演算です（inf - inf、inf * 0 など）");
                    return &ty_unknown;
                }
            }
            // int 側の被演算子は ND_WIDEN で包む（変換の飽和を
            // 実行時にも効かせるため。比較では包まない）
            if (lt->kind == TY_INT) {
                node->left_child = widen_to_inf(node->left_child);
            }
            if (rt->kind == TY_INT) {
                node->right_child = widen_to_inf(node->right_child);
            }
            // 飽和演算の専用ノードへ作り替える（ND_POW と同じ流儀）
            node->kind = ND_SATOP;
            node->type = &ty_inf;
            return &ty_inf;
        }
        // && / || は先頭で処理済み。それ以外は通常の経路へ
    }
    // タプル: 比較は要素ごとの比較の木へ書き換える。
    // 算術演算子はタプルには無い
    if (lt->kind == TY_TUPLE || rt->kind == TY_TUPLE) {
        return check_tuple_binop(node, lt, rt);
    }
    // 文字演算は型が確定した組にだけ適用し、既存の演算子解決を保つ。
    const char* char_method = NULL;
    if (node->op.binop == OP_ADD && !node->unary_plus
            && ((is_str_type(lt) && rt->kind == TY_INT)
                || (lt->kind == TY_INT && is_str_type(rt)))) {
        char_method = "__char_add";
    } else if (node->op.binop == OP_SUB && is_str_type(lt)) {
        if (rt->kind == TY_INT) {
            char_method = "__char_sub";
        } else if (is_str_type(rt)) {
            char_method = "__char_diff";
        }
    }
    if (char_method) {
        int len = strlen(char_method);
        Function* method = find_callable_arity(class_of(lt), (char*)char_method, len, 2);
        if (method && method->from_prelude) {
            return rewrite_to_mcall(node, lt, rt, char_method, len, method);
        }
    }
    const char* dunder = arith_dunder(node->op.binop);
    if (dunder) {
        if (lt->kind == TY_CLASS) {
            Type* margs[1] = { rt };
            bool merr = false;
            Function* method = resolve_method_soft(node, class_of(lt), (char*)dunder, 7, margs, 1, &merr);
            if (merr) {
                return &ty_unknown;
            }
            if (!method) {
                error_node(node, "クラス`%.*s`に演算子`%s`は定義されていません", lt->klass->len, lt->klass->name, op_text(node->op.binop));
                return &ty_unknown;
            }
            return rewrite_to_mcall(node, lt, rt, dunder, 7, method);
        }
        if (lt->kind == TY_INT && rt->kind == TY_CLASS) {
            // int とクラスの混合演算: int 側に相手の型を
            // 取るオーバーロードがあれば、そちらへ委ねる（mint99 /
            // mint17 との混合演算用）。解決は無言で試し、合うものが
            // 無ければ従来どおり下の異型エラーに落とすため、既存の
            // 診断と int 同士の解決は一切変わらない
            Type* margs[1] = { rt };
            ResKind rk;
            Function* method = resolve_callable(class_of(lt), (char*)dunder, 7, margs, 1, &rk);
            method = specialize(node, method, margs, 1);
            if (method) {
                return rewrite_to_mcall(node, lt, rt, dunder, 7, method);
            }
        }
        if (lt->kind == TY_ARRAY || rt->kind == TY_ARRAY) {
            return check_array_arith(node, lt, rt);
        }
        if (node->op.binop == OP_POW) {
            // int 同士の冪乗。クラスは上の `__pow__` 経路、
            // 配列は check_array_arith で処理済みなので、ここに残る
            // のは int 経路と、int と両立しない確定した型だけ
            bool lok = lt->kind == TY_INT || lt->kind == TY_UNKNOWN || lt->kind == TY_VAR;
            bool rok = rt->kind == TY_INT || rt->kind == TY_UNKNOWN || rt->kind == TY_VAR;
            if (!lok || !rok) {
                error_node(node, "`%s`型と`%s`型の値に演算子`**`は使えません", type_text(lt), type_text(rt));
                return &ty_unknown;
            }
            // 負の指数の定数はコンパイルエラーにする（実行時に決まる
            // 負の指数は、生成コードが 0 を返す）
            long ev;
            if (const_int_value(node->right_child, &ev) && ev < 0) {
                error_node(node, "冪乗の指数に負の定数は指定できません");
                return &ty_unknown;
            }
            // 検証が済んだので専用ノードへ作り替える（
            // ND_MINMAX と同じ流儀。codegen は OP_POW を見ない）
            node->kind = ND_POW;
            return &ty_int;
        }
        if (lt->kind != TY_UNKNOWN && rt->kind != TY_UNKNOWN && lt->kind != rt->kind) {
            error_node(node, "`%s`型と`%s`型の値に演算子`%s`は使えません", type_text(lt), type_text(rt), op_text(node->op.binop));
        }
        return &ty_int;
    }
    const char* cdunder = cmp_dunder(node->op.binop);
    if (cdunder) {
        if (lt->kind == TY_CLASS) {
            Type* margs[1] = { rt };
            bool merr = false;
            Function* method = resolve_method_soft(node, class_of(lt), (char*)cdunder, 6, margs, 1, &merr);
            if (merr) {
                return bool_type();
            }
            if (method) {
                return rewrite_to_mcall(node, lt, rt, cdunder, 6, method);
            }
            if (node->op.binop == OP_LT || node->op.binop == OP_LE) {
                error_node(node, "クラス`%.*s`に演算子`%s`は定義されていません", lt->klass->len, lt->klass->name, op_text(node->op.binop));
            }
            // `__eq__` の無いクラスの == / != は同一性比較に落ちる。
            // 相手が相容れない型なら、無言で false になるだけなので
            // ここで止める
            if (eq_mismatch(lt, rt)) {
                eq_type_error(node, lt, rt);
            }
            return bool_type();
        }
        if (lt->kind == TY_INT && rt->kind == TY_CLASS) {
            // int とクラスの混合比較: 演算と同じく、int
            // 側に相手の型を取るオーバーロードがあれば委ねる。無け
            // れば従来どおり下の相性エラーに落とす
            Type* margs[1] = { rt };
            ResKind rk;
            Function* method = resolve_callable(class_of(lt), (char*)cdunder, 6, margs, 1, &rk);
            method = specialize(node, method, margs, 1);
            if (method) {
                return rewrite_to_mcall(node, lt, rt, cdunder, 6, method);
            }
        }
        if (lt->kind == TY_ARRAY || rt->kind == TY_ARRAY) {
            return check_array_cmp(node, lt, rt);
        }
        if ((node->op.binop == OP_LT || node->op.binop == OP_LE)
                && lt->kind != TY_UNKNOWN && rt->kind != TY_UNKNOWN && lt->kind != rt->kind) {
            error_node(node, "`%s`型と`%s`型の値に演算子`%s`は使えません", type_text(lt), type_text(rt), op_text(node->op.binop));
        }
        if ((node->op.binop == OP_EQ || node->op.binop == OP_NE) && eq_mismatch(lt, rt)) {
            eq_type_error(node, lt, rt);
        }
        return scalar_cmp_result(cdunder);
    }
    return bool_type();
}

static Type* check_binop(Node* node) {
    // 比較の直接の被演算子が安全添え字なら、範囲チェックで
    // ゲートした比較へ作り替える
    if ((node->op.binop == OP_EQ || node->op.binop == OP_NE
                || node->op.binop == OP_LT || node->op.binop == OP_LE)
            && (node->left_child->kind == ND_SAFEIDX
                || node->right_child->kind == ND_SAFEIDX)) {
        return check_safe_cmp(node);
    }
    Type* lt = check_node(node->left_child);
    // 短絡演算の右辺の代入は実行されないかもしれないため、後では
    // 初期化済みにしない
    bool short_circuit = node->op.binop == OP_AND || node->op.binop == OP_OR;
    TcAssigned pre = short_circuit ? tc_assigned_snapshot() : (TcAssigned){0};
    Type* rt = check_node(node->right_child);
    if (short_circuit) {
        tc_assigned_restore(pre);
    }
    return check_binop_rest(node, lt, rt);
}

// 安全添え字を被演算子に持つ比較の検査。安全添え字の側は
// 部品（guard と value）に分解し、通常の比較として検査したうえで、
// 全体を `guard && 比較` に作り替える。guard が偽（どこかの段が
// 範囲外）なら、value は評価されず比較全体が偽になる
static Type* check_safe_cmp(Node* node) {
    Node* guard = NULL;
    Type* lt;
    Type* rt;
    if (node->left_child->kind == ND_SAFEIDX) {
        Node* value;
        lt = build_safe_parts(node->left_child, &guard, &value);
        node->left_child = value;
    } else {
        lt = check_node(node->left_child);
    }
    if (node->right_child->kind == ND_SAFEIDX) {
        Node* g2;
        Node* value;
        rt = build_safe_parts(node->right_child, &g2, &value);
        node->right_child = value;
        if (g2) {
            if (guard) {
                Node* both = create_node(ND_BINOP);
                both->op.binop = OP_AND;
                both->tok = node->tok;
                both->left_child = guard;
                both->right_child = g2;
                both->type = bool_type();
                guard = both;
            } else {
                guard = g2;
            }
        }
    } else {
        rt = check_node(node->right_child);
    }
    Type* result = check_binop_rest(node, lt, rt);
    if (!guard) {
        return result;
    }
    Node* self = create_node(ND_BINOP);
    Node* nxt = node->next;
    *self = *node;
    self->next = NULL;
    self->type = result;
    Node* combined = create_node(ND_BINOP);
    combined->op.binop = OP_AND;
    combined->tok = node->tok;
    combined->left_child = guard;
    combined->right_child = self;
    combined->type = bool_type();
    *node = *combined;
    node->next = nxt;
    node->type = bool_type();
    return bool_type();
}

// ---- 小型スカラタプルのインライン化 ----
// 表現不変条件: インライン対象タプルの式は、成分ワードが連続する
// 領域（配列要素・ローカル拡張領域・一時領域・箱詰めレコード）の
// アドレスを返す。所有する箱か否かは式の形で区別する。
bool tuple_inline_eligible(Type* t){ return type_inline_eligible(t); }
// 型不明の値として渡すと表現・ABI 不整合を
// 起こす型か。単体のインライン対象タプルは境界で箱詰めされ、非インライン
// タプルも領域アドレスで渡せる。
// 一方、配列要素のストライド・ポインタ参照先・関数値の呼び出し規約に
// インライン対象タプルが関わる型（タプルの成分にネストしたものを含む）は
// 型不明越しに安全に扱えない
static bool type_unsafe_for_unknown(Type* t){
 if(!t) return false;
 if(tuple_inline_eligible(t)) return false;
 if(t->kind==TY_TUPLE){
   for(int i=0;i<t->count;i++) if(type_unsafe_for_unknown(t->elems[i])) return true;
   return false;
 }
 if(t->kind==TY_ARRAY||t->kind==TY_ADDR){
   return tuple_inline_eligible(t->elem) || type_unsafe_for_unknown(t->elem);
 }
 if(t->kind==TY_FUNC){
   if(tuple_inline_eligible(t->func_ret) || type_unsafe_for_unknown(t->func_ret)) return true;
   for(int i=0;i<t->func_nparams && i<6;i++){
     if(tuple_inline_eligible(t->func_params[i]) || type_unsafe_for_unknown(t->func_params[i])) return true;
   }
   return false;
 }
 return false;
}
static bool expr_owned_box(Node* e){
 return e && e->kind==ND_TBOX;
}
bool expr_stable_tuple_addr(Node* e){
 return e && (e->kind==ND_TUPLE || e->kind==ND_TCOPY || e->kind==ND_TBOX
     || e->kind==ND_FUNCALL || e->kind==ND_MCALL || e->kind==ND_VCALL
     || (e->kind==ND_MEMBER && e->func));
}
int alloc_tuple_temp(Type* t){
 // フレームオフセットは下向きに増えるため、成分0の置き場所は
 // 確保した領域の最も大きいオフセット側になる
 int off=current_fn->tc_temp_next + (t->count - 1) * layout_word_bytes();
 for(int i=0;i<t->count;i++) tc_temp_slot();
 return off;
}
Node* make_tcopy_node(Node* expr, Type* t){
 Node* c=create_node(ND_TCOPY); c->left_child=expr; c->type=t; c->tok=expr->tok;
 c->transfer_kind=TRANSFER_INDEPENDENT_COPY;
 if(tuple_inline_eligible(t) && current_fn) c->temp_offset=alloc_tuple_temp(t);
 return c;
}
static Node* make_tbox_node(Node* expr, Type* t, int category){
 if(!tuple_inline_eligible(t) || expr_owned_box(expr)) return expr;
 Node* c=create_node(ND_TBOX); c->left_child=expr; c->type=t; c->tok=expr->tok; c->val=category;
 c->transfer_kind=TRANSFER_INDEPENDENT_COPY; return c;
}
// 型 t の値の中に区間和キャッシュを持ちうる [int] が
// 含まれるか（配列の入れ子・タプル成分・クラスフィールド・
// アドレスの先を辿る。再帰クラスは訪問済みで打ち切る）
static bool rangesum_contains_rec(Type* t, Class** seen, int nseen){
 if(!t) return false;
 switch(t->kind){
  case TY_ARRAY:
   if(!t->elem) return false;
   if(t->elem->kind==TY_INT || t->elem->kind==TY_UNKNOWN
       || t->elem->kind==TY_VAR) return true;
   return rangesum_contains_rec(t->elem,seen,nseen);
  case TY_TUPLE:
   for(int i=0;i<t->count;i++)
     if(rangesum_contains_rec(t->elems[i],seen,nseen)) return true;
   return false;
  case TY_CLASS: {
   if(!t->klass) return false;
   for(int i=0;i<nseen;i++) if(seen[i]==t->klass) return false;
   if(nseen>=16) return false;
   seen[nseen]=t->klass;
   for(Field* f=layout_class(t)->fields;f;f=f->next)
     if(rangesum_contains_rec(f->type,seen,nseen+1)) return true;
   return false;
  }
  case TY_ADDR:
   return rangesum_contains_rec(t->elem,seen,nseen);
  default:
   return false;
 }
}
bool rangesum_contains(Type* t){
 Class* seen[16];
 return rangesum_contains_rec(t,seen,0);
}
// 型不明の受け側へ [int] を含む値が逃げるとき、区間和キャッシュを
// 番兵化するノードで包む。型不明のままでは要素書き換え
// 時に無効化できないため、以後の区間和は直接計算に倒す。区間和を
// 使わないプログラムでは codegen が素通しするので生成コードは
// 変わらない
Node* rangesum_disable_wrap(Node* expr, Type* desc, bool addr_form){
 if(!expr || !rangesum_contains(desc)) return expr;
 Node* n=create_node(ND_RANGESUM);
 n->val=addr_form?4:3;
 n->left_child=expr;
 n->aux_type=desc;
 n->type=expr->type;
 n->tok=expr->tok;
 n->next=expr->next;
 expr->next=NULL;
 return n;
}
Node* prepare_boundary_arg(Node* arg, Type* param){
 Type* at=arg?arg->type:NULL;
 if(!arg || !at) return arg;
 if(!param || param->kind==TY_UNKNOWN || param->kind==TY_VAR){
   if(tuple_inline_eligible(at)) return make_tbox_node(arg,at,TUPLE_ALLOC_BOUNDARY_BOX);
   if(type_unsafe_for_unknown(at))
     error_node(arg,"インライン化対象タプルを含む型`%s`は型不明の引数へ渡せません。引数に型注釈を付けてください",type_text(at));
   // 型不明の引数へ渡した先では要素書き換えを無効化できない
   return rangesum_disable_wrap(arg,at,false);
 }
 if(at->kind==TY_UNKNOWN && rangesum_contains(param)){
   // 型不明の値を型付きの引数へ渡す形。被呼び出し側でキャッシュが
   // 構築されても、呼び出し側の型不明の書き換えで無効化できない
   return rangesum_disable_wrap(arg,param,false);
 }
 if(tuple_inline_eligible(at) && param && tuple_inline_eligible(param) && !expr_stable_tuple_addr(arg))
   return make_tcopy_node(arg,at);
 return arg;
}
static void prepare_boundary_args(Node* call, Function* callee, int first){
 if(!callee) return;
 int i=first;
 for(Node** pp=&call->args;*pp;pp=&(*pp)->next,i++){
   if(i<6 && callee->param_borrow[i]==BORROW_NONE){
     Node* nxt=(*pp)->next; Node* prepared=prepare_boundary_arg(*pp,callee->param_types[i]);
     prepared->next=nxt; *pp=prepared;
   }
 }
}
static bool local_is_param_offset(int off){
 if(!current_fn) return false; int idx=layout_param_index(off);
 return idx>=0 && idx<current_fn->nparams;
}
static bool param_is_inline_tuple(Function* fn, int idx){
 if(!fn || idx<0 || idx>=fn->nparams || idx>=6) return false;
 if(fn->klass && idx==0) return false;
 if(fn->param_borrow[idx]!=BORROW_NONE) return false;
 return tuple_inline_eligible(fn->param_types[idx]);
}

// ---- 配列の決定的解放 Drop ----
//
// 値セマンティクスでは、配列の持ち主は常に1つに定まる。
// そこで GC や参照カウントを持たず、Rust の Drop と同じ決定的な
// タイミングで解放する: 変数の付け替えの直前（古い値）と、関数の
// 終了時（全ての return 経路と末尾の落ち）。解放は
// __rt_spell_free_array（構造複製ヘルパの鏡像）が静的な深さで行う。
//
// 安全の担保は「証明できなければ解放しない」こと:
//  - `&` で取ったアドレスが保存・返却・捕捉・間接呼び出し・extern へ
//    渡ると、その変数は「汚染」され一生解放しない（従来どおり漏れる）
//  - 関数へ直接渡すだけの借用（`f(&a)` の形）は汚染しない。被呼び出し
//    側がアドレス引数を逃がすかどうかは、後段解析が関数ごとの要約を
//    固定点で求めて判定する
//  - 型不明の値を束縛した変数、型不明の引数へ値を渡した先の変数も汚染
//  - デリファレンス経由の格納・成長、借用スロット（借用モードの
//    ループ変数と隠しスロット、複合代入の一時置き場、安全添え字の
//    キャッシュ）は所有でないので解放しない
// 汚染判定と注釈付けは、全ての本体検査が終わった後の後段解析
// （drop_analysis）が行う。ここでは検査中の記録だけを用意する

// 借用引数の検査で使う一時スロットを取る。呼び出し元の
// 本体検査の開始時に current_fn->tc_temp_next が初期化されており、
// 終了時に使った分だけ stack_size が伸ばされる
int tc_temp_slot() {
    int off = current_fn->tc_temp_next;
    current_fn->tc_temp_next = layout_next_frame_offset(current_fn->tc_temp_next);
    return off;
}

Capture* find_current_capture(int offset) {
    for (Capture* c = current_captures; c; c = c->next) {
        if (c->env_offset == offset) {
            return c;
        }
    }
    return NULL;
}

// ポインタや rw 引数が参照する場所では従来の箱の付け替えを維持する。
// 本体の検査終了時点で Drop の候補を fn へ控える（定義は後段。
//スロット型表と定義一覧が生きている間に呼ぶこと）
static void snapshot_drop_candidates(Function* fn);
static void collect_inline_locals(Function* fn);

// ---- Dict の一時キー射影 ----
// `d[(a, b)]` のように、添え字のキーがその場で作られる新鮮な構築の
// とき、キー実体をヒープに作らずに探査する。実体はフレーム上の一時
// スロット領域に作り（ビュー構築。codegen の gen_construct が
// view_off の印を見て calloc の代わりにそこへ書く）、Dict の
// __probe_view__（探査だけ・工場なし・挿入なし）へ渡す。ヒット
// すれば実体化は丸ごと省ける。ミスしたら、フィールド値を退避した
// スロットから通常の構築を実体化し、通常の __getitem__ /
// __probe_update__ へフォールバックするため、工場の呼び出し回数・
// 挿入順・格納されるキー実体は従来と完全に一致する。
// ビューは探査の中で __hash__ / __eq__ から読まれるだけだが、その
// 2つ（と __init__）が実体をどこかへ保存したり書き換えたりする
// 形だと、フレーム上の実体が逃げて壊れる。そのため適用は、
// コンパイラがメソッド本体の AST から純粋さを構造的に確認できる
// クラスに限る:
//   - フィールドは全て int
//   - __init__ は「self.<フィールド> = 引数か整数リテラル」だけ
//     （codegen の init_is_trivial と同じ判定。ビュー構築はその
//     代入文をフレーム上へ書き込む形になる）
//   - __hash__ は、局所変数への代入と return だけからなり、式は
//     フィールド読み・局所変数・整数リテラル・算術だけ
//   - __eq__ は、self.<フィールド> == o.<フィールド> の連言を
//     return するだけ
// 1つでも外れたら従来経路に落とす（迷ったら従来形）。
// 対象は読み取り（__getitem__）と複合代入（try_check_dict_opassign の経路）。
// キーが変数・フィールド・呼び出し結果などの「新鮮でない」式の
// 場合は対象外。射影した読み取りブロックは proj_key に元の構築を
// 控えてあり、書き戻し・矢印代入など `__getitem__`
// 呼び出しの形を必要とする箇所では dict_proj_undo で組み直す

static Node* dict_opassign_mcall(Node* recv, const char* name, int len, Node* args, Token* tok);

// 引数（オフセット指定）のフィールド読みか。self は引数0 =
// オフセット8、__eq__ の相手 o は引数1 = オフセット16
static bool proj_is_field_read(Node* n, int self_off) {
    return n->kind == ND_MEMBER && !n->func
        && n->left_child->kind == ND_LVAR && n->left_child->offset == self_off;
}

// __hash__ の本体に現れてよい式か（フィールド読み・局所変数・
// 整数リテラル・算術だけ。呼び出し・大域・代入・アドレス取り
// などは全て不可）
static bool proj_hash_expr(Node* n) {
    if (!n) {
        return false;
    }
    switch (n->kind) {
        case ND_NUM:
            return true;
        case ND_LVAR:
            // self そのものを値として使う形は不可（実体が逃げる）
            return n->offset != layout_param_offset(0);
        case ND_MEMBER:
            return proj_is_field_read(n, layout_param_offset(0));
        case ND_BINOP:
            switch (n->op.binop) {
                case OP_ADD: case OP_SUB: case OP_MUL:
                case OP_WADD: case OP_WSUB: case OP_WMUL:
                case OP_DIV: case OP_MOD: case OP_POW: case OP_CEILDIV:
                    return proj_hash_expr(n->left_child)
                        && proj_hash_expr(n->right_child);
                default:
                    return false;
            }
        case ND_POW:
            return proj_hash_expr(n->left_child)
                && proj_hash_expr(n->right_child);
        default:
            return false;
    }
}

static bool proj_hash_body(Function* fn) {
    if (!fn || fn->nparams != 1 || !fn->body) {
        return false;
    }
    for (Node* st = fn->body; st; st = st->next) {
        if (st->kind == ND_RETURN) {
            // return は最後の文だけに許す
            return st->next == NULL && proj_hash_expr(st->left_child);
        }
        if (st->kind != ND_ASSIGN) {
            return false;
        }
        Node* lhs = st->left_child;
        if (lhs->kind != ND_LVAR || lhs->offset == layout_param_offset(0)) {
            return false;
        }
        if (!proj_hash_expr(st->right_child)) {
            return false;
        }
    }
    return false;
}

// __eq__ の本体に現れてよい式か（self.<フィールド> ==
// o.<フィールド> の連言だけ）
static bool proj_eq_expr(Node* n) {
    if (n->kind != ND_BINOP) {
        return false;
    }
    if (n->op.binop == OP_AND) {
        return proj_eq_expr(n->left_child) && proj_eq_expr(n->right_child);
    }
    if (n->op.binop == OP_EQ) {
        return (proj_is_field_read(n->left_child, 8) && proj_is_field_read(n->right_child, 16))
            || (proj_is_field_read(n->left_child, 16) && proj_is_field_read(n->right_child, 8));
    }
    return false;
}

static bool proj_eq_body(Function* fn) {
    if (!fn || fn->nparams != 2 || !fn->body) {
        return false;
    }
    Node* st = fn->body;
    return st->kind == ND_RETURN && st->next == NULL && st->left_child && proj_eq_expr(st->left_child);
}

// (K, K) の比較に実際に解決される __eq__ を一意に決める。
// 決められなければ NULL（従来経路に落とす）
static Function* proj_find_eq(Class* klass) {
    Function* typed = NULL;
    Function* untyped = NULL;
    int n_untyped = 0;
    int n_other = 0;
    for (Function* fn = fn_index_bucket("__eq__", 6); fn; fn = fn->name_next) {
        if (fn->instance_of || fn->klass != klass || fn->len != 6 || memcmp(fn->name, "__eq__", 6)) {
            continue;
        }
        if (fn->nparams != 2) {
            continue;
        }
        if (fn->param_types[1] && type_equals(fn->param_types[1], klass->type)) {
            if (typed) {
                return NULL;
            }
            typed = fn;
        } else if (!fn->param_types[1]) {
            untyped = fn;
            n_untyped++;
        } else {
            n_other++;
        }
    }
    (void)untyped;
    (void)n_untyped;
    (void)n_other;
    return typed;
}

static Function* proj_find_hash(Class* klass) {
    Function* found = NULL;
    for (Function* fn = fn_index_bucket("__hash__", 8); fn; fn = fn->name_next) {
        if (fn->klass != klass || fn->len != 8 || memcmp(fn->name, "__hash__", 8)) {
            continue;
        }
        if (fn->nparams != 1) {
            continue;
        }
        if (found) {
            return NULL;
        }
        found = fn;
    }
    return found;
}

// codegen の init_is_trivial と同じ判定（ビュー構築はその代入文を
// フレーム上へ書き込むため、対象は完全に同じ形に限る）
static bool proj_init_trivial(Function* init, int nargs) {
    if (!init) {
        return false;
    }
    // 借用引数を持つ __init__ は対象外（codegen と同じ）
    for (int i = 0; i < init->nparams && i < MAX_PARAMS; i++) {
        if (init->param_borrow[i] != BORROW_NONE) {
            return false;
        }
    }
    for (Node* st = init->body; st; st = st->next) {
        if (st->kind != ND_ASSIGN) {
            return false;
        }
        Node* lhs = st->left_child;
        if (lhs->kind != ND_MEMBER || lhs->func) {
            return false;
        }
        Node* self = lhs->left_child;
        if (self->kind != ND_LVAR || self->offset != layout_param_offset(0)) {
            return false;
        }
        Node* rhs = st->right_child;
        if (rhs->kind == ND_NUM) {
            continue;
        }
        if (rhs->kind == ND_LVAR && rhs->offset % layout_word_bytes() == 0) {
            int p = layout_param_index(rhs->offset);
            if (1 <= p && p <= nargs) {
                continue;
            }
        }
        return false;
    }
    return true;
}

// キークラスが射影の条件を満たすか（満たさなければ従来経路）
static bool proj_key_class(Class* klass, Function* init, int nargs) {
    int nfields = 0;
    for (Field* f = klass->fields; f; f = f->next) {
        if (!f->type || f->type->kind != TY_INT) {
            return false;
        }
        nfields++;
    }
    if (nfields == 0) {
        return false;
    }
    if (!proj_init_trivial(init, nargs)) {
        return false;
    }
    Function* hash = proj_find_hash(klass);
    if (!hash || !proj_hash_body(hash)) {
        return false;
    }
    Function* eq = proj_find_eq(klass);
    if (!eq || !proj_eq_body(eq)) {
        return false;
    }
    return true;
}

// 添え字のキー式が「その場で作られる新鮮な構築」で、射影の条件を
// 満たすか。満たせばキークラスを、そうでなければ NULL を返す
static Class* proj_fresh_key(Node* key) {
    if (key->kind != ND_FUNCALL || !key->klass || !key->func) {
        return NULL;
    }
    if (key->lit_id > 0 || key->builtin || key->ctor_type_arg) {
        return NULL;
    }
    int nargs = 0;
    for (Node* a = key->args; a; a = a->next) {
        // フィールド値としてそのまま運ぶため、引数は int のものだけ
        if (!a->type || a->type->kind != TY_INT) {
            return NULL;
        }
        nargs++;
    }
    if (!proj_key_class(key->klass, key->func, nargs)) {
        return NULL;
    }
    return key->klass;
}

// 射影ブロック部品の一時スロットへの退避代入（束縛コピーはしない。
// 複合代入の退避と同じく、値の束縛ではなく場所の借用として運ぶ）
static Node* proj_slot_assign(int off, Node* value, Type* type, Token* tok) {
    Node* a = tc_slot_assign(off, value, type, tok);
    a->no_bind_copy = true;
    return a;
}

// フィールド退避スロットとビュー実体の置き場を確保する。ビューは
// フィールド数ぶんの連続スロットで、フィールド0のアドレス
// （rbp - view_off）が実体の先頭になるよう、最後に確保した
// （最大の）オフセットを view_off とする
static void proj_alloc_slots(Class* kklass, int nargs, int** f_offs_out, int* view_off_out) {
    int* f_offs = malloc(sizeof(int) * (nargs > 0 ? nargs : 1));
    for (int i = 0; i < nargs; i++) {
        f_offs[i] = tc_temp_slot();
    }
    int view_off = 0;
    for (Field* f = kklass->fields; f; f = f->next) {
        view_off = tc_temp_slot();
    }
    *f_offs_out = f_offs;
    *view_off_out = view_off;
}

// キー構築の引数をフィールド退避スロットへ移す代入の連鎖を作る。
// 引数の部分木は移動するだけで再検査しない。連鎖は tail へ
// つなぎ、次の差し込み先を返す（引数が無ければ tail のまま）
static Node** proj_field_assigns(Node* key, int* f_offs, Token* tok, Node** tail) {
    int i = 0;
    for (Node* a = key->args; a; a = a->next, i++) {
        Node* as = proj_slot_assign(f_offs[i], a, &ty_int, tok);
        *tail = as;
        tail = &as->next;
    }
    return tail;
}

// フィールド退避スロットの読みを引数に並べた構築ノードを作る
// （呼び出し側が check_node で検査する）。view_off が 0 でなければ
// ビュー構築（フレーム上への構築）になる
static Node* proj_key_node(Node* key, int* f_offs, int nargs, int view_off, Token* tok) {
    Node* mat = create_node(ND_FUNCALL);
    mat->tok = tok;
    mat->name = key->name;
    mat->len = key->len;
    mat->view_off = view_off;
    Node* head = NULL;
    Node** tail = &head;
    for (int i = 0; i < nargs; i++) {
        Node* s = tc_slot_node(f_offs[i], &ty_int, tok);
        *tail = s;
        tail = &s->next;
    }
    mat->args = head;
    return mat;
}

// e >= 0 の条件（比較は <= へ正規化される流儀に合わせ、0 <= e の
// 形で作る）
static Node* proj_hit_cond(int e_off, Token* tok) {
    Node* zero = create_number_node(0);
    zero->type = &ty_int;
    zero->tok = tok;
    Node* c = create_node(ND_BINOP);
    c->tok = tok;
    c->op.binop = OP_LE;
    c->left_child = zero;
    c->right_child = tc_slot_node(e_off, &ty_int, tok);
    c->type = bool_type();
    return c;
}

// e < 0 の条件（ミス側の分岐用）
static Node* proj_miss_cond(int e_off, Token* tok) {
    Node* zero = create_number_node(0);
    zero->type = &ty_int;
    zero->tok = tok;
    Node* c = create_node(ND_BINOP);
    c->tok = tok;
    c->op.binop = OP_LT;
    c->left_child = tc_slot_node(e_off, &ty_int, tok);
    c->right_child = zero;
    c->type = bool_type();
    return c;
}

static Node* proj_if(Node* cond, Node* then, Node* els, Token* tok) {
    Node* n = create_node(ND_IF);
    n->tok = tok;
    n->cond = cond;
    n->then = then;
    n->els = els;
    n->type = &ty_unknown;
    return n;
}

// 読み取りの射影本体。適用できなければ NULL（呼び出し側は通常の
// __getitem__ 書き換えを続ける）。node は検査済みの ND_INDEX で、
// 左辺が prelude の Dict、右辺がキー式という前提
static Type* try_check_dict_getitem_proj(Node* node, Type* lt) {
    Node* dict_expr = node->left_child;
    Node* key = node->right_child;
    Class* kklass = proj_fresh_key(key);
    if (!kklass) {
        return NULL;
    }
    Token* tok = node->tok;
    const char* get_name = dict_get_name(lt);
    int nargs = 0;
    for (Node* a = key->args; a; a = a->next) {
        nargs++;
    }
    int* f_offs;
    int view_off;
    proj_alloc_slots(kklass, nargs, &f_offs, &view_off);
    int d_off = tc_temp_slot();
    int e_off = tc_temp_slot();
    int r_off = tc_temp_slot();

    Node* assign_d = proj_slot_assign(d_off, dict_expr, lt, tok);
    Node** tail = proj_field_assigns(key, f_offs, tok, &assign_d->next);
    // e = d.__probe_view__(ビュー構築): 探査だけ。ヒットすれば
    // 要素番号、ミスなら -1
    Node* view = proj_key_node(key, f_offs, nargs, view_off, tok);
    Node* probe = dict_opassign_mcall(tc_slot_node(d_off, lt, tok),
            "__probe_view__", 14, view, tok);
    check_node(probe);
    Node* assign_e = proj_slot_assign(e_off, probe, &ty_int, tok);
    *tail = assign_e;
    tail = &assign_e->next;
    // ヒット: r = d.__entry__(e)。ミス: r = d.__getitem__(実体化
    // したキー)（工場・再探査・挿入は通常の __getitem__ が担う）
    Node* entry = dict_opassign_mcall(tc_slot_node(d_off, lt, tok),
            "__entry__", 9, tc_slot_node(e_off, &ty_int, tok), tok);
    Type* val_type = check_node(entry);
    Node* get = dict_opassign_mcall(tc_slot_node(d_off, lt, tok),
            get_name, (int)strlen(get_name), proj_key_node(key, f_offs, nargs, 0, tok), tok);
    check_node(get);
    Node* then_a = proj_slot_assign(r_off, entry, val_type, tok);
    Node* else_a = proj_slot_assign(r_off, get, val_type, tok);
    Node* ifn = proj_if(proj_hit_cond(e_off, tok), then_a, else_a, tok);
    *tail = ifn;
    tail = &ifn->next;
    *tail = tc_slot_node(r_off, val_type, tok);
    // ブロックへ置き換える。元の構築シェル（引数は退避へ移し済み）
    // は、dict_proj_undo 用に proj_key へ控える
    key->args = NULL;
    Node* block = create_node(ND_BLOCK);
    block->tok = tok;
    block->type = val_type;
    block->owned_result_block = val_type->kind == TY_ARRAY || val_type->kind == TY_TUPLE
        || type_is_owned_class(val_type);
    block->body = assign_d;
    block->proj_key = key;
    Node* saved_next = node->next;
    *node = *block;
    node->next = saved_next;
    free(f_offs);
    return val_type;
}

// 射影した読み取りブロックを、通常の __getitem__ 呼び出しへ
// 組み直す（書き戻し・矢印代入・値として先に検査された
// 複合代入が、呼び出しの形を必要とする場合）。部品は全て検査済み
// なので再検査せず、手で型を確定させる（check_pos_index と同じ
// 方針）。組み直せなければ NULL
static Node* dict_proj_undo(Node* block) {
    if (!block || block->kind != ND_BLOCK || !block->proj_key) {
        return NULL;
    }
    Node* key = block->proj_key;
    Node* assign_d = block->body;
    if (!assign_d || assign_d->kind != ND_ASSIGN) {
        return NULL;
    }
    Node* dict_expr = assign_d->right_child;
    Type* dict_type = dict_expr->type;
    Class* dklass = dict_type ? class_of(dict_type) : NULL;
    const char* get_name = dict_get_name(dict_type);
    int get_len = (int)strlen(get_name);
    Function* get = dklass ? find_callable_arity(dklass, (char*)get_name, get_len, 2) : NULL;
    if (!get) {
        return NULL;
    }
    // フィールド退避代入から引数の部分木を取り戻す
    int nargs = key->func ? key->func->nparams - 1 : 0;
    Node* a = assign_d->next;
    Node* args = NULL;
    Node** tail = &args;
    for (int i = 0; i < nargs && a; i++) {
        Node* arg = a->right_child;
        arg->next = NULL;
        *tail = arg;
        tail = &arg->next;
        a = a->next;
    }
    key->args = args;
    Node* call = create_node(ND_MCALL);
    call->tok = block->tok;
    call->name = (char*)get_name;
    call->len = get_len;
    call->klass = dklass;
    call->func = get;
    call->left_child = dict_expr;
    call->args = key;
    call->type = block->type;
    return call;
}

// ---- Dict への複合代入の高速経路 ----
// `d[k]++` や `d[k] op= v` は、脱糖すると __getitem__ と __setitem__
// の2回の探査になる。対象が prelude の Dict で、右辺が対象の Dict に
// 触れられない単純な式のときだけ、書き戻し形と同じ ND_BLOCK 式へ
// 書き換える:
//   { base退避; key退避; e = d.__probe_update__(key);
//     r = d.__entry__(e) op v; d.__set_entry__(e, r); r }
// __probe_update__ は __getitem__ と同じ探査・工場の意味論で要素番号
// を返すため、探査は1回で済み、工場の呼び出し回数・挿入順・格納値
// は従来と一致する。要素番号は挿入位置が動かないため、右辺の評価を
// またいで保持できるが、右辺が同じ Dict を書き換えると従来の
// 「読み→右辺→書き」の観測順とずれる可能性があるため、呼び出し・
// 代入・append・矢印・連鎖比較・入力を含む右辺と、対象 Dict の根の
// 変数を参照する右辺は従来形に落とす（迷ったら従来形）
// 式の値は新しい値になる。従来形の値は __setitem__（戻り値なし）の
// 残り値で、配列・変数への複合代入（新しい値）とは揃っていなかった
// ため、高速経路では言語の他の複合代入に合わせる

// 式の根の変数（添え字・フィールドを辿った先）。変数でなければ NULL
static Node* dict_opassign_root(Node* e) {
    while (e && (e->kind == ND_INDEX || e->kind == ND_MEMBER)) {
        e = e->left_child;
    }
    if (e && (e->kind == ND_LVAR || e->kind == ND_GVAR || e->kind == ND_CAPVAR)) {
        return e;
    }
    return NULL;
}

// 文字列リテラルの形か（`str(文字コードの配列リテラル)` という
// 呼び出しとして運ばれる。評価で利用者のコードは走らない）
static bool dict_opassign_is_str_lit(Node* n) {
    if (n->kind != ND_FUNCALL || n->len != 3 || memcmp(n->name, "str", 3)) {
        return false;
    }
    Node* arg = n->args;
    if (!arg || arg->next || arg->kind != ND_ARRAY) {
        return false;
    }
    for (Node* e = arg->args; e; e = e->next) {
        if (e->kind != ND_NUM) {
            return false;
        }
    }
    return true;
}

static bool dict_opassign_rhs_simple(Node* n, Node* root) {
    if (!n) {
        return true;
    }
    switch (n->kind) {
        case ND_FUNCALL:
            // 文字列リテラルだけは呼び出しの形でも純粋（上記）
            if (dict_opassign_is_str_lit(n)) {
                break;
            }
            return false;
        case ND_MCALL:
        case ND_VCALL:
        case ND_LAMBDA:
        case ND_ASSIGN:
        case ND_OPASSIGN:
        case ND_APPEND:
        case ND_INPUT:
        case ND_MULTIASSIGN:
        case ND_ARROW_L:
        case ND_ARROW_R:
        case ND_CHAIN:
            return false;
        case ND_LVAR:
        case ND_CAPVAR:
            if (root && root->kind == n->kind && root->offset == n->offset) {
                return false;
            }
            break;
        case ND_GVAR:
            if (root && root->kind == ND_GVAR && root->len == n->len
                    && !memcmp(root->name, n->name, n->len)) {
                return false;
            }
            break;
        default:
            break;
    }
    return dict_opassign_rhs_simple(n->left_child, root)
        && dict_opassign_rhs_simple(n->right_child, root)
        && dict_opassign_rhs_simple(n->cond, root)
        && dict_opassign_rhs_simple(n->then, root)
        && dict_opassign_rhs_simple(n->els, root)
        && dict_opassign_rhs_simple(n->init, root)
        && dict_opassign_rhs_simple(n->inc, root)
        && dict_opassign_rhs_simple(n->body, root)
        && dict_opassign_rhs_simple(n->args, root)
        && dict_opassign_rhs_simple(n->next, root);
}

static Node* dict_opassign_mcall(Node* recv, const char* name, int len, Node* args, Token* tok) {
    Node* c = create_node(ND_MCALL);
    c->tok = tok;
    c->name = (char*)name;
    c->len = len;
    c->left_child = recv;
    c->args = args;
    return c;
}

// ---- Dict の読み取りと書き込み先 ----
// 読み取り d[k] はキーを登録しない。書き込み先として使うときだけ、
// d[k] を格納実体 d.vs[__probe_update__(k)] に差し替えて登録する。
// 値が参照クラス（を含むタプル・値クラス）の場合は、読んだ実体が
// そのまま書き換えられ得るため、d[k] 自体を登録する __get_or_insert__ にする

static bool dict_value_by_ref(Type* t, int depth) {
    if (!t || depth > 4) {
        return false;
    }
    if (t->kind == TY_TUPLE) {
        for (int i = 0; i < t->count; i++) {
            if (dict_value_by_ref(t->elems[i], depth + 1)) {
                return true;
            }
        }
        return false;
    }
    if (t->kind != TY_CLASS || !t->klass || is_str_type(t)) {
        return false;
    }
    Class* origin = t->klass->origin ? t->klass->origin : t->klass;
    if ((origin->len == 4 && !memcmp(origin->name, "bool", 4)) || origin->is_enum) {
        return false;
    }
    if (type_is_value_class(t)) {
        for (Field* f = t->klass->fields; f; f = f->next) {
            if (dict_value_by_ref(f->type, depth + 1)) {
                return true;
            }
        }
        return false;
    }
    return true;
}

// 辞書型 dt の d[k] が展開される読み取りメソッド
static const char* dict_get_name(Type* dt) {
    Type* v = dt && dt->kind == TY_CLASS && dt->targ_count == 2 ? dt->targs[1] : NULL;
    return dict_value_by_ref(v, 0) ? "__get_or_insert__" : "__getitem__";
}

// 検査済みの Dict の d[k] 呼び出し（__getitem__ / __at__）かどうか
static bool is_dict_get(Node* n) {
    return n && n->kind == ND_MCALL && n->func && is_dict_class(n->klass)
        && ((n->len == 11 && !memcmp(n->name, "__getitem__", 11))
            || (n->len == 17 && !memcmp(n->name, "__get_or_insert__", 17)));
}

static bool method_writes_self(Function* fn, int depth);

static bool node_is_self(Node* n) {
    return n && n->kind == ND_LVAR && n->offset == layout_param_offset(0);
}

static bool rooted_at_self(Node* n) {
    while (n && (n->kind == ND_INDEX || n->kind == ND_MEMBER || n->kind == ND_TINDEX)) {
        n = n->left_child;
    }
    return node_is_self(n);
}

// 値クラスのメソッド本体が self を書き換え得るか。書き換え得ないと
// 構文から言えないときは true（書き込みとして登録する側に倒す）
static bool tree_writes_self(Node* n, int depth) {
    for (; n; n = n->next) {
        switch (n->kind) {
            case ND_ASSIGN:
            case ND_OPASSIGN:
            case ND_APPEND:
            case ND_ARROW_L:
            case ND_ARROW_R:
                if (rooted_at_self(n->left_child) || rooted_at_self(n->right_child)) {
                    return true;
                }
                break;
            case ND_MULTIASSIGN:
                return true;
            case ND_MCALL:
                if (rooted_at_self(n->left_child)
                        && (!n->func || method_writes_self(n->func, depth + 1))) {
                    return true;
                }
                break;
            default:
                break;
        }
        for (Node* a = n->args; a; a = a->next) {
            if (node_is_self(a)) {
                return true;
            }
        }
        if (tree_writes_self(n->left_child, depth) || tree_writes_self(n->right_child, depth)
                || tree_writes_self(n->cond, depth) || tree_writes_self(n->then, depth)
                || tree_writes_self(n->els, depth) || tree_writes_self(n->init, depth)
                || tree_writes_self(n->inc, depth) || tree_writes_self(n->body, depth)
                || tree_writes_self(n->args, depth)) {
            return true;
        }
    }
    return false;
}

static bool method_writes_self(Function* fn, int depth) {
    if (fn->param_borrow[0] == BORROW_RO) {
        return false;
    }
    return depth > 4 || tree_writes_self(fn->body, depth);
}

// 検査済みの呼び出し call が、型 recv のレシーバを書き換え得るか。
// 配列は非破壊メソッドに `ro self` が付いている
static bool call_writes_receiver(Node* call, Type* recv) {
    if (call->kind == ND_APPEND) {
        return true;
    }
    if (call->kind != ND_MCALL || !call->func || !recv) {
        return false;
    }
    if (call->len == 11 && !memcmp(call->name, "__setitem__", 11)) {
        return true;
    }
    if (recv->kind == TY_ARRAY) {
        return call->func->param_borrow[0] != BORROW_RO;
    }
    return type_is_value_class(recv) && method_writes_self(call->func, 0);
}

// Dict の d[k] 呼び出し n を、キーを登録して格納実体を指す式
//   { d退避; k退避; e = d.__probe_update__(k); d.vs[e] }
// へ置き換える。コピーを挟まないので、添え字やフィールドへの
// 書き込みが辞書へ届く
static void dict_make_place(Node* n) {
    Node* dict_expr = n->left_child;
    Node* key_expr = n->args;
    Class* dklass = n->klass;
    Type* dict_type = dict_expr->type;
    Type* key_type = key_expr->type;
    Token* tok = n->tok;
    Field* vs_field = NULL;
    for (Field* f = dklass->fields; f; f = f->next) {
        if (f->len == 2 && !memcmp(f->name, "vs", 2)) {
            vs_field = f;
            break;
        }
    }
    if (!vs_field || !dict_type || !key_type) {
        return;
    }
    Type* val_type = dict_type->targs[1];
    int d_off = tc_temp_slot();
    int k_off = tc_temp_slot();
    int e_off = tc_temp_slot();
    Node* assign_d = tc_slot_assign(d_off, dict_expr, dict_type, tok);
    assign_d->no_bind_copy = true;
    Node* assign_k = tc_slot_assign(k_off, bind_copy(key_expr, key_type), key_type, tok);
    Node* probe = dict_opassign_mcall(tc_slot_node(d_off, dict_type, tok),
            "__probe_update__", 16, tc_slot_node(k_off, key_type, tok), tok);
    check_node(probe);
    Node* assign_e = tc_slot_assign(e_off, probe, &ty_int, tok);
    Node* member = create_node(ND_MEMBER);
    member->tok = tok;
    member->left_child = tc_slot_node(d_off, dict_type, tok);
    member->name = vs_field->name;
    member->len = vs_field->len;
    member->klass = dklass;
    member->offset = vs_field->offset;
    member->type = vs_field->type;
    Node* place = create_node(ND_INDEX);
    place->tok = tok;
    place->left_child = member;
    place->right_child = tc_slot_node(e_off, &ty_int, tok);
    place->type = val_type;
    Node* block = create_node(ND_BLOCK);
    block->tok = tok;
    block->type = val_type;
    block->owned_result_block = is_str_type(val_type);
    assign_d->next = assign_k;
    assign_k->next = assign_e;
    assign_e->next = place;
    block->body = assign_d;
    if (key_type->kind == TY_ARRAY || type_is_owned_class(key_type)) {
        DropVar* dv = calloc(1, sizeof(DropVar));
        dv->offset = k_off;
        dv->type = key_type;
        block->scope_drops = dv;
    }
    Node* saved_next = n->next;
    *n = *block;
    n->next = saved_next;
}

// 書き込み先の式 n を根へ辿り、途中の Dict の d[k] を登録する形にする
static void dict_mark_write(Node* n) {
    while (n) {
        if (n->kind == ND_BLOCK && n->proj_key) {
            Node* undo = dict_proj_undo(n);
            if (!undo) {
                return;
            }
            Node* saved_next = n->next;
            *n = *undo;
            n->next = saved_next;
        }
        if (is_dict_get(n)) {
            // __get_or_insert__ はすでに登録して実体を返す
            if (n->len == 11) {
                dict_make_place(n);
            }
            return;
        }
        if (n->kind == ND_INDEX || n->kind == ND_TINDEX
                || (n->kind == ND_MEMBER && !n->func)) {
            n = n->left_child;
        } else if (n->kind == ND_ASSIGN && n->no_bind_copy) {
            // 複合代入が退避したコンテナ式
            n = n->right_child;
        } else {
            return;
        }
    }
}

// 検査を終えた文 node が書き込む先に Dict の d[k] があれば登録させる
static void dict_register_writes(Node* node) {
    switch (node->kind) {
        case ND_ASSIGN:
            if (node->no_bind_copy) {
                return;
            }
            dict_mark_write(node->left_child);
            dict_mark_write(node->reresolve);
            break;
        case ND_APPEND:
            dict_mark_write(node->left_child);
            break;
        case ND_MCALL:
            // レシーバが d[k] そのものの呼び出しは、要素メソッドの経路が
            // 扱う。__setitem__ の受け手だけはここで扱う
            if (node->left_child && call_writes_receiver(node, node->left_child->type)
                    && (!is_dict_get(node->left_child) || node->len == 11)) {
                dict_mark_write(node->left_child);
            }
            break;
        default:
            break;
    }
}

// ---- Dict getitem の read-through ----
// `d[k]` の読み取りは値セマンティクスで配列の深いコピーを返すため、
// `d[k][i]` や `d[k].len` のような純粋な読みでも要素ごとに配列全体の
// コピーが走る。Dict の格納値は Dict 経由でしか届かず、読み取りは
// 常に深いコピーを返すため、格納実体は Dict が一意に所有し、誰も
// 別名を持たない。そこで、getitem の結果を
// 直接消費する読みが次の2形だけのとき、コピーを作らず格納実体
// `d.vs[e]` から直接読む形へ融合する:
//   - `.len` 読み（値は逃げないため要素型は問わない）
//   - 単一要素読み `d[k][i]`（添え字式が干渉フリーのときだけ。
//     要素型が配列・タプルなら格納実体への別名になり値セマンティクスが
//     壊れるため従来形へ落とす）
// 融合形は複合代入の融合と同じ ND_BLOCK 式:
//   { d退避; k退避; e = d.__probe_read__(k); 読み }
// __probe_read__ はキーを登録しない（無ければ既定値を置いた未使用の
// 枠の番号を返す）。キー式と辞書式の評価は退避が唯一の評価で、順序も従来
// （辞書式→キー式→探査）と同じ。要素読みの範囲チェックは格納実体
// の現在の長さに対して通常の添え字コード生成が行う（干渉フリーの
// 添え字なら従来のスナップショットと長さは一致するが、チェック
// 自体は省略しない）。
// 一般的な「借用 getitem」は作らない。反復（`x@d[k]`）はループ
// 本体が Dict を変更できるためライブビューと等価でなく、対象外
// （従来のスナップショットのまま）。束縛位置も値セマンティクスで
// コピーが意味そのものなので対象外。
// 環境変数 SPELL_DISABLE_DICT_READ_FUSION で融合を止められる

static bool dict_read_fusion_disabled(void) {
    static int cached = -1;
    if (cached < 0) {
        cached = getenv("SPELL_DISABLE_DICT_READ_FUSION") ? 1 : 0;
    }
    return cached == 1;
}

// 格納対象（代入の左辺・`&` の対象）として添え字を検査している間は
// 融合しない。格納対象はブロック式では置き換えられず、従来形では
// 一時コピーへの格納（結果として失われる）や一時コピーのアドレス
// という既存の振る舞いがあるため、そのまま保つ
static int tc_read_fusion_suppress = 0;

// getitem の結果を直接消費する読み（consumer）の基底を、格納実体
// への place（d.vs[e]）へ差し替えた融合ブロックを node へ書き込む。
// consumer は検査済みで、その left_child が getitem 呼び出しに
// なっていること。組み立てられなければ false（node は無変更）
static bool dict_read_fuse_into(Node* node, Node* getitem, Type* val_type,
        Node* consumer) {
    Node* dict_expr = getitem->left_child;
    if (place_borrow_kind(dict_expr) == BORROW_RO) {
        return false;
    }
    Node* key_expr = getitem->args;
    Class* dklass = getitem->klass;
    Type* dict_type = dict_expr->type;
    Type* key_type = key_expr->type;
    Token* tok = node->tok;
    Field* vs_field = NULL;
    for (Field* f = dklass->fields; f; f = f->next) {
        if (f->len == 2 && !memcmp(f->name, "vs", 2)) {
            vs_field = f;
            break;
        }
    }
    if (!vs_field) {
        return false;
    }
    int d_off = tc_temp_slot();
    int k_off = tc_temp_slot();
    int e_off = tc_temp_slot();
    Node* assign_d = tc_slot_assign(d_off, dict_expr, dict_type, tok);
    assign_d->no_bind_copy = true;
    Node* assign_k = tc_slot_assign(k_off, bind_copy(key_expr, key_type), key_type, tok);
    // e = d.__probe_read__(k): キーを登録せずに、読める要素番号を得る
    Node* probe = dict_opassign_mcall(tc_slot_node(d_off, dict_type, tok),
            "__probe_read__", 14, tc_slot_node(k_off, key_type, tok), tok);
    check_node(probe);
    Node* assign_e = tc_slot_assign(e_off, probe, &ty_int, tok);
    // 対象場所 d.vs[e]（解決は生成コード側。e は探査が保証する
    // 有効な要素番号）
    Node* member = create_node(ND_MEMBER);
    member->tok = tok;
    member->left_child = tc_slot_node(d_off, dict_type, tok);
    member->name = vs_field->name;
    member->len = vs_field->len;
    member->klass = dklass;
    member->offset = vs_field->offset;
    member->type = vs_field->type;
    Node* place = create_node(ND_INDEX);
    place->tok = tok;
    place->left_child = member;
    place->right_child = tc_slot_node(e_off, &ty_int, tok);
    place->type = val_type;
    consumer->left_child = place;
    consumer->next = NULL;
    Node* block = create_node(ND_BLOCK);
    block->tok = tok;
    block->type = consumer->type;
    block->dict_read_index = consumer->kind == ND_INDEX;
    assign_d->next = assign_k;
    assign_k->next = assign_e;
    assign_e->next = consumer;
    block->body = assign_d;
    if (key_type && (key_type->kind == TY_ARRAY || is_str_type(key_type))) {
        DropVar* dv = calloc(1, sizeof(DropVar));
        dv->offset = k_off;
        dv->type = key_type;
        block->scope_drops = dv;
    }
    Node* saved_next = node->next;
    *node = *block;
    node->next = saved_next;
    return true;
}

// node の left_child が prelude Dict の __getitem__ 呼び出し
// （検査済み）かどうか
static bool dict_read_getitem_base(Node* node) {
    Node* base = node->left_child;
    return base && base->kind == ND_MCALL && base->func
        && base->len == 11 && !memcmp(base->name, "__getitem__", 11)
        && is_dict_class(base->klass);
}

// 高速経路の本体。適用できなければ NULL を返す（呼び出し側は従来の
// 検査を続ける）。node は脱糖済みの ND_ASSIGN で、複合代入の退避が
// lhs0（ND_INDEX）の子へ退避代入を差し込み済み、という前提
static Type* try_check_dict_opassign(Node* node, Node* lhs0) {
    Node* base_assign = lhs0->left_child;
    Node* idx_assign = lhs0->right_child;
    Node* dict_expr = base_assign->right_child;
    Type* dict_type = dict_expr->type;
    if (!dict_type || dict_type->kind != TY_CLASS || !is_dict_class(class_of(dict_type))) {
        return NULL;
    }
    // 入れ子の Dict（`d[k][j] op= v`）は対象外。コンテナが Dict の
    // __getitem__ の結果なら従来形に任せる（書き戻し経路の領分）。
    // 一時キー射影のブロックも同じ理由で対象外
    if (is_dict_get(dict_expr)) {
        return NULL;
    }
    if (dict_expr->kind == ND_BLOCK && dict_expr->proj_key) {
        return NULL;
    }
    Node* binop = node->right_child;
    Node* root = dict_opassign_root(dict_expr);
    if (!dict_opassign_rhs_simple(binop->right_child, root)) {
        return NULL;
    }
    Type* key_type = idx_assign->right_child->type;
    Token* tok = node->tok;
    int base_off = node->offset;
    int idx_off = layout_next_frame_offset(base_off);
    // 一時キーの射影: キーがその場で作られる新鮮な構築
    // なら、まずビューで探査する。ヒットすればそのまま要素番号を
    // 使う。ミスしたら実体化して __probe_update__ で取り直す
    // （工場・再探査・挿入はそちらが担う）ため、後段の演算と
    // 書き戻しは通常の高速経路と共通になる
    {
        Node* key = idx_assign->right_child;
        Class* kklass = proj_fresh_key(key);
        if (kklass) {
            int nargs = 0;
            for (Node* a = key->args; a; a = a->next) {
                nargs++;
            }
            int* f_offs;
            int view_off;
            proj_alloc_slots(kklass, nargs, &f_offs, &view_off);
            int e_off = tc_temp_slot();
            int r_off = tc_temp_slot();
            int k_off = tc_temp_slot();
            Node** ftail = proj_field_assigns(key, f_offs, tok, &base_assign->next);
            // e = d.__probe_view__(ビュー構築)
            Node* view = proj_key_node(key, f_offs, nargs, view_off, tok);
            Node* probe = dict_opassign_mcall(tc_slot_node(base_off, dict_type, tok),
                    "__probe_view__", 14, view, tok);
            check_node(probe);
            Node* e_assign = proj_slot_assign(e_off, probe, &ty_int, tok);
            // ミス側: k = 実体化したキー; e = d.__probe_update__(k)
            Node* mat = proj_key_node(key, f_offs, nargs, 0, tok);
            check_node(mat);
            Node* k_assign = proj_slot_assign(k_off, mat, key_type, tok);
            Node* probe2 = dict_opassign_mcall(tc_slot_node(base_off, dict_type, tok),
                    "__probe_update__", 16, tc_slot_node(k_off, key_type, tok), tok);
            check_node(probe2);
            Node* e2_assign = proj_slot_assign(e_off, probe2, &ty_int, tok);
            k_assign->next = e2_assign;
            Node* miss_block = create_node(ND_BLOCK);
            miss_block->tok = tok;
            miss_block->type = &ty_unknown;
            miss_block->body = k_assign;
            Node* ifn = proj_if(proj_miss_cond(e_off, tok), miss_block, NULL, tok);
            // 共通の後段（通常の高速経路と同じ）
            Node* entry = dict_opassign_mcall(tc_slot_node(base_off, dict_type, tok),
                    "__entry__", 9, tc_slot_node(e_off, &ty_int, tok), tok);
            binop->left_child = entry;
            Type* val_type = check_node(binop);
            Node* r_assign = tc_slot_assign(r_off, binop, val_type, tok);
            Node* e_read = tc_slot_node(e_off, &ty_int, tok);
            e_read->next = tc_slot_node(r_off, val_type, tok);
            Node* store = dict_opassign_mcall(tc_slot_node(base_off, dict_type, tok),
                    "__set_entry__", 13, e_read, tok);
            check_node(store);
            Node* result = tc_slot_node(r_off, val_type, tok);
            *ftail = e_assign;
            e_assign->next = ifn;
            ifn->next = r_assign;
            r_assign->next = store;
            store->next = result;
            Node* block = create_node(ND_BLOCK);
            block->tok = tok;
            block->type = val_type;
            block->owned_result_block = is_str_type(val_type);
            block->body = base_assign;
            Node* saved_next = node->next;
            *node = *block;
            node->next = saved_next;
            free(f_offs);
            return val_type;
        }
    }
    int e_off = tc_temp_slot();
    int r_off = tc_temp_slot();
    // e = d.__probe_update__(key): 探査1回（工場の意味論は __getitem__
    // と同じ）。dict と key は退避スロット読みで渡す
    Node* probe = dict_opassign_mcall(tc_slot_node(base_off, dict_type, tok),
            "__probe_update__", 16, tc_slot_node(idx_off, key_type, tok), tok);
    check_node(probe);
    Node* e_assign = tc_slot_assign(e_off, probe, &ty_int, tok);
    // 二項演算の左辺を d.__entry__(e) に差し替えて通常どおり検査する
    // （演算子の意味論・dunder 解決・inf の広げは従来と同一）
    Node* entry = dict_opassign_mcall(tc_slot_node(base_off, dict_type, tok),
            "__entry__", 9, tc_slot_node(e_off, &ty_int, tok), tok);
    binop->left_child = entry;
    Type* val_type = check_node(binop);
    Node* r_assign = tc_slot_assign(r_off, binop, val_type, tok);
    // d.__set_entry__(e, r)
    Node* e_read = tc_slot_node(e_off, &ty_int, tok);
    e_read->next = tc_slot_node(r_off, val_type, tok);
    Node* store = dict_opassign_mcall(tc_slot_node(base_off, dict_type, tok),
            "__set_entry__", 13, e_read, tok);
    check_node(store);
    // ブロックを組み立て、node 自身を置き換える（書き戻し形と同じ作法。
    // 結果スロットはブロックの値なのでドロップ対象にしない）
    Node* result = tc_slot_node(r_off, val_type, tok);
    base_assign->next = idx_assign;
    idx_assign->next = e_assign;
    e_assign->next = r_assign;
    r_assign->next = store;
    store->next = result;
    Node* block = create_node(ND_BLOCK);
    block->tok = tok;
    block->type = val_type;
    block->owned_result_block = is_str_type(val_type);
    block->body = base_assign;
    Node* saved_next = node->next;
    *node = *block;
    node->next = saved_next;
    return val_type;
}

// ---- 複合代入の格納先の再解決 ----
// 複合代入の退避形は対象の基底ポインタを右辺評価の前に退避するが、
// 右辺の中で対象の配列が伸長（再配置）・付け替えされると、退避した
// 基底は旧ブロックを指したままになり、更新が旧ブロックへ行って
// 黙って失われる。そこで格納は、右辺評価の後にその場所（変数
// スロット・メンバー・連鎖）を辿り直して現在の基底から行う
// （gen_append が引数評価後にスロットから現在のポインタを読み直す
// のと同じ考え方）。値の読み取りは従来どおり退避スロット経由で
// 右辺評価の前に行い、添え字も従来どおり1回だけ評価して退避する。
// 再解決に必要なのは「場所の辿り直し」だけなので、コンテナ式の
// 中の添え字も全部退避代入に包んでおき、辿り直しはスロット読み
// だけで組み立てる

// コンテナ式の背骨（添え字・メンバーの連鎖）を辿り、各段の添え字を
// 一時スロットへの退避代入に置き換える。背骨でない形（呼び出し・
// 安全添え字など）に当たったら、そこから先は辿らない
static void opassign_stash_spine(Node* e) {
    if (!e) {
        return;
    }
    if (e->kind == ND_INDEX) {
        opassign_stash_spine(e->left_child);
        Node* slot = create_node(ND_LVAR);
        slot->offset = tc_temp_slot();
        slot->tok = e->tok;
        Node* assign = create_node(ND_ASSIGN);
        assign->tok = e->tok;
        // 対象コンテナの退避は場所の借用で、値の束縛ではない
        assign->no_bind_copy = true;
        assign->left_child = slot;
        assign->right_child = e->right_child;
        e->right_child = assign;
    } else if (e->kind == ND_MEMBER) {
        opassign_stash_spine(e->left_child);
    }
}

// 検査済みの場所の式から、現在の値を辿り直して読む読み木を作る。
// 辿り直せない形（呼び出し結果・書き換え済みの段など）が背骨に
// あれば NULL を返す
static Node* opassign_reresolve_expr(Node* e) {
    if (!e) {
        return NULL;
    }
    switch (e->kind) {
        case ND_LVAR:
        case ND_CAPVAR: {
            Node* n = create_node(e->kind);
            n->offset = e->offset;
            n->tok = e->tok;
            n->type = e->type;
            return n;
        }
        case ND_GVAR: {
            Node* n = create_node(ND_GVAR);
            n->name = e->name;
            n->len = e->len;
            n->tok = e->tok;
            n->type = e->type;
            return n;
        }
        case ND_MEMBER: {
            Node* obj = opassign_reresolve_expr(e->left_child);
            if (!obj) {
                return NULL;
            }
            Node* n = create_node(ND_MEMBER);
            n->name = e->name;
            n->len = e->len;
            n->offset = e->offset;
            n->klass = e->klass;
            n->tok = e->tok;
            n->type = e->type;
            n->left_child = obj;
            return n;
        }
        case ND_INDEX: {
            // 添え字が退避代入に包まれた段だけ辿り直せる
            Node* ia = e->right_child;
            if (ia && ia->kind == ND_ASSIGN && ia->no_bind_copy
                    && ia->left_child && ia->left_child->kind == ND_LVAR) {
                Node* base = opassign_reresolve_expr(e->left_child);
                if (!base) {
                    return NULL;
                }
                Node* n = create_node(ND_INDEX);
                n->tok = e->tok;
                n->offset = e->offset;
                n->type = e->type;
                n->idx_trusted = e->idx_trusted;
                n->left_child = base;
                n->right_child = tc_slot_node(ia->left_child->offset,
                        ia->right_child->type, e->tok);
                return n;
            }
            // Pos 添え字の書き換え後の段: 右の子は Pos の成分取り出し
            // （__getitem__ 呼び出し）で、レシーバは Pos の退避代入か
            // 退避スロット読み。成分番号は定数なので、呼び出しごと
            // 複写して辿り直せる（レシーバの退避代入はスロット読みに
            // 置き換える。退避そのものは退避側の評価で済んでいる）
            Node* gi = e->right_child;
            if (gi && gi->kind == ND_MCALL && gi->func && gi->len == 11
                    && !memcmp(gi->name, "__getitem__", 11)
                    && gi->args && !gi->args->next && gi->args->kind == ND_NUM) {
                bool is_pos = gi->klass && pos_dim(gi->klass->type) > 0;
                Node* recv = gi->left_child;
                Node* recv_read = NULL;
                if (recv && recv->kind == ND_ASSIGN && recv->left_child
                        && recv->left_child->kind == ND_LVAR) {
                    recv_read = create_node(ND_LVAR);
                    recv_read->offset = recv->left_child->offset;
                    recv_read->tok = gi->tok;
                    recv_read->type = recv->left_child->type
                        ? recv->left_child->type : recv->type;
                } else if (recv && recv->kind == ND_LVAR) {
                    recv_read = create_node(ND_LVAR);
                    recv_read->offset = recv->offset;
                    recv_read->tok = gi->tok;
                    recv_read->type = recv->type;
                }
                if (is_pos && recv_read) {
                    Node* base = opassign_reresolve_expr(e->left_child);
                    if (!base) {
                        return NULL;
                    }
                    Node* call = create_node(ND_MCALL);
                    call->name = gi->name;
                    call->len = gi->len;
                    call->func = gi->func;
                    call->klass = gi->klass;
                    call->tok = gi->tok;
                    call->type = gi->type;
                    call->left_child = recv_read;
                    Node* num = create_number_node(gi->args->val);
                    num->tok = gi->args->tok;
                    num->type = &ty_int;
                    call->args = num;
                    Node* n = create_node(ND_INDEX);
                    n->tok = e->tok;
                    n->offset = e->offset;
                    n->type = e->type;
                    n->idx_trusted = e->idx_trusted;
                    n->left_child = base;
                    n->right_child = call;
                    return n;
                }
            }
            return NULL;
        }
        case ND_MCALL: {
            // Dict の要素読み（__getitem__ への書き換え済み）だけは
            // 格納時点でもう一度読み直せる。キーは退避済みで、Dict の
            // 読みはその時点の要素を返すため、右辺が要素の配列を
            // 伸長・付け替えしていても現在の配列が得られる。それ
            // 以外の呼び出し（利用者クラスの __getitem__ を含む）は
            // 再評価できないので対象外
            Node* arg = e->args;
            if (!e->func || !((e->len == 11 && !memcmp(e->name, "__getitem__", 11))
                        || is_dict_get(e))
                    || !is_dict_class(e->klass)
                    || !arg || arg->next || arg->kind != ND_ASSIGN
                    || !arg->no_bind_copy || !arg->left_child
                    || arg->left_child->kind != ND_LVAR) {
                return NULL;
            }
            Node* recv = opassign_reresolve_expr(e->left_child);
            if (!recv) {
                return NULL;
            }
            Node* n = create_node(ND_MCALL);
            n->name = e->name;
            n->len = e->len;
            n->func = e->func;
            n->klass = e->klass;
            n->tok = e->tok;
            n->type = e->type;
            n->left_child = recv;
            n->args = tc_slot_node(arg->left_child->offset,
                    arg->right_child->type, e->tok);
            return n;
        }
        default:
            return NULL;
    }
}

// 対象の基底の退避代入から、格納時点のコンテナ値を読む読み木を
// 作る。背骨を辿り直せなければ、退避スロットの値（右辺評価の前の
// 基底）をそのまま使う従来の形に落とす
static Node* opassign_reresolve_base(Node* base_assign) {
    Node* c = base_assign->right_child;
    Node* r = opassign_reresolve_expr(c);
    if (r) {
        return r;
    }
    return tc_slot_node(base_assign->left_child->offset, c->type, base_assign->tok);
}

// 添え字代入の右辺に期待する型。配列は要素型、クラスは __setitem__ の
// 値の引数の型（オーバーロードがあって1つに決まらなければ期待なし）
static Type* index_store_expected(Type* bt) {
    if (bt->kind == TY_ARRAY) {
        return bt->elem && bt->elem->kind != TY_UNKNOWN ? elem_value_type(bt->elem) : NULL;
    }
    if (bt->kind != TY_CLASS) {
        return NULL;
    }
    Class* klass = class_of(bt);
    Type* value = NULL;
    int found = 0;
    for (Function* fn = fn_index_bucket("__setitem__", 11); fn; fn = fn->name_next) {
        if (fn->klass == klass && fn->len == 11 && !memcmp(fn->name, "__setitem__", 11)
                && fn->nparams == 3) {
            value = fn->param_types[2];
            found++;
        }
    }
    return found == 1 ? value : NULL;
}

// フィールドへ代入する値の型を照合する。空配列などの未確定部分を
// フィールドの型で埋めた型を返す
static Type* check_field_store(Node* target, const Field* field, Type* rhs) {
    Type* type = field->type;
    if (rhs->kind != TY_UNKNOWN && !type_equals(type, rhs)) {
        error_node(target, "フィールド`%.*s`の型は`%s`ですが、`%s`が代入されています%s", field->len, field->name, type_text(type), type_text(rhs), defaulted_lambda_suffix_pair(type, rhs));
        return rhs;
    }
    check_callback_type(target, type, rhs);
    return adopt_type(type, rhs);
}

static Type* check_assign(Node* node);

// 呼び出し結果やリテラルの配列へ書いても消えるため、エラーにする
static void reject_temporary_store(Node* target) {
    Node* n = target;
    while (n->kind == ND_INDEX && !(current_fn && current_fn->from_prelude)) {
        n = n->left_child;
        bool temporary = n->kind == ND_FUNCALL || n->kind == ND_VCALL || n->kind == ND_ARRAY
            || n->kind == ND_NEWARRAY || (n->kind == ND_MCALL && !n->place_done);
        if (temporary && n->type && (n->type->kind == TY_ARRAY || is_str_type(n->type))) {
            error_node(target, "一時値には書き込めません（変数に入れてから書き換えてください）");
            return;
        }
    }
}

static Type* check_lowered_assign(Node* node) {
    Node* lhs = node->left_child;
    Node* rhs = node->right_child;
    bool opassign = rhs->kind == ND_BINOP && rhs->left_child == lhs;
    Lowering lw;
    place_init(&lw);
    Node* target = place_lower(lhs, PLACE_STORE, &lw);
    Node* probe = place_dup(target);
    Type* expected = NULL;
    if (probe->kind == ND_INDEX) {
        Type* bt = check_node(probe->left_child);
        expected = index_store_expected(bt);
    } else {
        expected = check_node(probe);
    }
    Node* store = create_node(ND_ASSIGN);
    store->tok = node->tok;
    store->anno = node->anno;
    store->input_minus = node->input_minus;
    store->left_child = target;
    if (opassign) {
        Node* operand = place_hoist(&lw, rhs->right_child, NULL, true);
        Node* value = create_node(ND_BINOP);
        *value = *rhs;
        value->next = NULL;
        value->left_child = place_dup(target);
        value->right_child = operand;
        store->right_child = value;
    } else {
        store->right_child = place_hoist(&lw, rhs, expected, true);
    }
    return place_finish(node, &lw, store);
}

static Type* check_assign(Node* node) {
    if (node->left_child->kind != ND_LVAR || node->from_opassign) {
        reject_unmarked_write(current_fn, node->left_child, node);
    }
    // 借用引数: 読み取り専用の引数を根に持つ場所への
    // 代入は、要素への代入・付け替えとも禁止する。右辺の検査より
    // 先に判定する（安全添え字と同じ理由）
    if (place_borrow_kind(node->left_child) == BORROW_RO) {
        Node* root = place_root(node->left_child);
        error_node(node, "読み取り専用の引数`%.*s`は書き換えられません", root->len, root->name);
    }
    // 安全添え字は読み取り専用。複合代入・入力対象・
    // 複数代入の対象も、脱糖や check_multiassign 経由でここへ来る。
    // 右辺の検査より先に判定する（複合代入では対象ノードが右辺と
    // 共有されており、先に検査すると書き換えられてしまうため）
    if (node->left_child->kind == ND_SAFEIDX) {
        error_node(node->left_child, "安全添え字には代入できません");
    }
    // スライスは読み取り専用。安全添え字と同じく、
    // 右辺の検査より先に判定する
    if (node->left_child->kind == ND_SLICE) {
        error_node(node->left_child, "スライスには代入できません");
    }
    // INF はリテラル。true / false と同じく代入できない
    if (node->left_child->kind == ND_INFLIT) {
        error_node(node->left_child, "`INF`には代入できません");
    }
    // INT_MAX / INT_MIN も組み込みの整数リテラル。代入できない
    if (node->left_child->kind == ND_NUM && node->left_child->name) {
        error_node(node->left_child, "`%.*s`には代入できません",
                node->left_child->len, node->left_child->name);
    }
    // タプルの要素は不変。複合代入では対象ノードが
    // 右辺の読みと共有され、先に読みが検査されると ND_TINDEX へ
    // 作り替わっているため、そちらの形もここで先に弾く
    if (node->left_child->kind == ND_TINDEX) {
        error_node(node->left_child, "タプルの要素は書き換えられません");
    }
    // クラスの添え字をまたぐ代入先は、右辺とキーを先に評価してから
    // 場所を取る形へ下ろす
    if ((node->left_child->kind == ND_INDEX || node->left_child->kind == ND_MEMBER)
            && place_needs_lowering(node->left_child, PLACE_STORE)) {
        return check_lowered_assign(node);
    }
    // 複合代入と ++/-- は脱糖で対象ノードが代入先と二項演算の被演算子に
    // 共有される（右辺の左の子と代入先が同一ノード）。対象が添え字・
    // フィールドだと、オブジェクト式と添え字が読み書きで2回評価され、
    // 副作用があると読み書きの対象がずれる。そこで対象の
    // 動的な部分を一時スロットへ1回だけ評価する代入に置き換え、読み
    // 取り側はスロット読みで組み直す。スロットは parse 時に
    // ND_OPASSIGN が node->offset から2つ確保してある
    Node* opassign_lhs0 = NULL;
    Node* opassign_read = NULL;
    {
        Node* lhs0 = node->left_child;
        // タプルの要素への複合代入: 要素は不変なので、
        // 巻き上げ（添え字を退避スロット読みへ作り替える処理）へ
        // 進む前に弾く。作り替えた後の読みは定数添え字でなくなる
        // ため、ここで判定しないと別のエラーメッセージになる
        if (lhs0->kind == ND_INDEX && node->right_child->kind == ND_BINOP
                && node->right_child->left_child == lhs0) {
            Node* base = lhs0->left_child;
            Type* bt = NULL;
            if (base->kind == ND_LVAR) {
                bt = tc_slot_type(layout_frame_slot_index(base->offset));
            } else if (base->kind == ND_GVAR) {
                bt = find_global_type(base);
            } else {
                bt = check_node(base);
            }
            if (bt && bt->kind == TY_TUPLE) {
                error_node(node, "タプルの要素は書き換えられません");
            }
        }
        if (node->right_child->kind == ND_BINOP && node->right_child->left_child == lhs0
                && (lhs0->kind == ND_INDEX || lhs0->kind == ND_MEMBER)) {
            opassign_lhs0 = lhs0;
            int base_off = node->offset;
            Node* base_slot = create_node(ND_LVAR);
            base_slot->offset = base_off;
            base_slot->tok = lhs0->tok;
            Node* base_assign = create_node(ND_ASSIGN);
            base_assign->tok = lhs0->tok;
            // 対象コンテナの退避は場所の借用で、値の束縛ではない。
            // コピーすると書き込みが複製側へ行ってしまう
            base_assign->no_bind_copy = true;
            base_assign->left_child = base_slot;
            base_assign->right_child = lhs0->left_child;
            // 格納先の再解決に備え、コンテナ式の中の添え字も全部
            // 退避代入に包んでおく（辿り直しはスロット読みだけで
            // 組み立てるため）
            opassign_stash_spine(base_assign->right_child);
            check_node(base_assign);
            Node* base_read = create_node(ND_LVAR);
            base_read->offset = base_off;
            base_read->tok = lhs0->tok;
            Node* read = create_node(lhs0->kind);
            read->tok = lhs0->tok;
            read->offset = lhs0->offset;
            read->left_child = base_read;
            lhs0->left_child = base_assign;
            Node* idx_assign = NULL;
            int idx_off = layout_next_frame_offset(base_off);
            if (lhs0->kind == ND_INDEX) {
                Node* idx_slot = create_node(ND_LVAR);
                idx_slot->offset = idx_off;
                idx_slot->tok = lhs0->tok;
                idx_assign = create_node(ND_ASSIGN);
                idx_assign->tok = lhs0->tok;
                idx_assign->no_bind_copy = true;
                idx_assign->left_child = idx_slot;
                idx_assign->right_child = lhs0->right_child;
                if (lhs0->right_child->kind == ND_INPUT) {
                    check_index_input(lhs0->right_child,
                        check_node(tc_slot_node(base_off, base_assign->right_child->type, lhs0->tok)));
                }
                check_node(idx_assign);
                Node* idx_read = create_node(ND_LVAR);
                idx_read->offset = idx_off;
                idx_read->tok = lhs0->tok;
                read->right_child = idx_read;
                lhs0->right_child = idx_assign;
            } else {
                read->name = lhs0->name;
                read->len = lhs0->len;
            }
            // 格納先の再解決用の読み木: 対象の場所を、退避済みの
            // 添え字スロット読みで辿り直す形。コード生成は右辺の
            // 評価後にこの木でアドレスを計算し直す。検査を通して
            // Pos 添え字の書き換えや型の確定も済ませておく
            {
                Node* rr = create_node(lhs0->kind);
                rr->tok = lhs0->tok;
                rr->offset = lhs0->offset;
                rr->left_child = opassign_reresolve_base(base_assign);
                if (lhs0->kind == ND_INDEX) {
                    rr->right_child = tc_slot_node(idx_off,
                            idx_assign->right_child->type, lhs0->tok);
                } else {
                    rr->name = lhs0->name;
                    rr->len = lhs0->len;
                }
                check_node(rr);
                node->reresolve = rr;
            }
            node->right_child->left_child = read;
            opassign_read = read;
            // 退避代入は対象のアドレス計算の中で走る形になった。
            // コード生成が評価順を保てるよう印を付ける
            node->opassign_hoisted = true;
        }
    }
    // Dict への複合代入の高速経路。実体化済みの添え字
    // 対象にだけ効く。適用できなければ従来の検査を続ける
    if (opassign_lhs0 && opassign_lhs0->kind == ND_INDEX) {
        Type* fast = try_check_dict_opassign(node, opassign_lhs0);
        if (fast) {
            return fast;
        }
    }
    // フィールドと添え字は、右辺の期待型を知るために対象側を先に
    // 検査する。ここで検査した式は下の分岐で検査し直さない
    Node* member_target = NULL;
    Type* index_base = NULL;
    Type* place_expected = NULL;
    if (node->left_child->kind == ND_MEMBER) {
        member_target = node->left_child;
        tc_read_fusion_suppress++;
        check_node(member_target);
        tc_read_fusion_suppress--;
        Field* field = member_field(member_target);
        place_expected = field ? field->type : NULL;
    } else if (node->left_child->kind == ND_INDEX) {
        index_base = check_node(node->left_child->left_child);
        check_index_input(node->left_child->right_child, index_base);
        place_expected = index_store_expected(index_base);
    }
    // 右辺への期待型: 注釈があれば注釈、なければ代入先の型
    if (node->anno) {
        expected_type = node->anno;
    } else if (node->left_child->kind == ND_LVAR) {
        expected_type = tc_slot_type(layout_frame_slot_index(node->left_child->offset));
    } else if (node->left_child->kind == ND_GVAR) {
        Type* gt = find_global_type(node->left_child);
        expected_type = gt->kind != TY_UNKNOWN ? gt : NULL;
    } else {
        expected_type = place_expected;
    }
    Type* rhs = check_node(node->right_child);
    expected_type = NULL;
    // 値を返さない呼び出しの結果は代入できない。
    // 括弧なしメソッドはメソッド値の取り出しと
    // 誤解されやすいため、専用の案内にする
    if (rhs && rhs->kind == TY_VOID) {
        if (node->right_child->kind == ND_MEMBER && node->right_child->func) {
            error_method_value(node->right_child, node->right_child->func,
                node->right_child->left_child
                    ? node->right_child->left_child->type : NULL);
        } else {
            error_node(node->right_child, "戻り値のない呼び出しは値として使えません");
        }
    }
    if (node->anno) {
        rhs = adopt_type(node->anno, rhs);
    }
    // 複合代入の読み取り値の実体化: 対象要素が配列型の場合、上の
    // 読み（read）は要素ブロックへのポインタ読みでしかなく、値の
    // 実体は二項演算の被呼び出し側が右辺の評価後にたどる。右辺が
    // 対象コンテナを付け替えると、追い出された旧コンテナのドロップ
    // が要素ブロックまで深く解放するため、たどる先が解放済みに
    // なる。通常の値位置の要素読みが ND_COPY で包まれるのと同様、
    // 読みを複製で包んで、右辺より前に値の実体を確保する（スカラー
    // 要素は読み自体が値の読みなので不要。クラス要素は参照読みで、
    // コンテナのドロップでは実体は解放されないので不要）
    if (opassign_read && node->right_child->left_child == opassign_read
            && opassign_read->type
            && (opassign_read->type->kind == TY_ARRAY || type_is_value_class(opassign_read->type))) {
        Node* copy = create_node(type_is_value_class(opassign_read->type) ? ND_VCOPY : ND_COPY);
        copy->transfer_kind = TRANSFER_INDEPENDENT_COPY;
        copy->left_child = opassign_read;
        copy->type = opassign_read->type;
        copy->tok = opassign_read->tok;
        node->right_child->left_child = copy;
    }
    Node* lhs = node->left_child;
    // inf 型への代入: 対象の型が inf で右辺が int なら、
    // 広げる変換で包む。対象の型は注釈・記録済みの型から引く
    // （添え字と捕捉変数は各分岐の中で扱う）
    {
        Type* target_hint = node->anno;
        if (!target_hint && lhs->kind == ND_LVAR) {
            target_hint = tc_slot_type(layout_frame_slot_index(lhs->offset));
        } else if (!target_hint && lhs->kind == ND_GVAR) {
            Type* gt = find_global_type(lhs);
            target_hint = gt->kind != TY_UNKNOWN ? gt : NULL;
        }
        if (is_inf_type(target_hint) && rhs->kind == TY_INT) {
            node->right_child = widen_to_inf(node->right_child);
            rhs = &ty_inf;
        }
    }
    // 一時キー射影で作った読み取りブロックが代入先
    // （右辺と共有される対象）のときは、通常の __getitem__ 呼び
    // 出しへ組み直す。対象ノードは右辺の被演算子と共有されている
    // ため、その場で中身を差し替えて両方へ反映させる
    if (lhs->kind == ND_BLOCK && lhs->proj_key) {
        Node* undo = dict_proj_undo(lhs);
        if (undo) {
            Node* saved_next = lhs->next;
            *lhs = *undo;
            lhs->next = saved_next;
        }
    }
    // func が設定されているのは、右辺の検査で添字が __getitem__ 呼び出しへ
    // 書き換え済みの場合だけ。メソッド解決に失敗した呼び出し（キャプチャ
    // 有効時にだけここへ到達する）は、引数の型も付いていないため対象外
    if (lhs->kind == ND_MCALL && lhs->func && node->right_child->kind == ND_BINOP && node->right_child->left_child == lhs) {
        Node* idx = malloc(sizeof(Node));
        memcpy(idx, lhs->args, sizeof(Node));
        idx->next = NULL;
        rewrite_to_setitem(node, lhs->klass, lhs->left_child, idx, lhs->args->type, rhs, node->right_child);
        return rhs;
    }
    if (lhs->kind == ND_LVAR) {
        Type* recorded = tc_slot_type(layout_frame_slot_index(lhs->offset));
        check_assign_type(lhs, node->anno, rhs);
        check_assign_type(lhs, recorded, rhs);
        if (!recorded && (node->anno || rhs->kind != TY_UNKNOWN)) {
            tc_set_slot_type(layout_frame_slot_index(lhs->offset), node->anno ? node->anno : rhs);
        }
        lhs->type = tc_slot_type(layout_frame_slot_index(lhs->offset));
    } else if (lhs->kind == ND_GVAR) {
        Type* recorded = find_global_type(lhs);
        check_assign_type(lhs, node->anno, rhs);
        check_assign_type(lhs, recorded, rhs);
        if (recorded->kind == TY_UNKNOWN) {
            record_global_type(lhs, node->anno ? node->anno : rhs);
        }
        lhs->type = find_global_type(lhs);
        if (lhs->type->kind == TY_UNKNOWN) {
            keep_place_tuple_box(lhs);
        }
    } else if (lhs->kind == ND_INDEX) {
        Type* bt = index_base ? index_base : check_node(lhs->left_child);
        if (bt->kind == TY_TUPLE) {
            // タプルの要素は不変
            error_node(node, "タプルの要素は書き換えられません");
        }
        if (bt->kind == TY_CLASS) {
            Type* it = check_node(lhs->right_child);
            it = widen_inf_key(bt, lhs->right_child, it);
            // ジェネリックなクラスでは実体化したクラスのメソッドを使う
            // （bt->klass はテンプレートで、引数型が型変数のままになる）
            Node* value = node->right_child;
            if (is_str_type(bt) && node->opassign_hoisted && value->kind == ND_MCALL
                    && value->left_child == opassign_read
                    && value->func && value->func->from_prelude && value->len == 10
                    && (!memcmp(value->name, "__char_add", 10) || !memcmp(value->name, "__char_sub", 10))) {
                // 文字演算は先頭のバイトを変える。退避済みの添え字で
                // 格納先を辿り直し、通常の文字列代入と同じ複製を行う。
                Node* target = node->reresolve;
                Node* store = create_node(ND_ASSIGN);
                store->tok = node->tok;
                rewrite_str_setitem(store, class_of(bt), target->left_child,
                        target->args, it, rhs, value, bt);
                lhs->left_child->next = lhs->right_child;
                lhs->right_child->next = store;
                node->kind = ND_BLOCK;
                node->body = lhs->left_child;
                node->left_child = node->right_child = node->reresolve = NULL;
                node->opassign_hoisted = false;
            } else if (node->kind == ND_ASSIGN && is_str_type(bt)) {
                // str への通常代入は値セマンティクスガード経由。
                //複合代入は巻き上げ済みの形でここへ
                // 来る（node は ND_OPASSIGN）が、str の複合代入は
                // 連結・繰り返しの先頭文字を変えられないため、
                // 従来の書き換えのままで観測可能な差は無い
                rewrite_str_setitem(node, class_of(bt), lhs->left_child, lhs->right_child, it, rhs, node->right_child, bt);
            } else {
                rewrite_to_setitem(node, class_of(bt), lhs->left_child, lhs->right_child, it, rhs, node->right_child);
            }
        } else {
            // 格納対象としての検査では read-through を融合しない
            // （格納先は一時コピーのまま保つ）
            tc_read_fusion_suppress++;
            Type* elem = check_node(lhs);
            tc_read_fusion_suppress--;
            reject_temporary_store(lhs);
            // inf 型の要素への int の代入は広げる
            if (is_inf_type(elem) && rhs->kind == TY_INT) {
                node->right_child = widen_to_inf(node->right_child);
                rhs = &ty_inf;
            }
            if (elem->kind != TY_UNKNOWN && rhs->kind != TY_UNKNOWN && !type_equals(elem, rhs)) {
                error_node(node, "配列の要素は`%s`ですが、`%s`が代入されています%s", type_text(elem), type_text(rhs), defaulted_lambda_suffix_pair(elem, rhs));
            }
        }
    } else if (lhs->kind == ND_CAPVAR) {
        Type* cap_type = check_node(lhs);
        // inf 型の捕捉変数への int の代入は広げる
        if (is_inf_type(cap_type) && rhs->kind == TY_INT) {
            node->right_child = widen_to_inf(node->right_child);
            rhs = &ty_inf;
        }
        if (cap_type->kind != TY_UNKNOWN && rhs->kind != TY_UNKNOWN && !type_equals(cap_type, rhs)) {
            error_node(lhs, "変数`%.*s`の型は`%s`ですが、`%s`が代入されています%s", lhs->len, lhs->name, type_text(cap_type), type_text(rhs), defaulted_lambda_suffix_pair(cap_type, rhs));
        }
        lhs->type = cap_type;
    } else if (member_field(lhs)) {
        Field* field = member_field(lhs);
        // inf 型のフィールドへの int の代入は広げる
        if (is_inf_type(field->type) && rhs->kind == TY_INT) {
            node->right_child = widen_to_inf(node->right_child);
            rhs = &ty_inf;
        }
        rhs = check_field_store(lhs, field, rhs);
    } else {
        // 格納対象としての検査では read-through を融合しない
        // （`d[k].len` への代入エラーも従来どおり
        // ND_LEN の判定で出す）
        if (lhs != member_target) {
            tc_read_fusion_suppress++;
            check_node(lhs);
            tc_read_fusion_suppress--;
        }
        if (lhs->kind == ND_LEN) {
            error_node(lhs, "`len`には代入できません");
        } else if (lhs->kind == ND_MEMBER && lhs->func) {
            error_node(lhs, "メソッド`%.*s`には代入できません", lhs->len, lhs->name);
        } else if (lhs->kind == ND_FUNCREF) {
            error_node(lhs, "関数`%.*s`には代入できません", lhs->len, lhs->name);
        } else if (lhs->kind == ND_MCALL || lhs->kind == ND_FUNCALL || lhs->kind == ND_VCALL) {
            error_node(lhs, "呼び出しの結果には代入できません");
        } else if (lhs->kind == ND_LAMBDA) {
            error_node(lhs, "ラムダには代入できません");
        } else if (lhs->kind == ND_BOOL) {
            error_node(lhs, "`%.*s`には代入できません", lhs->len, lhs->name);
        } else if (node->kind == ND_ASSIGN && lhs->kind != ND_GVAR && lhs->kind != ND_LVAR
                && lhs->kind != ND_CAPVAR && lhs->kind != ND_INDEX && lhs->kind != ND_MEMBER
                && !(lhs->kind == ND_UNARY && lhs->op.unop == OP_DEREF)) {
            error_node(lhs->tok ? lhs : node, "この式には代入できません。代入先は変数・フィールド・配列の要素でなければなりません");
        }
    }
    // 入力修飾子 `-`の読み取り代入は、対象の型が int の
    // ときだけ許す。型が分かっていて int でない場合はここで弾く
    // （対象が inf だと、上の広げ込みで読み取り代入が素通りし、
    // 展開先の `-= 1` も inf の演算として通ってしまうため）
    if (node->input_minus && lhs->type && lhs->type->kind != TY_INT
            && lhs->type->kind != TY_UNKNOWN) {
        error_node(lhs, "入力修飾子`-`は`int`の対象にだけ付けられますが、`%.*s`の型は`%s`です",
                lhs->len, lhs->name, type_text(lhs->type));
    }
    // 束縛コピー: 配列型の右辺は、束縛先と独立な複製を
    // 格納する。__setitem__ への書き換え（上の早期 return と、添え字
    // 分岐で node 自体が ND_MCALL に書き換わった場合）は対象外で、
    // 格納は被呼び出し側の引数コピーに任せる。内部の退避代入
    // （no_bind_copy）も対象外
    if (node->no_bind_copy && node->multi_bind && is_str_type(rhs)) {
        // ループ分解の葉も str は共有を1つ持つ
        node->no_bind_copy = false;
    }
    if (node->no_bind_copy && node->kind == ND_ASSIGN) {
        // 内部の場所退避・ループ葉など、所有を移さず格納場所を借りる代入
        node->transfer_kind = TRANSFER_BORROW;
    }
    if (node->kind == ND_ASSIGN && (lhs->kind == ND_INDEX || (lhs->kind == ND_UNARY && lhs->op.unop == OP_DEREF))
            && (!lhs->type || lhs->type->kind == TY_UNKNOWN)
            && type_unsafe_for_unknown(rhs)) {
        error_node(node->right_child, "インライン化対象タプルを含む型`%s`は型不明の格納先へ代入できません。格納先に型注釈を付けてください", type_text(rhs));
    }
    if (node->kind == ND_ASSIGN && tuple_inline_eligible(lhs->type)
            && !tuple_inline_eligible(rhs)) {
        keep_place_tuple_box(lhs);
    }
    if (node->kind == ND_ASSIGN && tuple_inline_eligible(rhs)) {
        bool lvar_inline = lhs->kind == ND_LVAR
            && (!local_is_param_offset(lhs->offset)
                || param_is_inline_tuple(current_fn, layout_param_index(lhs->offset)));
        bool gvar_inline = lhs->kind == ND_GVAR && global_tuple_inline(lhs);
        bool member_inline = field_tuple_inline(member_field(lhs));
        bool cap_inline = lhs->kind == ND_CAPVAR && capture_tuple_inline(find_current_capture(lhs->offset));
        bool inline_dest = lvar_inline
            || gvar_inline
            || member_inline
            || cap_inline
            || lhs->kind == ND_INDEX
            || (lhs->kind == ND_UNARY && lhs->op.unop == OP_DEREF);
        if (!node->no_bind_copy) {
            node->bind_real = true;
            node->transfer_kind = layout_bind_transfer_kind(rhs,
                expr_is_fresh(node->right_child), false);
        }
        if (inline_dest) {
            if (!node->no_bind_copy) node->right_child = bind_copy(node->right_child, rhs);
        } else {
            node->right_child = make_tbox_node(node->right_child, rhs, TUPLE_ALLOC_BOXED_STORE);
        }
    } else if (!node->no_bind_copy && node->kind == ND_ASSIGN) {
        // Drop: 本物の束縛である印。後段解析はこの印の
        // ある代入だけに付け替えドロップを付ける
        node->bind_real = true;
        node->transfer_kind = layout_bind_transfer_kind(rhs,
            expr_is_fresh(node->right_child), false);
        node->right_child = bind_copy(node->right_child, rhs);
    }
    // 初期化前捕捉の検査: 右辺の検査が終わって初めて
    // 代入先は初期化済みになる。右辺のラムダが代入先自身を捕捉
    // する形は、ここへ来る前に check_lambda で止まる
    tc_mark_assigned_target(lhs);
    return rhs;
}

// prelude の Deque かどうか（実体化済みなら origin で判定する）。
// 要素型の既定 int と引数なし構築は、埋め草のファクトリが意味論を
// 持たないこのクラスだけの特例
static bool is_deque(Class* klass) {
    return class_has_lang(klass, "deque");
}

static bool is_set(Class* klass) {
    return class_has_lang(klass, "set");
}

// 要素型の既定値を返す prelude 関数の参照ノードを作る。自動で作れるのは
// int / inf / bool / str / Pos2 / Pos3 だけで、それ以外は NULL を返す。
// 利用者が手で書いた `Deque(zero_int)` の引数と全く同じ形のノードにする
static Node* make_zero_factory(Node* node, Type* elem) {
    const char* name = NULL;
    if (elem->kind == TY_INT) {
        name = "zero_int";
    } else if (elem->kind == TY_INF) {
        name = "zero_inf";
    } else if (elem->kind == TY_FLOAT) {
        name = "zero_float";
    } else if (elem->kind == TY_CLASS && elem->klass) {
        Class* o = elem->klass->origin ? elem->klass->origin : elem->klass;
        if (o->len == 4 && !memcmp(o->name, "bool", 4)) {
            name = "zero_bool";
        } else if (o->len == 3 && !memcmp(o->name, "str", 3)) {
            name = "zero_str";
        } else if (pos_dim(elem) > 0) {
            name = pos_dim(elem) == 2 ? "zero_pos2" : "zero_pos3";
        }
    }
    if (!name) {
        return NULL;
    }
    Node* fref = calloc(1, sizeof(Node));
    fref->kind = ND_FUNCREF;
    fref->name = (char*)name;
    fref->len = (int)strlen(name);
    fref->tok = node->tok;
    return fref;
}

// 型のゼロ値を作る式を合成する（型を引数に渡す構築用）。
// 配列・文字列のリテラルノードは合成しない: 文字列は prelude の
// zero_str 呼び出し、配列は zero_array 呼び出し（どちらも prelude 側で
// 通常に解析されたリテラルを返す）で代用し、クラスは __init__ の
// 引数を再帰的にゼロで埋めた構築にする。型検査の段階で配列リテラルを
// 合成すると、置き場所（offset）が割り当てられず壊れるため。
// 数値・真理値の葉ノードは置き場所を必要とせず、
// 既存の書き換え（check_for など）と同じく合成してよい。
// ゼロ化できない型（関数型・型変数・型不明、注釈のない引数を持つ
// __init__ など）では NULL を返す。自己参照クラスは有限の構築では
// ゼロ化できないため、展開中のクラス型の並び（path）に同じ型が
// 再び現れたら NULL を返す（配列は空配列で循環を断てるので、
// path にはクラス型だけを積む）。depth は保険の上限
static Node* build_zero_expr(Node* node, Type* type, Type* path[], int path_len, int depth) {
    if (depth > 64) {
        return NULL;
    }
    switch (type->kind) {
        case TY_INT: {
            Node* num = create_node(ND_NUM);
            num->val = 0;
            num->tok = node->tok;
            return num;
        }
        case TY_INF: {
            // inf 型のゼロ値は有限の 0
            Node* num = create_node(ND_INFLIT);
            num->val = 0;
            num->tok = node->tok;
            return num;
        }
        case TY_ARRAY: {
            // 要素型によらず、新しい空配列でよい（長さ0なら要素は無い）
            Node* call = create_node(ND_FUNCALL);
            call->name = "zero_array";
            call->len = 10;
            call->tok = node->tok;
            return call;
        }
        case TY_TUPLE: {
            // タプルは要素を再帰的にゼロ化したリテラル
            Node* tup = create_node(ND_TUPLE);
            tup->tok = node->tok;
            tup->array_len = type->count;
            Node head;
            head.next = NULL;
            Node* cur = &head;
            for (int i = 0; i < type->count; i++) {
                Node* ez = build_zero_expr(node, type->elems[i], path, path_len, depth + 1);
                if (!ez) {
                    return NULL;
                }
                cur->next = ez;
                cur = ez;
            }
            tup->args = head.next;
            return tup;
        }
        case TY_CLASS: {
            Class* klass = class_of(type);
            if (!klass) {
                return NULL;
            }
            Class* origin = klass->origin ? klass->origin : klass;
            if (origin->len == 4 && !memcmp(origin->name, "bool", 4)) {
                Node* b = create_node(ND_BOOL);
                b->val = 0;
                b->name = "false";
                b->len = 5;
                b->tok = node->tok;
                return b;
            }
            if (origin->len == 3 && !memcmp(origin->name, "str", 3)) {
                Node* call = create_node(ND_FUNCALL);
                call->name = "zero_str";
                call->len = 8;
                call->tok = node->tok;
                return call;
            }
            // Dict と Deque は引数なしの構築がファクトリを補う
            if ((is_dict_class(klass) && type->targ_count == 2)
                    || (is_deque(klass) && type->targ_count == 1)) {
                Node* call = create_node(ND_FUNCALL);
                call->name = origin->name;
                call->len = origin->len;
                call->tok = node->tok;
                for (int i = 0; i < type->targ_count; i++) {
                    call->ctor_targs[i] = type->targs[i];
                }
                call->ctor_targ_count = type->targ_count;
                return call;
            }
            for (int i = 0; i < path_len; i++) {
                if (path[i]->kind == TY_CLASS && type_strict_equals(path[i], type)) {
                    return NULL;
                }
            }
            path[path_len] = type;
            Function* init = find_callable(klass, "__init__", 8);
            Node* call = create_node(ND_FUNCALL);
            call->name = origin->name;
            call->len = origin->len;
            call->tok = node->tok;
            // 実体化したクラスの構築では、型引数を明示しておく
            // （引数の値だけからの推論に頼らないため）
            if (type->targ_count > 0) {
                for (int i = 0; i < type->targ_count && i < MAX_TPARAMS; i++) {
                    call->ctor_targs[i] = type->targs[i];
                }
                call->ctor_targ_count = type->targ_count;
            }
            if (!init) {
                // __init__ が無いクラスは引数なしで構築できる
                // （フィールドは 0 で埋まる、通常の構築と同じ）
                return call;
            }
            Node head;
            head.next = NULL;
            Node* cur = &head;
            for (int i = 1; i < init->nparams && i < MAX_PARAMS; i++) {
                Type* pt = init->param_types[i];
                if (!pt) {
                    return NULL;
                }
                Node* arg = build_zero_expr(node, pt, path, path_len + 1, depth + 1);
                if (!arg) {
                    return NULL;
                }
                cur->next = arg;
                cur = arg;
            }
            call->args = head.next;
            return call;
        }
        default:
            return NULL;
    }
}

// ゼロ値ファクトリ（fn() -> 要素型）を合成する。名前のある prelude
// 関数で済む場合はその関数参照を、そうでなければゼロ値の式を返す
// ラムダを合成して関数チェーンへ足す（generics.c の実体化が複製品を
// チェーンへ足すのと同じ方式）。合成できない場合は NULL
Node* make_zero_value_factory(Node* node, Type* elem) {
    Node* fref = make_zero_factory(node, elem);
    if (fref) {
        return fref;
    }
    Type* path[66];
    Node* zero = build_zero_expr(node, elem, path, 0, 0);
    if (!zero) {
        return NULL;
    }
    static int synth_counter = 0;
    Function* fn = calloc(1, sizeof(Function));
    char* name = malloc(48);
    snprintf(name, 48, "__zero_factory_%d", synth_counter++);
    fn->name = name;
    fn->len = (int)strlen(name);
    fn->is_lambda = true;
    fn->nparams = 0;
    fn->return_type = elem;
    Node* ret = create_node(ND_RETURN);
    ret->left_child = zero;
    ret->tok = node->tok;
    fn->body = ret;
    // ローカルを持たない本体なので、フレームは環境スロット分だけ
    fn->env_offset = 8;
    fn->stack_size = 16;
    Function* tail = functions;
    while (tail->next) {
        tail = tail->next;
    }
    tail->next = fn;
    fn_index_add(fn);
    Node* lam = create_node(ND_LAMBDA);
    lam->func = fn;
    lam->name = name;
    lam->len = fn->len;
    lam->tok = node->tok;
    return lam;
}

// 構築する対象のクラスを名前から引く。型の別名なら、指す
// 型のクラスを返し、型引数を `Pos<2>(...)` と書いたのと同じ形で補う
static Class* constructed_class(Node* node) {
    Class* klass = find_class(node->name, node->len);
    if (klass) {
        return klass;
    }
    Type* type = find_type_alias(node->name, node->len);
    if (!type) {
        return NULL;
    }
    if (type->kind != TY_CLASS) {
        error_node(node, "型の別名`%.*s`は`%s`を指すため、構築には使えません", node->len, node->name, type_text(type));
        return NULL;
    }
    node->ctor_targ_count = type->targ_count;
    for (int i = 0; i < type->targ_count; i++) {
        node->ctor_targs[i] = type->targs[i];
    }
    return type->klass;
}

// __init__ の無いクラスの構築では、フィールドが 0（全ビット 0）のまま残る。
// 値型（数値・bool・str・Dict などの値クラス）と enum は 0 のままでも構築が通るが、
// 値型でない参照クラスのフィールドは 0 が null 相当になり、辿ると異常終了する。
// null は採用していないので、そのようなフィールドを持つクラスの構築を拒否する
static Field* class_null_ref_field(Class* klass) {
    Field* bad = NULL;
    for (Field* f = klass->fields; f; f = f->next) {
        Type* t = f->type;
        if (t && t->kind == TY_CLASS && !type_is_value_class(t) && !type_is_enum_class(t)
                && !is_bool_type(t) && !is_str_type(t)) {
            bad = f;  // klass->fields は宣言と逆順なので、最後に見つかったものが最初の宣言
        }
    }
    return bad;
}

// ジェネリッククラスの __init__ 候補と実引数型の構造的適合度を返す。
// 不適合なら -1。数値が大きいほど構造が具体的に一致している
static int ginit_match_score(Type* pat, Type* arg) {
    if (!pat || !arg || arg->kind == TY_UNKNOWN) {
        return 0;
    }
    if (pat->kind == TY_VAR) {
        return 1;
    }
    if (pat->kind == TY_ARRAY) {
        if (arg->kind != TY_ARRAY) {
            return -1;
        }
        int sub = ginit_match_score(pat->elem, arg->elem);
        return sub < 0 ? -1 : 2 + sub;
    }
    if (pat->kind == TY_TUPLE) {
        if (arg->kind != TY_TUPLE || pat->count != arg->count) {
            return -1;
        }
        int total = 2;
        for (int i = 0; i < pat->count; i++) {
            int sub = ginit_match_score(pat->elems[i], arg->elems[i]);
            if (sub < 0) {
                return -1;
            }
            total += sub;
        }
        return total;
    }
    if (pat->kind == TY_FUNC) {
        if (arg->kind != TY_FUNC || pat->func_nparams != arg->func_nparams) {
            return -1;
        }
        return 2;
    }
    if (pat->kind == TY_CLASS) {
        if (arg->kind != TY_CLASS) {
            return -1;
        }
        Class* pk = pat->klass->origin ? pat->klass->origin : pat->klass;
        Class* ak = arg->klass->origin ? arg->klass->origin : arg->klass;
        if (pk != ak || pat->targ_count != arg->targ_count) {
            return -1;
        }
        int total = 2;
        for (int i = 0; i < pat->targ_count; i++) {
            int sub = ginit_match_score(pat->targs[i], arg->targs[i]);
            if (sub < 0) {
                return -1;
            }
            total += sub;
        }
        return total;
    }
    if (pat->kind == TY_INF && arg->kind == TY_INT) {
        return 1;
    }
    if (pat->kind == arg->kind) {
        return 3;
    }
    return -1;
}

static Type* check_construct(Node* node, Class* klass, Type* arg_types[MAX_PARAMS], int nargs, Type* expected_ty, const bool deferred[MAX_PARAMS]) {
    if (klass->type->kind != TY_CLASS) {
        error_node(node, "`%.*s`はクラスではありません", klass->len, klass->name);
    }
    if (klass->tparam_count > 0) {
        // __init__ がオーバーロードされている場合は、引数の個数と
        // 型構造（配列 vs スカラ等）が最も合うものを推論に使う
        Function* ginit = NULL;
        Function* first_arity = NULL;
        int best_score = -1;
        for (Function* fn = fn_index_bucket("__init__", 8); fn; fn = fn->name_next) {
            if (fn->klass == klass && fn->len == 8 && !memcmp(fn->name, "__init__", 8)) {
                if (!ginit) {
                    ginit = fn;
                }
                if (fn->nparams - 1 == nargs) {
                    if (!first_arity) {
                        first_arity = fn;
                    }
                    int total = 0;
                    bool ok = true;
                    for (int i = 0; i < nargs && i + 1 < fn->nparams; i++) {
                        int s = ginit_match_score(fn->param_types[i + 1], arg_types[i]);
                        if (s < 0) {
                            ok = false;
                            break;
                        }
                        total += s;
                    }
                    if (ok && total > best_score) {
                        best_score = total;
                        ginit = fn;
                    }
                }
            }
        }
        if (best_score < 0 && first_arity) {
            ginit = first_arity;
        }
        Type* gtargs[MAX_TPARAMS] = {};
        if (node->ctor_targ_count == 0 && ginit) {
            for (int i = 0; i < nargs && i + 1 < ginit->nparams; i++) {
                if (!deferred || !deferred[i]) {
                    unify_type(ginit->param_types[i + 1], arg_types[i], klass, gtargs);
                }
            }
        }
        // 構築時の明示的な型引数は、引数からの推論より優先
        // する。個数が合わなければエラー。期待型があるのに矛盾する
        // 場合もエラーにする（黙ってどちらかを採らない）
        if (node->ctor_targ_count > 0) {
            if (node->ctor_targ_count != klass->tparam_count) {
                error_node(node, "クラス`%.*s`の型引数は%d個ですが、%d個が指定されています", klass->len, klass->name, klass->tparam_count, node->ctor_targ_count);
                // 個数が合わないまま実体化すると NULL の型が紛れ込むため、
                // キャプチャ有効時（error_node から戻る場合）は打ち切る
                return &ty_unknown;
            }
            if (expected_ty && expected_ty->kind == TY_CLASS
                    && expected_ty->targ_count == klass->tparam_count) {
                Class* ek = expected_ty->klass->origin ? expected_ty->klass->origin : expected_ty->klass;
                Class* tk = klass->origin ? klass->origin : klass;
                if (ek == tk) {
                    for (int i = 0; i < klass->tparam_count; i++) {
                        // 数値の食い違いは、構築した型そのものの照合で報告する
                        if (node->ctor_targs[i]->kind != TY_NUM
                                && !type_equals(expected_ty->targs[i], node->ctor_targs[i])) {
                            error_node(node, "クラス`%.*s`の型引数`%s`が、期待される型`%s`と矛盾します", klass->len, klass->name, type_text(node->ctor_targs[i]), type_text(expected_ty));
                        }
                    }
                }
            }
            for (int i = 0; i < klass->tparam_count; i++) {
                gtargs[i] = node->ctor_targs[i];
            }
        }
        // 引数から決まらなかった型引数は、この構築式への期待型（注釈・
        // 引数位置・戻り値の型）から補う。同じジェネリッククラス（origin
        // が一致）で型引数の数が合うときだけに限る。引数側の検査は
        // この後の通常の検査で必ず行われる
        if (expected_ty && expected_ty->kind == TY_CLASS
                && expected_ty->targ_count == klass->tparam_count) {
            Class* ek = expected_ty->klass->origin ? expected_ty->klass->origin : expected_ty->klass;
            Class* tk = klass->origin ? klass->origin : klass;
            if (ek == tk) {
                for (int i = 0; i < klass->tparam_count; i++) {
                    if (!gtargs[i]) {
                        gtargs[i] = expected_ty->targs[i];
                    }
                }
            }
        }
        // Deque と Set は、それでも決まらない要素型の既定を int とする。
        //Dict のファクトリは無いキーの初期値として観測
        // できる意味論を持つため、一般のジェネリッククラスには広げない
        if (is_deque(klass) || is_set(klass)) {
            for (int i = 0; i < klass->tparam_count; i++) {
                if (!gtargs[i]) {
                    gtargs[i] = &ty_int;
                }
            }
        }
        bool gtargs_ok = true;
        for (int i = 0; i < klass->tparam_count; i++) {
            if (!gtargs[i]) {
                error_node(node, "クラス`%.*s`の型引数を推論できません", klass->len, klass->name);
                gtargs_ok = false;
            }
        }
        if (!gtargs_ok) {
            // 型引数が欠けたまま実体化すると NULL の型が紛れ込むため、
            // キャプチャ有効時（error_node から戻る場合）はここで打ち切る
            return &ty_unknown;
        }
        klass = instantiate(klass, gtargs, klass->tparam_count);
    }
    node->klass = klass;
    Function* init = find_callable(klass, "__init__", 8);
    node->func = init;
    if (!init) {
        Field* bad = class_null_ref_field(klass);
        if (bad) {
            error_node(node, "クラス`%.*s`は`__init__`が無いため、参照クラス型のフィールド`%.*s`（`%s`型）を初期化できません。`__init__` で代入してください（null は使えません）", klass->len, klass->name, bad->len, bad->name, type_text(bad->type));
            return &ty_unknown;
        }
    }
    // 引数なしの Deque と型渡しの Deque(T) は、要素型のゼロ値で
    // ファクトリを補う。合成した引数も通常の引数照合にかける
    bool zero_dict = klass->targ_count == 2 && is_dict_class(klass);
    if (nargs == 0 && init && init->nparams == 2
            && (zero_dict || (klass->targ_count == 1 && is_deque(klass)))) {
        Type* elem = klass->targs[zero_dict ? 1 : 0];
        Node* factory = make_zero_value_factory(node, elem);
        if (!factory) {
            if (zero_dict) {
                error_node(node, "値型`%s`のゼロ値は自動で作れないため、`Dict(() => 既定値)`の形でファクトリを渡してください", type_text(elem));
            } else if (node->ctor_type_arg) {
                error_node(node, "要素型`%s`のゼロ値は自動で作れないため、ファクトリを渡してください", type_text(elem));
            } else if (elem->kind == TY_CLASS) {
                error_node(node, "要素型がクラスの場合はファクトリを渡してください");
            } else {
                error_node(node, "要素型`%s`の既定値は自動で作れないため、ファクトリを渡してください", type_text(elem));
            }
            return &ty_unknown;
        }
        if (factory->kind == ND_FUNCREF) {
            arg_types[0] = check_funcref(factory, NULL);
        } else {
            Type* saved_expected = expected_type;
            expected_type = func_type(NULL, 0, elem);
            arg_types[0] = check_node(factory);
            expected_type = saved_expected;
        }
        node->args = factory;
        nargs = 1;
    }
    // __init__ がオーバーロードされている場合は、最終的な引数（合成
    // されたファクトリを含む）で選び直す。個数が合うものが
    // 無い場合は、従来の個数エラーを出すため最初の定義のままにする
    if (init && count_callables(klass, "__init__", 8) >= 2) {
        ResKind rk;
        Function* winner = resolve_callable(klass, "__init__", 8, arg_types, nargs, &rk);
        if (winner) {
            init = winner;
            node->func = init;
        } else if (rk == RES_AMBIGUOUS || rk == RES_NO_MATCH) {
            char cands[1024];
            candidates_text(cands, sizeof(cands), klass, "__init__", 8, nargs);
            if (rk == RES_AMBIGUOUS) {
                error_node(node, "クラス`%.*s`の`__init__`の呼び出しが曖昧です（候補: %s）", klass->len, klass->name, cands);
            } else {
                error_node(node, "クラス`%.*s`の`__init__`に合うオーバーロードがありません（候補: %s）%s", klass->len, klass->name, cands, defaulted_lambda_args_suffix(arg_types, nargs));
            }
            return &ty_unknown;
        }
    }
    if (init) {
        check_deferred_lambdas(node->args, init, 1, arg_types, nargs, deferred);
        int wcount = nargs < init->nparams - 1 ? nargs : init->nparams - 1;
        if (wcount > 0) {
            widen_args(node->args, init->param_types + 1, init->param_borrow + 1, arg_types, wcount);
        }
    }
    int expected = init ? init->nparams - 1 : 0;
    if (nargs != expected) {
        error_node(node, "クラス`%.*s`の`__init__`の引数は%d個ですが、%d個が指定されています", klass->len, klass->name, expected, nargs);
    }
    // 個数が合わない場合（キャプチャ有効時にだけここへ到達する）は、
    // 対応する引数がある分だけ照合する（param_types の範囲外を読まない）
    for (int i = 0; init && i < nargs && i + 1 < init->nparams; i++) {
        Type* pt = init->param_types[i + 1];
        if (pt && arg_types[i]->kind != TY_UNKNOWN && !type_equals(pt, arg_types[i])) {
            error_node(node, "クラス`%.*s`の`__init__`の引数には`%s`が必要ですが、`%s`が指定されています%s%s", klass->len, klass->name, type_text(pt), type_text(arg_types[i]), defaulted_lambda_suffix(arg_types[i]), rw_widen_suffix(init->param_borrow[i + 1] == BORROW_RW, pt, arg_types[i]));
        }
    }
    // 借用引数: __init__ の引数への rw の適用
    if (init) {
        init = specialize(node, init, arg_types, nargs);
        node->func = init;
        prepare_boundary_args(node, init, 1);
        apply_borrow_args(node, init, 1);
    }
    if (node->range_sugar && nargs == 3 && class_has_lang(klass, "range")) {
        Node* a0 = node->args;
        Node* a1 = a0 ? a0->next : NULL;
        Node* a2 = a1 ? a1->next : NULL;
        long lo_v, hi_v, incl_v;
        if (a0 && a1 && a2
                && const_int_value(a0, &lo_v)
                && const_int_value(a1, &hi_v)
                && const_int_value(a2, &incl_v)
                && lo_v > hi_v) {
            const char* op = incl_v == 1 ? "..=" : "..";
            error_node(node, "降順の範囲 `%ld%s%ld` は使えません（`(%ld%s%ld).rev` と書いてください）",
                lo_v, op, hi_v, hi_v, op, lo_v);
        }
    }
    return klass->type;
}

// 前方参照でも関数値と比較演算子で同じ戻り型を使う。
Type* checked_return_type(Function* fn) {
    Type* ret = effective_return_type(fn);
    if (ret->kind == TY_UNKNOWN && !fn->tc_done) {
        check_function_body_nested(fn);
        ret = effective_return_type(fn);
    }
    if (ret->kind == TY_UNKNOWN && fn && !fn->is_lambda && !fn->return_type && tc_body_owner) {
        tc_body_owner->tc_retry = true;
        tc_unknown_uses++;
    }
    return ret;
}

// 関数参照の解決先を記録し、その関数型を返す
// 数値文脈だけの int 既定のための使用位置解析。
// 期待型も型注釈もないラムダ引数について、本体の使用が算術・
// ビット演算・数値比較・論理演算の範囲に収まる場合だけ int と
// 既定する。添字アクセス・フィールドアクセス・メソッド呼び出し・
// 呼び出し・分解・ポインタ演算・`in` 右辺などがある場合は既定化しない
typedef struct {
    bool saw_numeric;
    bool saw_disallowed;
    bool saw_index_member_method;
} ParamUseInfo;

typedef struct {
    bool is_cap;
    int offset;
    Capture* cap;
} ParamRefTarget;

static void walk_param_use(Node* node, ParamRefTarget target, ParamUseInfo* info);

// テンプレートを値にするときは、期待される関数型の引数型で実体化する。
// 期待型が無ければ、ラムダと同じく数値文脈だけの引数を int とする
static Function* specialize_funcref(Node* node, Function* fn, Type* expected) {
    Type* args[MAX_PARAMS] = {};
    for (int i = 0; i < fn->nparams && i < MAX_PARAMS; i++) {
        if (fn->param_types[i]) {
            args[i] = fn->param_types[i];
            continue;
        }
        Type* et = expected && expected->kind == TY_FUNC && expected->func_nparams == fn->nparams
            ? expected->func_params[i] : NULL;
        if (et && !type_has_unknown(et) && !type_has_var(et)) {
            args[i] = et;
            continue;
        }
        ParamUseInfo uinfo = {};
        ParamRefTarget tgt = { false, layout_param_offset(i), NULL };
        walk_param_use(fn->body, tgt, &uinfo);
        if (!uinfo.saw_numeric || uinfo.saw_disallowed) {
            error_node(node, "関数`%.*s`の引数%dの型が決まりません（型注釈を付けるか、関数型が期待される場所で使ってください）", fn->len, fn->name, i + 1);
            return fn;
        }
        args[i] = &ty_int;
    }
    return specialize(node, fn, args, fn->nparams);
}

static Type* funcref_type(Node* node, Function* fn, Type* expected) {
    if (fn_is_template(fn)) {
        fn = specialize_funcref(node, fn, expected);
    }
    node->func = fn;
    node->funcref_deferred = false;
    // 書き換え借用引数は呼び出し規約が違う（スロットのアドレスを
    // 渡す）ため、借用を表せない関数型の値にはできない。
    // 読み取り専用だけなら規約は通常と同じなので許す
    for (int i = 0; i < fn->nparams && i < MAX_PARAMS; i++) {
        if (fn->param_borrow[i] == BORROW_RW) {
            error_node(node, "書き換え借用引数を持つ関数`%.*s`は関数値として使えません", fn->len, fn->name);
            break;
        }
    }
    Type* ret = checked_return_type(fn);
    Type* params[MAX_PARAMS];
    for (int i = 0; i < fn->nparams && i < MAX_PARAMS; i++) {
        params[i] = fn_param(fn, i);
    }
    return func_type(params, fn->nparams, ret);
}

// 関数参照: 関数のシグネチャから関数型を組み立てる。同名の定義が
// 複数ある場合は、期待される関数型（注釈など）の引数型列と
// 戻り値型が合うものを選ぶ。期待型が無ければ曖昧エラーにする。ただし
// オーバーロードされた呼び出しの引数として検査されている間は解決を
// 保留し（defer_funcref）、呼び出し側が勝者を決めてから期待型で
// 検査し直す
static Type* check_funcref(Node* node, Type* expected) {
    if (count_callables(NULL, node->name, node->len) <= 1) {
        Function* fn = find_callable(NULL, node->name, node->len);
        if (!fn) {
            return &ty_unknown;
        }
        return funcref_type(node, fn, expected);
    }
    if (expected && expected->kind == TY_FUNC) {
        Function* found = NULL;
        int nfound = 0;
        for (Function* fn = fn_index_bucket(node->name, node->len); fn; fn = fn->name_next) {
            if (fn->instance_of || fn->klass || fn->len != node->len || memcmp(fn->name, node->name, node->len)) {
                continue;
            }
            if (fn->nparams != expected->func_nparams) {
                continue;
            }
            bool ok = true;
            for (int i = 0; i < fn->nparams; i++) {
                Type* et = expected->func_params[i] ? expected->func_params[i] : &ty_unknown;
                Type* fp = fn_param(fn, i);
                if ((et->kind != TY_UNKNOWN && !type_has_var(et) && fp->kind == TY_UNKNOWN)
                        || !type_equals(et, fp)) {
                    ok = false;
                    break;
                }
            }
            if (!ok) {
                continue;
            }
            Type* er = expected->func_ret ? expected->func_ret : &ty_unknown;
            Type* fr = checked_return_type(fn);
            if ((er->kind != TY_UNKNOWN && !type_has_var(er) && fr->kind == TY_UNKNOWN)
                    || !type_equals(er, fr)) {
                ok = false;
            }
            if (ok) {
                nfound++;
                found = fn;
            }
        }
        if (nfound == 1) {
            return funcref_type(node, found, expected);
        }
        if (nfound == 0) {
            error_node(node, "関数`%.*s`に、期待される型`%s`に合うオーバーロードがありません", node->len, node->name, type_text(expected));
        } else {
            char cands[1024];
            candidates_text(cands, sizeof(cands), NULL, node->name, node->len, -1);
            error_node(node, "関数`%.*s`の参照が曖昧です（候補: %s）", node->len, node->name, cands);
        }
        return &ty_unknown;
    }
    if (defer_funcref) {
        node->func = NULL;
        node->funcref_deferred = true;
        return &ty_unknown;
    }
    char cands[1024];
    candidates_text(cands, sizeof(cands), NULL, node->name, node->len, -1);
    error_node(node, "関数`%.*s`は複数定義されているため、型注釈でシグネチャを指定してください（候補: %s）", node->len, node->name, cands);
    return &ty_unknown;
}

static void finalize_return_value(Node* node, Type* rt);

static bool is_param_ref(Node* n, ParamRefTarget target) {
    if (!n) {
        return false;
    }
    if (target.is_cap) {
        return n->kind == ND_CAPVAR && n->offset == target.offset;
    }
    return n->kind == ND_LVAR && n->offset == target.offset;
}

static bool is_numeric_binop(BinOp op) {
    switch (op) {
        case OP_ADD:
        case OP_SUB:
        case OP_MUL:
        case OP_DIV:
        case OP_MOD:
        case OP_POW:
        case OP_FDIV:
        case OP_CEILDIV:
        case OP_BITAND:
        case OP_BITOR:
        case OP_BITXOR:
        case OP_SHL:
        case OP_SHR:
        case OP_LT:
        case OP_LE:
        case OP_EQ:
        case OP_NE:
        case OP_AND:
        case OP_OR:
            return true;
        default:
            return false;
    }
}

static bool is_numeric_unop(UnaryOp op) {
    return op == OP_BITNOT || op == OP_NOT || op == OP_POPCOUNT || op == OP_CTZ || op == OP_CTZNZ;
}

// 脱糖済みの比較から、退避前の右オペランドを取り出す。
static Node* chain_operand(Node* comparison) {
    Node* store = comparison->val ? comparison->left_child : comparison->right_child;
    return store->right_child;
}

static void walk_param_use(Node* node, ParamRefTarget target, ParamUseInfo* info) {
    for (Node* n = node; n; n = n->next) {
        switch (n->kind) {
            case ND_BINOP:
                if (n->op.binop == OP_IN || n->op.binop == OP_NOTIN) {
                    if (is_param_ref(n->right_child, target)) {
                        info->saw_disallowed = true;
                    }
                } else if (is_numeric_binop(n->op.binop)) {
                    if (is_param_ref(n->left_child, target)
                            || is_param_ref(n->right_child, target)) {
                        info->saw_numeric = true;
                    }
                }
                walk_param_use(n->left_child, target, info);
                walk_param_use(n->right_child, target, info);
                break;
            case ND_CHAIN: {
                Node* pairs = n->body;
                Node* first = pairs->val ? pairs->right_child : pairs->left_child;
                if (pairs && is_param_ref(first, target)) {
                    if (is_numeric_binop(pairs->op.binop)) {
                        info->saw_numeric = true;
                    }
                }
                walk_param_use(first, target, info);
                for (Node* p = pairs; p; p = p->next) {
                    Node* operand = chain_operand(p);
                    if (is_param_ref(operand, target)) {
                        if (p->op.binop == OP_IN || p->op.binop == OP_NOTIN) {
                            info->saw_disallowed = true;
                        } else if (is_numeric_binop(p->op.binop)) {
                            info->saw_numeric = true;
                        }
                        if (p->next && is_numeric_binop(p->next->op.binop)) {
                            info->saw_numeric = true;
                        }
                    }
                    walk_param_use(operand, target, info);
                }
                break;
            }
            case ND_UNARY:
                if (is_numeric_unop(n->op.unop)) {
                    if (is_param_ref(n->left_child, target)) {
                        info->saw_numeric = true;
                    }
                } else {
                    if (is_param_ref(n->left_child, target)) {
                        info->saw_disallowed = true;
                    }
                }
                walk_param_use(n->left_child, target, info);
                break;
            case ND_INDEX:
            case ND_SAFEIDX:
            case ND_SLICE:
                if (is_param_ref(n->left_child, target)) {
                    info->saw_disallowed = true;
                    info->saw_index_member_method = true;
                }
                walk_param_use(n->left_child, target, info);
                walk_param_use(n->right_child, target, info);
                walk_param_use(n->args, target, info);
                break;
            case ND_MEMBER:
            case ND_MCALL:
                if (is_param_ref(n->left_child, target)) {
                    info->saw_disallowed = true;
                    info->saw_index_member_method = true;
                }
                walk_param_use(n->left_child, target, info);
                walk_param_use(n->args, target, info);
                walk_param_use(n->named_args, target, info);
                break;
            case ND_VCALL:
                if (is_param_ref(n->left_child, target)) {
                    info->saw_disallowed = true;
                }
                walk_param_use(n->left_child, target, info);
                walk_param_use(n->args, target, info);
                break;
            case ND_MULTIASSIGN:
                if (n->array_len == 1 && is_param_ref(n->args, target)) {
                    info->saw_disallowed = true;
                } else {
                    // `(a, b), c = p, 1` のように複数値の片方が対象グループへ
                    // 分解される形も、対応する右辺の引数が分解対象になる
                    Node* t = n->body;
                    Node* v = n->args;
                    for (; t && v; t = t->next, v = v->next) {
                        if (t->kind == ND_TGROUP && is_param_ref(v, target)) {
                            info->saw_disallowed = true;
                            break;
                        }
                    }
                }
                walk_param_use(n->body, target, info);
                walk_param_use(n->args, target, info);
                break;
            case ND_FOR:
            case ND_COMPREHENSION:
                // `for x, y in a:` / `[x + y for x, y in a]` は要素を分解するため
                // int では反復できない（単独の `for i in n:` は 0..n-1 で可）
                if (n->unpack_stmt && is_param_ref(n->init, target)) {
                    info->saw_disallowed = true;
                }
                walk_param_use(n->left_child, target, info);
                walk_param_use(n->right_child, target, info);
                walk_param_use(n->cond, target, info);
                walk_param_use(n->then, target, info);
                walk_param_use(n->els, target, info);
                walk_param_use(n->init, target, info);
                walk_param_use(n->inc, target, info);
                walk_param_use(n->body, target, info);
                walk_param_use(n->args, target, info);
                walk_param_use(n->named_args, target, info);
                walk_param_use(n->unpack_stmt, target, info);
                break;
            case ND_LAMBDA: {
                Function* inner = n->func;
                if (inner) {
                    for (Capture* c = inner->captures; c; c = c->next) {
                        bool match = target.is_cap
                            ? (c->src_is_env && c->src_cap == target.cap)
                            : (!c->src_is_env && c->src_offset == target.offset);
                        if (match) {
                            ParamRefTarget sub = { true, c->env_offset, c };
                            walk_param_use(inner->body, sub, info);
                            break;
                        }
                    }
                }
                break;
            }
            default:
                walk_param_use(n->left_child, target, info);
                walk_param_use(n->right_child, target, info);
                walk_param_use(n->cond, target, info);
                walk_param_use(n->then, target, info);
                walk_param_use(n->els, target, info);
                walk_param_use(n->init, target, info);
                walk_param_use(n->inc, target, info);
                walk_param_use(n->body, target, info);
                walk_param_use(n->args, target, info);
                walk_param_use(n->named_args, target, info);
                walk_param_use(n->unpack_stmt, target, info);
                break;
        }
    }
}

static bool type_has_var(Type* t) {
    if (!t) {
        return false;
    }
    if (t->kind == TY_VAR) {
        return true;
    }
    if (t->kind == TY_ARRAY || t->kind == TY_ADDR) {
        return type_has_var(t->elem);
    }
    if (t->kind == TY_TUPLE) {
        for (int i = 0; i < t->count; i++) {
            if (type_has_var(t->elems[i])) {
                return true;
            }
        }
        return false;
    }
    if (t->kind == TY_CLASS) {
        for (int i = 0; i < t->targ_count; i++) {
            if (type_has_var(t->targs[i])) {
                return true;
            }
        }
        return false;
    }
    if (t->kind == TY_FUNC) {
        for (int i = 0; i < t->func_nparams; i++) {
            if (type_has_var(t->func_params[i])) {
                return true;
            }
        }
        return type_has_var(t->func_ret);
    }
    return false;
}

static void recompute_capture_offsets(Capture* c, int* off) {
    if (!c) {
        return;
    }
    // 捕捉連結リストは先頭追加の逆順なので、末尾（最初の捕捉）から配置する
    recompute_capture_offsets(c->next, off);
    c->env_byte_offset = *off;
    *off += layout_capture_bytes(c->type);
}

// ラムダ本体のオンデマンド検査。本体は外側の関数の検査の途中で呼ばれるため、
// 検査状態（スロット型表 と現在関数まわり）を退避してから本体を歩く。
// 期待型があれば引数型と戻り値型をそれで補い、捕捉の型は外側の文脈から確定する
static Type* check_lambda(Node* node, Type* expected) {
    Function* fn = node->func;
    if (!fn) {
        // ジェネリクスのクローンでは func がリセットされるため、名前で引き直す
        for (Function* f = functions; f; f = f->next) {
            if (f->is_lambda && f->len == node->len && !memcmp(f->name, node->name, node->len)) {
                fn = f;
                break;
            }
        }
        node->func = fn;
    }
    if (!fn) {
        return &ty_unknown;
    }
    // ラムダは常に関数値として呼ばれ、呼び出し側は借用規約を知らない
    // ため、書き換え借用引数は付けられない
    for (int i = 0; i < fn->nparams && i < MAX_PARAMS; i++) {
        if (fn->param_borrow[i] == BORROW_RW) {
            error_node(node, "ラムダの引数に書き換え借用は付けられません");
            break;
        }
    }
    if (fn->lambda_checked) {
        if (expected && expected->kind == TY_FUNC && !type_has_var(expected) && fn->func_type && !type_equals(expected, fn->func_type)) {
            error_node(node, "ラムダの型は`%s`ですが、`%s`が期待されています%s", type_text(fn->func_type), type_text(expected), defaulted_lambda_suffix(fn->func_type));
        }
        return fn->func_type ? fn->func_type : &ty_unknown;
    }
    if (expected && expected->kind == TY_FUNC) {
        if (expected->func_nparams != fn->nparams) {
            error_node(node, "ラムダの引数は%d個ですが、%d個が期待されています", fn->nparams, expected->func_nparams);
        }
        for (int i = 0; i < fn->nparams; i++) {
            Type* et = expected->func_params[i];
            if (!et || et->kind == TY_UNKNOWN) {
                continue;
            }
            if (!type_has_var(et) && fn->param_types[i] && !type_equals(fn->param_types[i], et)) {
                error_node(node, "ラムダの引数の型は`%s`ですが、`%s`が期待されています", type_text(fn->param_types[i]), type_text(et));
            }
            if (!fn->param_types[i]) {
                // 型変数の期待型は unknown として受ける。
                // 本体は型不明の値への演算として検査され、結果の型
                // （_1 + _2 なら int）が呼び出し側の型変数解決への
                // 手がかりになる。T のまま固定すると、解決済みの
                // fn(int, int) -> int と fn(T, T) -> int が一致せず
                // オーバーロード解決に落ちる
                fn->param_types[i] = type_has_var(et) ? &ty_unknown : et;
            }
        }
        // 期待型の戻り値が型変数（ジェネリックな引数型 fn(T, T) -> T
        // など）の場合は戻り型を先に固定しない。本体の推論結果
        // （_1 + _2 なら int）をラムダの型とし、呼び出し側の型変数
        // 解決で T = int と決まる。固定すると本体の int が
        // 「戻り値は T ですが int」と誤って弾かれる（例:
        // SegTree へプレースホルダラムダを直接渡す形）
        if (!fn->return_type && expected->func_ret && expected->func_ret->kind != TY_UNKNOWN
                && !type_has_var(expected->func_ret)) {
            fn->return_type = expected->func_ret;
        }
    }
    for (int i = 0; i < fn->nparams; i++) {
        if (!fn->param_types[i]) {
            // 数値文脈だけの int 既定。期待型も注釈もなく、
            // 借用印のない引数について、使用が算術・ビット演算・
            // 数値比較・論理演算の範囲に収まる場合だけ int とみなす
            ParamUseInfo uinfo = {};
            if (fn->param_borrow[i] == BORROW_NONE) {
                ParamRefTarget tgt = { false, layout_param_offset(i), NULL };
                walk_param_use(fn->body, tgt, &uinfo);
            }
            if (uinfo.saw_numeric && !uinfo.saw_disallowed) {
                fn->param_types[i] = &ty_int;
                fn->param_int_defaulted |= (uint64_t)(1ULL << i);
            } else if (uinfo.saw_index_member_method) {
                error_node(node, "ラムダの引数の型が分かりません（添字アクセス・フィールドアクセス・メソッド呼び出しがある引数は int と既定されません。型注釈を付けるか、関数型が期待される場所で使ってください）");
            } else {
                error_node(node, "ラムダの引数の型が分かりません（数値演算・ビット演算・比較・論理演算のみに使う引数だけ int と既定されます。型注釈を付けるか、関数型が期待される場所で使ってください）");
            }
        }
    }
    // 捕捉の型を確定する。直接捕捉は外側のスロット型表から、推移的捕捉は
    // 捕まえ元の捕捉（外側ラムダの検査で確定済み）から取る
    for (Capture* c = fn->captures; c; c = c->next) {
        if (c->src_is_env) {
            c->type = c->src_cap && c->src_cap->type ? c->src_cap->type : &ty_unknown;
            if (c->by_ref && c->src_cap) {
                c->src_cap->keep_tuple_box = true;
                c->keep_tuple_box = true;
            }
        } else {
            Type* t = tc_slot_type(layout_frame_slot_index(c->src_offset));
            c->type = t ? t : &ty_unknown;
            // 初期化前捕捉: 捕捉は作成時点の値のコピー
            // なので、自分自身を代入する変数や、まだ代入されて
            // いない変数を捕捉しても後からの代入は見えず、未初期化
            // の値を掴む。自己再帰はローカル def へ誘導する。
            // トップレベルのグローバルは捕捉されず呼び出し時点で
            // 読まれるため、この検査の対象ではない
            int slot = layout_frame_slot_index(c->src_offset);
            if (c->by_ref && current_fn) {
                // ループ変数への代入の書き戻しは、内側の関数の中の代入を見ない
                if (is_borrow_local(current_fn, c->src_offset)) {
                    error_node(node, "ループ変数`%.*s`は`rw`で借りられません（`:=` で別の変数にしてから借りてください）", c->len, c->name);
                }
                mark_slot(&current_fn->rw_borrowed, c->src_offset);
                c->keep_tuple_box = true;
                int pi = layout_param_index(c->src_offset);
                if (pi >= 0 && pi < current_fn->nparams && pi < MAX_PARAMS) {
                    int borrow = current_fn->param_borrow[pi];
                    Node source = { .kind = ND_LVAR, .offset = c->src_offset, .name = c->name };
                    if (borrow == BORROW_RO || unmarked_param_root(current_fn, &source)) {
                        error_node(node, "引数`%.*s`は書き換えられないので`rw`で借りられません（手元のコピーを変えるなら、先に `%.*s := %.*s`）",
                            c->len, c->name, c->len, c->name, c->len, c->name);
                    }
                }
            }
            if (slot >= 0 && !tc_is_assigned(slot)) {
                Node* use = find_capvar_use(fn->body, c->env_offset, c->name, c->len);
                Node* at = use ? use : node;
                if (!t || t->kind == TY_UNKNOWN || t->kind == TY_FUNC) {
                    error_node(at, "変数`%.*s`は初期化される前にラムダへ捕捉されています（捕捉はラムダ作成時点の値のコピーなので、自分自身や後から代入される値は見えません）。自己再帰する関数はローカル def で書いてください（外側の変数は定義文の実行時に値コピーされます）",
                        c->len, c->name);
                } else {
                    error_node(at, "変数`%.*s`は初期化される前にラムダへ捕捉されています（捕捉はラムダ作成時点の値のコピーです。先に代入してください）",
                        c->len, c->name);
                }
            }
        }
    }
    int cap_off = 0;
    recompute_capture_offsets(fn->captures, &cap_off);
    // 戻り経路は検査前の元の AST で判定する
    bool body_falls = seq_falls_through(fn->body);
    Node* tail_expr = tail_expr_candidate(fn->body);
    TcSlots saved_slots = tc_slots;
    tc_slots = (TcSlots){0};
    Function* saved_fn = current_fn;
    Type* saved_return = current_return;
    bool saved_bare_return = current_bare_return;
    bool saved_valued_return = current_valued_return;
    Capture* saved_captures = current_captures;
    // ループの入れ子は関数の境界でリセットされる:
    // ラムダの中の break / continue は外側のループに結びつかない
    int saved_loop_depth = tc_loop_depth;
    tc_loop_depth = 0;
    // ラムダ本体は独立した解決の範囲。本体の中の関数参照は、外側の
    // オーバーロード呼び出しの保留（勝者の期待型での再検査）の対象に
    // ならないため、保留はここで落とす
    bool saved_defer = defer_funcref;
    defer_funcref = false;
    ensure_defs(fn);
    if (saved_fn && tc_enclosing_depth < 64) {
        tc_enclosing[tc_enclosing_depth++] = saved_fn;
    }
    current_fn = fn;
    current_return = fn->return_type;
    current_bare_return = false;
    current_valued_return = false;
    current_captures = fn->captures;
    // 借用引数の実体化用の一時スロット
    fn->tc_temp_next = layout_next_frame_offset(fn->stack_size);
    for (int i = 0; i < fn->nparams && i < MAX_PARAMS; i++) {
        tc_set_assigned(i + 1);
        if (fn->param_types[i]) {
            tc_set_slot_type(i + 1, fn->param_types[i]);
        }
    }
    if (fn->local_def_self_offset) {
        Type* ret = effective_return_type(fn);
        if (ret->kind == TY_UNKNOWN) {
            error_node(node, "値を返す再帰ローカル def には戻り値の型注釈が必要です（例: `-> int`）");
        }
        Type* params[MAX_PARAMS];
        for (int i = 0; i < fn->nparams; i++) {
            params[i] = fn->param_types[i] ? fn->param_types[i] : &ty_unknown;
        }
        int slot = layout_frame_slot_index(fn->local_def_self_offset);
        tc_set_slot_type(slot, func_type(params, fn->nparams, ret));
        tc_set_assigned(slot);
    }
    if (fn->lambda_expr_body && fn->body && fn->body->kind == ND_RETURN
            && fn->body->left_child && !fn->body->next) {
        // `=> 式` とプレースホルダラムダの式本体。
        // void 呼び出しが本体なら void ラムダとし、非 void 式は値を返す
        Node* ret_node = fn->body;
        expected_type = current_return && current_return->kind != TY_VOID
            ? current_return : NULL;
        Type* rt = check_node(ret_node->left_child);
        expected_type = NULL;
        if (rt->kind == TY_VOID) {
            if (current_return && current_return->kind != TY_VOID) {
                error_node(ret_node, "ラムダの戻り値は`%s`ですが、戻り値のない式が本体になっています", type_text(current_return));
            } else {
                fn->body = ret_node->left_child;
                fn->return_type = &ty_void;
                current_return = &ty_void;
                body_falls = false;
            }
        } else if (current_return && current_return->kind == TY_VOID) {
            error_node(ret_node, "ラムダの戻り値は`void`ですが、`%s`が返されています", type_text(rt));
        } else {
            current_valued_return = true;
            if (current_return && is_inf_type(current_return) && rt->kind == TY_INT) {
                ret_node->left_child = widen_to_inf(ret_node->left_child);
                rt = &ty_inf;
            }
            if (rt->kind != TY_UNKNOWN) {
                if (!current_return) {
                    fn->return_type = rt;
                    current_return = rt;
                } else if (!type_equals(current_return, rt)) {
                    error_node(ret_node, "ラムダの戻り値は`%s`ですが、`%s`が返されています%s",
                        type_text(current_return), type_text(rt), defaulted_lambda_suffix(rt));
                }
            }
            finalize_return_value(ret_node, rt);
            ret_node->type = rt;
        }
    } else {
        for (Node** link = &fn->body; *link; link = &(*link)->next) {
            // 暗黙リターンは廃止: 末尾の式文はただの文として
            // 評価され、戻り値にはならない
            check_node(*link);
        }
    }
    collect_inline_locals(fn);
    if (fn->tc_temp_next > layout_next_frame_offset(fn->stack_size)) {
        int max_off = fn->tc_temp_next - layout_word_bytes();
        fn->stack_size = layout_align_frame_bytes(max_off);
    }
    // 戻り経路検査: 非 void のラムダは全経路で返すこと
    check_return_path(fn, body_falls, tail_expr, current_valued_return,
        node->tok);
    // 明示 return で戻り型が決まらなかったラムダは void。
    // 型不明の値あり return がある場合は従来どおり未確定のまま
    if (!fn->return_type && !current_valued_return) {
        fn->return_type = &ty_void;
    }
    snapshot_drop_candidates(fn);
    defer_funcref = saved_defer;
    fn->lambda_checked = true;
    Type* params[MAX_PARAMS];
    for (int i = 0; i < fn->nparams && i < MAX_PARAMS; i++) {
        params[i] = fn->param_types[i] ? fn->param_types[i] : &ty_unknown;
    }
    fn->func_type = func_type(params, fn->nparams, fn->return_type ? fn->return_type : &ty_unknown);
    fn->func_type->func_param_defaulted = fn->param_int_defaulted;
    free(tc_slots.types);
    free(tc_slots.assigned);
    tc_slots = saved_slots;
    if (saved_fn && tc_enclosing_depth > 0
            && tc_enclosing[tc_enclosing_depth - 1] == saved_fn) {
        tc_enclosing_depth--;
    }
    current_fn = saved_fn;
    current_return = saved_return;
    current_bare_return = saved_bare_return;
    current_valued_return = saved_valued_return;
    current_captures = saved_captures;
    tc_loop_depth = saved_loop_depth;
    return fn->func_type;
}

// 値経由の呼び出し: 対象が関数型なら、個数と引数の型を照合する
static Type* check_vcall(Node* node) {
    Type* lt = check_node(node->left_child);
    Type* expected_list[MAX_PARAMS] = {};
    if (lt->kind == TY_FUNC) {
        for (int i = 0; i < lt->func_nparams && i < MAX_PARAMS; i++) {
            expected_list[i] = lt->func_params[i];
        }
    }
    Type* arg_types[MAX_PARAMS];
    // 関数値の呼び出しはシグネチャが1つに定まっているため、その引数に
    // 現れる関数参照は保留せず、その場の期待型で解決する
    bool saved_defer = defer_funcref;
    defer_funcref = false;
    int nargs = check_args_expected(node->args, arg_types, expected_list);
    defer_funcref = saved_defer;
    if (lt->kind == TY_UNKNOWN) {
        for (Node** pp = &node->args; *pp; pp = &(*pp)->next) { Node* nxt = (*pp)->next; *pp = prepare_boundary_arg(*pp, &ty_unknown); (*pp)->next = nxt; }
        return &ty_unknown;
    }
    if (lt->kind != TY_FUNC) {
        error_node(node, "`%s`型の値は呼び出せません", type_text(lt));
        // 関数型でない値の引数照合は意味を持たないため打ち切る
        return &ty_unknown;
    }
    if (nargs != lt->func_nparams) {
        error_node(node, "関数値の引数は%d個ですが、%d個が指定されています", lt->func_nparams, nargs);
    }
    for (int i = 0; i < nargs && i < lt->func_nparams && i < MAX_PARAMS; i++) {
        Type* pt = lt->func_params[i];
        if (pt && arg_types[i]->kind != TY_UNKNOWN && !type_equals(pt, arg_types[i])) {
            if (lt->func_param_defaulted & (1ULL << i)) {
                error_node(node, "関数値の引数には`%s`が必要ですが、`%s`が指定されています（ラムダの引数は数値文脈のため int と既定しました。別の型で使う場合は型注釈を付けてください）", type_text(pt), type_text(arg_types[i]));
            } else {
                error_node(node, "関数値の引数には`%s`が必要ですが、`%s`が指定されています%s", type_text(pt), type_text(arg_types[i]), defaulted_lambda_suffix(arg_types[i]));
            }
        }
    }
    { int i = 0; for (Node** pp = &node->args; *pp; pp = &(*pp)->next, i++) { if (i < lt->func_nparams) { Node* nxt = (*pp)->next; *pp = prepare_boundary_arg(*pp, lt->func_params[i]); (*pp)->next = nxt; } } }
    return lt->func_ret ? lt->func_ret : &ty_unknown;
}

// 保留したまま残っている関数参照を探す。直接の引数として
// 現れたものは勝者の期待型で検査し直されるため、ここに残るのは
// 入れ子の式の中に現れたものだけ。それらは曖昧エラーにする
static void fail_deferred_funcrefs(Node* node) {
    for (Node* n = node; n; n = n->next) {
        if (n->kind == ND_FUNCREF && n->funcref_deferred && !n->func) {
            char cands[1024];
            candidates_text(cands, sizeof(cands), NULL, n->name, n->len, -1);
            error_node(n, "関数`%.*s`は複数定義されているため、型注釈でシグネチャを指定してください（候補: %s）", n->len, n->name, cands);
        }
        fail_deferred_funcrefs(n->left_child);
        fail_deferred_funcrefs(n->right_child);
        fail_deferred_funcrefs(n->cond);
        fail_deferred_funcrefs(n->then);
        fail_deferred_funcrefs(n->els);
        fail_deferred_funcrefs(n->init);
        fail_deferred_funcrefs(n->inc);
        fail_deferred_funcrefs(n->body);
        fail_deferred_funcrefs(n->args);
    }
}

// オーバーロードされた呼び出し（同名の定義が複数ある場合）の引数検査
// と解決。勝者を返し、arg_types と *nargs_out を埋める。
// 勝者が決まらなければ node の位置でエラーを出して NULL を返す
static Function* resolve_overloaded_call(Node* node, Class* klass, char* name, int len,
                                         Type* arg_types[MAX_PARAMS], int* nargs_out) {
    int off = klass ? 1 : 0;
    // 固定長配列の安全について: 定義側の引数はパーサが6個までに制限
    // しているため、呼び出しの引数が7個以上なら arity_n は必ず0に
    // なり、配列へは check_args_expected（書き込みを6個で止める）しか
    // 触らない。score_candidate が呼ばれるのは個数の合った候補だけ
    // で、その場合は nargs <= 6 が保証される
    int nargs = 0;
    for (Node* a = node->args; a; a = a->next) {
        nargs++;
    }
    *nargs_out = nargs;
    // 引数の個数が合う候補を数える
    int arity_n = 0;
    Function* arity_fn = NULL;
    for (Function* fn = fn_index_bucket(name, len); fn; fn = fn->name_next) {
        if (!fn->instance_of && fn->klass == klass && fn->len == len && !memcmp(fn->name, name, len)
                && fn->nparams - off == nargs) {
            arity_n++;
            arity_fn = fn;
        }
    }
    if (arity_n == 0) {
        // 引数は検査だけしておき（後続の診断のため）、個数の合う候補が
        // 無いことを、定義されている個数つきで伝える
        Type* dummy[MAX_PARAMS];
        check_args_expected(node->args, dummy, NULL);
        char arities[256];
        arities[0] = '\0';
        size_t used = 0;
        bool first = true;
        for (Function* fn = fn_index_bucket(name, len); fn; fn = fn->name_next) {
            if (fn->instance_of || fn->klass != klass || fn->len != len || memcmp(fn->name, name, len)) {
                continue;
            }
            if (used >= sizeof(arities)) {
                break;
            }
            int w = snprintf(arities + used, sizeof(arities) - used, "%s%d", first ? "" : " / ", fn->nparams - off);
            if (w < 0) {
                break;
            }
            used += (size_t)w;
            first = false;
        }
        if (klass) {
            error_node(node, "クラス`%.*s`のメソッド`%.*s`の引数は%d個ですが、合うオーバーロードがありません（定義されている引数の個数: %s）", klass->len, klass->name, len, name, nargs, arities);
        } else {
            error_node(node, "関数`%.*s`の引数は%d個ですが、合うオーバーロードがありません（定義されている引数の個数: %s）", len, name, nargs, arities);
        }
        return NULL;
    }
    if (arity_n == 1) {
        Type* expected_list[MAX_PARAMS] = {};
        for (int i = 0; i < arity_fn->nparams - off && i < MAX_PARAMS; i++) {
            expected_list[i] = arity_fn->param_types[off + i];
        }
        check_args_expected(node->args, arg_types, expected_list);
        return arity_fn;
    }
    // 複数候補: 全候補で厳密に一致する引数だけを期待型にして検査する。
    // 候補ごとに違う引数（ラムダ・関数参照）は期待型なしで検査し、
    // 関数参照の解決は保留する。ただしプレースホルダ式が渡され、かつ
    // その引数位置に TY_FUNC を取る候補がちょうど1種（一意）なら、
    // その関数型を期待型として渡してリフトする
    Type* expected_list[MAX_PARAMS] = {};
    Node* arg_cur = node->args;
    for (int i = 0; i < nargs && i < MAX_PARAMS; i++, arg_cur = arg_cur ? arg_cur->next : NULL) {
        Type* common = NULL;
        bool all_same = true;
        Type* uniq_func = NULL;
        bool multi_func = false;
        for (Function* fn = fn_index_bucket(name, len); fn; fn = fn->name_next) {
            if (fn->instance_of || fn->klass != klass || fn->len != len || memcmp(fn->name, name, len)
                    || fn->nparams - off != nargs) {
                continue;
            }
            Type* pt = fn_param(fn, off + i);
            if (!common) {
                common = pt;
            } else if (!type_strict_equals(common, pt)) {
                all_same = false;
            }
            if (pt && pt->kind == TY_FUNC) {
                if (!uniq_func) {
                    uniq_func = pt;
                } else if (!type_strict_equals(uniq_func, pt)) {
                    multi_func = true;
                }
            }
        }
        if (all_same) {
            expected_list[i] = common;
        } else if (uniq_func && !multi_func && arg_cur && arg_cur->kind != ND_LAMBDA
                   && expr_has_placeholder(arg_cur)) {
            expected_list[i] = uniq_func;
        } else {
            expected_list[i] = NULL;
        }
    }
    bool saved_defer = defer_funcref;
    defer_funcref = true;
    check_args_expected(node->args, arg_types, expected_list);
    defer_funcref = false;
    ResKind rk;
    Function* winner = resolve_callable(klass, name, len, arg_types, nargs, &rk);
    if (!winner) {
        char cands[1024];
        candidates_text(cands, sizeof(cands), klass, name, len, nargs);
        if (klass) {
            if (rk == RES_AMBIGUOUS) {
                error_node(node, "クラス`%.*s`のメソッド`%.*s`の呼び出しが曖昧です（候補: %s）", klass->len, klass->name, len, name, cands);
            } else {
                error_node(node, "クラス`%.*s`のメソッド`%.*s`に合うオーバーロードがありません（候補: %s）%s", klass->len, klass->name, len, name, cands, defaulted_lambda_args_suffix(arg_types, nargs));
            }
        } else {
            if (rk == RES_AMBIGUOUS) {
                error_node(node, "関数`%.*s`の呼び出しが曖昧です（候補: %s）", len, name, cands);
            } else {
                error_node(node, "関数`%.*s`に合うオーバーロードがありません（候補: %s）%s", len, name, cands, defaulted_lambda_args_suffix(arg_types, nargs));
            }
        }
        defer_funcref = saved_defer;
        return NULL;
    }
    // 保留した関数参照引数を、勝者の期待型で検査し直す
    int i = 0;
    for (Node* arg = node->args; arg; arg = arg->next, i++) {
        if (arg->kind == ND_FUNCREF && arg->funcref_deferred) {
            expected_type = fn_param(winner, off + i);
            Type* t = check_node(arg);
            expected_type = NULL;
            if (i < MAX_PARAMS) {
                arg_types[i] = t;
            }
        }
    }
    // 直接の引数でない場所に残った保留は、曖昧エラーにする
    fail_deferred_funcrefs(node->args);
    defer_funcref = saved_defer;
    return winner;
}

// 可変引数の min / max。spell には可変引数の構文が無い
// ため、print / exit と同じく型検査で扱う組み込みにする。意味論は
// 配列メソッドと正確に一致する（`__lt__` で順序が決まる型に使える、
// 要素型が揃わなければ位置つきエラー、型不明が絡めば緩く通す）。
// 引数の個数に上限は設けない。通常の関数呼び出しの6個上限は ABI の
// レジスタ渡しに由来し、この形には当てはまらない。
// 書き換え先は専用ノード ND_MINMAX（codegen が一時
// スロット上で畳み込み、cmov で選ぶ。割り当てなし）。ただし検証は
// 従来どおり配列リテラルへの `.min()` / `.max()` の形で行い、受理
// 範囲と診断を配列版と正確に一致させる。評価は「各引数は1回だけ
// 左から右へ」で、ND_MINMAX の生成もその順序を守る
static Type* check_minmax(Node* node, bool is_min, Type* expected) {
    int nargs = 0;
    for (Node* a = node->args; a; a = a->next) {
        nargs++;
    }
    if (nargs == 0) {
        error_node(node, "関数`%.*s`の引数は1個以上ですが、0個が指定されています", node->len, node->name);
        return &ty_unknown;
    }
    if (nargs == 1) {
        // 1個ならその値自体。期待型はそのまま引数へ渡す（呼び出し
        // 時点の expected_type は check_node の前処理で NULL に戻され
        // ているが、保存・復元して文脈に依存しない形にする）
        Type* saved_expected = expected_type;
        expected_type = expected;
        Type* t = check_node(node->args);
        expected_type = saved_expected;
        Node* nxt = node->next;
        *node = *node->args;
        node->next = nxt;
        return t;
    }
    // 2個以上は専用ノード ND_MINMAX へ書き換える。検証は
    // [引数...].min() / .max() の形で行う: 引数の検査は配列リテラル
    // の検査（要素型の統一）が担い、要素型の `__lt__` の要否は配列
    // メソッド本体の検査が担う。呼び出し側の期待型（= 要素の型）は
    // 要素へ伝播しないため、型の手がかりの無いラムダや曖昧な関数
    // 参照を引数にするときは注釈が要る（メソッド呼び出しの検査が
    // 期待型を受け取らないための制限）。検査済みの引数はそのまま
    // ND_MINMAX へ引き継ぐ
    Node* arr = create_node(ND_ARRAY);
    arr->tok = node->tok;
    arr->body = node->args;
    arr->array_len = nargs;
    Node* call = make_mcall(arr, NULL, NULL, is_min ? "min" : "max", 3);
    call->tok = node->tok;
    Type* t = check_node(call);
    // 要素型の `__lt__` の要否は、配列メソッド本体の遅延検査が担って
    // いた（例: bool 要素なら本体の `<` がエラーになる）。書き換えで
    // ND_MCALL が本体に残らなくなるため、解決済みのメソッドへ直接
    // 印を立てて、旧経路と同じ本体検査が走るようにする
    if (call->func) {
        call->func->tc_wanted = true;
    }
    // クラス型の要素は、通常の `<` と同じ解決で `__lt__` を引いて
    // おく（codegen がその bool 結果で cmov により選ぶ）。検証で
    // エラーになった場合は NULL のまま（通常モードではここへ来ない。
    // キャプチャ中は codegen へ進まない）
    Function* lt_fn = NULL;
    if (t->kind == TY_CLASS) {
        Type* margs[1] = { t };
        bool merr = false;
        lt_fn = resolve_method_soft(node, class_of(t), "__lt__", 6, margs, 1, &merr);
        if (merr) {
            lt_fn = NULL;
        }
    }
    if (tuple_inline_eligible(t)) {
        for (Node** pp = &node->args; *pp; pp = &(*pp)->next) {
            if (!expr_stable_tuple_addr(*pp)) { Node* nxt = (*pp)->next; *pp = make_tcopy_node(*pp, t); (*pp)->next = nxt; }
        }
    }
    Node* mm = create_node(ND_MINMAX);
    mm->tok = node->tok;
    mm->args = node->args;
    mm->array_len = nargs;
    mm->offset = node->offset;
    mm->val = is_min ? 1 : 0;
    mm->func = lt_fn;
    mm->type = t;
    Node* nxt = node->next;
    *node = *mm;
    node->next = nxt;
    return t;
}

// ---- print の複数値・オプション形 ----

// print が合成する呼び出しは、呼び先と型を持たせる。どちらかが欠けると
// 一時値の退避が引数を「逃げる」側に倒し、文字列化した str が解放されない
static void set_print_callee(Node* call, const char* name) {
    call->name = (char*)name;
    call->len = (int)strlen(name);
    call->func = find_callable(NULL, call->name, call->len);
    call->type = &ty_void;
}

static Node* make_print_str_call(Node* arg, Token* tok) {
    Node* out = create_node(ND_FUNCALL);
    set_print_callee(out, "print_str");
    out->args = arg;
    out->tok = tok;
    return out;
}

static Node* make_str_conversion(Node* arg, Class* klass, Function* method) {
    Node* conv = make_mcall(arg, klass, method, "__str__", 7);
    Class* str_class = find_class("str", 3);
    conv->type = str_class ? str_class->type : &ty_unknown;
    conv->tok = arg->tok;
    return conv;
}

static Node* make_putchar_call(int ch, Token* tok) {
    Node* out = create_node(ND_FUNCALL);
    out->name = "putchar";
    out->len = 7;
    Node* n = create_node(ND_NUM);
    n->val = ch;
    n->tok = tok;
    out->args = n;
    out->tok = tok;
    return out;
}

// [int] の値を専用経路で出す文
static Node* print_int_array_stmt(Node* arg) {
    Node* out = create_node(ND_FUNCALL);
    out->name = "__print_int_array_no_newline";
    out->len = sizeof("__print_int_array_no_newline") - 1;
    out->args = arg;
    out->func = find_callable(NULL, out->name, out->len);
    out->tok = arg->tok;
    return out;
}

// 標準の容器（Set など）の自動 __str__ は内部の関数値に行き着いて表示できない。
// 入口で判定して、利用者の行を指すエラーにする
static bool str_reaches_func(Type* t, int depth) {
    if (!t || depth > 8) return false;
    if (t->kind == TY_FUNC) return true;
    if (t->kind == TY_ARRAY) return str_reaches_func(t->elem, depth + 1);
    if (t->kind == TY_TUPLE) {
        for (int i = 0; i < t->count; i++) {
            if (str_reaches_func(t->elems[i], depth + 1)) return true;
        }
    }
    if (!type_is_value_class(t)) return false;
    Class* klass = class_of(t);
    Function* str = klass ? find_callable_arity(klass, "__str__", 7, 1) : NULL;
    if (!str || !str->is_auto_method || !str->from_prelude) return false;
    for (Field* f = klass->fields; f; f = f->next) {
        if (str_reaches_func(f->type, depth + 1)) return true;
    }
    return false;
}

// 整数を文字列にせず直接出せるか
static bool prints_int_directly(Type* at) {
    if (at->kind != TY_INT) return false;
    Class* klass = class_of(at);
    Function* method = klass ? find_callable_arity(klass, "__str__", 7, 1) : NULL;
    return method && can_print_int_directly(method);
}

static Node* make_print_int_call(Node* arg, Token* tok) {
    Node* out = create_node(ND_FUNCALL);
    out->name = "__rt_spell_print_int_nonl";
    out->len = (int)strlen(out->name);
    out->builtin = BUILTIN_PRINT_INT_NONL;
    out->args = arg;
    out->type = &ty_void;
    out->tok = tok;
    return out;
}

// print の値1個を文字列化する式を作る。
// [int] は呼び出し側が専用経路で扱う
static Node* print_value_conv_expr(Node* arg, Type* at) {
    if (at->kind == TY_TUPLE) {
        // タプルはネイティブに文字列化する
        return tuple_str_expr(arg, at, arg->tok);
    }
    if (at->kind == TY_INF) {
        return make_inf_str_call(arg);
    }
    if (at->kind == TY_FLOAT) {
        return make_float_str_call(arg);
    }
    Class* klass = NULL;
    Function* method = NULL;
    if (at->kind == TY_UNKNOWN) {
        error_node(arg, "型が分からない値は print できません");
    } else if (!(klass = class_of(at)) || !(method = find_callable_arity(klass, "__str__", 7, 1)) || str_reaches_func(at, 0)) {
        error_node(arg, "`%s`型の値は print できません", type_text(at));
    } else if (method->nparams != 1 || (method->return_type && method->return_type->kind != TY_UNKNOWN && !(method->return_type->kind == TY_CLASS && method->return_type->klass == find_class("str", 3)))) {
        error_node(arg, "クラス`%.*s`の`__str__`は引数を取らず、`str`を返す必要があります", klass->len, klass->name);
    }
    return make_str_conversion(arg, klass, method);
}

// print の値1個分の出力文を作る（[int] は専用経路、2次元配列は
// 1行ずつ改行、それ以外は文字列化して print_str で出す）
static bool is_2d_array(Type* t) {
    return t && t->kind == TY_ARRAY && t->elem
        && t->elem->kind == TY_ARRAY
        && !(t->elem->elem && t->elem->elem->kind == TY_ARRAY);
}

static Node* make_array_len_node(Node* arr, Token* tok) {
    Node* n = create_node(ND_LEN);
    n->left_child = arr;
    n->type = &ty_int;
    n->tok = tok;
    return n;
}

static Node* num_node(int64_t v, Token* tok);
static Node* int_binop_typed(BinOp op, Node* l, Node* r, Token* tok);
static Node* bool_binop_typed(BinOp op, Node* l, Node* r, Token* tok);
static Node* print_multi_value_stmt(Node* arg, Type* at);

// 2次元配列を1行ずつ改行して出す文（末尾の改行は呼び出し側が出す）
static Node* print_2d_array_stmt(Node* arg, Type* at) {
    Token* tok = arg->tok;
    int arr_off = tc_temp_slot();
    int i_off = tc_temp_slot();
    Node* head = NULL;
    Node** tail = &head;

    Node* asg_arr = tc_slot_assign(arr_off, arg, at, tok);
    asg_arr->slot_owns_temp = true;
    *tail = asg_arr;
    tail = &asg_arr->next;

    Node* asg_i = tc_slot_assign(i_off, num_node(0, tok), &ty_int, tok);
    *tail = asg_i;
    tail = &asg_i->next;

    Node* cond = bool_binop_typed(OP_LT,
        tc_slot_node(i_off, &ty_int, tok),
        make_array_len_node(tc_slot_node(arr_off, at, tok), tok), tok);

    Node* lhead = NULL;
    Node** ltail = &lhead;

    Node* if_nl = create_node(ND_IF);
    if_nl->cond = bool_binop_typed(OP_LT, num_node(0, tok), tc_slot_node(i_off, &ty_int, tok), tok);
    if_nl->then = make_putchar_call(10, tok);
    if_nl->tok = tok;
    if_nl->type = &ty_void;
    *ltail = if_nl;
    ltail = &if_nl->next;

    Node* row_idx = create_node(ND_INDEX);
    row_idx->left_child = tc_slot_node(arr_off, at, tok);
    row_idx->right_child = tc_slot_node(i_off, &ty_int, tok);
    row_idx->type = at->elem;
    row_idx->tok = tok;
    Node* row_stmt = print_multi_value_stmt(row_idx, at->elem);
    *ltail = row_stmt;
    ltail = &row_stmt->next;

    Node* inc = tc_slot_assign(i_off,
        int_binop_typed(OP_ADD, tc_slot_node(i_off, &ty_int, tok), num_node(1, tok), tok),
        &ty_int, tok);
    *ltail = inc;

    Node* lblk = create_node(ND_BLOCK);
    lblk->body = lhead;
    lblk->type = &ty_void;
    lblk->tok = tok;

    Node* loop = create_node(ND_WHILE);
    loop->cond = cond;
    loop->then = lblk;
    loop->tok = tok;
    loop->type = &ty_void;
    *tail = loop;

    Node* blk = create_node(ND_BLOCK);
    blk->body = head;
    blk->type = &ty_void;
    blk->tok = tok;
    return blk;
}

static Node* print_multi_value_stmt(Node* arg, Type* at) {
    if (prints_int_directly(at)) {
        return make_print_int_call(arg, arg->tok);
    }
    if (at->kind == TY_ARRAY && at->elem && at->elem->kind == TY_INT) {
        return print_int_array_stmt(arg);
    }
    if (is_2d_array(at)) {
        return print_2d_array_stmt(arg, at);
    }
    return make_print_str_call(print_value_conv_expr(arg, at), arg->tok);
}

// 名前つき引数の列の要素が、名前つき引数の形（対象が素の変数な
// 代入式）かどうか。parse は名前つき引数の後に置かれた位置引数も
// 並び順を保って同じ列へ繋ぐため（expr.c の parse_print_args）、
// 組み込み print では形で見分けてエラーにする
static bool print_named_shape(Node* na) {
    if (!na || na->kind != ND_ASSIGN || !na->left_child) {
        return false;
    }
    return na->left_child->kind == ND_LVAR
        || na->left_child->kind == ND_GVAR
        || na->left_child->kind == ND_CAPVAR;
}

// ---- タプル: ネイティブ式の組み立て ----
//
// タプルはコンパイラが直接扱う型なので、比較・ハッシュ・文字列化は
// 型検査が検査済みの式木へ書き換えて実現する（要素型が混在する
// ため、prelude のクラスには落とせない）。基底の値は一時スロットへ
// 退避して一度だけ評価し、要素読みは ND_TINDEX（検査済み形）で
// 組む。退避した値がフレッシュな実体（呼び出し結果など）の場合、
// その実体は式の評価後に解放されず残る（ND_CHAIN の退避と同じ扱い）

// 文字列リテラルノードを作って検査済みの形にする
static Node* str_lit_checked(Token* tok, const char* text, int len) {
    Node* lit = make_fixed_str_literal(tok, text, len);
    check_node(lit);
    return lit;
}

// 検査済みのタプル値 base から要素 i を読むノード
static Node* tuple_elem_read(Node* base, Type* tt, int i, Token* tok) {
    Node* n = create_node(ND_TINDEX);
    n->left_child = base;
    n->val = i;
    n->type = tt->elems[i];
    n->tok = tok;
    return n;
}

// str の `__add__` による連結（検査を通して組み立てる）
static Node* str_concat(Node* l, Node* r, Token* tok) {
    Node* b = create_node(ND_BINOP);
    b->op.binop = OP_ADD;
    b->left_child = l;
    b->right_child = r;
    b->tok = tok;
    check_node(b);
    return b;
}

// 型を確定済みにした int の二項演算ノード（ハッシュ合成用）
static Node* int_binop_typed(BinOp op, Node* l, Node* r, Token* tok) {
    Node* b = create_node(ND_BINOP);
    b->op.binop = op;
    b->left_child = l;
    b->right_child = r;
    b->type = &ty_int;
    b->tok = tok;
    return b;
}

static Node* num_node(int64_t v, Token* tok) {
    Node* n = create_node(ND_NUM);
    n->val = v;
    n->type = &ty_int;
    n->tok = tok;
    return n;
}

// 要素1つの文字列化: str はそのまま、inf は専用の変換、タプルは
// 再帰、それ以外は print と同じ変換規則に委ねる
static Node* elem_str_expr(Node* e, Type* et, Token* tok) {
    if (is_str_type(et)) {
        return e;
    }
    if (et && et->kind == TY_INF) {
        return make_inf_str_call(e);
    }
    if (et && et->kind == TY_TUPLE) {
        return tuple_str_expr(e, et, tok);
    }
    return print_value_conv_expr(e, et);
}

// タプルの文字列化: `(a, b)` の形（1要素は `(a,)`）
static Node* tuple_str_expr(Node* recv, Type* tt, Token* tok) {
    int off = tc_temp_slot();
    Class* str_class = find_class("str", 3);
    Function* add = str_class ? find_callable_arity(str_class, "__add__", 7, 2) : NULL;
    bool can_fuse = add && add->from_prelude && !find_callable(NULL, "str", 3);
    Node* acc = str_lit_checked(tok, "(", 1);
    for (int i = 0; i < tt->count; i++) {
        Node* base = i == 0 ? tc_slot_assign(off, recv, tt, tok)
                            : tc_slot_node(off, tt, tok);
        Node* er = tuple_elem_read(base, tt, i, tok);
        Node* part = elem_str_expr(er, tt->elems[i], tok);
        can_fuse = can_fuse && er->type->kind == TY_INT && part->func && part->func->from_prelude;
        acc = str_concat(acc, part, tok);
        if (i + 1 < tt->count) {
            acc = str_concat(acc, str_lit_checked(tok, ", ", 2), tok);
        } else if (tt->count == 1) {
            acc = str_concat(acc, str_lit_checked(tok, ",", 1), tok);
        }
    }
    acc = str_concat(acc, str_lit_checked(tok, ")", 1), tok);
    if (can_fuse && tt->count > 0) {
        // 整数だけのタプルは、f-string と同じ1回の確保で文字列化する。
        acc->fstr_parts = tt->count == 1 ? 4 : 2 * tt->count + 1;
    }
    return acc;
}

// inf 型の値のハッシュ: 内部表現の値をそのまま int として読む。int の
// __hash__ は値そのものなので、int と等しい値は同じハッシュになる
static Node* inf_hash_expr(Node* e, Token* tok) {
    Node* n = create_node(ND_TOINT);
    e->next = NULL;
    n->left_child = e;
    n->type = &ty_int;
    n->tok = tok;
    return n;
}

// 要素1つのハッシュ: タプルは再帰、inf は値そのもの、それ以外は
// `__hash__` のメソッド呼び出し（無ければタプルはハッシュできない）
static Node* elem_hash_expr(Node* e, Type* et, Token* tok) {
    if (et && et->kind == TY_TUPLE) {
        return tuple_hash_expr(e, et, tok);
    }
    if (et && et->kind == TY_INF) {
        return inf_hash_expr(e, tok);
    }
    Class* klass = class_of(et);
    Function* fn = klass ? find_callable_arity(klass, "__hash__", 8, 1) : NULL;
    if (!fn) {
        error_node(e, "型`%s`はハッシュできないため、このタプルは Dict のキーに使えません", type_text(et));
        return num_node(0, tok);
    }
    Node* call = make_mcall(e, klass, fn, "__hash__", 8);
    call->tok = tok;
    call->type = &ty_int;
    return call;
}

// タプルのハッシュ: prelude の Array.__hash__ と同じ合成式
// （h = 5381 から始め、要素ごとに h = h * 1000000007 + 要素ハッシュ）。
// 乗数が小さいと座標のような狭い範囲の組が同じ値に重なる。
// あふれは巻き戻す（debug でも停止しない）
static Node* tuple_hash_expr(Node* recv, Type* tt, Token* tok) {
    int off = tc_temp_slot();
    Node* acc = num_node(5381, tok);
    for (int i = 0; i < tt->count; i++) {
        Node* base = i == 0 ? tc_slot_assign(off, recv, tt, tok)
                            : tc_slot_node(off, tt, tok);
        Node* er = tuple_elem_read(base, tt, i, tok);
        Node* eh = elem_hash_expr(er, tt->elems[i], tok);
        acc = int_binop_typed(OP_WADD,
            int_binop_typed(OP_WMUL, acc, num_node(1000000007, tok), tok), eh, tok);
    }
    return acc;
}

// 型を確定済みにした bool の二項演算ノード（比較の組み立て用）
static Node* bool_binop_typed(BinOp op, Node* l, Node* r, Token* tok) {
    Node* b = create_node(ND_BINOP);
    b->op.binop = op;
    b->left_child = l;
    b->right_child = r;
    b->type = bool_type();
    b->tok = tok;
    return b;
}

// タプル比較の組み立て文脈: 両辺は最初の要素読みで退避代入し、
// 以後はスロット読みで参照する（評価順は木の左から右なので、
// 組み立て順と評価順が一致する）
typedef struct {
    Node* lassign;
    Node* rassign;
    int loff;
    int roff;
    Type* tt;
    Token* tok;
    bool lused;
    bool rused;
} TupleCmpCtx;

static Node* tctx_lbase(TupleCmpCtx* c) {
    if (!c->lused) {
        c->lused = true;
        return c->lassign;
    }
    return tc_slot_node(c->loff, c->tt, c->tok);
}

static Node* tctx_rbase(TupleCmpCtx* c) {
    if (!c->rused) {
        c->rused = true;
        return c->rassign;
    }
    return tc_slot_node(c->roff, c->tt, c->tok);
}

// 要素 i の比較の葉（検査を通して組み立てる。要素がタプルや
// クラスなら、その型の比較へ再帰的に書き換わる）
static Node* tuple_elem_cmp(TupleCmpCtx* c, BinOp op, int i) {
    Node* b = create_node(ND_BINOP);
    b->op.binop = op;
    b->left_child = tuple_elem_read(tctx_lbase(c), c->tt, i, c->tok);
    b->right_child = tuple_elem_read(tctx_rbase(c), c->tt, i, c->tok);
    b->tok = c->tok;
    check_node(b);
    return b;
}

// 辞書順の木: lt(i) または（eq(i) かつ残りの比較）。le のときは
// 最後の要素だけ <= で比べる
static Node* tuple_lex_tree(TupleCmpCtx* c, int i, bool le) {
    if (i == c->tt->count - 1) {
        return tuple_elem_cmp(c, le ? OP_LE : OP_LT, i);
    }
    Node* lt = tuple_elem_cmp(c, OP_LT, i);
    Node* eq = tuple_elem_cmp(c, OP_EQ, i);
    Node* rest = tuple_lex_tree(c, i + 1, le);
    return bool_binop_typed(OP_OR, lt,
        bool_binop_typed(OP_AND, eq, rest, c->tok), c->tok);
}

// タプル同士（またはタプルと他型）の二項演算。比較は要素ごとの
// 比較の木へノード自体を書き換える。それ以外の演算子は無い
static Type* check_tuple_binop(Node* node, Type* lt, Type* rt) {
    BinOp op = node->op.binop;
    if (op != OP_EQ && op != OP_NE && op != OP_LT && op != OP_LE) {
        error_node(node, "`%s`型と`%s`型の値に演算子`%s`は使えません", type_text(lt), type_text(rt), op_text(op));
        return lt->kind == TY_TUPLE ? lt : rt;
    }
    if (lt->kind != TY_TUPLE || rt->kind != TY_TUPLE) {
        if (lt->kind == TY_UNKNOWN || rt->kind == TY_UNKNOWN) {
            return bool_type();
        }
        eq_type_error(node, lt, rt);
        return bool_type();
    }
    if (lt->count != rt->count
            || (!type_equals(lt, rt) && !type_has_unknown(lt) && !type_has_unknown(rt))) {
        eq_type_error(node, lt, rt);
        return bool_type();
    }
    TupleCmpCtx c;
    c.loff = tc_temp_slot();
    c.roff = tc_temp_slot();
    c.tt = lt;
    c.tok = node->tok;
    c.lused = false;
    c.rused = false;
    c.lassign = tc_slot_assign(c.loff, node->left_child, lt, node->tok);
    c.rassign = tc_slot_assign(c.roff, node->right_child, rt, node->tok);
    Node* tree;
    if (op == OP_EQ || op == OP_NE) {
        BinOp leafop = op == OP_EQ ? OP_EQ : OP_NE;
        BinOp join = op == OP_EQ ? OP_AND : OP_OR;
        tree = tuple_elem_cmp(&c, leafop, 0);
        for (int i = 1; i < lt->count; i++) {
            tree = bool_binop_typed(join, tree, tuple_elem_cmp(&c, leafop, i), node->tok);
        }
    } else {
        tree = tuple_lex_tree(&c, 0, op == OP_LE);
    }
    Node* nxt = node->next;
    *node = *tree;
    node->next = nxt;
    return bool_type();
}

// ---- debug() の構造表示 ----

static bool is_class_named(Class* klass, const char* name) {
    if (!klass) return false;
    Class* base = klass->origin ? klass->origin : klass;
    size_t n = strlen(name);
    return base->len == (int)n && !memcmp(base->name, name, n);
}

static Field* find_field_by_name(Class* klass, const char* name) {
    if (!klass) return NULL;
    size_t n = strlen(name);
    for (Field* f = klass->fields; f; f = f->next) {
        if (f->len == (int)n && !memcmp(f->name, name, n)) return f;
    }
    return NULL;
}

static Node* make_field_read(Node* obj, Class* klass, Field* f, Token* tok) {
    Node* m = create_node(ND_MEMBER);
    m->left_child = obj;
    m->name = f->name;
    m->len = f->len;
    m->klass = klass;
    m->offset = f->offset;
    m->type = f->type;
    m->tok = tok;
    return m;
}

static Node* make_eprint_str_call(Node* arg, Token* tok) {
    Node* out = create_node(ND_FUNCALL);
    out->name = "__eprint_str";
    out->len = 12;
    out->args = arg;
    out->func = find_callable(NULL, "__eprint_str", 12);
    out->type = &ty_void;
    out->tok = tok;
    return out;
}

static Node* make_eprint_lit(const char* text, int len, Token* tok) {
    return make_eprint_str_call(str_lit_checked(tok, text, len), tok);
}

static void emit_stmt(Node*** tail, Node* s) {
    **tail = s;
    *tail = &s->next;
}

static bool is_debug_literal(Node* n) {
    if (!n) return false;
    switch (n->kind) {
        case ND_NUM:
        case ND_BOOL:
        case ND_ARRAY:
        case ND_TUPLE:
        case ND_FSTR:
            return true;
        default:
            break;
    }
    if (n->lit_id > 0) return true;
    if (n->tok && n->tok->kind == TK_IDENT && n->tok->len == 3 && !memcmp(n->tok->str, "INF", 3)) {
        return true;
    }
    return false;
}

static Node* make_debug_str_call(Node* arg, Token* tok) {
    Node* out = create_node(ND_FUNCALL);
    out->name = "__debug_str";
    out->len = 11;
    out->args = arg;
    out->func = find_callable(NULL, "__debug_str", 11);
    Class* str_class = find_class("str", 3);
    out->type = str_class ? str_class->type : &ty_unknown;
    out->tok = tok;
    return out;
}

static void debug_emit_value(Node* val, Type* at, Token* tok, Node*** tail,
                             Class** active, int depth);

// 配列（[T]）を `[e0, e1, ...]` で stderr へ出す（先頭 len 個のみ）
static void debug_emit_array_prefix(Node* arr_expr, Type* arr_ty, Node* len_expr,
                                    Token* tok, Node*** tail,
                                    const char* open, const char* close,
                                    Class** active, int depth) {
    int arr_off = tc_temp_slot();
    int len_off = tc_temp_slot();
    int i_off = tc_temp_slot();
    emit_stmt(tail, tc_slot_assign(arr_off, arr_expr, arr_ty, tok));
    emit_stmt(tail, tc_slot_assign(len_off, len_expr, &ty_int, tok));
    emit_stmt(tail, tc_slot_assign(i_off, num_node(0, tok), &ty_int, tok));
    emit_stmt(tail, make_eprint_lit(open, (int)strlen(open), tok));

    Node* lhead = NULL;
    Node** ltail = &lhead;

    Node* if_sep = create_node(ND_IF);
    if_sep->cond = bool_binop_typed(OP_LT, num_node(0, tok), tc_slot_node(i_off, &ty_int, tok), tok);
    if_sep->then = make_eprint_lit(", ", 2, tok);
    if_sep->tok = tok;
    if_sep->type = &ty_void;
    emit_stmt(&ltail, if_sep);

    Node* idx = create_node(ND_INDEX);
    idx->left_child = tc_slot_node(arr_off, arr_ty, tok);
    idx->right_child = tc_slot_node(i_off, &ty_int, tok);
    idx->type = arr_ty->elem;
    idx->tok = tok;
    debug_emit_value(idx, arr_ty->elem, tok, &ltail, active, depth);

    emit_stmt(&ltail, tc_slot_assign(i_off,
        int_binop_typed(OP_ADD, tc_slot_node(i_off, &ty_int, tok), num_node(1, tok), tok),
        &ty_int, tok));

    Node* lblk = create_node(ND_BLOCK);
    lblk->body = lhead;
    lblk->type = &ty_void;
    lblk->tok = tok;

    Node* loop = create_node(ND_WHILE);
    loop->cond = bool_binop_typed(OP_LT, tc_slot_node(i_off, &ty_int, tok),
                                  tc_slot_node(len_off, &ty_int, tok), tok);
    loop->then = lblk;
    loop->tok = tok;
    loop->type = &ty_void;
    emit_stmt(tail, loop);
    emit_stmt(tail, make_eprint_lit(close, (int)strlen(close), tok));
}

static void debug_emit_value(Node* val, Type* at, Token* tok, Node*** tail,
                             Class** active, int depth) {
    if (!at || at->kind == TY_UNKNOWN) {
        error_node(val, "型が分からない値は debug できません");
        return;
    }
    if (at->kind == TY_FLOAT) {
        emit_stmt(tail, make_eprint_str_call(make_float_str_call(val), tok));
        return;
    }
    if (at->kind == TY_INF) {
        emit_stmt(tail, make_eprint_str_call(make_inf_str_call(val), tok));
        return;
    }
    if (at->kind == TY_FUNC) {
        // 式に副作用がある場合に備えて評価だけ通す
        if (val->kind != ND_LVAR && val->kind != ND_GVAR && val->kind != ND_CAPVAR) {
            int f_off = tc_temp_slot();
            emit_stmt(tail, tc_slot_assign(f_off, val, at, tok));
        }
        emit_stmt(tail, make_eprint_lit("<fn>", 4, tok));
        return;
    }
    if (at->kind == TY_TUPLE) {
        int off = tc_temp_slot();
        emit_stmt(tail, tc_slot_assign(off, val, at, tok));
        emit_stmt(tail, make_eprint_lit("(", 1, tok));
        for (int i = 0; i < at->count; i++) {
            if (i > 0) emit_stmt(tail, make_eprint_lit(", ", 2, tok));
            Node* er = tuple_elem_read(tc_slot_node(off, at, tok), at, i, tok);
            debug_emit_value(er, at->elems[i], tok, tail, active, depth);
        }
        if (at->count == 1) emit_stmt(tail, make_eprint_lit(",", 1, tok));
        emit_stmt(tail, make_eprint_lit(")", 1, tok));
        return;
    }
    if (at->kind == TY_ARRAY) {
        int arr_off = tc_temp_slot();
        emit_stmt(tail, tc_slot_assign(arr_off, val, at, tok));
        debug_emit_array_prefix(tc_slot_node(arr_off, at, tok), at,
            make_array_len_node(tc_slot_node(arr_off, at, tok), tok),
            tok, tail, "[", "]", active, depth);
        return;
    }
    if (is_str_type(at)) {
        emit_stmt(tail, make_eprint_str_call(make_debug_str_call(val, tok), tok));
        return;
    }
    Class* klass = class_of(at);
    if (!klass) {
        error_node(val, "`%s`型の値は debug できません", type_text(at));
        return;
    }
    // int / char / bool / mint99 / mint17 / frac / Pos は既存の __str__ が分かりやすい
    if (at->kind == TY_INT || at->kind == TY_CHAR
            || class_has_lang(klass, "bool")
            || is_class_named(klass, "mint99")
            || is_class_named(klass, "mint17")
            || is_class_named(klass, "frac")) {
        Function* m = find_callable_arity(klass, "__str__", 7, 1);
        if (m) {
            emit_stmt(tail, make_eprint_str_call(make_str_conversion(val, klass, m), tok));
            return;
        }
    }
    if (class_has_lang(klass, "pos")) {
        Field* fx = find_field_by_name(klass, "x");
        Field* fy = find_field_by_name(klass, "y");
        Field* fz = find_field_by_name(klass, "z");
        if (fx && fy) {
            int p_off = tc_temp_slot();
            emit_stmt(tail, tc_slot_assign(p_off, val, at, tok));
            emit_stmt(tail, make_eprint_lit("{", 1, tok));
            debug_emit_value(make_field_read(tc_slot_node(p_off, at, tok), klass, fx, tok),
                             fx->type, tok, tail, active, depth);
            emit_stmt(tail, make_eprint_lit(", ", 2, tok));
            debug_emit_value(make_field_read(tc_slot_node(p_off, at, tok), klass, fy, tok),
                             fy->type, tok, tail, active, depth);
            if (fz && fz->type && !fz->guard) {
                emit_stmt(tail, make_eprint_lit(", ", 2, tok));
                debug_emit_value(make_field_read(tc_slot_node(p_off, at, tok), klass, fz, tok),
                                 fz->type, tok, tail, active, depth);
            } else if (fz && klass->targ_count >= 1 && klass->targs[0]
                       && klass->targs[0]->kind == TY_NUM && klass->targs[0]->val == 3) {
                emit_stmt(tail, make_eprint_lit(", ", 2, tok));
                debug_emit_value(make_field_read(tc_slot_node(p_off, at, tok), klass, fz, tok),
                                 fz->type, tok, tail, active, depth);
            }
            emit_stmt(tail, make_eprint_lit("}", 1, tok));
            return;
        }
    }
    if (class_has_lang(klass, "range")) {
        Field* flo = find_field_by_name(klass, "lo");
        Field* fhi = find_field_by_name(klass, "hi");
        Field* fincl = find_field_by_name(klass, "incl");
        if (flo && fhi && fincl) {
            int r_off = tc_temp_slot();
            emit_stmt(tail, tc_slot_assign(r_off, val, at, tok));
            debug_emit_value(make_field_read(tc_slot_node(r_off, at, tok), klass, flo, tok),
                             &ty_int, tok, tail, active, depth);
            Node* if_incl = create_node(ND_IF);
            if_incl->cond = bool_binop_typed(OP_NE,
                make_field_read(tc_slot_node(r_off, at, tok), klass, fincl, tok),
                num_node(0, tok), tok);
            if_incl->then = make_eprint_lit("..=", 3, tok);
            if_incl->els = make_eprint_lit("..", 2, tok);
            if_incl->tok = tok;
            if_incl->type = &ty_void;
            emit_stmt(tail, if_incl);
            debug_emit_value(make_field_read(tc_slot_node(r_off, at, tok), klass, fhi, tok),
                             &ty_int, tok, tail, active, depth);
            return;
        }
    }
    if (class_has_lang(klass, "dict")) {
        Function* keys_fn = find_callable_arity(klass, "keys", 4, 1);
        Function* get_fn = find_callable_arity(klass, "__getitem__", 11, 2);
        if (keys_fn && get_fn && keys_fn->return_type && keys_fn->return_type->kind == TY_ARRAY) {
            Type* k_ty = keys_fn->return_type->elem;
            Type* v_ty = get_fn->return_type;
            Type* ks_ty = keys_fn->return_type;
            int d_off = tc_temp_slot();
            int ks_off = tc_temp_slot();
            int i_off = tc_temp_slot();
            emit_stmt(tail, tc_slot_assign(d_off, val, at, tok));
            emit_stmt(tail, tc_slot_assign(ks_off,
                make_mcall(tc_slot_node(d_off, at, tok), klass, keys_fn, "keys", 4),
                ks_ty, tok));
            emit_stmt(tail, tc_slot_assign(i_off, num_node(0, tok), &ty_int, tok));
            emit_stmt(tail, make_eprint_lit("{", 1, tok));

            Node* lhead = NULL;
            Node** ltail = &lhead;
            Node* if_sep = create_node(ND_IF);
            if_sep->cond = bool_binop_typed(OP_LT, num_node(0, tok), tc_slot_node(i_off, &ty_int, tok), tok);
            if_sep->then = make_eprint_lit(", ", 2, tok);
            if_sep->tok = tok;
            if_sep->type = &ty_void;
            emit_stmt(&ltail, if_sep);

            int k_off = tc_temp_slot();
            Node* k_idx = create_node(ND_INDEX);
            k_idx->left_child = tc_slot_node(ks_off, ks_ty, tok);
            k_idx->right_child = tc_slot_node(i_off, &ty_int, tok);
            k_idx->type = k_ty;
            k_idx->tok = tok;
            emit_stmt(&ltail, tc_slot_assign(k_off, k_idx, k_ty, tok));

            debug_emit_value(tc_slot_node(k_off, k_ty, tok), k_ty, tok, &ltail, active, depth);
            emit_stmt(&ltail, make_eprint_lit(": ", 2, tok));

            Node* get_call = make_mcall(tc_slot_node(d_off, at, tok), klass, get_fn, "__getitem__", 11);
            get_call->args = tc_slot_node(k_off, k_ty, tok);
            get_call->type = v_ty;
            get_call->tok = tok;
            debug_emit_value(get_call, v_ty, tok, &ltail, active, depth);

            emit_stmt(&ltail, tc_slot_assign(i_off,
                int_binop_typed(OP_ADD, tc_slot_node(i_off, &ty_int, tok), num_node(1, tok), tok),
                &ty_int, tok));

            Node* lblk = create_node(ND_BLOCK);
            lblk->body = lhead;
            lblk->type = &ty_void;
            lblk->tok = tok;

            Node* loop = create_node(ND_WHILE);
            loop->cond = bool_binop_typed(OP_LT, tc_slot_node(i_off, &ty_int, tok),
                make_array_len_node(tc_slot_node(ks_off, ks_ty, tok), tok), tok);
            loop->then = lblk;
            loop->tok = tok;
            loop->type = &ty_void;
            emit_stmt(tail, loop);
            emit_stmt(tail, make_eprint_lit("}", 1, tok));
            return;
        }
    }
    if (class_has_lang(klass, "set")) {
        Field* fdata = find_field_by_name(klass, "data");
        Class* dklass = (fdata && fdata->type) ? class_of(fdata->type) : NULL;
        Function* keys_fn = dklass ? find_callable_arity(dklass, "keys", 4, 1) : NULL;
        if (fdata && dklass && keys_fn && keys_fn->return_type && keys_fn->return_type->kind == TY_ARRAY) {
            Type* ks_ty = keys_fn->return_type;
            int ks_off = tc_temp_slot();
            Node* data_read = make_field_read(val, klass, fdata, tok);
            Node* keys_call = make_mcall(data_read, dklass, keys_fn, "keys", 4);
            keys_call->type = ks_ty;
            keys_call->tok = tok;
            emit_stmt(tail, tc_slot_assign(ks_off, keys_call, ks_ty, tok));
            debug_emit_array_prefix(tc_slot_node(ks_off, ks_ty, tok), ks_ty,
                make_array_len_node(tc_slot_node(ks_off, ks_ty, tok), tok),
                tok, tail, "Set{", "}", active, depth);
            return;
        }
    }
    if (class_has_lang(klass, "deque")) {
        Function* to_arr_fn = find_callable_arity(klass, "to_array", 8, 1);
        if (to_arr_fn && to_arr_fn->return_type && to_arr_fn->return_type->kind == TY_ARRAY) {
            Type* arr_ty = to_arr_fn->return_type;
            int arr_off = tc_temp_slot();
            Node* call = make_mcall(val, klass, to_arr_fn, "to_array", 8);
            call->type = arr_ty;
            call->tok = tok;
            emit_stmt(tail, tc_slot_assign(arr_off, call, arr_ty, tok));
            debug_emit_array_prefix(tc_slot_node(arr_off, arr_ty, tok), arr_ty,
                make_array_len_node(tc_slot_node(arr_off, arr_ty, tok), tok),
                tok, tail, "Deque[", "]", active, depth);
            return;
        }
    }
    if (class_has_lang(klass, "heap")) {
        Field* fa = find_field_by_name(klass, "_a");
        Field* fn = find_field_by_name(klass, "_n");
        if (fa && fn && fa->type && fa->type->kind == TY_ARRAY) {
            int h_off = tc_temp_slot();
            emit_stmt(tail, tc_slot_assign(h_off, val, at, tok));
            debug_emit_array_prefix(
                make_field_read(tc_slot_node(h_off, at, tok), klass, fa, tok),
                fa->type,
                make_field_read(tc_slot_node(h_off, at, tok), klass, fn, tok),
                tok, tail, "Heap[", "]", active, depth);
            return;
        }
    }
    // サイクル防止（自己参照クラスなど）
    for (int i = 0; i < depth; i++) {
        if (active[i] == klass) {
            emit_stmt(tail, make_eprint_lit("<...>", 5, tok));
            return;
        }
    }
    // 自作クラスなど一般のクラス: ClassName{field1: val1, field2: val2}
    // klass->fields は宣言と逆順なので配列に集めて正順で出す
    int nfields = 0;
    for (Field* f = klass->fields; f; f = f->next) nfields++;
    Field** flist = nfields > 0 ? malloc(sizeof(Field*) * nfields) : NULL;
    int fi = nfields;
    for (Field* f = klass->fields; f; f = f->next) {
        flist[--fi] = f;
    }
    int c_off = tc_temp_slot();
    emit_stmt(tail, tc_slot_assign(c_off, val, at, tok));
    emit_stmt(tail, make_eprint_lit(klass->name, klass->len, tok));
    emit_stmt(tail, make_eprint_lit("{", 1, tok));
    if (depth < 16) active[depth] = klass;
    bool first = true;
    for (int i = 0; i < nfields; i++) {
        Field* f = flist[i];
        if (f->guard) continue;
        if (!first) emit_stmt(tail, make_eprint_lit(", ", 2, tok));
        first = false;
        emit_stmt(tail, make_eprint_lit(f->name, f->len, tok));
        emit_stmt(tail, make_eprint_lit(": ", 2, tok));
        debug_emit_value(make_field_read(tc_slot_node(c_off, at, tok), klass, f, tok),
                         f->type, tok, tail, active, depth < 16 ? depth + 1 : depth);
    }
    emit_stmt(tail, make_eprint_lit("}", 1, tok));
    free(flist);
}

static Type* check_debug_call(Node* node) {
    if (!node->args) {
        error_node(node, "`debug`には出力する値が1個以上必要です");
        return &ty_unknown;
    }
    // 引数を切り離して検査する
    int nargs = 0;
    for (Node* a = node->args; a; a = a->next) nargs++;
    Node** args = malloc(sizeof(Node*) * nargs);
    Type** arg_types = malloc(sizeof(Type*) * nargs);
    bool* is_lit = malloc(sizeof(bool) * nargs);
    int idx = 0;
    for (Node* a = node->args; a;) {
        Node* nx = a->next;
        a->next = NULL;
        args[idx] = a;
        is_lit[idx] = is_debug_literal(a);
        idx++;
        a = nx;
    }
    for (int i = 0; i < nargs; i++) {
        arg_types[i] = check_node(args[i]);
        reject_void_value(args[i], arg_types[i]);
        if (arg_types[i]->kind == TY_UNKNOWN) {
            error_node(args[i], "型が分からない値は debug できません");
        }
    }
    if (!spell_debug_mode) {
        // submit モード: 型検査だけ行い、呼び出しと引数の評価は省略する
        Node* prev = NULL;
        for (int i = 0; i < nargs; i++) {
            if (prev) prev->next = args[i];
            else node->args = args[i];
            prev = args[i];
        }
        node->debug_call = true;
        free(args);
        free(arg_types);
        free(is_lit);
        return &ty_void;
    }
    node->args = NULL;
    Node* head = NULL;
    Node** tail = &head;
    Class* active[16];
    for (int i = 0; i < nargs; i++) {
        if (i > 0) emit_stmt(&tail, make_eprint_lit("  ", 2, node->tok));
        if (!is_lit[i] && args[i]->debug_label && args[i]->debug_label_len > 0) {
            emit_stmt(&tail, make_eprint_lit(args[i]->debug_label, args[i]->debug_label_len, node->tok));
            emit_stmt(&tail, make_eprint_lit(" = ", 3, node->tok));
        }
        debug_emit_value(args[i], arg_types[i], node->tok, &tail, active, 0);
    }
    emit_stmt(&tail, make_eprint_lit("\n", 1, node->tok));
    free(args);
    free(arg_types);
    free(is_lit);
    node->kind = ND_BLOCK;
    node->body = head;
    node->type = &ty_void;
    return &ty_void;
}

// 位置引数が2個以上、または名前つき引数（sep / end）がある
static void add_str_drop(DropVar** drops, int off, Type* str_type) {
    DropVar* dv = calloc(1, sizeof(DropVar));
    dv->offset = off;
    dv->type = str_type;
    dv->next = *drops;
    *drops = dv;
}

// 組み込み print の呼び出し。各値を文字列化して print_str で
// 出し、値の間には sep（既定は空白1文字）、最後には end
// （既定は改行）を出す ND_BLOCK へ書き換える。オプションが
// ある場合は、全ての引数式（値・sep・end）をソース順に一時
// スロットへ1回ずつ評価してから出力する（Python の print と
// 同じく、引数の評価が全て終わってから出力が始まる）
static Type* check_print_multi(Node* node) {
    Class* str_class = find_class("str", 3);
    Type* str_ty = str_class ? str_class->type : &ty_unknown;
    // 引数は先に切り離して配列に集める。繋がったままだと、変換で
    // 作った呼び出しの引数列が次の引数まで辿り、次の引数が二重に
    // 評価されてしまうため
    int nargs = 0;
    for (Node* a = node->args; a; a = a->next) {
        nargs++;
    }
    Node** args = malloc(sizeof(Node*) * (nargs > 0 ? nargs : 1));
    Type** arg_types = malloc(sizeof(Type*) * (nargs > 0 ? nargs : 1));
    int nai = 0;
    for (Node* a = node->args; a;) {
        Node* nx = a->next;
        a->next = NULL;
        args[nai++] = a;
        a = nx;
    }
    node->args = NULL;
    // 名前つき引数の検証と値の検査。書かれた順も控える（評価を
    // ソース順に行うため）
    Node* sep_value = NULL;
    Node* end_value = NULL;
    Node* named_values[2];
    bool named_is_end[2];
    int n_named_values = 0;
    for (Node* na = node->named_args; na; na = na->next) {
        if (!print_named_shape(na)) {
            // 名前つき引数の後に置かれた位置引数（parse が並びを
            // 保って繋いだもの）。組み込み print では書けない
            error_node(na, "名前つき引数の後に位置引数は書けません");
            continue;
        }
        Node* target = na->left_child;
        Node* value = na->right_child;
        value->next = NULL;
        bool is_sep = target && target->len == 3 && !memcmp(target->name, "sep", 3);
        bool is_end = target && target->len == 3 && !memcmp(target->name, "end", 3);
        if (!is_sep && !is_end) {
            error_node(na, "`print`で使える名前つき引数は`sep`と`end`だけですが、`%.*s`が指定されています",
                       target ? target->len : 0, target ? target->name : "");
            continue;
        }
        Node** slot = is_sep ? &sep_value : &end_value;
        if (*slot) {
            error_node(na, "名前つき引数`%.*s`が2回指定されています", target->len, target->name);
            continue;
        }
        Type* vt = check_node(value);
        reject_void_value(value, vt);
        if (!is_str_type(vt)) {
            error_node(value, "名前つき引数`%.*s`には`str`が必要ですが、`%s`が指定されています",
                       target->len, target->name, type_text(vt));
        }
        *slot = value;
        named_values[n_named_values] = value;
        named_is_end[n_named_values] = is_end;
        n_named_values++;
    }
    node->named_args = NULL;
    if (nargs == 0) {
        error_node(node, "`print`には出力する値が1個以上必要です");
        free(args);
        free(arg_types);
        return &ty_unknown;
    }
    for (int i = 0; i < nargs; i++) {
        arg_types[i] = check_node(args[i]);
        reject_void_value(args[i], arg_types[i]);
    }
    // 出力文の組み立て
    Node* head = NULL;
    Node** tail = &head;
    if (sep_value || end_value) {
        // オプションがある場合: 全ての引数式をソース順（値の式、
        // 次に sep・end の書かれた順）に一時スロットへ1回ずつ
        // 評価してから、スロットを読みながら出力する。値の退避は
        // 「値の式とその文字列化まで」を str のスロットへ入れる形に
        // する（[int] は文字列化が専用経路の出力そのものなので、
        // 配列の値そのものを退避する）。クラスの実体そのものを
        // 無名スロットへ入れると、後段の生成一時値解析（gen_stash）
        // がメソッドレシーバ読みを「文内の使い捨て一時値」と誤認し
        // てドロップを二重に登録するため、文字列化した結果を退避
        // する
        int* val_offs = malloc(sizeof(int) * (nargs > 0 ? nargs : 1));
        bool* val_is_iarr = malloc(sizeof(bool) * (nargs > 0 ? nargs : 1));
        bool* val_is_int = malloc(sizeof(bool) * (nargs > 0 ? nargs : 1));
        int sep_off = -1;
        int end_off = -1;
        // str のスロットは無名なので、出力の後の解放はここで登録する
        DropVar* str_drops = NULL;
        for (int i = 0; i < nargs; i++) {
            val_offs[i] = tc_temp_slot();
            val_is_iarr[i] = (arg_types[i]->kind == TY_ARRAY
                && arg_types[i]->elem && arg_types[i]->elem->kind == TY_INT)
                || is_2d_array(arg_types[i]);
            val_is_int[i] = prints_int_directly(arg_types[i]);
            Node* asg;
            if (val_is_int[i]) {
                asg = tc_slot_assign(val_offs[i], args[i], arg_types[i], args[i]->tok);
            } else if (val_is_iarr[i]) {
                asg = tc_slot_assign(val_offs[i], bind_copy(args[i], arg_types[i]),
                                     arg_types[i], args[i]->tok);
                asg->slot_owns_temp = true;
            } else {
                asg = tc_slot_assign(val_offs[i],
                                     print_value_conv_expr(args[i], arg_types[i]),
                                     str_ty, args[i]->tok);
                add_str_drop(&str_drops, val_offs[i], str_ty);
            }
            *tail = asg;
            tail = &asg->next;
        }
        for (int k = 0; k < n_named_values; k++) {
            int off = tc_temp_slot();
            Node* value = named_values[k];
            // リテラルは不滅。それ以外は `__str__`（自身を共有して返す）を
            // 通してスロットに共有を持たせる
            if (value->lit_id <= 0) {
                value = print_value_conv_expr(value, str_ty);
                add_str_drop(&str_drops, off, str_ty);
            }
            Node* asg = tc_slot_assign(off, value, str_ty, node->tok);
            *tail = asg;
            tail = &asg->next;
            if (named_is_end[k]) {
                end_off = off;
            } else {
                sep_off = off;
            }
        }
        for (int i = 0; i < nargs; i++) {
            if (i > 0) {
                Node* sep_stmt = sep_value
                    ? make_print_str_call(tc_slot_node(sep_off, str_ty, node->tok), node->tok)
                    : make_putchar_call(32, node->tok);
                *tail = sep_stmt;
                tail = &sep_stmt->next;
            }
            Node* stmt;
            if (val_is_iarr[i] && is_2d_array(arg_types[i])) {
                stmt = print_2d_array_stmt(tc_slot_node(val_offs[i], arg_types[i], args[i]->tok), arg_types[i]);
            } else if (val_is_iarr[i]) {
                stmt = print_int_array_stmt(tc_slot_node(val_offs[i], arg_types[i], args[i]->tok));
            } else if (val_is_int[i]) {
                stmt = make_print_int_call(tc_slot_node(val_offs[i], arg_types[i], args[i]->tok), args[i]->tok);
            } else {
                stmt = make_print_str_call(tc_slot_node(val_offs[i], str_ty, args[i]->tok), args[i]->tok);
            }
            *tail = stmt;
            tail = &stmt->next;
        }
        Node* end_stmt = end_value
            ? make_print_str_call(tc_slot_node(end_off, str_ty, node->tok), node->tok)
            : make_putchar_call(10, node->tok);
        *tail = end_stmt;
        node->scope_drops = str_drops;
        free(val_offs);
        free(val_is_iarr);
        free(val_is_int);
    } else {
        // オプションなし: 従来どおり、値の式をそのまま出力する
        for (int i = 0; i < nargs; i++) {
            if (i > 0) {
                Node* sep_stmt = make_putchar_call(32, node->tok);
                *tail = sep_stmt;
                tail = &sep_stmt->next;
            }
            Node* stmt = print_multi_value_stmt(args[i], arg_types[i]);
            *tail = stmt;
            tail = &stmt->next;
        }
        Node* end_stmt = make_putchar_call(10, node->tok);
        *tail = end_stmt;
    }
    free(args);
    free(arg_types);
    node->kind = ND_BLOCK;
    node->body = head;
    node->type = &ty_void;
    return &ty_void;
}

// 動的な部分は読み側で退避し、書き込み側は退避済みの値を使う。
static Node* change_extreme_save(Node** expr) {
    Node* value = *expr;
    int off = tc_temp_slot();
    *expr = proj_slot_assign(off, value, value->type, value->tok);
    return tc_slot_node(off, value->type, value->tok);
}

// 添え字は退避し、配列への経路は更新時に辿り直す。候補の評価中に
// 配列が再配置されても、古い要素アドレスを使わない。
static Node* change_extreme_store_place(Node** expr) {
    Node* read = *expr;
    if (!is_place_expr(read)) {
        return change_extreme_save(expr);
    }
    Node* store = create_node(read->kind);
    *store = *read;
    if (read->kind == ND_INDEX) {
        store->left_child = change_extreme_store_place(&read->left_child);
        if (read->right_child->kind != ND_NUM) {
            store->right_child = change_extreme_save(&read->right_child);
        }
    } else if (read->kind == ND_MEMBER || read->kind == ND_UNARY) {
        store->left_child = change_extreme_save(&read->left_child);
    }
    return store;
}

// 読み書きで書き換えられる場所の背骨を複製する。動的な部分は
// exchange_stage_place で確保したスロットだけを読む。
static Node* exchange_copy_place(Node* place) {
    Node* copy = create_node(place->kind);
    *copy = *place;
    copy->next = NULL;
    if (place->kind == ND_INDEX || place->kind == ND_MEMBER || place->kind == ND_UNARY) {
        copy->left_child = exchange_copy_place(place->left_child);
        if (place->kind == ND_INDEX) {
            copy->right_child = exchange_copy_place(place->right_child);
        }
    }
    return copy;
}

static Node* exchange_save(Node* value, Node*** tail) {
    int offset = tc_temp_slot();
    **tail = proj_slot_assign(offset, value, value->type, value->tok);
    *tail = &(**tail)->next;
    return tc_slot_node(offset, value->type, value->tok);
}

static Node* exchange_save_receiver(Node* value, Node*** tail, Node* block) {
    // 括弧なしのメソッドも通常の呼び出しとして退避し、戻り値の
    // 所有を Drop が同じ方法で判定できるようにする。
    if (value->kind == ND_MEMBER && value->func) {
        value->kind = ND_MCALL;
    }
    Node** entry = *tail;
    Node* slot = exchange_save(value, tail);
    if (value->type->kind == TY_ARRAY) {
        // 呼び出し結果を所有するかどうかは Drop の要約確定後に決める。
        (*entry)->slot_owns_temp = true;
    } else if (value->type->kind == TY_CLASS
            && (value->kind == ND_FUNCALL || value->kind == ND_MCALL)) {
        // 生成したレシーバの寿命も、通常のクラス束縛と同じ要約と
        // 所有フラグで扱う。この名前は利用者には見えない。
        slot->name = (*entry)->left_child->name = "$exchange";
        slot->len = (*entry)->left_child->len = sizeof("$exchange") - 1;
        ScopeVar* scope = calloc(1, sizeof(ScopeVar));
        scope->name = slot->name;
        scope->len = slot->len;
        scope->offset = slot->offset;
        scope->next = block->scope_vars;
        block->scope_vars = scope;
    }
    return slot;
}

// 場所の計算だけを左から右へ済ませる。配列や文字列の根は場所と
// して残し、添え字式が根を付け替えても古い領域を持ち越さない。
// クラス添え字の受け手とフィールドのオブジェクトは参照を退避する。
static void exchange_stage_place(Node* place, Node*** tail, Node* block) {
    if (place->kind == ND_INDEX) {
        Node* base = place->left_child;
        bool base_is_place = is_place_expr(base);
        if (base_is_place) {
            exchange_stage_place(base, tail, block);
        }
        Node* resolved = base_is_place ? exchange_copy_place(base) : base;
        Type* type = check_node(resolved);
        if (!base_is_place || !is_place_expr(resolved)
                || (type->kind == TY_CLASS && !is_str_type(type))) {
            place->left_child = exchange_save_receiver(resolved, tail, block);
        }
        if (place->right_child->kind != ND_NUM) {
            check_node(place->right_child);
            place->right_child = exchange_save(place->right_child, tail);
        }
    } else if (place->kind == ND_MEMBER || place->kind == ND_UNARY) {
        Node* base = place->left_child;
        if (place->kind == ND_UNARY || (base->kind != ND_LVAR
                && base->kind != ND_GVAR && base->kind != ND_CAPVAR)) {
            check_node(base);
            place->left_child = exchange_save_receiver(base, tail, block);
        }
    }
}

static bool exchange_variable(Node* place) {
    return place->kind == ND_LVAR || place->kind == ND_GVAR || place->kind == ND_CAPVAR;
}

static bool exchange_same_variable(Node* a, Node* b) {
    if (a->kind != b->kind || !exchange_variable(a)) {
        return false;
    }
    if (a->kind == ND_GVAR) {
        return a->len == b->len && !memcmp(a->name, b->name, a->len);
    }
    return a->offset == b->offset;
}

static bool exchange_native_place(Node* place) {
    if (place->kind == ND_INDEX) {
        return place->left_child->type->kind == TY_ARRAY
            && layout_array_elem_stride_bytes(place->left_child->type->elem) != 1
            && exchange_native_place(place->left_child);
    }
    return is_place_expr(place);
}

static Node* exchange_address(Node* place, Node*** tail) {
    Node* addr = create_node(ND_UNARY);
    addr->op.unop = OP_ADDR;
    addr->left_child = place;
    addr->borrow_addr = true;
    addr->val = 1;  // 交換文内でしか使わないアドレス
    addr->addr_written = true;
    addr->type = addr_type(place->type);
    addr->tok = place->tok;
    Node* indirect = create_node(ND_UNARY);
    indirect->op.unop = OP_DEREF;
    indirect->left_child = exchange_save(addr, tail);
    indirect->type = place->type;
    indirect->tok = place->tok;
    return indirect;
}

static Node* exchange_store(Node* place, Node* value, Token* tok, bool raw) {
    Node* store = create_node(ND_ASSIGN);
    store->tok = tok;
    store->left_child = place;
    store->right_child = value;
    store->no_bind_copy = raw;
    store->type = raw ? place->type : check_assign(store);
    return store;
}

static Type* check_exchange(Node* node) {
    // クラスの添え字をまたぐ側は先に場所へ下ろす。末端がクラスの添え字
    // そのものの場合は、下の読み書き（__getitem__ / __setitem__）が受ける
    PlaceUse uses[2];
    bool lower = false;
    for (int i = 0; i < 2; i++) {
        Node* side = i ? node->right_child : node->left_child;
        reject_unmarked_write(current_fn, side, node);
        uses[i] = PLACE_STORE;
        lower = lower || (place_needs_lowering(side, PLACE_STORE) && place_borrow_kind(side) != BORROW_RO);
    }
    if (lower) {
        Lowering lw;
        place_init(&lw);
        Node* swap = create_node(ND_EXCHANGE);
        *swap = *node;
        swap->next = NULL;
        swap->left_child = place_lower(node->left_child, uses[0], &lw);
        swap->right_child = place_lower(node->right_child, uses[1], &lw);
        return place_finish(node, &lw, swap);
    }
    Node* places[] = {node->left_child, node->right_child};
    Node* read[2];
    Node* prefix = NULL;
    Node** tail = &prefix;
    Token* tok = node->tok;
    for (int i = 0; i < 2; i++) {
        Node* place = places[i];
        if (!is_place_expr(place) || place_borrow_kind(place) == BORROW_RO) {
            error_node(place, "`%.*s`には書き換え可能な場所が必要です", tok->len, tok->str);
            return &ty_void;
        }
        tc_read_fusion_suppress++;
        exchange_stage_place(place, &tail, node);
        read[i] = exchange_copy_place(place);
        Type* type = check_node(read[i]);
        tc_read_fusion_suppress--;
        // 添え字は __getitem__ / __setitem__ を持つクラスにも使える。
        if (type->kind == TY_VOID || (!is_place_expr(read[i]) && !(place->kind == ND_INDEX
                && read[i]->kind == ND_MCALL && read[i]->func))) {
            error_node(place, "`%.*s`には書き換え可能な場所が必要です", tok->len, tok->str);
            return &ty_void;
        }
    }
    Type* type = read[0]->type;
    if (type->kind == TY_UNKNOWN || read[1]->type->kind == TY_UNKNOWN
            || !type_strict_equals(type, read[1]->type)) {
        error_node(node, "`%.*s`の両辺は同じ型でなければなりません（`%s`と`%s`）",
                   tok->len, tok->str, type_text(type), type_text(read[1]->type));
        return &ty_void;
    }

    bool ordered = node->val;
    bool owns_value = type->kind == TY_ARRAY || type->kind == TY_TUPLE;
    bool direct_vars = exchange_variable(read[0]) && exchange_variable(read[1]);
    bool direct_slots = (read[0]->kind == ND_LVAR || read[0]->kind == ND_GVAR)
        && (read[1]->kind == ND_LVAR || read[1]->kind == ND_GVAR)
        && place_borrow_kind(read[0]) == BORROW_NONE
        && place_borrow_kind(read[1]) == BORROW_NONE;
    bool ref_slots = direct_slots && type->kind == TY_CLASS;
    bool same_variable = direct_vars && exchange_same_variable(read[0], read[1]);
    // アドレス値の書き戻しは通常の代入に通し、エスケープ解析が
    // 別の場所へ移ったアドレスを追えるようにする。
    bool scalar = !owns_value && type->kind != TY_CLASS && type->kind != TY_FUNC
        && type->kind != TY_ADDR && type->kind != TY_UNKNOWN && type->kind != TY_VAR;
    bool same_array = !ordered && read[0]->kind == ND_INDEX && read[1]->kind == ND_INDEX
        && exchange_same_variable(read[0]->left_child, read[1]->left_child);
    // 同じ配列の要素は同じ所有規則を持つ。領域を交換するだけで、
    // 要素の持つ配列も現在の所有者から別の要素へそのまま移せる。
    bool borrowed_arrays = type->kind == TY_ARRAY && direct_vars
        && place_borrow_kind(read[0]) == BORROW_RW && place_borrow_kind(read[1]) == BORROW_RW;
    bool raw = borrowed_arrays || ((scalar || (same_array && type->kind != TY_TUPLE))
        && !direct_vars && exchange_native_place(read[0]) && exchange_native_place(read[1]));
    if (raw) {
        for (int i = 0; i < 2; i++) {
            read[i] = exchange_address(read[i], &tail);
            places[i] = exchange_copy_place(read[i]);
        }
    }

    Node* cmp = NULL;
    if (ordered) {
        // __lt__ を呼び得る場所では読み取った値も退避する。
        // 比較と格納で getter や添え字式を呼び直さない。
        if (!raw && !ref_slots && !(scalar && direct_vars)) {
            for (int i = 0; i < 2; i++) {
                read[i] = exchange_save(read[i], &tail);
            }
        }
        cmp = bool_binop_typed(OP_LT, exchange_copy_place(read[1]),
                              exchange_copy_place(read[0]), tok);
        Type* result = check_binop_rest(cmp, type, type);
        cmp->type = result;
        if (!type_strict_equals(result, bool_type())) {
            error_node(node, "`<=>`で使う`__lt__`は`bool`を返す必要があります");
        }
    }

    // 所有規則が異なり得る場所では普通の束縛を使う。先に左の値を
    // 独立コピーするので、左右が同一の場所でも解放済みの値を読まない。
    Node* swap = create_node(ND_BLOCK);
    swap->type = &ty_void;
    swap->tok = tok;
    if (ref_slots) {
        swap->kind = ND_EXCHANGE_SLOTS;
        swap->left_child = read[0];
        swap->right_child = read[1];
    } else {
        int saved = tc_temp_slot();
        Node* old_left = tc_slot_node(saved, type, tok);
        swap->body = exchange_store(old_left, read[0], tok, raw);
        if (!raw && (type->kind == TY_ARRAY
                || (type->kind == TY_TUPLE && !tuple_inline_eligible(type)))) {
            DropVar* drop = calloc(1, sizeof(DropVar));
            drop->offset = saved;
            drop->type = type;
            swap->scope_drops = drop;
        }
        Node* first = exchange_store(places[0], read[1], tok, raw);
        swap->body->next = first;
        first->next = exchange_store(places[1], tc_slot_node(saved, type, tok), tok, raw);
        if (!ordered && direct_slots && type->kind == TY_ARRAY) {
            // Drop の解析で両スロットの所有を確認できれば、複製と
            // 置き換えの代わりに配列ブロックをそのまま交換する。
            Node* move = create_node(ND_EXCHANGE_SLOTS);
            move->left_child = exchange_copy_place(places[0]);
            move->right_child = exchange_copy_place(places[1]);
            move->body = swap;
            move->type = &ty_void;
            move->tok = tok;
            swap = move;
        }
    }

    if (cmp) {
        Node* branch = create_node(ND_IF);
        branch->cond = cmp;
        branch->then = swap;
        branch->tok = tok;
        branch->type = &ty_void;
        swap = branch;
    }
    // 同じ変数は型検査だけを行い、代入も比較も実行しない。
    if (!same_variable) {
        *tail = swap;
    } else {
        prefix = NULL;
    }
    node->kind = ND_BLOCK;
    node->left_child = node->right_child = NULL;
    node->body = prefix;
    return &ty_void;
}

static Type* check_change_extreme(Node* node, bool minimum) {
    Node* target = node->args;
    Node* candidate = target ? target->next : NULL;
    if (!candidate || candidate->next) {
        error_node(node, "`%.*s`には引数が2個必要です", node->len, node->name);
        return bool_type();
    }
    target->next = NULL;
    reject_unmarked_write(current_fn, target, node);
    if (place_needs_lowering(target, PLACE_VIEW) && place_borrow_kind(target) != BORROW_RO) {
        Lowering lw;
        place_init(&lw);
        Node* value = place_hoist(&lw, candidate, NULL, false);
        Node* view = place_lower(target, PLACE_VIEW, &lw);
        Node* call = create_node(ND_FUNCALL);
        *call = *node;
        call->next = NULL;
        call->args = view;
        view->next = value;
        return place_finish(node, &lw, call);
    }
    tc_read_fusion_suppress++;
    Type* type = check_node(target);
    tc_read_fusion_suppress--;
    expected_type = type;
    Type* source = check_node(candidate);
    expected_type = NULL;
    if (!is_place_expr(target)) {
        error_node(target, "`%.*s`の第1引数には代入可能な場所が必要です", node->len, node->name);
        return bool_type();
    }
    if (place_borrow_kind(target) == BORROW_RO) {
        error_node(target, "読み取り専用の場所は`%.*s`で書き換えられません", node->len, node->name);
        return bool_type();
    }
    if (type->kind != TY_INT && type->kind != TY_INF) {
        error_node(target, "`%.*s`の第1引数には`int`または`inf`が必要です", node->len, node->name);
        return bool_type();
    }
    if (type->kind == TY_INF && source->kind == TY_INT) {
        candidate = widen_to_inf(candidate);
    } else if (!type_strict_equals(type, source)) {
        error_node(candidate, "`%.*s`の第2引数には`%s`が必要ですが、`%s`が指定されています",
                   node->len, node->name, type_text(type), type_text(source));
        return bool_type();
    }

    Token* tok = node->tok;
    Node* store = create_node(ND_ASSIGN);
    store->left_child = change_extreme_store_place(&target);
    store->right_child = change_extreme_save(&candidate);
    store->type = type;
    store->tok = tok;

    int old_off = tc_temp_slot();
    Node* old = tc_slot_node(old_off, type, tok);
    Node* value = tc_slot_node(store->right_child->offset, type, tok);
    Node* cmp = bool_binop_typed(OP_LT, minimum ? value : old,
                                minimum ? old : value, tok);
    Node* yes = create_node(ND_BOOL);
    yes->val = 1;
    yes->type = bool_type();
    yes->tok = tok;
    Node* update = create_node(ND_BLOCK);
    update->body = store;
    update->type = bool_type();
    update->tok = tok;
    store->next = yes;

    // 合成分岐の値は更新時に true、else を持たない偽の経路では 0。
    Node* branch = create_node(ND_IF);
    branch->cond = cmp;
    branch->then = update;
    branch->type = bool_type();
    branch->tok = tok;

    Node* old_save = tc_slot_assign(old_off, target, type, tok);
    old_save->next = candidate;
    candidate->next = branch;
    node->kind = ND_BLOCK;
    node->args = NULL;
    node->body = old_save;
    node->extreme_store = store->left_child;
    return bool_type();
}

// 標準の変換と出力を通る場合だけ整数を直接出力する。
bool can_print_int_directly(Function* conversion) {
    Function* println = find_callable(NULL, "__println", 9);
    Function* print_str = find_callable(NULL, "print_str", 9);
    return conversion->from_prelude && !find_callable(NULL, "str", 3)
        && println && println->from_prelude
        && count_callables(NULL, "__println", 9) == 1
        && print_str && print_str->from_prelude
        && count_callables(NULL, "print_str", 9) == 1
        && !find_callable(NULL, "putchar", 7) && !find_class("putchar", 7);
}

static Type* build_enum_make(Node* node, Class* klass, EnumVariant* v, int nargs, Type* arg_types[], Type* expected);

// 同じ名前と個数の関数が、引数 i の型で一致していればその型を返す
static Type* common_param_type(Class* klass, const char* name, int len, int nargs, int i) {
    int off = klass ? 1 : 0;
    Type* found = NULL;
    for (Function* fn = fn_index_bucket((char*)name, len); fn; fn = fn->name_next) {
        if (fn->is_lambda || fn->klass != klass || fn->len != len
                || memcmp(fn->name, name, len) || fn->nparams - off != nargs || i + off >= MAX_PARAMS) {
            continue;
        }
        Type* t = fn->param_types[i + off];
        if (!t || type_has_var(t) || (found && !type_strict_equals(found, t))) {
            return NULL;
        }
        found = t;
    }
    return found;
}

// rw 引数に渡すクラスの添え字と、配列を書き換えるメソッドの受け手を、
// 引数の検査より前に場所へ下ろす。後の引数や添え字の評価で場所が
// 動きうるときも同じで、値と添え字を左から順に退避し、場所は最後に取る。
// 下ろしたら真
static bool lower_call(Node* node, Type** result) {
    Class* klass = NULL;
    RecvLowering recv = RECV_KEEP;
    char* callee = node->name;
    int callee_len = node->len;
    // クラスの構築は `__init__` の rw 引数を見る
    if (node->kind == ND_FUNCALL && !count_callables(NULL, callee, callee_len)) {
        klass = find_class(callee, callee_len);
        if (klass) {
            callee = "__init__";
            callee_len = 8;
        }
    }
    if (node->kind == ND_MCALL) {
        recv = place_receiver_lowering(node->left_child, node->name, node->len, node->args);
        Type* obj = place_peek_type(node->left_child);
        if (!obj || (obj->kind != TY_CLASS && obj->kind != TY_ARRAY)) {
            return false;
        }
        klass = class_of(obj);
    }
    int off = klass ? 1 : 0;
    int nargs = 0;
    for (Node* a = node->args; a; a = a->next) {
        nargs++;
    }
    unsigned rw = 0;
    for (Function* fn = fn_index_bucket(callee, callee_len); fn; fn = fn->name_next) {
        if (fn->is_lambda || fn->klass != klass || fn->len != callee_len
                || memcmp(fn->name, callee, callee_len) || fn->nparams - off != nargs) {
            continue;
        }
        for (int i = 0; i < nargs && i + off < MAX_PARAMS; i++) {
            if (fn->param_borrow[i + off] == BORROW_RW) {
                rw |= 1u << i;
            }
        }
    }
    // lowered: 場所へ下ろす引数。stale はそのうち、後の評価で場所が動きうるもの
    unsigned lowered = 0;
    bool stale = false;
    int i = 0;
    for (Node* a = node->args; a; a = a->next, i++) {
        if (i >= MAX_PARAMS || !(rw & (1u << i)) || place_borrow_kind(a) == BORROW_RO
                || unmarked_param_root(current_fn, a)) {
            continue;
        }
        bool moves = place_can_move(a) && (place_keys_may_call(a) || args_may_call(a->next));
        if (moves || place_needs_lowering(a, PLACE_BORROW)) {
            lowered |= 1u << i;
            stale = stale || moves;
        }
    }
    if (recv == RECV_KEEP && !lowered) {
        return false;
    }
    Lowering lw;
    place_init(&lw);
    Node* call = create_node(node->kind);
    *call = *node;
    call->next = NULL;
    Type* recv_type = recv != RECV_KEEP ? place_peek_type(node->left_child) : NULL;
    bool hoist_receiver_args = recv == RECV_CLASS_INDEX || recv == RECV_MOVABLE;
    Node** link = &call->args;
    i = 0;
    for (Node* a = node->args; a; i++) {
        Node* next = a->next;
        a->next = NULL;
        bool rw_arg = i < MAX_PARAMS && (rw & (1u << i));
        bool readonly = rw_arg && unmarked_param_root(current_fn, a);
        if (i < MAX_PARAMS && (lowered & (1u << i))) {
            place_hoist_keys(&lw, a, next);
        } else if (!readonly && a->kind != ND_LAMBDA && a->kind != ND_FUNCREF
                && (hoist_receiver_args
                    || (stale && expr_may_call(a) && !(rw_arg && place_can_move(a))))) {
            // 引数を先に評価し、場所は最後に取る
            Type* expected = recv != RECV_KEEP && node->len == 6 && !memcmp(node->name, "append", 6)
                ? elem_value_type(recv_type->elem)
                : common_param_type(klass, callee, callee_len, nargs, i);
            // クラスの添え字をまたがない退避は、この文の後で解放する
            a = place_hoist(&lw, a, expected, recv != RECV_CLASS_INDEX);
        }
        *link = a;
        link = &a->next;
        a = next;
    }
    *link = NULL;
    i = 0;
    for (link = &call->args; *link; link = &(*link)->next, i++) {
        if (i < MAX_PARAMS && (lowered & (1u << i)) && place_needs_lowering(*link, PLACE_BORROW)) {
            Node* next = (*link)->next;
            (*link)->next = NULL;
            *link = place_lower(*link, PLACE_BORROW, &lw);
            (*link)->next = next;
        }
    }
    if (recv == RECV_KEYS) {
        place_hoist_keys(&lw, node->left_child, call->args);
        call->left_child = node->left_child;
    } else if (recv != RECV_KEEP) {
        call->left_child = place_lower(node->left_child, PLACE_VIEW, &lw);
    }
    *result = place_finish(node, &lw, call);
    return true;
}

static Type* check_funcall(Node* node, Type* expected) {
    Type* lowered = NULL;
    if (lower_call(node, &lowered)) {
        return lowered;
    }
    if (node->builtin == BUILTIN_PRINT_INT || node->builtin == BUILTIN_PRINT_INT_NONL
            || node->builtin == BUILTIN_PRINT_STR) {
        check_node(node->args);
        return &ty_void;
    }
    if (node->builtin == BUILTIN_EXIT) {
        check_node(node->args);
        return &ty_void;
    }
    if (node->input_klass) {
        if (node->func && !strncmp(node->name, "__read__", 8)) {
            return checked_return_type(node->func);
        }
        Type* arg_types[MAX_PARAMS];
        int nargs = check_args_expected(node->args, arg_types, NULL);
        return check_construct(node, node->input_klass, arg_types, nargs, NULL, NULL);
    }
    if (node->builtin == BUILTIN_CHAR_ARRAY_EQ || node->builtin == BUILTIN_INT_ARRAY_EQ
            || node->builtin == BUILTIN_INT_ARRAY_CONTAINS
            || node->builtin == BUILTIN_INT_ARRAY_LT
            || node->builtin == BUILTIN_STR_FIND || node->builtin == BUILTIN_STR_LT
            || node->builtin == BUILTIN_STR_STARTS_WITH
            || node->builtin == BUILTIN_STR_ENDS_WITH
            || node->builtin == BUILTIN_STR_COUNT) {
        check_node(node->args);
        check_node(node->args->next);
        return (node->builtin == BUILTIN_STR_FIND || node->builtin == BUILTIN_STR_COUNT)
            ? &ty_int : bool_type();
    }
    if (node->builtin == BUILTIN_INT_ARRAY_COUNT || node->builtin == BUILTIN_INT_ARRAY_MAX
            || node->builtin == BUILTIN_INT_ARRAY_MIN) {
        check_node(node->args);
        check_node(node->args->next);
        return &ty_int;
    }
    if (node->builtin == BUILTIN_INT_ARRAY_REV) {
        return check_node(node->args);
    }
    if (node->builtin == BUILTIN_WIDEN_INT_ARRAY) {
        check_node(node->args);
        return array_type(&ty_inf);
    }
    if (node->builtin == BUILTIN_INT_ARRAY_ADD || node->builtin == BUILTIN_INT_ARRAY_MUL) {
        Type* ty = check_node(node->args);
        check_node(node->args->next);
        return ty;
    }
    if (node->builtin == BUILTIN_INT_TO_STR || node->builtin == BUILTIN_STR_UPPER
            || node->builtin == BUILTIN_STR_LOWER
            || node->builtin == BUILTIN_STR_STRIP
            || node->builtin == BUILTIN_STR_REV) {
        check_node(node->args);
        return find_class("str", 3)->type;
    }
    if (node->builtin == BUILTIN_STR_TO_INT || node->builtin == BUILTIN_STR_HASH
            || node->builtin == BUILTIN_INT_ARRAY_HASH) {
        check_node(node->args);
        return &ty_int;
    }
    if (node->builtin == BUILTIN_STR_JOIN || node->builtin == BUILTIN_STR_ADD
            || node->builtin == BUILTIN_STR_MUL) {
        check_node(node->args);
        check_node(node->args->next);
        return find_class("str", 3)->type;
    }
    if (node->builtin == BUILTIN_STR_OWN || node->builtin == BUILTIN_STR_WRITEBACK) {
        // 場所を指す引数は検査済み。書き戻しの位置と文字だけ検査する
        if (node->builtin == BUILTIN_STR_WRITEBACK) {
            check_node(node->args->next->next);
            check_node(node->args->next->next->next);
        }
        return node->type;
    }
    if (node->builtin == BUILTIN_STR_REPLACE) {
        check_node(node->args);
        check_node(node->args->next);
        check_node(node->args->next->next);
        return find_class("str", 3)->type;
    }
    // print の名前つき引数: 利用者定義の print（関数・
    // クラス）がある場合は、名前つき引数を代入式の位置引数へ戻し
    // て従来どおり解釈する（組み込み print のオプションとして
    // 扱うのは、名前が解決できない場合だけ）
    if (node->named_args && node->len == 5 && !memcmp(node->name, "print", 5)
            && (count_callables(NULL, node->name, node->len) > 0
                || find_class(node->name, node->len))) {
        Node** tail = &node->args;
        while (*tail) {
            tail = &(*tail)->next;
        }
        *tail = node->named_args;
        node->named_args = NULL;
    }
    if (node->len == 4 && !memcmp(node->name, "main", 4)) {
        Function* entry = find_callable(NULL, node->name, node->len);
        // `def main` が無いときの main は、トップレベル文を包んだ合成関数
        if (entry && entry->is_script) {
            error_node(node, "関数`main`は定義されていません");
            return &ty_unknown;
        }
        if (entry && current_fn && current_fn->len == 12 && !memcmp(current_fn->name, "__spell_init", 12)) {
            error_node(node, "`main`は自動で呼び出されます（トップレベルの`main()`は削除してください）");
            return &ty_unknown;
        }
    }
    // 同名の定義が複数ある場合はオーバーロード解決へ
    if (count_callables(NULL, node->name, node->len) >= 2) {
        Type* arg_types[MAX_PARAMS];
        int nargs = 0;
        Function* callee = resolve_overloaded_call(node, NULL, node->name, node->len, arg_types, &nargs);
        if (!callee) {
            return &ty_unknown;
        }
        callee = specialize(node, callee, arg_types, nargs);
        node->func = callee;
        // inf 型の引数への int の受け渡し、および（rw でない）[inf] への [int] は広げる
        widen_args(node->args, callee->param_types, callee->param_borrow, arg_types, nargs);
        Node* arg_cur = node->args;
        for (int i = 0; i < nargs && i < callee->nparams && i < MAX_PARAMS; i++, arg_cur = arg_cur ? arg_cur->next : NULL) {
            Type* pt = callee->param_types[i];
            if (pt && arg_types[i]->kind != TY_UNKNOWN) {
                if (!type_equals(pt, arg_types[i])) {
                    error_node(node, "関数`%.*s`の引数には`%s`が必要ですが、`%s`が指定されています%s%s", node->len, node->name, type_text(pt), type_text(arg_types[i]), defaulted_lambda_suffix(arg_types[i]), rw_widen_suffix(callee->param_borrow[i] == BORROW_RW, pt, arg_types[i]));
                } else {
                    check_callback_type(arg_cur ? arg_cur : node, pt, arg_types[i]);
                }
            }
        }
        prepare_boundary_args(node, callee, 0);
        // 借用引数: rw 引数への渡し方を仕上げる
        apply_borrow_args(node, callee, 0);
        return checked_return_type(callee);
    }
    Function* callee = find_callable(NULL, node->name, node->len);
    Class* klass = callee ? NULL : constructed_class(node);
    BuiltinInfo* builtin = (callee || klass) ? NULL : find_builtin(node->name, node->len);
    // min / max は可変引数の組み込み。ユーザ定義の関数・
    // クラスがあればそちらが優先される（print / exit と同じ方針）
    bool is_min = node->len == 3 && !memcmp(node->name, "min", 3);
    bool is_max = node->len == 3 && !memcmp(node->name, "max", 3);
    if ((is_min || is_max) && !callee && !klass) {
        return check_minmax(node, is_min, expected);
    }
    bool is_chmin = node->len == 5 && !memcmp(node->name, "chmin", 5);
    bool is_chmax = node->len == 5 && !memcmp(node->name, "chmax", 5);
    if ((is_chmin || is_chmax) && !callee && !klass) {
        return check_change_extreme(node, is_chmin);
    }
    // print の複数値・オプション形: 位置引数が2個以上
    // か、名前つき引数がある組み込み print は専用経路で処理する
    // （引数の検査もそちらで行う）。位置引数1個・オプションなしの
    // 従来形は下の既存経路のままにする（生成コードを変えないため）
    if (node->len == 5 && !memcmp(node->name, "print", 5) && !callee && !klass) {
        int npos = 0;
        for (Node* a = node->args; a; a = a->next) {
            npos++;
        }
        if (node->named_args || npos > 1) {
            return check_print_multi(node);
        }
    }
    if (node->len == 5 && !memcmp(node->name, "debug", 5) && !callee && !klass) {
        return check_debug_call(node);
    }
    if (class_has_lang(klass, "heap") && node->args && !node->args->next) {
        return check_keyed_heap(node, klass, expected);
    }
    if (current_fn && current_fn->from_prelude && node->len == 15
            && !memcmp(node->name, "__lt_if_ordered", 15)) {
        return check_lt_if_ordered(node);
    }
    // 引数の期待型を先に用意する（引数位置のラムダの型を決めるため）。
    // ジェネリック関数・ジェネリッククラス構築では、型変数を含む関数型の
    // 引数位置にある未検査ラムダを Pass 1 で保留し、型引数の確定後に
    // 具体的な期待型で検査する（Pass 2）
    Type* expected_list[MAX_PARAMS] = {};
    bool defer_lambda_pos[MAX_PARAMS] = {};
    bool defer_use_unknown[MAX_PARAMS] = {};
    bool deferred_lambdas[MAX_PARAMS] = {};
    int arg_count = 0;
    for (Node* a = node->args; a; a = a->next) {
        arg_count++;
    }
    if (callee && callee->tparam_count == 0) {
        for (int i = 0; i < callee->nparams && i < MAX_PARAMS; i++) {
            expected_list[i] = callee->param_types[i];
        }
    } else if (callee) {
        // ジェネリック関数でも、型パラメータを含まない引数と fn 型引数は期待型になる
        for (int i = 0; i < callee->nparams && i < MAX_PARAMS; i++) {
            Type* pt = callee->param_types[i];
            if (!type_has_var(pt)) {
                expected_list[i] = pt;
            } else if (!callee->fn_origin && arg_count == callee->nparams
                    && pt && pt->kind == TY_FUNC) {
                // 型変数を含む fn 型の引数位置: ラムダ（プレースホルダ式は
                // 先にラムダへリフトしたもの）を Pass 1 で保留する
                defer_lambda_pos[i] = true;
                defer_use_unknown[i] = true;
            } else if (pt && pt->kind == TY_FUNC) {
                expected_list[i] = pt;
            }
        }
    } else if (builtin) {
        for (int i = 0; i < builtin->nparams; i++) {
            expected_list[i] = builtin->params[i];
        }
    } else if (klass && klass->tparam_count > 0) {
        bool any_arity = false;
        for (Function* fn = fn_index_bucket("__init__", 8); fn; fn = fn->name_next) {
            if (fn->klass == klass && fn->len == 8 && !memcmp(fn->name, "__init__", 8)
                    && fn->nparams - 1 == arg_count) {
                any_arity = true;
                break;
            }
        }
        if (any_arity) {
            for (int i = 0; i < arg_count && i < MAX_PARAMS; i++) {
                Type* common = NULL;
                bool all_same_nonvar = true;
                bool any_func_var = false;
                bool all_func_same_arity = true;
                int common_fn_arity = -1;
                for (Function* fn = fn_index_bucket("__init__", 8); fn; fn = fn->name_next) {
                    if (fn->klass != klass || fn->len != 8 || memcmp(fn->name, "__init__", 8)
                            || fn->nparams - 1 != arg_count) {
                        continue;
                    }
                    Type* pt = fn->param_types[i + 1];
                    if (!pt || type_has_var(pt)) {
                        all_same_nonvar = false;
                    } else if (!common) {
                        common = pt;
                    } else if (!type_strict_equals(common, pt)) {
                        all_same_nonvar = false;
                    }
                    if (pt && pt->kind == TY_FUNC && type_has_var(pt)) {
                        any_func_var = true;
                        if (common_fn_arity < 0) {
                            common_fn_arity = pt->func_nparams;
                        } else if (common_fn_arity != pt->func_nparams) {
                            all_func_same_arity = false;
                        }
                    } else {
                        all_func_same_arity = false;
                    }
                }
                if (all_same_nonvar && common) {
                    expected_list[i] = common;
                }
                if (any_func_var) {
                    defer_lambda_pos[i] = true;
                    defer_use_unknown[i] = all_func_same_arity;
                }
            }
        }
    } else if (klass) {
        int call_nargs = 0;
        for (Node* a = node->args; a; a = a->next) {
            call_nargs++;
        }
        Function* init = NULL;
        for (Function* fn = fn_index_bucket("__init__", 8); fn; fn = fn->name_next) {
            if (!fn->instance_of && fn->klass == klass && fn->len == 8
                    && !memcmp(fn->name, "__init__", 8) && fn->nparams - 1 == call_nargs) {
                init = fn;
                break;
            }
        }
        if (!init) {
            init = find_callable(klass, "__init__", 8);
        }
        if (init) {
            for (int i = 0; i + 1 < init->nparams && i < MAX_PARAMS; i++) {
                expected_list[i] = init->param_types[i + 1];
            }
        }
    }
    Type* arg_types[MAX_PARAMS];
    int nargs = check_args_with_defer(node->args, arg_types, expected_list,
                                      defer_lambda_pos, defer_use_unknown, deferred_lambdas);
    // int(x) / inf(x) の明示変換。既存機構にプリミティブ
    // 型の変換が無いため、型検査で専用ノードへ書き換える最小の形で
    // 実装する。ユーザ定義の関数があればそちらが優先される
    // （min / max と同じ方針）。`int` は prelude の int クラスとして
    // 見つかるため、そのクラス自身の場合だけ変換として扱う
    {
        bool is_int_name = node->len == 3 && !memcmp(node->name, "int", 3);
        bool is_inf_name = node->len == 3 && !memcmp(node->name, "inf", 3);
        Class* int_class = find_class("int", 3);
        bool is_float_name = node->len == 5 && !memcmp(node->name, "float", 5);
        Type* at = nargs == 1 ? arg_types[0] : &ty_unknown;
        // 変換として扱うのは、変換が意味を持つ引数の型の場合だけ。
        // それ以外（int(int) など）は従来どおり通常の解決へ流す
        bool conv = !callee && !builtin && nargs == 1
            && ((is_int_name && klass == int_class && (at->kind == TY_INF || at->kind == TY_FLOAT))
                || (is_inf_name && (at->kind == TY_INT || at->kind == TY_INF))
                || (is_float_name && (at->kind == TY_INT || at->kind == TY_FLOAT)));
        if (conv) {
            Node* arg = node->args;
            if (is_float_name) {
                reject_default_int_input(arg);
            }
            if (is_int_name) {
                Node* nxt = node->next;
                Token* tok = node->tok;
                memset(node, 0, sizeof(Node));
                node->kind = ND_TOINT;
                node->left_child = arg;
                arg->next = NULL;
                node->type = &ty_int;
                node->tok = tok;
                node->next = nxt;
                return &ty_int;
            }
            if (is_float_name) {
                if (at->kind == TY_INT) {
                    Node* nxt = node->next;
                    Token* tok = node->tok;
                    memset(node, 0, sizeof(Node));
                    node->kind = ND_TOFLOAT;
                    node->left_child = arg;
                    arg->next = NULL;
                    node->type = &ty_float;
                    node->tok = tok;
                    node->next = nxt;
                    return &ty_float;
                }
                Node* nxt = node->next;
                *node = *arg;
                node->next = nxt;
                return &ty_float;
            }
            if (at->kind == TY_INT) {
                Node* nxt = node->next;
                Token* tok = node->tok;
                memset(node, 0, sizeof(Node));
                node->kind = ND_WIDEN;
                node->left_child = arg;
                arg->next = NULL;
                node->type = &ty_inf;
                node->tok = tok;
                node->next = nxt;
                return &ty_inf;
            }
            // inf(inf) は恒等
            Node* nxt = node->next;
            *node = *arg;
            node->next = nxt;
            return &ty_inf;
        }
    }
    // inf 型の引数への int の受け渡し、および（rw でない）[inf] への [int] は広げる。
    // クラス構築は check_construct 側で解決済み __init__ に対して行う
    if (!klass) {
        widen_args(node->args, expected_list, callee ? callee->param_borrow : NULL, arg_types, nargs);
    }
    bool is_print = node->len == 5 && !memcmp(node->name, "print", 5);
    bool is_eprint = node->len == 6 && !memcmp(node->name, "eprint", 6);
    // debug(): debug モードでのみ stderr へ出す組み込み。
    // 値の受け付け方は eprint と同じ。submit モードでは型検査だけ
    // 行い、呼び出し自体は生成しない（下の debug_call の印）
    bool is_debug = node->len == 5 && !memcmp(node->name, "debug", 5);
    if ((is_print || is_eprint || is_debug) && !callee && !klass) {
        if (nargs != 1) {
            error_node(node, "`%.*s`の引数は1個ですが、%d個が指定されています", node->len, node->name, nargs);
            // 引数が無い場合は arg_types[0] が未初期化なので打ち切る
            return &ty_unknown;
        }
        Type* at = arg_types[0];
        if (at->kind == TY_UNKNOWN) {
            error_node(node, "型が分からない値は %.*s できません", node->len, node->name);
            return &ty_unknown;
        }
        if (is_debug && !spell_debug_mode) {
            // submit モード: 引数の型検査に加え、値が表示可能か
            // （`__str__` の有無と形）まで検証する。ただし文字列化
            // への書き換えはせず、印だけ付けて返す。codegen はこの
            // 呼び出しを引数の評価ごと省略する
            if (at->kind != TY_INF && at->kind != TY_FLOAT && at->kind != TY_TUPLE) {
                Class* k2 = class_of(at);
                Function* m2 = k2 ? find_callable_arity(k2, "__str__", 7, 1) : NULL;
                if (!m2) {
                    error_node(node, "`%s`型の値は %.*s できません", type_text(at), node->len, node->name);
                    return &ty_unknown;
                }
                if (m2->nparams != 1 || (m2->return_type && m2->return_type->kind != TY_UNKNOWN && !(m2->return_type->kind == TY_CLASS && m2->return_type->klass == find_class("str", 3)))) {
                    error_node(node, "クラス`%.*s`の`__str__`は引数を取らず、`str`を返す必要があります", k2->len, k2->name);
                }
            }
            node->debug_call = true;
            return &ty_void;
        }
        if (at->kind == TY_INF) {
            // inf 型の表示は prelude の __inf_str へ寄せる
            node->args = make_inf_str_call(node->args);
            set_print_callee(node, is_print ? "__println" : "__eprintln");
            return &ty_void;
        }
        if (at->kind == TY_FLOAT) {
            node->args = make_float_str_call(node->args);
            set_print_callee(node, is_print ? "__println" : "__eprintln");
            return &ty_void;
        }
        if (is_print && is_2d_array(at)) {
            Node* head = NULL;
            Node** tail = &head;
            emit_stmt(&tail, print_2d_array_stmt(node->args, at));
            emit_stmt(&tail, make_putchar_call(10, node->tok));
            node->args = NULL;
            node->kind = ND_BLOCK;
            node->body = head;
            node->type = &ty_void;
            return &ty_void;
        }
        if (is_eprint && is_2d_array(at)) {
            Token* tok = node->tok;
            int arr_off = tc_temp_slot();
            int i_off = tc_temp_slot();
            Node* head = NULL;
            Node** tail = &head;
            Node* asg_arr = tc_slot_assign(arr_off, node->args, at, tok);
            asg_arr->slot_owns_temp = true;
            emit_stmt(&tail, asg_arr);
            emit_stmt(&tail, tc_slot_assign(i_off, num_node(0, tok), &ty_int, tok));
            Node* lhead = NULL;
            Node** ltail = &lhead;
            Node* if_nl = create_node(ND_IF);
            if_nl->cond = bool_binop_typed(OP_LT, num_node(0, tok), tc_slot_node(i_off, &ty_int, tok), tok);
            if_nl->then = make_eprint_lit("\n", 1, tok);
            if_nl->tok = tok;
            if_nl->type = &ty_void;
            emit_stmt(&ltail, if_nl);
            Node* row_idx = create_node(ND_INDEX);
            row_idx->left_child = tc_slot_node(arr_off, at, tok);
            row_idx->right_child = tc_slot_node(i_off, &ty_int, tok);
            row_idx->type = at->elem;
            row_idx->tok = tok;
            emit_stmt(&ltail, make_eprint_str_call(print_value_conv_expr(row_idx, at->elem), tok));
            emit_stmt(&ltail, tc_slot_assign(i_off,
                int_binop_typed(OP_ADD, tc_slot_node(i_off, &ty_int, tok), num_node(1, tok), tok),
                &ty_int, tok));
            Node* lblk = create_node(ND_BLOCK);
            lblk->body = lhead;
            lblk->type = &ty_void;
            lblk->tok = tok;

            Node* loop = create_node(ND_WHILE);
            loop->cond = bool_binop_typed(OP_LT, tc_slot_node(i_off, &ty_int, tok),
                make_array_len_node(tc_slot_node(arr_off, at, tok), tok), tok);
            loop->then = lblk;
            loop->tok = tok;
            loop->type = &ty_void;
            emit_stmt(&tail, loop);
            emit_stmt(&tail, make_eprint_lit("\n", 1, tok));
            node->args = NULL;
            node->kind = ND_BLOCK;
            node->body = head;
            node->type = &ty_void;
            return &ty_void;
        }
        if (is_print && at->kind == TY_ARRAY && at->elem && at->elem->kind == TY_INT) {
            // [int] の print は、要素ごとの __str__ を経ずに prelude
            // の専用関数へ振り替える。対象は出力文に
            // 由来する print だけで、利用者が直接書いた __str__
            // 呼び出しは従来どおり。出力は従来とバイト単位で同一
            node->name = "__print_int_array";
            node->len = 17;
            node->func = find_callable(NULL, "__print_int_array", 17);
            return &ty_void;
        }
        if (at->kind == TY_TUPLE) {
            // タプルはネイティブに文字列化する
            node->args = tuple_str_expr(node->args, at, node->tok);
            set_print_callee(node, is_print ? "__println" : "__eprintln");
            return &ty_void;
        }
        Class* klass = class_of(at);
        Function* method = klass ? find_callable_arity(klass, "__str__", 7, 1) : NULL;
        if (!method || str_reaches_func(at, 0)) {
            error_node(node, "`%s`型の値は %.*s できません", type_text(at), node->len, node->name);
            return &ty_void;
        }
        if (method->nparams != 1 || (method->return_type && method->return_type->kind != TY_UNKNOWN && !(method->return_type->kind == TY_CLASS && method->return_type->klass == find_class("str", 3)))) {
            error_node(node, "クラス`%.*s`の`__str__`は引数を取らず、`str`を返す必要があります", klass->len, klass->name);
        } else if (is_print && at->kind == TY_INT && can_print_int_directly(method)) {
            node->builtin = BUILTIN_PRINT_INT;
            return &ty_void;
        }
        node->args = make_str_conversion(node->args, klass, method);
        set_print_callee(node, is_print ? "__println" : "__eprintln");
        return &ty_void;
    }
    // キーが int の Dict はハッシュ列を持たない。std がその分岐に使う型の述語で、
    // 型検査で定数になる（引数は評価しない）
    if (node->len == 14 && !memcmp(node->name, "__spell_is_int", 14) && !callee && !klass && nargs == 1) {
        node->kind = ND_BOOL;
        node->val = arg_types[0]->kind == TY_INT;
        node->args = NULL;
        return bool_type();
    }
    // debug と実行モードは、実行のたびに同じ動きになるよう乱数を混ぜない
    if (spell_debug_mode && node->len == 17 && !memcmp(node->name, "__spell_hash_seed", 17)
            && !callee && !klass && nargs == 0) {
        node->kind = ND_NUM;
        node->val = 0;
        return &ty_int;
    }
    // exit は prelude 関数にはしない。spell 関数のラベル `exit` が libc の
    // exit と衝突し、ヘルパからの呼び出しが自分自身へ戻ってしまうため、
    // print と同じく型検査でプリミティブ呼び出しへ書き換える
    if (node->len == 4 && !memcmp(node->name, "exit", 4) && !callee && !klass) {
        if (nargs > 1) {
            error_node(node, "関数`exit`の引数は0個か1個ですが、%d個が指定されています", nargs);
            return &ty_void;
        }
        if (nargs == 1 && arg_types[0]->kind != TY_UNKNOWN && !type_equals(&ty_int, arg_types[0])) {
            error_node(node, "関数`exit`の引数には`int`が必要ですが、`%s`が指定されています", type_text(arg_types[0]));
        }
        if (nargs == 0) {
            // 引数の省略は exit(0) と同じ。0 の引数を補い、
            // 以後は従来の1引数の形として扱う
            Node* zero = create_node(ND_NUM);
            zero->val = 0;
            zero->tok = node->tok;
            node->args = zero;
        }
        node->name = "__spell_exit";
        node->len = 12;
        node->builtin = BUILTIN_EXIT;
        return &ty_void;
    }
    if (!callee) {
        if (klass) {
            return check_construct(node, klass, arg_types, nargs, expected, deferred_lambdas);
        }
        if (builtin) {
            node->builtin = builtin->id;
            if (nargs != builtin->nparams) {
                error_node(node, "関数`%.*s`の引数は%d個ですが、%d個が指定されています", node->len, node->name, builtin->nparams, nargs);
            }
            for (int i = 0; i < nargs && i < builtin->nparams; i++) {
                if (builtin->id == BUILTIN_ARRAY_SHRINK) {
                    // str の配列は、外れる要素の共有も手放す
                    if (arg_types[i]->kind == TY_ARRAY && is_str_type(arg_types[i]->elem)) {
                        node->builtin = BUILTIN_STR_ARRAY_SHRINK;
                    }
                    if (arg_types[i]->kind != TY_UNKNOWN && arg_types[i]->kind != TY_ARRAY) {
                        error_node(node, "関数`%.*s`の引数には配列が必要ですが、`%s`が指定されています", node->len, node->name, type_text(arg_types[i]));
                    }
                    continue;
                }
                Type* pt = builtin->params[i];
                if (pt && arg_types[i]->kind != TY_UNKNOWN && !type_equals(pt, arg_types[i])) {
                    error_node(node, "関数`%.*s`の引数には`%s`が必要ですが、`%s`が指定されています", node->len, node->name, type_text(pt), type_text(arg_types[i]));
                }
            }
            return builtin->ret;
        }
        const ExternInfo* ext = find_spell_extern(node->name, node->len);
        if (ext) {
            if (nargs != ext->nparams) {
                error_node(node, "関数`%.*s`の引数は%d個ですが、%d個が指定されています", node->len, node->name, ext->nparams, nargs);
            }
            for (int i = 0; i < nargs && i < ext->nparams; i++) {
                Type* pt = ext->params[i];
                if (pt && arg_types[i]->kind != TY_UNKNOWN && !type_equals(pt, arg_types[i])) {
                    error_node(node, "関数`%.*s`の引数には`%s`が必要ですが、`%s`が指定されています", node->len, node->name, type_text(pt), type_text(arg_types[i]));
                }
            }
            return ext->ret;
        }
        // 定義も外部関数の表にも無い名前の呼び出しは、リンクエラーへ
        // 漏らさずここで止める
        Class* eklass = NULL;
        EnumVariant* ev = find_any_enum_variant(node->name, node->len, &eklass);
        if (ev) {
            return build_enum_make(node, eklass, ev, nargs, arg_types, expected);
        }
        error_undef_func(node);
        return &ty_unknown;
    }
    if (nargs != callee->nparams) {
        error_node(node, "関数`%.*s`の引数は%d個ですが、%d個が指定されています", node->len, node->name, callee->nparams, nargs);
    }
    if (callee->tparam_count > 0 && !callee->fn_origin) {
        Class dummy = {};
        dummy.tparam_count = callee->tparam_count;
        for (int i = 0; i < callee->tparam_count; i++) {
            dummy.tparams[i] = callee->tparams[i];
            dummy.tparam_lens[i] = callee->tparam_lens[i];
        }
        Type* gtargs[MAX_TPARAMS] = {};
        if (node->ctor_targ_count > 0) {
            for (int i = 0; i < node->ctor_targ_count && i < callee->tparam_count; i++) {
                gtargs[i] = node->ctor_targs[i];
            }
        } else {
            for (int i = 0; i < nargs && i < callee->nparams && i < MAX_PARAMS; i++) {
                if (callee->param_types[i] && !deferred_lambdas[i]) {
                    unify_type(callee->param_types[i], arg_types[i], &dummy, gtargs);
                }
            }
        }
        for (int i = 0; i < callee->tparam_count; i++) {
            if (!gtargs[i]) {
                gtargs[i] = &ty_int;
            }
        }
        callee = instantiate_func(callee, gtargs, callee->tparam_count);
        check_deferred_lambdas(node->args, callee, 0, arg_types, nargs, deferred_lambdas);
        int wcount = nargs < callee->nparams ? nargs : callee->nparams;
        if (wcount > 0) {
            widen_args(node->args, callee->param_types, callee->param_borrow, arg_types, wcount);
        }
    }
    callee = specialize(node, callee, arg_types, nargs);
    Node* arg_cur = node->args;
    for (int i = 0; i < nargs && i < callee->nparams && i < MAX_PARAMS; i++, arg_cur = arg_cur ? arg_cur->next : NULL) {
        Type* pt = callee->param_types[i];
        if (pt && arg_types[i]->kind != TY_UNKNOWN) {
            if (!type_equals(pt, arg_types[i])) {
                error_node(node, "関数`%.*s`の引数には`%s`が必要ですが、`%s`が指定されています%s%s", node->len, node->name, type_text(pt), type_text(arg_types[i]), defaulted_lambda_suffix(arg_types[i]), rw_widen_suffix(callee->param_borrow[i] == BORROW_RW, pt, arg_types[i]));
            } else {
                check_callback_type(arg_cur ? arg_cur : node, pt, arg_types[i]);
            }
        }
    }
    // chr の定数範囲チェック: 解決先が prelude の chr の
    // ときだけ、定数が 0〜255 の範囲外なら位置つきエラー。実行時の
    // 値は [char] の格納規則どおり下位1バイトになる（prelude の
    // chr が共有キャッシュの回り込み添え字で実現する）。定数の
    // 判定は const_int_value（リテラルの +, -, * を畳む）を使う。
    // 利用者が別シグネチャで chr を定義した場合は、解決先が
    // prelude でないので、その呼び出しには掛からない
    if (nargs == 1 && callee->from_prelude && callee->len == 3 && !memcmp(callee->name, "chr", 3)) {
        long v;
        if (const_int_value(node->args, &v) && (v < 0 || v > 255)) {
            error_node(node->args, "`chr`の引数は0〜255の範囲でなければなりませんが、`%ld`が指定されています", v);
        }
    }
    prepare_boundary_args(node, callee, 0);
    // 借用引数: rw 引数への渡し方を仕上げる
    apply_borrow_args(node, callee, 0);
    // 解決先を記録する。codegen はこれを見てラベルを出す
    node->func = callee;
    return checked_return_type(callee);
}


static Type* finalize_empty_array_receiver(Node* node, Type* obj);

static bool check_field_access(Node* node, Class* klass, Field* field) {
    if (!field->is_private || node->input_field) {
        return true;
    }
    Class* owner = klass->origin ? klass->origin : klass;
    Class* scope = current_fn ? current_fn->klass : NULL;
    // ローカル関数・ラムダは外側のメソッドの可視性を引き継ぐ。
    for (int i = tc_enclosing_depth - 1; !scope && i >= 0; i--) {
        scope = tc_enclosing[i]->klass;
    }
    if (scope && (scope->origin ? scope->origin : scope) == owner) {
        return true;
    }
    error_node(node, "クラス`%.*s`のフィールド`%.*s`はprivateです（宣言したクラス内からのみアクセスできます）",
               owner->len, owner->name, field->len, field->name);
    return false;
}

// レシーバの型が検査済みのメンバアクセス（`.enum`
// 糖衣の判定と共有するため分けた。レシーバを二重に検査しない）
// prelude の int の `popcount` / `ctz`（引数なし）なら対応する単項演算を、
// そうでなければ -1 を返す。利用者が int に同名のメソッドを足すことは
// できないので、prelude の定義かどうかだけを見ればよい
static int bit_intrinsic_op(Type* obj, Function* method) {
    if (obj->kind != TY_INT || !method || !method->from_prelude || method->nparams != 1) {
        return -1;
    }
    if (method->len == 8 && !memcmp(method->name, "popcount", 8)) {
        return OP_POPCOUNT;
    }
    if (method->len == 3 && !memcmp(method->name, "ctz", 3)) {
        return OP_CTZ;
    }
    return -1;
}

Type* check_member_typed(Node* node, Type* obj, Type* expected) {
    if (obj->kind == TY_UNKNOWN) {
        if (node->len == 3 && !memcmp(node->name, "len", 3)) {
            node->kind = ND_LEN;
            return &ty_int;
        }
        // 型が分からないまま通すと、フィールドの解決できないノードが
        // codegen に渡って壊れた生成物になる。メソッドと
        // 同じく、型を明示してもらう
        error_node(node, "型が分からない値にフィールド`%.*s`は使えません（型注釈で型を明示してください）", node->len, node->name);
        return &ty_unknown;
    }
    if (obj->kind == TY_ARRAY && node->len == 3 && !memcmp(node->name, "len", 3)) {
        // 内包表記の集約融合: `[..].len`（括弧なし）は
        // 数えるだけのループへ差し替える
        if (!comp_fusion_disabled() && node->left_child->kind == ND_BLOCK
                && node->left_child->comp_block) {
            Type* fused = comp_fusion_try_len(node, node->left_child);
            if (fused) {
                return fused;
            }
        }
        // Dict getitem の read-through: 格納実体から
        // 長さを直接読む。読みの前後で評価される式が無いため、
        // 添え字の干渉ゲートは要らない
        if (!tc_read_fusion_suppress && !dict_read_fusion_disabled()
                && dict_read_getitem_base(node)) {
            Node* consumer = create_node(ND_LEN);
            consumer->tok = node->tok;
            consumer->type = &ty_int;
            if (dict_read_fuse_into(node, node->left_child, obj, consumer)) {
                return &ty_int;
            }
        }
        node->kind = ND_LEN;
        return &ty_int;
    }
    if (obj->kind == TY_ARRAY && type_has_unknown(obj->elem)
            && !(node->len == 4 && !memcmp(node->name, "enum", 4))) {
        obj = finalize_empty_array_receiver(node, obj);
        if (obj->kind == TY_UNKNOWN) {
            return &ty_unknown;
        }
    }
    if (obj->kind == TY_ARRAY && (!expected || expected->kind != TY_FUNC) && node->len == 3
            && (!memcmp(node->name, "sum", 3) || !memcmp(node->name, "min", 3)
                || !memcmp(node->name, "max", 3))) {
        return check_bare_reduction(node, obj, expected);
    }
    Class* klass = class_of(obj);
    if (!klass) {
        if (node->len == 4 && !memcmp(node->name, "enum", 4)) {
            error_node(node, "`.enum`はループ頭と内包表記でのみ使えます（値として取り出すことはできません）");
            return &ty_unknown;
        }
        error_node(node, "`%s`型の値にフィールドは使えません", type_text(obj));
        return &ty_unknown;
    }
    node->klass = klass;
    Field* field = NULL;
    for (Field* f = klass->fields; f; f = f->next) {
        if (f->len == node->len && !memcmp(f->name, node->name, f->len)) {
            field = f;
            break;
        }
    }
    if (field) {
        if (!check_field_access(node, klass, field)) {
            return &ty_unknown;
        }
        node->offset = field->offset;
        return field->type;
    }
    // 括弧なしの参照は、引数なしのメソッドだけを指せる。同名の
    // オーバーロードが複数あっても、引数なしのものは署名の重複に
    // ならないため最大で1件しかない
    Function* method = NULL;
    Function* any_method = NULL;
    for (Function* fn = fn_index_bucket(node->name, node->len); fn; fn = fn->name_next) {
        if (fn->klass == klass && fn->len == node->len && !memcmp(fn->name, node->name, node->len)) {
            if (!any_method) {
                any_method = fn;
            }
            if (fn->nparams == 1) {
                method = fn;
                break;
            }
        }
    }
    if (method) {
        if (bit_intrinsic_op(obj, method) >= 0) {
            // `x.popcount` / `x.ctz` は popcnt / bsf 命令の単項演算へ
            node->kind = ND_UNARY;
            node->op.unop = (UnaryOp)bit_intrinsic_op(obj, method);
            node->func = NULL;
            node->klass = NULL;
            return &ty_int;
        }
        node->func = method;
        if (!method->attr_property) {
            if (expected && expected->kind == TY_FUNC) {
                error_method_value(node, method, obj);
            } else {
                error_node(node, "メソッド`%.*s`の呼び出しには括弧が必要です（`%.*s()`）。括弧を省略できるのは`#[property]`を付けた値を変えないメソッドだけです",
                    node->len, node->name, node->len, node->name);
            }
        }
        // 関数型が期待される位置の括弧なしメソッドは、メソッド値を
        // 取り出そうとした形として案内する。フィールド
        // （関数型フィールド含む）は上で返しているため対象外で、
        // a.len のような値読みもここには来ない
        if (expected && expected->kind == TY_FUNC) {
            error_method_value(node, method, obj);
        }
        return checked_return_type(method);
    }
    if (!any_method && obj->kind == TY_ARRAY) {
        Class* ext = find_class("__array_ext", 11);
        if (ext) {
            any_method = find_callable(ext, node->name, node->len);
        }
    }
    if (any_method) {
        if (expected && expected->kind == TY_FUNC) {
            error_method_value(node, any_method, obj);
        } else {
            error_node(node, "メソッド`%.*s`には引数が必要ですが、括弧なしで使われています", node->len, node->name);
        }
        return &ty_unknown;
    }
    if (node->len == 4 && !memcmp(node->name, "enum", 4)) {
        // 実在の enum メンバが無い型への `.enum` は、ループ頭・
        // 内包表記でのみ糖衣として働く
        error_node(node, "`.enum`はループ頭と内包表記でのみ使えます（値として取り出すことはできません）");
        return &ty_unknown;
    }
    error_node(node, "クラス`%.*s`にフィールド`%.*s`は定義されていません", klass->len, klass->name, node->len, node->name);
    return &ty_unknown;
}

static Type* check_mcall(Node* node, Type* outer_expected);
static Type* check_member(Node* node, Type* expected) {
    return check_member_typed(node, check_node(node->left_child), expected);
}

// 配列への append。prelude のメソッドではなく、型検査で
// 組み込みノード ND_APPEND へ書き換える（メソッドでは呼び出し元の
// 変数を付け替えられないため、exit の書き換えと同じ方式）。対象は
// スロットを持つ場所（変数・捕捉変数・フィールド・配列の要素）だけに
// 限る。計算された一時値への append は、書き戻す先が無いのでエラー。
// 戻り値は新しい長さ（int）
// 型の木を depth 段だけ elem へ降りた位置の部分型を new_sub に置き換えた
// 新しい木を返す（append の要素型の確定で使う。元の木は壊さない）
static Type* replace_type_at_depth(Type* t, int depth, Type* new_sub) {
    if (depth == 0) {
        return new_sub;
    }
    if (!t || t->kind != TY_ARRAY) {
        return t;
    }
    return array_type(replace_type_at_depth(t->elem, depth - 1, new_sub));
}

static bool refine_array_place(Node* recv, Type* refined_recv) {
    int depth = 0;
    Node* root = recv;
    while (root->kind == ND_INDEX) {
        depth++;
        root = root->left_child;
    }
    if (root->kind == ND_LVAR) {
        Type* recorded = tc_slot_type(layout_frame_slot_index(root->offset));
        if (!recorded || recorded->kind != TY_ARRAY) {
            return false;
        }
        tc_set_slot_type(layout_frame_slot_index(root->offset), replace_type_at_depth(recorded, depth, refined_recv));
        root->type = tc_slot_type(layout_frame_slot_index(root->offset));
        recv->type = refined_recv;
        return true;
    }
    if (root->kind == ND_GVAR) {
        Type* recorded = find_global_type(root);
        if (!recorded || recorded->kind != TY_ARRAY) {
            return false;
        }
        record_global_type(root, replace_type_at_depth(recorded, depth, refined_recv));
        root->type = find_global_type(root);
        recv->type = refined_recv;
        return true;
    }
    if (root->kind == ND_CAPVAR) {
        for (Capture* c = current_captures; c; c = c->next) {
            if (c->env_offset == root->offset) {
                if (!c->type || c->type->kind != TY_ARRAY) {
                    return false;
                }
                c->type = replace_type_at_depth(c->type, depth, refined_recv);
                root->type = c->type;
                recv->type = refined_recv;
                return true;
            }
        }
        return false;
    }
    return false;
}

// `x = []` のように要素型が unknown のまま育てる配列へ append したとき、
// 引数の型で要素型を確定させ、受け側のルート変数の記録型へ反映する
//
static void refine_append_target(Node* recv, Type* arg) {
    refine_array_place(recv, array_type(arg));
}

// 要素型に unknown を含む空配列へ `len` / `append` 以外のメソッドを
// 呼ぶ際、既定化した要素型をレシーバ変数にも確定させる。
// 確定させないと、その後に別型を append しても型検査を素通りし、
// ループ次周で実体化済みメソッドが別型要素を誤読する。書き戻せない
// 場所（デリファレンス等）は案内エラーにし、一時リテラル `[]` は
// 後から append できないため既定化のみ返す
static Type* finalize_empty_array_receiver(Node* node, Type* obj) {
    if (!obj || obj->kind != TY_ARRAY || !type_has_unknown(obj->elem)) {
        return obj;
    }
    Type* refined = type_default_unknown(obj);
    Node* recv = node->left_child;
    if (!refine_array_place(recv, refined)
            && (is_assignable_place(recv)
                || (recv->kind == ND_UNARY && recv->op.unop == OP_DEREF))) {
        error_node(node, "要素型が未確定の空配列にはメソッド`%.*s`を使えません（型注釈で要素型を明示してください）",
            node->len, node->name);
        return &ty_unknown;
    }
    return refined;
}

static Type* check_append(Node* node, Type* obj) {
    Node* recv = node->left_child;
    bool lvalue = recv->kind == ND_LVAR || recv->kind == ND_GVAR
        || recv->kind == ND_CAPVAR || recv->kind == ND_INDEX
        || (recv->kind == ND_MEMBER && !recv->func)
        || (recv->kind == ND_UNARY && recv->op.unop == OP_DEREF);
    if (!lvalue) {
        error_node(node, "`append`の対象は変数・フィールド・配列の要素でなければなりません");
    }
    // 借用引数: 読み取り専用の引数への append は禁止
    if (place_borrow_kind(recv) == BORROW_RO) {
        Node* root = place_root(recv);
        error_node(node, "読み取り専用の引数`%.*s`は書き換えられません", root->len, root->name);
    }
    Type* expected_list[MAX_PARAMS] = {};
    // [char] へ追加する値は int の文字コード
    expected_list[0] = elem_value_type(obj->elem);
    Type* arg_types[MAX_PARAMS];
    int nargs = check_args_expected(node->args, arg_types, expected_list);
    // inf 型の要素への int の追加は広げる
    if (nargs == 1 && obj->elem && is_inf_type(obj->elem) && arg_types[0]->kind == TY_INT) {
        widen_in_place(node->args);
        arg_types[0] = &ty_inf;
    }
    if (nargs != 1) {
        error_node(node, "`append`の引数は1個ですが、%d個が指定されています", nargs);
    } else if (arg_types[0]->kind != TY_UNKNOWN && obj->elem->kind != TY_UNKNOWN
            && !type_equals(elem_value_type(obj->elem), arg_types[0])) {
        error_node(node, "`append`の引数には`%s`が必要ですが、`%s`が指定されています%s", type_text(elem_value_type(obj->elem)), type_text(arg_types[0]), defaulted_lambda_suffix_pair(elem_value_type(obj->elem), arg_types[0]));
    } else if (nargs == 1 && obj->elem->kind == TY_UNKNOWN && arg_types[0]->kind != TY_UNKNOWN) {
        // 要素型がまだ決まっていない受け側は、この append で確定させる
        refine_append_target(recv, arg_types[0]);
    }
    if (!lvalue || nargs != 1) {
        // 形が壊れた呼び出しは書き換えない。キャプチャ有効時（LSP）は
        // error_node から戻ってくるため、ND_APPEND の不変条件（対象は
        // スロット、引数は1個）を満たさないノードを残さないこと
        return &ty_unknown;
    }
    // 束縛コピー: 追加する値が配列なら、受け側と独立な
    // 複製を追加する
    if (nargs == 1) {
        node->args = bind_copy(node->args, arg_types[0]);
    }
    node->kind = ND_APPEND;
    // Drop: 本物の append である印。成長時の古いブロック
    // 解放は、後段解析が対象の根の無汚染を証明できた場合に付ける
    node->append_checked = true;
    return &ty_int;
}

// 矢印の pop 側の代入を仕上げる。call は検査済みの dunder 呼び出しで、
// 要素の型 elem を返す。対象がクラスへの添字なら、値としての検査で
// `__getitem__` 呼び出しへ書き換え済みなので、check_assign と同じく
// `__setitem__` 呼び出しへ組み替える。それ以外の対象は ND_ASSIGN に
// 組み替え、右辺は検査済みの前提で check_assign の対象側の型記録だけを
// なぞる（対象を値として再検査すると添字の書き換えが二重になるため）
static Type* finish_arrow_assign(Node* node, Node* target, Node* call, Type* elem, const char* opname) {
    // 一時キー射影で作った読み取りブロックが対象なら、
    // 通常の __getitem__ 呼び出しへ組み直してから従来の判定へ進む
    if (target->kind == ND_BLOCK && target->proj_key) {
        Node* undo = dict_proj_undo(target);
        if (undo) {
            target = undo;
        }
    }
    if (target->kind == ND_MCALL && target->func
            && ((target->len == 11 && !memcmp(target->name, "__getitem__", 11))
                || is_dict_get(target))) {
        Node* idx = malloc(sizeof(Node));
        memcpy(idx, target->args, sizeof(Node));
        idx->next = NULL;
        if (target->left_child->type && is_str_type(target->left_child->type)) {
            // str への矢印代入も値セマンティクスガード経由。
            //読み取り専用借用を根に持つ場所は、
            // 通常代入と同じくここで止める（`__setitem__` への
            // 組み替えが先に走るこの分岐では、後段の借用チェック
            // まで到達しないため）
            if (place_borrow_kind(target->left_child) == BORROW_RO) {
                Node* root = place_root(target->left_child);
                error_node(node, "読み取り専用の引数`%.*s`は書き換えられません", root->len, root->name);
            }
            rewrite_str_setitem(node, target->klass, target->left_child, idx, target->args->type, elem, call, target->left_child->type);
            return elem;
        }
        rewrite_to_setitem(node, target->klass, target->left_child, idx, target->args->type, elem, call);
        return elem;
    }
    bool assignable = target->kind == ND_LVAR || target->kind == ND_GVAR
        || target->kind == ND_CAPVAR || target->kind == ND_INDEX
        || (target->kind == ND_MEMBER && !target->func);
    if (!assignable) {
        error_node(node, "演算子`%s`の代入先は変数・フィールド・配列の要素でなければなりません", opname);
        return &ty_unknown;
    }
    // 借用引数: この代入は check_assign を通らないため、
    // 読み取り専用の引数への矢印代入もここで止める
    if (place_borrow_kind(target) == BORROW_RO) {
        Node* root = place_root(target);
        error_node(node, "読み取り専用の引数`%.*s`は書き換えられません", root->len, root->name);
        return &ty_unknown;
    }
    node->kind = ND_ASSIGN;
    node->left_child = target;
    node->right_child = call;
    if (target->kind == ND_LVAR) {
        Type* recorded = tc_slot_type(layout_frame_slot_index(target->offset));
        check_assign_type(target, recorded, elem);
        if (!recorded && elem->kind != TY_UNKNOWN) {
            tc_set_slot_type(layout_frame_slot_index(target->offset), elem);
        }
        target->type = tc_slot_type(layout_frame_slot_index(target->offset));
    } else if (target->kind == ND_GVAR) {
        Type* recorded = find_global_type(target);
        check_assign_type(target, recorded, elem);
        if (recorded->kind == TY_UNKNOWN) {
            record_global_type(target, elem);
        }
        target->type = find_global_type(target);
    } else if (target->kind == ND_CAPVAR) {
        // target->type は値としての検査で確定した捕捉変数の型
        if (target->type && target->type->kind != TY_UNKNOWN && elem->kind != TY_UNKNOWN
                && !type_equals(target->type, elem)) {
            error_node(target, "変数`%.*s`の型は`%s`ですが、`%s`が代入されています%s", target->len, target->name, type_text(target->type), type_text(elem), defaulted_lambda_suffix_pair(target->type, elem));
        }
    } else if (target->kind == ND_INDEX) {
        // 配列の要素への代入（クラスへの添字は上で処理済み）。
        // target->type は要素の型
        if (target->type && target->type->kind != TY_UNKNOWN && elem->kind != TY_UNKNOWN
                && !type_equals(target->type, elem)) {
            error_node(node, "配列の要素は`%s`ですが、`%s`が代入されています%s", type_text(target->type), type_text(elem), defaulted_lambda_suffix_pair(target->type, elem));
        }
    } else if (member_field(target)) {
        Field* field = member_field(target);
        Type* stored = elem;
        if (is_inf_type(field->type) && elem->kind == TY_INT) {
            node->right_child = widen_to_inf(node->right_child);
            stored = &ty_inf;
        }
        check_field_store(target, field, stored);
    }
    tc_mark_assigned_target(target);
    return elem;
}

// 配列への `<-`: `a <- x` は `a.append(x)` の糖衣として、
// check_append と同じ検証を経て ND_APPEND へ書き換える。対象が Dict
// の要素（`__getitem__` 呼び出しへ書き換え済み）なら、
// 書き戻し・融合の組み立て（check_mcall_dict_elem）に、合成した
// append 呼び出しの形で渡す。そちらは引数を未検査で受ける前提の
// ため、この関数では Dict 経路に限り値側 b をまだ検査しない。対象が
// 通常の場所なら、b を要素型の期待つきで検査し、check_append の後段
// （inf の広げ・型照合・要素型の確定・束縛コピー）をそのままなぞる。
// 戻り値は append と同じ新しい長さ（int）
static Type* check_arrow_append(Node* node, Node* a, Node* b, Type* lt) {
    // 一時キー射影の読み取りブロックが対象なら、通常の
    // __getitem__ 呼び出しへ組み直す（check_mcall と同じ）
    if (a->kind == ND_BLOCK && a->proj_key) {
        Node* undo = dict_proj_undo(a);
        if (undo) {
            a = undo;
            node->left_child = a;
        }
    }
    // Dict 要素: `d[k] <- x` は `d[k].append(x)` と同じ組み立てへ
    if (a->kind == ND_MCALL && a->func
            && a->len == 11 && !memcmp(a->name, "__getitem__", 11)
            && is_dict_class(a->klass)) {
        Node* fake = create_node(ND_MCALL);
        fake->tok = node->tok;
        fake->name = (char*)"append";
        fake->len = 6;
        fake->left_child = a;
        fake->args = b;
        Type* ret = check_mcall_dict_elem(fake, lt, NULL);
        // fake は書き戻しブロック等へ置き換え済みなので、矢印ノード
        // 自身へ写す（文の連鎖は保つ）
        Node* saved_next = node->next;
        *node = *fake;
        node->next = saved_next;
        return ret;
    }
    bool lvalue = a->kind == ND_LVAR || a->kind == ND_GVAR
        || a->kind == ND_CAPVAR || a->kind == ND_INDEX
        || (a->kind == ND_MEMBER && !a->func)
        || (a->kind == ND_UNARY && a->op.unop == OP_DEREF);
    if (!lvalue) {
        error_node(node, "`append`の対象は変数・フィールド・配列の要素でなければなりません");
    }
    // 借用引数: 読み取り専用の引数への append は禁止
    // （check_append と同じ）
    if (place_borrow_kind(a) == BORROW_RO) {
        Node* root = place_root(a);
        error_node(node, "読み取り専用の引数`%.*s`は書き換えられません", root->len, root->name);
    }
    // 値側は要素型を期待型として1回だけ検査する（check_append の
    // check_args_expected と同じ。[char] の要素は int の文字コード）
    expected_type = elem_value_type(lt->elem);
    Type* rt = check_node(b);
    expected_type = NULL;
    // inf 型の要素への int の追加は広げる
    if (lt->elem && is_inf_type(lt->elem) && rt->kind == TY_INT) {
        widen_in_place(b);
        rt = &ty_inf;
    }
    if (rt->kind != TY_UNKNOWN && lt->elem->kind != TY_UNKNOWN
            && !type_equals(elem_value_type(lt->elem), rt)) {
        error_node(node, "`append`の引数には`%s`が必要ですが、`%s`が指定されています%s", type_text(elem_value_type(lt->elem)), type_text(rt), defaulted_lambda_suffix_pair(elem_value_type(lt->elem), rt));
    } else if (lt->elem->kind == TY_UNKNOWN && rt->kind != TY_UNKNOWN) {
        // 要素型がまだ決まっていない受け側は、この append で確定させる
        refine_append_target(a, rt);
    }
    if (!lvalue) {
        // 形が壊れた対象は書き換えない（check_append と同じ）
        return &ty_unknown;
    }
    node->kind = ND_APPEND;
    node->left_child = a;
    // 束縛コピー: 追加する値が配列なら、受け側と独立な
    // 複製を追加する
    node->args = bind_copy(b, rt);
    // Drop: 本物の append である印（check_append と同じ）
    node->append_checked = true;
    return &ty_int;
}

// 矢印演算子: `A <- B` と `A -> B` を、オペランドの型で
// dunder プロトコル呼び出し・代入へ書き換える。演算子は
// 通常メソッドを直接呼ばず、dunder 書き換えの規則で
// プロトコルメソッドへだけ展開する（通常メソッドは dunder のラッパー）。
//   A <- B: 1) A.__push_back__(B)   2) A = B.__pop_front__()
//   A -> B: 1) B.__push_front__(A)  2) B = A.__pop_back__()
// どれにも当たらなければエラー。矢印同士の連鎖は、どちらの向きに
// 結合しても意味が曖昧なのでエラーにする
static Type* check_arrow(Node* node) {
    bool left_arrow = node->kind == ND_ARROW_L;
    const char* opname = left_arrow ? "<-" : "->";
    Node* a = node->left_child;
    Node* b = node->right_child;
    if (a->kind == ND_ARROW_L || a->kind == ND_ARROW_R
            || b->kind == ND_ARROW_L || b->kind == ND_ARROW_R) {
        error_node(node, "矢印演算子は連鎖できません");
        check_node(a);
        check_node(b);
        return &ty_unknown;
    }
    RecvLowering recv = left_arrow ? place_receiver_lowering(a, "append", 6, b) : RECV_KEEP;
    if (recv != RECV_KEEP) {
        Lowering lw;
        place_init(&lw);
        Node* arrow = create_node(node->kind);
        *arrow = *node;
        arrow->next = NULL;
        if (recv == RECV_CLASS_INDEX) {
            Type* elem = elem_value_type(place_peek_type(a)->elem);
            arrow->right_child = place_hoist(&lw, b, elem, false);
        }
        if (recv == RECV_KEYS) {
            place_hoist_keys(&lw, a, b);
        } else {
            arrow->left_child = place_lower(a, PLACE_VIEW, &lw);
        }
        return place_finish(node, &lw, arrow);
    }
    Type* lt = check_node(a);
    // 配列への `<-` は append の糖衣。push 側の dunder
    // 判定・pop 側より先に拾う（左が配列なら意味は append で確定
    // させる。Deque/Heap はクラス型なのでここには来ない）。値側の
    // 検査は check_arrow_append の側で行う
    if (left_arrow && lt->kind == TY_ARRAY) {
        reject_unmarked_write(current_fn, a, node);
        return check_arrow_append(node, a, b, lt);
    }
    Type* rt = check_node(b);

    // 1) push 側: `<-` は A の `__push_back__`、`->` は B の `__push_front__`
    {
        Type* ct = left_arrow ? lt : rt;
        Type* vt = left_arrow ? rt : lt;
        const char* dunder = left_arrow ? "__push_back__" : "__push_front__";
        int dlen = left_arrow ? 13 : 14;
        Class* klass = ct->kind == TY_UNKNOWN ? NULL : class_of(ct);
        Type* margs[1] = { vt };
        bool merr = false;
        Function* method = klass ? resolve_method_soft(node, klass, (char*)dunder, dlen, margs, 1, &merr) : NULL;
        if (merr) {
            return &ty_unknown;
        }
        if (method) {
            reject_unmarked_write(current_fn, left_arrow ? a : b, node);
            dict_mark_write(left_arrow ? a : b);
            if (left_arrow) {
                return rewrite_to_mcall(node, lt, rt, dunder, dlen, method);
            }
            // `A -> B` はレシーバと引数の並びが逆なので、手で組み替える
            if (method->nparams != 2) {
                error_node(node, "クラス`%.*s`のメソッド`%.*s`の引数は1個ですが、%d個が定義されています", klass->len, klass->name, dlen, dunder, method->nparams - 1);
            }
            if (method->param_types[1] && vt->kind != TY_UNKNOWN && !type_equals(method->param_types[1], vt)) {
                error_node(node, "クラス`%.*s`のメソッド`%.*s`の引数には`%s`が必要ですが、`%s`が指定されています%s", klass->len, klass->name, dlen, dunder, type_text(method->param_types[1]), type_text(vt), defaulted_lambda_suffix(vt));
            }
            a = prepare_boundary_arg(a, method->nparams > 1 ? method->param_types[1] : NULL);
            node->kind = ND_MCALL;
            node->name = (char*)dunder;
            node->len = dlen;
            node->func = method;
            node->klass = klass;
            node->left_child = b;
            node->args = a;
            node->args->next = NULL;
            return checked_return_type(method);
        }
    }

    // 2) pop 側: `<-` は B.__pop_front__() を A へ、`->` は A.__pop_back__() を B へ
    {
        Node* cont = left_arrow ? b : a;
        Type* ct = left_arrow ? rt : lt;
        Node* target = left_arrow ? a : b;
        const char* dunder = left_arrow ? "__pop_front__" : "__pop_back__";
        int dlen = left_arrow ? 13 : 12;
        Class* klass = ct->kind == TY_UNKNOWN ? NULL : class_of(ct);
        Function* method = klass ? find_callable_arity(klass, (char*)dunder, dlen, 1) : NULL;
        if (method) {
            if (method->nparams != 1) {
                error_node(node, "クラス`%.*s`の`%.*s`は引数を取れません", klass->len, klass->name, dlen, dunder);
                return &ty_unknown;
            }
            reject_unmarked_write(current_fn, cont, node);
            reject_unmarked_write(current_fn, target, node);
            dict_mark_write(cont);
            Type* elem = checked_return_type(method);
            Node* call = create_node(ND_MCALL);
            call->tok = node->tok;
            call->left_child = cont;
            call->klass = klass;
            call->func = method;
            call->name = (char*)dunder;
            call->len = dlen;
            call->type = elem;
            return finish_arrow_assign(node, target, call, elem, opname);
        }
    }

    error_node(node, "`%s`型と`%s`型の値に演算子`%s`は使えません", type_text(lt), type_text(rt), opname);
    return &ty_unknown;
}

// prelude の Dict かどうか（実体化済みなら origin で判定する）。
// is_deque と同じ流儀
static bool is_dict_class(Class* klass) {
    return class_has_lang(klass, "dict");
}

// prelude の OrderedMap かどうか。読み取り d[k] がキーを登録しない点は Dict と同じで、
// 値が参照クラスのときだけ、読んだ実体が書き換えられ得るため登録して返す
static bool is_ordered_map_class(Class* klass) {
    return class_has_lang(klass, "ordered_map");
}

// 型検査用の一時スロット（tc_temp_slot）の読み書きノードを作る。
// append の要素型確定などで参照できるよう、スロット型表にも記録する
Node* tc_slot_node(int off, Type* type, Token* tok) {
    if (type) {
        tc_set_slot_type(layout_frame_slot_index(off), type);
    }
    Node* n = create_node(ND_LVAR);
    n->offset = off;
    n->type = type;
    n->tok = tok;
    return n;
}

// 一時スロットへの合成代入（束縛コピーは呼び出し側で包む）。
// tc_slot_node がスロット型表へ型を記録する
Node* tc_slot_assign(int off, Node* value, Type* type, Token* tok) {
    Node* a = create_node(ND_ASSIGN);
    a->left_child = tc_slot_node(off, type, tok);
    a->right_child = value;
    a->type = type;
    a->tok = tok;
    return a;
}

// レシーバと引数への借用を適用する。明示 ro を根に持つ
// クラス・配列のレシーバに対しては ro self のメソッドだけを許す。
static void finish_mcall_borrow(Node* node, Function* method) {
    Type* rt = node->left_child->type;
    if (rt && (rt->kind == TY_ARRAY || rt->kind == TY_CLASS)
            && place_borrow_kind(node->left_child) == BORROW_RO
            && method->param_borrow[0] != BORROW_RO) {
        Node* root = place_root(node->left_child);
        error_node(node, "読み取り専用の引数`%.*s`には、読み取り専用でないメソッド`%.*s`は呼べません", root->len, root->name, node->len, node->name);
    }
    prepare_boundary_args(node, method, 1);
    apply_borrow_arg(&node->left_child, method, 0, node);
    apply_borrow_args(node, method, 1);
}


// キャッシュ付き区間和: [int] 配列への `sum(l..r)` /
// `sum(l..=r)` / `sum(Range値)` を ND_RANGESUM へ書き換える。
// 引数なしの `sum()` は従来どおり prelude のメソッドに任せるため、
// ここでは引数がある形だけを受ける。対象は [int] だけ: 累積和の
// 差で区間和を出す方式は、inf の飽和加算（INF を含む累積和同士の
// 差が不定になる）や str・クラス要素の `+` では成り立たないため、
// 他の要素型は明示エラーにする。要素型不明（空リテラル等。実行時
// レイアウトは int）と型変数（実体化で int に決まる形）は通す。
// レシーバは読み取り専用として扱う（キャッシュの構築はヘッダへの
// 内部的な書き込みで、観測できる変更ではない）ため、ro 借用引数
// への呼び出しも許す。適用できなければ NULL（従来形へ落とす）
static Type* check_rangesum(Node* node, Type* obj) {
    if (obj->kind != TY_ARRAY || node->len != 3
            || memcmp(node->name, "sum", 3) || !node->args) {
        return NULL;
    }
    Type* arg_types[MAX_PARAMS];
    int nargs = check_args(node->args, arg_types);
    if (nargs != 1) {
        error_node(node, "`sum`の引数は0個か範囲1個ですが、%d個が指定されています", nargs);
        return &ty_unknown;
    }
    Type* elem = obj->elem;
    if (!elem || (elem->kind != TY_INT && elem->kind != TY_UNKNOWN
            && elem->kind != TY_VAR)) {
        error_node(node, "範囲付きの`sum(l..r)`は`[int]`にだけ使えます（`%s`には使えません。全要素の和は引数なしの`sum()`を使ってください）", type_text(obj));
        return &ty_unknown;
    }
    Node* arg = node->args;
    Type* at = arg_types[0];
    // `l..r` の字面形（Range の構築呼び出し）は、Range 実体を
    // 作らずに端の式へ分解する。明示の `Range(l, r, incl)` も同じ
    if (arg->kind == ND_FUNCALL && arg->klass
            && class_has_lang(arg->klass, "range")
            && arg->args && arg->args->next && arg->args->next->next
            && !arg->args->next->next->next
            && arg->args->next->next->kind == ND_NUM) {
        Node* lo = arg->args;
        Node* hi = lo->next;
        long incl = hi->next->val;
        lo->next = NULL;
        hi->next = NULL;
        node->kind = ND_RANGESUM;
        node->args = lo;
        node->right_child = hi;
        node->val = incl ? 1 : 0;
        node->func = NULL;
        node->klass = NULL;
        node->type = &ty_int;
        spell_rangesum_used = true;
        return &ty_int;
    }
    // Range 値そのもの（変数・戻り値・rev 等）。フィールド配置が
    // prelude の Range（lo / hi / incl）であることを確かめる
    Class* rk = at && at->kind == TY_CLASS ? class_of(at) : NULL;
    bool range_shape = class_has_lang(rk, "range");
    if (range_shape) {
        int seen = 0;
        for (Field* f = rk->fields; f; f = f->next) {
            if (f->len == 2 && !memcmp(f->name, "lo", 2) && f->offset == 0) seen |= 1;
            if (f->len == 2 && !memcmp(f->name, "hi", 2) && f->offset == layout_word_bytes()) seen |= 2;
            if (f->len == 4 && !memcmp(f->name, "incl", 4) && f->offset == 2 * layout_word_bytes()) seen |= 4;
        }
        range_shape = seen == 7;
    }
    if (!range_shape) {
        error_node(arg, "`sum`の範囲引数には`l..r`の形の範囲が必要ですが、`%s`が指定されています", type_text(at));
        return &ty_unknown;
    }
    node->kind = ND_RANGESUM;
    node->right_child = NULL;
    node->val = 2;
    node->func = NULL;
    node->klass = NULL;
    node->type = &ty_int;
    spell_rangesum_used = true;
    return &ty_int;
}

// 追加の型変数を持つ配列メソッド（sort_by / sorted_by / min_by /
// max_by / map）の判定と、順序比較可能性・ネスト本体検査の補助
static bool is_array_ext_method(char* name, int len, bool* needs_order, bool* is_map) {
    *needs_order = false;
    *is_map = false;
    if ((len == 7 && !memcmp(name, "sort_by", 7))
            || (len == 9 && !memcmp(name, "sorted_by", 9))
            || (len == 6 && !memcmp(name, "min_by", 6))
            || (len == 6 && !memcmp(name, "max_by", 6))
            || (len == 12 && !memcmp(name, "__heap_order", 12))) {
        *needs_order = true;
        return true;
    }
    if (len == 3 && !memcmp(name, "map", 3)) {
        *is_map = true;
        return true;
    }
    return false;
}

typedef enum { ORDER_OK, ORDER_UNSUPPORTED, ORDER_BAD_LT } OrderStatus;

static OrderStatus type_orderable_status(Type* t) {
    if (!t) {
        return ORDER_OK;
    }
    switch (t->kind) {
        case TY_INT:
        case TY_I32:
        case TY_U8:
        case TY_INF:
        case TY_FLOAT:
        case TY_CHAR:
        case TY_ADDR:
        case TY_UNKNOWN:
        case TY_VAR:
            return ORDER_OK;
        case TY_TUPLE:
            for (int i = 0; i < t->count; i++) {
                OrderStatus st = type_orderable_status(t->elems[i]);
                if (st != ORDER_OK) {
                    return st;
                }
            }
            return ORDER_OK;
        case TY_ARRAY:
            return type_orderable_status(t->elem);
        case TY_CLASS: {
            Class* k = class_of(t);
            if (!k) {
                return ORDER_UNSUPPORTED;
            }
            Type* margs[1] = { t };
            ResKind rk;
            Function* lt = resolve_callable(k, "__lt__", 6, margs, 1, &rk);
            if (!lt) {
                return ORDER_UNSUPPORTED;
            }
            Type* lr = checked_return_type(lt);
            return is_bool_type(lr) ? ORDER_OK : ORDER_BAD_LT;
        }
        default:
            return ORDER_UNSUPPORTED;
    }
}

static int tc_nested_depth = 0;

// 戻り型注釈の無いトップレベル関数・非テンプレートメソッドを、関数参照や
// `__lt__` 判定の時点でオンデマンド検査して戻り型を確定する
static void check_function_body_nested(Function* fn) {
    if (!fn || fn->tc_done || fn->tc_in_progress || fn->is_lambda || fn->memo
            || fn->tparam_count > 0
            || (fn->klass && fn->klass->tparam_count > 0)) {
        return;
    }
    if (tc_nested_depth >= 64) {
        return;
    }
    TcSlots saved_slots = tc_slots;
    tc_slots = (TcSlots){0};
    Function* saved_enclosing[64];
    int saved_enclosing_depth = tc_enclosing_depth;
    memcpy(saved_enclosing, tc_enclosing, sizeof(tc_enclosing));
    Function* saved_fn = current_fn;
    Type* saved_return = current_return;
    bool saved_bare_return = current_bare_return;
    bool saved_valued_return = current_valued_return;
    Capture* saved_captures = current_captures;
    int saved_loop_depth = tc_loop_depth;
    bool saved_defer = defer_funcref;
    Type* saved_expected = expected_type;
    int saved_rf_suppress = tc_read_fusion_suppress;

    tc_nested_depth++;
    tc_loop_depth = 0;
    defer_funcref = false;
    expected_type = NULL;
    current_captures = NULL;
    tc_read_fusion_suppress = 0;

    if (fn->klass && fn->klass->origin) {
        fn->tc_wanted = true;
    }
    check_function_body(fn);
    collect_wanted(fn->body);

    tc_nested_depth--;
    free(tc_slots.types);
    free(tc_slots.assigned);
    tc_slots = saved_slots;
    memcpy(tc_enclosing, saved_enclosing, sizeof(tc_enclosing));
    tc_enclosing_depth = saved_enclosing_depth;
    current_fn = saved_fn;
    current_return = saved_return;
    current_bare_return = saved_bare_return;
    current_valued_return = saved_valued_return;
    current_captures = saved_captures;
    tc_loop_depth = saved_loop_depth;
    defer_funcref = saved_defer;
    expected_type = saved_expected;
    tc_read_fusion_suppress = saved_rf_suppress;
}

// `Heap<T>(key)` は、key の戻り型を型引数に持つ比較関数
// `key(a) < key(b)` を作って Heap へ渡す構築に書き換える。比較関数は
// sort_by と同じ __array_ext<T, U> の __heap_order で作る（受け手の
// 空配列は型を決めるためだけのもの）
static Type* check_keyed_heap(Node* node, Class* klass, Type* expected) {
    Type* elem = NULL;
    if (node->ctor_targ_count == 1) {
        elem = node->ctor_targs[0];
    } else if (expected && expected->kind == TY_CLASS && expected->targ_count == 1
            && (expected->klass->origin ? expected->klass->origin : expected->klass)
                == (klass->origin ? klass->origin : klass)) {
        elem = expected->targs[0];
    }
    if (!elem) {
        error_node(node, "順序キーつきの Heap は要素型を指定してください（`Heap<int>(-_)` のように書きます）");
        return &ty_unknown;
    }
    Node* recv = create_node(ND_ARRAY);
    recv->tok = node->tok;
    recv->type = array_type(elem);
    Node* order = make_mcall(recv, NULL, NULL, "__heap_order", 12);
    order->tok = node->tok;
    order->args = node->args;
    order->type = check_array_ext_mcall(order, recv->type, NULL);
    Node* keyed = create_node(ND_BOOL);
    keyed->tok = node->tok;
    keyed->val = 1;
    keyed->type = bool_type();
    order->next = keyed;
    node->args = order;
    Type* arg_types[MAX_PARAMS] = { order->type, keyed->type };
    return check_construct(node, klass, arg_types, 2, expected, NULL);
}

// `__lt_if_ordered(a, b)` は、型に順序があれば `a < b`、無ければ false。
// 順序の無い型の Heap はキーつきでしか構築できず、その場合この比較は
// 実行されない
static Type* check_lt_if_ordered(Node* node) {
    Node* a = node->args;
    Node* b = a->next;
    Type* ta = check_node(a);
    Type* tb = check_node(b);
    Node* next = node->next;
    Node* result;
    if (type_orderable_status(ta) == ORDER_OK) {
        a->next = NULL;
        result = bool_binop_typed(OP_LT, a, b, node->tok);
        result->type = check_binop_rest(result, ta, tb);
    } else {
        result = create_node(ND_BOOL);
        result->tok = node->tok;
        result->type = bool_type();
    }
    *node = *result;
    node->next = next;
    return node->type;
}

// 追加の型変数を持つ配列メソッド（sort_by / sorted_by / min_by / max_by /
// map）の検査と __array_ext<T, U> への実体化。
// 対象外なら NULL を返して通常の array<T> 解決へ落とす
static Type* check_array_ext_mcall(Node* node, Type* obj, Type* outer_expected) {
    if (obj->kind != TY_ARRAY) {
        return NULL;
    }
    bool needs_order = false;
    bool is_map = false;
    if (!is_array_ext_method(node->name, node->len, &needs_order, &is_map)) {
        return NULL;
    }
    Class* ext_tmpl = find_class("__array_ext", 11);
    if (!ext_tmpl) {
        return NULL;
    }
    Type* elem = type_default_unknown(obj->elem);
    Type* elem_val = (elem && (elem->kind == TY_CHAR || elem->kind == TY_I32 || elem->kind == TY_U8)) ? &ty_int : elem;
    Type* fparams[1] = { elem_val };
    // map は外側の期待配列型 [U] の要素型をラムダ本体の期待戻り型へ
    // 伝播する（空 Dict・入れ子ラムダ・inf 拡張のため）
    Type* exp_ret = &ty_unknown;
    if (is_map && outer_expected && outer_expected->kind == TY_ARRAY
            && outer_expected->elem && outer_expected->elem->kind != TY_UNKNOWN
            && outer_expected->elem->kind != TY_VOID
            && !type_has_unknown(outer_expected->elem)
            && !type_has_var(outer_expected->elem)) {
        exp_ret = elem_value_type(outer_expected->elem);
    }
    Type* exp_fn = func_type(fparams, 1, exp_ret);
    Type* expected_list[MAX_PARAMS] = { exp_fn };
    Type* arg_types[MAX_PARAMS];
    int nargs = check_args_expected(node->args, arg_types, expected_list);
    if (nargs != 1) {
        error_node(node, "クラス`array`のメソッド`%.*s`の引数は1個ですが、%d個が指定されています",
            node->len, node->name, nargs);
        return &ty_unknown;
    }
    Type* ft = arg_types[0];
    if (ft->kind == TY_UNKNOWN) {
        if (!node->args || node->args->kind != ND_FUNCREF) {
            error_node(node->args, "メソッド`%.*s`に渡す関数の型が分かりません（型注釈を付けてください）",
                node->len, node->name);
        }
        return &ty_unknown;
    }
    if (ft->kind != TY_FUNC) {
        error_node(node->args, "クラス`array`のメソッド`%.*s`の引数には関数が必要ですが、`%s`が指定されています",
            node->len, node->name, type_text(ft));
        return &ty_unknown;
    }
    if (ft->func_nparams != 1) {
        error_node(node->args, "クラス`array`のメソッド`%.*s`の引数には1引数の関数が必要ですが、`%s`が指定されています",
            node->len, node->name, type_text(ft));
        return &ty_unknown;
    }
    Type* p0 = ft->func_params[0];
    if (!p0 || p0->kind == TY_UNKNOWN) {
        error_node(node->args, "クラス`array`のメソッド`%.*s`に渡す関数の引数には型注釈が必要です（`%s`の型注釈を付けるか、ラムダを使ってください）",
            node->len, node->name, type_text(elem_val));
        return &ty_unknown;
    }
    if (!type_equals(elem_val, p0)) {
        error_node(node->args, "クラス`array`のメソッド`%.*s`の関数引数には`%s`を受ける関数が必要ですが、`%s`が指定されています%s",
            node->len, node->name, type_text(elem_val), type_text(ft), defaulted_lambda_suffix(ft));
        return &ty_unknown;
    }
    Type* ret = ft->func_ret ? ft->func_ret : &ty_unknown;
    if (ret->kind == TY_VOID) {
        error_node(node->args, "クラス`array`のメソッド`%.*s`に渡す関数は値を返す必要があります（`void`は使えません）",
            node->len, node->name);
        return &ty_unknown;
    }
    if (ret->kind == TY_UNKNOWN) {
        error_node(node->args, "クラス`array`のメソッド`%.*s`に渡す関数の戻り型が分かりません（戻り型を`-> 型`で注釈してください）",
            node->len, node->name);
        return &ty_unknown;
    }
    Type* u_type = ret;
    if (type_has_unknown(u_type)) {
        if (is_map && outer_expected && outer_expected->kind == TY_ARRAY
                && outer_expected->elem && !type_has_unknown(outer_expected->elem)
                && type_equals(u_type, outer_expected->elem)) {
            u_type = outer_expected->elem;
        } else {
            u_type = type_default_unknown(u_type);
        }
    }
    if (u_type->kind == TY_CHAR) {
        u_type = &ty_int;
    }
    if (needs_order) {
        OrderStatus ost = type_orderable_status(u_type);
        if (ost == ORDER_BAD_LT) {
            error_node(node, "クラス`array`のメソッド`%.*s`のキー型`%s`は順序比較（`<`）に対応していません（`__lt__`は`bool`を返す必要があります）",
                node->len, node->name, type_text(u_type));
            return &ty_unknown;
        }
        if (ost != ORDER_OK) {
            error_node(node, "クラス`array`のメソッド`%.*s`のキー型`%s`は順序比較（`<`）に対応していません",
                node->len, node->name, type_text(u_type));
            return &ty_unknown;
        }
    }
    Type* targs[2] = { elem, u_type };
    Class* inst = instantiate(ext_tmpl, targs, 2);
    Function* method = find_callable(inst, node->name, node->len);
    if (!method) {
        error_node(node, "クラス`array`にメソッド`%.*s`は定義されていません", node->len, node->name);
        return &ty_unknown;
    }
    node->func = method;
    node->klass = inst;
    finish_mcall_borrow(node, method);
    return effective_return_type(method);
}

// レシーバ検査済みのメソッド呼び出しの本体。obj はレシーバの型
static Type* check_mcall_checked(Node* node, Type* obj, Type* outer_expected) {
    if (node->len == 3 && !memcmp(node->name, "len", 3) && (obj->kind == TY_ARRAY || obj->kind == TY_UNKNOWN)) {
        Type* arg_types[MAX_PARAMS];
        int nargs = check_args(node->args, arg_types);
        if (nargs != 0) {
            error_node(node, "`len`の引数は0個ですが、%d個が指定されています", nargs);
        }
        node->kind = ND_LEN;
        return &ty_int;
    }
    if (obj->kind == TY_UNKNOWN) {
        Type* arg_types[MAX_PARAMS];
        check_args(node->args, arg_types);
        // 型が分からないまま通すと、メソッドが解決できないノードが
        // codegen に渡ってコンパイラが落ちる。スライスの
        // 対象と同じく、型を明示してもらう
        error_node(node, "型が分からない値にメソッド`%.*s`は使えません（型注釈で型を明示してください）", node->len, node->name);
        return &ty_unknown;
    }
    if (obj->kind == TY_ARRAY && node->len == 6 && !memcmp(node->name, "append", 6)) {
        return check_append(node, obj);
    }
    if (obj->kind == TY_ARRAY && type_has_unknown(obj->elem)) {
        obj = finalize_empty_array_receiver(node, obj);
        if (obj->kind == TY_UNKNOWN) {
            return &ty_unknown;
        }
    }
    {
        Type* rangesum = check_rangesum(node, obj);
        if (rangesum) {
            return rangesum;
        }
    }
    {
        Type* ext_ret = check_array_ext_mcall(node, obj, outer_expected);
        if (ext_ret) {
            return ext_ret;
        }
    }
    if (obj->kind == TY_FLOAT) {
        if (node->len == 7 && !memcmp(node->name, "__str__", 7)) {
            Type* arg_types[MAX_PARAMS];
            int nargs = check_args(node->args, arg_types);
            if (nargs != 0) {
                error_node(node, "`__str__`の引数は0個ですが、%d個が指定されています", nargs);
            }
            Node* recv = node->left_child;
            Node* call = make_float_str_call(recv);
            call->tok = node->tok;
            Node* nxt = node->next;
            *node = *call;
            node->next = nxt;
            Class* str_class = find_class("str", 3);
            return str_class ? str_class->type : &ty_unknown;
        }
        error_node(node, "`float`型の値にメソッド`%.*s`は使えません", node->len, node->name);
        return &ty_unknown;
    }
    if (obj->kind == TY_INF) {
        // inf 型の値で使えるメソッドは `__str__` と `__hash__`。
        // `__str__` は prelude の __inf_str への関数呼び出しへ書き換える
        if (node->len == 8 && !memcmp(node->name, "__hash__", 8)) {
            Type* arg_types[MAX_PARAMS];
            int nargs = check_args(node->args, arg_types);
            if (nargs != 0) {
                error_node(node, "`__hash__`の引数は0個ですが、%d個が指定されています", nargs);
            }
            Node* hash = inf_hash_expr(node->left_child, node->tok);
            Node* nxt = node->next;
            *node = *hash;
            node->next = nxt;
            return &ty_int;
        }
        if (node->len == 7 && !memcmp(node->name, "__str__", 7)) {
            Type* arg_types[MAX_PARAMS];
            int nargs = check_args(node->args, arg_types);
            if (nargs != 0) {
                error_node(node, "`__str__`の引数は0個ですが、%d個が指定されています", nargs);
            }
            Node* recv = node->left_child;
            Node* call = make_inf_str_call(recv);
            call->tok = node->tok;
            Node* nxt = node->next;
            *node = *call;
            node->next = nxt;
            Class* str_class = find_class("str", 3);
            return str_class ? str_class->type : &ty_unknown;
        }
        error_node(node, "`inf`型の値にメソッド`%.*s`は使えません", node->len, node->name);
        return &ty_unknown;
    }
    Class* klass = class_of(obj);
    if (!klass) {
        error_node(node, "`%s`型の値にメソッドは使えません", type_text(obj));
        return &ty_unknown;
    }
    // Range.step の幅が定数で 0 以下なら、実行時を待たずコンパイルエラーにする
    // （実行時に決まる幅は、__range_step_error が実行時エラーで止める）
    if (class_has_lang(klass, "range") && node->len == 4 && !memcmp(node->name, "step", 4)
            && node->args && !node->args->next) {
        long step_v;
        if (const_int_value(node->args, &step_v) && step_v <= 0) {
            error_node(node, "`Range.step`の幅は正の整数でなければなりません（定数 %ld は使えません）", step_v);
            return &ty_unknown;
        }
    }
    // 同名のメソッドが複数ある場合はオーバーロード解決へ
    if (count_callables(klass, node->name, node->len) >= 2) {
        Type* arg_types[MAX_PARAMS];
        int nargs = 0;
        Function* method = resolve_overloaded_call(node, klass, node->name, node->len, arg_types, &nargs);
        if (!method) {
            return &ty_unknown;
        }
        method = specialize(node, method, arg_types, nargs);
        node->func = method;
        node->klass = klass;
        // inf 型の引数への int の受け渡し、および（rw でない）[inf] への [int] は広げる
        {
            int wcount = nargs < method->nparams - 1 ? nargs : method->nparams - 1;
            if (wcount > 0) {
                widen_args(node->args, method->param_types + 1, method->param_borrow + 1, arg_types, wcount);
            }
        }
        Node* arg_cur = node->args;
        for (int i = 0; i < nargs && i + 1 < method->nparams; i++, arg_cur = arg_cur ? arg_cur->next : NULL) {
            Type* pt = method->param_types[i + 1];
            if (pt && arg_types[i]->kind != TY_UNKNOWN) {
                if (!type_equals(pt, arg_types[i])) {
                    error_node(node, "クラス`%.*s`のメソッド`%.*s`の引数には`%s`が必要ですが、`%s`が指定されています%s%s", klass->len, klass->name, node->len, node->name, type_text(pt), type_text(arg_types[i]), defaulted_lambda_suffix(arg_types[i]), rw_widen_suffix(method->param_borrow[i + 1] == BORROW_RW, pt, arg_types[i]));
                } else {
                    check_callback_type(arg_cur ? arg_cur : node, pt, arg_types[i]);
                }
            }
        }
        finish_mcall_borrow(node, method);
        return checked_return_type(method);
    }
    Function* method = find_callable(klass, node->name, node->len);
    if (!method) {
        // メソッドではなくフィールドなら、関数型フィールドの呼び出しとして
        // 値経由の呼び出しに書き換える（設計メモの決定）
        for (Field* f = klass->fields; f; f = f->next) {
            if (f->len == node->len && !memcmp(f->name, node->name, f->len)) {
                if (!check_field_access(node, klass, f)) {
                    return &ty_unknown;
                }
                Node* member = create_node(ND_MEMBER);
                member->left_child = node->left_child;
                member->name = node->name;
                member->len = node->len;
                member->tok = node->tok;
                member->klass = klass;
                member->offset = f->offset;
                member->type = f->type;
                node->kind = ND_VCALL;
                node->left_child = member;
                return check_vcall(node);
            }
        }
        error_node(node, "クラス`%.*s`にメソッド`%.*s`は定義されていません", klass->len, klass->name, node->len, node->name);
        return &ty_unknown;
    }
    if (!node->args && bit_intrinsic_op(obj, method) >= 0) {
        // `x.popcount()` / `x.ctz()`（括弧つき）も命令の単項演算へ
        node->kind = ND_UNARY;
        node->op.unop = (UnaryOp)bit_intrinsic_op(obj, method);
        node->func = NULL;
        node->klass = NULL;
        return &ty_int;
    }
    node->func = method;
    node->klass = klass;
    if (method->nparams == 0) {
        error_node(node, "`__read__`は直接呼べません。`in<%.*s>`と書いて読んでください", klass->len, klass->name);
        return &ty_unknown;
    }
    Type* expected_list[MAX_PARAMS] = {};
    for (int i = 0; i + 1 < method->nparams && i < MAX_PARAMS; i++) {
        expected_list[i] = method->param_types[i + 1];
    }
    Type* arg_types[MAX_PARAMS];
    int nargs = check_args_expected(node->args, arg_types, expected_list);
    // inf 型の引数への int の受け渡し、および（rw でない）[inf] への [int] は広げる
    {
        int wcount = nargs < method->nparams - 1 ? nargs : method->nparams - 1;
        if (wcount > 0) {
            widen_args(node->args, method->param_types + 1, method->param_borrow + 1, arg_types, wcount);
        }
    }
    method = specialize(node, method, arg_types, nargs);
    node->func = method;
    if (nargs != method->nparams - 1) {
        error_node(node, "クラス`%.*s`のメソッド`%.*s`の引数は%d個ですが、%d個が指定されています", klass->len, klass->name, node->len, node->name, method->nparams - 1, nargs);
    }
    Node* arg_cur = node->args;
    for (int i = 0; i < nargs && i + 1 < method->nparams; i++, arg_cur = arg_cur ? arg_cur->next : NULL) {
        Type* pt = method->param_types[i + 1];
        if (pt && arg_types[i]->kind != TY_UNKNOWN) {
            if (!type_equals(pt, arg_types[i])) {
                error_node(node, "クラス`%.*s`のメソッド`%.*s`の引数には`%s`が必要ですが、`%s`が指定されています%s%s", klass->len, klass->name, node->len, node->name, type_text(pt), type_text(arg_types[i]), defaulted_lambda_suffix(arg_types[i]), rw_widen_suffix(method->param_borrow[i + 1] == BORROW_RW, pt, arg_types[i]));
            } else {
                check_callback_type(arg_cur ? arg_cur : node, pt, arg_types[i]);
            }
        }
    }
    if (obj->kind == TY_INT && nargs == 1 && arg_types[0]->kind == TY_INT
            && method->from_prelude && method->len == 3 && !memcmp(method->name, "bit", 3)) {
        // `x.bit(i)` は呼び出しにせず `(x >> i & 1) == 1` へ書き換える
        // （シフトの検査も含めて同じ意味。小さな関数呼び出しを毎周出さない）
        Node* recv = node->left_child;
        Node* idx = node->args;
        idx->next = NULL;
        Node* shr = create_node(ND_BINOP);
        shr->op.binop = OP_SHR;
        shr->left_child = recv;
        shr->right_child = idx;
        shr->type = &ty_int;
        shr->tok = node->tok;
        Node* one1 = create_node(ND_NUM);
        one1->val = 1;
        one1->type = &ty_int;
        one1->tok = node->tok;
        Node* masked = create_node(ND_BINOP);
        masked->op.binop = OP_BITAND;
        masked->left_child = shr;
        masked->right_child = one1;
        masked->type = &ty_int;
        masked->tok = node->tok;
        Node* one2 = create_node(ND_NUM);
        one2->val = 1;
        one2->type = &ty_int;
        one2->tok = node->tok;
        Node* eq = create_node(ND_BINOP);
        eq->op.binop = OP_EQ;
        eq->left_child = masked;
        eq->right_child = one2;
        eq->type = bool_type();
        eq->tok = node->tok;
        // LSP のホバー・トークン用に、元のメンバ名（`bit`）を残す
        eq->name = node->name;
        eq->len = node->len;
        Node* nxt = node->next;
        *node = *eq;
        node->next = nxt;
        return bool_type();
    }
    finish_mcall_borrow(node, method);
    return checked_return_type(method);
}

// Dict の要素へのメソッド呼び出し。配列は値セマンティクス
// のため、`d[k]` の読み取りは一時コピーを返し、`d[k].append(v)` の
// ような書き換え系の呼び出しが辞書へ届かなかった。利用者が手で書く
// 回避策（tmp = d[k]; tmp.append(v); d[k] = tmp）へ、型検査で
// 書き換える:
//   辞書式とキー式を1回だけ評価して一時スロットへ退避し、
//   tmp = d[k]（通常の __getitem__。無いキーはゼロ値で生える）、
//   呼び出しを tmp に対して通常どおり検査し、d[k] = tmp へ書き戻す
//   （通常の __setitem__）。全体は値が呼び出しの戻り値になる
//   ND_BLOCK 式にし、一時スロットのうち配列のもの（要素のコピーと、
//   配列キーのコピー）はブロック終了ドロップで解放する。書き戻しは
//   __setitem__ の引数コピーに任せるため、tmp 側の値は呼び出し後も
//   tmp が所有し続け、解放してよい。読み取りだけのメソッドでも
//   書き戻しが付くが、意味は変わらない
// ---- Dict 要素への append の融合 ----
// `d[k].append(v)` の書き戻しは、要素の配列全体の
// コピーを往復させる（読み取りコピー・成長・書き戻し格納で
// Θ(長さ) が3回）。Dict の格納値は Dict 経由でしか届かず、
// 読み取りは常に深いコピーを返すため、格納実体は Dict が一意に
// 所有する。そこで append に限り、探査を __probe_update__ で
// 1回にし、格納スロット d.vs[e] へ直接 append する形へ融合する。
// 評価順は従来形と一致させる: 辞書式・キー式の評価 → 探査と
// 工場（ミス時）→ 引数の準備 → その後にスロットを解決して
// その場で append（成長時は旧バッキングだけを解放し、要素は
// 移送する）。生の内部ポインタを引数の評価をまたいで保持する
// ことはしない（引数は先にスロットへ退避し、場所は append の
// 生成コードが最後に解決する）
// ゲート: 引数の評価が対象 Dict を含む外部の状態を書き換え
// ないこと。ユーザーコードの呼び出しを含む引数は従来形へ
// 落とす（引数の中の呼び出しが同じキーへ書き込むと、従来形の
// 「スナップショット→公開」の意味論と結果が変わるため）。
// ただし __init__ が自明（フィールドへの代入のみ。一時キー
// 射影と同じ判定）なクラスの構築と、__init__ を持たない構築は、
// 評価で利用者コードが実質走らないため許可する。
// 環境変数 SPELL_DISABLE_DICT_APPEND_FUSION で融合を止められる

static bool dict_append_fusion_disabled(void) {
    static int cached = -1;
    if (cached < 0) {
        cached = getenv("SPELL_DISABLE_DICT_APPEND_FUSION") ? 1 : 0;
    }
    return cached == 1;
}

// 融合の引数ゲート（検査済みの引数を走査する）。root は対象
// Dict の根の変数で、それ自体への言及も従来形へ倒す
static bool dict_append_arg_quiet(Node* n, Node* root) {
    if (!n) {
        return true;
    }
    switch (n->kind) {
        case ND_FUNCALL:
            // 文字列リテラルは呼び出しの形でも純粋
            if (dict_opassign_is_str_lit(n)) {
                break;
            }
            // 構築は、__init__ が自明か存在しない場合だけ許可
            if (n->klass) {
                if (!n->func) {
                    break;
                }
                int nargs = 0;
                for (Node* a = n->args; a; a = a->next) {
                    nargs++;
                }
                if (proj_init_trivial(n->func, nargs)) {
                    break;
                }
            }
            return false;
        case ND_MCALL:
        case ND_VCALL:
        case ND_ASSIGN:
        case ND_OPASSIGN:
        case ND_APPEND:
        case ND_INPUT:
        case ND_MULTIASSIGN:
        case ND_ARROW_L:
        case ND_ARROW_R:
        case ND_CHAIN:
            return false;
        case ND_LAMBDA:
            // 生成自体は純粋（本体は評価されず、捕捉は値の複製）
            return true;
        case ND_LVAR:
        case ND_CAPVAR:
            if (root && root->kind == n->kind && root->offset == n->offset) {
                return false;
            }
            break;
        case ND_GVAR:
            if (root && root->kind == ND_GVAR && root->len == n->len
                    && !memcmp(root->name, n->name, n->len)) {
                return false;
            }
            break;
        default:
            break;
    }
    return dict_append_arg_quiet(n->left_child, root)
        && dict_append_arg_quiet(n->right_child, root)
        && dict_append_arg_quiet(n->cond, root)
        && dict_append_arg_quiet(n->then, root)
        && dict_append_arg_quiet(n->els, root)
        && dict_append_arg_quiet(n->init, root)
        && dict_append_arg_quiet(n->inc, root)
        && dict_append_arg_quiet(n->body, root)
        && dict_append_arg_quiet(n->args, root)
        && dict_append_arg_quiet(n->next, root);
}

// Dict 要素への append 専用の組み立て。融合できない
// 場合は書き戻し形を組み立てる（引数の検査は
// 対象の形に依らないため、どちらの形でも検査は1回で済む）
static Type* check_dict_elem_append(Node* node, Type* obj) {
    Node* getitem = node->left_child;
    Node* dict_expr = getitem->left_child;
    Node* key_expr = getitem->args;
    Class* dklass = getitem->klass;
    Type* dict_type = dict_expr->type;
    Type* key_type = key_expr->type;
    Token* tok = node->tok;

    int d_off = tc_temp_slot();
    int k_off = tc_temp_slot();
    int v_off = tc_temp_slot();
    int r_off = tc_temp_slot();

    Node* assign_d = tc_slot_assign(d_off, dict_expr, dict_type, tok);
    assign_d->no_bind_copy = true;
    Node* assign_k = tc_slot_assign(k_off, bind_copy(key_expr, key_type), key_type, tok);
    // 呼び出し本体は複写へ移し、レシーバを書き戻し用の一時
    // スロット読みにして通常どおり検査する
    Node* call = create_node(ND_MCALL);
    *call = *node;
    call->next = NULL;
    call->left_child = tc_slot_node(v_off, obj, tok);
    Type* ret = check_mcall_checked(call, obj, NULL);
    call->type = ret;

    // 融合の条件: append の形が確定し、融合が有効で、引数が
    // ゲートを通ること。格納配列 vs のフィールドも要る
    Field* vs_field = NULL;
    if (call->kind == ND_APPEND && !dict_append_fusion_disabled()) {
        for (Field* f = dklass->fields; f; f = f->next) {
            if (f->len == 2 && !memcmp(f->name, "vs", 2)) {
                vs_field = f;
                break;
            }
        }
        if (vs_field && !dict_append_arg_quiet(call->args,
                dict_opassign_root(dict_expr))) {
            vs_field = NULL;
        }
    }
    if (vs_field) {
        int e_off = tc_temp_slot();
        int a_off = tc_temp_slot();
        // e = d.__probe_update__(k): __getitem__ と同じ探査・工場
        // の意味論のまま要素番号だけを得る
        Node* probe = dict_opassign_mcall(tc_slot_node(d_off, dict_type, tok),
                "__probe_update__", 16, tc_slot_node(k_off, key_type, tok), tok);
        check_node(probe);
        Node* assign_e = tc_slot_assign(e_off, probe, &ty_int, tok);
        // 引数は場所の解決より前にスロットへ退避する（評価順は
        // 従来形と一致し、内部ポインタを引数評価をまたいで
        // 保持しない）
        Node* arg_node = call->args;
        Type* arg_type = arg_node->type;
        Node* assign_a = tc_slot_assign(a_off, arg_node, arg_type, tok);
        // 対象場所 d.vs[e] を組み立てる（解決は生成コード側）
        Node* member = create_node(ND_MEMBER);
        member->tok = tok;
        member->left_child = tc_slot_node(d_off, dict_type, tok);
        member->name = vs_field->name;
        member->len = vs_field->len;
        member->klass = dklass;
        member->offset = vs_field->offset;
        member->type = vs_field->type;
        Node* place = create_node(ND_INDEX);
        place->tok = tok;
        place->left_child = member;
        place->right_child = tc_slot_node(e_off, &ty_int, tok);
        place->type = obj;
        call->left_child = place;
        call->args = tc_slot_node(a_off, arg_type, tok);
        // 格納実体は Dict が一意に所有するため、成長時の旧
        // バッキングは解放してよい（書き戻しの一時コピーと
        // 同じ根拠。annot は名前のない一時スロット根を対象に
        // しないため、ここで直接立てる）
        call->append_free_old = true;
        Node* assign_r = tc_slot_assign(r_off, call, ret, tok);
        Node* block = create_node(ND_BLOCK);
        block->tok = tok;
        block->type = ret;
        block->owned_result_block = is_str_type(ret);
        Node* result = tc_slot_node(r_off, ret, tok);
        assign_d->next = assign_k;
        assign_k->next = assign_e;
        assign_e->next = assign_a;
        assign_a->next = assign_r;
        assign_r->next = result;
        block->body = assign_d;
        if (key_type && (key_type->kind == TY_ARRAY || is_str_type(key_type))) {
            DropVar* dv = calloc(1, sizeof(DropVar));
            dv->offset = k_off;
            dv->type = key_type;
            block->scope_drops = dv;
        }
        Node* saved_next = node->next;
        *node = *block;
        node->next = saved_next;
        return ret;
    }

    // 従来形（書き戻し）
    getitem->left_child = tc_slot_node(d_off, dict_type, tok);
    getitem->args = tc_slot_node(k_off, key_type, tok);
    Node* assign_v = tc_slot_assign(v_off, getitem, obj, tok);
    if (call->kind == ND_APPEND) {
        call->append_free_old = true;
    }
    Node* assign_r = tc_slot_assign(r_off, call, ret, tok);
    Node* wb = create_node(ND_MCALL);
    wb->tok = tok;
    rewrite_to_setitem(wb, dklass, tc_slot_node(d_off, dict_type, tok),
            tc_slot_node(k_off, key_type, tok), key_type, obj,
            tc_slot_node(v_off, obj, tok));
    if (wb->func) {
        wb->type = wb->func->return_type ? wb->func->return_type : &ty_unknown;
    }
    Node* block = create_node(ND_BLOCK);
    block->tok = tok;
    block->type = ret;
    block->owned_result_block = is_str_type(ret);
    Node* result = tc_slot_node(r_off, ret, tok);
    assign_d->next = assign_k;
    assign_k->next = assign_v;
    assign_v->next = assign_r;
    assign_r->next = wb;
    wb->next = result;
    block->body = assign_d;
    DropVar* drops = NULL;
    if (key_type && (key_type->kind == TY_ARRAY || is_str_type(key_type))) {
        DropVar* dv = calloc(1, sizeof(DropVar));
        dv->offset = k_off;
        dv->type = key_type;
        dv->next = drops;
        drops = dv;
    }
    if (obj->kind == TY_ARRAY || is_str_type(obj)) {
        DropVar* dv = calloc(1, sizeof(DropVar));
        dv->offset = v_off;
        dv->type = obj;
        dv->next = drops;
        drops = dv;
    }
    block->scope_drops = drops;
    Node* saved_next = node->next;
    *node = *block;
    node->next = saved_next;
    return ret;
}

static Type* check_mcall_dict_elem(Node* node, Type* obj, Type* outer_expected) {
    // 要素への append は専用の組み立てへ
    if (node->len == 6 && !memcmp(node->name, "append", 6)
            && obj->kind == TY_ARRAY) {
        reject_unmarked_write(current_fn, node->left_child, node);
        return check_dict_elem_append(node, obj);
    }
    // 要素の len() は read-through へ。引数なしの形
    // だけここで扱い、引数がある形は従来形（check_mcall_checked
    // が引数個数のエラーを出す）に任せる
    if (node->len == 3 && !memcmp(node->name, "len", 3)
            && obj->kind == TY_ARRAY && !node->args
            && !tc_read_fusion_suppress && !dict_read_fusion_disabled()) {
        Node* consumer = create_node(ND_LEN);
        consumer->tok = node->tok;
        consumer->type = &ty_int;
        if (dict_read_fuse_into(node, node->left_child, obj, consumer)) {
            return &ty_int;
        }
    }
    Node* getitem = node->left_child;
    Node* dict_expr = getitem->left_child;
    Node* key_expr = getitem->args;
    Class* dklass = getitem->klass;
    Type* dict_type = dict_expr->type;
    Type* key_type = key_expr->type;
    Token* tok = node->tok;

    int d_off = tc_temp_slot();
    int k_off = tc_temp_slot();
    int v_off = tc_temp_slot();
    int r_off = tc_temp_slot();

    // 辞書式とキー式は退避が唯一の評価になる（部分木を移すだけ）
    Node* assign_d = tc_slot_assign(d_off, dict_expr, dict_type, tok);
    assign_d->no_bind_copy = true;
    Node* assign_k = tc_slot_assign(k_off, bind_copy(key_expr, key_type), key_type, tok);
    // tmp = d[k]: __getitem__ 呼び出しを、退避したスロット読みで
    // 組み直して使い回す。戻り値は作りたての値なので束縛コピーは
    // 要らない
    getitem->left_child = tc_slot_node(d_off, dict_type, tok);
    getitem->args = tc_slot_node(k_off, key_type, tok);
    Node* assign_v = tc_slot_assign(v_off, getitem, obj, tok);
    // 呼び出し本体は複写へ移し、レシーバを tmp のスロット読みにする
    Node* call = create_node(ND_MCALL);
    *call = *node;
    call->next = NULL;
    call->left_child = tc_slot_node(v_off, obj, tok);
    Type* ret = check_mcall_checked(call, obj, outer_expected);
    call->type = ret;
    if (call->kind == ND_MCALL && call->func && call->func->param_borrow[0] != BORROW_RO
            && (obj->kind == TY_ARRAY || obj->kind == TY_CLASS)) {
        reject_unmarked_write(current_fn, dict_expr, node);
    }
    // 空の sum は 0: 要素への sum 呼び出しも同じ形へ
    // 包む。レシーバは一時スロットの読み取り（フレッシュでない）
    // ため、包む側での解放登録は要らない（v_off の解放はこの
    // ブロックの scope_drops が担う）
    if (!comp_fusion_disabled()) {
        Type* wrapped = sum_zero_wrap(call, obj);
        if (wrapped) {
            ret = wrapped;
            call->type = ret;
        }
    }
    if (call->kind == ND_APPEND) {
        // tmp のバッキングは作りたての独立なコピーで、他から参照
        // されない。成長時に古いバッキングを解放してよい（名前付き
        // 変数への append と同じ扱い）。annot は名前のある変数だけを
        // 対象にするため、一時スロットの append はここで直接立てる
        call->append_free_old = true;
    }
    Node* assign_r = tc_slot_assign(r_off, call, ret, tok);
    // 読むだけのメソッドは書き戻さない（キーを登録しない）
    bool writes = call_writes_receiver(call, obj);
    // d[k] = tmp の書き戻し（__setitem__ へ組み替える）
    Node* wb = create_node(ND_MCALL);
    wb->tok = tok;
    rewrite_to_setitem(wb, dklass, tc_slot_node(d_off, dict_type, tok),
            tc_slot_node(k_off, key_type, tok), key_type, obj,
            tc_slot_node(v_off, obj, tok));
    if (wb->func) {
        wb->type = wb->func->return_type ? wb->func->return_type : &ty_unknown;
    }
    // ブロックを組み立て、node 自身を置き換える（文の連鎖は保つ）
    Node* block = create_node(ND_BLOCK);
    block->tok = tok;
    block->type = ret;
    block->owned_result_block = is_str_type(ret);
    Node* result = tc_slot_node(r_off, ret, tok);
    assign_d->next = assign_k;
    assign_k->next = assign_v;
    assign_v->next = assign_r;
    assign_r->next = writes ? wb : result;
    wb->next = result;
    block->body = assign_d;
    DropVar* drops = NULL;
    if (key_type && (key_type->kind == TY_ARRAY || is_str_type(key_type))) {
        DropVar* dv = calloc(1, sizeof(DropVar));
        dv->offset = k_off;
        dv->type = key_type;
        dv->next = drops;
        drops = dv;
    }
    if (obj->kind == TY_ARRAY || is_str_type(obj)) {
        DropVar* dv = calloc(1, sizeof(DropVar));
        dv->offset = v_off;
        dv->type = obj;
        dv->next = drops;
        drops = dv;
    }
    block->scope_drops = drops;
    Node* saved_next = node->next;
    *node = *block;
    node->next = saved_next;
    return ret;
}

// タプルへのメソッド呼び出し。タプルはクラスでは
// ないため、意味のあるダンダーだけをネイティブな式木へ書き換え、
// それ以外は「メソッドが無い」エラーにする。Dict のキー照合や
// Array の sort / __hash__ など、prelude の中からも `__hash__` /
// `__eq__` 等がこの形で呼ばれる
static Type* check_tuple_mcall(Node* node, Type* tt) {
    Node* recv = node->left_child;
    Token* tok = node->tok;
    int nargs = 0;
    for (Node* a = node->args; a; a = a->next) {
        nargs++;
    }
    bool is_cmp = node->len == 6 && (!memcmp(node->name, "__eq__", 6) || !memcmp(node->name, "__ne__", 6)
        || !memcmp(node->name, "__lt__", 6) || !memcmp(node->name, "__le__", 6));
    if ((node->len == 7 && !memcmp(node->name, "__str__", 7)) && nargs == 0) {
        Node* s = tuple_str_expr(recv, tt, tok);
        Node* nxt = node->next;
        *node = *s;
        node->next = nxt;
        return s->type ? s->type : &ty_unknown;
    }
    if ((node->len == 8 && !memcmp(node->name, "__hash__", 8)) && nargs == 0) {
        Node* h = tuple_hash_expr(recv, tt, tok);
        Node* nxt = node->next;
        *node = *h;
        node->next = nxt;
        return &ty_int;
    }
    if (is_cmp && nargs == 1) {
        Type* at = check_node(node->args);
        Node* b = create_node(ND_BINOP);
        b->op.binop = !memcmp(node->name, "__eq__", 6) ? OP_EQ
            : !memcmp(node->name, "__ne__", 6) ? OP_NE
            : !memcmp(node->name, "__lt__", 6) ? OP_LT : OP_LE;
        b->left_child = recv;
        b->right_child = node->args;
        b->tok = tok;
        Type* r = check_tuple_binop(b, tt, at);
        Node* nxt = node->next;
        *node = *b;
        node->next = nxt;
        return r;
    }
    error_node(node, "`%s`型の値にメソッド`%.*s`はありません", type_text(tt), node->len, node->name);
    return &ty_unknown;
}

static Type* check_mcall(Node* node, Type* outer_expected) {
    Type* lowered = NULL;
    if (lower_call(node, &lowered)) {
        return lowered;
    }
    Type* obj = check_node(node->left_child);
    Node* recv = node->left_child;
    // タプルへのメソッド呼び出し
    if (obj->kind == TY_TUPLE) {
        return check_tuple_mcall(node, obj);
    }
    // 一時キー射影で作った読み取りブロックがレシーバ
    // のときは、書き戻しが要るため、通常の __getitem__
    // 呼び出しへ組み直してから従来の判定へ進む
    if (recv->kind == ND_BLOCK && recv->proj_key) {
        Node* undo = dict_proj_undo(recv);
        if (undo) {
            node->left_child = undo;
            recv = undo;
        }
    }
    // 内包表記の集約融合: レシーバが内包表記の
    // 書き換えブロックなら、sum / len / min / max を実体化なしの
    // 蓄積形へ差し替える
    if (!comp_fusion_disabled() && recv->kind == ND_BLOCK && recv->comp_block) {
        Type* fused = comp_fusion_try_mcall(node, recv, obj);
        if (fused) {
            return fused;
        }
    }
    // レシーバが Dict への添え字（__getitem__ 呼び出しへ書き換え
    // 済み）なら、要素へのメソッド呼び出しを一時変数経由にする
    //
    Type* result;
    if (obj->kind != TY_UNKNOWN && recv->kind == ND_MCALL && recv->func
            && recv->len == 11 && !memcmp(recv->name, "__getitem__", 11)
            && is_dict_class(recv->klass)) {
        result = check_mcall_dict_elem(node, obj, outer_expected);
    } else {
        result = check_mcall_checked(node, obj, outer_expected);
    }
    // 空の sum は 0: [int] / [inf] の sum 呼び出しを
    // 空チェック付きの形へ包む
    if (!comp_fusion_disabled()) {
        Type* wrapped = sum_zero_wrap(node, obj);
        if (wrapped) {
            return wrapped;
        }
    }
    return result;
}

// 括弧なしの配列の sum / min / max は `a.sum()` と同じ呼び出しへ
// 直し、内包表記の融合と空の sum の扱いを共有する。要素を書き換え
// ないため、Dict の要素でも書き戻しは要らない
static Type* check_bare_reduction(Node* node, Type* obj, Type* expected) {
    node->kind = ND_MCALL;
    node->args = NULL;
    Node* recv = node->left_child;
    if (!comp_fusion_disabled() && recv->kind == ND_BLOCK && recv->comp_block) {
        Type* fused = comp_fusion_try_mcall(node, recv, obj);
        if (fused) {
            return fused;
        }
    }
    Type* result = check_mcall_checked(node, obj, expected);
    if (!comp_fusion_disabled()) {
        Type* wrapped = sum_zero_wrap(node, obj);
        if (wrapped) {
            return wrapped;
        }
    }
    return result;
}

static Type* check_arraylit(Node* node, Type* expected) {
    Type* elem_expected = expected && expected->kind == TY_ARRAY ? expected->elem : NULL;
    // 期待型が [char] のリテラル: 要素は int の文字
    // コードで、格納は1バイトずつになる。文字列リテラルの糖衣展開
    // （desugar_string）がこの形で [char] を組み立てる
    if (elem_expected && (elem_expected->kind == TY_CHAR || elem_expected->kind == TY_I32 || elem_expected->kind == TY_U8)) {
        for (Node* e = node->body; e; e = e->next) {
            Type* et = check_node(e);
            if (et->kind != TY_UNKNOWN && et->kind != TY_INT) {
                error_node(e, "型`[%s]`の要素は`int`ですが、`%s`が含まれています", type_text(elem_expected), type_text(et));
            }
        }
        return array_type(elem_expected);
    }
    Type* elem = &ty_unknown;
    for (Node* e = node->body; e; e = e->next) {
        expected_type = elem_expected;
        Type* et = check_node(e);
        expected_type = NULL;
        reject_void_value(e, et);
        // 束縛コピー: 要素が配列なら、リテラルと独立な
        // 複製を要素として入れる
        bind_copy_in_place(e, et);
        if (et->kind == TY_UNKNOWN) {
            continue;
        }
        if (elem->kind == TY_UNKNOWN) {
            elem = et;
            continue;
        }
        // int と inf の混在は inf へ広げて統一する
        if (is_inf_type(elem_expected) || is_inf_type(elem) || is_inf_type(et)) {
            if (elem->kind == TY_INT && et->kind == TY_INF) {
                elem = et;
                continue;
            }
            if (is_inf_type(elem) && et->kind == TY_INT) {
                widen_in_place(e);
                continue;
            }
            if (is_inf_type(elem_expected) && et->kind == TY_INT) {
                widen_in_place(e);
                elem = &ty_inf;
                continue;
            }
        }
        if (!type_equals(elem, et)) {
            error_node(e, "配列の要素は`%s`ですが、`%s`が含まれています%s", type_text(elem), type_text(et), defaulted_lambda_suffix_pair(elem, et));
        }
    }
    // 要素型が inf に決まった場合、先行する int 要素も広げる
    if (is_inf_type(elem)) {
        for (Node* e = node->body; e; e = e->next) {
            if (e->type && e->type->kind == TY_INT) {
                widen_in_place(e);
            }
        }
    }
    if (elem->kind == TY_UNKNOWN && elem_expected && tuple_inline_eligible(elem_expected)) return expected;
    return array_type(elem);
}

// タプルリテラル。要素を左から検査し、要素型の並びで
// タプル型を決める。期待型が同じ要素数のタプル型なら、要素ごとに
// 期待型を渡す（ラムダ要素や inf への拡大のため）
static Type* check_tuplelit(Node* node, Type* expected) {
    int n = 0;
    for (Node* e = node->args; e; e = e->next) {
        n++;
    }
    node->array_len = n;
    if (n > SPELL_TUPLE_MAX) {
        error_node(node, "タプルの要素は%d個までですが、%d個が指定されています", SPELL_TUPLE_MAX, n);
    }
    Type* texp = expected && expected->kind == TY_TUPLE && expected->count == n ? expected : NULL;
    Type* elems[SPELL_TUPLE_MAX];
    int i = 0;
    for (Node* e = node->args; e; e = e->next) {
        expected_type = texp ? texp->elems[i] : NULL;
        Type* et = check_node(e);
        expected_type = NULL;
        reject_void_value(e, et);
        if (texp && is_inf_type(texp->elems[i]) && et->kind == TY_INT) {
            widen_in_place(e);
            et = &ty_inf;
        }
        // 束縛コピー: 要素が配列・タプルなら、
        // リテラルと独立な複製を要素として入れる
        bind_copy_in_place(e, et);
        if (i < SPELL_TUPLE_MAX) {
            elems[i] = et;
        }
        i++;
    }
    if (n == 0 || n > SPELL_TUPLE_MAX) {
        node->type = &ty_unknown;
        return &ty_unknown;
    }
    Type* tt = tuple_type(elems, n);
    node->type = tt;
    if (tuple_inline_eligible(tt)) {
        if (current_fn) node->temp_offset = alloc_tuple_temp(tt);
    }
    return tt;
}

// Dict リテラル。キー型と値型は、期待型が Dict 型なら
// そこから、無ければ最初の組から決める（混在はコンパイルエラー、
// 重複キーは後勝ち）。Dict の構築には値のゼロ値ファクトリが要る
// ため、合成できない値型では明示構築へ誘導する。検査が済んだら、
// ノード自体を「一時スロットへ構築を退避し、組ごとに代入してから
// 読み戻す」ND_BLOCK へ書き換える（内包表記のブロックと同じ流儀）
static Type* check_dictlit(Node* node, Type* expected) {
    Type* kt = NULL;
    Type* vt = NULL;
    if (expected && expected->kind == TY_CLASS && expected->klass
            && expected->targ_count == 2) {
        if (class_has_lang(expected->klass, "dict")) {
            kt = expected->targs[0];
            vt = expected->targs[1];
        }
    }
    if (node->array_len == 0 && !kt) {
        error_node(node, "空の Dict リテラル`{}`は、型注釈や代入先の型から要素型が決まる場所でだけ使えます");
        node->type = &ty_unknown;
        return &ty_unknown;
    }
    Type* ktype = kt;
    Type* vtype = vt;
    for (Node* a = node->args; a; a = a->next->next) {
        Node* k = a;
        Node* v = a->next;
        expected_type = ktype;
        Type* t1 = check_node(k);
        expected_type = NULL;
        reject_void_value(k, t1);
        if (kt && is_inf_type(kt) && t1->kind == TY_INT) {
            widen_in_place(k);
            t1 = &ty_inf;
        }
        expected_type = vtype;
        Type* t2 = check_node(v);
        expected_type = NULL;
        reject_void_value(v, t2);
        if (vt && is_inf_type(vt) && t2->kind == TY_INT) {
            widen_in_place(v);
            t2 = &ty_inf;
        }
        if (!ktype) {
            ktype = t1;
        } else if (t1->kind != TY_UNKNOWN && !type_equals(ktype, t1)) {
            error_node(k, "Dict のキーは全て`%s`型ですが、`%s`が含まれています%s", type_text(ktype), type_text(t1), defaulted_lambda_suffix_pair(ktype, t1));
        }
        if (!vtype) {
            vtype = t2;
        } else if (t2->kind != TY_UNKNOWN && !type_equals(vtype, t2)) {
            error_node(v, "Dict の値は全て`%s`型ですが、`%s`が含まれています%s", type_text(vtype), type_text(t2), defaulted_lambda_suffix_pair(vtype, t2));
        }
    }
    if (!ktype || !vtype || ktype->kind == TY_UNKNOWN || vtype->kind == TY_UNKNOWN) {
        node->type = &ty_unknown;
        return &ty_unknown;
    }
    Node* factory = make_zero_value_factory(node, vtype);
    if (!factory) {
        error_node(node, "値型`%s`のゼロ値は自動で作れないため、Dict リテラルは使えません。`Dict<%s, %s>(ファクトリ)`の形で構築してください", type_text(vtype), type_text(ktype), type_text(vtype));
        node->type = &ty_unknown;
        return &ty_unknown;
    }
    Node* ctor = create_node(ND_FUNCALL);
    ctor->name = "Dict";
    ctor->len = 4;
    ctor->tok = node->tok;
    ctor->ctor_targs[0] = ktype;
    ctor->ctor_targs[1] = vtype;
    ctor->ctor_targ_count = 2;
    ctor->args = factory;
    Type* dtype = check_node(ctor);
    if (!dtype || dtype->kind == TY_UNKNOWN) {
        node->type = &ty_unknown;
        return &ty_unknown;
    }
    int off = tc_temp_slot();
    Node head;
    head.next = NULL;
    Node* cur = &head;
    cur->next = tc_slot_assign(off, ctor, dtype, node->tok);
    cur = cur->next;
    for (Node* a = node->args; a;) {
        Node* k = a;
        Node* v = a->next;
        a = v->next;
        k->next = NULL;
        v->next = NULL;
        Node* idx = create_node(ND_INDEX);
        idx->left_child = tc_slot_node(off, dtype, node->tok);
        idx->right_child = k;
        idx->tok = node->tok;
        Node* asg = create_node(ND_ASSIGN);
        asg->left_child = idx;
        asg->right_child = v;
        asg->tok = node->tok;
        check_node(asg);
        cur->next = asg;
        cur = asg;
    }
    cur->next = tc_slot_node(off, dtype, node->tok);
    Node* nxt = node->next;
    memset(node, 0, sizeof(Node));
    node->kind = ND_BLOCK;
    node->body = head.next;
    node->type = dtype;
    node->tok = head.next ? head.next->tok : NULL;
    node->next = nxt;
    return dtype;
}

// Pos<N> かどうかと、その次元を返す（Pos でなければ 0）
int pos_dim(Type* type) {
    if (type->kind != TY_CLASS || type->targ_count != 1 || type->targs[0]->kind != TY_NUM) {
        return 0;
    }
    Class* o = type->klass->origin ? type->klass->origin : type->klass;
    return o->len == 3 && !memcmp(o->name, "Pos", 3) ? (int)type->targs[0]->val : 0;
}

// ---- 安全添え字と、Pos 添字の末尾 str の段で使う道具 ----

bool is_str_type(Type* t) {
    if (!t || t->kind != TY_CLASS || !t->klass) {
        return false;
    }
    Class* o = t->klass->origin ? t->klass->origin : t->klass;
    return o->len == 3 && !memcmp(o->name, "str", 3);
}

// 要素の格納形式から、要素を値として読んだときの型。
// [char] の要素は char のままでは値にならず、int の文字コードになる
Type* elem_value_type(Type* elem) {
    return elem && (elem->kind == TY_CHAR || elem->kind == TY_I32 || elem->kind == TY_U8) ? &ty_int : elem;
}

// 1段アクセスした後の要素の型。配列は要素型、str は `__getitem__`
// の戻り型。str の段は通常の `s[i]` と全く同じ扱いで、戻り型は
// prelude の定義に従うだけ（ここで int 前提の特別扱いはしない）
static Type* stage_elem_type(Type* cont_type) {
    if (cont_type->kind == TY_ARRAY) {
        return elem_value_type(cont_type->elem);
    }
    Function* fn = find_callable_arity(class_of(cont_type), "__getitem__", 11, 2);
    return fn ? fn->return_type : &ty_unknown;
}

// 一時スロットを読むノード。型はスロット型表にも記録しておく
static Node* safe_slot(Node* at, int offset, Type* type) {
    Node* slot = create_node(ND_LVAR);
    slot->offset = offset;
    slot->tok = at->tok;
    slot->type = type;
    tc_set_slot_type(layout_frame_slot_index(offset), type);
    return slot;
}

static Node* safe_assign(Node* at, Node* slot, Node* value, Type* type) {
    Node* a = create_node(ND_ASSIGN);
    a->proof_safe_capture = true;
    a->tok = at->tok;
    a->left_child = slot;
    a->right_child = value;
    a->type = type;
    return a;
}

static Node* safe_binop(Node* at, BinOp op, Node* l, Node* r) {
    Node* b = create_node(ND_BINOP);
    b->op.binop = op;
    b->tok = at->tok;
    b->left_child = l;
    b->right_child = r;
    b->type = bool_type();
    return b;
}

static Node* safe_num(Node* at, long val) {
    Node* n = create_number_node(val);
    n->tok = at->tok;
    n->type = &ty_int;
    return n;
}

// コンテナ式の長さを読むノード。配列は ND_LEN、str は len() 呼び出し
static Node* safe_len(Node* at, Node* cont, Type* cont_type) {
    if (is_str_type(cont_type)) {
        Class* klass = class_of(cont_type);
        Function* fn = find_callable_arity(klass, "len", 3, 1);
        Node* call = make_mcall(cont, klass, fn, "len", 3);
        call->tok = at->tok;
        call->type = &ty_int;
        return call;
    }
    Node* n = create_node(ND_LEN);
    n->tok = at->tok;
    n->left_child = cont;
    n->type = &ty_int;
    return n;
}

// スロットに退避したコンテナと添え字から、1段分の要素アクセスを作る。
// 配列は通常の添え字、str は通常の `s[i]` と同じ __getitem__ 呼び出し
// （戻り型は prelude の定義どおり）
static Node* safe_elem(Node* at, Node* cont, Type* cont_type, Node* idx) {
    if (is_str_type(cont_type)) {
        Class* klass = class_of(cont_type);
        Function* fn = find_callable_arity(klass, "__getitem__", 11, 2);
        Node* call = make_mcall(cont, klass, fn, "__getitem__", 11);
        call->tok = at->tok;
        call->args = idx;
        call->type = fn ? fn->return_type : &ty_unknown;
        return call;
    }
    Node* n = create_node(ND_INDEX);
    n->tok = at->tok;
    n->left_child = cont;
    n->right_child = idx;
    // 安全添え字の値アクセス: guard が 0 <= idx < len を保証して
    // いるときだけ評価されるため、範囲確認は混ぜない
    n->idx_trusted = true;
    n->type = cont_type->kind == TY_ARRAY ? cont_type->elem : &ty_unknown;
    return n;
}

// Pos の d 番目の成分を取り出すノード（レシーバは呼び出し側で用意する）
static Node* safe_pos_comp(Node* at, Node* recv, Type* pos_type, int d) {
    Class* klass = class_of(pos_type);
    Function* fn = find_callable_arity(klass, "__getitem__", 11, 2);
    Node* call = make_mcall(recv, klass, fn, "__getitem__", 11);
    call->tok = at->tok;
    call->args = safe_num(at, d);
    call->type = &ty_int;
    return call;
}

// 安全添え字（ND_SAFEIDX）を検査し、部品に分解する:
// - guard: 全段の範囲チェック。対象・各添え字・中間値は、パース時に
//   確保された一時スロット（node->offset から連続）へ、&& の短絡を
//   使って浅い段から順に1回だけ評価・退避する代入を含む
// - value: guard が真のときにだけ評価してよい要素アクセス。
//   スロット読みだけで組み立てる
// 対象の型が分からない場合は、範囲チェックを組み立てられないため
// 位置つきエラーにする（通常の添え字の連鎖
// として緩く通すと範囲外読みが静かに起きる）。戻り値は要素の型
static Type* build_safe_parts(Node* node, Node** guard_out, Node** value_out) {
    *guard_out = NULL;
    *value_out = NULL;
    Type* lt = check_node(node->left_child);
    int nb = 0;
    for (Node* a = node->args; a; a = a->next) {
        nb++;
    }
    Node** idx_nodes = malloc(sizeof(Node*) * (nb ? nb : 1));
    Type** idx_types = malloc(sizeof(Type*) * (nb ? nb : 1));
    int bi = 0;
    for (Node* a = node->args; a; a = a->next, bi++) {
        idx_nodes[bi] = a;
        idx_types[bi] = check_node(a);
    }
    if (lt->kind == TY_UNKNOWN) {
        // 型が分からなければ長さが分からず、範囲チェックを組み立て
        // られない。型不明のメソッドと同じく、型注釈で型を
        // 明示するよう案内する位置つきエラーにする
        error_node(node, "型が分からない値に安全添え字は使えません（型注釈で型を明示してください）");
        *value_out = safe_num(node, 0);
        free(idx_nodes);
        free(idx_types);
        return &ty_unknown;
    }
    // 段の計画: コンテナの型と添え字式の列を作る。Pos 添え字は
    // 成分の数だけ段に展開する
    int max_stages = nb * 3;
    Type** stage_cont = malloc(sizeof(Type*) * max_stages);
    Node** stage_index = malloc(sizeof(Node*) * max_stages);
    int ns = 0;
    Type* cont = lt;
    int base = node->offset;
    for (int b = 0; b < nb; b++) {
        Node* idx = idx_nodes[b];
        Type* it = idx_types[b];
        if (cont->kind == TY_ARRAY && pos_dim(it) > 0) {
            int dim = pos_dim(it);
            // 深さは配列の入れ子の段数。末尾の str はもう1段と数える
            int depth = 0;
            Type* t = cont;
            while (t->kind == TY_ARRAY) {
                depth++;
                t = t->elem;
            }
            if (is_str_type(t)) {
                depth++;
            }
            if (depth != dim) {
                error_node(node, "座標`%s`は%d次元ですが、配列の入れ子は%d段です", type_text(it), dim, depth);
                *value_out = safe_num(node, 0);
                return &ty_unknown;
            }
            int pos_off = layout_frame_offset_after(base, 1 + 9 * nb + b);
            for (int d = 0; d < dim; d++) {
                Node* recv;
                if (d == 0) {
                    recv = safe_assign(node, safe_slot(node, pos_off, it), idx, it);
                } else {
                    recv = safe_slot(node, pos_off, it);
                }
                stage_cont[ns] = cont;
                stage_index[ns] = safe_pos_comp(node, recv, it, d);
                ns++;
                cont = stage_elem_type(cont);
            }
        } else {
            if (cont->kind != TY_ARRAY && !is_str_type(cont)) {
                if (cont->kind == TY_CLASS) {
                    error_node(node, "安全添え字は配列と文字列にだけ使えます（`%s`型には使えません）", type_text(cont));
                } else {
                    error_node(node, "`%s`型の値に安全添え字は使えません", type_text(cont));
                }
                *value_out = safe_num(node, 0);
                return &ty_unknown;
            }
            if (it->kind != TY_UNKNOWN && it->kind != TY_INT) {
                error_node(idx, "添え字には`int`が必要ですが、`%s`が指定されています", type_text(it));
                *value_out = safe_num(node, 0);
                return &ty_unknown;
            }
            stage_cont[ns] = cont;
            stage_index[ns] = idx;
            ns++;
            cont = stage_elem_type(cont);
        }
    }
    Type* elem_type = cont;
    // guard と value の組み立て。スロットの割り当て（base からの
    // スロット番号）: 0 = 対象（C0）、段 k（0始まり）ごとに
    // 1+3k = 長さ、2+3k = 添え字、3+3k = 次のコンテナ（C{k+1}）
    Node* guard = NULL;
    Node* prev_access = NULL;
    for (int k = 0; k < ns; k++) {
        Type* ct = stage_cont[k];
        int cont_off = layout_frame_offset_after(base, k == 0 ? 0 : 3 * k);
        int len_off = layout_frame_offset_after(base, 1 + 3 * k);
        int idx_off = layout_frame_offset_after(base, 2 + 3 * k);
        Node* cont_expr;
        if (k == 0) {
            cont_expr = safe_assign(node, safe_slot(node, cont_off, ct), node->left_child, ct);
        } else {
            cont_expr = safe_assign(node, safe_slot(node, cont_off, ct), prev_access, ct);
        }
        Node* len_assign = safe_assign(node, safe_slot(node, len_off, &ty_int),
                                       safe_len(node, cont_expr, ct), &ty_int);
        Node* a = safe_binop(node, OP_LE, safe_num(node, 0), len_assign);
        Node* idx_assign = safe_assign(node, safe_slot(node, idx_off, &ty_int), stage_index[k], &ty_int);
        Node* bnode = safe_binop(node, OP_LE, safe_num(node, 0), idx_assign);
        Node* c = safe_binop(node, OP_LT, safe_slot(node, idx_off, &ty_int),
                             safe_slot(node, len_off, &ty_int));
        Node* conj = safe_binop(node, OP_AND, safe_binop(node, OP_AND, a, bnode), c);
        guard = guard ? safe_binop(node, OP_AND, guard, conj) : conj;
        Node* access = safe_elem(node, safe_slot(node, cont_off, ct), ct,
                                 safe_slot(node, idx_off, &ty_int));
        if (k == ns - 1) {
            *value_out = access;
        } else {
            prev_access = access;
        }
    }
    *guard_out = guard;
    free(idx_nodes);
    free(idx_types);
    free(stage_cont);
    free(stage_index);
    return elem_type;
}

// Pos 添字の糖衣: 配列への `a[p]`（p は Pos2 / Pos3）を
// `a[p[0]][p[1]]`（Pos3 は3段）へ書き換える。深さは Pos の次元で
// 決め、配列の入れ子の深さと一致しなければエラーにする。p は一度
// だけ評価するため、パース時に確保された一時置き場（node->offset）
// へ退避する代入を、最初の要素取り出しのレシーバとして埋め込む
// （代入式の値が p 自身になる）。添字の p 自体は検査済みなので、
// 書き換え後のノードは再検査せず、手で型を確定させる
// （check_chain と同じ方針）
static Type* check_pos_index(Node* node, Type* lt, Type* it) {
    int dim = pos_dim(it);
    int depth = 0;
    Type* elem = lt;
    while (elem->kind == TY_ARRAY) {
        depth++;
        elem = elem->elem;
    }
    // 末尾の str はもう1段と数える: [str] への Pos2 は
    // 「行を取り、行の中の文字を取る」2段として扱う
    if (is_str_type(elem)) {
        depth++;
    }
    if (depth != dim) {
        error_node(node, "座標`%s`は%d次元ですが、配列の入れ子は%d段です", type_text(it), dim, depth);
        return &ty_unknown;
    }
    if (node->offset == 0) {
        // パースで一時置き場を確保していない添字（コンパイラ内部で
        // 合成されたノード）は対象外。通常の利用者の添字は全て
        // primary の後置解析で確保される
        error_node(node, "座標`%s`での添え字はここでは使えません", type_text(it));
        return &ty_unknown;
    }
    Class* pklass = class_of(it);
    Function* getitem = find_callable_arity(pklass, "__getitem__", 11, 2);
    if (!getitem) {
        error_node(node, "クラス`%.*s`に`__getitem__`は定義されていません", pklass->len, pklass->name);
        return &ty_unknown;
    }
    // 一時置き場の型を記録し、退避代入（左辺スロット＋検査済みの p）を組む
    tc_set_slot_type(layout_frame_slot_index(node->offset), it);
    Node* slot = create_node(ND_LVAR);
    slot->offset = node->offset;
    slot->tok = node->tok;
    slot->type = it;
    Node* assign = create_node(ND_ASSIGN);
    assign->tok = node->tok;
    assign->left_child = slot;
    assign->right_child = node->right_child;
    assign->type = it;
    Node* cur = node->left_child;
    Type* cur_elem = lt;
    for (int i = 0; i < dim; i++) {
        // p[i] の取り出し。最初の段は退避代入をレシーバにする
        Node* recv;
        if (i == 0) {
            recv = assign;
        } else {
            recv = create_node(ND_LVAR);
            recv->offset = node->offset;
            recv->tok = node->tok;
            recv->type = it;
        }
        Node* idx = create_node(ND_INDEX);
        idx->tok = node->tok;
        idx->left_child = recv;
        idx->right_child = create_number_node(i);
        rewrite_to_mcall(idx, it, &ty_int, "__getitem__", 11, getitem);
        idx->type = &ty_int;
        Node* step = create_node(ND_INDEX);
        step->tok = node->tok;
        step->left_child = cur;
        step->right_child = idx;
        if (is_str_type(cur_elem)) {
            // 文字列への段: 通常の `s[i]` と同じ
            // __getitem__ 呼び出しにする。cur_elem は要素ではなく
            // str そのものなので、その戻り型が次の要素型になる
            Class* sklass = class_of(cur_elem);
            Function* sgetitem = find_callable_arity(sklass, "__getitem__", 11, 2);
            if (!sgetitem) {
                error_node(node, "クラス`%.*s`に`__getitem__`は定義されていません", sklass->len, sklass->name);
                return &ty_unknown;
            }
            cur_elem = rewrite_to_mcall(step, cur_elem, &ty_int, "__getitem__", 11, sgetitem);
            cur = step;
            cur->type = cur_elem;
        } else {
            cur = step;
            cur_elem = cur_elem->elem;
            cur->type = cur_elem;
        }
    }
    // 最後の段が [char] の要素なら、値は int の文字コード
    cur_elem = elem_value_type(cur_elem);
    Node* nxt = node->next;
    *node = *cur;
    node->next = nxt;
    node->type = cur_elem;
    return cur_elem;
}

// 添え字の対象の長さがコンパイル時に分かる形かどうか。
// 配列リテラル（ND_ARRAY の array_len）と、個数が定数の
// [fill; n]（ND_NEWARRAY）が対象
// 添え字の定数チェック: 添え字が定数で、対象の長さも
// コンパイル時に分かる場合、許可範囲（-len..len-1）の外なら
// 位置つきエラーにする。範囲内なら、配列については添え字を
// 正規化済みの非負定数へ書き換え、実行時の確認を省く印を付ける
// （str は __getitem__ 呼び出しへ書き換わるため、エラーの判定
// だけを行い、実行時の確認は prelude 側の添え字が担う）
static void check_index_const(Node* node, Type* lt, Function* method) {
    long ci;
    if (!const_int_value(node->right_child, &ci)) {
        return;
    }
    long len;
    bool known = false;
    if (lt->kind == TY_ARRAY) {
        known = const_index_len(node->left_child, &len);
    } else if (is_str_type(lt) && node->left_child->lit_id > 0) {
        // 文字列リテラル: 共有レジストリから長さを引く
        char* bytes;
        int slen;
        str_lit_get(node->left_child->lit_id, &bytes, &slen);
        len = slen;
        known = true;
    }
    if (!known) {
        return;
    }
    if (index_outside(ci, len)) {
        if (error_capture_enabled()) {
            if (lt->kind == TY_ARRAY || (method && method->from_prelude)) {
                warn_index(node, node->right_child, ci, len, NULL);
            }
            return;
        }
        if (len == 0) {
            error_node(node->right_child, "長さ0の対象に添え字`%ld`は使えません", ci);
        } else {
            error_node(node->right_child, "添え字`%ld`は長さ%ldの範囲外です（使えるのは%ldから%ldまでです）", ci, len, -len, len - 1);
        }
        return;
    }
    if (lt->kind == TY_ARRAY) {
        long norm = ci < 0 ? ci + len : ci;
        Node* num = create_number_node(norm);
        num->tok = node->right_child->tok;
        num->type = &ty_int;
        node->right_child = num;
        node->idx_trusted = true;
    }
}

// クラスの添え字に直接書いた `in` は、キーの型に従って読む
static void check_index_input(Node* index, Type* base) {
    if (index->kind != ND_INPUT || base->kind != TY_CLASS) {
        return;
    }
    Class* klass = class_of(base);
    Type* key = NULL;
    int found = 0;
    for (Function* fn = fn_index_bucket("__getitem__", 11); fn; fn = fn->name_next) {
        if (fn->klass == klass && fn->len == 11 && !memcmp(fn->name, "__getitem__", 11)
                && fn->nparams == 2) {
            key = fn->param_types[1];
            found++;
        }
    }
    expected_type = found == 1 ? key : NULL;
    check_node(index);
    expected_type = NULL;
}

static Type* check_index(Node* node) {
    Type* lt = check_node(node->left_child);
    check_index_input(node->right_child, lt);
    Type* it = check_node(node->right_child);
    it = widen_inf_key(lt, node->right_child, it);
    if (node->constraint_index) {
        if (lt->kind != TY_ARRAY || lt->elem->kind != TY_INT) {
            error_node(node, "制約の添字付き項には整数配列が必要です");
        }
        if (it->kind != TY_INT) {
            error_node(node->right_child, "制約の添字には整数が必要です");
        }
        return &ty_int;
    }
    if (lt->kind == TY_TUPLE) {
        // タプルの添え字: 定数だけが使え、要素型で
        // 型付く。範囲外はコンパイルエラー、動的な添え字は分解か
        // 定数添え字へ誘導する。読みは ND_TINDEX へ作り替える
        if (it->kind != TY_INT && it->kind != TY_UNKNOWN) {
            error_node(node, "タプルの添え字は`int`の定数でなければなりません");
            return &ty_unknown;
        }
        long iv;
        if (!const_int_value(node->right_child, &iv)) {
            if (it->kind == TY_INT) {
                error_node(node, "タプルの添え字には定数だけが使えます。要素を個別に取り出すには分解（`a, b = t`）を使ってください");
            }
            return &ty_unknown;
        }
        long idx = iv < 0 ? iv + lt->count : iv;
        if (idx < 0 || idx >= lt->count) {
            error_node(node, "`%s`型のタプルに要素番号%ldはありません（要素は%d個です）", type_text(lt), iv, lt->count);
            return &ty_unknown;
        }
        Node* num = create_node(ND_NUM);
        num->val = idx;
        num->type = &ty_int;
        num->tok = node->right_child->tok;
        node->right_child = num;
        node->val = idx;
        node->kind = ND_TINDEX;
        node->type = lt->elems[idx];
        return lt->elems[idx];
    }
    if (lt->kind == TY_ARRAY && pos_dim(it) > 0) {
        return check_pos_index(node, lt, it);
    }
    if (it->kind == TY_INT && (lt->kind == TY_ARRAY || !error_capture_enabled())) {
        check_index_const(node, lt, NULL);
    }
    if (lt->kind == TY_CLASS) {
        // Dict への一時キー射影: キーがその場で作られる
        // 新鮮な構築なら、実体化を探査だけに置き換える。適用でき
        // なければ通常の __getitem__ 書き換えを続ける
        if (is_dict_class(class_of(lt))) {
            if (strcmp(dict_get_name(lt), "__getitem__")) {
                reject_unmarked_write(current_fn, node->left_child, node);
            }
            Type* proj = try_check_dict_getitem_proj(node, lt);
            if (proj) {
                return proj;
            }
        } else if (is_ordered_map_class(class_of(lt)) && strcmp(dict_get_name(lt), "__getitem__")) {
            reject_unmarked_write(current_fn, node->left_child, node);
        }
        Type* margs[1] = { it };
        bool merr = false;
        const char* get_name = is_dict_class(class_of(lt)) || is_ordered_map_class(class_of(lt))
            ? dict_get_name(lt) : "__getitem__";
        int get_len = (int)strlen(get_name);
        Function* method = resolve_method_soft(node, class_of(lt), (char*)get_name, get_len, margs, 1, &merr);
        if (merr) {
            return &ty_unknown;
        }
        if (!method) {
            error_node(node, "`%s`型の値に添え字は使えません", type_text(lt));
            return &ty_unknown;
        }
        if (error_capture_enabled() && is_str_type(lt) && it->kind == TY_INT) {
            check_index_const(node, lt, method);
        }
        return rewrite_to_mcall(node, lt, it, (char*)get_name, get_len, method);
    }
    if (lt->kind != TY_UNKNOWN && lt->kind != TY_ARRAY) {
        error_node(node, "`%s`型の値に添え字は使えません", type_text(lt));
    }
    if (it->kind != TY_UNKNOWN && it->kind != TY_INT) {
        error_node(node->right_child, "添え字には`int`が必要ですが、`%s`が指定されています", type_text(it));
    }
    // Dict getitem の read-through: 基底が Dict の
    // __getitem__ で、要素型が配列・タプルでなく、添え字式が干渉フリー
    // （複合代入の融合の quiet ゲートと同じ判定。スナップショットが
    // 取られる従来形と観測が一致する範囲）のときだけ、格納実体
    // から要素を直接読む形へ融合する。添え字式に呼び出し等の
    // 干渉があると、探査の後に添え字が評価される融合形では
    // Dict が書き換わり得て従来のスナップショット意味論と
    // ずれるため、従来形へ落とす
    if (lt->kind == TY_ARRAY && it->kind == TY_INT
            && !tc_read_fusion_suppress && !dict_read_fusion_disabled()
            && dict_read_getitem_base(node)) {
        Type* elem = elem_value_type(lt->elem);
        if (elem->kind != TY_ARRAY && elem->kind != TY_TUPLE && elem->kind != TY_UNKNOWN
                && dict_append_arg_quiet(node->right_child,
                        dict_opassign_root(node->left_child->left_child))) {
            Node* consumer = create_node(ND_INDEX);
            *consumer = *node;
            consumer->next = NULL;
            consumer->type = elem;
            // 範囲チェックは格納実体の現在の長さに対して実行時に
            // 行う（コンパイル時に確定した長さへの信頼は持ち込まない）
            consumer->idx_trusted = false;
            if (dict_read_fuse_into(node, node->left_child, lt, consumer)) {
                return elem;
            }
        }
    }
    return lt->kind == TY_ARRAY ? elem_value_type(lt->elem) : &ty_unknown;
}

// ---- スライス ----

// 型つきの二項演算ノード（safe_binop は bool 固定なので、算術用に
// こちらを使う）。合成ノードは再検査されないため、型は手で付ける
static Node* slice_op(Node* at, BinOp op, Node* l, Node* r, Type* type) {
    Node* b = create_node(ND_BINOP);
    b->op.binop = op;
    b->tok = at->tok;
    b->left_child = l;
    b->right_child = r;
    b->type = type;
    return b;
}

// 対象スロットの長さを読むノード（safe_len と同じ。対象は退避済み
// スロットを読む形で渡す）
static Node* slice_len(Node* node, int base, Type* lt) {
    return safe_len(node, safe_slot(node, base, lt), lt);
}

// 境界1つ分の正規化式を組む。off はその境界の一時スロット、raw は
// 退避前の境界式（呼び出し側で省略時の値に置き換えて渡す）。
// 正規化は Python 式: 負数は末尾から数え（長さを足す）、[0, 長さ]
// に丸める。戻り値の式は「評価すると正規化された境界になり、
// スロットにも同じ値が残る」代入式で、各段の代入を次の段の左端に
// 埋め込むことで評価順を保証する（比較は 0/1 として算術に使う）
static Node* slice_norm(Node* node, int base, Type* lt, Node* raw, int off) {
    Node* v = safe_assign(node, safe_slot(node, off, &ty_int), raw, &ty_int);
    // v = v + (v < 0) * 長さ
    Node* c1 = safe_binop(node, OP_LT, safe_slot(node, off, &ty_int), safe_num(node, 0));
    v = safe_assign(node, safe_slot(node, off, &ty_int),
                    slice_op(node, OP_ADD, v,
                             slice_op(node, OP_MUL, c1, slice_len(node, base, lt), &ty_int),
                             &ty_int),
                    &ty_int);
    // v = v * (1 - (v < 0)): まだ負なら 0 に丸める
    Node* c2 = safe_binop(node, OP_LT, safe_slot(node, off, &ty_int), safe_num(node, 0));
    v = safe_assign(node, safe_slot(node, off, &ty_int),
                    slice_op(node, OP_MUL, v,
                             slice_op(node, OP_SUB, safe_num(node, 1), c2, &ty_int),
                             &ty_int),
                    &ty_int);
    // v = v + (長さ < v) * (長さ - v): 長さを超えたら長さに丸める
    Node* c3 = safe_binop(node, OP_LT, slice_len(node, base, lt), safe_slot(node, off, &ty_int));
    Node* diff = slice_op(node, OP_SUB, slice_len(node, base, lt), safe_slot(node, off, &ty_int), &ty_int);
    v = safe_assign(node, safe_slot(node, off, &ty_int),
                    slice_op(node, OP_ADD, v,
                             slice_op(node, OP_MUL, c3, diff, &ty_int),
                             &ty_int),
                    &ty_int);
    return v;
}

// スライス `対象[lo:hi]` を、境界を正規化して prelude の
// `__slice__(lo, hi)` を呼ぶ形へ書き換える。対象は1回だけ評価して
// 一時スロットへ退避する。__slice__ は正規化済みの境界
// （0 <= lo <= hi <= 長さ）だけを受け取る
static Type* check_slice(Node* node, Type* expected) {
    Type* lt = check_node(node->left_child);
    if (!lt) {
        lt = &ty_unknown;
    }
    Type* lot = node->right_child ? check_node(node->right_child) : NULL;
    Type* hit = node->args ? check_node(node->args) : NULL;
    if (lot && lot->kind != TY_UNKNOWN && lot->kind != TY_INT) {
        error_node(node->right_child, "スライスの境界には`int`が必要ですが、`%s`が指定されています", type_text(lot));
    }
    if (hit && hit->kind != TY_UNKNOWN && hit->kind != TY_INT) {
        error_node(node->args, "スライスの境界には`int`が必要ですが、`%s`が指定されています", type_text(hit));
    }
    if (lt->kind == TY_UNKNOWN && expected
            && (expected->kind == TY_ARRAY || is_str_type(expected))) {
        // 対象の型が分からなくても、期待型が配列か str ならそれを採る
        lt = expected;
    }
    if (lt->kind != TY_ARRAY && !is_str_type(lt)) {
        if (lt->kind == TY_UNKNOWN) {
            error_node(node, "スライスの対象の型が分かりません（型注釈で型を明示してください）");
        } else {
            error_node(node, "スライスは配列と文字列にだけ使えます（`%s`型には使えません）", type_text(lt));
        }
        return &ty_unknown;
    }
    if (node->offset == 0) {
        // パースで一時置き場を確保していないスライス（コンパイラ
        // 内部で合成されたノード）は対象外。通常の利用者のスライス
        // は全て primary の後置解析で確保される
        error_node(node, "スライスはここでは使えません");
        return &ty_unknown;
    }
    Class* klass = class_of(lt);
    Type* margs[2] = { &ty_int, &ty_int };
    bool merr = false;
    Function* fn = klass ? resolve_method_soft(node, klass, "__slice__", 9, margs, 2, &merr) : NULL;
    if (merr) {
        return &ty_unknown;
    }
    if (!fn) {
        error_node(node, "クラス`%.*s`に`__slice__`は定義されていません", klass->len, klass->name);
        return &ty_unknown;
    }
    if (fn->nparams != 3) {
        error_node(node, "クラス`%.*s`のメソッド`__slice__`の引数は2個ですが、%d個が定義されています", klass->len, klass->name, fn->nparams - 1);
    }
    if (fn->param_types[1] && !type_equals(fn->param_types[1], &ty_int)) {
        error_node(node, "クラス`%.*s`のメソッド`__slice__`の引数には`int`が必要ですが、`%s`が定義されています", klass->len, klass->name, type_text(fn->param_types[1]));
    }
    if (fn->param_types[2] && !type_equals(fn->param_types[2], &ty_int)) {
        error_node(node, "クラス`%.*s`のメソッド`__slice__`の引数には`int`が必要ですが、`%s`が定義されています", klass->len, klass->name, type_text(fn->param_types[2]));
    }
    int base = node->offset;
    int lo_off = layout_frame_offset_after(base, 1);
    int hi_off = layout_frame_offset_after(base, 2);
    // レシーバは対象の退避代入（値が対象自身になる）。引数より先に
    // 評価されるため、対象は1回だけ評価される
    Node* recv = safe_assign(node, safe_slot(node, base, lt), node->left_child, lt);
    // 省略した端は、下限が 0、上限が長さ
    Node* lo_raw = node->right_child ? node->right_child : safe_num(node, 0);
    Node* hi_raw = node->args ? node->args : slice_len(node, base, lt);
    Node* lo_arg = slice_norm(node, base, lt, lo_raw, lo_off);
    Node* hi_arg = slice_norm(node, base, lt, hi_raw, hi_off);
    // 上限が下限未満なら上限を下限に合わせる（空のスライス）。
    // 引数は左から評価されるため、この時点で下限スロットは
    // 正規化済み
    Node* c4 = safe_binop(node, OP_LT, safe_slot(node, hi_off, &ty_int), safe_slot(node, lo_off, &ty_int));
    Node* d4 = slice_op(node, OP_SUB, safe_slot(node, lo_off, &ty_int), safe_slot(node, hi_off, &ty_int), &ty_int);
    hi_arg = safe_assign(node, safe_slot(node, hi_off, &ty_int),
                         slice_op(node, OP_ADD, hi_arg,
                                  slice_op(node, OP_MUL, c4, d4, &ty_int),
                                  &ty_int),
                         &ty_int);
    Node* call = make_mcall(recv, klass, fn, "__slice__", 9);
    // 正規化済みの標準 [int] / str スライスだけを一括コピーへ送る。
    if (fn->from_prelude && fn->klass == klass) {
        if (lt->kind == TY_ARRAY && lt->elem->kind == TY_INT && klass->origin) {
            call->builtin = BUILTIN_INT_ARRAY_SLICE;
        } else if (is_str_type(lt)) {
            call->builtin = BUILTIN_STR_SLICE;
        }
    }
    long prefix;
    if (lt->kind == TY_ARRAY && fn->from_prelude && fn->klass == klass
            && !node->right_child && node->args
            && const_int_value(node->args, &prefix) && prefix > 0) {
        call->slice_prefix = prefix;
    }
    call->tok = node->tok;
    call->args = lo_arg;
    lo_arg->next = hi_arg;
    hi_arg->next = NULL;
    Type* rt = fn->return_type ? fn->return_type : lt;
    call->type = rt;
    Node* nxt = node->next;
    *node = *call;
    node->next = nxt;
    node->type = rt;
    return rt;
}

// `__at__` の return。self の中の場所だけを返せる
static Type* check_place_return(Node* node) {
    Node* place = node->left_child;
    Node* root = place;
    while (root && (root->kind == ND_INDEX || (root->kind == ND_MEMBER && !root->func))) {
        root = root->left_child;
    }
    if (place == root || !root || root->kind != ND_LVAR || root->offset != layout_param_offset(0)) {
        error_node(node, "`__at__`は`self`の中の場所（`self.field[i]`など）を返す必要があります");
        return &ty_unknown;
    }
    if (place_needs_lowering(place, PLACE_VIEW)) {
        Lowering lw;
        place_init(&lw);
        place = place_lower(place, PLACE_VIEW, &lw);
        for (Node* s = lw.pre; s; s = s->next) {
            check_node(s);
        }
        if (lw.post) {
            error_node(node, "`__at__`が返す場所の途中には`__at__`が必要です");
        }
        if (lw.pre) {
            Node* block = create_node(ND_BLOCK);
            block->tok = node->tok;
            block->body = lw.pre;
            *lw.pre_tail = place;
            node->left_child = block;
        }
    }
    tc_read_fusion_suppress++;
    Type* t = check_node(place);
    tc_read_fusion_suppress--;
    Type* want = current_return && current_return->kind == TY_ADDR ? current_return->elem : NULL;
    if (want && !type_equals(want, t)) {
        error_node(node, "`__at__`の戻り値は`%s`の場所ですが、`%s`が返されています", type_text(want), type_text(t));
    }
    if (tuple_inline_eligible(t) && place->kind == ND_MEMBER) {
        error_node(node, "`__at__`はタプル型のフィールドを返せません");
    }
    Node* addr = create_node(ND_UNARY);
    addr->op.unop = OP_ADDR;
    addr->left_child = place;
    addr->borrow_addr = true;
    addr->addr_written = true;
    addr->transfer_kind = TRANSFER_BORROW;
    addr->tok = node->tok;
    addr->type = addr_type(t);
    if (node->left_child->kind == ND_BLOCK && node->left_child != place) {
        Node* block = node->left_child;
        Node** tail = &block->body;
        while (*tail != place) {
            tail = &(*tail)->next;
        }
        *tail = addr;
        block->type = addr->type;
    } else {
        node->left_child = addr;
    }
    return addr->type;
}

static Type* check_return(Node* node) {
    if (!node->left_child) {
        // 値なし return。戻り型が既に確定している関数で
        // 値を返さないのは書き忘れなのでエラーにする。確定前なら
        // void への確定として記録して通す（末尾到達で落ちる経路の
        // 検査は従来どおり行わない）。記録しておかないと、後から
        // 値あり return が来たときに型だけが確定し、値なしで抜ける
        // 経路が無言で残ってしまう。`-> void` と宣言された関数では
        // 値なし return が正規の形なので常に通す
        if (current_return && current_return->kind != TY_VOID) {
            error_node(node, "関数`%.*s`の戻り値は`%s`ですが、値なしで return しています", current_fn->len, current_fn->name, type_text(current_return));
        }
        current_bare_return = true;
        return &ty_unknown;
    }
    current_valued_return = true;
    if (current_fn && current_fn->returns_place) {
        return check_place_return(node);
    }
    // `-> void` の関数で値を返すのは宣言との矛盾
    if (current_return && current_return->kind == TY_VOID) {
        error_node(node, "関数`%.*s`の戻り値は`void`ですが、値が返されています", current_fn->len, current_fn->name);
        return &ty_void;
    }
    expected_type = current_return;
    int uses_before = tc_unknown_uses;
    Type* rt = check_node(node->left_child);
    expected_type = NULL;
    // 未確定の呼び出し結果を含む式からは戻り型を決めない（検査し直しで
    // 照合する）
    if (!current_return && tc_unknown_uses != uses_before) {
        return &ty_unknown;
    }
    // 値を返さない呼び出しの結果を return することはできない。
    //注釈なし関数では戻り型が void に推論されて
    // しまうため、ここで止める
    if (rt->kind == TY_VOID) {
        error_node(node, "戻り値のない呼び出しは return できません");
        return &ty_void;
    }
    // inf 型の戻り値位置への int は広げる
    if (current_return && is_inf_type(current_return) && rt->kind == TY_INT && node->left_child) {
        node->left_child = widen_to_inf(node->left_child);
        rt = &ty_inf;
    }
    if (rt->kind != TY_UNKNOWN) {
        if (!current_return) {
            if (current_bare_return) {
                error_node(node, "関数`%.*s`は前に値なしで return しているため戻り値はありませんが、`%s`が返されています", current_fn->len, current_fn->name, type_text(rt));
            }
            current_fn->return_type = rt;
            current_return = rt;
        } else if (!type_equals(current_return, rt)) {
            error_node(node, "関数`%.*s`の戻り値は`%s`ですが、`%s`が返されています%s", current_fn->len, current_fn->name, type_text(current_return), type_text(rt), defaulted_lambda_suffix(rt));
        }
    }
    finalize_return_value(node, rt);
    return rt;
}

static void finalize_return_value(Node* node, Type* rt) {
    // 束縛コピー: 配列・タプル・値クラスを返すときは、呼び出し側と独立な
    // 複製を返す。深さは返す値自身の型から決める（値の型が配列で
    // なければ、宣言・推論された戻り型の深さで包む）。
    // ただし、素のローカル変数（パラメータ含む）をそのまま返す
    // ときはコピーしない。値セマンティクスのコピー規律のもとでは、ローカル
    // 変数の配列は常に関数の呼び出しが独占している（束縛のたびに
    // 複製され、外部へは複製でしか出ない）ので、return でフレーム
    // が消える以上、そのまま呼び出し側へ所有を移して安全。prelude
    // の __add__ や sorted のような「ローカルに作って返す」形で
    // 無駄な複製を避けるための省略。グローバル変数とキャプチャ
    // 変数は呼び出し後も残るので、従来どおりコピーする。
    // 例外はメソッドの self（第0パラメータ、スロット offset 8）:
    // self は借用で、レシーバの配列そのものは呼び出し側が持って
    // いる。`return self` を省略するとレシーバと戻り値が同じ配列
    // になってしまうので、self だけはコピーする
    if (node->left_child) {
        Type* eff = current_return ? current_return : rt;
        Type* vt = rt->kind == TY_ARRAY || rt->kind == TY_TUPLE ? rt : eff;
        bool self_return = current_fn && current_fn->klass &&
            node->left_child->kind == ND_LVAR &&
            node->left_child->offset == layout_param_offset(0);
        // 借用モードのループ変数は反復対象の要素を借りているだけで
        // 所有しないため、所有移転はできない。従来どおり
        // 複製して返す
        bool borrow_return = current_fn &&
            node->left_child->kind == ND_LVAR &&
            is_borrow_local(current_fn, node->left_child->offset);
        // 借用引数も同じく、呼び出し側の所有物なので
        // 所有移転はできず、複製して返す
        bool borrowed_param_return = var_borrow_kind(node->left_child) != BORROW_NONE;
        // タプルも配列と同じ値セマンティクスなので、
        // 同じ所有移転と複製の規則を適用する
        if (vt && tuple_inline_eligible(vt)) {
            if (current_fn && tuple_inline_eligible(current_fn->return_type)) {
                // 戻り値はレジスタ（rax, rdx, rcx, r8）で直接返すため箱詰めしない
                node->transfer_kind = TRANSFER_BITWISE;
            } else {
                node->left_child = make_tbox_node(node->left_child, vt, TUPLE_ALLOC_RETURN_BOX);
                node->transfer_kind = TRANSFER_INDEPENDENT_COPY;
            }
        } else if (vt && (vt->kind == TY_ARRAY || vt->kind == TY_TUPLE || type_is_owned_class(vt))) {
            if (node->left_child->kind == ND_LVAR && !self_return && !borrow_return && !borrowed_param_return) {
                // 所有移転（コピー省略）: 終了時ドロップで
                // 戻り値まで解放されないよう、codegen がドロップ前に
                // このスロットを 0 にする
                node->ret_move_offset = node->left_child->offset;
                node->transfer_kind = TRANSFER_OWNERSHIP;
            } else {
                node->left_child = bind_copy(node->left_child, vt);
            }
        }
    }
}

Node* iter_slot_node(Node* for_node) {
    Node* slot = create_node(ND_LVAR);
    slot->offset = for_node->offset;
    return slot;
}

Node* make_mcall(Node* receiver, Class* klass, Function* fn, const char* name, int len) {
    Node* call = create_node(ND_MCALL);
    call->left_child = receiver;
    call->klass = klass;
    call->func = fn;
    call->name = (char*)name;
    call->len = len;
    return call;
}

// 条件位置の真理値解釈: 検査済みの式 expr（型 t）を、条件
// として使える形へ書き換えて返す。bool と int はそのまま使う。
// クラス・配列は `__bool__() -> bool` が定義されていれば、その呼び
// 出しへ書き換える。定義が無ければ位置つきエラーにする（以前は
// ポインタの真偽で常に真として黙って通っていた）
Node* boolify(Node* expr, Type* t) {
    // アドレスの実体は int なので、条件では int と同じく素通しする。
    // inf の実体も int と同じ（0 が偽、それ以外が真）なので同様
    if (!t || t->kind == TY_UNKNOWN || t->kind == TY_INT || t->kind == TY_ADDR || t->kind == TY_INF) {
        return expr;
    }
    if (t->kind == TY_CLASS && t->klass && t->klass->len == 4
            && !memcmp(t->klass->name, "bool", 4)) {
        return expr;
    }
    if (t->kind == TY_ARRAY || t->kind == TY_CLASS) {
        Class* klass = class_of(t);
        Function* method = klass ? find_callable_arity(klass, "__bool__", 8, 1) : NULL;
        if (!method) {
            if (klass) {
                error_node(expr, "クラス`%.*s`の値は条件に使えません（`__bool__`が定義されていません）", klass->len, klass->name);
            } else {
                error_node(expr, "`%s`型の値は条件に使えません", type_text(t));
            }
            return expr;
        }
        if (method->nparams != 1) {
            error_node(expr, "クラス`%.*s`のメソッド`__bool__`は引数を取れませんが、%d個が定義されています", klass->len, klass->name, method->nparams - 1);
            return expr;
        }
        if (method->return_type && !type_equals(method->return_type, bool_type())) {
            error_node(expr, "クラス`%.*s`のメソッド`__bool__`の戻り値は`bool`でなければなりません", klass->len, klass->name);
            return expr;
        }
        Node* call = make_mcall(expr, klass, method, "__bool__", 8);
        call->tok = expr->tok;
        call->type = bool_type();
        return call;
    }
    error_node(expr, "`%s`型の値は条件に使えません", type_text(t));
    return expr;
}

// ---- 未定義変数の検出 ----
// パースは「代入で変数が生まれる」言語仕様のため、読み取りでも暗黙に
// 変数を登録してしまう。そこで型検査の前に、代入される名前を関数
// ごとに集めておき、どこでも代入されていない名前の読み取りをエラー
// にする。収集では文の前後関係を見ない。束縛より前の読み取りは
// パーサが区別する（手元の変数は仮のスロットに定義が残らず、
// トップレベルの読み取りには `Token::global_bound_by` が付く）。関数や
// ラムダから後方のグローバルを読む形は前方参照として許す

typedef struct DefName DefName;
struct DefName {
    char* name;
    int len;
    int offset;   // ローカル用。グローバルでは -1
    Token* tok;   // 定義位置（タイポ候補の行表示用）
    bool input_decl;
    DefName* next;
    DefName* same_name; // 一つ前に足した同名の定義
};

// 定義の一覧。head は足した順の逆順で、names と offsets は
// 名前・スロットから最後に足した定義を引く索引
typedef struct {
    DefName* head;
    StrMap names;
    PtrMap offsets;
} DefSet;

typedef struct FnDefs FnDefs;
struct FnDefs {
    Function* fn;
    DefSet locals;
    FnDefs* next;
};

static FnDefs* fn_defs_list;
static PtrMap fn_defs_index; // Function* -> FnDefs*
// プログラム全体で代入されるグローバルの名前
static DefSet global_defs;

static const void* def_offset_key(int offset) {
    return (const void*)((intptr_t)offset + 2);
}

static void def_add(DefSet* set, Node* target, int offset) {
    DefName* same = str_map_get(&set->names, target->name, target->len);
    for (DefName* d = same; d; d = d->same_name) {
        if (d->offset == offset) {
            return;
        }
    }
    DefName* d = calloc(1, sizeof(DefName));
    d->name = target->name;
    d->len = target->len;
    d->offset = offset;
    d->tok = target->tok;
    d->input_decl = target->input_decl;
    d->next = set->head;
    set->head = d;
    d->same_name = same;
    str_map_put(&set->names, d->name, d->len, d);
    ptr_map_put(&set->offsets, def_offset_key(offset), d);
}

static DefName* def_find(const DefSet* set, char* name, int len) {
    return set ? str_map_get(&set->names, name, len) : NULL;
}

static DefName* def_find_offset(const DefSet* set, int offset) {
    return set ? ptr_map_get(&set->offsets, def_offset_key(offset)) : NULL;
}

static void def_set_free(DefSet* set) {
    while (set->head) {
        DefName* d = set->head;
        set->head = d->next;
        free(d);
    }
    str_map_free(&set->names);
    ptr_map_free(&set->offsets);
}

// 複数代入・分解代入の対象位置に現れた `_` か（捨て葉の判定）。
// 対象位置の `_` は経路によらず常に捨て葉で、定義として数えず
// 書き込みもしない。したがって
// その後で `_` を読むと未定義変数エラーになる。単独代入の `_`
// （`_ = 5`）は対象外で、従来どおり通常の変数として扱う
bool is_discard_target(Node* t) {
    return t && (t->kind == ND_LVAR || t->kind == ND_GVAR)
        && t->name && t->len == 1 && t->name[0] == '_';
}

// 代入先になりうる場所に直接現れた変数を、定義として記録する。
// in_multi は複数代入・分解代入の対象として呼ばれた場合で、この
// とき対象位置の `_` は捨て葉として定義に数えない
static void collect_def_target(Node* target, DefSet* locals, bool in_multi) {
    if (!target) {
        return;
    }
    // 分解代入の対象グループは葉まで再帰して拾う
    if (target->kind == ND_TGROUP) {
        for (Node* c = target->body; c; c = c->next) {
            collect_def_target(c, locals, in_multi);
        }
        return;
    }
    if (in_multi && is_discard_target(target)) {
        return;
    }
    if (!target->name) {
        return;
    }
    if (target->kind == ND_LVAR) {
        def_add(locals, target, target->offset);
    } else if (target->kind == ND_GVAR) {
        def_add(&global_defs, target, -1);
    }
}

static void collect_defs_node(Node* node, DefSet* locals) {
    if (!node) {
        return;
    }
    if (node->kind == ND_LAMBDA) {
        // ラムダ本体は別の関数として個別に集める。中には入らない
        collect_defs_node(node->next, locals);
        return;
    }
    if (node->kind == ND_ASSIGN) {
        // 複合代入（desugar 済み）: 対象は読まれる側でも
        // あるため、この代入だけでは定義として数えない。数えると
        // 未定義変数への `x += 1` や `x++` が、対象への型記録と
        // 定義収集の両方で検査をすり抜けてしまう
        if (!node->from_opassign) {
            collect_def_target(node->left_child, locals, false);
        }
    } else if (node->kind == ND_MULTIASSIGN) {
        for (Node* t = node->body; t; t = t->next) {
            collect_def_target(t, locals, true);
        }
    } else if (node->kind == ND_MATCH) {
        for (Node* arm = node->body; arm; arm = arm->next) {
            for (Node* binding = arm->args; binding; binding = binding->next) {
                collect_def_target(binding, locals, false);
            }
        }
    } else if (node->kind == ND_FOR) {
        collect_def_target(node->left_child, locals, false);
    } else if (node->kind == ND_COMPREHENSION) {
        // 内包表記のループ変数は、そのスロットへの読み取りを定義
        // 済みとして扱うために拾う（照合はオフセット）
        collect_def_target(node->left_child, locals, false);
    } else if (node->kind == ND_ARROW_L || node->kind == ND_ARROW_R) {
        // 矢印は向きと型で代入先が決まる。収集の段階では判別できないが、
        // 代入先になりうる側は向きで決まっている（`A <- B` なら A、
        // `A -> B` なら B）。値として読まれる側は定義として拾わない
                    // （`q <- misspelled` のような値側の未定義変数が
                    // 定義済み扱いになると検査をすり抜ける）
        if (node->kind == ND_ARROW_L) {
            collect_def_target(node->left_child, locals, false);
        } else {
            collect_def_target(node->right_child, locals, false);
        }
    }
    collect_defs_node(node->left_child, locals);
    collect_defs_node(node->right_child, locals);
    collect_defs_node(node->cond, locals);
    collect_defs_node(node->then, locals);
    collect_defs_node(node->els, locals);
    collect_defs_node(node->init, locals);
    collect_defs_node(node->inc, locals);
    collect_defs_node(node->body, locals);
    collect_defs_node(node->args, locals);
    // 内包表記の分解代入は本体の連鎖に入っていない
    // ため、葉の定義をここで拾う（for 文の分解は本体の先頭に
    // あるので通常の走査で拾える）
    if (node->kind == ND_COMPREHENSION && node->unpack_stmt) {
        collect_defs_node(node->unpack_stmt, locals);
    }
    // print の名前つき引数は代入式の形で保持されている
    // ため、利用者定義 print へ戻す場合に備えて対象も定義として拾う
    collect_defs_node(node->named_args, locals);
    collect_defs_node(node->next, locals);
}

// 関数の定義済みローカルを（まだなら）集める。グローバルの定義も
// この関数の分を全体の集合へ足す（実体化で後から現れる関数の分も
// 拾えるようにするため）
static void ensure_defs(Function* fn) {
    if (!fn) {
        return;
    }
    if (ptr_map_get(&fn_defs_index, fn)) {
        return;
    }
    FnDefs* fd = calloc(1, sizeof(FnDefs));
    fd->fn = fn;
    fd->next = fn_defs_list;
    fn_defs_list = fd;
    ptr_map_put(&fn_defs_index, fn, fd);
    collect_defs_node(fn->body, &fd->locals);
}

static const DefSet* local_defs_of(Function* fn) {
    FnDefs* fd = ptr_map_get(&fn_defs_index, fn);
    return fd ? &fd->locals : NULL;
}

static const DefSet* current_local_defs() {
    return local_defs_of(current_fn);
}

// ラムダ本体で未定義になった名前が、外側の関数で束縛される
// ローカルか、後から束縛されるグローバルかを判定し、相互参照・
// 初期化前参照として案内する。捕捉は作成時点のコピー
// なので、後から代入されるクロージャ同士の相互再帰は書けない。
// 案内したら真を返す
// 名前への代入の右辺がラムダ（関数値）かどうか。相互参照の案内を
// 出すか、単なる初期化前参照として案内するかの判定に使う
static bool assign_rhs_is_lambda(Node* node, char* name, int len) {
    for (; node; node = node->next) {
        if (node->kind == ND_ASSIGN && node->left_child
            && (node->left_child->kind == ND_LVAR || node->left_child->kind == ND_GVAR)
            && node->left_child->name && node->left_child->len == len
            && !memcmp(node->left_child->name, name, len)
            && node->right_child
            && (node->right_child->kind == ND_LAMBDA || node->right_child->kind == ND_FUNCREF)) {
            return true;
        }
        if (node->kind == ND_LAMBDA) {
            continue;
        }
        if (assign_rhs_is_lambda(node->cond, name, len)
            || assign_rhs_is_lambda(node->then, name, len)
            || assign_rhs_is_lambda(node->els, name, len)
            || assign_rhs_is_lambda(node->init, name, len)
            || assign_rhs_is_lambda(node->body, name, len)
            || assign_rhs_is_lambda(node->args, name, len)
            || assign_rhs_is_lambda(node->left_child, name, len)
            || assign_rhs_is_lambda(node->right_child, name, len)) {
            return true;
        }
    }
    return false;
}

static bool error_lambda_forward_ref(Node* node) {
    if (!current_fn || !current_fn->is_lambda || !node->name) {
        return false;
    }
    Function* enclosing_fn = NULL;
    for (int i = tc_enclosing_depth - 1; i >= 0; i--) {
        Function* outer = tc_enclosing[i];
        ensure_defs(outer);
        DefName* def = def_find(local_defs_of(outer), node->name, node->len);
        // 定義が使用位置より後にある場合だけ前方参照として扱う。
        // 前にあるのに見えない場合はブロックの外という通常の診断に任せる
        if (def && def->tok && node->tok && def->tok->str > node->tok->str) {
            Token* before = def->tok->prev;
            if (before && before->kind == TK_KEYWORD && before->keyword == KW_DEF) {
                error_node(node, "ローカル def `%.*s`は、この位置ではまだ定義されていません。使う前に定義してください",
                    node->len, node->name);
                return true;
            }
            enclosing_fn = outer;
            break;
        }
    }
    if (enclosing_fn) {
        if (assign_rhs_is_lambda(enclosing_fn->body, node->name, node->len)) {
            error_node(node, "変数`%.*s`は、このラムダが作られる時点ではまだ初期化されていません（捕捉は作成時点の値のコピーなので、後からの代入は見えません）。相互再帰はトップレベルの def / memo def で書いてください。ローカルの状態は引数で渡してください",
                node->len, node->name);
        } else {
            error_node(node, "変数`%.*s`は、このラムダが作られる時点ではまだ初期化されていません（捕捉は作成時点の値のコピーなので、後からの代入は見えません）。ラムダを作る前に代入してください",
                node->len, node->name);
        }
        return true;
    }
    if (def_find(&global_defs, node->name, node->len)) {
        error_node(node, "変数`%.*s`は、このラムダが作られる時点ではまだ定義されていません。相互再帰はトップレベルの def / memo def で書くか、定義の順序を入れ替えてください",
            node->len, node->name);
        return true;
    }
    return false;
}

// トークンが現在のソース（利用者のファイル）の範囲内にある場合に
// その行番号（1始まり）を返し、範囲外なら 0 を返す
static long token_line_in_src(Token* tok) {
    if (!tok || !tok->str || !src) {
        return 0;
    }
    uintptr_t p = (uintptr_t)tok->str;
    uintptr_t lo = (uintptr_t)src;
    uintptr_t hi = lo + (uintptr_t)strlen(src);
    if (p < lo || p >= hi) {
        return 0;
    }
    long line = 1;
    for (char* c = src; c < tok->str; c++) {
        if (*c == '\n') {
            line++;
        }
    }
    return line;
}

// 編集距離（レーベンシュタイン、バイト単位）
static int edit_distance(const char* a, int alen, const char* b, int blen) {
    int prev[256];
    int cur[256];
    if (alen > 255 || blen > 255) {
        return 1 << 20;
    }
    for (int j = 0; j <= blen; j++) {
        prev[j] = j;
    }
    for (int i = 1; i <= alen; i++) {
        cur[0] = i;
        for (int j = 1; j <= blen; j++) {
            int cost = a[i - 1] == b[j - 1] ? 0 : 1;
            int del = prev[j] + 1;
            int ins = cur[j - 1] + 1;
            int sub = prev[j - 1] + cost;
            int m = del < ins ? del : ins;
            cur[j] = m < sub ? m : sub;
        }
        memcpy(prev, cur, (blen + 1) * sizeof(int));
    }
    return prev[blen];
}

// 未定義変数の読み取りを報告する。設計メモの規定に従い、参照できる
// 変数の中に編集距離の近いものが1つだけ突出してあれば、ヒントとして
// typo の候補を添える（同率・僅差なら出さない。最大1件）
static void error_undef(Node* node) {
    if (error_lambda_forward_ref(node)) {
        return;
    }
    // 後の代入で束縛される名前の先読みは、タイポ候補より先に案内する
    long bound_line = 0;
    if (node->tok) {
        Token* by = node->tok->global_bound_by ? node->tok->global_bound_by : node->tok->bound_by;
        bound_line = token_line_in_src(by);
    }
    if (bound_line > 0) {
        error_node(node, "変数`%.*s`は定義されていません ヒント: 定義は %ld 行目ですが、この場所ではまだ定義されていません", node->len, node->name, bound_line);
        return;
    }
    const char* best_name = NULL;
    int best_len = 0;
    long best_line = 0;
    int best_dist = 1 << 20;
    int second_dist = 1 << 20;
    if (node->len >= 2) {
        DefName* lists[2] = { current_local_defs() ? current_local_defs()->head : NULL, global_defs.head };
        for (int li = 0; li < 2; li++) {
            for (DefName* d = lists[li]; d; d = d->next) {
                if (d->len == node->len && !memcmp(d->name, node->name, node->len)) {
                    continue;
                }
                long line = token_line_in_src(d->tok);
                if (line == 0) {
                    continue;
                }
                int dist = edit_distance(node->name, node->len, d->name, d->len);
                if (dist < best_dist) {
                    second_dist = best_dist;
                    best_dist = dist;
                    best_name = d->name;
                    best_len = d->len;
                    best_line = line;
                } else if (dist < second_dist) {
                    second_dist = dist;
                }
            }
        }
        // 短い名前ほど厳しく: 許容距離は名前の長さで段階を付ける
        int longer = node->len > best_len ? node->len : best_len;
        int limit = longer <= 2 ? 1 : longer <= 5 ? 2 : 3;
        if (best_name && (best_dist > limit || second_dist - best_dist <= 1)) {
            best_name = NULL;
        }
    }
    if (best_name) {
        error_node(node, "変数`%.*s`は定義されていません ヒント: もしかして `%.*s` ですか（定義は %ld 行目）", node->len, node->name, best_len, best_name, best_line);
        return;
    }
    // 同名の定義が関数の中にある場合は、その定義がブロックの
    // 中（または後の行）にあって、ここからは見えないというヒントを出す
    for (DefName* d = current_local_defs() ? current_local_defs()->head : NULL; d; d = d->next) {
        if (d->len != node->len || memcmp(d->name, node->name, node->len) != 0) {
            continue;
        }
        long def_line = token_line_in_src(d->tok);
        if (def_line == 0) {
            continue;
        }
        long use_line = token_line_in_src(node->tok);
        if (use_line > 0 && def_line > use_line) {
            error_node(node, "変数`%.*s`は定義されていません ヒント: 定義は %ld 行目ですが、この場所ではまだ定義されていません", node->len, node->name, def_line);
        } else {
            error_node(node, "変数`%.*s`は定義されていません ヒント: 定義は %ld 行目ですが、そのブロックの外からは見えません", node->len, node->name, def_line);
        }
        return;
    }
    error_node(node, "変数`%.*s`は定義されていません", node->len, node->name);
}

// 未定義の関数呼び出しを報告する。変数の error_undef と同じ基準
// （編集距離の近いものが1つだけ突出してあれば候補を添える）で、
// 定義済みの素の関数・外部関数・特殊な名前（print / eprint / exit）
// の中から typo の候補を探す。Function には定義トークンを保持して
// いないため、変数版にある「定義は N 行目」は付けない
static void undef_func_candidate(Node* node, const char* name, int len,
        const char** best_name, int* best_len, int* best_dist, int* second_dist) {
    if (len == node->len && !memcmp(name, node->name, len)) {
        return;
    }
    int dist = edit_distance(node->name, node->len, name, len);
    if (dist < *best_dist) {
        *second_dist = *best_dist;
        *best_dist = dist;
        *best_name = name;
        *best_len = len;
    } else if (dist < *second_dist) {
        *second_dist = dist;
    }
}

static void error_undef_func(Node* node) {
    if (error_lambda_forward_ref(node)) {
        return;
    }
    DefName* def = def_find(current_local_defs(), node->name, node->len);
    Token* before = def && def->tok ? def->tok->prev : NULL;
    if (before && before->kind == TK_KEYWORD && before->keyword == KW_DEF) {
        if (node->tok && def->tok->str > node->tok->str) {
            error_node(node, "ローカル def `%.*s`は、この位置ではまだ定義されていません。使う前に定義してください",
                node->len, node->name);
        } else {
            error_node(node, "ローカル def `%.*s`は、そのブロックの外からは見えません",
                node->len, node->name);
        }
        return;
    }
    const char* best_name = NULL;
    int best_len = 0;
    int best_dist = 1 << 20;
    int second_dist = 1 << 20;
    if (node->len >= 2) {
        for (Function* fn = functions; fn; fn = fn->next) {
            if (fn->klass || fn->is_lambda) {
                continue;
            }
            undef_func_candidate(node, fn->name, fn->len, &best_name, &best_len, &best_dist, &second_dist);
        }
        for (size_t i = 0; i < sizeof(spell_externs) / sizeof(spell_externs[0]); i++) {
            const char* name = spell_externs[i].name;
            undef_func_candidate(node, name, (int)strlen(name), &best_name, &best_len, &best_dist, &second_dist);
        }
        undef_func_candidate(node, "print", 5, &best_name, &best_len, &best_dist, &second_dist);
        undef_func_candidate(node, "eprint", 6, &best_name, &best_len, &best_dist, &second_dist);
        undef_func_candidate(node, "debug", 5, &best_name, &best_len, &best_dist, &second_dist);
        undef_func_candidate(node, "exit", 4, &best_name, &best_len, &best_dist, &second_dist);
        int longer = node->len > best_len ? node->len : best_len;
        int limit = longer <= 2 ? 1 : longer <= 5 ? 2 : 3;
        if (best_name && (best_dist > limit || second_dist - best_dist <= 1)) {
            best_name = NULL;
        }
    }
    if (best_name) {
        error_node(node, "関数`%.*s`は定義されていません ヒント: もしかして `%.*s` ですか", node->len, node->name, best_len, best_name);
    } else {
        error_node(node, "関数`%.*s`は定義されていません", node->len, node->name);
    }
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
static Type* check_multiassign(Node* node) {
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

// 脱糖済みの比較を順に検査し、検査済みの式を短絡論理積でつなぐ。
static Type* check_chain(Node* node) {
    // 安全添え字は連鎖比較の被演算子として使えない。
    Node* first = node->body->val ? node->body->right_child : node->body->left_child;
    if (first->kind == ND_SAFEIDX) {
        error_node(first, "連鎖比較の中では安全添え字は使えません");
    }
    for (Node* pair = node->body; pair; pair = pair->next) {
        Node* operand = chain_operand(pair);
        if (operand->kind == ND_SAFEIDX) {
            error_node(operand, "連鎖比較の中では安全添え字は使えません");
        }
    }

    Node* combined = NULL;
    for (Node* comp = node->body; comp;) {
        Node* next = comp->next;
        comp->next = NULL;
        // val は元の比較の向きを運ぶ印。正規の二項演算には残さない。
        comp->val = 0;
        check_node(comp);
        if (combined) {
            // && の検査は両辺の再検査と bool を返すだけなので、済んだ両辺は
            // 再検査せず、型だけをここで確定させる（再検査による二重の書き換えを避ける）
            Node* and_node = create_node(ND_BINOP);
            and_node->op.binop = OP_AND;
            and_node->left_child = combined;
            and_node->right_child = comp;
            and_node->type = bool_type();
            combined = and_node;
        } else {
            combined = comp;
        }
        comp = next;
    }
    Node* nxt = node->next;
    *node = *combined;
    node->next = nxt;
    return bool_type();
}

// 後から共有リテラルを読んでも値が変わらない、呼び出しや書き込みを
// 含まない int 式。単項マイナスは 0 からの減算として表される。
static bool fstr_pure_int(Node* part) {
    if (!part->type || part->type->kind != TY_INT) {
        return false;
    }
    switch (part->kind) {
        case ND_NUM:
        case ND_LVAR:
        case ND_GVAR:
        case ND_CAPVAR:
            return true;
        case ND_BINOP:
            return (part->op.binop == OP_ADD || part->op.binop == OP_SUB
                    || part->op.binop == OP_MUL)
                && fstr_pure_int(part->left_child) && fstr_pure_int(part->right_child);
        default:
            return false;
    }
}

// f-string: 各部品を検査し、str でない部品は print と
// 同じ検証で `__str__` 変換に包む。全体を str の `__add__` の連鎖へ
// 書き換えて str 型を返す
static Type* check_fstr(Node* node) {
    Class* str_class = find_class("str", 3);
    Type* str_ty = str_class ? str_class->type : &ty_unknown;
    Node* acc = NULL;
    int parts = 0;
    bool can_fuse = node->tok && node->tok->kind == TK_FSTR;
    bool has_int = false;
    for (Node* part = node->args; part;) {
        Node* next = part->next;
        part->next = NULL;
        Type* pt = check_node(part);
        parts++;
        Node* conv = part;
        if (pt->kind == TY_TUPLE) {
            can_fuse = false;
            // タプルはネイティブに文字列化する
            conv = tuple_str_expr(part, pt, part->tok);
        } else if (pt->kind == TY_INF) {
            can_fuse = false;
            // inf 型の値は prelude の __inf_str で文字列化する
            conv = make_inf_str_call(part);
            conv->tok = part->tok;
        } else if (pt->kind == TY_FLOAT) {
            conv = make_float_str_call(part);
            conv->tok = part->tok;
        } else if (!is_str_type(pt)) {
            if (pt->kind == TY_UNKNOWN) {
                error_node(part, "型が分からない値は f-string に埋め込めません");
                return &ty_unknown;
            }
            Class* klass = class_of(pt);
            Function* method = klass ? find_callable_arity(klass, "__str__", 7, 1) : NULL;
            if (!method || str_reaches_func(pt, 0)) {
                error_node(part, "`%s`型の値は f-string に埋め込めません", type_text(pt));
                return &ty_unknown;
            }
            if (method->nparams != 1 || (method->return_type && method->return_type->kind != TY_UNKNOWN && !(method->return_type->kind == TY_CLASS && method->return_type->klass == str_class))) {
                error_node(part, "クラス`%.*s`の`__str__`は引数を取らず、`str`を返す必要があります", klass->len, klass->name);
                return &ty_unknown;
            }
            conv = make_mcall(part, klass, method, "__str__", 7);
            conv->tok = part->tok;
            if (method->from_prelude && fstr_pure_int(part)) {
                has_int = true;
            } else {
                can_fuse = false;
            }
        } else if (part->lit_id <= 0) {
            can_fuse = false;
        }
        // 合成した変換と連結にも型を付ける。無いと文の一時値として解放されない
        conv->type = str_ty;
        if (!acc) {
            acc = conv;
        } else {
            Function* add_method = str_class ? find_callable_arity(str_class, "__add__", 7, 2) : NULL;
            if (!add_method) {
                error_node(node, "クラス`str`に`__add__`は定義されていません");
                return &ty_unknown;
            }
            can_fuse = can_fuse && add_method->from_prelude;
            Node* bin = create_node(ND_BINOP);
            bin->op.binop = OP_ADD;
            bin->tok = node->tok;
            bin->left_child = acc;
            bin->right_child = conv;
            rewrite_to_mcall(bin, str_ty, str_ty, "__add__", 7, add_method);
            bin->type = str_ty;
            acc = bin;
        }
        part = next;
    }
    Node* nxt = node->next;
    *node = *acc;
    node->next = nxt;
    node->type = str_ty;
    if (can_fuse && has_int && parts > 1) {
        node->fstr_parts = parts;
    }
    return str_ty;
}

static Type* check_conditional(Node* node, Type* expected) {
    Type* cond = check_node(node->cond);
    if (!type_strict_equals(cond, bool_type())) {
        error_node(node->cond, "条件式の条件には bool が必要です（%s が指定されています）",
                   type_text(cond));
    }
    TcAssigned before = tc_assigned_snapshot();
    expected_type = expected;
    Type* then_type = check_node(node->then);
    TcAssigned then_assigned = tc_assigned_snapshot();
    tc_assigned_restore(before);
    expected_type = expected;
    Type* else_type = check_node(node->els);
    tc_assigned_intersect(then_assigned);
    free(then_assigned.bits);

    // 空リテラルの要素型は、注釈かもう一方の枝の配列型で補える。
    if (node->then->kind == ND_ARRAY && !node->then->body && then_type->kind == TY_ARRAY
            && then_type->elem->kind == TY_UNKNOWN) {
        Type* hint = expected && expected->kind == TY_ARRAY ? expected : else_type;
        if (hint->kind == TY_ARRAY) {
            node->then->type = then_type = hint;
        }
    }
    if (node->els->kind == ND_ARRAY && !node->els->body && else_type->kind == TY_ARRAY
            && else_type->elem->kind == TY_UNKNOWN) {
        Type* hint = expected && expected->kind == TY_ARRAY ? expected : then_type;
        if (hint->kind == TY_ARRAY) {
            node->els->type = else_type = hint;
        }
    }
    if (!type_strict_equals(then_type, else_type)) {
        if ((then_type->kind == TY_INT && else_type->kind == TY_INF)
                || (then_type->kind == TY_INF && else_type->kind == TY_INT)) {
            if (then_type->kind == TY_INT) {
                node->then = widen_to_inf(node->then);
                then_type = &ty_inf;
            } else {
                node->els = widen_to_inf(node->els);
                else_type = &ty_inf;
            }
        } else {
            error_node(node, "条件式の分岐の型が一致しません（%s と %s）",
                       type_text(then_type), type_text(else_type));
            return &ty_unknown;
        }
    }
    if (then_type->kind == TY_VOID) {
        error_node(node, "条件式の分岐には値が必要です");
        return &ty_unknown;
    }
    if (type_has_unknown(then_type)) {
        error_node(node, "条件式の分岐の型を確定できません");
        return &ty_unknown;
    }
    // 分岐内で所有をそろえ、選んだ値だけを複写または移転する。
    if (then_type->kind == TY_ARRAY || then_type->kind == TY_TUPLE
            || type_is_owned_class(then_type)) {
        node->then = bind_copy(node->then, then_type);
        node->els = bind_copy(node->els, else_type);
    }
    return then_type;
}

static Type* build_enum_make(Node* node, Class* klass, EnumVariant* v,
        int nargs, Type* arg_types[], Type* expected) {
    if (nargs != v->npayload) {
        error_node(node, "バリアント`%.*s`の引数は%d個ですが、%d個が指定されています",
            v->len, v->name, v->npayload, nargs);
    }
    Type* res_type = klass->type;
    if (klass->tparam_count > 0) {
        Type* gtargs[MAX_TPARAMS] = {};
        for (int i = 0; i < nargs && i < v->npayload; i++) {
            unify_type(v->payload_types[i], arg_types[i], klass, gtargs);
        }
        if (expected && expected->kind == TY_CLASS && expected->klass) {
            Class* ek = expected->klass->origin ? expected->klass->origin : expected->klass;
            if (ek == klass) {
                for (int i = 0; i < klass->tparam_count && i < expected->targ_count; i++) {
                    if (!gtargs[i]) gtargs[i] = expected->targs[i];
                }
            }
        }
        for (int i = 0; i < klass->tparam_count; i++) {
            if (!gtargs[i]) gtargs[i] = &ty_int;
        }
        Class* inst = instantiate(klass, gtargs, klass->tparam_count);
        Type* nt = calloc(1, sizeof(Type));
        nt->kind = TY_CLASS;
        nt->klass = inst;
        nt->targ_count = klass->tparam_count;
        for (int i = 0; i < klass->tparam_count; i++) {
            nt->targs[i] = gtargs[i];
        }
        res_type = nt;
        // int + inf の join でペイロード型が inf になった場合、int 側の引数を広げる
        int pi = 0;
        for (Node* a = node->args; a && pi < nargs && pi < v->npayload; a = a->next, pi++) {
            Type* pt = subst_type(v->payload_types[pi], klass, gtargs);
            if (pt && is_inf_type(pt) && arg_types[pi] && arg_types[pi]->kind == TY_INT) {
                widen_in_place(a);
                arg_types[pi] = &ty_inf;
            }
        }
    }
    // 束縛コピー: ペイロードは列挙の値が所有する。配列などを
    // そのまま持たせると別名になり、ローカルの解放後参照にもなる
    Node** argp = &node->args;
    for (int i = 0; i < nargs && *argp; i++) {
        Node* next = (*argp)->next;
        Node* copied = bind_copy(*argp, arg_types[i]);
        copied->next = next;
        *argp = copied;
        argp = &copied->next;
    }
    node->kind = ND_ENUM_MAKE;
    node->klass = klass;
    node->val = v->tag;
    node->array_len = v->npayload;
    node->type = res_type;
    return res_type;
}

static Type* check_match(Node* node) {
    Type* st = check_node(node->cond);
    if (!type_is_enum_class(st)) {
        error_node(node->cond, "`match`の対象は enum 型でなければなりませんが、`%s`が指定されています", type_text(st));
        return &ty_void;
    }
    Class* sk = st->klass;
    Class* tmpl = sk->origin ? sk->origin : sk;
    // 一時スロットに scrutinee を格納
    if (node->offset > 0) {
        tc_set_slot_type(layout_frame_slot_index(node->offset), st);
    }
    bool covered[64] = {};
    bool has_wildcard = false;

    Node* scrut_assign = create_node(ND_ASSIGN);
    scrut_assign->tok = node->tok;
    scrut_assign->no_bind_copy = true;
    scrut_assign->slot_owns_temp = true;
    Node* scrut_lvar = create_node(ND_LVAR);
    scrut_lvar->offset = node->offset;
    scrut_lvar->type = st;
    scrut_lvar->tok = node->tok;
    scrut_assign->left_child = scrut_lvar;
    scrut_assign->right_child = bind_copy(node->cond, st);
    scrut_assign->type = st;

    Node* chain = NULL;
    Node** tail = &chain;
    for (Node* arm = node->body; arm; arm = arm->next) {
        bool is_wild = arm->len == 1 && arm->name[0] == '_';
        EnumVariant* v = NULL;
        if (is_wild) {
            has_wildcard = true;
        } else {
            v = find_enum_variant(tmpl, arm->name, arm->len);
            if (!v) {
                error_node(arm, "enum`%.*s`にバリアント`%.*s`はありません",
                    tmpl->len, tmpl->name, arm->len, arm->name);
                continue;
            }
            if (arm->array_len != v->npayload) {
                error_node(arm, "バリアント`%.*s`のパターン変数は%d個ですが、%d個が指定されています",
                    v->len, v->name, v->npayload, arm->array_len);
            }
            if (v->tag >= 0 && v->tag < 64) {
                covered[v->tag] = true;
            }
        }
        Node* bind_head = NULL;
        Node** bind_tail = &bind_head;
        int bi = 0;
        for (Node* bvar = arm->args; bvar && v; bvar = bvar->next, bi++) {
            if (bi >= v->npayload) break;
            Type* btype = enum_payload_type(st, v, bi);
            int slot = layout_frame_slot_index(bvar->offset);
            if (slot >= 0) {
                tc_set_slot_type(slot, btype);
                tc_set_assigned(slot);
            }
            bvar->type = btype;
            Node* read_s = create_node(ND_LVAR);
            read_s->offset = node->offset;
            read_s->type = st;
            read_s->tok = arm->tok;
            Node* fnode = create_node(ND_ENUM_FIELD);
            fnode->left_child = read_s;
            fnode->val = bi;
            fnode->type = btype;
            fnode->tok = arm->tok;
            Node* bass = create_node(ND_ASSIGN);
            bass->bind_real = true;
            bass->left_child = bvar;
            bass->right_child = bind_copy(fnode, btype);
            bass->type = btype;
            bass->tok = arm->tok;
            *bind_tail = bass;
            bind_tail = &bass->next;
        }
        for (Node* s = arm->then; s; s = s->next) {
            check_node(s);
        }
        Node* arm_block = create_node(ND_BLOCK);
        arm_block->tok = arm->tok;
        arm_block->scope_vars = arm->scope_vars;
        if (bind_head) {
            *bind_tail = arm->then;
            arm_block->body = bind_head;
        } else {
            arm_block->body = arm->then;
        }
        if (is_wild || (!arm->next && !has_wildcard)) {
            *tail = arm_block;
            if (is_wild) break;
            continue;
        }
        Node* read_s = create_node(ND_LVAR);
        read_s->offset = node->offset;
        read_s->type = st;
        read_s->tok = arm->tok;
        Node* tag_node = create_node(ND_ENUM_TAG);
        tag_node->left_child = read_s;
        tag_node->type = &ty_int;
        tag_node->tok = arm->tok;
        Node* cmp = create_node(ND_BINOP);
        cmp->op.binop = OP_EQ;
        cmp->left_child = tag_node;
        cmp->right_child = create_number_node(v->tag);
        cmp->right_child->type = &ty_int;
        cmp->type = bool_type();
        cmp->tok = arm->tok;
        Node* ifn = create_node(ND_IF);
        ifn->cond = cmp;
        ifn->then = arm_block;
        ifn->tok = arm->tok;
        *tail = ifn;
        tail = &ifn->els;
    }
    if (!has_wildcard) {
        for (EnumVariant* v = tmpl->variants; v; v = v->next) {
            if (v->tag >= 0 && v->tag < 64 && !covered[v->tag]) {
                error_node(node, "`match`が網羅的ではありません（バリアント`%.*s`が未処理です）",
                    v->len, v->name);
            }
        }
    }
    scrut_assign->next = chain;
    Node* nxt = node->next;
    Token* tok = node->tok;
    memset(node, 0, sizeof(Node));
    node->kind = ND_BLOCK;
    node->body = scrut_assign;
    node->type = &ty_void;
    node->tok = tok;
    node->next = nxt;
    return &ty_void;
}


// ---- 型駆動プレースホルダリフト（案 A1） ----

// 式（単一ノード）の中に ND_PLACEHOLDER が含まれるか。
// 既にラムダになっている ND_LAMBDA の内側には入らない。
static bool expr_has_placeholder(Node* node) {
    if (!node || node->kind == ND_LAMBDA) {
        return false;
    }
    if (node->kind == ND_PLACEHOLDER) {
        return true;
    }
    Node* children[] = {
        node->left_child, node->right_child, node->cond, node->then, node->els,
        node->init, node->inc, node->body, node->args, node->named_args,
        node->unpack_stmt
    };
    for (size_t i = 0; i < sizeof(children) / sizeof(*children); i++) {
        for (Node* c = children[i]; c; c = c->next) {
            if (expr_has_placeholder(c)) {
                return true;
            }
        }
    }
    return false;
}

static bool is_placeholder_var_name(const char* name, int len) {
    if (!name) {
        return false;
    }
    if (len == 1 && name[0] == '_') {
        return true;
    }
    return len == 2 && name[0] == '_' && name[1] >= '1' && name[1] <= '6';
}

static bool lift_is_builtin_print(Node* n) {
    return n && n->kind == ND_FUNCALL && n->named_args
        && n->len == 5 && !memcmp(n->name, "print", 5)
        && count_callables(NULL, n->name, n->len) == 0
        && !find_class(n->name, n->len);
}

static bool lift_is_print_named_arg(Node* na) {
    return na && na->kind == ND_ASSIGN && !na->from_opassign && na->left_child
        && (na->left_child->kind == ND_LVAR || na->left_child->kind == ND_GVAR
            || na->left_child->kind == ND_CAPVAR);
}

// 副作用なしで式の既知クラス・型を覗く（自由プレースホルダ判定と
// 入れ子プレースホルダ検出のメソッド解決に使う）
static Class* peek_constructed_class(Node* node) {
    Class* klass = find_class(node->name, node->len);
    if (klass) {
        return klass;
    }
    Type* alias = find_type_alias(node->name, node->len);
    if (alias && alias->kind == TY_CLASS) {
        return alias->klass;
    }
    return NULL;
}

static Field* peek_class_field(Class* klass, const char* name, int len) {
    for (int pass = 0; pass < 2 && klass; pass++) {
        Class* k = pass == 0 ? klass : klass->origin;
        if (!k) {
            break;
        }
        for (Field* f = k->fields; f; f = f->next) {
            if (f->len == len && !memcmp(f->name, name, (size_t)len)) {
                return f;
            }
        }
    }
    return NULL;
}

static Type* peek_expr_type(Node* n) {
    if (!n) {
        return NULL;
    }
    if (n->type && n->type->kind != TY_UNKNOWN) {
        return n->type;
    }
    switch (n->kind) {
        case ND_LVAR: {
            int slot = layout_frame_slot_index(n->offset);
            return tc_slot_type(slot);
        }
        case ND_GVAR: {
            Type* gt = find_global_type(n);
            return gt && gt->kind != TY_UNKNOWN ? gt : NULL;
        }
        case ND_CAPVAR:
            for (Capture* c = current_captures; c; c = c->next) {
                if (c->env_offset == n->offset) {
                    return c->type;
                }
            }
            return NULL;
        case ND_NUM:
            return &ty_int;
        case ND_INFLIT:
            return &ty_inf;
        case ND_FLOAT:
            return &ty_float;
        case ND_BOOL:
            return bool_type();
        case ND_ARRAY:
        case ND_NEWARRAY:
        case ND_COMPREHENSION:
            return array_type(&ty_unknown);
        case ND_FSTR: {
            Class* sc = find_class("str", 3);
            return sc ? sc->type : NULL;
        }
        case ND_MEMBER: {
            Type* lt = peek_expr_type(n->left_child);
            if (lt && lt->kind == TY_CLASS && lt->klass) {
                Field* f = peek_class_field(lt->klass, n->name, n->len);
                if (f) {
                    return f->type;
                }
            }
            return NULL;
        }
        case ND_INDEX: {
            Type* lt = peek_expr_type(n->left_child);
            if (lt && lt->kind == TY_ARRAY && lt->elem && lt->elem->kind != TY_UNKNOWN) {
                return lt->elem;
            }
            return NULL;
        }
        case ND_FUNCALL: {
            if (count_callables(NULL, n->name, n->len) == 1) {
                Function* fn = find_callable(NULL, n->name, n->len);
                return fn ? fn->return_type : NULL;
            }
            Class* k = peek_constructed_class(n);
            if (k) {
                return k->type;
            }
            return NULL;
        }
        case ND_MCALL: {
            Type* lt = peek_expr_type(n->left_child);
            if (lt && lt->kind == TY_ARRAY) {
                bool no = false, im = false;
                if (is_array_ext_method(n->name, n->len, &no, &im)) {
                    if (im || (n->len == 9 && !memcmp(n->name, "sorted_by", 9))) {
                        return array_type(&ty_unknown);
                    }
                }
                if ((n->len == 6 && !memcmp(n->name, "filter", 6))
                        || (n->len == 6 && !memcmp(n->name, "sorted", 6))
                        || (n->len == 11 && !memcmp(n->name, "sorted_with", 11))
                        || (n->len == 4 && !memcmp(n->name, "scan", 4))) {
                    return array_type(&ty_unknown);
                }
            } else if (lt && lt->kind == TY_CLASS && lt->klass) {
                Class* base = lt->klass->origin ? lt->klass->origin : lt->klass;
                Function* m = find_callable(lt->klass, n->name, n->len);
                if (!m && base != lt->klass) {
                    m = find_callable(base, n->name, n->len);
                }
                if (m && m->return_type && !type_has_var(m->return_type)) {
                    return m->return_type;
                }
            }
            return NULL;
        }
        default:
            return NULL;
    }
}

static bool class_method_param_matches(Class* klass, char* name, int len, int nargs,
                                       int arg_idx, bool include_untyped) {
    if (!klass) {
        return false;
    }
    Class* origin = klass->origin ? klass->origin : klass;
    bool has_func = false;
    bool has_non_func = false;
    for (Function* fn = fn_index_bucket(name, len); fn; fn = fn->name_next) {
        if (fn->instance_of || !fn->klass || fn->len != len || memcmp(fn->name, name, (size_t)len)) {
            continue;
        }
        if (fn->klass != klass && fn->klass != origin) {
            continue;
        }
        if (fn->nparams - 1 != nargs || arg_idx + 1 >= MAX_PARAMS) {
            continue;
        }
        Type* pt = fn->param_types[arg_idx + 1];
        if ((pt && pt->kind == TY_FUNC) || (include_untyped && !pt)) {
            has_func = true;
        } else {
            has_non_func = true;
        }
    }
    if (has_func) {
        return include_untyped ? true : !has_non_func;
    }
    Field* f = peek_class_field(klass, name, len);
    if (f && f->type && f->type->kind == TY_FUNC && arg_idx < f->type->func_nparams) {
        Type* pt = f->type->func_params[arg_idx];
        if (pt && pt->kind == TY_FUNC) {
            return true;
        }
    }
    return false;
}

// 呼び出し call の arg_idx 番目の引数が「明示的な TY_FUNC スロット」か
// （include_untyped == true の場合は、無注釈テンプレート引数や組み込み print/debug、
// および一部候補だけが TY_FUNC を取るオーバーロードも含める。
// include_untyped == false は入れ子プレースホルダ検出用で、全候補が TY_FUNC の
// 位置だけに限定し、`foo(int)` / `foo(fn(int)->int)` のようなオーバーロードへの
// `xs.map(foo(_))` を誤検出しない）
static bool call_arg_slot_kind(Node* call, int arg_idx, int nargs, bool include_untyped) {
    if (arg_idx >= MAX_PARAMS) {
        return false;
    }
    if (call->kind == ND_FUNCALL) {
        int nc = count_callables(NULL, call->name, call->len);
        if (nc >= 1) {
            bool has_func = false;
            bool has_non_func = false;
            for (Function* fn = fn_index_bucket(call->name, call->len); fn; fn = fn->name_next) {
                if (fn->instance_of || fn->klass || fn->len != call->len
                        || memcmp(fn->name, call->name, (size_t)call->len)) {
                    continue;
                }
                if (fn->nparams != nargs) {
                    continue;
                }
                Type* pt = fn->param_types[arg_idx];
                if ((pt && pt->kind == TY_FUNC) || (include_untyped && !pt)) {
                    has_func = true;
                } else {
                    has_non_func = true;
                }
            }
            return include_untyped ? has_func : (has_func && !has_non_func);
        }
        Class* klass = peek_constructed_class(call);
        if (klass) {
            if (class_has_lang(klass, "heap") && nargs == 1 && arg_idx == 0) {
                return true;
            }
            return class_method_param_matches(klass, "__init__", 8, nargs, arg_idx, include_untyped);
        }
        if (include_untyped) {
            // 組み込み print / debug は引数単位でフォールバックリフトする
            if ((call->len == 5 && !memcmp(call->name, "print", 5))
                    || (call->len == 5 && !memcmp(call->name, "debug", 5))) {
                return true;
            }
        }
        return false;
    }
    if (call->kind == ND_MCALL) {
        Type* recv_ty = peek_expr_type(call->left_child);
        if (recv_ty && recv_ty->kind == TY_ARRAY) {
            bool no = false, im = false;
            if (is_array_ext_method(call->name, call->len, &no, &im)) {
                return arg_idx == 0;
            }
            return class_method_param_matches(find_class("array", 5),
                                              call->name, call->len, nargs, arg_idx, include_untyped);
        }
        if (recv_ty && recv_ty->kind == TY_CLASS && recv_ty->klass) {
            return class_method_param_matches(recv_ty->klass,
                                              call->name, call->len, nargs, arg_idx, include_untyped);
        }
        if (recv_ty && recv_ty->kind != TY_UNKNOWN) {
            return false;
        }
        // レシーバ型が未確定（レシーバ自身が `_` の場合など）:
        // プログラム内の同名・同引数数メソッドに TY_FUNC 引数があるかで判定する
        bool no = false, im = false;
        if (is_array_ext_method(call->name, call->len, &no, &im) && arg_idx == 0) {
            return true;
        }
        bool has_func = false;
        bool has_non_func = false;
        for (Function* fn = fn_index_bucket(call->name, call->len); fn; fn = fn->name_next) {
            if (fn->instance_of || !fn->klass || fn->len != call->len
                    || memcmp(fn->name, call->name, (size_t)call->len)) {
                continue;
            }
            if (fn->nparams - 1 != nargs) {
                continue;
            }
            Type* pt = fn->param_types[arg_idx + 1];
            if ((pt && pt->kind == TY_FUNC) || (include_untyped && !pt)) {
                has_func = true;
            } else {
                has_non_func = true;
            }
        }
        return include_untyped ? has_func : (has_func && !has_non_func);
    }
    if (call->kind == ND_VCALL) {
        Type* callee_ty = peek_expr_type(call->left_child);
        if (callee_ty && callee_ty->kind == TY_FUNC && arg_idx < callee_ty->func_nparams) {
            Type* pt = callee_ty->func_params[arg_idx];
            return pt && pt->kind == TY_FUNC;
        }
        return false;
    }
    return false;
}

// 期待型が TY_FUNC ではない位置で、内側の関数期待スロットに消費されない
// 「自由なプレースホルダ」が node に含まれるかを判定する
static bool expr_has_free_placeholder(Node* node) {
    if (!node || node->kind == ND_LAMBDA) {
        return false;
    }
    if (node->kind == ND_PLACEHOLDER) {
        return true;
    }
    // 文ノードや期待型なしの配列/タプル/Dict リテラル自体は全体リフトせず、
    // 要素や右辺など内側の式スロットへ降ろす
    switch (node->kind) {
        case ND_ASSIGN:
        case ND_MULTIASSIGN:
        case ND_EXCHANGE:
        case ND_EXCHANGE_SLOTS:
        case ND_IF:
        case ND_WHILE:
        case ND_FOR:
        case ND_BLOCK:
        case ND_RETURN:
        case ND_BREAK:
        case ND_CONTINUE:
        case ND_ASSERT:
        case ND_MATCH:
        case ND_INPUT_CONSTRAINT:
        case ND_CASE_RESET:
        case ND_UNPACK_LEN:
        case ND_ARRAY:
        case ND_TUPLE:
        case ND_DICTLIT:
        case ND_ARROW_L:
        case ND_ARROW_R:
            return false;
        case ND_FUNCALL: {
            int nargs = 0;
            for (Node* a = node->args; a; a = a->next) {
                nargs++;
            }
            int i = 0;
            for (Node* a = node->args; a; a = a->next, i++) {
                if (!call_arg_slot_kind(node, i, nargs, true)
                        && expr_has_free_placeholder(a)) {
                    return true;
                }
            }
            if (!lift_is_builtin_print(node)) {
                for (Node* na = node->named_args; na; na = na->next) {
                    if (expr_has_free_placeholder(na)) {
                        return true;
                    }
                }
            }
            return false;
        }
        case ND_MCALL:
        case ND_VCALL: {
            if (expr_has_free_placeholder(node->left_child)) {
                return true;
            }
            int nargs = 0;
            for (Node* a = node->args; a; a = a->next) {
                nargs++;
            }
            int i = 0;
            for (Node* a = node->args; a; a = a->next, i++) {
                if (!call_arg_slot_kind(node, i, nargs, true)
                        && expr_has_free_placeholder(a)) {
                    return true;
                }
            }
            return false;
        }
        default: {
            Node* children[] = {
                node->left_child, node->right_child, node->cond, node->then, node->els,
                node->init, node->inc, node->body, node->args, node->named_args,
                node->unpack_stmt
            };
            for (size_t i = 0; i < sizeof(children) / sizeof(*children); i++) {
                for (Node* c = children[i]; c; c = c->next) {
                    if (expr_has_free_placeholder(c)) {
                        return true;
                    }
                }
            }
            return false;
        }
    }
}

typedef struct {
    int old_off;
    int new_off;
} LiftSlotMap;

typedef struct {
    int max_index;
    int next_off;
    LiftSlotMap* slot_map;
    int slot_map_len;
    int slot_map_cap;
    Capture* captures;
    int ncaptures;
    Node* invalid_ph;
    Node* mixed_var;
    Node* assign_node;
    Node* nested_ph;
} LiftCtx;

static int lift_alloc_slots(LiftCtx* ctx, int count) {
    int off = ctx->next_off;
    ctx->next_off = layout_frame_offset_after(ctx->next_off, count);
    return off;
}

static void lift_map_slot(LiftCtx* ctx, int old_off, int new_off) {
    for (int i = 0; i < ctx->slot_map_len; i++) {
        if (ctx->slot_map[i].old_off == old_off) {
            ctx->slot_map[i].new_off = new_off;
            return;
        }
    }
    if (ctx->slot_map_len == ctx->slot_map_cap) {
        ctx->slot_map_cap = ctx->slot_map_cap ? ctx->slot_map_cap * 2 : 16;
        ctx->slot_map = realloc(ctx->slot_map, (size_t)ctx->slot_map_cap * sizeof(LiftSlotMap));
    }
    ctx->slot_map[ctx->slot_map_len].old_off = old_off;
    ctx->slot_map[ctx->slot_map_len].new_off = new_off;
    ctx->slot_map_len++;
}

static int lift_find_mapped_slot(LiftCtx* ctx, int old_off) {
    for (int i = 0; i < ctx->slot_map_len; i++) {
        if (ctx->slot_map[i].old_off == old_off) {
            return ctx->slot_map[i].new_off;
        }
    }
    return 0;
}

static Capture* lift_add_capture(LiftCtx* ctx, char* name, int len, int src_offset,
                                 bool src_is_env, Capture* src_cap) {
    for (Capture* c = ctx->captures; c; c = c->next) {
        if (c->src_is_env == src_is_env && c->src_offset == src_offset) {
            return c;
        }
    }
    Capture* c = calloc(1, sizeof(Capture));
    c->name = name;
    c->len = len;
    c->src_offset = src_offset;
    c->src_is_env = src_is_env;
    c->src_cap = src_cap;
    c->env_offset = layout_capture_offset(ctx->ncaptures);
    c->env_byte_offset = c->env_offset;
    c->restricted = src_cap && src_cap->restricted;
    c->refs = 1;
    ctx->ncaptures++;
    c->next = ctx->captures;
    ctx->captures = c;
    return c;
}

static void lift_scan_node(Node* n, LiftCtx* ctx, bool in_chain_body);

static void lift_scan_list(Node* list, LiftCtx* ctx, bool in_chain_body) {
    for (Node* c = list; c; c = c->next) {
        lift_scan_node(c, ctx, in_chain_body);
    }
}

static void lift_scan_node(Node* n, LiftCtx* ctx, bool in_chain_body) {
    if (!n || n->kind == ND_LAMBDA) {
        return;
    }
    if (n->kind == ND_PLACEHOLDER) {
        if (n->val >= 1 && n->val <= 6) {
            if (n->val > ctx->max_index) {
                ctx->max_index = n->val;
            }
        } else if (!ctx->invalid_ph) {
            ctx->invalid_ph = n;
        }
        return;
    }
    if (n->kind == ND_LVAR || n->kind == ND_GVAR || n->kind == ND_CAPVAR) {
        if (is_placeholder_var_name(n->name, n->len) && !ctx->mixed_var) {
            ctx->mixed_var = n;
        }
        return;
    }
    if (n->kind == ND_ASSIGN) {
        bool synthetic_chain = in_chain_body && !n->tok && n->left_child
            && n->left_child->kind == ND_LVAR && !n->left_child->name;
        if (!synthetic_chain && !ctx->assign_node) {
            ctx->assign_node = n;
        }
        lift_scan_node(n->left_child, ctx, false);
        lift_scan_node(n->right_child, ctx, false);
        return;
    }
    if (n->kind == ND_MULTIASSIGN) {
        if (!n->loop_unpack && !ctx->assign_node) {
            ctx->assign_node = n;
        }
        lift_scan_list(n->body, ctx, false);
        lift_scan_list(n->args, ctx, false);
        return;
    }
    if (n->kind == ND_EXCHANGE) {
        if (!ctx->assign_node) {
            ctx->assign_node = n;
        }
        lift_scan_node(n->left_child, ctx, false);
        lift_scan_node(n->right_child, ctx, false);
        return;
    }
    if (n->kind == ND_CHAIN) {
        lift_scan_node(n->left_child, ctx, false);
        lift_scan_list(n->body, ctx, true);
        return;
    }
    if (n->kind == ND_COMPREHENSION) {
        // ループ変数宣言部（left_child / unpack_stmt）の破棄 `_` は混在対象外
        lift_scan_node(n->init, ctx, false);
        lift_scan_node(n->right_child, ctx, false);
        lift_scan_list(n->cond, ctx, false);
        return;
    }
    if (lift_is_builtin_print(n)) {
        lift_scan_list(n->args, ctx, false);
        for (Node* na = n->named_args; na; na = na->next) {
            if (lift_is_print_named_arg(na)) {
                lift_scan_node(na->right_child, ctx, false);
            } else {
                lift_scan_node(na, ctx, false);
            }
        }
        return;
    }
    if (n->kind == ND_FUNCALL || n->kind == ND_MCALL || n->kind == ND_VCALL) {
        if (n->kind != ND_FUNCALL) {
            lift_scan_node(n->left_child, ctx, false);
        }
        int nargs = 0;
        for (Node* a = n->args; a; a = a->next) {
            nargs++;
        }
        int i = 0;
        for (Node* a = n->args; a; a = a->next, i++) {
            if (a->kind != ND_LAMBDA && call_arg_slot_kind(n, i, nargs, false)
                    && expr_has_placeholder(a) && !ctx->nested_ph) {
                ctx->nested_ph = a;
            }
            lift_scan_node(a, ctx, false);
        }
        lift_scan_list(n->named_args, ctx, false);
        return;
    }
    lift_scan_node(n->left_child, ctx, in_chain_body);
    lift_scan_node(n->right_child, ctx, in_chain_body);
    lift_scan_node(n->cond, ctx, false);
    lift_scan_node(n->then, ctx, false);
    lift_scan_node(n->els, ctx, false);
    lift_scan_node(n->init, ctx, false);
    lift_scan_node(n->inc, ctx, false);
    lift_scan_list(n->body, ctx, false);
    lift_scan_list(n->args, ctx, false);
    lift_scan_list(n->named_args, ctx, false);
    lift_scan_node(n->unpack_stmt, ctx, false);
}

static void lift_map_unpack_leaves(Node* t, LiftCtx* ctx) {
    for (; t; t = t->next) {
        if (t->kind == ND_TGROUP) {
            lift_map_unpack_leaves(t->body, ctx);
        } else if (t->kind == ND_LVAR && t->offset > 0) {
            int new_off = lift_alloc_slots(ctx, 1);
            lift_map_slot(ctx, t->offset, new_off);
            t->offset = new_off;
        }
    }
}

static void lift_rewrite_node(Node* n, LiftCtx* ctx);

static void lift_rewrite_list(Node* list, LiftCtx* ctx) {
    for (Node* c = list; c; c = c->next) {
        lift_rewrite_node(c, ctx);
    }
}

static void lift_rewrite_node(Node* n, LiftCtx* ctx) {
    if (!n) {
        return;
    }
    if (n->kind == ND_LAMBDA) {
        // 内側に既に存在するラムダの捕捉を、新プレースホルダラムダ経由の
        // 推移的捕捉（または新ラムダ内の内包表記ループ変数への直接捕捉）へ再結線する
        if (n->func) {
            for (Capture* ic = n->func->captures; ic; ic = ic->next) {
                if (!ic->src_is_env) {
                    int mapped = lift_find_mapped_slot(ctx, ic->src_offset);
                    if (mapped > 0) {
                        ic->src_offset = mapped;
                    } else {
                        Capture* nc = lift_add_capture(ctx, ic->name, ic->len,
                                                       ic->src_offset, false, NULL);
                        if (ic->by_ref) {
                            nc->by_ref = true;
                        }
                        ic->src_is_env = true;
                        ic->src_offset = nc->env_offset;
                        ic->src_cap = nc;
                    }
                } else if (ic->src_cap) {
                    Capture* nc = lift_add_capture(ctx, ic->name, ic->len,
                                                   ic->src_cap->env_offset, true, ic->src_cap);
                    if (ic->by_ref) {
                        nc->by_ref = true;
                    }
                    ic->src_offset = nc->env_offset;
                    ic->src_cap = nc;
                }
            }
            n->captures = n->func->captures;
        }
        return;
    }
    if (n->kind == ND_PLACEHOLDER) {
        // tok と name/len は元の識別子トークンを指したまま保ち（LSP の
        // sem_is_ident_node と整合させるため）、仮引数スロットの ND_LVAR へ直す
        n->kind = ND_LVAR;
        n->offset = layout_param_offset(n->val - 1);
        n->val = 0;
        return;
    }
    if (n->kind == ND_LVAR) {
        int mapped = lift_find_mapped_slot(ctx, n->offset);
        if (mapped > 0) {
            n->offset = mapped;
            return;
        }
        // 外側関数のローカル変数を捕捉へ変換する。
        // 外側で未定義の暗黙読み（前方グローバル・0引数 enum バリアント・
        // 本当の未定義変数）は捕捉せず ND_GVAR へ寄せて check_node に委ねる
        int slot = layout_frame_slot_index(n->offset);
        bool is_param = current_fn && slot >= 1 && slot <= current_fn->nparams;
        if (n->name && current_fn && !is_param
                && !def_find_offset(current_local_defs(), n->offset)) {
            n->kind = ND_GVAR;
            n->offset = 0;
            return;
        }
        Capture* c = lift_add_capture(ctx, n->name, n->len, n->offset, false, NULL);
        n->kind = ND_CAPVAR;
        n->offset = c->env_offset;
        return;
    }
    if (n->kind == ND_CAPVAR) {
        Capture* parent_cap = NULL;
        for (Capture* c = current_captures; c; c = c->next) {
            if (c->env_offset == n->offset) {
                parent_cap = c;
                break;
            }
        }
        if (parent_cap) {
            if (parent_cap->restricted) {
                error_node(n, "ラムダから`%.*s`は呼べません（外の変数を`rw`で借りる関数は、ラムダに入れられません）",
                           parent_cap->len, parent_cap->name);
            }
            Capture* c = lift_add_capture(ctx, parent_cap->name, parent_cap->len,
                                          parent_cap->env_offset, true, parent_cap);
            n->offset = c->env_offset;
        }
        return;
    }
    if (n->kind == ND_FUNCALL && n->offset > 0) {
        // min / max の投機的一時スロット 2 枠
        n->offset = lift_alloc_slots(ctx, 2);
    } else if (n->kind == ND_INDEX && n->offset > 0) {
        n->offset = lift_alloc_slots(ctx, 1);
    } else if (n->kind == ND_SLICE && n->offset > 0) {
        n->offset = lift_alloc_slots(ctx, 3);
    } else if (n->kind == ND_SAFEIDX && n->offset > 0) {
        n->offset = lift_alloc_slots(ctx, 1 + n->array_len * 10);
    } else if (n->kind == ND_ARRAY && n->offset > 0) {
        n->offset = lift_alloc_slots(ctx, n->array_len + 2);
    } else if (n->kind == ND_CHAIN && n->offset > 0) {
        int new_off = lift_alloc_slots(ctx, 2);
        lift_map_slot(ctx, n->offset, new_off);
        lift_map_slot(ctx, layout_next_frame_offset(n->offset), layout_next_frame_offset(new_off));
        n->offset = new_off;
    } else if (n->kind == ND_COMPREHENSION) {
        // 反復対象を先に処理してから、内包表記固有スロットを新ラムダ内へ再割当てする
        lift_rewrite_node(n->init, ctx);
        if (n->left_child && n->left_child->kind == ND_LVAR && n->left_child->offset > 0) {
            int new_off = lift_alloc_slots(ctx, 1);
            lift_map_slot(ctx, n->left_child->offset, new_off);
            n->left_child->offset = new_off;
        }
        if (n->unpack_stmt) {
            lift_map_unpack_leaves(n->unpack_stmt->body, ctx);
            if (n->unpack_stmt->offset > 0) {
                n->unpack_stmt->offset = lift_alloc_slots(ctx, 2);
            }
            if (n->unpack_stmt->save_offset > 0) {
                n->unpack_stmt->save_offset = lift_alloc_slots(ctx, 2);
            }
            lift_rewrite_list(n->unpack_stmt->args, ctx);
        }
        if (n->offset > 0) {
            n->offset = lift_alloc_slots(ctx, 1);
        }
        if (n->val > 0) {
            n->val = lift_alloc_slots(ctx, 1);
        }
        lift_rewrite_node(n->right_child, ctx);
        lift_rewrite_list(n->cond, ctx);
        return;
    }
    if (lift_is_builtin_print(n)) {
        lift_rewrite_list(n->args, ctx);
        for (Node* na = n->named_args; na; na = na->next) {
            if (lift_is_print_named_arg(na)) {
                lift_rewrite_node(na->right_child, ctx);
            } else {
                lift_rewrite_node(na, ctx);
            }
        }
        return;
    }
    lift_rewrite_node(n->left_child, ctx);
    lift_rewrite_node(n->right_child, ctx);
    lift_rewrite_node(n->cond, ctx);
    lift_rewrite_node(n->then, ctx);
    lift_rewrite_node(n->els, ctx);
    lift_rewrite_node(n->init, ctx);
    lift_rewrite_node(n->inc, ctx);
    lift_rewrite_list(n->body, ctx);
    lift_rewrite_list(n->args, ctx);
    lift_rewrite_list(n->named_args, ctx);
    lift_rewrite_node(n->unpack_stmt, ctx);
}

// プレースホルダを含む式ノード node をその場で ND_LAMBDA へ書き換える。
// エラーでリフトできなかった場合は false を返す
static bool lift_placeholder_lambda(Node* node) {
    LiftCtx ctx = {};
    lift_scan_node(node, &ctx, false);
    if (ctx.invalid_ph) {
        error_node(ctx.invalid_ph,
            "プレースホルダは`_`と`_1`から`_6`までです（`%.*s`は使えません）",
            ctx.invalid_ph->len, ctx.invalid_ph->name);
        return false;
    }
    if (ctx.nested_ph) {
        error_node(ctx.nested_ph,
            "プレースホルダラムダは入れ子にできません（外側を `x => ...` のように `=>` で書いてください。例: `xss.map(xs => xs.map(_ + 1))`）");
        return false;
    }
    if (ctx.mixed_var) {
        error_node(ctx.mixed_var,
            "変数`%.*s`とプレースホルダが混ざっています（プレースホルダラムダの中では`_` / `_1` .. `_6`は引数を指すため、同名の変数は名前を変えてください）",
            ctx.mixed_var->len, ctx.mixed_var->name);
        return false;
    }
    if (ctx.assign_node) {
        error_node(ctx.assign_node,
            "プレースホルダラムダの中では代入できません（`x => ...` や `x =>:` を使ってください）");
        return false;
    }
    if (ctx.max_index <= 0) {
        return false;
    }
    ctx.next_off = layout_frame_slot_offset(ctx.max_index + 1);
    Node* body_expr = malloc(sizeof(Node));
    *body_expr = *node;
    body_expr->next = NULL;
    lift_rewrite_node(body_expr, &ctx);
    free(ctx.slot_map);

    static int ph_lambda_counter = 0;
    Function* fn = calloc(1, sizeof(Function));
    char* name = malloc(48);
    snprintf(name, 48, "__ph_lambda_%d", ph_lambda_counter++);
    fn->name = name;
    fn->len = (int)strlen(name);
    fn->is_lambda = true;
    fn->lambda_expr_body = true;
    fn->is_placeholder = true;
    fn->from_prelude = current_fn ? current_fn->from_prelude : false;
    fn->src_file = current_fn ? current_fn->src_file : NULL;
    fn->nparams = ctx.max_index;
    Node* ret = create_node(ND_RETURN);
    ret->tok = node->tok;
    ret->left_child = body_expr;
    fn->body = ret;
    fn->captures = ctx.captures;
    fn->env_offset = ctx.next_off;
    fn->stack_size = layout_align_frame_bytes(fn->env_offset);

    Function* tail = functions;
    while (tail->next) {
        tail = tail->next;
    }
    tail->next = fn;
    fn_index_add(fn);

    Node* saved_next = node->next;
    Token* saved_tok = node->tok;
    char* saved_debug_label = node->debug_label;
    int saved_debug_label_len = node->debug_label_len;
    memset(node, 0, sizeof(Node));
    node->kind = ND_LAMBDA;
    node->func = fn;
    node->name = fn->name;
    node->len = fn->len;
    node->captures = fn->captures;
    node->tok = saved_tok;
    node->debug_label = saved_debug_label;
    node->debug_label_len = saved_debug_label_len;
    node->next = saved_next;
    return true;
}


// 借用ループ変数を付け替えうる文は、本体の直後に書き戻しを実行する。
// 参照だけを格納する文は、タプルの成分の場所にも書くので、読みとして
// 型を付けて検査済みにする
static Type* check_loop_writeback(Node* node) {
    Lowering lw;
    place_init(&lw);
    Node* body = create_node(node->kind);
    *body = *node;
    body->next = NULL;
    body->loop_wb = NULL;
    lw.post = node->loop_wb;
    Type* expected = expected_type;
    expected_type = NULL;
    for (Node* s = lw.post; s; s = s->next) {
        if (s->no_bind_copy) {
            s->type = check_node(s->left_child);
            check_node(s->right_child);
            s->transfer_kind = TRANSFER_BORROW;
            s->place_done = true;
        }
    }
    expected_type = expected;
    return place_finish(node, &lw, body);
}

Type* check_node(Node* node) {
    if (!node) {
        return &ty_unknown;
    }
    if (node->place_done) {
        expected_type = NULL;
        return node->type;
    }
    if (node->loop_wb) {
        return check_loop_writeback(node);
    }
    // 期待型が関数型のスロット、または期待型なし位置で自由プレースホルダを含む式は、
    // ここで式全体を ND_LAMBDA へリフトしてから通常の check_lambda へ流す
    Type* raw_expected = expected_type;
    bool should_lift = false;
    if (node->kind != ND_LAMBDA) {
        if (raw_expected && raw_expected->kind == TY_FUNC) {
            should_lift = expr_has_placeholder(node);
        } else {
            should_lift = expr_has_free_placeholder(node);
        }
    }
    if (should_lift) {
        expected_type = NULL;
        if (!lift_placeholder_lambda(node)) {
            node->type = &ty_unknown;
            return &ty_unknown;
        }
        expected_type = raw_expected;
    }
    // 期待型は直属のラムダ・配列リテラル・構築（関数呼び出し）だけが
    // 受け取り、それ以外へは漏らさない
    Type* my_expected = NULL;
    if (node->kind == ND_CONDITIONAL || node->kind == ND_LAMBDA || node->kind == ND_ARRAY || node->kind == ND_FUNCALL || node->kind == ND_SLICE || node->kind == ND_FUNCREF || node->kind == ND_COMPREHENSION || node->kind == ND_NEWARRAY || node->kind == ND_TUPLE || node->kind == ND_DICTLIT || node->kind == ND_MEMBER || node->kind == ND_MCALL || node->kind == ND_INPUT || node->kind == ND_LVAR || node->kind == ND_GVAR) {
        my_expected = expected_type;
    }
    expected_type = NULL;
    Type* result = &ty_unknown;
    switch (node->kind) {
        case ND_NUM:
            result = &ty_int;
            break;
        case ND_BOOL:
            result = bool_type();
            break;
        case ND_LVAR:
            // 格下げされて `main` のローカルになった変数の定義前参照
            if (node->name && node->tok && node->tok->global_bound_by) {
                error_undef(node);
                break;
            }
            result = tc_slot_type(layout_frame_slot_index(node->offset));
            if (!result) {
                // 型が付いていない読み取りは、定義済みかを確認する。
                //内部スロット（名前なし）と引数
                // （offset が引数の範囲）は対象外
                int slot = layout_frame_slot_index(node->offset);
                bool is_param = current_fn && slot >= 1 && slot <= current_fn->nparams;
                if (node->name && current_fn && !is_param
                        && !def_find_offset(current_local_defs(), node->offset)) {
                    if (def_find(&global_defs, node->name, node->len)
                            && !(node->tok && node->tok->global_bound_by)) {
                        // パース時点では後方のトップレベル代入が見えず
                        // ローカルとして解釈された、定義済みグローバル
                        // の前方参照。グローバル変数として読み直す
                        node->kind = ND_GVAR;
                        result = find_global_type(node);
                        break;
                    }
                    Class* eklass = NULL;
                    EnumVariant* ev = find_any_enum_variant(node->name, node->len, &eklass);
                    if (ev && ev->npayload == 0) {
                        result = build_enum_make(node, eklass, ev, 0, NULL, my_expected);
                        break;
                    }
                    error_undef(node);
                }
                result = &ty_unknown;
            }
            break;
        case ND_CAPVAR: {
            result = &ty_unknown;
            for (Capture* c = current_captures; c; c = c->next) {
                if (c->env_offset == node->offset) {
                    result = c->type ? c->type : &ty_unknown;
                    break;
                }
            }
            break;
        }
        case ND_FUNCREF:
            result = check_funcref(node, my_expected);
            break;
        case ND_LAMBDA:
            result = check_lambda(node, my_expected);
            break;
        case ND_VCALL:
            result = check_vcall(node);
            break;
        case ND_BINOP:
            result = check_binop(node);
            break;
        case ND_ARROW_L:
        case ND_ARROW_R:
            result = check_arrow(node);
            break;
        case ND_EXCHANGE:
            result = check_exchange(node);
            break;
        case ND_EXCHANGE_SLOTS:
        case ND_CASE_RESET:
            result = &ty_void;
            break;
        case ND_ASSIGN:
            result = check_assign(node);
            break;
        case ND_GVAR:
            // どこでも代入されていない名前の読み取りはエラー。
            // 合成ノード（名前なし）は対象外
            if (node->name && node->tok && node->tok->global_bound_by) {
                error_undef(node);
            } else if (node->name && !def_find(&global_defs, node->name, node->len)) {
                Class* eklass = NULL;
                EnumVariant* ev = find_any_enum_variant(node->name, node->len, &eklass);
                if (ev && ev->npayload == 0) {
                    result = build_enum_make(node, eklass, ev, 0, NULL, my_expected);
                    break;
                }
                error_undef(node);
            }
            result = find_global_type(node);
            break;
        case ND_UNARY: {
            // `&` の対象は左辺値として検査するため、read-through
            // を融合しない（対象は従来どおり一時コピー
            // の要素として扱う）
            if (node->op.unop == OP_ADDR) {
                tc_read_fusion_suppress++;
            }
            Type* operand = check_node(node->left_child);
            if (node->op.unop == OP_ADDR) {
                tc_read_fusion_suppress--;
            }
            if (node->op.unop == OP_BITNOT) {
                // ビット反転は int だけ
                if (operand->kind != TY_INT && operand->kind != TY_UNKNOWN
                        && operand->kind != TY_VAR) {
                    error_node(node, "`~`は`int`にだけ使えますが、`%s`が指定されています", type_text(operand));
                    result = &ty_unknown;
                } else {
                    result = &ty_int;
                }
            } else if (node->op.unop == OP_POPCOUNT || node->op.unop == OP_CTZ
                    || node->op.unop == OP_CTZNZ) {
                // 型検査が int のメソッド呼び出しから作る。再検査でも int のまま
                result = &ty_int;
            } else if (node->op.unop == OP_NOT) {
                // `!` の被演算子は真理値として解釈する
                node->left_child = boolify(node->left_child, operand);
                result = bool_type();
            } else if (node->op.unop == OP_ADDR) {
                // `&` の対象は左辺値（変数・要素・フィールド）だけ。
                // それ以外は codegen が内部エラーで落ちていたため、
                // ここで位置つきエラーにする。子は検査済み
                // なので、添え字が __getitem__ 呼び出しへ書き換わる
                // クラス（Dict 等）の要素も対象外として弾ける
                Node* target = node->left_child;
                reject_unmarked_write(current_fn, target, node);
                bool lvalue = target->kind == ND_LVAR || target->kind == ND_GVAR
                    || target->kind == ND_CAPVAR || target->kind == ND_INDEX
                    || (target->kind == ND_MEMBER && !target->func)
                    || (target->kind == ND_UNARY && target->op.unop == OP_DEREF);
                if (!lvalue) {
                    error_node(node, "`&`の対象は変数・要素・フィールドでなければなりません");
                }
                // 借用引数: 借りた引数とその要素のアドレスは
                // 取れない。ro は仕様。rw も、呼び出し側のスロットや
                // 配列を指すアドレスが逃げる経路を後段解析が追えない
                // ため、同じく禁止する（合成した borrow_addr は型検査の
                // 後付けなので、ここには来ない）
                if (place_borrow_kind(target) != BORROW_NONE) {
                    Node* root = place_root(target);
                    error_node(node, "借用引数`%.*s`のアドレスは取れません", root->len, root->name);
                }
                keep_place_tuple_box(target);
                result = addr_type(operand);
            } else if (node->op.unop == OP_DEREF) {
                // `*` の対象はアドレスだけ。型不明と型変数は
                // 従来どおり緩く通す（無注釈パラメータ経由の逃げ道の
                // 利用がここに懸かっている）。型が確定していて
                // アドレスでない値への `*` は位置つきエラー
                if (operand->kind == TY_ADDR) {
                    result = operand->elem ? operand->elem : &ty_unknown;
                } else if (operand->kind == TY_UNKNOWN || operand->kind == TY_VAR) {
                    result = &ty_unknown;
                } else {
                    error_node(node, "`*`にはアドレスが必要ですが、`%s`が指定されています", type_text(operand));
                    result = &ty_unknown;
                }
            }
            break;
        }
        case ND_FUNCALL:
            result = check_funcall(node, my_expected);
            break;
        case ND_ARRAY:
            result = check_arraylit(node, my_expected);
            break;
        case ND_TUPLE:
            result = check_tuplelit(node, my_expected);
            break;
        case ND_DICTLIT:
            result = check_dictlit(node, my_expected);
            break;
        case ND_TINDEX:
            // タプルの定数添え字。型検査の書き換えが
            // 作る検査済みの形なので、確定済みの型をそのまま返す
            result = node->type ? node->type : &ty_unknown;
            break;
        case ND_TCOPY:
        case ND_TBOX: {
            // タプルの束縛コピーおよび箱詰め
            Type* ct = check_node(node->left_child);
            result = node->type ? node->type : ct;
            break;
        }
        case ND_NEWARRAY: {
            Type* fill = check_node(node->left_child);
            reject_void_value(node->left_child, fill);
            Type* len = check_node(node->right_child);
            if (len->kind != TY_UNKNOWN && len->kind != TY_INT) {
                error_node(node->right_child, "長さには`int`が必要ですが、`%s`が指定されています", type_text(len));
            }
            result = array_type(fill);
            // 期待型が [char] で fill が int なら、要素は1バイト格納
            // になる: `x: [char] = [0; n]`
            if (my_expected && my_expected->kind == TY_ARRAY
                    && my_expected->elem
                    && (my_expected->elem->kind == TY_CHAR
                        || my_expected->elem->kind == TY_I32
                        || my_expected->elem->kind == TY_U8)
                    && fill->kind == TY_INT) {
                result = my_expected;
            }
            // 期待型が [inf] で fill が int なら、fill を広げて要素型を
            // inf にする: `x: [inf] = [0; n]`
            if (my_expected && my_expected->kind == TY_ARRAY
                    && is_inf_type(my_expected->elem)
                    && fill->kind == TY_INT) {
                node->left_child = widen_to_inf(node->left_child);
                result = my_expected;
            }
            break;
        }
        case ND_COPY:
        case ND_VCOPY:
            // 束縛コピーは束縛地点の検査の最後に挿入されるため、通常は
            // ここへ来ない。再検査の経路でも子の型をそのまま返す
            result = check_node(node->left_child);
            break;
        case ND_ENUM_MAKE:
        case ND_ENUM_TAG:
        case ND_ENUM_FIELD:
            result = node->type ? node->type : &ty_unknown;
            break;
        case ND_MATCH:
            result = check_match(node);
            break;
        case ND_MINMAX:
            // 専用ノードは check_minmax の書き換えで生まれ、通常は
            // ここへ来ない。再検査の経路でも確定済みの要素型を
            // そのまま返す
            result = node->type ? node->type : &ty_unknown;
            break;
        case ND_RANGESUM:
            // 専用ノードは check_rangesum の書き換えで生まれ、通常は
            // ここへ来ない。再検査の経路でも確定済みの型を返す
            // （区間和は int、番兵化の包みは対象の型）
            result = node->val >= 3 && node->type ? node->type : &ty_int;
            break;
        case ND_POW:
            // 専用ノードは check_binop_rest の書き換えで生まれ、
            // 通常はここへ来ない（ND_MINMAX と同じ）
            result = node->type ? node->type : &ty_unknown;
            break;
        case ND_INFLIT:
            result = &ty_inf;
            break;
        case ND_FLOAT:
            result = &ty_float;
            break;
        case ND_FLOP:
            result = node->type ? node->type : &ty_float;
            break;
        case ND_TOFLOAT:
            check_node(node->left_child);
            result = &ty_float;
            break;
        case ND_SATOP:
            // 専用ノードは check_binop_rest の書き換えで生まれ、
            // 通常はここへ来ない（ND_POW と同じ）
            result = node->type ? node->type : &ty_inf;
            break;
        case ND_WIDEN:
            // int → inf の変換。子は int の前提で検査する
            check_node(node->left_child);
            result = &ty_inf;
            break;
        case ND_TOINT:
            // inf → int の明示変換。値はそのまま
            check_node(node->left_child);
            result = &ty_int;
            break;
        case ND_INDEX:
            result = check_index(node);
            break;
        case ND_SLICE:
            // スライスは境界を正規化した `__slice__` 呼び出しへ
            // 書き換わる
            result = check_slice(node, my_expected);
            break;
        case ND_FSTR:
            // f-string は `__str__` 変換と str の `+` の連鎖へ
            // 書き換わる
            result = check_fstr(node);
            break;
        case ND_SAFEIDX: {
            // 安全添え字の単独形は「全段とも範囲内か」の bool。
            //比較の被演算子の形は check_binop が
            // 先回りして check_safe_cmp で処理する
            Node* guard;
            Node* value;
            build_safe_parts(node, &guard, &value);
            Node* replacement = guard ? guard : value;
            Type* rt = guard ? bool_type() : replacement->type;
            Node* nxt = node->next;
            *node = *replacement;
            node->next = nxt;
            result = rt;
            break;
        }
        case ND_INPUT_CONSTRAINT:
            if (node->left_child) {
                Type* array = check_node(node->left_child);
                if (array->kind != TY_ARRAY || array->elem->kind != TY_INT) {
                    error_node(node->left_child, "all の対象には整数配列が必要です");
                }
            }
            for (Node* cmp = node->body; cmp; cmp = cmp->next) {
                Node* operands[] = {cmp->left_child, cmp->right_child};
                for (int i = 0; i < 2; i++) {
                    Node* operand = operands[i];
                    Type* type = check_node(operand);
                    if (operand->kind == ND_LEN && operand->left_child->type->kind != TY_ARRAY) {
                        error_node(operand, "制約の .len には組込み配列が必要です");
                    }
                    if (type->kind != TY_INT) {
                        error_node(operand, "制約の比較には整数が必要です");
                    }
                }
            }
            break;
        case ND_CONSTRAINT_VALUE:
            result = &ty_int;
            break;
        case ND_LEN:
            check_node(node->left_child);
            result = &ty_int;
            break;
        case ND_UNPACK_LEN:
            // 分解代入の配列長チェック: 配列を検査する
            // だけの文。値は使われない
            check_node(node->left_child);
            result = &ty_int;
            break;
        case ND_BLOCK:
            for (Node* cur = node->body; cur; cur = cur->next) {
                check_node(cur);
            }
            // 値を持つ合成ブロック（書き戻し・融合・射影の書き換え
            // 等）は型を記録してある。再検査の文脈（添え字の基底
            // として代入側から辿られる等）でもその型を返す。
            // パース由来の文ブロックは型が付いていないため従来どおり
            if (node->type) {
                result = node->type;
            }
            break;
        case ND_CONDITIONAL:
            result = check_conditional(node, my_expected);
            break;
        case ND_IF: {
            check_node(node->cond);
            // 条件は真理値として解釈する
            node->cond = boolify(node->cond, node->cond->type);
            // 初期化前捕捉の検査: 分岐の中でだけ代入
            // される変数は、合流点では初期化済みにしない。戻らない
            // 腕がある場合は、残りの腕の状態が合流点の状態になる
            TcAssigned pre = tc_assigned_snapshot();
            check_node(node->then);
            bool then_falls = seq_falls_through(node->then);
            TcAssigned then_state = tc_assigned_snapshot();
            tc_assigned_restore(pre);
            check_node(node->els);
            bool els_falls = node->els ? seq_falls_through(node->els) : true;
            if (then_falls && !els_falls) {
                tc_assigned_restore(then_state);
            } else {
                if (then_falls || !els_falls) {
                    tc_assigned_intersect(then_state);
                }
                free(then_state.bits);
            }
            break;
        }
        case ND_WHILE: {
            check_node(node->cond);
            node->cond = boolify(node->cond, node->cond->type);
            // 本体は1回も動かないかもしれないため、本体の中の代入は
            // ループの後では初期化済みにしない。条件の
            // 中の代入は少なくとも1回評価されるため残す
            TcAssigned pre = tc_assigned_snapshot();
            // C 形式 for の update（inc）は本体の後に走るが、本体が途中の
            // `continue` で抜けた場合の代入状態も含めて安全側に見るため、
            // 本体の前の状態で検査する
            TcAssigned pre_inc = node->inc ? tc_assigned_snapshot() : (TcAssigned){0};
            tc_loop_depth++;
            check_node(node->then);
            tc_loop_depth--;
            if (node->inc) {
                tc_assigned_restore(pre_inc);
                check_node(node->inc);
            }
            tc_assigned_restore(pre);
            break;
        }
        case ND_FOR: {
            // ループ変数（と分解の葉）は本体の中で初期化済み。
            // 本体の中の代入は、反復が空かもしれないため後へ残さない。
            //反復対象の式の代入は1回評価されるため、
            // 単純な代入形だけ後へ残す
            TcAssigned pre = tc_assigned_snapshot();
            tc_mark_assigned_target(node->left_child);
            if (node->unpack_stmt) {
                for (Node* t = node->unpack_stmt->body; t; t = t->next) {
                    tc_mark_assigned_target(t);
                }
            }
            Node* iter_assign = node->init && node->init->kind == ND_ASSIGN
                ? node->init->left_child : NULL;
            result = check_for(node);
            tc_assigned_restore(pre);
            if (iter_assign) {
                tc_mark_assigned_target(iter_assign);
            }
            break;
        }
        case ND_BREAK:
        case ND_CONTINUE: {
            // 深さの検証: ループの外では使えず、深さは
            // その時点の入れ子段数までに限る。関数の境界では
            // tc_loop_depth が 0 に戻っているため、外側のループへは
            // 結びつかない
            int depth = exit_depth_of(node);
            const char* kw = node->kind == ND_BREAK ? "break" : "continue";
            if (tc_loop_depth == 0) {
                error_node(node, "ループの外では`%s`を使えません", kw);
            } else if (depth > tc_loop_depth) {
                error_node(node, "`%s`の深さ%dは、ループの入れ子%d段を超えています", kw, depth, tc_loop_depth);
            }
            break;
        }
        case ND_COMPREHENSION: {
            // ループ変数は要素式・条件の中で初期化済み。内包表記の
            // 中の代入は、反復が空かもしれないため後へ残さない
            TcAssigned pre = tc_assigned_snapshot();
            tc_mark_assigned_target(node->left_child);
            if (node->unpack_stmt) {
                for (Node* t = node->unpack_stmt->body; t; t = t->next) {
                    tc_mark_assigned_target(t);
                }
            }
            Node* iter_assign = node->init && node->init->kind == ND_ASSIGN
                ? node->init->left_child : NULL;
            result = check_comprehension(node, my_expected);
            tc_assigned_restore(pre);
            if (iter_assign) {
                tc_mark_assigned_target(iter_assign);
            }
            break;
        }
        case ND_MULTIASSIGN:
            result = check_multiassign(node);
            break;
        case ND_CHAIN:
            result = check_chain(node);
            break;
        case ND_INPUT:
            result = check_input(node, my_expected);
            break;
        case ND_ASSERT:
            check_node(node->left_child);
            result = &ty_void;
            break;
        case ND_RETURN:
            result = check_return(node);
            break;
        case ND_MEMBER:
            result = check_member(node, my_expected);
            break;
        case ND_APPEND: {
            // 通常は check_mcall の書き換えで生まれ、ここへは来ない。
            // 再検査の経路でも、対象と引数の検証はやり直す
            Type* recv_ty = check_node(node->left_child);
            if (recv_ty->kind == TY_ARRAY) {
                result = check_append(node, recv_ty);
            } else {
                check_node(node->args);
                result = &ty_int;
            }
            break;
        }
        case ND_MCALL:
            result = check_mcall(node, my_expected);
            break;
        default:
            break;
    }
    dict_register_writes(node);
    node->type = result;
    return result;
}

static void check_init_complete(Class* klass, bool* assigned) {
    for (Field* f = klass->fields; f; f = f->next) {
        if (!assigned[layout_frame_slot_index(f->offset)]) {
            error_plain("クラス`%.*s`の`__init__`で、フィールド`%.*s`が初期化されていません", klass->len, klass->name, f->len, f->name);
        }
    }
}

static bool* copy_assigned(bool* assigned, int nfields) {
    bool* copy = malloc(nfields * sizeof(bool));
    memcpy(copy, assigned, nfields * sizeof(bool));
    return copy;
}

static bool check_init_stmts(Node* stmt, Class* klass, bool* assigned, int nfields);

static bool check_init_if(Node* n, Class* klass, bool* assigned, int nfields) {
    bool* then_set = copy_assigned(assigned, nfields);
    bool* else_set = copy_assigned(assigned, nfields);
    bool then_ends = check_init_stmts(n->then, klass, then_set, nfields);
    bool else_ends = n->els ? check_init_stmts(n->els, klass, else_set, nfields) : false;
    if (!then_ends && !else_ends) {
        for (int i = 0; i < nfields; i++) {
            assigned[i] = then_set[i] && else_set[i];
        }
    } else if (then_ends && !else_ends) {
        memcpy(assigned, else_set, nfields * sizeof(bool));
    } else if (!then_ends && else_ends) {
        memcpy(assigned, then_set, nfields * sizeof(bool));
    }
    free(then_set);
    free(else_set);
    return then_ends && else_ends;
}

// 代入文が self のフィールドへの代入なら、初期化済みに印を付ける
static void mark_init_assign(Node* assign, bool* assigned) {
    Node* lhs = assign->left_child;
    if (lhs && lhs->kind == ND_MEMBER && lhs->left_child
            && lhs->left_child->kind == ND_LVAR && lhs->left_child->offset == layout_param_offset(0)) {
        assigned[layout_frame_slot_index(lhs->offset)] = true;
    }
}

static bool check_init_stmt(Node* n, Class* klass, bool* assigned, int nfields) {
    switch (n->kind) {
        case ND_ASSIGN:
            mark_init_assign(n, assigned);
            return false;
        case ND_BLOCK:
            return check_init_stmts(n->body, klass, assigned, nfields);
        case ND_ASSERT:
            return false;
        case ND_RETURN:
            // return の値そのものが代入式の形（`return self.x = v;` や
            // 末尾書き換えで return になった末尾代入）では、代入が
            // 実行されてから return するので、初期化として数える
            if (n->left_child && n->left_child->kind == ND_ASSIGN) {
                mark_init_assign(n->left_child, assigned);
            }
            check_init_complete(klass, assigned);
            return true;
        case ND_BREAK:
        case ND_CONTINUE:
            return true;
        case ND_IF:
            return check_init_if(n, klass, assigned, nfields);
        case ND_WHILE: {
            bool* body_set = copy_assigned(assigned, nfields);
            check_init_stmts(n->body, klass, body_set, nfields);
            free(body_set);
            return false;
        }
        default:
            return false;
    }
}

static void check_init(Function* fn) {
    Class* klass = fn->klass;
    if (!klass->fields) {
        return;
    }
    // フィールドは宣言の逆順で、最大オフセットの先頭ワードまで追跡する。
    int nslots = layout_frame_slot_index(klass->fields->offset) + 1;
    bool* assigned = calloc(nslots, sizeof(bool));
    if (!check_init_stmts(fn->body, klass, assigned, nslots)) {
        check_init_complete(klass, assigned);
    }
    free(assigned);
}

static bool check_init_stmts(Node* stmt, Class* klass, bool* assigned, int nfields) {
    for (Node* n = stmt; n; n = n->next) {
        if (check_init_stmt(n, klass, assigned, nfields)) {
            return true;
        }
    }
    return false;
}

// ---- ブロックスコープのドロップ候補 ----
// 本体の全ノードを1回ずつ辿り、コールバックを呼ぶ汎用の歩行。
// next の鎖は反復で辿り、再帰は子フィールドだけに使う
static void walk_scope_rec(Node* node, PtrMap* vs, ScopeNodeFn fn, void* ctx) {
    for (Node* cur = node; cur; cur = cur->next) {
        if (ptr_map_get(vs, cur)) {
            continue;
        }
        ptr_map_put(vs, cur, cur);
        fn(cur, ctx);
        walk_scope_rec(cur->left_child, vs, fn, ctx);
        walk_scope_rec(cur->right_child, vs, fn, ctx);
        walk_scope_rec(cur->cond, vs, fn, ctx);
        walk_scope_rec(cur->then, vs, fn, ctx);
        walk_scope_rec(cur->els, vs, fn, ctx);
        walk_scope_rec(cur->init, vs, fn, ctx);
        walk_scope_rec(cur->inc, vs, fn, ctx);
        walk_scope_rec(cur->args, vs, fn, ctx);
        walk_scope_rec(cur->body, vs, fn, ctx);
    }
}

void walk_scope_nodes(Node* root, ScopeNodeFn fn, void* ctx) {
    PtrMap vs = {0};
    walk_scope_rec(root, &vs, fn, ctx);
    ptr_map_free(&vs);
}

// 呼び出しを含まず、何も書き換えない式か
static bool repeat_count_is_pure(Node* e) {
    switch (e->kind) {
        case ND_NUM: case ND_LVAR: case ND_GVAR: case ND_CAPVAR:
            return true;
        case ND_LEN: case ND_TINDEX: case ND_UNARY:
            return repeat_count_is_pure(e->left_child);
        case ND_MEMBER:
            return !e->func && repeat_count_is_pure(e->left_child);
        case ND_INDEX: case ND_BINOP:
            return repeat_count_is_pure(e->left_child) && repeat_count_is_pure(e->right_child);
        default:
            return false;
    }
}

// `[x] * n` を `[x; n]` へ書き換え、長さ1の一時配列と `__mul__` の呼び出しを省く。
// 対象は所有を持たないスカラー要素だけ。`[x] * n` は n より先に x を読むので、
// 順序が入れ替わっても同じになる場合（n が何も書き換えないか、x が定数）に限る。
// 型検査と範囲解析では乗算のままにして、定数添え字や期待型の検査に充填配列の
// 規則が適用されるのを防ぐ（`([7] * 0)[0]` はコンパイルエラーでなく実行時エラー）
static void rewrite_repeat_fill(Node* n, void* ctx) {
    (void)ctx;
    Function* f = n->kind == ND_MCALL ? n->func : NULL;
    if (!f || !f->from_prelude || f->len != 7 || memcmp(f->name, "__mul__", 7)) {
        return;
    }
    Node* list = n->left_child;
    Node* count = n->args;
    Type* t = n->type;
    if (list->kind != ND_ARRAY || list->array_len != 1 || !count || count->next
            || !count->type || count->type->kind != TY_INT
            || !t || t->kind != TY_ARRAY || !list->type || list->type->kind != TY_ARRAY) {
        return;
    }
    Type* e = t->elem;
    if ((e->kind != TY_INT && e->kind != TY_CHAR && e->kind != TY_FLOAT
            && e->kind != TY_I32 && e->kind != TY_U8 && !is_inf_type(e) && !is_bool_type(e))
            || !type_equals(e, list->type->elem)) {
        return;
    }
    Node* elem = list->body;
    long c, constant;
    // 定数の個数は、キャッシュ付きの3ワードのヘッダを含む確保サイズが
    // 符号付き64ビットに収まるものに限る
    if (const_int_value(count, &c) && c > INT64_MAX / layout_word_bytes() - 3) {
        return;
    }
    if (!repeat_count_is_pure(count) && !const_int_value(elem, &constant)
            && elem->kind != ND_BOOL && elem->kind != ND_FLOAT && elem->kind != ND_INFLIT) {
        return;
    }
    n->kind = ND_NEWARRAY;
    n->left_child = elem;
    n->right_child = count;
    n->args = NULL;
    n->func = NULL;
}

// 診断を終えた木を、解放の解析と生成に向けて整える。提出モードの debug() は
// 引数も評価しないので外す。残すと「呼び出しへ渡した値」と数えて解放されなくなる
static void lower_node(Node* n, void* ctx) {
    if (n->kind == ND_FUNCALL && n->debug_call && !spell_debug_mode) {
        n->args = NULL;
    }
    rewrite_repeat_fill(n, ctx);
}

// インライン対象タプルを返す呼び出し（通常関数・メソッド・
// 0引数メソッド・関数値/ラムダ）に、呼び出し側の受け皿となるフレーム上の
// 一時領域（temp_offset）を割り当てる。前方参照や未注釈再帰などで
// 呼び出し元の式が型不明のまま検査された場合は割り当てず、codegen 側の
// 箱詰めフォールバックに任せる
static Type* tc_call_inline_ret(Node* n) {
    if (!n) return NULL;
    Type* ret = NULL;
    if (n->kind == ND_FUNCALL) {
        if (n->klass || n->builtin || n->lit_id > 0 || (n->debug_call && !spell_debug_mode)) {
            return NULL;
        }
        if (n->func) ret = n->func->return_type;
    } else if (n->kind == ND_MCALL || (n->kind == ND_MEMBER && n->func)) {
        if (n->func) ret = n->func->return_type;
    } else if (n->kind == ND_VCALL) {
        Type* lt = n->left_child ? n->left_child->type : NULL;
        if (lt && lt->kind == TY_FUNC) ret = lt->func_ret;
    } else {
        return NULL;
    }
    if (!tuple_inline_eligible(ret)) return NULL;
    if (n->type && !tuple_inline_eligible(n->type)) return NULL;
    return ret;
}

static void alloc_inline_call_temps(Node* n) {
    if (!n) return;
    if (n->kind == ND_LAMBDA) {
        alloc_inline_call_temps(n->next);
        return;
    }
    if (n->kind == ND_FUNCALL && n->debug_call && !spell_debug_mode) {
        alloc_inline_call_temps(n->next);
        return;
    }
    if (!n->temp_offset) {
        Type* ret = tc_call_inline_ret(n);
        if (ret) {
            n->temp_offset = alloc_tuple_temp(ret);
        }
    }
    alloc_inline_call_temps(n->left_child);
    alloc_inline_call_temps(n->right_child);
    alloc_inline_call_temps(n->cond);
    alloc_inline_call_temps(n->then);
    alloc_inline_call_temps(n->els);
    alloc_inline_call_temps(n->init);
    alloc_inline_call_temps(n->inc);
    alloc_inline_call_temps(n->body);
    alloc_inline_call_temps(n->args);
    alloc_inline_call_temps(n->drop_frees);
    alloc_inline_call_temps(n->reresolve);
    alloc_inline_call_temps(n->next);
}

// 検査完了時点のスロット型表を参照し、型確定前に
// TY_UNKNOWN（または未知要素を含む型）で参照されたローカル変数が
// インライン対象タプルを含む型（fn(...) -> (int, int) や [(int, int)] 等）に
// 確定している経路を捕捉する
static void validate_unknown_local_reads(Node* n) {
    if (!n) return;
    if (n->kind == ND_FUNCALL && n->debug_call && !spell_debug_mode) {
        validate_unknown_local_reads(n->next);
        return;
    }
    if (n->kind == ND_LAMBDA) {
        for (Capture* c = n->captures; c; c = c->next) {
            if (c->src_is_env) continue;
            int slot = layout_frame_slot_index(c->src_offset);
            if (slot > 0 && tc_slot_type(slot)
                    && (!c->type || type_has_unknown(c->type))
                    && type_unsafe_for_unknown(tc_slot_type(slot))) {
                error_node(n, "インライン化対象タプルを含む型`%s`の変数が型確定前に捕捉されています。変数に型注釈を付けてください",
                    type_text(tc_slot_type(slot)));
            }
        }
        validate_unknown_local_reads(n->next);
        return;
    }
    if (n->kind == ND_LVAR) {
        int slot = layout_frame_slot_index(n->offset);
        if (slot > 0 && tc_slot_type(slot)
                && (!n->type || type_has_unknown(n->type))
                && type_unsafe_for_unknown(tc_slot_type(slot))) {
            error_node(n, "インライン化対象タプルを含む型`%s`の変数が型確定前に参照されています。変数に型注釈を付けてください",
                type_text(tc_slot_type(slot)));
        }
        validate_unknown_local_reads(n->next);
        return;
    }
    if (n->kind == ND_ASSIGN) {
        if (n->left_child && n->left_child->kind != ND_LVAR && n->left_child->kind != ND_GVAR) {
            validate_unknown_local_reads(n->left_child);
        }
        validate_unknown_local_reads(n->right_child);
        validate_unknown_local_reads(n->reresolve);
        validate_unknown_local_reads(n->next);
        return;
    }
    if (n->kind == ND_APPEND) {
        if (n->left_child && n->left_child->kind != ND_LVAR && n->left_child->kind != ND_GVAR) {
            validate_unknown_local_reads(n->left_child);
        }
        validate_unknown_local_reads(n->args);
        validate_unknown_local_reads(n->next);
        return;
    }
    if (n->kind == ND_LEN) {
        if (n->left_child && n->left_child->kind != ND_LVAR && n->left_child->kind != ND_GVAR) {
            validate_unknown_local_reads(n->left_child);
        }
        validate_unknown_local_reads(n->next);
        return;
    }
    validate_unknown_local_reads(n->left_child);
    validate_unknown_local_reads(n->right_child);
    validate_unknown_local_reads(n->cond);
    validate_unknown_local_reads(n->then);
    validate_unknown_local_reads(n->els);
    validate_unknown_local_reads(n->init);
    validate_unknown_local_reads(n->inc);
    validate_unknown_local_reads(n->body);
    validate_unknown_local_reads(n->args);
    validate_unknown_local_reads(n->drop_frees);
    validate_unknown_local_reads(n->reresolve);
    validate_unknown_local_reads(n->next);
}

// ローカル・一時スロット・インライン対象タプル引数の
// うちインライン対象タプル型のものへ、成分ワード分の拡張領域を確保する。
// 元の1ワードスロットには拡張領域のアドレスが入る（codegen のプロローグが
// ローカルは 0 初期化、引数は呼び出し側の領域からワード複写する）。
// あわせて、インライン対象タプルを返す呼び出しノードへ一時領域を割り当てる
static void collect_inline_locals(Function* fn) {
    validate_unknown_local_reads(fn->body);
    alloc_inline_call_temps(fn->body);
    fn->inline_locals = NULL;
    int nslots = tc_slots.ntypes > fn->nparams + 1 ? tc_slots.ntypes : fn->nparams + 1;
    for (int slot = 1; slot < nslots; slot++) {
        Type* t = NULL;
        // `rw` で貸すローカルは、1ワードの箱のまま持つ
        if (slot_marked(&fn->rw_borrowed, layout_frame_slot_offset(slot))) continue;
        if (slot <= fn->nparams) {
            if (!param_is_inline_tuple(fn, slot - 1)) continue;
            t = fn->param_types[slot - 1];
        } else {
            t = tc_slot_type(slot);
            if (!tuple_inline_eligible(t)) continue;
        }
        InlineLocal* il = calloc(1, sizeof(InlineLocal));
        il->slot_offset = layout_frame_slot_offset(slot);
        il->storage_offset = current_fn->tc_temp_next + (t->count - 1) * layout_word_bytes();
        for (int i = 0; i < t->count; i++) tc_temp_slot();
        il->type = t;
        il->next = fn->inline_locals;
        fn->inline_locals = il;
    }
}

// パースが付けた scope_vars のうち、配列型のものをドロップ候補
// （scope_cands）にする。スロット型表 が生きている間に呼ぶこと
static void collect_scope_cand_node(Node* node, void* ctx) {
    Function* fn = ctx;
    if (!node->scope_vars || node->scope_cands) {
        return;
    }
    for (ScopeVar* sv = node->scope_vars; sv; sv = sv->next) {
        int slot = layout_frame_slot_index(sv->offset);
        if (slot < 0) {
            continue;
        }
        // 借用引数: 引数スロットは所有でないため候補に
        // しない（通常は引数はスコープ変数にならないが、念のため）
        if (fn && slot >= 1 && slot - 1 < fn->nparams && slot - 1 < MAX_PARAMS
                && fn->param_borrow[slot - 1] != BORROW_NONE) {
            continue;
        }
        Type* t = tc_slot_type(slot);
        if (!t || (t->kind != TY_ARRAY && t->kind != TY_TUPLE && !is_str_type(t)
                && !type_is_enum_class(t)) || tuple_inline_eligible(t)) {
            continue;
        }
        DropVar* dv = calloc(1, sizeof(DropVar));
        dv->offset = sv->offset;
        dv->type = t;
        dv->next = node->scope_cands;
        node->scope_cands = dv;
    }
}

// 本体の検査終了時点で Drop の候補（配列型の引数と名前付きローカル）
// を fn へ控える。スロット型表 と定義一覧がこの関数のものを指して
// いる間に呼ぶこと。汚染判定と終了時ドロップ一覧の確定は後段解析
// （drop_analysis）が行う
static void snapshot_drop_candidates(Function* fn) {
    fn->drop_cands = NULL;
    // 引数: プロローグの束縛コピーで呼び出しが所有権を持つ。
    // メソッドの self（第0引数）は借用なので除く
    for (int i = 0; i < fn->nparams && i < MAX_PARAMS; i++) {
        if (fn->klass && i == 0) {
            continue;
        }
        // 借用引数: 呼び出し側の所有物なので解放しない。
        // ドロップ候補から外すことで、終了時ドロップ・付け替え
        // ドロップ・ムーブ元の全てから外れる
        if (fn->param_borrow[i] != BORROW_NONE) {
            continue;
        }
        Type* pt = fn->param_types[i];
        if (!pt || (pt->kind != TY_ARRAY && pt->kind != TY_TUPLE && !is_str_type(pt)
                && !type_is_enum_class(pt)) || tuple_inline_eligible(pt)) {
            continue;
        }
        DropVar* dv = calloc(1, sizeof(DropVar));
        dv->offset = layout_param_offset(i);
        dv->type = pt;
        dv->next = fn->drop_cands;
        fn->drop_cands = dv;
    }
    // 名前付きローカル: 定義一覧にあるものだけが変数で、一時スロット
    // （借用スロット・複合代入の退避・内包表記の蓄積など）は所有の
    // 扱いが別なため候補に入れない
    for (DefName* d = current_local_defs() ? current_local_defs()->head : NULL; d; d = d->next) {
        int slot = layout_frame_slot_index(d->offset);
        if (slot < 0) {
            continue;
        }
        // 借用引数: 引数スロットは所有でない
        if (slot >= 1 && slot - 1 < fn->nparams && slot - 1 < MAX_PARAMS
                && fn->param_borrow[slot - 1] != BORROW_NONE) {
            continue;
        }
        Type* t = tc_slot_type(slot);
        if (!t || (t->kind != TY_ARRAY && t->kind != TY_TUPLE && !is_str_type(t)
                && !type_is_enum_class(t)) || tuple_inline_eligible(t)) {
            continue;
        }
        bool dup = false;
        for (DropVar* dv = fn->drop_cands; dv; dv = dv->next) {
            if (dv->offset == d->offset) {
                dup = true;
                break;
            }
        }
        if (dup) {
            continue;
        }
        DropVar* dv = calloc(1, sizeof(DropVar));
        dv->offset = d->offset;
        dv->type = t;
        dv->next = fn->drop_cands;
        fn->drop_cands = dv;
    }
    // ブロックで作られた変数のドロップ候補も集める
    walk_scope_nodes(fn->body, collect_scope_cand_node, fn);
}

// prelude の int.__str__ の先頭は共有ゼロ文字列の早期 return。
// 利用者定義の str が str(r) の解決先になる場合は従来の本体を使う。
static void lower_prelude_int_str(Function* fn) {
    if (!fn->from_prelude || !fn->klass || fn->klass != find_class("int", 3)
            || fn->nparams != 1 || fn->len != 7 || memcmp(fn->name, "__str__", 7)
            || !fn->body || fn->body->kind != ND_IF
            || find_callable(NULL, "str", 3)) {
        return;
    }
    Node* self = create_node(ND_LVAR);
    self->name = "self";
    self->len = 4;
    self->offset = layout_param_offset(0);
    self->tok = fn->body->tok;
    Node* call = create_node(ND_FUNCALL);
    call->name = "__rt_spell_int_to_str";
    call->len = (int)strlen(call->name);
    call->tok = self->tok;
    call->builtin = BUILTIN_INT_TO_STR;
    call->args = self;
    Node* ret = create_node(ND_RETURN);
    ret->tok = self->tok;
    ret->left_child = call;
    fn->body->next = ret;
}

// 要素比較がバイト列の等値と一致する prelude の [char] / [int] 版。
static void lower_prelude_array_eq(Function* fn) {
    if (!fn->from_prelude || !fn->klass || !fn->klass->origin
            || fn->klass->type->kind != TY_ARRAY
            || fn->nparams != 2 || fn->len != 6 || memcmp(fn->name, "__eq__", 6)
            || !fn->body) {
        return;
    }

    TypeKind elem = fn->klass->type->elem->kind;
    if (elem != TY_CHAR && elem != TY_INT) {
        return;
    }

    Token* tok = fn->body->tok;
    Node* self = create_node(ND_LVAR);
    self->name = "self";
    self->len = 4;
    self->offset = layout_param_offset(0);
    self->tok = tok;
    Node* other = create_node(ND_LVAR);
    other->name = "o";
    other->len = 1;
    other->offset = layout_param_offset(1);
    other->tok = tok;
    self->next = other;

    Node* call = create_node(ND_FUNCALL);
    call->name = elem == TY_CHAR ? "__rt_spell_char_array_eq" : "__rt_spell_int_array_eq";
    call->len = (int)strlen(call->name);
    call->tok = tok;
    call->builtin = elem == TY_CHAR ? BUILTIN_CHAR_ARRAY_EQ : BUILTIN_INT_ARRAY_EQ;
    call->args = self;
    Node* ret = create_node(ND_RETURN);
    ret->tok = tok;
    ret->left_child = call;
    fn->body = ret;
}

// 標準 [int] の == はスカラーの整数比較に解決される。
static void lower_prelude_int_array_count(Function* fn) {
    if (!fn->from_prelude || !fn->klass || !fn->klass->origin
            || fn->klass->type->kind != TY_ARRAY || fn->klass->type->elem->kind != TY_INT
            || fn->nparams != 2 || !fn->body) {
        return;
    }
    bool is_count = fn->len == 5 && !memcmp(fn->name, "count", 5);
    bool is_contains = fn->len == 12 && !memcmp(fn->name, "__contains__", 12);
    if (!is_count && !is_contains) {
        return;
    }

    Token* tok = fn->body->tok;
    Node* self = create_node(ND_LVAR);
    self->name = "self";
    self->len = 4;
    self->offset = layout_param_offset(0);
    self->tok = tok;
    Node* value = create_node(ND_LVAR);
    value->name = "v";
    value->len = 1;
    value->offset = layout_param_offset(1);
    value->tok = tok;
    self->next = value;

    Node* call = create_node(ND_FUNCALL);
    call->name = is_count ? "__rt_spell_int_array_count" : "__rt_spell_int_array_contains";
    call->len = (int)strlen(call->name);
    call->tok = tok;
    call->builtin = is_count ? BUILTIN_INT_ARRAY_COUNT : BUILTIN_INT_ARRAY_CONTAINS;
    call->args = self;
    Node* ret = create_node(ND_RETURN);
    ret->tok = tok;
    ret->left_child = call;
    fn->body = ret;
}

// 空配列の専用エラー検査（先頭の if）と先頭要素の添え字検査を保ち、
// 残りを直接走査する。
static void lower_prelude_int_array_max(Function* fn) {
    // 本体は「if self.len == 0 { 専用エラー }」＋「r = self[0]」＋走査
    Node* empty_check = fn->body && fn->body->kind == ND_IF ? fn->body : NULL;
    Node* head = empty_check ? empty_check->next : fn->body;
    if (!fn->from_prelude || !fn->klass || !fn->klass->origin
            || fn->klass->type->kind != TY_ARRAY || fn->klass->type->elem->kind != TY_INT
            || fn->nparams != 1 || fn->len != 3
            || !head || head->kind != ND_ASSIGN
            || head->right_child->kind != ND_INDEX) {
        return;
    }
    bool is_max = !memcmp(fn->name, "max", 3);
    bool is_min = !memcmp(fn->name, "min", 3);
    if (!is_max && !is_min) {
        return;
    }

    Node* first = head->right_child;
    Token* tok = first->tok;
    Node* self = create_node(ND_LVAR);
    *self = *first->left_child;
    self->next = first;

    Node* call = create_node(ND_FUNCALL);
    call->name = is_min ? "__rt_spell_int_array_min" : "__rt_spell_int_array_max";
    call->len = (int)strlen(call->name);
    call->tok = tok;
    call->builtin = is_min ? BUILTIN_INT_ARRAY_MIN : BUILTIN_INT_ARRAY_MAX;
    call->args = self;
    Node* ret = create_node(ND_RETURN);
    ret->tok = tok;
    ret->left_child = call;
    if (empty_check) {
        empty_check->next = ret;
    } else {
        fn->body = ret;
    }
}

// prelude の str.find / str.__lt__ に文字配列を渡す。
static void lower_prelude_str_pair(Function* fn) {
    if (!fn->from_prelude || !fn->klass
            || fn->klass != find_class("str", 3) || fn->nparams != 2 || !fn->body) {
        return;
    }

    bool is_find = fn->len == 4 && !memcmp(fn->name, "find", 4);
    bool is_lt = fn->len == 6 && !memcmp(fn->name, "__lt__", 6);
    bool is_sw = fn->len == 11 && !memcmp(fn->name, "starts_with", 11);
    bool is_ew = fn->len == 9 && !memcmp(fn->name, "ends_with", 9);
    bool is_cnt = fn->len == 5 && !memcmp(fn->name, "count", 5);
    if (!is_find && !is_lt && !is_sw && !is_ew && !is_cnt) {
        return;
    }

    Token* tok = fn->body->tok;
    Node* call = create_node(ND_FUNCALL);
    if (is_find) {
        call->name = "__rt_spell_str_find";
        call->builtin = BUILTIN_STR_FIND;
    } else if (is_lt) {
        call->name = "__rt_spell_str_lt";
        call->builtin = BUILTIN_STR_LT;
    } else if (is_sw) {
        call->name = "__rt_spell_str_starts_with";
        call->builtin = BUILTIN_STR_STARTS_WITH;
    } else if (is_ew) {
        call->name = "__rt_spell_str_ends_with";
        call->builtin = BUILTIN_STR_ENDS_WITH;
    } else {
        call->name = "__rt_spell_str_count";
        call->builtin = BUILTIN_STR_COUNT;
    }
    call->len = (int)strlen(call->name);
    call->tok = tok;
    Node** arg = &call->args;
    for (int i = 0; i < 2; i++) {
        Node* str = create_node(ND_LVAR);
        if (i == 0) {
            str->name = "self";
            str->len = 4;
        } else if (is_cnt) {
            str->name = "sub";
            str->len = 3;
        } else {
            str->name = is_lt ? "o" : "t";
            str->len = 1;
        }
        str->offset = layout_param_offset(i);
        str->tok = tok;
        Node* chars = create_node(ND_MEMBER);
        chars->name = "_chars";
        chars->len = 6;
        chars->tok = tok;
        chars->left_child = str;
        *arg = chars;
        arg = &chars->next;
    }
    Node* ret = create_node(ND_RETURN);
    ret->tok = tok;
    ret->left_child = call;
    fn->body = ret;
}

// 呼び出し解決はそのままに、標準の出力ループだけを置き換える。
static void lower_prelude_print_str(Function* fn) {
    if (!fn->from_prelude || fn->klass || fn->nparams != 1
            || fn->len != 9 || memcmp(fn->name, "print_str", 9) || !fn->body
            || find_callable(NULL, "putchar", 7) || find_class("putchar", 7)) {
        return;
    }

    Token* tok = fn->body->tok;
    Node* s = create_node(ND_LVAR);
    s->name = "s";
    s->len = 1;
    s->offset = layout_param_offset(0);
    s->tok = tok;
    Node* call = create_node(ND_FUNCALL);
    call->name = "__rt_spell_print_str";
    call->len = (int)strlen(call->name);
    call->builtin = BUILTIN_PRINT_STR;
    call->tok = tok;
    call->args = str_chars_member(s, tok);
    fn->body = call;
}

// 標準の str(out) が呼ばれる場合だけ結果を直接構築する。
static void lower_prelude_str_unary(Function* fn, const char* method,
        const char* rt_name, SpellBuiltin builtin, bool need_str_ctor) {
    size_t mlen = strlen(method);
    if (!fn->from_prelude || !fn->klass
            || fn->klass != find_class("str", 3) || fn->nparams != 1
            || fn->len != (int)mlen || memcmp(fn->name, method, mlen) || !fn->body
            || (need_str_ctor && find_callable(NULL, "str", 3))) {
        return;
    }

    Token* tok = fn->body->tok;
    Node* self = create_node(ND_LVAR);
    self->name = "self";
    self->len = 4;
    self->offset = layout_param_offset(0);
    self->tok = tok;
    Node* call = create_node(ND_FUNCALL);
    call->name = (char*)rt_name;
    call->len = (int)strlen(call->name);
    call->builtin = builtin;
    call->tok = tok;
    call->args = str_chars_member(self, tok);
    Node* ret = create_node(ND_RETURN);
    ret->tok = tok;
    ret->left_child = call;
    fn->body = ret;
}

static void lower_prelude_str_join(Function* fn) {
    if (!fn->from_prelude || !fn->klass
            || fn->klass != find_class("str", 3) || fn->nparams != 2
            || fn->len != 4 || memcmp(fn->name, "join", 4) || !fn->body
            || find_callable(NULL, "str", 3)) {
        return;
    }

    Token* tok = fn->body->tok;
    Node* self = create_node(ND_LVAR);
    self->name = "self";
    self->len = 4;
    self->offset = layout_param_offset(0);
    self->tok = tok;
    Node* arr = create_node(ND_LVAR);
    arr->name = "a";
    arr->len = 1;
    arr->offset = layout_param_offset(1);
    arr->tok = tok;
    Node* call = create_node(ND_FUNCALL);
    call->name = "__rt_spell_str_join";
    call->len = (int)strlen(call->name);
    call->builtin = BUILTIN_STR_JOIN;
    call->tok = tok;
    Node* arg1 = str_chars_member(self, tok);
    arg1->next = arr;
    call->args = arg1;
    Node* ret = create_node(ND_RETURN);
    ret->tok = tok;
    ret->left_child = call;
    fn->body = ret;
}

static void lower_prelude_str_add(Function* fn) {
    if (!fn->from_prelude || !fn->klass
            || fn->klass != find_class("str", 3) || fn->nparams != 2
            || fn->len != 7 || memcmp(fn->name, "__add__", 7) || !fn->body
            || find_callable(NULL, "str", 3)) {
        return;
    }

    Token* tok = fn->body->tok;
    Node* self = create_node(ND_LVAR);
    self->name = "self";
    self->len = 4;
    self->offset = layout_param_offset(0);
    self->tok = tok;
    Node* other = create_node(ND_LVAR);
    other->name = "o";
    other->len = 1;
    other->offset = layout_param_offset(1);
    other->tok = tok;
    Node* call = create_node(ND_FUNCALL);
    call->name = "__rt_spell_str_add";
    call->len = (int)strlen(call->name);
    call->builtin = BUILTIN_STR_ADD;
    call->tok = tok;
    Node* arg1 = str_chars_member(self, tok);
    arg1->next = str_chars_member(other, tok);
    call->args = arg1;
    Node* ret = create_node(ND_RETURN);
    ret->tok = tok;
    ret->left_child = call;
    fn->body = ret;
}

static void lower_prelude_str_mul(Function* fn) {
    if (!fn->from_prelude || !fn->klass
            || fn->klass != find_class("str", 3) || fn->nparams != 2
            || fn->len != 7 || memcmp(fn->name, "__mul__", 7) || !fn->body
            || find_callable(NULL, "str", 3)) {
        return;
    }

    Token* tok = fn->body->tok;
    Node* self = create_node(ND_LVAR);
    self->name = "self";
    self->len = 4;
    self->offset = layout_param_offset(0);
    self->tok = tok;
    Node* count = create_node(ND_LVAR);
    count->name = "n";
    count->len = 1;
    count->offset = layout_param_offset(1);
    count->tok = tok;
    Node* call = create_node(ND_FUNCALL);
    call->name = "__rt_spell_str_mul";
    call->len = (int)strlen(call->name);
    call->builtin = BUILTIN_STR_MUL;
    call->tok = tok;
    Node* arg1 = str_chars_member(self, tok);
    arg1->next = count;
    call->args = arg1;
    Node* ret = create_node(ND_RETURN);
    ret->tok = tok;
    ret->left_child = call;
    fn->body = ret;
}

static void lower_prelude_str_replace(Function* fn) {
    if (!fn->from_prelude || !fn->klass
            || fn->klass != find_class("str", 3) || fn->nparams != 3
            || fn->len != 7 || memcmp(fn->name, "replace", 7) || !fn->body
            || find_callable(NULL, "str", 3)) {
        return;
    }

    Token* tok = fn->body->tok;
    Node* self = create_node(ND_LVAR);
    self->name = "self";
    self->len = 4;
    self->offset = layout_param_offset(0);
    self->tok = tok;
    Node* old_s = create_node(ND_LVAR);
    old_s->name = "old";
    old_s->len = 3;
    old_s->offset = layout_param_offset(1);
    old_s->tok = tok;
    Node* new_s = create_node(ND_LVAR);
    new_s->name = "new";
    new_s->len = 3;
    new_s->offset = layout_param_offset(2);
    new_s->tok = tok;
    Node* call = create_node(ND_FUNCALL);
    call->name = "__rt_spell_str_replace";
    call->len = (int)strlen(call->name);
    call->builtin = BUILTIN_STR_REPLACE;
    call->tok = tok;
    Node* arg1 = str_chars_member(self, tok);
    Node* arg2 = str_chars_member(old_s, tok);
    Node* arg3 = str_chars_member(new_s, tok);
    arg1->next = arg2;
    arg2->next = arg3;
    call->args = arg1;
    Node* ret = create_node(ND_RETURN);
    ret->tok = tok;
    ret->left_child = call;
    fn->body = ret;
}

static void lower_prelude_int_array_add(Function* fn) {
    if (!fn->from_prelude || !fn->klass || !fn->klass->origin
            || fn->klass->type->kind != TY_ARRAY || fn->klass->type->elem->kind != TY_INT
            || fn->nparams != 2 || !fn->body) {
        return;
    }
    SpellBuiltin builtin = BUILTIN_NONE;
    const char* rt_name = NULL;
    const char* p2_name = "o";
    if (fn->len == 7 && !memcmp(fn->name, "__add__", 7)) {
        builtin = BUILTIN_INT_ARRAY_ADD;
        rt_name = "__rt_spell_int_array_add";
    } else if (fn->len == 7 && !memcmp(fn->name, "__mul__", 7)) {
        builtin = BUILTIN_INT_ARRAY_MUL;
        rt_name = "__rt_spell_int_array_mul";
        p2_name = "n";
    } else if (fn->len == 6 && !memcmp(fn->name, "__lt__", 6)) {
        builtin = BUILTIN_INT_ARRAY_LT;
        rt_name = "__rt_spell_int_array_lt";
    } else {
        return;
    }

    Token* tok = fn->body->tok;
    Node* self = create_node(ND_LVAR);
    self->name = "self";
    self->len = 4;
    self->offset = layout_param_offset(0);
    self->tok = tok;
    Node* other = create_node(ND_LVAR);
    other->name = (char*)p2_name;
    other->len = 1;
    other->offset = layout_param_offset(1);
    other->tok = tok;
    self->next = other;

    Node* call = create_node(ND_FUNCALL);
    call->name = (char*)rt_name;
    call->len = (int)strlen(rt_name);
    call->tok = tok;
    call->builtin = builtin;
    call->args = self;
    Node* ret = create_node(ND_RETURN);
    ret->tok = tok;
    ret->left_child = call;
    fn->body = ret;
}

static void lower_prelude_int_array_rev(Function* fn) {
    if (!fn->from_prelude || !fn->klass || !fn->klass->origin
            || fn->klass->type->kind != TY_ARRAY || fn->klass->type->elem->kind != TY_INT
            || fn->nparams != 1 || !fn->body) {
        return;
    }
    bool is_rev = fn->len == 3 && !memcmp(fn->name, "rev", 3);
    bool is_hash = fn->len == 8 && !memcmp(fn->name, "__hash__", 8);
    if (!is_rev && !is_hash) {
        return;
    }

    Token* tok = fn->body->tok;
    Node* self = create_node(ND_LVAR);
    self->name = "self";
    self->len = 4;
    self->offset = layout_param_offset(0);
    self->tok = tok;

    Node* call = create_node(ND_FUNCALL);
    call->name = is_rev ? "__rt_spell_int_array_rev" : "__rt_spell_int_array_hash";
    call->len = (int)strlen(call->name);
    call->tok = tok;
    call->builtin = is_rev ? BUILTIN_INT_ARRAY_REV : BUILTIN_INT_ARRAY_HASH;
    call->args = self;
    Node* ret = create_node(ND_RETURN);
    ret->tok = tok;
    ret->left_child = call;
    fn->body = ret;
}

static void check_function_body(Function* fn) {
    lower_prelude_str_unary(fn, "upper", "__rt_spell_str_upper", BUILTIN_STR_UPPER, true);
    lower_prelude_str_unary(fn, "lower", "__rt_spell_str_lower", BUILTIN_STR_LOWER, true);
    lower_prelude_str_unary(fn, "strip", "__rt_spell_str_strip", BUILTIN_STR_STRIP, true);
    lower_prelude_str_unary(fn, "rev", "__rt_spell_str_rev", BUILTIN_STR_REV, true);
    lower_prelude_str_unary(fn, "to_int", "__rt_spell_str_to_int", BUILTIN_STR_TO_INT, false);
    lower_prelude_str_unary(fn, "__hash__", "__rt_spell_str_hash", BUILTIN_STR_HASH, false);
    lower_prelude_str_join(fn);
    lower_prelude_str_add(fn);
    lower_prelude_str_mul(fn);
    lower_prelude_str_replace(fn);
    lower_prelude_print_str(fn);
    lower_prelude_array_eq(fn);
    lower_prelude_int_array_count(fn);
    lower_prelude_int_array_max(fn);
    lower_prelude_int_array_rev(fn);
    lower_prelude_int_array_add(fn);
    lower_prelude_str_pair(fn);
    fn->tc_in_progress = true;
    lower_prelude_int_str(fn);
    Function* saved_owner = tc_body_owner;
    Function* saved_instance = tc_instance;
    if (!fn->is_lambda) {
        tc_body_owner = fn;
        tc_instance = fn->instance_of ? fn : NULL;
        if (!fn->return_type && !fn->pristine_body && !fn->from_prelude) {
            Function* lambdas;
            fn->pristine_body = clone_function_body(fn->body, &lambdas);
        }
    }
    // 戻り経路は検査前の元の AST で判定する
    bool body_falls = seq_falls_through(fn->body);
    Node* tail_expr = tail_expr_candidate(fn->body);
    tc_clear_slots();
    tc_enclosing_depth = 0;
    ensure_defs(fn);
    current_fn = fn;
    current_return = fn->return_type;
    current_bare_return = false;
    current_valued_return = false;
    // 借用引数の実体化用の一時スロット
    fn->tc_temp_next = layout_next_frame_offset(fn->stack_size);
    // 明示 ro の参照クラスは、読み取り専用メソッドの self に使える。
    for (int i = 0; i < fn->nparams && i < MAX_PARAMS; i++) {
        Type* pt = fn->param_types[i];
        if (fn->param_borrow[i] == BORROW_RO && !(fn->klass && i == 0) && pt && pt->kind == TY_CLASS
                && !type_is_value_class(pt) && !is_str_type(pt) && !is_bool_type(pt)
                && fn->name_tok) {
            error_at_token(fn->name_tok, "借用引数は値型の引数にだけ付けられますが、関数`%.*s`の引数%dは参照クラス型です", fn->len, fn->name, i + 1);
        }
    }
    for (int i = 0; i < fn->nparams && i < MAX_PARAMS; i++) {
        tc_set_assigned(i + 1);
        if (fn->param_types[i]) {
            tc_set_slot_type(i + 1, fn->param_types[i]);
        }
    }
    bool is_main_fn = !fn->klass && fn->len == 4 &&
        !memcmp(fn->name, "main", 4);
    // __init__ の末尾の値は戻り値ではない（構築はインスタンスを
    // 返すもので、末尾の値を受け取る経路が無い）。書き換えると
    // 全フィールド初期化検査の見え方と自明な __init__ の
    // インライン化（本体が代入文だけの形が前提）を壊すため対象外
    bool is_init_fn = fn->klass && fn->len == 8 &&
        !memcmp(fn->name, "__init__", 8);
    if (fn->lambda_expr_body && fn->body && fn->body->kind == ND_RETURN
            && fn->body->left_child && !fn->body->next) {
        // `=> 式` とプレースホルダラムダの式本体。
        // void 呼び出しが本体なら void ラムダとし、非 void 式は値を返す
        Node* ret_node = fn->body;
        expected_type = current_return && current_return->kind != TY_VOID
            ? current_return : NULL;
        Type* rt = check_node(ret_node->left_child);
        expected_type = NULL;
        if (rt->kind == TY_VOID) {
            if (current_return && current_return->kind != TY_VOID) {
                error_node(ret_node, "ラムダの戻り値は`%s`ですが、戻り値のない式が本体になっています", type_text(current_return));
            } else {
                fn->body = ret_node->left_child;
                fn->return_type = &ty_void;
                current_return = &ty_void;
                body_falls = false;
            }
        } else if (current_return && current_return->kind == TY_VOID) {
            error_node(ret_node, "ラムダの戻り値は`void`ですが、`%s`が返されています", type_text(rt));
        } else {
            current_valued_return = true;
            if (current_return && is_inf_type(current_return) && rt->kind == TY_INT) {
                ret_node->left_child = widen_to_inf(ret_node->left_child);
                rt = &ty_inf;
            }
            if (rt->kind != TY_UNKNOWN) {
                if (!current_return) {
                    fn->return_type = rt;
                    current_return = rt;
                } else if (!type_equals(current_return, rt)) {
                    error_node(ret_node, "ラムダの戻り値は`%s`ですが、`%s`が返されています%s",
                        type_text(current_return), type_text(rt), defaulted_lambda_suffix(rt));
                }
            }
            finalize_return_value(ret_node, rt);
            ret_node->type = rt;
        }
    } else {
        for (Node** link = &fn->body; *link; link = &(*link)->next) {
            // 暗黙リターンは廃止: 末尾の式文はただの文として
            // 評価され、戻り値にはならない
            check_node(*link);
        }
    }
    collect_inline_locals(fn);
    if (fn->tc_temp_next > layout_next_frame_offset(fn->stack_size)) {
        int max_off = fn->tc_temp_next - layout_word_bytes();
        fn->stack_size = layout_align_frame_bytes(max_off);
    }
    // 戻り経路検査: 非 void の関数は全経路で返すこと。
    // main / __init__ / 入口関数は check_return_path 側で除外する
    check_return_path(fn, body_falls, tail_expr, current_valued_return,
        fn->body ? fn->body->tok : NULL);
    // 明示 return で戻り型が決まらなかった関数は void として確定
    // させる。main（末尾落ちは 0 を返す決まり）と
    // __init__（戻り値は構築されるインスタンス）は対象外。
    // 型不明の値あり return がある関数（引数をそのまま返す等）は
    // 従来どおり未確定のままにする
    if (!fn->return_type && !current_valued_return && !is_main_fn && !is_init_fn) {
        fn->return_type = &ty_void;
    }
    snapshot_drop_candidates(fn);
    fn->tc_in_progress = false;
    fn->tc_done = true;
    tc_body_owner = saved_owner;
    tc_instance = saved_instance;
}

// 検査済みの本体を辿り、実体化メソッドへの呼び出しに印（tc_wanted）を
// 付ける。型検査の書き換え（for の反復プロトコル、dunder 書き換え、
// print の変換など）は全て func を設定した MCALL を本体へ残すため、
// 検査後の本体を辿れば呼び出しは漏れなく拾える。ラムダの本体は、
// そのラムダが検査済みなら中まで辿る
static void collect_wanted(Node* n) {
    if (!n) {
        return;
    }
    if (n->func && (n->func->is_auto_method || (n->func->klass && n->func->klass->origin))) {
        n->func->tc_wanted = true;
    }
    if (n->kind == ND_LAMBDA && n->func) {
        collect_wanted(n->func->body);
    }
    collect_wanted(n->left_child);
    collect_wanted(n->right_child);
    collect_wanted(n->cond);
    collect_wanted(n->then);
    collect_wanted(n->els);
    collect_wanted(n->init);
    collect_wanted(n->inc);
    collect_wanted(n->body);
    collect_wanted(n->args);
    collect_wanted(n->next);
}

bool fn_body_checked(Function* fn) {
    return fn->is_lambda ? fn->lambda_checked : fn->tc_done;
}

void tc_collect_synthesized_defs(Function* wrapper) {
    // 合成本体の定義（キー・結果ローカルとキャッシュのグローバル）を
    // 定義収集へ足す。ラッパーの FnDefs は本体が空の時点で作られて
    // いる場合があるため、既存の集合へ直接集める
    FnDefs* wrapper_defs = ptr_map_get(&fn_defs_index, wrapper);
    if (wrapper_defs) {
        collect_defs_node(wrapper->body, &wrapper_defs->locals);
    } else {
        ensure_defs(wrapper);
    }
}

// 全関数の本体検査完了後に、戻り型未確定のまま
// インライン対象タプル返し関数へ到達しうる経路（自己再帰の関数参照、
// 相互再帰・memo def 等で未確定のまま残った関数値返し呼び出し、
// 型確定前のグローバル参照）をコンパイルエラーで捕捉する
static void validate_inline_unknown_node(Node* n) {
    if (!n) return;
    if (n->kind == ND_FUNCALL && n->debug_call && !spell_debug_mode) {
        validate_inline_unknown_node(n->next);
        return;
    }
    if (n->kind == ND_LAMBDA) {
        validate_inline_unknown_node(n->next);
        return;
    }
    if (n->kind == ND_FUNCREF && n->func) {
        Type* ret = n->func->return_type;
        if (tuple_inline_eligible(ret) || type_unsafe_for_unknown(ret)) {
            Type* nt = n->type;
            if (!nt || nt->kind != TY_FUNC || !nt->func_ret || nt->func_ret->kind == TY_UNKNOWN) {
                error_node(n, "インライン化対象タプルを含む戻り型の関数`%.*s`を戻り型未確定のまま関数値として参照できません。関数`%.*s`に戻り型注釈を付けてください",
                    n->func->len, n->func->name, n->func->len, n->func->name);
            }
        }
    }
    if ((n->kind == ND_FUNCALL || n->kind == ND_MCALL || (n->kind == ND_MEMBER && n->func))
            && n->func) {
        bool is_plain_call = !(n->kind == ND_FUNCALL && (n->klass || n->builtin || n->lit_id > 0));
        if (is_plain_call && type_unsafe_for_unknown(n->func->return_type)
                && (!n->type || n->type->kind == TY_UNKNOWN)) {
            error_node(n, "インライン化対象タプルを含む型を返す関数`%.*s`の戻り型が呼び出し時点で未確定です。関数`%.*s`に戻り型注釈を付けてください",
                n->func->len, n->func->name, n->func->len, n->func->name);
        }
    }
    if (n->kind == ND_GVAR && (!n->type || type_has_unknown(n->type))) {
        Type* gt = find_global_type(n);
        if (tuple_inline_eligible(gt)) {
            keep_place_tuple_box(n);
        }
        if (gt && type_unsafe_for_unknown(gt)) {
            error_node(n, "インライン化対象タプルを含む型`%s`のグローバル変数`%.*s`が型確定前に参照されています。型注釈を付けてください",
                type_text(gt), n->len, n->name);
        }
    }
    if (n->kind == ND_ASSIGN) {
        if (n->left_child && n->left_child->kind != ND_LVAR && n->left_child->kind != ND_GVAR) {
            validate_inline_unknown_node(n->left_child);
        }
        validate_inline_unknown_node(n->right_child);
        validate_inline_unknown_node(n->reresolve);
        validate_inline_unknown_node(n->next);
        return;
    }
    if (n->kind == ND_APPEND) {
        if (n->left_child && n->left_child->kind != ND_LVAR && n->left_child->kind != ND_GVAR) {
            validate_inline_unknown_node(n->left_child);
        }
        validate_inline_unknown_node(n->args);
        validate_inline_unknown_node(n->next);
        return;
    }
    if (n->kind == ND_LEN) {
        if (n->left_child && n->left_child->kind != ND_LVAR && n->left_child->kind != ND_GVAR) {
            validate_inline_unknown_node(n->left_child);
        }
        validate_inline_unknown_node(n->next);
        return;
    }
    validate_inline_unknown_node(n->left_child);
    validate_inline_unknown_node(n->right_child);
    validate_inline_unknown_node(n->cond);
    validate_inline_unknown_node(n->then);
    validate_inline_unknown_node(n->els);
    validate_inline_unknown_node(n->init);
    validate_inline_unknown_node(n->inc);
    validate_inline_unknown_node(n->body);
    validate_inline_unknown_node(n->args);
    validate_inline_unknown_node(n->drop_frees);
    validate_inline_unknown_node(n->reresolve);
    validate_inline_unknown_node(n->next);
}

static void validate_inline_unknown_paths(Function* prog) {
    for (Function* fn = prog; fn; fn = fn->next) {
        if (!fn_body_checked(fn)) {
            continue;
        }
        validate_inline_unknown_node(fn->body);
    }
}

// 本体直下の初期化が先行し、初期化と呼び出し以外に
// スロットの用途がない場合に限る。フィールドではレシーバ全体に
// この条件を課し、構築以降の書き換え・別名化を排除する。
typedef struct {
    Node* init;
    bool ready;
    bool rejected;
} VcallBinding;

static Function* named_vcall_target(Node* ref) {
    Function* fn = ref ? ref->func : NULL;
    if (!fn || fn->klass || !fn_body_checked(fn)) {
        return NULL;
    }
    if (ref->kind == ND_FUNCREF && !fn->is_lambda) {
        return fn;
    }
    // ローカル def も、外側の値と自己参照用の環境が不要なら既知。
    if (ref->kind == ND_LAMBDA && fn->name_tok && !ref->captures
            && !fn->captures && !fn->local_def_self_offset) {
        return fn;
    }
    return NULL;
}

static Function* vcall_field_target(Node* ctor, Node* member) {
    if (ctor->kind != ND_FUNCALL || !ctor->klass || ctor->klass != member->klass
            || member->func || !ctor->func || !fn_body_checked(ctor->func)) {
        return NULL;
    }
    int nargs = 0;
    for (Node* arg = ctor->args; arg; arg = arg->next) {
        nargs++;
    }
    if (!proj_init_trivial(ctor->func, nargs)) {
        return NULL;
    }
    Node* value = NULL;
    for (Node* st = ctor->func->body; st; st = st->next) {
        if (st->left_child->offset == member->offset) {
            value = st->right_child;
        }
    }
    if (!value || value->kind != ND_LVAR) {
        return NULL;
    }
    int index = layout_param_index(value->offset);
    Node* arg = ctor->args;
    for (int i = 1; i < index; i++) {
        arg = arg->next;
    }
    return named_vcall_target(arg);
}

static void visit_vcall_bindings(Node* node, VcallBinding* bindings, bool annotate,
                                 Node* allowed, Node* statement) {
    if (!annotate && node->kind == ND_LVAR && node != allowed) {
        bindings[layout_frame_slot_index(node->offset)].rejected = true;
    }
    if (node->kind == ND_LAMBDA) {
        if (!annotate) {
            for (Capture* c = node->captures; c; c = c->next) {
                if (!c->src_is_env) {
                    bindings[layout_frame_slot_index(c->src_offset)].rejected = true;
                }
            }
        }
        return;
    }
    Node* left = node->left_child;
    Node* allowed_left = NULL;
    if (node == statement && node->kind == ND_ASSIGN && left->kind == ND_LVAR
            && bindings[layout_frame_slot_index(left->offset)].init == node) {
        allowed_left = left;
    }
    if (node->kind == ND_MEMBER && node == allowed) {
        allowed_left = left;
    }
    if (node->kind == ND_VCALL) {
        Function* target = named_vcall_target(left);
        Node* root = left->kind == ND_MEMBER ? left->left_child : left;
        if (root->kind == ND_LVAR) {
            VcallBinding* binding = &bindings[layout_frame_slot_index(root->offset)];
            if (binding->ready && !binding->rejected
                    && !root->move_read && !root->gen_clear_off) {
                Node* rhs = binding->init->right_child;
                target = left == root ? named_vcall_target(rhs) : vcall_field_target(rhs, left);
                if (target) {
                    allowed_left = left;
                }
            }
        }
        if (annotate) {
            node->vcall_target = target;
        }
    }
    Node* children[] = {left, node->right_child, node->cond, node->then, node->els,
        node->init, node->inc, node->body, node->args, node->named_args,
        node->drop_frees, node->reresolve, node->unpack_stmt};
    for (size_t i = 0; i < sizeof(children) / sizeof(*children); i++) {
        for (Node* child = children[i]; child; child = child->next) {
            visit_vcall_bindings(child, bindings, annotate,
                                 i == 0 ? allowed_left : NULL, NULL);
        }
    }
}

static void analyze_vcall_bindings(Function* fn) {
    int slots = layout_frame_slot_index(fn->stack_size) + 1;
    VcallBinding* bindings = calloc(slots, sizeof(*bindings));
    for (Node* st = fn->body; st; st = st->next) {
        if (st->kind != ND_ASSIGN || !st->bind_real || st->left_child->kind != ND_LVAR
                || layout_param_index(st->left_child->offset) < fn->nparams) {
            continue;
        }
        VcallBinding* binding = &bindings[layout_frame_slot_index(st->left_child->offset)];
        if (binding->init) {
            binding->rejected = true;
        }
        binding->init = st;
    }
    // 先に全用途を検査し、後方の再代入や借用を見た後で注釈する。
    for (int pass = 0; pass < 2; pass++) {
        for (Node* st = fn->body; st; st = st->next) {
            visit_vcall_bindings(st, bindings, pass == 1, NULL, st);
            if (st->kind == ND_ASSIGN && st->left_child->kind == ND_LVAR) {
                VcallBinding* binding = &bindings[layout_frame_slot_index(st->left_child->offset)];
                if (binding->init == st) {
                    binding->ready = true;
                }
            }
        }
        for (int i = 0; i < slots; i++) {
            bindings[i].ready = false;
        }
    }
    free(bindings);
}

// ---- 注釈なし引数の関数の実体化 ----
//
// 注釈のない引数は暗黙の型パラメータで、呼び出しの引数の型ごとに
// 本体を複製して検査する。元の定義（テンプレート）は検査もコード
// 生成もせず、型不明の値を後段へ渡さない

#define SPELL_INSTANCE_MAX 64

bool fn_is_template(const Function* fn) {
    if (!fn || fn->is_lambda || fn->memo || fn->instance_of) {
        return false;
    }
    for (int i = 0; i < fn->nparams && i < MAX_PARAMS; i++) {
        if (!fn->param_types[i]) {
            return true;
        }
    }
    return false;
}

static void append_functions(Function* list) {
    Function* tail = functions;
    while (tail->next) {
        tail = tail->next;
    }
    tail->next = list;
    for (Function* fn = list; fn; fn = fn->next) {
        fn_index_add(fn);
    }
}

// args は self を除く実引数の型。テンプレートでなければ fn をそのまま返す
static Function* specialize(Node* node, Function* fn, Type** args, int nargs) {
    if (!fn_is_template(fn)) {
        return fn;
    }
    int off = fn->klass ? 1 : 0;
    if (nargs != fn->nparams - off) {
        return fn;
    }
    Type* params[MAX_PARAMS] = {};
    for (int i = 0; i < fn->nparams && i < MAX_PARAMS; i++) {
        params[i] = fn->param_types[i];
        if (params[i]) {
            continue;
        }
        Type* at = i >= off ? args[i - off] : NULL;
        if (!at || type_has_unknown(at) || at->kind == TY_VOID) {
            error_node(node, "関数`%.*s`の引数%dの型が決まりません（呼び出し側の値の型が分からないため、引数に型注釈を付けてください）", fn->len, fn->name, i + 1 - off);
            return fn;
        }
        params[i] = at;
    }
    int count = 0;
    for (Function* f = functions; f; f = f->next) {
        if (f->instance_of != fn) {
            continue;
        }
        count++;
        bool same = true;
        for (int i = 0; i < fn->nparams && i < MAX_PARAMS; i++) {
            if (!type_strict_equals(f->param_types[i], params[i])) {
                same = false;
                break;
            }
        }
        if (same) {
            return f;
        }
    }
    if (count >= SPELL_INSTANCE_MAX) {
        error_node(node, "関数`%.*s`の引数の型の組が多すぎます（再帰のたびに型が変わる場合は、引数に型注釈を付けてください）", fn->len, fn->name);
        return fn;
    }
    Function* nf = calloc(1, sizeof(Function));
    *nf = *fn;
    nf->rw_borrowed = (SlotSet){0};
    nf->frozen_slots = (SlotSet){0};
    nf->next = NULL;
    nf->instance_of = fn;
    nf->instance_tok = node->tok;
    memcpy(nf->param_types, params, sizeof(params));
    Function* lambdas;
    nf->body = clone_function_body(fn->body, &lambdas);
    append_functions(nf);
    append_functions(lambdas);
    check_function_body_nested(nf);
    return nf;
}

// 検査し直しの前に、古い本体のラムダを一覧から外す
static void unlink_lambda(Node* node, void* ctx) {
    (void)ctx;
    if (node->kind != ND_LAMBDA || !node->func) {
        return;
    }
    walk_scope_nodes(node->func->body, unlink_lambda, NULL);
    for (Function** link = &functions; *link; link = &(*link)->next) {
        if (*link == node->func) {
            *link = node->func->next;
            fn_index_build(functions);
            break;
        }
    }
}

// 戻り型が決まる前の呼び出し結果を使った関数を、決まった戻り型で
// 控えの本体から検査し直す
static void recheck_tainted_functions(Function* prog) {
    for (int round = 0; round < 8; round++) {
        bool again = false;
        for (Function* fn = prog; fn; fn = fn->next) {
            if (!fn->tc_retry || !fn->tc_done || !fn->pristine_body) {
                continue;
            }
            fn->tc_retry = false;
            walk_scope_nodes(fn->body, unlink_lambda, NULL);
            Function* lambdas;
            fn->body = clone_function_body(fn->pristine_body, &lambdas);
            append_functions(lambdas);
            fn->tc_done = false;
            fn->inline_locals = NULL;
            check_function_body(fn);
            collect_wanted(fn->body);
            again = true;
        }
        if (!again) {
            break;
        }
    }
    for (Function* fn = prog; fn; fn = fn->next) {
        if (fn->tc_retry && fn->tc_done && !fn->return_type) {
            error_at_token(fn->name_tok, "関数`%.*s`の戻り値の型が決まりません（`-> 型` の戻り値注釈を付けてください）", fn->len, fn->name);
        }
    }
}

// 実体化元（テンプレート）を一覧から外し、実体は通常の定義にする
static void drop_templates(Function* prog) {
    for (Function** link = &prog->next; *link; ) {
        if (fn_is_template(*link)) {
            *link = (*link)->next;
        } else {
            link = &(*link)->next;
        }
    }
    for (Function* fn = prog; fn; fn = fn->next) {
        fn->instance_of = NULL;
    }
    fn_index_build(prog);
}

static void reject_template_ref(Node* node, void* ctx) {
    (void)ctx;
    if (node->func && fn_is_template(node->func)) {
        error_node(node, "`%.*s`はここでは引数の型を決められません（引数に型注釈を付けてください）", node->func->len, node->func->name);
    }
}

// 所有一時値を書き換える版の配列メソッドは、呼び出しがまだ木に無いので、
// 元のメソッドを検査するときに一緒に検査の対象にする
static void want_reuse_method(Function* fn) {
    if (!ctx_current()->reuse_temps || !fn->from_prelude || !fn->klass || !fn->klass->type
            || fn->klass->type->kind != TY_ARRAY) {
        return;
    }
    const ArrayReuse* reuse = array_reuse_method(fn, fn->klass->type->elem);
    if (!reuse) {
        return;
    }
    Function* target = find_callable_arity(fn->klass, (char*)reuse->inplace,
        (int)strlen(reuse->inplace), 1);
    if (target) {
        target->tc_wanted = true;
    }
}

void typecheck(Function* prog) {
    functions = prog;
    // 区間和の使用有無はコンパイル単位ごとに数え直す
    spell_rangesum_used = false;
    // memo defの分解。再定義検査より前に行い、ラッパーが
    // 元の名前・署名で検査対象になるようにする
    fn_index_build(prog);
    memo_transform(prog);
    // memo の実装関数が一覧へ挿入されるので作り直す
    fn_index_build(prog);
    // 同名・同じ引数シグネチャの再定義を止める。実体化で
    // 複製が増える前に、連結済みの定義だけを対象に走査する
    check_redefinitions();
    // 非ジェネリックな value class の定型メソッドを補う。
    // 再定義検査の後に置くことで、利用者側の誤りを隠さない
    auto_value_class_methods_all();
    // 定義収集の状態はコンパイル単位ごとに作り直す（同一プロセスで
    // 複数回コンパイルされても、前のソースの定義が残らないように）
    while (fn_defs_list) {
        FnDefs* fd = fn_defs_list;
        fn_defs_list = fd->next;
        def_set_free(&fd->locals);
        free(fd);
    }
    ptr_map_free(&fn_defs_index);
    def_set_free(&global_defs);
    reset_borrow_vars();
    // 未定義変数の検出に備え、先に全関数の代入を集める。
    // グローバルはプログラム全体が対象（前方参照を許すため）
    for (Function* fn = prog; fn; fn = fn->next) {
        ensure_defs(fn);
    }
    for (FnDefs* fd = fn_defs_list; fd; fd = fd->next) {
        for (DefName* d = fd->locals.head; d; d = d->next) {
            if (d->input_decl && def_find(&global_defs, d->name, d->len)) {
                error_input_shadow(d->tok);
            }
        }
    }
    for (Function* fn = prog; fn; fn = fn->next) {
        if (fn->tparam_count > 0 || (fn->klass && fn->klass->tparam_count > 0)) {
            continue;
        }
        if (fn_is_template(fn) || fn->instance_of) {
            // テンプレートは検査しない。実体は呼び出し地点で検査する
            // （入れ子の深さで見送った分はここで拾う）
            if (!fn->instance_of || fn->tc_done) {
                continue;
            }
        }
        if (fn->is_lambda) {
            // ラムダ本体は、使われている場所で期待型と一緒に検査する
            continue;
        }
        if (fn->fn_origin || fn->is_auto_method || (fn->klass && fn->klass->origin)) {
            // ジェネリクスの実体化メソッドは後段で、呼び出されたもの
            // だけを検査する。実体化したクラスの全メソッドを
            // 一律に検査すると、使わないメソッドが要求する dunder
            // （例: 配列の sort が要求する要素型の `__lt__`）の不足が、
            // 無関係なメソッドの呼び出しまで失敗させてしまうため
            continue;
        }
        // memo def: ラッパーの本体は、実装の本体を検査して
        // 戻り型が確定してから合成する。実装は直後に並んでいるため、
        // この順序で検査すると次周では検査済みとして飛ばせる
        Function* memo_impl = memo_pending_impl(fn);
        if (memo_impl) {
            if (!memo_impl->tc_done) {
                check_function_body(memo_impl);
                collect_wanted(memo_impl->body);
            }
            memo_synthesize(fn);
        }
        if (fn->tc_done) {
            continue;
        }
        check_function_body(fn);
        collect_wanted(fn->body);
    }
    // 実体化メソッドの遅延検査。検査が進むと新たな呼び出しが見つかる
    // ため、進展が無くなるまで繰り返す
    bool progress = true;
    while (progress) {
        progress = false;
        for (Function* fn = prog; fn; fn = fn->next) {
            if ((!fn->fn_origin && !fn->is_auto_method && (!fn->klass || !fn->klass->origin)) || fn->is_lambda) {
                continue;
            }
            if (!fn->tc_wanted || fn->tc_done) {
                continue;
            }
            check_function_body(fn);
            collect_wanted(fn->body);
            progress = true;
            want_reuse_method(fn);
        }
    }

    recheck_tainted_functions(prog);
    for (Function* fn = prog; fn; fn = fn->next) {
        if (fn_body_checked(fn)) {
            walk_scope_nodes(fn->body, reject_template_ref, NULL);
        }
    }
    drop_templates(prog);
    for (Function* fn = prog; fn; fn = fn->next) {
        if (fn->tparam_count > 0 || (fn->klass && fn->klass->tparam_count > 0)) {
            continue;
        }
        // 実体化クローンのうち一度も呼ばれず本体が検査されなかった
        // `__init__` は対象外（遅延検査の割り切り。
        // 未検査の本体では ND_MEMBER の offset が確定しておらず、
        // 流れ解析が代入を見落として誤った未初期化エラーになる）。
        if ((fn->is_auto_method || (fn->klass && fn->klass->origin)) && !fn->tc_done) {
            continue;
        }
        if (fn->klass && fn->len == 8 && !memcmp(fn->name, "__init__", 8)) {
            check_init(fn);
        }
    }
    for (Function* fn = prog; fn; fn = fn->next) {
        if (fn_body_checked(fn)) {
            check_outer_writes(fn);
        }
    }
    // 全関数の戻り型・グローバル型確定後に、型不明のまま
    // インライン対象タプル返し関数へ到達する経路を捕捉する
    validate_inline_unknown_paths(prog);
    // ループ変数の値域証明: 範囲ループのメタデータと
    // 本体全体の流れが要るため、本体検査が全て終わったこの時点で
    // 行う（Drop の後段解析より前。idx_trusted の印は codegen が読む）
    // #[property] のメソッドが値を変えないことの検査。後段解析が
    // 木を書き換える前に行う
    property_analysis(prog);
    // 無印の配列引数は、診断を出し終えたここから借用として扱う
    borrow_array_params_pass(prog);
    // 呼び出しが書き換えうる値を読みかけのまま持たないようにする
    effect_analysis(prog);
    range_proof_analysis(prog);
    // 診断と範囲の証明を終えてから木を整える
    for (Function* fn = prog; fn; fn = fn->next) {
        if (fn_body_checked(fn)) {
            walk_scope_nodes(fn->body, lower_node, NULL);
        }
    }
    // 所有権・借用最適化パイプライン:
    //   1. 暗黙借用パス（run_implicit_borrow_pass）
    //   2. 境界/要約/汚染解析・Drop 注釈
    //   3. 最終使用ムーブパス（run_lastuse_move_pass）
    drop_analysis(prog);
    // クラス参照の保持変数とフィールド解放の注釈付け
    // （クラス本体はチャンク式バンプアリーナで確保し個別 free しない）
    gen_analysis(prog);
    for (Function* fn = prog; fn; fn = fn->next) {
        if (fn_body_checked(fn)) {
            analyze_vcall_bindings(fn);
        }
    }
}
